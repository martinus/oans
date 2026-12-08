#ifndef	__DBFILE_SCAN_H__
#define	__DBFILE_SCAN_H__

/*
 * The scan's batched writer.
 *
 * Every hashfile write is serialized behind the write lock (dbfile_lock()):
 * our sqlite connections use SQLITE_OPEN_NOMUTEX and WAL only permits a single
 * writer. Committing one transaction per file therefore dominates the scan of
 * a large tree - each commit forces its own WAL frames and fcntl locking,
 * funnelled through that single writer, and extra io-threads just pile up on
 * the lock.
 *
 * So the scan routes every write (the file-record upsert while listing and the
 * hash store while csumming) through one dedicated connection and keeps a
 * single transaction open across many files, committing once it has been open
 * COMMIT_INTERVAL_SEC. Reads keep using their own connections, so read
 * concurrency is unchanged.
 *
 * Writes happen only in *units*, through scanw_unit() - one file's row, one
 * flush of its block hashes, one checkpoint - and each runs inside a SAVEPOINT
 * (#274). A failed unit rolls back only itself: the transaction holds every
 * file written in the last ~10 s, and the ids of those rows are already queued
 * for hashing, so rolling the whole batch back used to leave workers writing
 * hashes against ids that were gone, or that the next insert reused for
 * another file. scanw_unit() holds the write lock for the whole unit (and
 * scanw_units() across several, one after the other), so units never
 * interleave and the savepoint stack is at most one deep.
 *
 * Sometimes the batch is lost anyway: a failed COMMIT, or an error such as
 * SQLITE_FULL or SQLITE_IOERR, after which SQLite may roll back the whole
 * transaction by itself. The queued ids are then stale and nothing can make
 * them right, so the scan stops (scanw_batch_lost()) and the run fails.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct dbhandle;
struct scan_writer;

#define COMMIT_INTERVAL_SEC	10.0

/* A writer on its own connection to @filename (NULL: the in-memory one). */
struct scan_writer *scanw_open(char *filename);

/*
 * Commit the open batch and close the writer. Call while no other thread uses
 * it. Returns whether the batch was ever lost.
 */
bool scanw_close(struct scan_writer *w);

/* One unit, for scanw_unit(). */
struct scanw_ops {
	/*
	 * Optional. Runs once the write lock is held, before the unit opens,
	 * on the writer's connection: it sees the open batch. Nonzero declines
	 * the unit, and scanw_unit() returns that value.
	 */
	int (*locked)(struct dbhandle *db, void *arg);
	/*
	 * The unit's writes. Nonzero rolls back what it wrote, and only that,
	 * and scanw_unit() returns that value. scanw_units() may run it twice
	 * for the same arg (a failure of another unit rolled the first run
	 * back), so it must leave what it writes from as it found it.
	 */
	int (*work)(struct dbhandle *db, void *arg);
	/*
	 * Commit the batch with this unit, rather than on the interval: a
	 * checkpoint still in an open transaction protects nothing (#159).
	 */
	bool commit;
	/* What the unit writes, for DUPEREMOVE_SCAN_STATS' stall lines. */
	const char *name;
};

/*
 * Take the write lock, run ops->locked, open a unit (and the batch under it,
 * if none is open), run ops->work, then keep or roll back the unit by its
 * return, commit the batch when it is due, and drop the lock. Every unit ends;
 * no caller writes a begin/end pair.
 *
 * Returns 0 when the unit's writes are in the batch; otherwise the first
 * nonzero of ops->locked, -1 for a lost batch, the SQLite error that opened or
 * closed the unit, or ops->work. A unit inside a unit aborts the run: the write
 * lock is not recursive, so it would otherwise hang.
 */
int scanw_unit(struct scan_writer *w, const struct scanw_ops *ops, void *arg);

/*
 * scanw_unit() for each of the @n args at @args, @size bytes apart, in order,
 * under one take of the write lock: the scan's listing writes its file rows
 * this way, so it does not queue behind the csum workers once per file, and
 * each csum worker its finished files' final units (scan_hash.c). Each
 * is its own unit, kept or rolled back alone. They share one SAVEPOINT while
 * none fails, and the batch may commit after them when it is due; when one
 * fails, the others' writes are rolled back with it and every unit runs again
 * alone, one SAVEPOINT each, so only the failed one is dropped (ops->locked
 * and ops->work run twice). A commit unit (ops->commit) always runs alone, and
 * the batch may commit between two of them. Once the batch is lost, no later
 * unit's work runs: each returns -1, as scanw_unit() would.
 *
 * Returns 0 when every unit was kept, else the first nonzero scanw_unit()
 * would have returned; the args say which (each unit's work sets its own).
 */
int scanw_units(struct scan_writer *w, const struct scanw_ops *ops, void *args,
		size_t size, unsigned int n);

/*
 * Commit the batch, then checkpoint the WAL. The listing calls it between two
 * read snapshots, while it holds none (#261). Takes the write lock.
 */
void scanw_checkpoint(struct scan_writer *w);

/* A write failed and took the batch with it; the scan stops. Any thread. */
bool scanw_batch_lost(struct scan_writer *w);

/*
 * Fault seam, for tests. The @nth time step @step runs, it fails with
 * SQLITE_FULL instead, as a full disk would; with @loses_batch it first rolls
 * the whole transaction back, as SQLite may by itself on SQLITE_FULL or
 * SQLITE_IOERR. SCANW_WRITE is no step of the writer's own: it fails at the
 * scanw_fault_point() a unit's work calls. DUPEREMOVE_WRITE_FAIL_AT is
 * SCANW_WRITE at the final write of the Nth file to finish hashing.
 * scanw_units() counts a batch's shared SAVEPOINT and RELEASE once; when it
 * goes back to one unit at a time, it rewinds the count, so the failure lands
 * on the same unit again, as a real one would.
 */
enum scanw_step {
	SCANW_BEGIN,		/* BEGIN of the batch */
	SCANW_SAVEPOINT,	/* opening a unit */
	SCANW_WRITE,		/* scanw_fault_point() */
	SCANW_RELEASE,		/* keeping a unit */
	SCANW_ROLLBACK,		/* rolling a unit back */
	SCANW_COMMIT,		/* COMMIT of the batch */
};

struct scanw_fault {
	enum scanw_step step;
	unsigned int nth;	/* 1-based; 0 injects nothing */
	bool loses_batch;
};

void scanw_set_fault(struct scan_writer *w, const struct scanw_fault *f);

/* Within a unit's work: 0, or the injected SCANW_WRITE failure. */
int scanw_fault_point(struct scan_writer *w);

/*
 * Where the writer's time under the write lock goes (DUPEREMOVE_SCAN_STATS):
 * each COMMIT of the batch, each checkpoint the listing asks for
 * (scanw_checkpoint()), and each checkpoint SQLite runs by itself inside a
 * COMMIT once the WAL holds wal_autocheckpoint pages. An autocheckpoint is
 * inside its commit, so its time counts in both.
 */
struct scanw_timing {
	uint64_t	count;
	uint64_t	total_ns;
	uint64_t	max_ns;
};

/* acc gains one event of @ns. */
void scanw_timing_add(struct scanw_timing *acc, uint64_t ns);

struct scanw_stats {
	struct scanw_timing	commits;
	struct scanw_timing	checkpoints;	/* scanw_checkpoint() */
	struct scanw_timing	autocheckpoints;
	/*
	 * The largest WAL either kind of checkpoint found, in frames. Not a
	 * sum: SQLite counts a frame as checkpointed again in every later
	 * checkpoint of the same WAL.
	 */
	uint64_t		wal_frames_max;
	/* Holds over SCANW_SLOW_HOLD_NS; each printed a line. */
	uint64_t		slow_holds;
	/*
	 * Pages of the writer's cache written out, all and those spilled in
	 * the middle of a transaction (a full cache), as of the close.
	 */
	int			cache_writes;
	int			cache_spills;
};

/* A hold of the write lock this long prints a line saying what held it. */
#define SCANW_SLOW_HOLD_NS	(50 * 1000000ULL)

/*
 * Count into @stats from now on, until the close, and print a line for every
 * hold of the write lock over SCANW_SLOW_HOLD_NS. Before any unit runs; the
 * writer writes @stats under the write lock, so read it after scanw_close().
 */
void scanw_set_stats(struct scan_writer *w, struct scanw_stats *stats);

#endif	/* __DBFILE_SCAN_H__ */
