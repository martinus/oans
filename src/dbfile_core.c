/*
 * The hashfile layer's primitives, which the other src/dbfile_*.c build on and
 * which call none of them: the process-wide write lock, closing a handle,
 * transactions, and the one-integer query. Opening a handle is
 * dbfile_schema.c.
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <sqlite3.h>

#include "util.h"
#include "debug.h"
#include "dbfile.h"
#include "dbfile_int.h"

int file_set_filename(struct file *f, const char *name)
{
	char *dup = NULL;

	if (name) {
		dup = strdup(name);
		if (!dup)
			return -1;
	}
	free(f->filename);
	f->filename = dup;
	return 0;
}

void file_cleanup(struct file *f)
{
	free(f->filename);
	f->filename = NULL;
}

static GMutex io_mutex; /* Locks db writes */

/*
 * Diagnostic counters for the write lock (DUPEREMOVE_SCAN_STATS). total counts
 * every dbfile_lock(); contended counts the acquisitions that could not be
 * taken uncontended (a worker/producer had to block behind another writer);
 * wait_ns sums the nanoseconds those contended acquisitions spent blocked. The
 * contended:total ratio says how *often* threads collide, but only wait_ns says
 * whether it *costs* anything: divided by contended it gives the average stall
 * (nanoseconds are harmless, tens of microseconds are not), and as a sum it is
 * the total thread-time lost to the lock across the scan.
 */
static _Atomic uint64_t iolock_total, iolock_contended, iolock_wait_ns;
/*
 * The calling thread's share of the three: plain, since only its own thread
 * writes it. Always counted, like the totals (an increment of a thread-local
 * beside an atomic one), so the clock reads stay on the contended path alone.
 */
static __thread struct dbfile_lock_stats iolock_mine;

void dbfile_lock(void)
{
	atomic_fetch_add_explicit(&iolock_total, 1, memory_order_relaxed);
	iolock_mine.total++;
	/*
	 * trylock first so we can tell contended acquisitions apart from
	 * uncontended ones: if it fails the lock was held, so this caller
	 * blocks (and we count it, timing the wait) before taking it for real.
	 * The clock reads are only on the already-slow contended path, so they
	 * do not weigh on the uncontended hot path.
	 */
	if (!g_mutex_trylock(&io_mutex)) {
		uint64_t t0 = mono_ns(), waited;

		g_mutex_lock(&io_mutex);
		waited = mono_ns() - t0;
		atomic_fetch_add_explicit(&iolock_contended, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&iolock_wait_ns, waited,
					  memory_order_relaxed);
		iolock_mine.contended++;
		iolock_mine.wait_ns += waited;
	}
}

void dbfile_get_thread_lock_stats(struct dbfile_lock_stats *out)
{
	*out = iolock_mine;
}

void dbfile_lock_stats_add_since(struct dbfile_lock_stats *acc,
				 const struct dbfile_lock_stats *before,
				 const struct dbfile_lock_stats *now)
{
	acc->total += now->total - before->total;
	acc->contended += now->contended - before->contended;
	acc->wait_ns += now->wait_ns - before->wait_ns;
}

void dbfile_get_lock_stats(uint64_t *total, uint64_t *contended,
			   uint64_t *wait_ns)
{
	*total = atomic_load_explicit(&iolock_total, memory_order_relaxed);
	*contended = atomic_load_explicit(&iolock_contended, memory_order_relaxed);
	*wait_ns = atomic_load_explicit(&iolock_wait_ns, memory_order_relaxed);
}

void dbfile_unlock(void)
{
	g_mutex_unlock(&io_mutex);
}

/*
 * Run a query returning one integer (a count, a PRAGMA, ...) and return its
 * value; 0 on error or no row.
 */
uint64_t dbfile_query_u64(sqlite3 *db, const char *sql)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	uint64_t v = 0;

	if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW)
		v = sqlite3_column_int64(stmt, 0);
	return v;
}

/*
 * Shrink (or grow) a handle's SQLite page-cache budget from the default. Used to
 * cap peak RSS: the walker and search-pool connections don't run the heavy
 * dedupe joins, so they don't need the full DB_CACHE_KB_DEFAULT each.
 */
void dbfile_set_cache_kb(struct dbhandle *db, unsigned int kb)
{
	char pragma[48];
	int ret;

	if (!db)
		return;
	snprintf(pragma, sizeof(pragma), "PRAGMA cache_size = -%u", kb);
	ret = sqlite3_exec(db->db, pragma, NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "adjusting cache size");
}

void dbfile_close_handle(struct dbhandle *db)
{
	if(db) {
		/* struct stmts is a named array of sqlite3_stmt*
		 * let's iterate over all unnamed elements and
		 * finalize each of them
		 */
		sqlite3_stmt **stmts = (sqlite3_stmt**)&(db->stmts);

		int len = sizeof(struct stmts) / sizeof(sqlite3_stmt*);
		for (int i = 0; i < len; i++) {
			sqlite3_finalize(stmts[i]);
		}

		sqlite3_close(db->db);
		free(db);
	}
}

int dbfile_begin_trans(sqlite3 *db)
{
	int ret;

	ret = sqlite3_exec(db, "begin transaction", NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "starting transaction");
	return ret;
}

/* Run one statement that returns no rows; print why it failed. */
int dbfile_exec(sqlite3 *db, const char *sql)
{
	int ret = sqlite3_exec(db, sql, NULL, NULL, NULL);

	if (ret)
		perror_sqlite(ret, sql);
	return ret;
}

int dbfile_commit_trans(sqlite3 *db)
{
	int ret;

	ret = sqlite3_exec(db, "commit transaction", NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "committing transaction");
	return ret;
}

/*
 * Copy what the WAL holds into the database, as far as open readers allow.
 * Once all of it is copied, the next write transaction restarts the WAL from
 * its start instead of growing it (#261). A no-op without WAL.
 */
void dbfile_checkpoint(sqlite3 *db)
{
	int ret = sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE,
					    NULL, NULL);

	if (ret && ret != SQLITE_BUSY)	/* busy: another checkpoint runs */
		perror_sqlite(ret, "checkpointing the WAL");
}

int dbfile_abort_trans(sqlite3 *db)
{
	int ret;

	ret = sqlite3_exec(db, "rollback transaction", NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "aborting transaction");
	return ret;
}

int dbfile_group_begin(struct dbhandle *db)
{
	return dbfile_begin_trans(db->db);
}

int dbfile_group_commit(struct dbhandle *db)
{
	return dbfile_commit_trans(db->db);
}

int dbfile_snapshot_begin(struct dbhandle *db)
{
	return dbfile_begin_trans(db->db);
}

int dbfile_snapshot_end(struct dbhandle *db)
{
	return dbfile_commit_trans(db->db);
}

void dbfile_memory_usage(uint64_t *used, uint64_t *highwater)
{
	*highwater = sqlite3_memory_highwater(0);
	*used = sqlite3_memory_used();
}
