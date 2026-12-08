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
};

struct scan_writer *scanw_open(char *filename)
{
	struct scan_writer *w = calloc(1, sizeof(*w));

	if (!w)
		return NULL;
	w->db = dbfile_open_handle(filename);
	if (!w->db) {
		free(w);
		return NULL;
	}
	return w;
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
	if (!ret)
		ret = dbfile_commit_trans(w->db->db);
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

int scanw_units(struct scan_writer *w, const struct scanw_ops *ops, void *args,
		size_t size, unsigned int n)
{
	pthread_t self = pthread_self();
	int ret = 0;

	abort_on(pthread_equal(atomic_load_explicit(&w->unit_thread,
						    memory_order_relaxed),
			       self));

	dbfile_lock();
	atomic_store_explicit(&w->unit_thread, self, memory_order_relaxed);

	for (unsigned int i = 0; i < n; i++) {
		int r = unit_run(w, ops, (char *)args + i * size);

		if (!ret)
			ret = r;
	}

	atomic_store_explicit(&w->unit_thread, (pthread_t)0,
			      memory_order_relaxed);
	dbfile_unlock();
	return ret;
}

int scanw_unit(struct scan_writer *w, const struct scanw_ops *ops, void *arg)
{
	return scanw_units(w, ops, arg, 0, 1);
}

void scanw_checkpoint(struct scan_writer *w)
{
	dbfile_lock();
	batch_commit(w);
	dbfile_checkpoint(w->db->db);
	dbfile_unlock();
}

bool scanw_close(struct scan_writer *w)
{
	bool lost;

	if (!w)
		return false;

	dbfile_lock();
	batch_commit(w);
	dbfile_unlock();

	/* Before the close, or it fails as busy. */
	for (unsigned int i = 0; i < SP_COUNT; i++)
		sqlite3_finalize(w->sp_stmt[i]);
	dbfile_close_handle(w->db);
	lost = scanw_batch_lost(w);
	free(w);
	return lost;
}
