/*
 * The scan's batched writer (dbfile_scan.h). Moved here from file_scan.c so
 * the scan drives the hashfile only through scanw_unit(), and the pairing of
 * begin and end is the function's shape rather than a rule every caller keeps.
 */

#include <stdlib.h>
#include <stdatomic.h>
#include <pthread.h>

#include "util.h"
#include "debug.h"
#include "dbfile.h"
#include "dbfile_int.h"
#include "dbfile_scan.h"

/*
 * The unit statements, prepared once per writer. Every file runs two units, so
 * sqlite3_exec() parsing four statement texts per file - under the write lock -
 * cost the scan 8% wall and 18% CPU on a 96k-file tree, all of #274's price.
 */
enum { SP_BEGIN, SP_RELEASE, SP_ROLLBACK, SP_COUNT };
static const char *const sp_sql[SP_COUNT] = {
	"savepoint scan_unit", "release scan_unit", "rollback to scan_unit",
};

/*
 * One take of the write lock by the writer, with DUPEREMOVE_SCAN_STATS: when it
 * began and what in it took time, for the line a slow one prints.
 */
struct writer_hold {
	uint64_t	t0;
	uint64_t	commit_ns;
	uint64_t	ckpt_ns;
	uint64_t	autockpt_ns;
	int		writes0;	/* cache pages written before it */
	int		spills0;
};

struct scan_writer {
	struct dbhandle *db;
	sqlite3_stmt *sp_stmt[SP_COUNT];
	bool trans_open;		/* the batch; write lock */
	double trans_start;		/* when it began; write lock */
	_Atomic bool lost;
	/*
	 * The thread inside scanw_unit(), so a unit opened from within one
	 * aborts instead of hanging on the write lock. Only that thread ever
	 * finds its own id here, so relaxed loads are enough.
	 */
	_Atomic(pthread_t) unit_thread;
	struct scanw_fault fault;
	unsigned int fault_count;	/* write lock */
	/* scanw_units() may share one SAVEPOINT (units_together()). */
	bool units_together;
	/* DUPEREMOVE_SCAN_STATS: NULL when off. Written under the write lock. */
	struct scanw_stats *stats;
	int autockpt_pages;		/* the connection's wal_autocheckpoint */
	uint64_t slow_hold_ns;		/* SCANW_SLOW_HOLD_NS; tests lower it */
	struct writer_hold hold;	/* the current take of the lock */
};

struct scan_writer *scanw_open(char *filename)
{
	struct scan_writer *w = calloc(1, sizeof(*w));

	if (!w)
		return NULL;
	w->db = dbfile_open_scan_writer(filename);
	if (!w->db) {
		free(w);
		return NULL;
	}
	w->units_together = dbfile_subjournal_in_memory();
	return w;
}

void scanw_timing_add(struct scanw_timing *acc, uint64_t ns)
{
	acc->count++;
	acc->total_ns += ns;
	if (ns > acc->max_ns)
		acc->max_ns = ns;
}

/* The connection's count of cache pages written, or of those spilled. */
static int cache_status(struct scan_writer *w, int op)
{
	int cur = 0, hi = 0;

	sqlite3_db_status(w->db->db, op, &cur, &hi, 0);
	return cur;
}

/* A checkpoint found @frames in the WAL. Write lock held. */
static void wal_frames_seen(struct scan_writer *w, uint64_t frames)
{
	if (frames > w->stats->wal_frames_max)
		w->stats->wal_frames_max = frames;
}

/*
 * SQLite's own checkpoint after a COMMIT, which a WAL hook replaces: this one
 * does what the default does (a passive checkpoint once the WAL holds
 * wal_autocheckpoint frames), timed. Write lock held, inside the COMMIT.
 */
static int wal_hook(void *arg, sqlite3 *db, const char *name, int frames)
{
	struct scan_writer *w = arg;
	uint64_t t0, ns;

	if (frames < w->autockpt_pages)
		return SQLITE_OK;
	t0 = mono_ns();
	sqlite3_wal_checkpoint_v2(db, name, SQLITE_CHECKPOINT_PASSIVE, NULL,
				  NULL);
	ns = mono_ns() - t0;
	scanw_timing_add(&w->stats->autocheckpoints, ns);
	w->hold.autockpt_ns += ns;
	wal_frames_seen(w, frames);
	return SQLITE_OK;
}

void scanw_set_stats(struct scan_writer *w, struct scanw_stats *stats)
{
	w->stats = stats;
	w->slow_hold_ns = SCANW_SLOW_HOLD_NS;
	/* 0 or less: SQLite runs none, and installs no hook to replace. */
	w->autockpt_pages = (int)dbfile_query_u64(w->db->db,
						  "PRAGMA wal_autocheckpoint");
	if (w->autockpt_pages > 0)
		sqlite3_wal_hook(w->db->db, wal_hook, w);
}

/* Take the write lock, and with stats start timing the hold. */
static void writer_lock(struct scan_writer *w)
{
	dbfile_lock();
	if (!w->stats)
		return;
	w->hold = (struct writer_hold){
		.t0 = mono_ns(),
		.writes0 = cache_status(w, SQLITE_DBSTATUS_CACHE_WRITE),
		.spills0 = cache_status(w, SQLITE_DBSTATUS_CACHE_SPILL),
	};
}

/*
 * Drop the write lock, taken for @n units named @what. A hold over
 * SCANW_SLOW_HOLD_NS prints what it spent its time on, once the lock is gone:
 * the commits (with SQLite's checkpoints inside them), the listing's
 * checkpoint, and the rest, the units' own work.
 */
static void writer_unlock(struct scan_writer *w, const char *what,
			  unsigned int n)
{
	struct writer_hold h;
	uint64_t held;
	int writes, spills;

	if (!w->stats) {
		dbfile_unlock();
		return;
	}
	h = w->hold;
	held = mono_ns() - h.t0;
	writes = cache_status(w, SQLITE_DBSTATUS_CACHE_WRITE) - h.writes0;
	spills = cache_status(w, SQLITE_DBSTATUS_CACHE_SPILL) - h.spills0;
	if (held >= w->slow_hold_ns)
		w->stats->slow_holds++;
	dbfile_unlock();

	if (held < w->slow_hold_ns)
		return;
	eprintf("scan-stats: write lock held %.3fms by %u %s: commit %.3fms"
		" (autocheckpoint %.3fms), checkpoint %.3fms, units %.3fms;"
		" cache pages written %d (spilled %d)\n",
		held / 1e6, n, what ? what : "unit", h.commit_ns / 1e6,
		h.autockpt_ns / 1e6, h.ckpt_ns / 1e6,
		(held - h.commit_ns - h.ckpt_ns) / 1e6, writes, spills);
}

bool scanw_batch_lost(struct scan_writer *w)
{
	return atomic_load_explicit(&w->lost, memory_order_relaxed);
}

void scanw_set_fault(struct scan_writer *w, const struct scanw_fault *f)
{
	w->fault = *f;
	w->fault_count = 0;
}

/* The injected failure for @step, or 0. Write lock held. */
static int fault_hit(struct scan_writer *w, enum scanw_step step)
{
	if (!w->fault.nth || w->fault.step != step ||
	    ++w->fault_count != w->fault.nth)
		return 0;
	if (w->fault.loses_batch)
		sqlite3_exec(w->db->db, "rollback", NULL, NULL, NULL);
	eprintf("test hook: failing a hashfile write\n");
	return SQLITE_FULL;
}

int scanw_fault_point(struct scan_writer *w)
{
	return fault_hit(w, SCANW_WRITE);
}

/*
 * The open batch is gone. Stop the walk, the listing and the hashing: every
 * file they hold was handed an id from that batch. Write lock held.
 */
static void batch_lost(struct scan_writer *w)
{
	if (sqlite3_get_autocommit(w->db->db) == 0)
		dbfile_abort_trans(w->db->db);
	w->trans_open = false;

	if (atomic_exchange_explicit(&w->lost, true, memory_order_relaxed))
		return;
	eprintf("Error: a write to the hashfile failed and took the files "
		"hashed in the last %.0f seconds with it. Stopping the scan; "
		"the next run hashes them again.\n", COMMIT_INTERVAL_SEC);
}

static int sp_exec(struct scan_writer *w, unsigned int which,
		   enum scanw_step step)
{
	int ret = fault_hit(w, step);

	if (ret)
		return ret;
	if (!w->sp_stmt[which]) {
		ret = sqlite3_prepare_v2(w->db->db, sp_sql[which], -1,
					 &w->sp_stmt[which], NULL);
		if (ret)
			return dbfile_exec(w->db->db, sp_sql[which]);
	}
	ret = sqlite3_step(w->sp_stmt[which]);
	sqlite3_reset(w->sp_stmt[which]);
	if (ret == SQLITE_DONE)
		return 0;
	eprintf("Database error %d while running \"%s\": %s\n", ret,
		sp_sql[which], sqlite3_errstr(ret));
	return ret;
}

/* Open a unit, and the batch under it if none is open. Write lock held. */
static int unit_begin(struct scan_writer *w)
{
	int ret;

	if (scanw_batch_lost(w))
		return -1;

	if (!w->trans_open) {
		ret = fault_hit(w, SCANW_BEGIN);
		if (!ret)
			ret = dbfile_begin_trans(w->db->db);
		if (ret)
			return ret;
		w->trans_open = true;
		w->trans_start = elapsed_seconds();
	}

	return sp_exec(w, SP_BEGIN, SCANW_SAVEPOINT);
}

/* Commit the batch, if one is open. Write lock held, no unit open. */
static int batch_commit(struct scan_writer *w)
{
	int ret;

	if (!w->trans_open)
		return 0;

	ret = fault_hit(w, SCANW_COMMIT);
	if (!ret) {
		uint64_t t0 = w->stats ? mono_ns() : 0;

		ret = dbfile_commit_trans(w->db->db);
		if (w->stats) {
			uint64_t ns = mono_ns() - t0;

			scanw_timing_add(&w->stats->commits, ns);
			w->hold.commit_ns += ns;
		}
	}
	w->trans_open = false;
	if (ret)
		batch_lost(w);
	return ret;
}

/*
 * Keep the unit's writes, and commit the batch when @commit asks or it has been
 * open COMMIT_INTERVAL_SEC. Write lock held.
 */
static int unit_end(struct scan_writer *w, bool commit)
{
	int ret = sp_exec(w, SP_RELEASE, SCANW_RELEASE);

	if (ret) {
		batch_lost(w);
		return ret;
	}
	if (commit || (w->trans_open &&
		       elapsed_seconds() - w->trans_start >= COMMIT_INTERVAL_SEC))
		return batch_commit(w);
	return 0;
}

/*
 * Drop the unit's writes and keep the rest of the batch. If SQLite has rolled
 * the whole transaction back by itself, the batch is lost. Write lock held.
 */
static void unit_abort(struct scan_writer *w)
{
	if (sp_exec(w, SP_ROLLBACK, SCANW_ROLLBACK) ||
	    sp_exec(w, SP_RELEASE, SCANW_RELEASE) ||
	    sqlite3_get_autocommit(w->db->db))
		batch_lost(w);
}

/* One unit of a scanw_units() run. Write lock held. */
static int unit_run(struct scan_writer *w, const struct scanw_ops *ops,
		    void *arg)
{
	int ret = ops->locked ? ops->locked(w->db, arg) : 0;

	if (!ret)
		ret = unit_begin(w);
	if (!ret) {
		ret = ops->work(w->db, arg);
		if (ret)
			unit_abort(w);
		else
			ret = unit_end(w, ops->commit);
	}
	return ret;
}

/*
 * The @n units of a scanw_units() run under one SAVEPOINT, not one each: a
 * unit's SAVEPOINT and RELEASE, the sub-journal copy of every page it changes
 * and the journal's buffer were ~1 us of each new file's write (8% of the
 * hold; .claude/rules/hashfile-sqlite.md). Only while the sub-journal of a
 * whole batch stays in memory (dbfile_init()): spilled to a file, every page
 * it copies is a pwrite() under the write lock.
 *
 * True when that settled them: every unit kept (or declined by ops->locked),
 * or the batch lost. False when they must run one at a time: the savepoint
 * did not open, or a unit's work failed, which rolled back the writes of the
 * units before it too. Then they run again from the first, each its own unit,
 * so the failure drops its own unit only, and the fault seam counts as it
 * would have without this try. Write lock held.
 */
static bool units_together(struct scan_writer *w, const struct scanw_ops *ops,
			   void *args, size_t size, unsigned int n, int *ret)
{
	unsigned int fault_count = w->fault_count;
	int declined = 0;

	if (unit_begin(w)) {
		w->fault_count = fault_count;
		return false;
	}

	for (unsigned int i = 0; i < n; i++) {
		void *arg = (char *)args + i * size;
		int r = ops->locked ? ops->locked(w->db, arg) : 0;

		if (r) {
			if (!declined)
				declined = r;
			continue;
		}
		r = ops->work(w->db, arg);
		if (!r)
			continue;
		unit_abort(w);
		if (scanw_batch_lost(w)) {
			*ret = declined ? declined : r;
			return true;
		}
		w->fault_count = fault_count;
		return false;
	}

	*ret = unit_end(w, false);
	if (declined)
		*ret = declined;
	return true;
}

int scanw_units(struct scan_writer *w, const struct scanw_ops *ops, void *args,
		size_t size, unsigned int n)
{
	pthread_t self = pthread_self();
	int ret = 0;

	abort_on(pthread_equal(atomic_load_explicit(&w->unit_thread,
						    memory_order_relaxed),
			       self));

	writer_lock(w);
	atomic_store_explicit(&w->unit_thread, self, memory_order_relaxed);

	bool done = n > 1 && !ops->commit && w->units_together &&
		    units_together(w, ops, args, size, n, &ret);

	for (unsigned int i = 0; !done && i < n; i++) {
		int r = unit_run(w, ops, (char *)args + i * size);

		if (!ret)
			ret = r;
	}

	atomic_store_explicit(&w->unit_thread, (pthread_t)0,
			      memory_order_relaxed);
	writer_unlock(w, ops->name, n);
	return ret;
}

int scanw_unit(struct scan_writer *w, const struct scanw_ops *ops, void *arg)
{
	return scanw_units(w, ops, arg, 0, 1);
}

void scanw_checkpoint(struct scan_writer *w)
{
	uint64_t t0;
	int frames;

	writer_lock(w);
	batch_commit(w);
	t0 = w->stats ? mono_ns() : 0;
	frames = dbfile_checkpoint(w->db->db);
	if (w->stats) {
		uint64_t ns = mono_ns() - t0;

		scanw_timing_add(&w->stats->checkpoints, ns);
		w->hold.ckpt_ns += ns;
		wal_frames_seen(w, frames);
	}
	writer_unlock(w, "wal-checkpoint", 1);
}

bool scanw_close(struct scan_writer *w)
{
	bool lost;

	if (!w)
		return false;

	writer_lock(w);
	batch_commit(w);
	if (w->stats) {
		w->stats->cache_writes = cache_status(w,
						      SQLITE_DBSTATUS_CACHE_WRITE);
		w->stats->cache_spills = cache_status(w,
						      SQLITE_DBSTATUS_CACHE_SPILL);
	}
	writer_unlock(w, "final commit", 1);

	/* Before the close, or it fails as busy. */
	for (unsigned int i = 0; i < SP_COUNT; i++)
		sqlite3_finalize(w->sp_stmt[i]);
	dbfile_close_handle(w->db);
	lost = scanw_batch_lost(w);
	free(w);
	return lost;
}
