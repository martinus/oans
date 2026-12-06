/*
 * file_scan.c
 *
 * Implementation of file scan and checksum phase.
 *
 * Copyright (C) 2014 SUSE.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * Authors: Mark Fasheh <mfasheh@suse.de>
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <limits.h>
#include <fcntl.h>
#include <assert.h>
#include <unistd.h>
#include <stdio.h>
#include <dirent.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <linux/limits.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <inttypes.h>
#include <linux/magic.h>
#include <sys/statfs.h>
#include <blkid/blkid.h>
#include <libmount/libmount.h>
#include <sys/sysmacros.h>
#include <uuid/uuid.h>
#include <stdatomic.h>
#include <signal.h>

#include <glib.h>

#include "csum.h"
#include "test_hooks.h"
#include "hash-tree.h"
#include "btrfs-util.h"
#include "ioctl.h"
#include "debug.h"
#include "file_scan.h"
#include "interrupt.h"
#include "dbfile.h"
/*
 * Private to the hashfile layer: the scan writer below still drives its SQLite
 * connection itself. Moving the scan writer into the hashfile layer removes
 * this include.
 */
#include "dbfile_int.h"
#include "util.h"
#include "term.h"
#include "opt.h"
#include "fiemap.h"
#include "dedupe.h"
#include "progress.h"
#include "longpath.h"
#include "glob.h"

/* This is not in linux/magic.h */
#ifndef	XFS_SB_MAGIC
#define	XFS_SB_MAGIC		0x58465342	/* 'XFSB' */
#endif

/*
 * --exclude patterns, gitignore-style (see glob.h). Built up by
 * add_exclude_pattern() during option parsing and hashfile replay, compiled
 * once in filescan_init() before any walker thread exists, then read-only for
 * the rest of the run.
 */
static struct glob_set *excludes;

unsigned int dedupe_seq = 0;

static int __scan_file(char *path, struct dbhandle *db, struct statx *st);
static bool fs_dedupe_probe_settled(const char *path,
				    const struct statx *st);
static bool seen_inode(uint64_t ino, uint64_t subvol);
static void mark_inode_seen(uint64_t ino, uint64_t subvol);
static void mark_file_seen(int64_t id);
static void seed_checkpointed_files(struct dbhandle *db);
struct buffer;
static void csum_whole_file(struct file_to_scan *file, struct buffer *buffer,
			    struct pscan_thread *tprogress);

/*
 * Scan work queue — approximate longest-processing-time-first (LPT) dispatch.
 *
 * Files are queued as the walk discovers them and hashing starts immediately,
 * exactly as before, but a free csum thread always takes work from the largest
 * non-empty size class first. That keeps every thread busy and avoids the
 * failure mode where a huge file happens to be the last thing left and hashes
 * single-threaded while the other threads sit idle.
 *
 * Rather than order files exactly, they are bucketed by size on a log scale:
 * bucket 0 is everything <1 MiB, then one bucket per power of two above that
 * (1 MiB, 2 MiB, 4 MiB, …). Each bucket is an intrusive FIFO (walk order
 * preserved within a class) and a 64-bit occupancy bitmask names the non-empty
 * buckets, so both push and pop are O(1): pop finds the top bucket with a single
 * count-leading-zeros on the mask, never a scan over buckets. A huge file sits
 * alone in a high bucket and is therefore dispatched first; the only slack vs
 * exact LPT is the <2× size spread within one bucket, which does not matter for
 * the idle-tail we are avoiding. On a tree of only small files everything lands
 * in bucket 0 and this degrades to plain FIFO at zero cost.
 */
/*
 * Files smaller than the floor all share bucket 0. Below this size, ordering by
 * size can't help makespan (a sub-floor file hashes in well under a millisecond,
 * so it is never the straggler LPT avoids) and keeping them in one FIFO
 * preserves walk-order read locality. Above the floor: one bucket per power of
 * two. Raise the floor to reorder fewer files; lower it only for a measured
 * reason.
 */
#define SCAN_BUCKET_FLOOR_LOG2 20	/* 1 MiB */
#define SCAN_NBUCKETS 64		/* bucket 0 plus one per power of two; fits a u64 mask */

/* Index of the highest set bit; x must be non-zero. */
static inline unsigned highest_set_bit(uint64_t x)
{
	return 63 - __builtin_clzll(x);
}

static inline unsigned scan_bucket(uint64_t size)
{
	if (size < (1ULL << SCAN_BUCKET_FLOOR_LOG2))	/* below the floor -> bucket 0 */
		return 0;
	/* size >= floor here, so highest_set_bit's precondition holds */
	return highest_set_bit(size) - (SCAN_BUCKET_FLOOR_LOG2 - 1); /* floor->1, 2*floor->2, ... */
}

/*
 * A uint64_t size has its top bit at position <= 63, so the largest possible
 * bucket is 63 - (SCAN_BUCKET_FLOOR_LOG2 - 1). It must index the head/tail
 * arrays and fit the u64 occupancy mask; this guards the invariant if the floor
 * or bucket count change.
 */
_Static_assert(63 - (SCAN_BUCKET_FLOOR_LOG2 - 1) < SCAN_NBUCKETS,
	       "largest scan bucket must fit SCAN_NBUCKETS");

struct scan_workq {
	GMutex lock;
	GCond cond;			/* signalled on push and on drain */
	struct file_to_scan *head[SCAN_NBUCKETS];	/* per-bucket FIFO */
	struct file_to_scan *tail[SCAN_NBUCKETS];
	uint64_t occupied;		/* bit b set iff bucket b is non-empty */
	GThread **workers;
	unsigned int nworkers;
	bool draining;			/* no more pushes; drain, then workers exit */
};
static struct scan_workq scan_workq;

/*
 * Diagnostic counters for the csum work queue (DUPEREMOVE_SCAN_STATS). pops
 * counts every file a worker dequeued; empty_waits counts the pops that found
 * the queue empty and had to block for the single __scan_file() consumer to
 * feed them. A high empty_waits:pops ratio means the workers are starved by the
 * serial producer (batching their commits would not help); a low one means
 * they are kept busy and any stalls are elsewhere (e.g. the write lock).
 */
static _Atomic uint64_t scan_pop_total, scan_pop_empty_waits;

/*
 * Per-file overhead vs byte-proportional hash time (DUPEREMOVE_SCAN_STATS).
 * Their ratio is the ideal ETA file weight B = (overhead/file)/(hash/byte),
 * for checking the fixed weight against real storage (see report_scan_stats).
 */
static _Atomic uint64_t scan_overhead_ns, scan_hash_ns, scan_hashed_files,
			scan_hashed_bytes;

void filescan_get_eta_calibration(uint64_t *overhead_ns, uint64_t *hash_ns,
				  uint64_t *files, uint64_t *bytes)
{
	*overhead_ns = atomic_load(&scan_overhead_ns);
	*hash_ns = atomic_load(&scan_hash_ns);
	*files = atomic_load(&scan_hashed_files);
	*bytes = atomic_load(&scan_hashed_bytes);
}

/*
 * Scan-phase skip accounting (#145). Relaxed ordering is fine: the walkers only
 * ever increment, and the totals are read once, after the walk has joined.
 */
static _Atomic uint64_t scan_skips[SCAN_SKIP__COUNT];

static const struct {
	const char *key;
	const char *desc;
	bool is_error;
} skip_info[SCAN_SKIP__COUNT] = {
	[SCAN_SKIP_PERMISSION]	  = { "permission",	"permission denied",	true  },
	[SCAN_SKIP_UNREADABLE]	  = { "unreadable",	"unreadable",		true  },
	[SCAN_SKIP_PATH_TOO_LONG] = { "path_too_long",	"path too long",	true  },
	[SCAN_SKIP_UNSUPPORTED_FS]= { "unsupported_fs",	"unsupported filesystem", true },
	[SCAN_SKIP_EXCLUDED]	  = { "excluded",	"excluded",		false },
	[SCAN_SKIP_TOO_SMALL]	  = { "too_small",	"below --min-filesize",	false },
	[SCAN_SKIP_TOO_LARGE]	  = { "too_large",	"above --max-filesize",	false },
	[SCAN_SKIP_NOT_REGULAR]	  = { "not_regular",	"not a regular file",	false },
	[SCAN_SKIP_READONLY_SUBVOL] = { "readonly_subvol",
					"read-only subvolume",		false },
	[SCAN_SKIP_CHANGED]	  = { "changed",	"changed while hashing", false },
};

bool scan_skip_is_error(enum scan_skip_bucket b)
{
	return skip_info[b].is_error;
}

const char *scan_skip_key(enum scan_skip_bucket b)
{
	return skip_info[b].key;
}

const char *scan_skip_desc(enum scan_skip_bucket b)
{
	return skip_info[b].desc;
}

void filescan_count_skip(enum scan_skip_bucket b)
{
	atomic_fetch_add_explicit(&scan_skips[b], 1, memory_order_relaxed);
}

void filescan_count_errno_skip(int err)
{
	filescan_count_skip((err == EACCES || err == EPERM)
			    ? SCAN_SKIP_PERMISSION : SCAN_SKIP_UNREADABLE);
}

void filescan_get_skips(uint64_t out[SCAN_SKIP__COUNT])
{
	for (unsigned int i = 0; i < SCAN_SKIP__COUNT; i++)
		out[i] = atomic_load_explicit(&scan_skips[i], memory_order_relaxed);
}

static void scan_workq_push(struct file_to_scan *file);
static void scan_workq_start(unsigned int nworkers);
static void scan_workq_drain(void);

/*
 * Scan-phase batched writer.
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
 * single transaction open across many files, committing once every
 * WRITE_BATCH_FILES. Reads keep using their own connections, so read
 * concurrency is unchanged.
 *
 * scan_write_{begin,end,abort}() must be called with the write lock held.
 * scan_writer_{open,close}() bracket the scan while no worker is running.
 *
 * Each begin..end/abort pair is one *unit* - one file's row, one flush of its
 * block hashes, one checkpoint - and runs inside a SAVEPOINT (#274). A failed
 * unit rolls back only itself: the transaction holds every file written in the
 * last ~10 s, and the ids of those rows are already queued for hashing, so
 * rolling the whole batch back used to leave workers writing hashes against
 * ids that were gone, or that the next insert reused for another file. The
 * write lock is held for the whole unit, so units never interleave and the
 * savepoint stack is at most one deep.
 *
 * Sometimes the batch is lost anyway: a failed COMMIT, or an error such as
 * SQLITE_FULL or SQLITE_IOERR, after which SQLite may roll back the whole
 * transaction by itself. The queued ids are then stale and nothing can make
 * them right, so the scan stops (batch_lost()) and the run fails.
 */
#define COMMIT_INTERVAL_SEC	10.0
static struct dbhandle *scan_writer;
static bool scan_trans_open;
static bool scan_unit_open;
static _Atomic bool scan_batch_lost;
static double scan_write_start;
static struct dbhandle *scan_read_db;	/* listing handle whose reads we batch */
static bool scan_read_open;
static double scan_read_start;

static int scan_writer_open(void)
{
	scan_writer = dbfile_open_handle(options.hashfile);
	return scan_writer ? 0 : -1;
}

/*
 * The open batch is gone. Stop the walk, the listing and the hashing: every
 * file they hold was handed an id from that batch. Write lock held.
 */
static void batch_lost(void)
{
	if (sqlite3_get_autocommit(scan_writer->db) == 0)
		dbfile_abort_trans(scan_writer->db);
	scan_trans_open = false;
	scan_unit_open = false;

	if (atomic_exchange_explicit(&scan_batch_lost, true,
				     memory_order_relaxed))
		return;
	eprintf("Error: a write to the hashfile failed and took the files "
		"hashed in the last %.0f seconds with it. Stopping the scan; "
		"the next run hashes them again.\n", COMMIT_INTERVAL_SEC);
}

bool filescan_batch_lost(void)
{
	return atomic_load_explicit(&scan_batch_lost, memory_order_relaxed);
}

/*
 * The unit statements, prepared once per writer. Every file runs two units, so
 * sqlite3_exec() parsing four statement texts per file - under the write lock -
 * cost the scan 8% wall and 18% CPU on a 96k-file tree, all of #274's price.
 */
enum { SP_BEGIN, SP_RELEASE, SP_ROLLBACK, SP_COUNT };
static const char *const sp_sql[SP_COUNT] = {
	"savepoint scan_unit", "release scan_unit", "rollback to scan_unit",
};
static sqlite3_stmt *sp_stmt[SP_COUNT];

static int scan_exec(unsigned int which)
{
	int ret;

	if (!sp_stmt[which]) {
		ret = sqlite3_prepare_v2(scan_writer->db, sp_sql[which], -1,
					 &sp_stmt[which], NULL);
		if (ret)
			return dbfile_exec(scan_writer->db, sp_sql[which]);
	}
	ret = sqlite3_step(sp_stmt[which]);
	sqlite3_reset(sp_stmt[which]);
	if (ret == SQLITE_DONE)
		return 0;
	eprintf("Database error %d while running \"%s\": %s\n", ret,
		sp_sql[which], sqlite3_errstr(ret));
	return ret;
}

static void scan_exec_free(void)
{
	for (unsigned int i = 0; i < SP_COUNT; i++) {
		sqlite3_finalize(sp_stmt[i]);
		sp_stmt[i] = NULL;
	}
}

/*
 * Open a write unit, and the batch transaction under it if none is open. Call
 * with the write lock held, and end it with scan_write_end(),
 * scan_write_flush() or scan_write_abort().
 */
static int scan_write_begin(void)
{
	int ret;

	if (filescan_batch_lost())
		return -1;
	abort_on(scan_unit_open);

	if (!scan_trans_open) {
		ret = dbfile_begin_trans(scan_writer->db);
		if (ret)
			return ret;
		scan_trans_open = true;
		scan_write_start = elapsed_seconds();
	}

	ret = scan_exec(SP_BEGIN);
	if (ret)
		return ret;
	scan_unit_open = true;
	return 0;
}

/* Keep the open unit's writes. Write lock held. */
static int scan_unit_release(void)
{
	int ret;

	if (!scan_unit_open)
		return 0;
	scan_unit_open = false;
	ret = scan_exec(SP_RELEASE);
	if (ret)
		batch_lost();
	return ret;
}

/* Close the open unit and commit the batch. Call with the write lock held. */
static int scan_write_flush(void)
{
	int ret = scan_unit_release();

	if (ret || !scan_trans_open)
		return ret;

	ret = dbfile_commit_trans(scan_writer->db);
	scan_trans_open = false;
	if (ret)
		batch_lost();
	return ret;
}

/*
 * Close the open unit, and commit the batch once it has been open
 * COMMIT_INTERVAL_SEC. Call with the write lock held.
 */
static int scan_write_end(void)
{
	int ret = scan_unit_release();

	if (ret)
		return ret;
	if (scan_trans_open && elapsed_seconds() - scan_write_start >= COMMIT_INTERVAL_SEC)
		return scan_write_flush();
	return 0;
}

/*
 * Drop the open unit's writes and keep the rest of the batch. If SQLite has
 * rolled the whole transaction back by itself, the batch is lost. Call with
 * the write lock held.
 */
static void scan_write_abort(void)
{
	if (!scan_unit_open)
		return;
	scan_unit_open = false;

	if (scan_exec(SP_ROLLBACK) ||
	    scan_exec(SP_RELEASE) ||
	    sqlite3_get_autocommit(scan_writer->db))
		batch_lost();
}

/*
 * End the listing read transaction if one is open, then commit the write batch
 * and checkpoint while no snapshot is open.
 *
 * An open snapshot pins the WAL (#261): a checkpoint cannot copy frames past
 * it, and the WAL restarts from its start only once a checkpoint has copied all
 * of it. A new snapshot taken at once always lags the last commit, so without
 * this gap no checkpoint would ever copy everything, and the WAL would only
 * grow. Listing thread only, without the write lock.
 */
static void scan_read_flush(void)
{
	if (!scan_read_open)
		return;
	dbfile_commit_trans(scan_read_db->db);
	scan_read_open = false;

	dbfile_lock();
	scan_write_flush();
	dbfile_checkpoint(scan_writer->db);
	dbfile_unlock();
}

/* Seconds until the listing read transaction is due for a refresh. */
static double scan_read_left(double now)
{
	return scan_read_start + COMMIT_INTERVAL_SEC - now;
}

/*
 * Keep one read transaction open across the per-file change-detection lookups,
 * refreshed on the COMMIT_INTERVAL_SEC cadence. Listing thread only. This runs
 * only when a file arrives: walk_fileq_pop() and the end of the walk end the
 * snapshot when none does.
 */
static void scan_read_tick(struct dbhandle *db)
{
	double now = elapsed_seconds();

	scan_read_db = db;
	if (scan_read_left(now) <= 0)
		scan_read_flush();
	if (!scan_read_open && dbfile_begin_trans(db->db) == 0) {
		scan_read_open = true;
		scan_read_start = now;
	}
}

/* Flush and drop the writer. Call while no worker thread is running. */
static void scan_writer_close(void)
{
	if (!scan_writer)
		return;

	dbfile_lock();
	scan_write_flush();
	dbfile_unlock();

	scan_exec_free();	/* before the close, or it fails as busy */
	dbfile_close_handle(scan_writer);
	scan_writer = NULL;
}

/*
 * Per-worker streaming read buffer (each scan worker owns one struct buffer,
 * reused across files). Files larger than this are read in successive passes, so
 * the size only trades read() syscall count against memory: at --io-threads=8
 * the old 8 MiB cost 64 MiB of resident buffers on large-file trees. 1 MiB
 * saturates sequential read throughput (the scan is I/O/metadata-bound) while
 * cutting that to 8 MiB. Measured perf-neutral; see scripts/bench.py (--rss).
 */
#define READ_BUF_LEN (1*1024*1024) // 1MB

struct buffer {
	char *buf;
	size_t size; /* Size of buf */

	/*
	 * Data has been processed up to this offset
	 * Whatever is afterward should be move at the begining of buf
	 * and not thrown away.
	 */
	size_t dl_offset;

	/* Size of the unprocessed data left in the buf */
	size_t dl_len;

	/* Set to true if the buffer is zeroed */
	bool faked;
};

/*
 * A structure to keep our file hashes before committing them
 * to the hash table
 * extents_count and blocks_count are the size of the allocated arrays
 * extents_index and blocks_index are the index of the next free entries
 */
/*
 * Cap on the block digests held in memory for one file (#161).
 *
 * Block hashes are write-only while a file is being scanned: each is filled
 * once, in file order, and then only serialized to the database. Holding all of
 * them meant one 8 TiB file at -b 4K needed ~48 GiB of anonymous memory
 * (2^31 blocks x 24 bytes) purely as a staging buffer, which is an OOM rather
 * than a slowdown.
 *
 * So the array is a bounded ring: once it fills, the batch is flushed to the
 * hashfile and reused. 64Ki entries is 1.5 MiB of struct block_csum, and even
 * at the 4K minimum blocksize that is 256 MiB of file data per flush - rare
 * enough that the extra lock acquisitions do not matter, while the memory is
 * now flat in file size instead of linear.
 *
 * Only reached with --dedupe-options=partial; block hashing is off by default.
 */
#define BLOCK_BATCH_MAX		(64U * 1024)

/*
 * Test hook only: DUPEREMOVE_BLOCK_BATCH lowers the cap so the flush path is
 * reachable without writing a multi-hundred-GB file. Read once, on the main
 * thread in filescan_init(), before any worker exists - so the workers see a
 * constant and need no synchronisation. Unset (the default) is unchanged
 * behaviour.
 */
static unsigned int block_batch_max = BLOCK_BATCH_MAX;

/*
 * How much of one file is hashed between checkpoints (#159).
 *
 * A checkpoint costs a commit of the hashes gathered since the last one plus a
 * few hundred bytes of running-checksum state, so it is only worth taking when
 * the work it protects is worth far more than that. At 1 GiB a checkpoint is
 * seconds of reading on any storage oans runs on, and a file small enough never
 * to reach one is a file that was never at risk: rehashing it costs less than
 * the checkpoint would have.
 *
 * The bound this buys is on *lost work*, not on file size - a 1 TiB file
 * interrupted at 900 GiB resumes having lost at most this much.
 */
#define CHECKPOINT_INTERVAL_BYTES	(1ULL << 30)

/*
 * Test hooks, read once on the main thread in filescan_init() (see
 * DUPEREMOVE_BLOCK_BATCH above for why that is enough synchronisation).
 *
 * DUPEREMOVE_CHECKPOINT_BYTES lowers the interval so resume is reachable
 * without a multi-gigabyte file. DUPEREMOVE_CHECKPOINT_STOP abandons a file
 * after that many checkpoints, which is what an interrupted run leaves behind -
 * deterministically, where racing a real signal against a read is not.
 *
 * DUPEREMOVE_CHECKPOINT_PAUSE stops the whole process (SIGSTOP) at that many
 * checkpoints into a file, once the walk has ended, and SIGCONT resumes the
 * hashing. It holds a run in the middle of a large file after the listing is
 * done, so a test can look at the hashfile as the run leaves it there (#261).
 */
static uint64_t checkpoint_interval = CHECKPOINT_INTERVAL_BYTES;
#if OANS_TEST_HOOKS
static unsigned int checkpoint_stop_after;
static unsigned int checkpoint_pause_at;
#else
/* Constants, so the code only they reach is compiled out (#295). */
enum { checkpoint_stop_after = 0, checkpoint_pause_at = 0 };
#endif

/*
 * DUPEREMOVE_OLD_HOLE_DIGESTS hashes a hole the scan reads into the next
 * extent's digest and saves version 1 checksum states (running_checksum_save()
 * reads it too): what binaries before FILE_HOLE_EXTENT_CHECKED did, so a test
 * can leave the checkpoints such a binary leaves and resume them with this one.
 */
static bool old_hole_digests;

/*
 * DUPEREMOVE_WRITE_FAIL_AT=N fails the final write of the Nth file to finish
 * hashing, as a full disk or an I/O error would (#274). With
 * DUPEREMOVE_WRITE_FAIL_LOSES_BATCH set, the failure also rolls back the whole
 * transaction, which is what SQLite may do by itself on SQLITE_FULL or
 * SQLITE_IOERR. Counted under the write lock.
 */
#if OANS_TEST_HOOKS
static unsigned int write_fail_at;
static bool write_fail_loses_batch;
#else
enum { write_fail_at = 0, write_fail_loses_batch = 0 };
#endif
static unsigned int write_fail_count;

static int write_fault(struct dbhandle *db)
{
	if (!write_fail_at || ++write_fail_count != write_fail_at)
		return 0;
	if (write_fail_loses_batch)
		sqlite3_exec(db->db, "rollback", NULL, NULL, NULL);
	eprintf("test hook: failing a hashfile write\n");
	return SQLITE_FULL;
}
static atomic_bool walk_listed;	/* set once the consumer is done listing */

struct hashes {
	unsigned int extents_count;
	unsigned int extents_index;
	struct extent_csum *extents;

	unsigned int blocks_count;
	unsigned int blocks_index;
	struct block_csum *blocks;
	/*
	 * Batches already written to the hashfile. Only ever non-zero for a
	 * file large enough to overflow BLOCK_BATCH_MAX, and used solely to
	 * assert that an early flush and the inlined-file check cannot both
	 * apply to the same file.
	 */
	uint64_t blocks_flushed;
	/* Where an early flush writes to; NULL until csum_whole_file sets it. */
	struct dbhandle *db;
	int64_t fileid;
};

struct scan_ctxt {
	int fd;
	size_t filesize;
	size_t off; /* file offset of the last processed bytes */
	size_t read_cap; /* offset of the next all-hole block: reads stop here (see fill_buffer) */
	struct fiemap *fiemap;
	unsigned int extent_cursor; /* resume hint for get_extent() in process_extents */
	struct running_checksum *file_csum;
	struct running_checksum *extent_csum;
};

/*
 * Represents the filesystem we are working on
 * Its UUID may be found in the hashfile
 * The dev_t may change at each run, so we discover its
 * value at runtime and use it to quicken the check on non-btrfs fs
 */
struct locked_fs {
	uuid_t uuid;
	dev_t dev;
	bool is_btrfs;
	/*
	 * Whether this filesystem can be deduplicated (#224). YES straight away
	 * for one oans knows by name; otherwise UNKNOWN until a file is asked
	 * for FIDEDUPERANGE. Set while seeding the roots -- on the main thread,
	 * before any walker exists -- and thereafter touched only by the single
	 * file consumer, so it needs no lock.
	 *
	 * The enum rather than a bool because the three states are genuinely
	 * different: a definite no stops the run, "not settled yet" asks the
	 * next file, and only "never settled at all" is worth reporting once
	 * the walk has ended.
	 */
	enum dedupe_support dedupe;
	unsigned int dedupe_probe_tries;
	unsigned int dedupe_probe_unasked;	/* could not host it */
};
static struct locked_fs locked_fs = {0,};

/*
 * How many files may be asked before giving up on a filesystem oans does not
 * recognise. A file can fail to answer for reasons of its own, so one
 * inconclusive result must not condemn the tree; but a filesystem that never
 * answers must not read the whole tree first either. Files that cannot host
 * the probe at all -- too small, not writable -- are not asked and do not
 * count toward it, but toward FS_PROBE_MAX_UNASKED (fs_dedupe_probe_settled).
 */
#define FS_PROBE_MAX_TRIES	16

/*
 * How many files that cannot host the probe the walk may hand over before
 * oans gives up without having asked. Each of them is hashed while the
 * question is open, so without a cap a user scanning a tree they may not
 * write, on a filesystem without the ioctl, hashed all of it before the
 * refusal. Larger than FS_PROBE_MAX_TRIES because these files say nothing
 * about the filesystem: a supported one is refused only if this many files,
 * before any that can host the probe, are under two blocks or not writable.
 * A directory of small files is common; a thousand of them ahead of every
 * larger file the walk reaches is not.
 */
#define FS_PROBE_MAX_UNASKED	1024

/*
 * Test hook (DUPEREMOVE_FORCE_FS_PROBE): drop the allowlist fast path so the
 * probe decides for btrfs and XFS too. Without it the accept branch is
 * unreachable in tests -- the only filesystems known to answer yes are exactly
 * the two that never reach the probe (test_fs_probe.py).
 *
 * Read once in filescan_init(), on the main thread: probe_fs() runs on the
 * walker threads (the btrfs per-device recheck), and a lazy getenv() there
 * would be a race between workers for no reason.
 */
static bool force_fs_probe;

/*
 * Set when a seeded root (parent_checked == false) is rejected because it could
 * not be locked onto a supported filesystem: its UUID could not be read (e.g.
 * XFS on a pre-6.4 kernel run without root) or it lives on a different fs than
 * the one already locked. Together with a zero seed count this turns an
 * otherwise silent "Nothing to deduplicate" no-op into a hard error.
 */
static bool seed_fs_lock_failed;
static unsigned int nr_roots_seeded;

/*
 * Scan roots named explicitly by the user (argv, or a "-" stdin list) that
 * could not be resolved or stat()ed (#146).
 *
 * Distinct from the general skip counters: a root is *user input*, so failing
 * to use one is always worth an error, where a file met mid-walk that the
 * scanner cannot open is a routine event on a real NAS tree. Nothing here
 * counts a root dropped by the user's own configuration - an --exclude match,
 * --min-filesize, a read-only subvolume - since those are the user asking for
 * the skip.
 */
static unsigned int nr_roots_unusable;

/*
 * The realpath'd roots this run was pointed at, in the order given.
 *
 * Only the checkpoint seeder reads them: a hashfile may hold checkpoints for
 * trees this run was not asked to look at (one hashfile, several roots on
 * different days), and hashing those would be scanning what the user did not
 * ask for. The walk does not need this - it only ever descends from a root.
 *
 * Built on the main thread by scan_file() before any walker exists, read on the
 * same thread by the seeder, so no lock.
 */
static GPtrArray *scan_root_paths;

/* True if `path` is one of the roots, or lives underneath one. */
/* The root `path` is under, or NULL. */
static const char *path_under_a_root(const char *path)
{
	for (guint i = 0; i < scan_root_paths->len; i++) {
		const char *root = g_ptr_array_index(scan_root_paths, i);
		size_t len = strlen(root);

		if (strncmp(path, root, len) != 0)
			continue;
		/* Either the root itself, or a child of it - never a sibling
		 * that merely shares a prefix ("/data" vs "/database"). */
		if (path[len] == '\0' || path[len] == '/' ||
		    (len == 1 && root[0] == '/'))
			return root;
	}
	return NULL;
}


unsigned int filescan_roots_unusable(void)
{
	return nr_roots_unusable;
}

/*
 * Reject a path in check_file(). On a top-level seed (not a child discovered
 * mid-walk) also record that it could not be locked onto a supported fs, so
 * scan_files() can fail loudly instead of silently reporting nothing to do.
 */
static bool seed_reject(bool parent_checked)
{
	if (!parent_checked)
		seed_fs_lock_failed = true;
	return false;
}

static bool allocate_hashes(struct hashes *hashes, struct scan_ctxt *ctxt)
{
	hashes->extents_count = ctxt->fiemap->fm_mapped_extents;
	hashes->extents = calloc(hashes->extents_count, sizeof(struct extent_csum));

	/*
	 * Size the block array from the bytes that are actually mapped, not
	 * from filesize: a large sparse file (e.g. `truncate -s 1T`) maps few
	 * or no extents, so sizing by filesize would eagerly allocate hundreds
	 * of MB of block records we will never fill. Holes are skipped in the
	 * scan loop, so they contribute no block hashes. add_block_hash()
	 * grows the array if this estimate is ever short.
	 *
	 * Count the oans blocks each extent *touches*, not fe_length/blocksize:
	 * FIEMAP extents are aligned to the filesystem block size (~4K), not to
	 * oans blocksize (128K by default), so an extent can start and end mid
	 * block and a partially-overlapped block is still read and hashed. Sum
	 * (last block touched - first block touched) so the estimate is a tight
	 * upper bound and add_block_hash() rarely has to grow it. Adjacent extents
	 * sharing a block can over-count, but erring high just wastes a little
	 * memory once, the safe bias here.
	 */
	size_t mapped_blocks = 0;
	for (unsigned int i = 0; i < ctxt->fiemap->fm_mapped_extents; i++) {
		struct fiemap_extent *e = &ctxt->fiemap->fm_extents[i];
		uint64_t first = e->fe_logical / blocksize;
		uint64_t last = (e->fe_logical + e->fe_length + blocksize - 1) / blocksize;
		mapped_blocks += last - first;
	}
	size_t max_blocks = ctxt->filesize / blocksize + 1;
	if (mapped_blocks > max_blocks)
		mapped_blocks = max_blocks;

	/*
	 * Never allocate beyond one batch: past that the array is recycled, so
	 * a huge file no longer sizes its staging buffer from its own length
	 * (#161).
	 */
	if (mapped_blocks > block_batch_max)
		mapped_blocks = block_batch_max;

	hashes->blocks_count = mapped_blocks + 1;
	hashes->blocks = calloc(hashes->blocks_count, sizeof(struct block_csum));

	return hashes->extents && hashes->blocks;
}

static void free_hashes(struct hashes *hashes)
{
	if (!hashes)
		return;

	if (hashes->extents)
		free(hashes->extents);

	if (hashes->blocks)
		free(hashes->blocks);
}

static int prepare_buffer(struct buffer *buffer)
{
	if (!buffer)
		goto err;

	memset(buffer, 0, sizeof(struct buffer));
	buffer->buf = calloc(1, READ_BUF_LEN);

	if (!(buffer->buf))
		goto err;

	buffer->size = READ_BUF_LEN;
	return 0;

err:
	eprintf("prepare_buffer failed\n");
	return 1;
}

static void free_scan_ctxt(struct scan_ctxt *ctxt)
{
	if (!ctxt)
		return;

	if (ctxt->fd >= 0)
		close(ctxt->fd);

	if (ctxt->fiemap)
		free(ctxt->fiemap);

	if (ctxt->file_csum)
		finish_running_checksum(ctxt->file_csum, NULL);

	if (ctxt->extent_csum)
		finish_running_checksum(ctxt->extent_csum, NULL);
}

static int is_excluded(const char *name, bool is_dir)
{
	const char *which = NULL;

	if (!excludes || !glob_set_match(excludes, name, is_dir, &which))
		return 0;

	if (verbose) {
		declare_display_path(disp, name);

		vprintf("Excluding: %s (matches %s)\n", disp, which);
	}
	return 1;
}

static inline void mnt_unref_table_cleanup(struct libmnt_table **tb)
{
	if (tb && *tb)
		mnt_unref_table(*tb);
}

static inline dev_t stx_to_dev(struct statx *stx)
{
	return makedev(stx->stx_dev_major, stx->stx_dev_minor);
}

/*
 * Cache of btrfs subvolume ids, keyed by device.
 *
 * btrfs assigns a distinct anonymous st_dev to every subvolume, and
 * lookup_btrfs_subvol() returns the same tree id for every file within a
 * subvolume. So rather than open()+ioctl() on each individual file just to
 * learn its subvolume, we do it once per subvolume and reuse the result for
 * every later file on the same device.
 *
 * Touched only from the single __scan_file() consumer (not the walker threads),
 * so no locking is needed.
 */
static GHashTable *subvol_cache;	/* dev_t -> subvol id */

static bool subvol_cache_get(dev_t dev, uint64_t *subvol)
{
	gpointer val;

	if (!subvol_cache ||
	    !g_hash_table_lookup_extended(subvol_cache,
					  GSIZE_TO_POINTER((gsize)dev),
					  NULL, &val))
		return false;

	*subvol = GPOINTER_TO_SIZE(val);
	return true;
}

static void subvol_cache_put(dev_t dev, uint64_t subvol)
{
	if (!subvol_cache)
		subvol_cache = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_hash_table_insert(subvol_cache, GSIZE_TO_POINTER((gsize)dev),
			    GSIZE_TO_POINTER((gsize)subvol));
}

static void subvol_cache_free(void)
{
	g_clear_pointer(&subvol_cache, g_hash_table_destroy);
}

/*
 * Cache of devices already confirmed to belong to the locked filesystem.
 *
 * On btrfs check_file() verifies each directory lives on the locked fs by
 * comparing its fs UUID, because subvolumes have distinct st_dev values so a
 * plain device compare can't span them. That costs an open()+statfs()+ioctl per
 * directory. Since the answer is stable per device, we - like the subvolume
 * cache above - remember each confirmed device and skip the recheck for every
 * later directory on the same subvolume. Listing thread only, so no locking.
 */
static GHashTable *verified_devs;	/* set of dev_t */
/* check_file() runs on the parallel walker threads, so this cache is shared. */
static GMutex verified_dev_lock;

static bool verified_dev_get(dev_t dev)
{
	bool found;

	g_mutex_lock(&verified_dev_lock);
	found = verified_devs &&
		g_hash_table_contains(verified_devs,
				      GSIZE_TO_POINTER((gsize)dev));
	g_mutex_unlock(&verified_dev_lock);
	return found;
}

static void verified_dev_put(dev_t dev)
{
	g_mutex_lock(&verified_dev_lock);
	if (!verified_devs)
		verified_devs = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_hash_table_add(verified_devs, GSIZE_TO_POINTER((gsize)dev));
	g_mutex_unlock(&verified_dev_lock);
}

static void verified_dev_free(void)
{
	g_clear_pointer(&verified_devs, g_hash_table_destroy);
}

/*
 * Read-only-subvolume cache (#156).
 *
 * btrfs gives every subvolume its own anonymous st_dev, so read-only-ness is a
 * per-device fact and one ioctl answers it for every file below. Like
 * verified_devs (and unlike subvol_cache, which is consumer-thread only) this
 * is read from check_file() on the walker threads, so it is mutex-guarded.
 *
 * Detected by property rather than by directory name: a name list would be
 * silent, would fire on a real directory that merely happens to be called
 * .snapshots, and -- being an implicit default -- would never reach
 * scan_excludes, so a replay's scope would depend on the binary version.
 */
static GHashTable *ro_subvols;		/* dev_t -> (gpointer)(bool) read-only */
static GMutex ro_subvol_lock;

/*
 * Deliberately NOT called from filescan_free(): the dedupe phase queries this
 * cache long after the walk is over (see filescan_fd_is_readonly_subvol), so
 * freeing it there would empty it exactly when the second consumer starts and
 * silently re-probe every device.
 */
void filescan_free_late(void)
{
	g_clear_pointer(&ro_subvols, g_hash_table_destroy);
}

/* The cached answer for `dev`, if it has one. */
static bool ro_subvol_cached(dev_t dev, bool *rdonly)
{
	gpointer key = GSIZE_TO_POINTER((gsize)dev), val;
	bool found;

	g_mutex_lock(&ro_subvol_lock);
	found = ro_subvols &&
		g_hash_table_lookup_extended(ro_subvols, key, NULL, &val);
	if (found)
		*rdonly = GPOINTER_TO_INT(val);
	g_mutex_unlock(&ro_subvol_lock);
	return found;
}

/*
 * Core lookup: is `fd`'s subvolume read-only? `fd` must be open on a file or
 * directory inside it, and `dev` is its device, used as the cache key.
 *
 * count_skip belongs to the walk: it reports "N read-only subvolumes skipped",
 * which must be counted once per subvolume rather than once per query, so only
 * the call that actually resolves the device counts. The dedupe phase asks the
 * same question about the same devices and must not inflate that number.
 */
static bool ro_subvol_lookup(int fd, dev_t dev, bool count_skip)
{
	gpointer key = GSIZE_TO_POINTER((gsize)dev), val;
	bool rdonly = false;

	if (ro_subvol_cached(dev, &rdonly))
		return rdonly;

	/*
	 * Probe outside the lock: the ioctl is the slow part, and a duplicate
	 * probe from a second thread is harmless (same answer, idempotent
	 * insert) where holding the lock across it would serialise the walk.
	 */
	if (btrfs_subvol_is_readonly(fd, &rdonly))
		rdonly = false;	/* not a subvolume, or an old kernel */

	g_mutex_lock(&ro_subvol_lock);
	if (!ro_subvols)
		ro_subvols = g_hash_table_new(g_direct_hash, g_direct_equal);
	if (g_hash_table_lookup_extended(ro_subvols, key, NULL, &val)) {
		rdonly = GPOINTER_TO_INT(val);	/* lost the race; agree */
	} else {
		g_hash_table_insert(ro_subvols, key,
				    GINT_TO_POINTER((int)rdonly));
		if (rdonly && count_skip)
			filescan_count_skip(SCAN_SKIP_READONLY_SUBVOL);
	}
	g_mutex_unlock(&ro_subvol_lock);

	return rdonly;
}

bool filescan_fd_is_readonly_subvol(int fd)
{
	struct stat st;

	/*
	 * On the default path the walk keeps read-only subvolumes out of the
	 * hashfile entirely, so no group can contain one and the answer is
	 * false by construction. Bail before the fstat so the common case pays
	 * nothing for a feature only --no-skip-readonly-subvols can reach.
	 */
	if (!locked_fs.is_btrfs || options.skip_readonly_subvols)
		return false;

	if (fstat(fd, &st))
		return false;

	return ro_subvol_lookup(fd, st.st_dev, false);
}

/*
 * True when `path` (on device `dev`) lives in a read-only btrfs subvolume.
 * One ioctl per device; the answer is cached for every later path on it, and
 * for the dedupe phase (see filescan_fd_is_readonly_subvol).
 */
static bool dev_is_readonly_subvol(dev_t dev, const char *path)
{
	bool rdonly;
	int fd;

	/* Every entry comes through here: open only for a device not yet asked. */
	if (ro_subvol_cached(dev, &rdonly))
		return rdonly;

	/* O_NONBLOCK for a FIFO (#281); O_NOFOLLOW, as the walk's statx. */
	fd = longpath_open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
	if (fd == -1)
		return false;	/* unreadable is someone else's error to report */
	rdonly = ro_subvol_lookup(fd, dev, true);
	close(fd);

	return rdonly;
}

static char *extract_first_device(const char *fs_source)
{
	const char *colon;

	if (!fs_source)
		return NULL;

	colon = strchr(fs_source, ':');
	return colon ? strndup(fs_source, colon - fs_source)
		     : strdup(fs_source);
}

/* What check_file() needs to know about the fs a path lives on. */
struct fs_probe {
	uuid_t	uuid;
	bool	is_btrfs;
	bool	supported;	/* on the allowlist: usable without probing */
};

/*
 * The filesystems oans knows how to deduplicate on by name. This is a fast
 * path, not the definition: anything else is asked directly for FIDEDUPERANGE
 * (#224). Keeping the two named here means the validated filesystems never
 * depend on the probe -- their behaviour is exactly what it always was.
 */
static bool is_fs_allowlisted(const struct statfs *fs)
{
	/* Test hook, read once in filescan_init(): pretend nothing is known so
	 * the probe path runs on btrfs and XFS too. */
	if (force_fs_probe)
		return false;

	return fs->f_type == BTRFS_SUPER_MAGIC || fs->f_type == XFS_SB_MAGIC;
}

/*
 * Probe the filesystem that stores `path`: its UUID, whether it is btrfs, and
 * whether oans can deduplicate on it.
 *
 * Everything is derived from a single fd. That matters for correctness, not
 * just cost: the fd comes from longpath_open(), so a path over PATH_MAX is
 * reachable here (#117). The previous shape called open(), is_btrfs() and
 * statfs() on the path separately, and the latter two would fail
 * ENAMETOOLONG on exactly the deep paths this file now supports -- silently
 * dropping, for instance, a whole btrfs subvolume nested below PATH_MAX depth.
 *
 * With `btrfs_only`, a filesystem that is not btrfs answers is_btrfs = false
 * and no UUID: a run locked on btrfs needs nothing more to know it is another
 * filesystem. Asking for its UUID failed on every squashfs or loop mount below
 * a root, printed a libblkid error at default verbosity and counted it as an
 * unsupported filesystem.
 */
static int probe_fs(char *path, struct fs_probe *probe, bool btrfs_only)
{
	struct statx st;
	struct statfs fs;
	int ret;
	_cleanup_(mnt_unref_table_cleanup) struct libmnt_table *tb = NULL;
	/* O_NONBLOCK: a FIFO root must not block the probe (#281). */
	_cleanup_(closefd) int fd = longpath_open(path, O_RDONLY | O_NONBLOCK);
	_cleanup_(freep) char *uuid_found = NULL;
	/* Every message below names the path, and this runs once per root (or
	 * per fs), not per file - so escape it once here rather than in each
	 * branch. */
	declare_display_path(dpath, path);

	struct libmnt_fs *dev = NULL;

	if (fd == -1) {
		eprintf("Cannot open %s: %s\n", dpath, strerror(errno));
		filescan_count_errno_skip(errno);
		return 1;
	}

	if (fstatfs(fd, &fs)) {
		eprintf("Error %d: %s while checking fs type on %s\n",
			errno, strerror(errno), dpath);
		filescan_count_errno_skip(errno);
		return 1;
	}
	probe->is_btrfs = fs.f_type == BTRFS_SUPER_MAGIC;
	probe->supported = is_fs_allowlisted(&fs);

	if (probe->is_btrfs) {
		dprintf("probe_fs: %s lives on btrfs\n", dpath);
		ret = btrfs_get_fsuuid(fd, &probe->uuid);
		if (ret) {
			eprintf("%s: btrfs_get_fsuuid failed\n",
				dpath);
			filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}
	} else if (btrfs_only) {
		return 0;
	} else {
		const char *fs_source;
		char *first_device;
		struct fsuuid2 fsuuid = {0,};

		dprintf("probe_fs: %s do not live on btrfs\n", dpath);

		/*
		 * Preferred path: ask the filesystem for its UUID directly
		 * (Linux 6.4+). This is unprivileged and works on XFS without
		 * root, unlike the libblkid device probe below. Older kernels
		 * return ENOTTY, so fall through to mountinfo + libblkid.
		 *
		 * A null UUID is no answer either: a null locked UUID reads as
		 * "not locked yet" on every walker (#282), so libblkid is asked
		 * instead, and it refuses one too.
		 */
		if (ioctl(fd, FS_IOC_GETFSUUID, &fsuuid) == 0 &&
		    fsuuid.len == sizeof(uuid_t) &&
		    !uuid_is_null(fsuuid.uuid)) {
			uuid_copy(probe->uuid, fsuuid.uuid);
			return 0;
		}

		/* Relative to the fd: `path` may be over PATH_MAX (#117). */
		ret = statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &st);
		if (ret) {
			eprintf("Failed to stat %s: %s\n",
					dpath, strerror(errno));
			filescan_count_errno_skip(errno);
			return 1;
		}

		if (st.stx_dev_major == 0) {
			dprintf("%s lives on an unsupported filesystem, skipping. "
				"Please fill a bug if you think this is a mistake.\n",
					dpath);
			filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}

		tb = mnt_new_table_from_file("/proc/self/mountinfo");
		if (!tb) {
			perror("unable to read and parse /proc/self/mountinfo");
			filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}

		dev = mnt_table_find_devno(tb, stx_to_dev(&st), MNT_ITER_FORWARD);
		if (!dev) {
			eprintf("%s: unable to find the mount infos\n",
					dpath);
			filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}

		fs_source = mnt_fs_get_source(dev);
		first_device = extract_first_device(fs_source);

		if (!first_device) {
			eprintf("Memory allocation failed\n");
			filescan_count_skip(SCAN_SKIP_UNREADABLE);
			return 1;
		}

		uuid_found = blkid_get_tag_value(NULL, "UUID", first_device);
		free(first_device);
		if (!uuid_found) {
			eprintf("libblkid could not get uuid for "
					"device %s. Run blkid as root to "
					"populate the cache.\n",
					mnt_fs_get_source(dev));
			filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}

		/*
		 * A tag that is not in UUID form would leave a null UUID, and
		 * a null locked UUID reads as "not locked yet" on every walker
		 * (#282).
		 */
		if (uuid_parse(uuid_found, probe->uuid) ||
		    uuid_is_null(probe->uuid)) {
			eprintf("libblkid gave \"%s\" as the UUID of device "
				"%s, which is not one\n", uuid_found,
				mnt_fs_get_source(dev));
			filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}
	}
	return 0;
}

static inline uint64_t timestamp_to_nano(struct statx_timestamp t)
{
	return t.tv_sec * 1000000000 + t.tv_nsec;
}

/*
 * `path` is not on the filesystem this run is locked to (#282). A root the user
 * named - on the command line or the stdin list - is then a root the run does
 * not cover: say so, and count it so the run exits 2. It used to be dropped
 * with no message and exit 0, and a replay kept dropping it. A filesystem
 * mounted below a root stays out as before, and -v says so.
 */
static bool other_fs(const char *path, bool parent_checked)
{
	if (!parent_checked) {
		declare_display_path(disp, path);

		eprintf("Skipping %s: it is on another filesystem than the "
			"first path, and one run scans one filesystem\n", disp);
		nr_roots_unusable++;
	} else if (verbose) {
		declare_display_path(disp, path);

		vprintf("Skipping %s: another filesystem is mounted there\n",
			disp);
	}
	return false;
}

/* Check if path should be processed:
 * - is path not excluded ?
 * - is path a file or directory ?
 * - is path at least --min-filesize bytes (empty files by default) ?
 * - does path lives on our locked filesystem ?
 *   for files, we only do that check if the parent is not checked
 *
 * Returns true is the file is legit, false if not (or on error)
 */
static bool check_file(struct dbhandle *db, char *path, struct statx *st, bool parent_checked)
{
	int ret;
	struct dbfile_config cfg;
	struct fs_probe probe = {0,};
	dev_t dev;

	if (is_excluded(path, S_ISDIR(st->stx_mode))) {
		filescan_count_skip(SCAN_SKIP_EXCLUDED);
		return false;
	}

	if (!S_ISREG(st->stx_mode) && !S_ISDIR(st->stx_mode)) {
		/* check_file() runs per directory entry, and escaping
		 * allocates - so pay it only when -v will actually print.
		 * Same for every other skip message in this function. */
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping non-regular/non-directory file %s\n",
				disp);
		}
		filescan_count_skip(SCAN_SKIP_NOT_REGULAR);
		return false;
	}

	if (S_ISREG(st->stx_mode) && st->stx_size < options.min_filesize) {
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping file below --min-filesize: %s "
				"(%llu < %"PRIu64")\n", disp, st->stx_size,
				options.min_filesize);
		}
		filescan_count_skip(SCAN_SKIP_TOO_SMALL);
		return false;
	}

	if (S_ISREG(st->stx_mode) && options.max_filesize &&
	    st->stx_size > options.max_filesize) {
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping file above --max-filesize: %s "
				"(%llu > %"PRIu64")\n", disp, st->stx_size,
				options.max_filesize);
		}
		filescan_count_skip(SCAN_SKIP_TOO_LARGE);
		return false;
	}

	/*
	 * --skip-readonly-subvols keeps snapshots out of the scan (#156, #182).
	 *
	 * Off by default. #156 made it the default under -d on the premise that
	 * the kernel refuses a read-only *destination*, which would make the
	 * read and hash of every file in a snapshot provably wasted. That premise
	 * is wrong (#171): the kernel deduplicates into a read-only subvolume
	 * quite happily - only a read-only *mount* is refused - and snapshots
	 * deduplicated against each other are how a backup target is shrunk.
	 * Skipping them by default silently defeated the workload oans is for.
	 *
	 * The cost the option still buys back is real, just not universal: where
	 * snapshots are near-copies of the live subvolume they already share its
	 * extents, so hashing them reclaims nothing, and the waste scales with
	 * snapshot count - 20 snapshots of a 1 TiB tree means reading ~20 TiB. A
	 * snapper/Timeshift desktop wants this on; an rsync-into-a-subvolume
	 * backup target, where every snapshot holds independent copies, does not.
	 *
	 * Checked after the config skips so an explicit --exclude still wins,
	 * and before the locked-fs probe so a snapshot costs one ioctl rather
	 * than a full probe. Non-btrfs filesystems have no subvolumes at all.
	 */
	if (locked_fs.is_btrfs && options.skip_readonly_subvols &&
	    dev_is_readonly_subvol(stx_to_dev(st), path)) {
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping read-only subvolume: %s\n", disp);
		}
		return false;
	}

	/* There is no need to check if the file lives in our locked fs.
	 * It is a regular file and we already check its parent.
	 */
	if (S_ISREG(st->stx_mode) && parent_checked)
		return true;

	/* Locked-fs checks */
	/* First, try to get uuid from the hashfile */
	if (uuid_is_null(locked_fs.uuid)) {
		dprintf("Looking our fs uuid from the hashfile\n");
		ret = dbfile_get_config(db, &cfg);
		if (ret)
			return seed_reject(parent_checked);

		if (!uuid_is_null(cfg.fs_uuid))
			uuid_copy(locked_fs.uuid, cfg.fs_uuid);
	}

	/* hashfile was empty. We lock on the file. */
	if (uuid_is_null(locked_fs.uuid)) {
		dprintf("Empty hashfile, locking on the current file\n");
		ret = probe_fs(path, &probe, false);
		if (ret)
			return seed_reject(parent_checked);

		/*
		 * We identified the filesystem. If it is one oans knows by name
		 * it is usable as-is; otherwise the verdict waits for a file to
		 * be asked for FIDEDUPERANGE (#224), because the ioctl needs a
		 * writable regular file and a root is normally a directory.
		 *
		 * Deferring costs nothing that matters: the probe happens on the
		 * first file the walk produces, long before any of it is hashed,
		 * so an unsupported filesystem still fails in a second and with
		 * one clear message -- not with a FIEMAP error per file and a
		 * misleading "Nothing to deduplicate" at exit 0, which is what
		 * the upfront rejection was there to prevent.
		 */
		uuid_copy(locked_fs.uuid, probe.uuid);
		locked_fs.dev = stx_to_dev(st);
		locked_fs.is_btrfs = probe.is_btrfs;
		locked_fs.dedupe = probe.supported ? DEDUPE_SUPPORT_YES
						   : DEDUPE_SUPPORT_UNKNOWN;

		return true;
	}

	/* Hashfile was not empty */
	/* We miss runtime data, check if our fille is in the valid fs
	 * and store them for future calls
	 */
	if (locked_fs.dev == 0) {
		ret = probe_fs(path, &probe, false);
		if (ret)
			return seed_reject(parent_checked);

		if (uuid_compare(probe.uuid, locked_fs.uuid) != 0) {
			declare_display_path(disp, path);
			/* 36-byte uuid + NUL; not UUID_STR_LEN, which older libuuid lacks */
			char found[37], locked[37];

			/* One call: a line in pieces breaks the live block (#179). */
			uuid_unparse(probe.uuid, found);
			uuid_unparse(locked_fs.uuid, locked);
			eprintf("%s lives on fs %s while the hashfile is locked "
				"on fs %s.\n", disp, found, locked);
			filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
			if (!parent_checked)
				nr_roots_unusable++;
			return seed_reject(parent_checked);
		}

		locked_fs.dev = stx_to_dev(st);
		locked_fs.is_btrfs = probe.is_btrfs;
		/* Same deferral as the empty-hashfile path above: a hashfile
		 * records the filesystem's UUID, not whether it can be deduped,
		 * so a replay onto an unrecognised filesystem still has to ask. */
		locked_fs.dedupe = probe.supported ? DEDUPE_SUPPORT_YES
						   : DEDUPE_SUPPORT_UNKNOWN;
		return true;
	}

	if (!locked_fs.is_btrfs)
		return locked_fs.dev == stx_to_dev(st) ||
		       other_fs(path, parent_checked);

	/*
	 * On btrfs each subvolume has a distinct st_dev, so verify by fs UUID
	 * rather than by device. That costs an open()+fstatfs()+ioctl, so cache
	 * devices already confirmed to be on the locked fs and skip the recheck.
	 */
	dev = stx_to_dev(st);
	if (verified_dev_get(dev))
		return true;

	ret = probe_fs(path, &probe, true);
	if (ret) {
		if (!parent_checked)
			nr_roots_unusable++;
		return false;
	}

	if (!probe.is_btrfs || uuid_compare(probe.uuid, locked_fs.uuid) != 0)
		return other_fs(path, parent_checked);

	verified_dev_put(dev);
	return true;
}

void fs_get_locked_uuid(uuid_t *uuid)
{
	if (uuid)
		uuid_copy(*uuid, locked_fs.uuid);
}

/*
 * True when no root could be seeded because none could be locked onto a
 * supported filesystem. The caller uses this to fail loudly instead of
 * reporting a silent, successful "nothing to do".
 */
bool filescan_seed_failed(void)
{
	return seed_fs_lock_failed && nr_roots_seeded == 0;
}

/*
 * The one place that says this filesystem cannot be deduplicated (#224). Which
 * of the cases it is decides the advice, so they are worded here together
 * rather than assembled by whoever noticed: a definite no; files asked that
 * could not answer (the shape a stacking filesystem produces, and the one a
 * user is least likely to guess); FS_PROBE_MAX_UNASKED files that could not be
 * asked; and a walk that ended without the question ever being put.
 */
static void report_fs_unusable(void)
{
	if (locked_fs.dedupe == DEDUPE_SUPPORT_NO)
		eprintf("Error: this filesystem does not support "
			"FIDEDUPERANGE.\n");
	else if (locked_fs.dedupe_probe_unasked >= FS_PROBE_MAX_UNASKED)
		eprintf("Error: could not determine whether this filesystem "
			"supports FIDEDUPERANGE - gave up after %u file(s) that "
			"were too small (under two blocks) or not writable, "
			"before any file could answer.\n",
			locked_fs.dedupe_probe_unasked);
	else if (locked_fs.dedupe_probe_tries)
		eprintf("Error: could not determine whether this filesystem "
			"supports FIDEDUPERANGE - %u file(s) were asked and "
			"none could answer. A stacking filesystem such as "
			"overlayfs reports its lower filesystem's refusal this "
			"way.\n", locked_fs.dedupe_probe_tries);
	else if (locked_fs.dedupe_probe_unasked)
		eprintf("Error: no file could test whether this filesystem "
			"supports FIDEDUPERANGE - %u file(s) were too small "
			"(under two blocks) or not writable.\n",
			locked_fs.dedupe_probe_unasked);
	else
		eprintf("Error: no file was available to test whether this "
			"filesystem supports FIDEDUPERANGE.\n");

	if (locked_fs.dedupe != DEDUPE_SUPPORT_NO &&
	    locked_fs.dedupe_probe_unasked)
		eprintf("A file can be asked, and deduplicated, only if the user "
			"running oans may write to it or owns it.\n");
	eprintf("oans needs FIDEDUPERANGE to deduplicate; it is known to work "
		"on btrfs and XFS.\n");
}

/*
 * Report, after the walk, that it ended without ever establishing that the
 * filesystem can be deduplicated -- an empty tree, or one whose every file was
 * filtered out by --exclude or by size. Exiting 0 having proved nothing would
 * be the silent no-op the upfront rejection was introduced to prevent.
 *
 * A definite no is not reported here: it stops the run where it is found and
 * has already said so. Nor is an interrupted run, whose exit status belongs to
 * the signal rather than to a question the user cut short.
 */
bool filescan_report_fs_unusable(void)
{
	if (interrupted() || locked_fs.dedupe != DEDUPE_SUPPORT_UNKNOWN)
		return false;

	report_fs_unusable();
	return true;
}

/*
 * Stops the walk, not just the hashing. Set by the file consumer once the
 * filesystem is proved unusable and polled by the walker threads, so it is
 * atomic for the reason interrupt.c documents: `volatile` orders nothing across
 * threads and ThreadSanitizer is right to say so. Relaxed on both sides -- the
 * flag carries no data.
 */
static _Atomic bool walk_abort;

static bool walk_aborted(void)
{
	return atomic_load_explicit(&walk_abort, memory_order_relaxed) ||
	       filescan_batch_lost();
}

/*
 * Whether the walk takes an entry of this type: a regular file, or a directory
 * under --recurse. Counts only what is genuinely neither (symlinks, sockets,
 * devices - see #126); a directory passed over because --recurse was not given
 * is the user's own choice, not a skip worth reporting.
 */
static bool walk_takes(bool reg, bool dir)
{
	if (reg || (dir && options.recurse_dirs))
		return true;
	if (!dir)
		filescan_count_skip(SCAN_SKIP_NOT_REGULAR);
	return false;
}

/*
 * Returns nonzero on fatal errors only
 */
/*
 * Parallel directory walk.
 *
 * Walker threads traverse the tree - opendir/readdir/statx plus the
 * directory-level check_file() - which is the listing cost and scales nearly
 * linearly across cores. Every regular file they find is handed to a single
 * consumer (the main thread) that runs __scan_file() exactly as the serial code
 * did, so all the DB write / dedupe_seq / seen_inodes / batched-read logic stays
 * single-threaded and untouched.
 *
 * locked_fs is initialised by the main thread while seeding the roots (before
 * any walker starts), so the walkers only read it; the one cache they share,
 * verified_devs, is locked. Each walker gets its own db handle so a stray
 * check_file() config read never races on a shared connection.
 */
struct scan_item {
	struct statx	st;
	char		path[];		/* NUL-terminated path follows */
};

#define WALK_STOP	((void *)1)	/* queue sentinel */

static GAsyncQueue	*walk_dirq;	/* char* directories to visit */
static GAsyncQueue	*walk_fileq;	/* struct scan_item* for the consumer */
/*
 * Outstanding directories, plus a +1 "seeding" token held until
 * filescan_walk_run() releases it, so the count can't hit zero while roots are
 * still being queued. process_dir() enqueues a directory's files before
 * dirq_finished() decrements, so when this reaches zero every file has been
 * queued: we then stop the walkers and tell the consumer no more are coming.
 */
static gint		walk_dir_pending;
static unsigned int	walk_nthreads;

static void dirq_stop_walkers(void)
{
	unsigned int i;

	for (i = 0; i < walk_nthreads; i++)
		g_async_queue_push(walk_dirq, WALK_STOP);
	g_async_queue_push(walk_fileq, WALK_STOP);
}

/* Queue a directory for the walkers. Takes ownership of path. */
static void dirq_push(char *path)
{
	/*
	 * Callers pass strdup()'s result. GLib refuses a NULL item, and with
	 * the pending count already raised the walk would then never end
	 * (#288).
	 */
	if (!path) {
		eprintf("Out of memory queueing a directory; skipping it\n");
		filescan_count_skip(SCAN_SKIP_UNREADABLE);
		return;
	}
	g_atomic_int_inc(&walk_dir_pending);
	g_async_queue_push(walk_dirq, path);
}

/* Called when a directory is done (or to release the seeding token). */
static void dirq_finished(void)
{
	if (g_atomic_int_dec_and_test(&walk_dir_pending))
		dirq_stop_walkers();
}

/* Hand a regular file to the consumer. */
static void fileq_push(const char *path, struct statx *st)
{
	size_t n = strlen(path) + 1;
	struct scan_item *it = malloc(sizeof(*it) + n);

	if (!it) {
		declare_display_path(disp, path);

		eprintf("scan: out of memory queuing %s\n", disp);
		return;
	}
	it->st = *st;
	memcpy(it->path, path, n);
	g_async_queue_push(walk_fileq, it);
}

/* Read one directory: queue subdirs, hand regular files to the consumer. */
static void process_dir(const char *path, struct dbhandle *db)
{
	struct dirent *entry;
	struct statx st;
	_cleanup_(closedirectory) DIR *dirp = longpath_opendir(path);
	_cleanup_(freep) char *child = NULL;
	size_t dirlen;

	/* Report before allocating anything: malloc() may leave errno set even
	 * when it succeeds, which would misattribute the opendir failure. */
	if (dirp == NULL) {
		declare_display_path(disp, path);

		eprintf("Error %d: %s while opening directory %s\n",
			errno, strerror(errno), disp);
		filescan_count_errno_skip(errno);
		return;
	}

	/*
	 * Full child path. A deep directory prefix can itself exceed PATH_MAX
	 * (#117), so size the buffer to the prefix plus one component (bounded
	 * by NAME_MAX) instead of a fixed PATH_MAX. The absolute string is only
	 * built for exclude matching, queueing and messages; children are
	 * reached with dir-fd-relative syscalls below.
	 *
	 * calloc, not malloc: each entry writes only up to its own terminator,
	 * so with malloc the tail past it stays uninitialised for the life of
	 * the buffer. PCRE2's JIT matches a word at a time and reads those
	 * bytes - harmlessly, they are inside the allocation, but memcheck
	 * rightly flags the branch on them. Zeroing once per directory (not per
	 * entry) makes every byte defined; the cost is nothing next to the
	 * opendir/readdir/statx this loop is about to do.
	 */
	dirlen = strlen(path);
	child = calloc(1, dirlen + 1 + NAME_MAX + 1);
	if (child == NULL) {
		declare_display_path(disp, path);

		eprintf("Out of memory while scanning directory %s\n",
			disp);
		filescan_count_skip(SCAN_SKIP_UNREADABLE);
		return;
	}

	/* Seed the (constant) directory prefix once; append names below. */
	memcpy(child, path, dirlen);
	if (dirlen != 1 || path[0] != '/')
		child[dirlen++] = '/';

	while (true) {
		size_t namelen;

		errno = 0;
		entry = readdir(dirp);
		if (!entry) {
			if (errno) {
				declare_display_path(disp, path);

				eprintf("Error %d: %s while reading directory %s\n",
					errno, strerror(errno),
					disp);
				filescan_count_errno_skip(errno);
			}
			break;
		}

		if (strcmp(entry->d_name, ".") == 0
		    || strcmp(entry->d_name, "..") == 0)
			continue;

		/*
		 * A filesystem that leaves d_type DT_UNKNOWN is answered by
		 * the statx below, which every entry the walk takes gets
		 * anyway; asking a statx of its own here cost such an entry
		 * two.
		 */
		if (entry->d_type != DT_UNKNOWN &&
		    !walk_takes(entry->d_type == DT_REG,
				entry->d_type == DT_DIR))
			continue;

		/* A component is bounded by NAME_MAX; guard defensively so the
		 * child buffer can never overflow. */
		namelen = strlen(entry->d_name);
		if (namelen > NAME_MAX) {
			declare_display_path(disp, path);
			declare_display_path(dname, entry->d_name);

			eprintf("Skipping \"%s/%s\": name length %zu exceeds NAME_MAX (%d)\n",
				disp,
				dname, namelen, NAME_MAX);
			filescan_count_skip(SCAN_SKIP_PATH_TOO_LONG);
			continue;
		}
		/* memcpy, not strcpy: namelen is already known, so this avoids a
		 * second pass over every name in the walk's hottest loop. */
		memcpy(child + dirlen, entry->d_name, namelen + 1);

		/*
		 * Stat relative to the open directory fd, not by absolute path:
		 * the child's absolute path may exceed PATH_MAX, which the
		 * kernel would reject with ENAMETOOLONG (#117).
		 */
		/*
		 * AT_SYMLINK_NOFOLLOW: d_type, where known, already left
		 * symlinks out, and what goes where is decided from this statx.
		 * An entry replaced between readdir() and here - a file by a
		 * directory, or by a symlink to one - used to be pushed as a
		 * file and abort the run in the consumer (#278).
		 */
		if (statx(dirfd(dirp), entry->d_name, AT_SYMLINK_NOFOLLOW,
			  STATX_BASIC_STATS, &st) ||
		    !(st.stx_mask & STATX_BASIC_STATS)) {
			declare_display_path(disp, child);

			eprintf("Failed to stat %s: %s\n",
				disp, strerror(errno));
			filescan_count_errno_skip(errno);
			continue;
		}

		if (entry->d_type == DT_UNKNOWN &&
		    !walk_takes(S_ISREG(st.stx_mode), S_ISDIR(st.stx_mode)))
			continue;

		if (!check_file(db, child, &st, true))
			continue;

		if (S_ISREG(st.stx_mode))
			fileq_push(child, &st);
		else if (options.recurse_dirs)
			dirq_push(strdup(child));
	}
}

static gpointer walk_thread(gpointer arg)
{
	struct dbhandle *db = arg;	/* this walker's own read handle */

	for (;;) {
		char *path = g_async_queue_pop(walk_dirq);

		if (path == WALK_STOP)
			break;
		/*
		 * Interrupted, or the filesystem turned out not to support dedupe
		 * at all: drain the queue instead of walking it. Skipping
		 * dirq_finished() would leave walk_dir_pending non-zero, so
		 * WALK_STOP would never be pushed and the consumer would block
		 * on an empty queue forever - the counter still has to unwind.
		 */
		if (!interrupted() && !walk_aborted())
			process_dir(path, db);
		free(path);
		dirq_finished();
	}

	dbfile_close_handle(db);
	return NULL;
}

/* Set up the walk queues. Call before seeding roots via scan_file(). */
void filescan_walk_begin(void)
{
	const char *walk_override;

	walk_nthreads = options.io_threads ? options.io_threads : 1;
	/*
	 * Experiment (DUPEREMOVE_WALK_THREADS): decouple the walker count from the
	 * csum/dedupe pools so a walker sweep can test whether extra directory-
	 * walk concurrency (deeper block-layer I/O queue) speeds the cold btrfs
	 * metadata walk, without also inflating the hashing pool.
	 */
	walk_override = test_hook(HOOK_WALK_THREADS);
	if (walk_override) {
		unsigned long n = strtoul(walk_override, NULL, 10);
		if (n >= 1)
			walk_nthreads = (unsigned int)n;
	}
	if (scan_root_paths)
		g_ptr_array_free(scan_root_paths, TRUE);
	scan_root_paths = g_ptr_array_new_with_free_func(g_free);
	walk_dirq = g_async_queue_new();
	walk_fileq = g_async_queue_new();
	walk_dir_pending = 1;	/* seeding token; released by filescan_walk_run() */
	seed_fs_lock_failed = false;
	nr_roots_seeded = 0;
}

/*
 * Next item from the walk, for the consumer. While the listing read
 * transaction is open, wait no longer than its refresh deadline, then end it
 * and wait as long as it takes: a consumer idle on a slow walk must not pin
 * the WAL (#261).
 */
static struct scan_item *walk_fileq_pop(void)
{
	if (scan_read_open) {
		double left = MAX(scan_read_left(elapsed_seconds()), 0);
		struct scan_item *it = g_async_queue_timeout_pop(walk_fileq,
					(guint64)(left * G_USEC_PER_SEC));

		if (it)
			return it;
		scan_read_flush();
	}
	return g_async_queue_pop(walk_fileq);
}

/*
 * Start the walkers and consume every file they find on the current thread.
 * The roots have already been seeded (scan_file), so locked_fs is set.
 */
int filescan_walk_run(struct dbhandle *db)
{
	GThread **threads = calloc(walk_nthreads, sizeof(*threads));
	unsigned int i;
	int ret = 0;

	abort_on(!threads);

	/* Ahead of the walkers, so these sit at the head of the file queue. */
	seed_checkpointed_files(db);

	for (i = 0; i < walk_nthreads; i++) {
		struct dbhandle *wdb = dbfile_open_handle(options.hashfile);

		abort_on(!wdb);
		/* Walkers only ever read the fs-uuid config (once, if at all), so
		 * a full 64 MiB page cache each is pure overhead - shrink it. */
		dbfile_set_cache_kb(wdb, DB_CACHE_KB_WALKER);
		threads[i] = g_thread_new("walker", walk_thread, wdb);
	}

	/*
	 * Release the seeding token now the roots are queued. If nothing was
	 * queued this drops the count to zero and stops the walkers at once;
	 * otherwise the last directory to finish does it.
	 */
	dirq_finished();

	/* Consumer: single-threaded __scan_file() for every file found. */
	for (;;) {
		struct scan_item *it = walk_fileq_pop();

		if (it == WALK_STOP)
			break;
		if (!ret && !interrupted() && !filescan_batch_lost()) {
			/*
			 * On a filesystem oans does not know by name, the first
			 * files settle whether it can be deduplicated at all,
			 * before any of them is hashed. This belongs here and
			 * not in __scan_file(): it is a verdict about the run,
			 * not about the file, and this is the loop that owns
			 * run-level control flow - interrupted() sits right
			 * beside it. Deliberately not routed through
			 * seed_fs_lock_failed either: that reports roots which
			 * could never be locked at all, and only fires when
			 * none was seeded.
			 */
			if (locked_fs.dedupe != DEDUPE_SUPPORT_YES &&
			    !fs_dedupe_probe_settled(it->path, &it->st))
				ret = 1;
			else
				ret = __scan_file(it->path, db, &it->st);
		} else {
			interrupt_report();
		}
		free(it);
	}

	/* The csum workers may write for hours yet; don't pin the WAL (#261). */
	scan_read_flush();
	atomic_store(&walk_listed, true);

	for (i = 0; i < walk_nthreads; i++)
		g_thread_join(threads[i]);
	free(threads);
	g_async_queue_unref(walk_dirq);
	g_async_queue_unref(walk_fileq);
	walk_dirq = walk_fileq = NULL;
	return ret;
}

static inline bool is_file_renamed(char *path_in_db, char *path)
{
	struct stat st;

	if (!path_in_db || path_in_db[0] == '\0' || strcmp(path_in_db, path) == 0)
		return false;

	/*
	 * Old path and new paths differs. Could be hardlink,
	 * so we check if the old still exists (tolerating a >PATH_MAX
	 * stored path, which the scan can now record - #117).
	 */
	return longpath_lstat(path_in_db, &st);
}

void scan_resume_drop(struct scan_resume *resume)
{
	if (resume->csum)
		finish_running_checksum(resume->csum, NULL);
	if (resume->ext_csum)
		finish_running_checksum(resume->ext_csum, NULL);
	resume->csum = resume->ext_csum = NULL;
}

/*
 * Write the file's row for a scan that starts at the beginning: drop whatever a
 * previous run recorded about it and upsert the record the hashing will fill
 * in. Returns its id, or 0 if the row could not be written.
 */
static int64_t store_file_row(struct file *dbfile, char *path, bool file_renamed)
{
	struct dbhandle *wdb = scan_writer;
	int64_t fileid;

	dbfile_lock();
	if (scan_write_begin()) {
		dbfile_unlock();
		return 0;
	}

	if (file_renamed && dbfile_rename_file(wdb, dbfile->id, path)) {
		vprintf("dbfile_rename_file failed\n");
		scan_write_abort();
		dbfile_unlock();
		return 0;
	}

	if (dbfile->mtime != 0 || dbfile->size != 0) {
		/*
		 * The file was scanned in a previous run.
		 * We will rescan it, so let's remove old hashes
		 */
		dbfile_remove_hashes(wdb, dbfile->id);
	}

	/* Upsert the file record */
	fileid = dbfile_store_file_info(wdb, dbfile);
	if (!fileid)
		scan_write_abort();
	else
		scan_write_end();
	dbfile_unlock();

	return fileid;
}

/*
 * The dedupe generation for the next file this run hashes. Starts one above the
 * stored watermark and steps every --batchsize files, so a long scan is broken
 * into generations the dedupe phase can process incrementally.
 *
 * Consumer thread only, hence the bare statics.
 */
static unsigned int scan_next_seq(void)
{
	static unsigned int seq, counter;

	if (seq == 0)
		seq = dedupe_seq + 1;

	if (options.batch_size != 0 && ++counter >= options.batch_size) {
		seq++;
		counter = 0;
	}
	return seq;
}

/*
 * Take up hashing a file where an interrupted run left off (#159).
 *
 * True only if there is a checkpoint, it describes the file as it is now, and
 * this binary can read both checksum states in it - so the caller gets either a
 * usable resume point or the ordinary "hash it from the start" path, never a
 * half-adopted one.
 *
 * A checkpoint that fails any of that is deleted rather than left to be
 * re-examined: it describes a file that has since changed, or a running
 * checksum from an xxhash this binary is not linked against, and neither will
 * become valid again. A usable one instead drops the hashes at or past its
 * offset, which are about to be recomputed. There should be none - extent rows
 * are only ever written by a checkpoint - but block rows flush on their own
 * batch cadence (#161), so a run killed between two checkpoints can leave
 * blocks beyond the last one.
 */
static bool resume_scan(struct dbhandle *db, int64_t fileid, uint64_t size,
			uint64_t mtime, const char *name,
			struct scan_resume *resume)
{
	size_t cap = running_checksum_state_size();
	_cleanup_(freep) void *file_state = malloc(cap);
	_cleanup_(freep) void *ext_state = malloc(cap);
	struct scan_checkpoint cp = { .file_state = file_state,
				      .ext_state = ext_state };
	bool usable = false;

	if (!file_state || !ext_state)
		return false;

	if (!dbfile_load_checkpoint(db, fileid, &cp))
		return false;

	if (cp.size == size && cp.mtime == mtime &&
	    cp.loff > 0 && cp.loff < size) {
		resume->csum = running_checksum_restore(cp.file_state, cap);
		/* Every checkpoint has a file state, and one binary wrote both. */
		resume->v1 = running_checksum_state_version(cp.file_state,
							    cap) == 1;
		if (cp.has_ext_state)
			resume->ext_csum = running_checksum_restore(cp.ext_state,
								    cap);
		/* Both or neither: half a checkpoint is no checkpoint. */
		usable = resume->csum &&
			 (!cp.has_ext_state || resume->ext_csum);
		if (!usable)
			scan_resume_drop(resume);
	}

	dbfile_lock();
	if (scan_write_begin() != 0) {
		dbfile_unlock();
		scan_resume_drop(resume);
		return false;
	}
	if (usable)
		dbfile_remove_hashes_from(scan_writer, fileid, cp.loff);
	else
		dbfile_remove_checkpoint(scan_writer, fileid);
	scan_write_end();
	dbfile_unlock();

	if (!usable) {
		if (verbose) {
			declare_display_path(disp, name);

			vprintf("Discarding an unusable checkpoint for %s; "
				"hashing it from the start\n", disp);
		}
		return false;
	}

	resume->off = cp.loff;
	resume->ext_loff = cp.ext_loff;
	resume->ext_len = cp.ext_len;
	if (verbose) {
		declare_display_path(disp, name);

		vprintf("Resuming %s at %"PRIu64" of %"PRIu64" bytes\n",
			disp, cp.loff, size);
	}
	return true;
}

/* Where hashing of this file begins: 0 unless an earlier run got partway. */
static uint64_t file_resume_off(const struct file_to_scan *file)
{
	return file->resume ? file->resume->off : 0;
}

/*
 * Hand a file to the hashing pool. Takes over `resume` (zeroed for the ordinary
 * case of hashing from the start); the worker frees the request when done.
 */
static void queue_file_for_scan(const char *path, int64_t fileid,
				uint64_t filesize, uint64_t mtime,
				struct scan_resume *resume)
{
	static uint64_t position;	/* consumer thread only */
	struct file_to_scan *file = malloc(sizeof(*file));

	abort_on(!file);
	file->path = strdup(path);
	abort_on(!file->path);
	file->fileid = fileid;
	file->filesize = filesize;
	file->mtime = mtime;
	if (resume->csum) {
		file->resume = malloc(sizeof(*file->resume));
		abort_on(!file->resume);
		*file->resume = *resume;
		resume->csum = resume->ext_csum = NULL;	/* the request owns them */
	} else {
		file->resume = NULL;
	}
	file->file_position = ++position;
	file->next = NULL;

	/* Only the bytes still to be read are this run's work. */
	pscan_set_progress(1, filesize - file_resume_off(file));
	scan_workq_push(file);
}

/*
 * Queue every file a checkpoint is waiting on, ahead of the walk (#159).
 *
 * The walk would find them eventually, but "eventually" on a tree of millions
 * of files is minutes - and a 53 GiB image that is already 90% hashed is the
 * one file most worth finishing, both because it is nearly done and because
 * every minute it waits is another minute an interruption costs its tail. The
 * largest-first csum queue cannot help: it only orders what has been found.
 *
 * These go onto the same file queue the walkers feed, so __scan_file() does all
 * the deciding as usual - staleness, resume, generation, hardlinks. Being at
 * the head of a FIFO nothing else has pushed to yet is the entire mechanism.
 * The walk will meet these files again later and skip them, because by then
 * __scan_file() has recorded their inodes (see seen_inode).
 *
 * A checkpoint is only honoured for a file under one of this run's roots: the
 * hashfile may describe trees this run was not asked about, and hashing those
 * would be doing work the user did not request. Anything declined is simply
 * left to the walk, which applies the same rules.
 *
 * And only for a file the walk would reach from that root (walk_would_reach()):
 * below a subdirectory only with -r, and through no directory that is
 * excluded, a symlink or another filesystem. An exclude works only because the
 * walk never enters the directory, so a prefix match seeded a file under
 * `--exclude vm` all the same (#281).
 */
static bool walk_would_reach(struct dbhandle *db, const char *root,
			     const char *path)
{
	_cleanup_(freep) char *dir = strdup(path);
	char *p;

	if (!dir)
		return false;
	if (strcmp(dir, root) == 0)
		return true;			/* the root itself */
	for (p = dir + strlen(root);; *p = '/') {
		struct statx st;

		p = strchr(p + 1, '/');
		if (!p)
			return true;		/* the file's own component */
		if (!options.recurse_dirs)
			return false;
		*p = '\0';
		/* longpath-ok: as for the file below; declining is safe. */
		if (statx(AT_FDCWD, dir, AT_SYMLINK_NOFOLLOW,
			  STATX_BASIC_STATS, &st) ||
		    !(st.stx_mask & STATX_BASIC_STATS) ||
		    !S_ISDIR(st.stx_mode) || !check_file(db, dir, &st, true))
			return false;
	}
}

static void seed_checkpointed_files(struct dbhandle *db)
{
	char **paths;
	int n, seeded = 0;

	/* No hashfile, no checkpoints. */
	if (!options.hashfile)
		return;
	if (dbfile_load_checkpointed_paths(db, &paths, &n))
		return;

	for (int i = 0; i < n; i++) {
		struct statx st;

		const char *root = path_under_a_root(paths[i]);

		if (!root || !walk_would_reach(db, root, paths[i]))
			continue;
		/* longpath-ok: seeding is only a shortcut, so declining is
		 * always safe - a path over PATH_MAX fails here and is left to
		 * the walk, which reaches it from a directory fd (#117). */
		if (statx(AT_FDCWD, paths[i], AT_SYMLINK_NOFOLLOW,
			  STATX_BASIC_STATS, &st) ||
		    !(st.stx_mask & STATX_BASIC_STATS) || !S_ISREG(st.stx_mode))
			continue;
		/* parent_checked: this is not a top-level seed, so a rejection
		 * must not count as a root that failed to lock. */
		if (!check_file(db, paths[i], &st, true))
			continue;

		fileq_push(paths[i], &st);
		seeded++;
	}

	if (seeded)
		vprintf("Resuming %d partially hashed file%s before the walk\n",
			seeded, seeded == 1 ? "" : "s");

	for (int i = 0; i < n; i++)
		free(paths[i]);
	free(paths);
}

/*
 * Open for reading a file the walk listed as regular. Anything may have been
 * put at that name since the walker's statx, and opening a FIFO without
 * O_NONBLOCK waits for a writer that never comes: on the consumer thread that
 * stops the whole walk, on a csum worker it stops the run at its end, and
 * SA_RESTART restarts the open after the first Ctrl-C. So the open neither
 * blocks nor follows a symlink (#278), and what it opened must still be a
 * regular file.
 *
 * O_NOATIME: a scan reads every byte of every file, and must not stamp every
 * file as read, which also costs a metadata write per file on a relatime
 * mount. Only the owner (or CAP_FOWNER) may ask, and that is decided per file,
 * so an EPERM is retried without it rather than remembered.
 *
 * Returns the descriptor, back in blocking mode, or -1 with errno set. A name
 * that is no longer a regular file sets *not_regular instead of errno; the
 * caller counts it as SCAN_SKIP_NOT_REGULAR, as __scan_file() does.
 *
 * open_listed() takes the access mode, for the probe, which asks for O_RDWR.
 */
static int open_listed(const char *path, int mode, bool *not_regular)
{
	const int flags = mode | O_NOFOLLOW | O_NONBLOCK;
	int fd = longpath_open(path, flags | O_NOATIME);
	struct stat st;
	int fl;

	*not_regular = false;
	if (fd == -1 && errno == EPERM)
		fd = longpath_open(path, flags);
	if (fd == -1)
		return -1;
	if (fstat(fd, &st) == -1)
		goto fail;
	if (!S_ISREG(st.st_mode)) {
		*not_regular = true;
		close(fd);
		return -1;
	}
	/* Means nothing on a regular file, but no read should see it. */
	fl = fcntl(fd, F_GETFL);
	if (fl == -1 || fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) == -1)
		goto fail;
	return fd;
fail:
	fl = errno;
	close(fd);
	errno = fl;
	return -1;
}

static int open_listed_file(const char *path, bool *not_regular)
{
	return open_listed(path, O_RDONLY, not_regular);
}

/*
 * The locked filesystem is settled as unusable: say so, and stop the walk.
 * Returns false, which fs_dedupe_probe_settled() hands back.
 */
static bool fs_probe_refuse(void)
{
	report_fs_unusable();
	filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
	/*
	 * The walkers have to stop too. Without this they readdir/statx the
	 * whole tree after the error is already on screen - minutes of pure
	 * metadata I/O on a big one, which reads as a hang - because the
	 * consumer's error stops the hashing, not the walk that feeds it.
	 */
	atomic_store_explicit(&walk_abort, true, memory_order_relaxed);
	return false;
}

/*
 * A file that cannot host the probe: the walk offers the next one, until
 * FS_PROBE_MAX_UNASKED of them have gone by with the question still open.
 */
static bool fs_probe_not_asked(const char *path, const char *why)
{
	if (verbose) {
		declare_display_path(disp, path);

		vprintf("Not asking %s about FIDEDUPERANGE support: %s\n",
			disp, why);
	}
	if (++locked_fs.dedupe_probe_unasked < FS_PROBE_MAX_UNASKED)
		return true;
	return fs_probe_refuse();
}

/*
 * Settle whether the locked filesystem can be deduplicated, by asking one of
 * its files for FIDEDUPERANGE (#224). Returns false only once the answer is
 * settled as unusable -- a definite no, or enough files having declined that
 * continuing would mean reading the tree to learn nothing.
 *
 * Called from the single file consumer, so the counters need no lock. A file
 * can fail to answer for reasons of its own, so an inconclusive result moves on
 * to the next file rather than condemning the tree.
 */
static bool fs_dedupe_probe_settled(const char *path, const struct statx *st)
{
	/*
	 * The ioctl's destination must be writable or the caller's own, so
	 * this opens O_RDWR, and O_RDONLY for a file we own but may not write
	 * (the dedupe phase opens every file that way, and the kernel accepts
	 * it). It issues a real dedupe request, which cannot change anything
	 * anyone can observe about the file (see dedupe_probe_fd).
	 *
	 * A file that cannot host the probe - too small to hold the two
	 * ranges it compares, or not one we may write - is not asked, and
	 * does not count toward FS_PROBE_MAX_TRIES: it says nothing about the
	 * filesystem, and a tree whose first files are small or read-only
	 * would otherwise be refused on a filesystem that supports the ioctl.
	 * Only a read-only mount, which no file of it can get past, still
	 * counts.
	 *
	 * Both opens go through open_listed(): the name may be a FIFO by now,
	 * and a read-only open of one waits for a writer, holding up the walk.
	 */
	bool owned_fallback = false, not_regular;
	_cleanup_(closefd) int fd = open_listed(path, O_RDWR, &not_regular);
	enum dedupe_support support;

	if (fd == -1 && !not_regular && errno != EROFS &&
	    st->stx_uid == geteuid()) {
		fd = open_listed(path, O_RDONLY, &not_regular);
		owned_fallback = true;
	}
	/*
	 * No longer a regular file: __scan_file() skips and counts it, and it
	 * says nothing about the filesystem.
	 */
	if (fd == -1 && not_regular)
		return true;
	if (fd == -1 && errno != EROFS)
		return fs_probe_not_asked(path, "it cannot be opened for it");
	if (fd != -1 && !dedupe_probe_len(fd, st->stx_size))
		return fs_probe_not_asked(path, "it is too small");

	support = fd == -1 ? DEDUPE_SUPPORT_UNKNOWN
			   : dedupe_probe_fd(fd, st->stx_size);
	/*
	 * Through a read-only fd, a kernel that predates owner dedupe answers
	 * EINVAL for the file, not the filesystem.
	 */
	if (owned_fallback && support == DEDUPE_SUPPORT_UNKNOWN)
		return fs_probe_not_asked(path, "it is not writable");

	switch (support) {
	case DEDUPE_SUPPORT_YES:
		locked_fs.dedupe = DEDUPE_SUPPORT_YES;
		vprintf("Filesystem supports FIDEDUPERANGE; scanning.\n");
		return true;
	case DEDUPE_SUPPORT_UNKNOWN:
		if (++locked_fs.dedupe_probe_tries < FS_PROBE_MAX_TRIES) {
			declare_display_path(disp, path);

			vprintf("Could not settle FIDEDUPERANGE support from "
				"%s; trying another file\n", disp);
			return true;	/* let the walk offer another file */
		}
		break;			/* budget spent; report what we know */
	case DEDUPE_SUPPORT_NO:
		locked_fs.dedupe = DEDUPE_SUPPORT_NO;
		break;
	}

	return fs_probe_refuse();
}

/*
 * Whether a binary older than FILE_HOLE_EXTENT_CHECKED read the gap before
 * extent i into its digest. The scan skips only whole hash blocks of hole, and
 * only when it reaches one from a data extent or from the start of the file, so
 * a hole after one of those that starts and ends on a block boundary is the
 * case that was always right; any other gap before an extent may have been
 * read. Erring wide costs one rehash.
 */
static bool hole_read_before(const struct fiemap *fiemap, unsigned int i)
{
	const struct fiemap_extent *e = &fiemap->fm_extents[i];
	uint64_t prev_end = 0;
	bool prev_skip = false;

	if (i > 0) {
		const struct fiemap_extent *p = &fiemap->fm_extents[i - 1];

		prev_end = p->fe_logical + p->fe_length;
		prev_skip = p->fe_flags & FIEMAP_SKIP_FLAGS;
	}
	return e->fe_logical > prev_end &&
	       (prev_skip || prev_end % blocksize || e->fe_logical % blocksize);
}

/*
 * Whether an up-to-date row can stand, for a row an older binary hashed. An
 * unchanged file is never hashed again, so whatever such a binary got wrong
 * would stay for good. Three things, each only possible next to a
 * preallocated extent or a hole:
 *
 * - #273: a whole read buffer was filled with zeroes whenever it touched an
 *   UNWRITTEN extent, so the digest may be wrong (FILE_UNWRITTEN_CHECKED);
 * - the extent holding EOF, running past the file size and followed by a
 *   preallocated extent, got no row (FILE_EOF_EXTENT_CHECKED);
 * - a hole the scan read rather than skipped was hashed into the next data
 *   extent's digest (FILE_HOLE_EXTENT_CHECKED, hole_read_before()).
 *
 * One fiemap per such row, once: a file that has none gets the bits and is
 * not asked again, and one that has any is rehashed, which sets them too.
 *
 * A file that cannot be opened or mapped keeps its row and is asked again
 * next run: hashing would fail on it the same way.
 */
static bool scan_row_ok(const char *path, int64_t fileid, uint64_t size,
			unsigned int flags)
{
	bool not_regular;
	_cleanup_(closefd) int fd = open_listed_file(path, &not_regular);
	_cleanup_(freep) struct fiemap *fiemap = NULL;

	if (fd == -1)
		return true;
	fiemap = do_fiemap(fd);
	if (!fiemap)
		return true;

	for (unsigned int i = 0; i < fiemap->fm_mapped_extents; i++) {
		struct fiemap_extent *e = &fiemap->fm_extents[i];

		if (!(flags & FILE_HOLE_EXTENT_CHECKED) &&
		    !(e->fe_flags & FIEMAP_SKIP_FLAGS) &&
		    e->fe_logical < size && hole_read_before(fiemap, i))
			return false;

		if (e->fe_flags & FIEMAP_EXTENT_UNWRITTEN) {
			if (!(flags & FILE_UNWRITTEN_CHECKED))
				return false;
		} else if (!(flags & FILE_EOF_EXTENT_CHECKED) &&
			   !(e->fe_flags & FIEMAP_EXTENT_LAST) &&
			   e->fe_logical < size &&
			   e->fe_logical + e->fe_length > size) {
			return false;
		}
	}

	dbfile_lock();
	if (scan_write_begin() == 0) {
		dbfile_add_file_flags(scan_writer, fileid, FILE_SCAN_CHECKED);
		scan_write_end();
	}
	dbfile_unlock();
	return true;
}

/*
 * Returns nonzero on fatal errors only
 * This function schedules csum_whole_file()
 * The caller must call check_file() before and must not call
 * this if path is not a regular file.
 */
static int __scan_file(char *path, struct dbhandle *db, struct statx *st)
{
	int ret;
	_cleanup_(file_cleanup) struct file dbfile = {0,};
	int64_t fileid = 0;
	bool file_renamed, unchanged, resumed = false;
	struct scan_resume resume = {0,};

	/*
	 * Every producer stats without following symlinks and checks the mode,
	 * so this is a file that stopped being one; skip it rather than abort
	 * the run and lose the open batch (#278).
	 */
	if (!S_ISREG(st->stx_mode)) {
		filescan_count_skip(SCAN_SKIP_NOT_REGULAR);
		return 0;
	}

	pscan_examined();	/* count every file the listing walk visits */
	scan_read_tick(db);

	if (locked_fs.is_btrfs && !subvol_cache_get(stx_to_dev(st), &dbfile.subvol)) {
		_cleanup_(closefd) int fd;
		bool not_regular;

		fd = open_listed_file(path, &not_regular);
		if (fd == -1 && not_regular) {
			filescan_count_skip(SCAN_SKIP_NOT_REGULAR);
			return 0;
		}
		if (fd == -1) {
			declare_display_path(disp, path);

			eprintf("Error %d: %s while opening file \"%s\". "
				"Skipping.\n", errno, strerror(errno),
				disp);
			filescan_count_errno_skip(errno);
			return 0;
		}

		/*
		 * Inodes between subvolumes on a btrfs file system
		 * can have the same i_ino. Get the subvolume id of
		 * our file so hard link detection works. This is constant
		 * within a subvolume (one st_dev), so cache it per device.
		 */
		ret = lookup_btrfs_subvol(fd, &(dbfile.subvol));
		if (ret) {
			declare_display_path(disp, path);

			eprintf("Error %d: %s while finding subvol for file "
				"\"%s\". Skipping.\n", ret, strerror(ret),
				disp);
			filescan_count_errno_skip(ret);
			return 0;
		}

		subvol_cache_put(stx_to_dev(st), dbfile.subvol);
	}

	/*
	 * Another hardlink to an inode we already wrote this scan. Its filerec
	 * is pending in the uncommitted batch and thus invisible to the read
	 * connection below, so re-storing it would corrupt the batch (see
	 * seen_inodes). One filerec per inode is enough, so skip it.
	 */
	if (seen_inode(st->stx_ino, dbfile.subvol))
		return 0;

	/*
	 * Check the database to see if that file need rescan or not.
	 */
	ret = dbfile_describe_file(db, st->stx_ino, dbfile.subvol, &dbfile);
	if (ret) {
		vprintf("dbfile_describe_file failed\n");
		return 0;
	}

	file_renamed = is_file_renamed(dbfile.filename, path);
	unchanged = dbfile.mtime == timestamp_to_nano(st->stx_mtime)
		    && dbfile.size == st->stx_size;

	/* Database is up-to-date, nothing more to do */
	if (unchanged && dbfile.digest_valid && !file_renamed &&
	    ((dbfile.flags & FILE_SCAN_CHECKED) == FILE_SCAN_CHECKED ||
	     scan_row_ok(path, dbfile.id, dbfile.size, dbfile.flags))) {
		mark_file_seen(dbfile.id);	/* still on disk: prune can skip it */
		return 0;
	}

	unsigned int seq = scan_next_seq();

	dbfile.ino = st->stx_ino;
	dbfile.size = st->stx_size;
	if (file_set_filename(&dbfile, path)) {
		declare_display_path(disp, path);

		eprintf("Out of memory storing \"%s\". Skipping.\n",
			disp);
		filescan_count_skip(SCAN_SKIP_UNREADABLE);
		return 0;
	}
	dbfile.mtime = timestamp_to_nano(st->stx_mtime);
	dbfile.dedupe_seq = seq;

	/*
	 * No digest, but the file is as an earlier run last saw it: that run was
	 * interrupted partway through hashing it, and may have left enough state
	 * to carry on from (#159). Only its own hashing is picked up - the row
	 * itself stays exactly as it was, since rewriting it would cascade the
	 * checkpoint and the hashes already stored straight back out.
	 */
	if (dbfile.id && unchanged && !dbfile.digest_valid && !file_renamed)
		resumed = resume_scan(db, dbfile.id, dbfile.size,
				      dbfile.mtime, dbfile.filename, &resume);

	/*
	 * Resuming keeps the existing row - replacing it would cascade away the
	 * checkpoint and the hashes the resume is built on - but moves it into
	 * this run's generation. The one it carries is the interrupted run's,
	 * which a dedupe phase since then may have drawn level with, and a file
	 * at or below that watermark is one dedupe never looks at.
	 */
	if (resumed) {
		fileid = dbfile.id;
		dbfile_lock();
		if (scan_write_begin() == 0) {
			dbfile_update_dedupe_seq(scan_writer, fileid, seq);
			scan_write_end();
		}
		dbfile_unlock();
	} else {
		fileid = store_file_row(&dbfile, path, file_renamed);
	}
	if (!fileid) {
		scan_resume_drop(&resume);
		return 0;
	}
	mark_file_seen(fileid);		/* on disk: the prune can skip it */

	/* Remember this inode so later hardlinks to it are skipped. */
	mark_inode_seen(dbfile.ino, dbfile.subvol);

	queue_file_for_scan(path, fileid, st->stx_size, dbfile.mtime, &resume);
	return 0;
}

/* The entry point for files passed by the user */
int scan_file(char *in_path, struct dbhandle *db)
{
	struct statx st;
	/*
	 * Zeroed, not just realpath'd into: realpath() writes up to the
	 * terminator and leaves the rest of the buffer as whatever was on the
	 * stack, and this path is then handed to the exclude matcher, whose
	 * PCRE2 JIT reads a word at a time past the end of the string. The read
	 * is harmless but the branch on undefined bytes is not something to
	 * leave in place. Once per scan root, so the memset costs nothing.
	 */
	char path[PATH_MAX] = {0};
	int ret;

	/*
	 * Sanitize the file name and get absolute path. This avoids:
	 *
	 * - needless filerec writes to the db when we have
	 *   effectively the same filename but the components have extra '/'
	 *
	 * - Absolute path allows the user to re-run this hash from
	 *   any directory.
	 */
	/*
	 * longpath-ok: this is the scan root -- the one place a path is still
	 * bounded by PATH_MAX, and the reason is right below.
	 */
	if (realpath(in_path, path) == NULL) {
		/*
		 * A root whose *resolved* path exceeds PATH_MAX is the one long-path
		 * shape oans cannot handle: realpath() has nowhere to put the answer,
		 * and every later stage keys off this canonical string. Deep trees
		 * under a reachable root are fully supported (#117) -- say which case
		 * this is instead of leaving the user with a bare ENAMETOOLONG.
		 */
		if (errno == ENAMETOOLONG) {
			declare_display_path(disp, in_path);

			eprintf("Skipping %s: its absolute path exceeds PATH_MAX (%d). "
				"Files *below* a reachable root may be any depth; "
				"only the root itself is limited. Scan a shorter "
				"ancestor, or bind-mount this directory somewhere "
				"shorter.\n", disp, PATH_MAX);
			filescan_count_skip(SCAN_SKIP_PATH_TOO_LONG);
			nr_roots_unusable++;
			return 0;
		}
		declare_display_path(disp, in_path);

		eprintf("Error %d: %s while getting path to file %s. "
			"Skipping.\n",
			errno, strerror(errno), disp);
		filescan_count_errno_skip(errno);
		nr_roots_unusable++;
		return 0;
	}

	/* longpath-ok: `path` is the realpath'd root, so it fits by construction. */
	ret = statx(0, path, 0, STATX_BASIC_STATS, &st);
	if (ret || !(st.stx_mask & STATX_BASIC_STATS)) {
		declare_display_path(disp, path);

		eprintf("Error %d: %s while stating file %s. "
			"Skipping.\n",
			errno, strerror(errno), disp);
		filescan_count_errno_skip(errno);
		nr_roots_unusable++;
		return 0;
	}

	/*
	 * Seed the parallel walk. check_file() here runs on the main thread and
	 * locks onto the target filesystem (initialising locked_fs) before any
	 * walker starts. Regular files go straight to the consumer queue;
	 * directories are handed to the walker pool. filescan_walk_run() then
	 * does the actual traversal and scanning.
	 */
	if (!check_file(db, path, &st, false))
		return 0;

	g_ptr_array_add(scan_root_paths, g_strdup(path));
	if (S_ISREG(st.stx_mode))
		fileq_push(path, &st);
	else
		dirq_push(strdup(path));
	nr_roots_seeded++;
	return 0;
}

/* Check if the block starting at buf is full of zeroes */
static inline int is_block_zeroed(void *buf)
{
	return buf && ((int*)buf)[0] == 0 && !memcmp(buf, buf + 1, blocksize - 1);
}

/*
 * Ensure *arr can hold at least `index + 1` elements of `elem_size`. The
 * counts in allocate_hashes() are estimates; when one falls short we grow
 * geometrically (double) rather than by one element at a time, so a run of
 * short estimates costs O(log n) reallocs instead of O(n) reallocs / O(n^2)
 * copying on a fragmented file.
 */
static int ensure_hash_capacity(void **arr, unsigned int *count,
				unsigned int index, size_t elem_size)
{
	void *retp;
	unsigned int newcount;

	if (index < *count)
		return 0;

	newcount = *count ? *count * 2 : 4;
	retp = realloc(*arr, elem_size * newcount);
	if (!retp)
		return -ENOMEM;
	*arr = retp;
	*count = newcount;
	return 0;
}

/*
 * Write the block digests gathered so far to the hashfile and reset the batch.
 *
 * Takes the write lock itself: unlike the end-of-file store this runs in the
 * middle of the read+hash loop, with no lock held. Uses the same batched-writer
 * bracket as everything else on the scan path, so the rows join the current
 * transaction rather than forcing a commit of their own.
 */
static int store_block_batch(struct hashes *hashes)
{
	int ret;

	if (!hashes->blocks_index)
		return 0;

	ret = dbfile_store_block_hashes(hashes->db, hashes->fileid,
					hashes->blocks_index, hashes->blocks);
	if (ret)
		return ret;

	hashes->blocks_flushed += hashes->blocks_index;
	hashes->blocks_index = 0;
	return 0;
}

/* The same, for the extent digests staged so far. */
static int store_extent_batch(struct hashes *hashes)
{
	int ret;

	if (!hashes->extents_index)
		return 0;

	ret = dbfile_store_extent_hashes(hashes->db, hashes->fileid,
					 hashes->extents_index, hashes->extents);
	if (ret)
		return ret;

	hashes->extents_index = 0;
	return 0;
}

static int flush_block_hashes(struct hashes *hashes)
{
	int ret;

	if (!hashes->blocks_index)
		return 0;

	dbfile_lock();
	ret = scan_write_begin();
	if (ret) {
		dbfile_unlock();
		return ret;
	}

	ret = store_block_batch(hashes);
	if (ret)
		scan_write_abort();
	else
		ret = scan_write_end();
	dbfile_unlock();

	return ret;
}

/*
 * Record how far this file has been hashed, so an interrupted run resumes here
 * rather than at byte zero (#159).
 *
 * Everything the resume needs lands in one transaction: the hashes for the
 * region just covered, and the checkpoint that claims that region is done. That
 * is what makes a kill at any instant safe - the two can never be committed
 * apart, so a resumed scan can neither skip a region nor hash one twice.
 *
 * Committed rather than left to the batched writer's ten-second cadence: a
 * checkpoint that is still in an open transaction protects nothing, and the
 * point of the exercise is to survive the process dying.
 */
static int write_checkpoint(struct hashes *hashes, struct scan_ctxt *ctxt,
			    uint64_t mtime)
{
	int ret;
	size_t len = running_checksum_state_size();
	_cleanup_(freep) void *file_state = malloc(len);
	_cleanup_(freep) void *ext_state = malloc(len);
	struct scan_checkpoint cp = {
		.loff		= ctxt->off,
		.size		= ctxt->filesize,
		.mtime		= mtime,
		.file_state	= file_state,
		.ext_state	= ext_state,
	};

	if (!file_state || !ext_state)
		return -ENOMEM;

	ret = running_checksum_save(ctxt->file_csum, file_state, len);
	if (ret)
		return ret;

	/*
	 * An extent digest in progress covers bytes the file digest has already
	 * consumed, so it has to be carried too - otherwise resuming would have
	 * to re-read back to the start of the extent, which on a file laid out
	 * as one extent is the whole file. Record which extent it belongs to so
	 * the resume can tell the layout has not moved under it.
	 */
	if (ctxt->extent_csum) {
		struct fiemap_extent *e = get_extent(ctxt->fiemap, ctxt->off,
						     &ctxt->extent_cursor);

		if (!e)
			return -EINVAL;
		ret = running_checksum_save(ctxt->extent_csum, ext_state, len);
		if (ret)
			return ret;
		cp.ext_loff = e->fe_logical;
		cp.ext_len = e->fe_length;
		cp.has_ext_state = true;
	}

	dbfile_lock();
	ret = scan_write_begin();
	if (ret) {
		dbfile_unlock();
		return ret;
	}

	ret = store_extent_batch(hashes);
	if (!ret)
		ret = store_block_batch(hashes);
	if (!ret)
		ret = dbfile_store_checkpoint(hashes->db, hashes->fileid, &cp);
	if (ret)
		scan_write_abort();
	else
		ret = scan_write_flush();
	dbfile_unlock();

	return ret;
}

/*
 * Release a queued file - path included, so this is the whole request and a
 * caller that only wants to throw one away needs nothing else. Its resume
 * checksums are dropped too: they belong to the file_to_scan until
 * adopt_resume() hands them to the scan context, and every early return before
 * that point comes through here.
 */
static void free_file_to_scan(struct file_to_scan **filep)
{
	struct file_to_scan *file = *filep;

	if (!file)
		return;
	if (file->resume) {
		scan_resume_drop(file->resume);
		free(file->resume);
	}
	free(file->path);
	free(file);
}

/*
 * Adopt what an interrupted run left behind, now that the fiemap is in hand.
 *
 * The carried extent digest covers part of one specific extent, so it means
 * nothing if that extent has been rewritten - and mtime and size, what normally
 * stands for "unchanged", need not move when a file is defragmented or deduped
 * by something else. So the one record the resume depends on is checked
 * directly, and if it moved the whole checkpoint is describing a layout that no
 * longer exists (#159).
 *
 * Nothing is taken over until that check passes, so declining costs no unwind:
 * the context is still the from-scratch one. Everything stored for the file
 * goes, though, including the checkpoint itself.
 */
static bool decline_resume(struct scan_ctxt *ctxt, struct file_to_scan *file,
			   struct pscan_thread *tprogress, struct dbhandle *db,
			   const char *why)
{
	struct scan_resume *r = file->resume;

	if (verbose) {
		declare_display_path(disp, file->path);

		vprintf("%s: %s at %"PRIu64" bytes; hashing from the start\n",
			disp, why, r->off);
	}
	scan_resume_drop(r);
	ctxt->extent_cursor = 0;

	/* The skipped bytes are back on the bill, here and in the run-wide
	 * total __scan_file() sized without them. The row's path and size are
	 * already right. */
	tprogress->file_scanned_bytes = 0;
	pscan_set_progress(0, r->off);
	r->off = 0;

	dbfile_lock();
	if (scan_write_begin() == 0) {
		dbfile_remove_hashes(db, file->fileid);
		dbfile_remove_checkpoint(db, file->fileid);
		scan_write_end();
	}
	dbfile_unlock();
	return false;
}

static bool adopt_resume(struct scan_ctxt *ctxt, struct file_to_scan *file,
			 struct pscan_thread *tprogress, struct dbhandle *db)
{
	struct scan_resume *r = file->resume;
	struct fiemap_extent *e = get_extent(ctxt->fiemap, r->off,
					     &ctxt->extent_cursor);

	/*
	 * A version 1 checkpoint was written by a binary that hashed a hole it
	 * read into the next extent's digest. What it hashed before the offset
	 * survives the resume - the extent rows it stored, which
	 * dbfile_remove_hashes_from() keeps, and the digest in progress - and the
	 * row this run finishes is marked as hashed by this binary, so a wrong
	 * digest would stay for good. Refuse it if any data extent the old run
	 * reached sits behind a hole it may have read. Only here: a checkpoint
	 * saved again is version 2, and the evidence is gone.
	 */
	if (r->v1) {
		for (unsigned int i = 0; i < ctxt->fiemap->fm_mapped_extents; i++) {
			const struct fiemap_extent *x =
				&ctxt->fiemap->fm_extents[i];

			if (x->fe_logical >= r->off)
				break;
			if (!(x->fe_flags & FIEMAP_SKIP_FLAGS) &&
			    hole_read_before(ctxt->fiemap, i))
				return decline_resume(ctxt, file, tprogress, db,
					"an older binary's checkpoint follows a hole it may have hashed");
		}
	}

	if (r->ext_csum) {
		if (!e || e->fe_logical != r->ext_loff ||
		    e->fe_length != r->ext_len)
			return decline_resume(ctxt, file, tprogress, db,
				"extent layout changed since the checkpoint");
		/*
		 * An extent digest in progress has hashed part of its extent,
		 * so the offset lies inside it. One that has not reached the
		 * extent yet was started in the hole before it by an older
		 * binary, and holds that hole's zeroes.
		 */
		if (e->fe_logical >= r->off)
			return decline_resume(ctxt, file, tprogress, db,
				"the checkpoint's extent state covers a hole");
	} else if (!options.only_whole_files && e &&
		   e->fe_logical < r->off &&
		   !(e->fe_flags & FIEMAP_SKIP_FLAGS)) {
		/*
		 * No extent digest in progress, yet the offset is inside a data
		 * extent: an only_whole_files run wrote this checkpoint, and it
		 * kept no extent state (#281). Resumed, the extent's digest
		 * would cover only the part from here on - wrong for good, and
		 * silently, since a digest cannot be checked.
		 */
		return decline_resume(ctxt, file, tprogress, db,
			"the checkpoint carries no extent state");
	}

	/* free_scan_ctxt() owns the checksums from here on. */
	finish_running_checksum(ctxt->file_csum, NULL);
	ctxt->file_csum = r->csum;
	ctxt->extent_csum = r->ext_csum;
	ctxt->off = r->off;
	r->csum = r->ext_csum = NULL;
	return true;
}

static int add_block_hash(struct hashes *hashes,
			  uint64_t loff, unsigned char *digest)
{
	int ret;

	/*
	 * Full batch: drain it before adding, so the array never grows past
	 * BLOCK_BATCH_MAX no matter how large the file is (#161).
	 */
	if (hashes->blocks_index >= block_batch_max) {
		ret = flush_block_hashes(hashes);
		if (ret)
			return ret;
	}

	ret = ensure_hash_capacity((void **)&hashes->blocks,
				   &hashes->blocks_count,
				   hashes->blocks_index,
				   sizeof(struct block_csum));
	if (ret)
		return ret;

	hashes->blocks[hashes->blocks_index].loff = loff;
	memcpy(hashes->blocks[hashes->blocks_index].digest, digest, DIGEST_LEN);
	hashes->blocks_index++;
	return 0;
}

/*
 * True if nothing in [start, start + len) is backed by data: every byte of it
 * lies in a hole or in an extent with FIEMAP_SKIP_FLAGS (preallocated or
 * inline), and at least one such extent overlaps it. That area reads back as
 * zeroes, so the caller may fake it instead of reading it.
 *
 * It must be the *whole* area (#273). This used to answer true as soon as any
 * extent it reached was preallocated, and on a hole it took the next extent
 * without checking that it starts inside the area at all - so a buffer of real
 * data followed by a preallocated tail was hashed as zeroes, and two different
 * files got one digest.
 *
 * `cursor` is the caller's get_extent() resume hint (see fiemap.c). The scan
 * queries strictly increasing offsets, so without a hint every call rescans the
 * extent array from index 0 - quadratic in the extent count. On a heavily
 * fragmented file (65k extents in 1 GiB is ordinary for btrfs CoW, and dedupe
 * itself fragments) that dominated the scan at ~49% of CPU. Only the lookup at
 * `start` is written back: that is the offset the caller asks about next, and
 * a hint pointing further ahead would be stale for it.
 */
static bool is_area_ignored(struct fiemap *fiemap, size_t start, size_t len,
			    unsigned int *cursor)
{
	size_t end = start + len;
	unsigned int cur = cursor ? *cursor : 0;
	bool first = true, skipped = false;

	while (start < end) {
		struct fiemap_extent *e = get_extent(fiemap, start, &cur);

		if (first && cursor)
			*cursor = cur;
		first = false;

		/* The rest of the area is a hole. */
		if (!e || e->fe_logical >= end)
			break;

		if (!(e->fe_flags & FIEMAP_SKIP_FLAGS))
			return false;

		skipped = true;
		start = e->fe_logical + e->fe_length;
	}

	return skipped;
}

/*
 * Check if the block starting at off should be ignored.
 */
static inline bool is_block_ignored(struct fiemap *fiemap, size_t off,
				    unsigned int *cursor)
{
	return is_area_ignored(fiemap, off, blocksize, cursor);
}

/*
 * Holes (unmapped regions) are not reported by FIEMAP, so get_extent() returns
 * the next mapped extent for an offset inside a hole, or NULL past the last
 * extent (a trailing hole). Reading and hashing a large hole (e.g. the 1 TiB of
 * zeroes behind `truncate -s 1T`) is pure waste, so we skip whole blocks that
 * are entirely holes. We work in blocks, aligned to the file start, so block
 * boundaries - and therefore block hashes - stay identical to a plain read; a
 * block that only partially overlaps a hole is still read (its hole bytes come
 * back as zeroes) and hashed normally.
 */

/*
 * True if the block [off, off + blocksize) maps no data: `e`, the result of
 * get_extent(fiemap, off, ...), is either NULL (off is past the last extent, a
 * trailing hole) or a mapped extent that starts beyond this block.
 */
static inline bool block_is_hole(const struct fiemap_extent *e, size_t off)
{
	return !e || e->fe_logical >= off + blocksize;
}

/*
 * If the block at ctxt->off is entirely a hole, return the length of the
 * block-aligned run of all-hole blocks starting there; otherwise 0.
 */
static size_t hole_run_length(struct scan_ctxt *ctxt)
{
	struct fiemap_extent *e = get_extent(ctxt->fiemap, ctxt->off,
					     &ctxt->extent_cursor);

	if (!block_is_hole(e, ctxt->off))
		return 0;			/* block holds some data */

	/*
	 * A trailing hole (no extent follows) runs to EOF, which need not be
	 * block-aligned. Flooring here would leave the final partial block
	 * unconsumed: nothing can read it (it maps no data, so fill_buffer caps
	 * the read at zero bytes), the loop would exit with off < filesize, and
	 * the caller would report the file as "changed while hashing" and skip
	 * it - permanently, on every run. Only an *interior* hole floors, so
	 * that the block holding the first data byte is read whole.
	 */
	if (!e)
		return ctxt->filesize - ctxt->off;

	/* Stop at the block that first contains data (floor to block size). */
	return (e->fe_logical / blocksize) * blocksize - ctxt->off;
}

/*
 * First block-aligned offset at or after `from` whose block is entirely a hole
 * (or filesize if none before EOF). fill_buffer() caps reads here so a buffer
 * never pulls in a full hole-block; sub-block hole tails before it are still
 * read (as zeroes) so blocks stay aligned to the file start.
 */
static size_t next_hole_block(struct scan_ctxt *ctxt, size_t from)
{
	unsigned int cur = ctxt->extent_cursor;
	size_t b = from;

	for (;;) {
		struct fiemap_extent *e = get_extent(ctxt->fiemap, b, &cur);

		if (block_is_hole(e, b))
			return b;		/* block [b, b+blocksize) is all hole */

		/* Skip past this extent's data, up to the next block boundary. */
		b = e->fe_logical + e->fe_length;
		b = ((b + blocksize - 1) / blocksize) * blocksize;
		if (b >= ctxt->filesize)
			return ctxt->filesize;
	}
}

static int process_block(char *buf, unsigned int bsize,
		size_t file_off, struct hashes *hashes)
{
	unsigned char digest[DIGEST_LEN];
	checksum_block(buf, bsize, digest);
	return add_block_hash(hashes, file_off, digest);
}

/*
 * Processes entire blocks from buffer.
 * Partial blocks are ignored: the buffer needs to be refilled.
 * Returns the total of bytes processed.
*/
static ssize_t process_blocks(struct scan_ctxt *ctxt, struct buffer *buffer,
			      struct hashes *hashes)
{
	int ret = 0;
	unsigned int nb_blocks = buffer->dl_len / blocksize;
	size_t curr_file_off = ctxt->off;

	/* We do not actually need to process the blocks */
	if (!options.do_block_hash || buffer->faked)
		return buffer->dl_len;

	for (unsigned int i = 0; i < nb_blocks; i++) {
		if (!is_block_ignored(ctxt->fiemap, curr_file_off,
				      &ctxt->extent_cursor) &&
		    !(options.skip_zeroes &&
		      is_block_zeroed(buffer->buf + i * blocksize))) {
			ret = process_block(buffer->buf + i * blocksize,
					    blocksize, curr_file_off, hashes);
			if (ret)
				return ret;
		}

		curr_file_off += blocksize;
	}

	return nb_blocks * blocksize;
}

static int store_extent(struct scan_ctxt *ctxt, struct hashes *hashes, struct fiemap_extent *extent)
{
	int ret = ensure_hash_capacity((void **)&hashes->extents,
				       &hashes->extents_count,
				       hashes->extents_index,
				       sizeof(struct extent_csum));
	if (ret)
		return ret;

	if (extent->fe_flags & FIEMAP_SKIP_FLAGS) {
		hashes->extents[hashes->extents_index].len = 0;
	} else {
		hashes->extents[hashes->extents_index].loff = extent->fe_logical;
		hashes->extents[hashes->extents_index].poff = extent->fe_physical;
		hashes->extents[hashes->extents_index].len  = extent->fe_length;
		finish_running_checksum(ctxt->extent_csum, hashes->extents[hashes->extents_index].digest);
		ctxt->extent_csum = NULL;
	}
	hashes->extents_index++;

	return 0;
}

static int process_extents(struct scan_ctxt *ctxt, struct buffer *buffer,
			   struct hashes *hashes, size_t bytes)
{
	/* Local variables to not overwrite the context etc */
	size_t file_off = ctxt->off;
	size_t buf_off = 0;

	int ret;
	struct fiemap_extent *extent;
	size_t ext_end_off;
	size_t to_add;

	while (file_off < ctxt->off + bytes) {
		extent = get_extent(ctxt->fiemap, file_off, &ctxt->extent_cursor);
		if (!extent) {
			/*
			 * No extent covers file_off, and get_extent() returns
			 * the next extent for a hole, so this means file_off is
			 * past the last mapped extent: a trailing hole in a
			 * sparse file (FIEMAP does not report holes). There is
			 * no more data to checksum here - the last real extent
			 * was already stored below - so stop cleanly instead of
			 * aborting the whole file's scan.
			 */
			if (ctxt->extent_csum)
				finish_running_checksum(ctxt->extent_csum, NULL);
			ctxt->extent_csum = NULL;
			return 0;
		}

		/*
		 * file_off is in a hole and get_extent() handed back the next
		 * extent. The buffer holds the hole as zeroes - a hole that does
		 * not fill whole blocks is read, see hole_run_length() - and
		 * those are no part of the extent: its row says it starts at
		 * fe_logical and runs fe_length. Hashing them in gave the same
		 * extent a different digest behind every hole size, and the
		 * extent pass never matched it. Step over the gap.
		 */
		if (file_off < extent->fe_logical && !old_hole_digests) {
			size_t gap = extent->fe_logical - file_off;

			if (gap > bytes - buf_off)
				gap = bytes - buf_off;
			buf_off += gap;
			file_off += gap;
			continue;
		}

		ext_end_off = extent->fe_logical + extent->fe_length;

		if (ext_end_off > ctxt->off + bytes)
			/* Extent ends after our buffer */
			to_add = bytes - buf_off;
		else
			to_add = ext_end_off - file_off;

		if (!(extent->fe_flags & FIEMAP_SKIP_FLAGS)) {
			if (ctxt->extent_csum == NULL) {
				ctxt->extent_csum = start_running_checksum();
			}

			add_to_running_checksum(ctxt->extent_csum, (unsigned char*)buffer->buf + buf_off, to_add);
		}

		assert(file_off + to_add <= ctxt->off + bytes);

		buf_off += to_add;
		file_off += to_add;

		/*
		 * ext_end_off may be 4k-aligned:
		 * Unless FIEMAP_EXTENT_NOT_ALIGNED is returned,
		 * fe_logical, fe_physical, and fe_length will be aligned
		 * to the block size of the file system.
		 * So the extent holding EOF may end past the filesize. For it,
		 * add the part that will never be read. That extent need not be
		 * FIEMAP_EXTENT_LAST: a preallocated extent past EOF
		 * (fallocate -n) follows it, and keying this on LAST lost the
		 * data extent's row. Only when the extent actually runs past EOF
		 * though - one that ends before filesize (a file with a trailing
		 * hole) must not underflow dummy, or the store below would never
		 * fire and the extent would be lost.
		 */
		size_t dummy = 0;
		if (ext_end_off > ctxt->filesize)
			dummy = ext_end_off - ctxt->filesize;
		if (file_off + dummy == ext_end_off) {
			ret = store_extent(ctxt, hashes, extent);
			if (ret)
				return ret;
		}
	}
	return 0;
}

/*
 * Try to fill the buffer with more data from the file
 * Unprocessed data could live in the buffer: in this case,
 * we avoid re-reading that data and, instead, move it at the beginning
 * of the buffer and (try to) fill whatever space is left.
 * Returns 1 on success, 0 when EOF is reached, negative int on error.
 */
static int fill_buffer(struct scan_ctxt *ctxt, struct buffer *buffer)
{
	ssize_t ret;
	/*
	 * A whole number of blocks, so the offset after a faked buffer stays
	 * on the block grid: -b need not divide the 1 MiB buffer (96K does
	 * not), and a block hashed at an offset a plain read would not use
	 * matches no other file's.
	 */
	size_t fake = buffer->size - buffer->size % blocksize;

	/*
	 * The entire buffer could be ignored. Let's fast forward
	 * and mark the buffer as faked
	 */
	if (is_area_ignored(ctxt->fiemap, ctxt->off, fake,
			    &ctxt->extent_cursor)
			&& ctxt->off + fake <= ctxt->filesize) {
		memset(buffer->buf, 0, fake);
		buffer->dl_len = fake;
		buffer->dl_offset = 0;
		buffer->faked = true;

		if (ctxt->filesize <= ctxt->off + fake)
			return 0; /* Simulate EOF */
		return 1;
	}

	/* Move leftovers back at the begining of the buffer */
	if (buffer->dl_len != 0)
		memmove(buffer->buf, buffer->buf + buffer->dl_offset, buffer->dl_len);
	buffer->dl_offset = 0;

	buffer->faked = false;

	/*
	 * The scan loop skips whole-hole blocks before calling us, so the block
	 * at ctxt->off holds data. Cache the offset of the next all-hole block
	 * and cap the read there, so the buffer never reads a full hole-block
	 * (which would hash its zeroes and defeat the skip). read_cap is
	 * recomputed once per run, when off catches up to the previous cap.
	 */
	if (ctxt->off >= ctxt->read_cap)
		ctxt->read_cap = next_hole_block(ctxt, ctxt->off);

	size_t pos = ctxt->off + buffer->dl_len;

	/*
	 * The scan loop skips all-hole blocks before calling us, so off's block
	 * holds data and the cap sits past off and past anything we already
	 * buffered. If that contract were ever broken the unsigned clamp below
	 * would underflow and read across a hole, so pin it.
	 */
	assert(pos <= ctxt->read_cap);

	size_t want = buffer->size - buffer->dl_len;
	if (want > ctxt->read_cap - pos)
		want = ctxt->read_cap - pos;

	if (want > 0) {
		ret = pread(ctxt->fd, buffer->buf + buffer->dl_len, want, pos);
		if (ret < 0)
			return ret;
		if (ret == 0)
			return 0; /* file shrank since we stat()ed it */
		buffer->dl_len += ret;
		pos += ret;
	}

	/* We must never overflow */
	assert(buffer->dl_offset + buffer->dl_len <= buffer->size);

	/*
	 * Real EOF, or just the end of this mapped run: in the latter case a
	 * hole follows and the scan loop will skip it, so hand back what we have
	 * (dl_len > 0) rather than signalling EOF.
	 */
	if (pos >= ctxt->filesize)
		return 0;
	return buffer->dl_len;
}

/*
 * Snapshot-aware scan (#206): hashing N snapshots of a subvolume reads N times
 * the data for nothing, because a snapshot shares the live subvolume's extents.
 * Two files whose fiemaps describe the same records are backed by the same
 * stored bytes, so the second one's digest, extent hashes and block hashes can
 * be copied from the first without reading a byte.
 *
 * The direction of the error is what shapes this: a miss costs one redundant
 * hash, a false hit stores a digest of bytes the file never had. So a hit has
 * to clear three separate bars - fiemap_layout_key() refuses any record whose
 * address it cannot vouch for, the key itself is a 128-bit digest of every
 * record, and dbfile_layout_matches() then re-checks the donor's stored
 * (loff, poff, len) triples one by one. Nothing here ever normalises or merges
 * records to chase more hits: the same storage described with different record
 * boundaries (see #186) must read as a miss.
 *
 * Donors are only files hashed by *this* run, which is what makes the copied
 * rows safe to reuse: the block size, --skip-zeroes and the rest of the hashing
 * options are then the same by construction, where an older hashfile's rows
 * might have been produced under different ones.
 *
 * Lives entirely in memory, and the entry is small (a key and a file id), but
 * there is one per candidate donor - so only files worth the saving are
 * registered. Below one read buffer, hashing a file is a single I/O and the
 * bookkeeping would cost more than it saves.
 */
#define LAYOUT_COPY_MIN_SIZE	READ_BUF_LEN

struct layout_donor {
	unsigned char	key[DIGEST_LEN];
	int64_t		fileid;
};

/*
 * Open-addressed, slots inline, occupancy in a bitmap - the same shape as
 * seen_inodes below, and for the same reason: a GHashTable node plus a malloc
 * per entry is ~50 B where the entry itself is 24, and there is one entry per
 * large file in the tree. Guarded by a mutex because the csum workers share it,
 * unlike seen_inodes, which the single consumer owns.
 */
static struct layout_donor	*donor_slots;
static uint64_t			*donor_used;	/* 1 bit per slot */
static size_t			donor_cap;	/* power of two, 0 == off */
/*
 * Whether the table is in use, for layout_copy_wanted() on the csum workers.
 * Set before any worker starts and cleared after they stop, where donor_cap
 * is rewritten under donor_lock by donor_grow() - reading it unlocked was a
 * race (#288).
 */
static bool			donors_on;
static size_t			donor_count;
static GMutex			donor_lock;
static _Atomic uint64_t		layout_copied_files;
static _Atomic uint64_t		layout_copied_bytes;

static inline bool donor_slot_used(size_t i)
{
	return (donor_used[i >> 6] >> (i & 63)) & 1;
}

/* The key is already a digest; take a machine word of it as the index. */
static inline size_t donor_hash(const unsigned char *key)
{
	uint64_t h;

	memcpy(&h, key, sizeof(h));
	return (size_t)h;
}

/* Insert into a table known to have a free slot (caller ensures capacity). */
static void donor_insert(const unsigned char *key, int64_t fileid)
{
	size_t mask = donor_cap - 1;
	size_t i;

	for (i = donor_hash(key) & mask; donor_slot_used(i); i = (i + 1) & mask)
		if (memcmp(donor_slots[i].key, key, DIGEST_LEN) == 0)
			return;			/* first donor wins */
	memcpy(donor_slots[i].key, key, DIGEST_LEN);
	donor_slots[i].fileid = fileid;
	donor_used[i >> 6] |= (uint64_t)1 << (i & 63);
	donor_count++;
}

/* Double the table, rehashing; returns false (old table intact) on OOM. */
static bool donor_grow(void)
{
	struct layout_donor *old = donor_slots;
	uint64_t *oldused = donor_used;
	size_t oldcap = donor_cap, newcap = donor_cap * 2, i;
	struct layout_donor *ns = calloc(newcap, sizeof(*ns));
	uint64_t *nu = calloc((newcap + 63) / 64, sizeof(*nu));

	if (!ns || !nu) {
		free(ns);
		free(nu);
		return false;
	}
	donor_slots = ns;
	donor_used = nu;
	donor_cap = newcap;
	donor_count = 0;
	for (i = 0; i < oldcap; i++)
		if ((oldused[i >> 6] >> (i & 63)) & 1)
			donor_insert(old[i].key, old[i].fileid);
	free(old);
	free(oldused);
	return true;
}

static void layout_donors_init(void)
{
	/*
	 * DUPEREMOVE_NO_LAYOUT_COPY is the kill switch a bisect or an A/B
	 * measurement needs: with it set, every file is hashed the old way and
	 * the hashfile must come out byte-identical. Nothing else gates this -
	 * a run without --hashfile keeps its rows in an in-memory database that
	 * this reads and writes exactly the same way.
	 */
	if (getenv("DUPEREMOVE_NO_LAYOUT_COPY"))
		return;

	donor_cap = 1024;
	donor_count = 0;
	donor_slots = calloc(donor_cap, sizeof(*donor_slots));
	donor_used = calloc((donor_cap + 63) / 64, sizeof(*donor_used));
	if (!donor_slots || !donor_used) {
		free(donor_slots);
		free(donor_used);
		donor_slots = NULL;
		donor_used = NULL;
		donor_cap = 0;		/* an optimisation, not state: run on */
	}
	donors_on = donor_cap != 0;
}

static void layout_donors_free(void)
{
	donors_on = false;
	free(donor_slots);
	donor_slots = NULL;
	free(donor_used);
	donor_used = NULL;
	donor_cap = 0;
	donor_count = 0;
}

/*
 * Is this file worth keying at all? Asked before the key is built, so a run
 * with the feature off - or a file too small to ever match, since donors are
 * only registered at LAYOUT_COPY_MIN_SIZE and the size is part of the key -
 * pays one compare rather than a hash of the record array.
 */
static inline bool layout_copy_wanted(uint64_t filesize)
{
	return donors_on && filesize >= LAYOUT_COPY_MIN_SIZE;
}

/* Offer a freshly hashed file as a donor for the rest of this run. */
static void layout_donor_add(const unsigned char *key, int64_t fileid)
{
	g_mutex_lock(&donor_lock);
	/* Grow at ~70% load to keep probes short; on OOM just stop taking
	 * donors, which costs hashing and nothing else. */
	if ((donor_count + 1) * 10 >= donor_cap * 7 && !donor_grow())
		goto out;
	donor_insert(key, fileid);
out:
	g_mutex_unlock(&donor_lock);
}

/* The file id registered for `key`, or 0 if none. */
static int64_t layout_donor_find(const unsigned char *key)
{
	size_t mask, i;
	int64_t found = 0;

	g_mutex_lock(&donor_lock);
	mask = donor_cap - 1;
	for (i = donor_hash(key) & mask; donor_slot_used(i); i = (i + 1) & mask)
		if (memcmp(donor_slots[i].key, key, DIGEST_LEN) == 0) {
			found = donor_slots[i].fileid;
			break;
		}
	g_mutex_unlock(&donor_lock);
	return found;
}

void filescan_get_layout_copies(uint64_t *files, uint64_t *bytes)
{
	*files = atomic_load(&layout_copied_files);
	*bytes = atomic_load(&layout_copied_bytes);
}

/*
 * Take over an already-hashed file's results when this file is backed by
 * exactly the same extents (#206). Returns true when the hashes were copied
 * and there is nothing left to do for this file.
 *
 * Runs before a single byte is read, and everything it needs is already in
 * hand: csum_whole_file() has the fiemap because it hashes per extent, so the
 * miss path costs one key over the record array and one hash-table probe -
 * no extra ioctl, no extra I/O.
 */
static bool try_layout_copy(struct scan_ctxt *ctxt, struct file_to_scan *file,
			    struct pscan_thread *tprogress, struct dbhandle *db,
			    const unsigned char *key)
{
	int64_t donor = layout_donor_find(key);
	unsigned int flags;
	int ret;

	if (!donor || donor == file->fileid)
		return false;

	/* Where the file lives is this file's business, not the donor's. */
	flags = FILE_SCAN_CHECKED |
		(filescan_fd_is_readonly_subvol(ctxt->fd) ? FILE_RO_SUBVOL : 0);

	tprogress->status = thread_waiting_lock;
	dbfile_lock();
	tprogress->status = thread_committing;

	/*
	 * The re-check and the copy share the writer connection *and* the open
	 * transaction, so a donor hashed seconds ago is visible even though
	 * nothing has been committed yet - and the two cannot see different
	 * states of the donor's rows.
	 */
	ret = dbfile_layout_matches(db, donor, ctxt->fiemap);
	if (ret <= 0)
		goto decline;

	ret = scan_write_begin();
	if (ret)
		goto decline;

	ret = dbfile_copy_scanned_file(db, file->fileid, donor, flags);
	if (ret) {
		scan_write_abort();
		goto decline;
	}

	ret = scan_write_end();
	dbfile_unlock();
	if (ret)
		return false;		/* the batch is gone; hash it instead */

	/*
	 * Credit the whole file: nothing was read, so pscan_finish_file() would
	 * otherwise fake-fill it, and the per-file row would sit at 0%.
	 */
	tprogress->file_scanned_bytes = ctxt->filesize;
	atomic_fetch_add(&layout_copied_files, 1);
	atomic_fetch_add(&layout_copied_bytes, ctxt->filesize);
	/* Not counted as hashed: it took no hash time, and the rate
	 * DUPEREMOVE_SCAN_STATS derives would be skewed (#288). */
	return true;

decline:
	dbfile_unlock();
	return false;
}

static inline bool is_inlined(struct scan_ctxt *ctxt)
{
	struct fiemap_extent *extent;

	extent = get_extent(ctxt->fiemap, ctxt->filesize - 1, NULL);
	return extent && extent->fe_flags & FIEMAP_EXTENT_DATA_INLINE;
}

/*
 * Queue a file for hashing. Called only from the single __scan_file() consumer.
 * O(1): append to the tail of its size bucket and mark the bucket occupied.
 */
static void scan_workq_push(struct file_to_scan *file)
{
	struct scan_workq *q = &scan_workq;
	/* Bucket on the work left, not the file's size: a 53 GiB image resumed
	 * with 1 GiB to go is a small job, and sorting it as a huge one is
	 * exactly the straggler the largest-first order exists to avoid. */
	unsigned b = scan_bucket(file->filesize - file_resume_off(file));

	file->next = NULL;
	g_mutex_lock(&q->lock);
	if (q->occupied & (1ULL << b))
		q->tail[b]->next = file;
	else
		q->head[b] = file;
	q->tail[b] = file;
	q->occupied |= (1ULL << b);
	g_cond_signal(&q->cond);
	g_mutex_unlock(&q->lock);
}

/* Pop from the largest non-empty bucket, or NULL once drained. Blocks. O(1). */
static struct file_to_scan *scan_workq_pop(struct scan_workq *q)
{
	struct file_to_scan *file;
	unsigned b;
	bool waited = false;

	g_mutex_lock(&q->lock);
	while (q->occupied == 0 && !q->draining) {
		waited = true;		/* starved: no work, blocking on the producer */
		g_cond_wait(&q->cond, &q->lock);
	}
	if (q->occupied == 0) {
		g_mutex_unlock(&q->lock);
		return NULL;		/* draining and empty: worker exits */
	}
	b = highest_set_bit(q->occupied);	/* biggest non-empty bucket */
	file = q->head[b];
	q->head[b] = file->next;
	if (!q->head[b]) {
		q->tail[b] = NULL;
		q->occupied &= ~(1ULL << b);
	}
	g_mutex_unlock(&q->lock);

	atomic_fetch_add_explicit(&scan_pop_total, 1, memory_order_relaxed);
	if (waited)
		atomic_fetch_add_explicit(&scan_pop_empty_waits, 1,
					  memory_order_relaxed);
	return file;
}

static gpointer scan_worker(gpointer arg)
{
	struct scan_workq *q = arg;
	struct file_to_scan *file;
	/* One read buffer per worker, allocated on first use and reused across
	 * files; owned here so it is freed when the worker exits. */
	struct buffer buffer = {0,};
	/*
	 * These csum workers are persistent (one per --io-threads, alive for the
	 * whole scan - not a churning glib pool), so each holds a single progress
	 * slot for its lifetime and rolls it from file to file. That avoids the
	 * per-file claim/release that made the display flash "idle" in the
	 * microsecond gap between small files even though the queue was never
	 * actually empty (see pscan_finish_file). Claimed lazily on the first file
	 * with a non-idle status so a still-unclaimed slot is never reused by a
	 * sibling worker; a worker that gets no files never shows a phantom line.
	 * The flip side is that between files the line keeps showing the last one's
	 * status, so bracket the wait for the next file: a wait long enough to
	 * outlast a couple of redraws is what makes the line read "idle" instead of
	 * freezing on the last file's "commit" for the rest of a walk-bound run.
	 */
	struct pscan_thread *slot = NULL;

	for (;;) {
		pscan_slot_waiting(slot, true);
		file = scan_workq_pop(q);
		pscan_slot_waiting(slot, false);
		if (!file)
			break;
		if (interrupted() || filescan_batch_lost()) {
			free_file_to_scan(&file);
			continue;
		}
		if (!slot)
			slot = pscan_claim_slot(gettid(), thread_scanning);
		csum_whole_file(file, &buffer, slot);
	}

	if (slot)
		pscan_slot_idle(slot);	/* out of work: park it idle */
	free(buffer.buf);
	return NULL;
}

static void scan_workq_start(unsigned int nworkers)
{
	struct scan_workq *q = &scan_workq;

	abort_on(q->workers);		/* not re-entrant */
	if (nworkers < 1)
		nworkers = 1;
	q->draining = false;
	q->occupied = 0;
	q->workers = calloc(nworkers, sizeof(*q->workers));
	abort_on(!q->workers);
	for (unsigned int i = 0; i < nworkers; i++)
		q->workers[i] = g_thread_new("csum", scan_worker, q);
	q->nworkers = nworkers;
}

/* Signal end-of-input and wait for every queued file to finish hashing. */
static void scan_workq_drain(void)
{
	struct scan_workq *q = &scan_workq;

	g_mutex_lock(&q->lock);
	q->draining = true;
	g_cond_broadcast(&q->cond);
	g_mutex_unlock(&q->lock);

	for (unsigned int i = 0; i < q->nworkers; i++)
		g_thread_join(q->workers[i]);

	free(q->workers);
	q->workers = NULL;
	q->nworkers = 0;
	/* All buckets are empty now (workers drained them); nothing to free. */
}

static void csum_whole_file(struct file_to_scan *file, struct buffer *buffer,
			    struct pscan_thread *tprogress)
{
	int ret = 0;
	bool not_regular;

	_cleanup_(free_hashes) struct hashes hashes = {0,};
	_cleanup_(free_scan_ctxt) struct scan_ctxt ctxt = {0,};
	unsigned char file_digest[DIGEST_LEN];

	/*
	 * All writes go through the single shared scan writer connection,
	 * serialized (and batched) behind the write lock.
	 */
	struct dbhandle *db = scan_writer;

	/*
	 * The worker owns tprogress across files; roll its per-file accounting
	 * (bytes/count) on every exit path but leave it claimed and non-idle.
	 * Point the new file's fields in before any early return, so the cleanup
	 * always reconciles this file and never re-counts the previous one.
	 */
	abort_on(!tprogress);
	tprogress->status = thread_mapping;	/* open + do_fiemap: no bytes yet */
	/*
	 * A resumed file shows its real size with the bytes an earlier run
	 * already hashed credited up front, so its line reads "3.9 GiB/18.4 GiB
	 * (21%)" and carries on from there. Reporting only the remainder made
	 * the line restart near 0% *and* understate the file - a 18.4 GiB movie
	 * resumed at 3 GiB displayed as 15.4 GiB - which reads exactly like the
	 * resume having failed.
	 *
	 * The global counters are unaffected: this credit never reaches
	 * total_scanned_bytes, which accrues only bytes actually read, and
	 * pscan_finish_file() reconciles against the same real size that
	 * __scan_file() left out of the run-wide total.
	 */
	pscan_set_file(tprogress, file->path, file->filesize);
	tprogress->file_scanned_bytes = file_resume_off(file);
	_cleanup_(pscan_finish_file) struct pscan_thread *finish = tprogress;

	/* Dummy variable used to trigger the cleanup code */
	_cleanup_(free_file_to_scan) struct file_to_scan *clean_file = file;

	/*
	 * Non-zero exactly while a checkpoint row exists for this file, so it
	 * also says whether one has to be retired when the digest lands. The
	 * resume itself is only taken over once the fiemap can vouch for it,
	 * below; until then this is a from-scratch scan.
	 */
	uint64_t last_checkpoint = file_resume_off(file);
	unsigned int checkpoints = 0;
	/*
	 * Nothing to resume from without a hashfile - the database dies with
	 * the process - so don't pay for checkpoints there.
	 */
	bool checkpoints_enabled = options.hashfile != NULL;

	/* Used to detected eof if file changed since
	 * we stat() it
	 */
	bool eof_reached = false;

	/* Prevent close on fd 0 if, somehow, an error occurs before we open */
	ctxt.fd = -1;

	/* Where an over-full block batch drains to, mid-file (#161). */
	hashes.db = db;
	hashes.fileid = file->fileid;

	/* Computed once from the fiemap below, then reused to register this
	 * file as a donor if it hashes cleanly. */
	unsigned char layout_key[DIGEST_LEN];
	bool has_layout_key = false;

	uint64_t t_start = mono_ns(), t_hash = 0, t_done = 0;	/* calibration */
	uint64_t hashed_from = 0;

	if (!(buffer->buf)) {
		ret = prepare_buffer(buffer);
		if (ret) {
			eprintf("unable to prepare our read buffer\n");
			return;
		}
	} else {
		/* Clean leftovers from another call */
		buffer->dl_offset = 0;
		buffer->dl_len = 0;
	}

	if (!db) {
		eprintf("csum_whole_file: unable to connect to the database\n");
		return;
	}

	ctxt.filesize = file->filesize;
	ctxt.file_csum = start_running_checksum();
	if (!ctxt.file_csum)
		return;

	/* Whatever is at the name now, a FIFO above all (see the helper). */
	ctxt.fd = open_listed_file(file->path, &not_regular);
	if (ctxt.fd == -1 && not_regular) {
		filescan_count_skip(SCAN_SKIP_NOT_REGULAR);
		return;
	}
	if (ctxt.fd == -1) {
		declare_display_path(disp, file->path);

		eprintf("csum_whole_file: Error %d: %s while opening file \"%s\". "
			"Skipping.\n", errno, strerror(errno),
			disp);
		filescan_count_errno_skip(errno);
		return;
	}

	/* We read each file once, front to back: ask for aggressive readahead. */
	posix_fadvise(ctxt.fd, 0, 0, POSIX_FADV_SEQUENTIAL);

	ctxt.fiemap = do_fiemap(ctxt.fd);
	if (!ctxt.fiemap) {
		if (errno == EAGAIN) {
			declare_display_path(disp, file->path);

			eprintf("%s: extents changed while mapping it. "
				"Skipped - it is probably still being written; "
				"the next run will hash it.\n", disp);
			filescan_count_skip(SCAN_SKIP_CHANGED);
		}
		return;
	}

	/* Take over the interrupted run's state, if the layout still backs it. */
	if (file->resume &&
	    !adopt_resume(&ctxt, file, tprogress, db))
		last_checkpoint = 0;	/* declined, and the row is already gone */

	/*
	 * Another file this run may already have hashed these very extents.
	 * Skipped for a resumed file: it has a running checksum and partial
	 * rows to reconcile, and the case this exists for - a fresh snapshot -
	 * never has either.
	 */
	has_layout_key = layout_copy_wanted(ctxt.filesize) &&
			 fiemap_layout_key(ctxt.fiemap, ctxt.filesize, layout_key);
	if (has_layout_key && !file->resume &&
	    try_layout_copy(&ctxt, file, tprogress, db, layout_key))
		return;

	if (!allocate_hashes(&hashes, &ctxt)) {
		eprintf("allocate_hashes failed\n");
		return;
	}

	/*
	 * Main loop:
	 * - grab some data into the buffer
	 * - try to process as must entire blocks as possible
	 * - consume that amount of bytes for the file csum
	 * - consume that amount of bytes for the extents
	 * loop again until pread returns 0 or
	 * until we reach the expected EOF, based on the expected filesize
	 */
	t_hash = mono_ns();	/* calibration: setup done, read+hash begins */
	hashed_from = ctxt.off;	/* past a resumed file's head */
	tprogress->status = thread_scanning;	/* first byte imminent: show % */

	while (ctxt.off < ctxt.filesize) {
		/* In the buffer, how much bytes are processed as blocks
		 * Extents processing and file processing will not consumme
		 * more than that amount of bytes
		 */
		ssize_t bytes_processed = 0;

		/*
		 * Skip runs of all-hole blocks without reading or hashing them.
		 * Rather than fold the hole's zero bytes into the file checksum
		 * (the whole point is not to touch them), fold a cheap
		 * (offset, length) descriptor so two files with identical data
		 * but different sparse layout still produce different digests.
		 * (Preallocated UNWRITTEN/INLINE extents deliberately keep the
		 * older faked-zeroes path in fill_buffer instead; unifying the
		 * two would change preallocated files' digests for no gain here.)
		 */
		size_t hole_length = hole_run_length(&ctxt);
		if (hole_length) {
			uint64_t desc[2] = { ctxt.off, hole_length };
			add_to_running_checksum(ctxt.file_csum,
						(unsigned char *)desc, sizeof(desc));
			ctxt.off += hole_length;
			tprogress->file_scanned_bytes += hole_length;
			tprogress->total_scanned_bytes += hole_length;
			continue;
		}

		ret = fill_buffer(&ctxt, buffer);
		if (ret < 0) {
			ret = errno;
			declare_display_path(disp, file->path);

			eprintf("Unable to read file %s: %s\n",
				disp, strerror(ret));
			filescan_count_errno_skip(ret);
			return;
		}

		if (ret == 0)
			eof_reached = true;

		bytes_processed = process_blocks(&ctxt, buffer, &hashes);
		if (bytes_processed < 0) {
			eprintf("process_blocks failed somehow\n");
			return;
		}

		tprogress->file_scanned_bytes += bytes_processed;
		tprogress->total_scanned_bytes += bytes_processed;

		/* Process the last partial block */
		if (eof_reached && (size_t)bytes_processed < buffer->dl_len) {
			ret = process_block(buffer->buf + bytes_processed,
					    buffer->dl_len - bytes_processed,
					    ctxt.off + bytes_processed,
					    &hashes);
			if (ret) {
				declare_display_path(disp, file->path);

				eprintf("Unable to process %s's last block\n",
					disp);
				return;
			}

			bytes_processed += buffer->dl_len - bytes_processed;
		}

		add_to_running_checksum(ctxt.file_csum, (unsigned char*)(buffer->buf), bytes_processed);

		if (!options.only_whole_files) {
			ret = process_extents(&ctxt, buffer, &hashes, bytes_processed);
			if (ret)
				break;
		}

		buffer->dl_offset = bytes_processed;
		buffer->dl_len -= bytes_processed;

		/* Ack the processed data and move the current offset accordingly */
		ctxt.off += bytes_processed;

		if (eof_reached)
			/* File may have change */
			break;

		/*
		 * Interrupted mid-file. A 1 TiB file must not hold the shutdown
		 * for hours, so give up here - but check-point first, off the
		 * usual interval, or everything since the last one is re-read
		 * next run. That checkpoint force-commits the shared batch, so
		 * it also makes every other file in it durable (#159, #201).
		 *
		 * Every pass, not only at the interval (#281): it sat below
		 * the interval test, so a worker noticed Ctrl-C once per GiB,
		 * and never without a hashfile, and this checkpoint could not
		 * fire at all. A lost batch (#274) stops the file too.
		 */
		if (interrupted() || filescan_batch_lost()) {
			if (checkpoints_enabled && ctxt.off > last_checkpoint &&
			    !filescan_batch_lost())
				write_checkpoint(&hashes, &ctxt, file->mtime);
			return;
		}

		/*
		 * Far enough in to be worth protecting. Any offset here can be
		 * described: ctxt.off is exactly what the file checksum has
		 * consumed, extents completed before it are staged and ready to
		 * store, and one still in flight rides along in the checkpoint.
		 */
		if (!checkpoints_enabled ||
		    ctxt.off - last_checkpoint < checkpoint_interval)
			continue;

		ret = write_checkpoint(&hashes, &ctxt, file->mtime);
		if (ret) {
			declare_display_path(disp, file->path);

			eprintf("%s: could not checkpoint at %"PRIu64" bytes; "
				"an interrupted run will rehash it from the "
				"start.\n", disp,
				(uint64_t)ctxt.off);
			checkpoints_enabled = false;
			continue;
		}
		last_checkpoint = ctxt.off;
		checkpoints++;

		/* Test hook: hold the run here, mid-file, for a test to look. */
		if (checkpoint_pause_at && checkpoints == checkpoint_pause_at) {
			while (!atomic_load(&walk_listed))
				g_usleep(1000);
			raise(SIGSTOP);
		}

		/* Test hook: stand in for the kill this exists to survive. */
		if (checkpoint_stop_after && checkpoints == checkpoint_stop_after) {
			declare_display_path(disp, file->path);

			vprintf("%s: stopping after %u checkpoints at %"PRIu64
				" bytes (DUPEREMOVE_CHECKPOINT_STOP)\n",
				disp, checkpoints,
				(uint64_t)ctxt.off);
			return;
		}
	}

	/*
	 * The size moved under us while we were reading, so the digest we just
	 * computed describes a state that no longer exists. Drop it rather than
	 * store a hash that matches nothing.
	 */
	if (ctxt.off != ctxt.filesize) {
		declare_display_path(disp, file->path);

		eprintf("%s: size changed while hashing (read %"PRIu64" bytes, "
			"expected %"PRIu64"). Skipped - it is probably still "
			"being written; the next run will hash it.\n",
			disp, (uint64_t)ctxt.off,
			(uint64_t)ctxt.filesize);
		filescan_count_skip(SCAN_SKIP_CHANGED);
		return;
	}

	t_done = mono_ns();	/* calibration: read+hash done, finalize/DB follow */

	finish_running_checksum(ctxt.file_csum, file_digest);
	ctxt.file_csum = NULL;

	/*
	 * We've read the whole file once. In scan/report-only runs we won't
	 * touch it again, so drop it from the page cache — hashing a large tree
	 * shouldn't evict everything else and push page allocation into the
	 * reclaim slowpath. But when dedupe follows (-d), FIDEDUPERANGE has to
	 * byte-compare the very data we just hashed; evicting it here forces a
	 * cold re-read from disk in the dedupe phase (btrfs' in-kernel dedupe
	 * read path is slow cold: ~30x slower on large files). So keep it warm.
	 */
	if (!options.run_dedupe)
		posix_fadvise(ctxt.fd, 0, 0, POSIX_FADV_DONTNEED);

	/*
	 * Whether the last extent is inlined is a pure fiemap scan; compute it
	 * once here rather than twice under the write lock below.
	 */
	bool inlined = is_inlined(&ctxt);
	/*
	 * Recorded now, while the fd is open, because the dedupe phase needs a
	 * value that cannot change between its generation windows (#197). The
	 * probe is cached per device, so this is a hash lookup per file.
	 */
	bool rdonly_subvol = filescan_fd_is_readonly_subvol(ctxt.fd);

	tprogress->status = thread_waiting_lock;
	dbfile_lock();
	tprogress->status = thread_committing;
	ret = scan_write_begin();
	if (ret) {
		dbfile_unlock();
		return;
	}

	/*
	 * Do not store the blocks if the file is inlined.
	 *
	 * An inlined extent is at most a page, so such a file can never have
	 * reached block_batch_max and flushed early - if it had, this check
	 * would be skipping only the tail while earlier batches were already
	 * committed. Assert the invariant rather than trust the arithmetic.
	 */
	abort_on(inlined && hashes.blocks_flushed != 0);

	ret = inlined ? 0 : store_block_batch(&hashes);
	if (!ret)
		ret = store_extent_batch(&hashes);
	if (!ret)
		ret = write_fault(db);
	if (ret) {
		scan_write_abort();
		dbfile_unlock();
		return;
	}

	/* Flag the file if its last extent is INLINED.
	 * Attempt to deduplicate those will never succeed and will produce a lot
	 * of needless work: https://github.com/markfasheh/duperemove/issues/316
	 */
	ret = dbfile_update_scanned_file(db, file->fileid, file_digest,
			FILE_SCAN_CHECKED |
			(inlined ? FILE_INLINED : 0) |
			(rdonly_subvol ? FILE_RO_SUBVOL : 0),
			ctxt.fiemap->fm_mapped_extents);
	if (ret) {
		scan_write_abort();
		dbfile_unlock();
		return;
	}

	/*
	 * The file is hashed, so there is nothing left to resume: retire the
	 * checkpoint alongside the digest that supersedes it (#159). Same
	 * transaction, so the pair a later run reads can never disagree.
	 */
	if (last_checkpoint) {
		ret = dbfile_remove_checkpoint(db, file->fileid);
		if (ret) {
			scan_write_abort();
			dbfile_unlock();
			return;
		}
	}

	ret = scan_write_end();
	if (ret) {
		dbfile_unlock();
		return;
	}

	dbfile_unlock();

	/*
	 * Offer this file to the rest of the run. After the rows are written,
	 * so a hit always finds something to verify against - and if the batch
	 * is later aborted, the donor's rows go with it and the re-check simply
	 * declines.
	 */
	if (has_layout_key)
		layout_donor_add(layout_key, file->fileid);

	/* Calibration: overhead is everything but the byte-proportional read+hash
	 * loop (setup + finalize + DB write). */
	atomic_fetch_add(&scan_overhead_ns,
			 (t_hash - t_start) + (mono_ns() - t_done));
	atomic_fetch_add(&scan_hash_ns, t_done - t_hash);
	atomic_fetch_add(&scan_hashed_files, 1);
	/* The bytes this run read: a resumed file's head was hashed before. */
	atomic_fetch_add(&scan_hashed_bytes, ctxt.off - hashed_from);

	/* Test hook, last: this file's rows are in the batch now, so an
	 * interrupt raised here is one the flush is meant to save. */
	interrupt_test_file_tick();
}

static struct glob_set *excludes_get(void)
{
	if (!excludes)
		excludes = glob_set_new();
	return excludes;
}

/*
 * A pattern is only ever matched against a path string -- never handed to a
 * syscall -- so nothing here is bounded by PATH_MAX; a pattern may name a
 * subtree deeper than that (#117).
 *
 * Patterns are NOT resolved against the cwd. A relative pattern matches at any
 * depth, which is the whole point of the gitignore syntax: `--exclude @eaDir`
 * means "any directory called @eaDir", not "$PWD/@eaDir".
 */
int add_exclude_pattern(const char *pattern)
{
	char *err = NULL;

	if (glob_set_add(excludes_get(), pattern, &err)) {
		eprintf("Error: %s\n", err);
		g_free(err);
		return 1;
	}

	vprintf("Adding exclude pattern: %s\n", pattern);
	return 0;
}

/*
 * A path oans excludes on the user's behalf (the hashfile and its WAL
 * sidecars). Matched literally, so a '*' or '[' in the hashfile's own path
 * cannot turn into a wildcard and silently drop unrelated files.
 */
void add_exclude_path(const char *path)
{
	glob_set_add_literal(excludes_get(), path);
}

/*
 * Warn about patterns that matched nothing -- almost always a typo or the wrong
 * syntax, and silent until now (#147). Called by the caller once the walk has
 * finished, not from filescan_free(): after a walk that failed outright every
 * pattern would trivially have matched nothing, and saying so would bury the
 * real error.
 */
void filescan_report_excludes(void)
{
	const char *pattern;
	bool matched;

	if (!excludes)
		return;

	for (unsigned int i = 0; glob_set_stat(excludes, i, &pattern, &matched); i++) {
		if (matched)
			continue;
		eprintf("WARNING: --exclude pattern \"%s\" matched nothing.\n",
			pattern);
	}
}

/*
 * Set of inodes, keyed by (ino, subvol), that this scan has already written a
 * filerec for.
 *
 * The scan batches many files into a single uncommitted transaction on the
 * shared writer connection. The change-detection lookup in __scan_file() runs
 * on a separate read connection, which under WAL cannot see rows the writer has
 * not committed yet. So when two hardlinks to the same inode are visited within
 * one batch, the second lookup misses the first's pending row and we would
 * INSERT OR REPLACE the same (ino, subvol) again. That REPLACE deletes the
 * pending row - cascade-deleting the hashes a worker is still writing for it -
 * and the resulting constraint failure aborts the whole batch, silently losing
 * every file in it.
 *
 * oans keeps exactly one filerec per inode anyway (UNIQUE(ino, subvol)),
 * so track the inodes written this scan and skip any further hardlink to one we
 * have already handled. Touched only from the single __scan_file() consumer
 * (not the walker threads), so it needs no locking.
 */
/*
 * Set of (ino, subvol) pairs already written this scan; a further hardlink to an
 * inode is skipped so the batched writer never re-stores a pending filerec. A
 * compact open-addressing set rather than a GHashTable: keys are stored inline
 * (no per-entry node or malloc), roughly halving the ~50 B/file overhead. Probes
 * compare the full 128-bit key, so there are no false positives - a hash-only
 * key could report a distinct inode as "seen" and silently drop a real file.
 * Single __scan_file() consumer, so no locking.
 */
struct ino_key {
	uint64_t	ino;
	uint64_t	subvol;
};

static struct ino_key	*seen_slots;	/* seen_cap entries; occupancy in seen_used */
static uint64_t		*seen_used;	/* occupied bitmap, 1 bit per slot */
static size_t		seen_cap;	/* power of two, 0 == uninitialised */
static size_t		seen_count;

/*
 * Bitset of file ids (rowids) confirmed to exist on disk during this walk, so
 * the post-scan deleted-file prune can skip re-stat()ing them (the walk already
 * stat()d every file it visited). It is only a "definitely exists, skip stat"
 * hint: a missed id just gets stat()d by the prune (still correct), and a set
 * bit always means the file was seen this run, so it can never cause a live
 * file to be pruned. Populated on the single __scan_file() consumer, so no
 * locking. It deliberately outlives filescan_free(): the prune writes to the
 * hashfile, so it has to run after the batched scan writer has committed and
 * released the WAL write lock (i.e. after filescan_free()), and it reads this
 * set. filescan_prune_deleted() consumes and frees it.
 */
static uint64_t *seen_files;
static size_t seen_files_nwords;

static void mark_file_seen(int64_t id)
{
	size_t word;

	if (id < 0)
		return;
	word = (size_t)id / 64;
	if (word >= seen_files_nwords) {
		size_t ncap = seen_files_nwords ? seen_files_nwords : 1024;
		uint64_t *tmp;

		while (ncap <= word)
			ncap *= 2;
		tmp = realloc(seen_files, ncap * sizeof(*seen_files));
		if (!tmp)	/* OOM: skip; prune just stat()s it (still correct) */
			return;
		memset(tmp + seen_files_nwords, 0,
		       (ncap - seen_files_nwords) * sizeof(*tmp));
		seen_files = tmp;
		seen_files_nwords = ncap;
	}
	seen_files[word] |= (uint64_t)1 << ((size_t)id % 64);
}

static bool file_was_seen(int64_t id)
{
	size_t word = (size_t)id / 64;

	if (id < 0 || word >= seen_files_nwords)
		return false;
	return (seen_files[word] >> ((size_t)id % 64)) & 1;
}

/*
 * Remove hashfile rows for files deleted from disk since the last scan, using
 * the walk's seen-set to skip re-stat()ing files it already confirmed. Call
 * after scan_files() has returned (the scan writer must be committed first).
 * Returns the number pruned, or -1 on error. Frees the seen-set.
 */
int64_t filescan_prune_deleted(struct dbhandle *db,
			       struct prune_report *report)
{
	int64_t pruned = dbfile_prune_missing_files_report(db, file_was_seen,
							   report);

	free(seen_files);
	seen_files = NULL;
	seen_files_nwords = 0;
	return pruned;
}

static inline size_t ino_hash(uint64_t ino, uint64_t subvol)
{
	/* splitmix64-style mix of both fields into a slot index */
	uint64_t x = (ino * 0x9E3779B97F4A7C15ULL) ^ (subvol + 0x9E3779B97F4A7C15ULL);

	x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
	x ^= x >> 27; x *= 0x94D049BB133111EBULL;
	return (size_t)(x ^ (x >> 31));
}

static inline bool seen_slot_used(size_t i)
{
	return (seen_used[i >> 6] >> (i & 63)) & 1;
}

static bool seen_inode(uint64_t ino, uint64_t subvol)
{
	size_t mask, i;

	if (!seen_cap)
		return false;
	mask = seen_cap - 1;
	for (i = ino_hash(ino, subvol) & mask; seen_slot_used(i); i = (i + 1) & mask)
		if (seen_slots[i].ino == ino && seen_slots[i].subvol == subvol)
			return true;
	return false;
}

/* Insert into a table known to have a free slot (caller ensures capacity). */
static void seen_insert(uint64_t ino, uint64_t subvol)
{
	size_t mask = seen_cap - 1;
	size_t i;

	for (i = ino_hash(ino, subvol) & mask; seen_slot_used(i); i = (i + 1) & mask)
		if (seen_slots[i].ino == ino && seen_slots[i].subvol == subvol)
			return;			/* already present */
	seen_slots[i].ino = ino;
	seen_slots[i].subvol = subvol;
	seen_used[i >> 6] |= (uint64_t)1 << (i & 63);
	seen_count++;
}

/* Double the table, rehashing; returns false (old table intact) on OOM. */
static bool seen_grow(void)
{
	struct ino_key *oldslots = seen_slots;
	uint64_t *oldused = seen_used;
	size_t oldcap = seen_cap, newcap = seen_cap * 2, i;
	struct ino_key *ns = calloc(newcap, sizeof(*ns));
	uint64_t *nu = calloc((newcap + 63) / 64, sizeof(*nu));

	if (!ns || !nu) {
		free(ns);
		free(nu);
		return false;
	}
	seen_slots = ns;
	seen_used = nu;
	seen_cap = newcap;
	seen_count = 0;
	for (i = 0; i < oldcap; i++)
		if ((oldused[i >> 6] >> (i & 63)) & 1)
			seen_insert(oldslots[i].ino, oldslots[i].subvol);
	free(oldslots);
	free(oldused);
	return true;
}

static void mark_inode_seen(uint64_t ino, uint64_t subvol)
{
	if (!seen_cap)
		return;
	/* Grow at ~70% load to keep probes short. If growth OOMs and the table
	 * would otherwise fill completely, skip the insert (worst case is the
	 * pre-fix behavior) rather than risk a full-table probe loop. */
	if ((seen_count + 1) * 10 >= seen_cap * 7) {
		if (!seen_grow() && seen_count + 1 >= seen_cap)
			return;
	}
	seen_insert(ino, subvol);
}

static void seen_inodes_init(void)
{
	seen_cap = 1024;
	seen_count = 0;
	seen_slots = calloc(seen_cap, sizeof(*seen_slots));
	seen_used = calloc((seen_cap + 63) / 64, sizeof(*seen_used));
	abort_on(!seen_slots || !seen_used);
}

static void seen_inodes_free(void)
{
	free(seen_slots);
	seen_slots = NULL;
	free(seen_used);
	seen_used = NULL;
	seen_cap = 0;
	seen_count = 0;
}

void filescan_get_workq_stats(uint64_t *pops, uint64_t *empty_waits)
{
	*pops = atomic_load_explicit(&scan_pop_total, memory_order_relaxed);
	*empty_waits = atomic_load_explicit(&scan_pop_empty_waits,
					    memory_order_relaxed);
}

/* Set *out from a test-hook variable, if it holds a number in [1, max]. */
static void env_uint(enum test_hook_id id, unsigned long max, unsigned int *out)
{
	const char *env = test_hook(id);
	unsigned long v;

	if (!env)
		return;
	v = strtoul(env, NULL, 10);
	if (v > 0 && v <= max)
		*out = (unsigned int)v;
}

void filescan_init(void)
{
	const char *ckpt_env = test_hook(HOOK_CHECKPOINT_BYTES);

	force_fs_probe = test_hook(HOOK_FORCE_FS_PROBE) != NULL;
	old_hole_digests = test_hook(HOOK_OLD_HOLE_DIGESTS) != NULL;

	env_uint(HOOK_BLOCK_BATCH, BLOCK_BATCH_MAX, &block_batch_max);
#if OANS_TEST_HOOKS
	env_uint(HOOK_CHECKPOINT_STOP, UINT_MAX, &checkpoint_stop_after);
	env_uint(HOOK_CHECKPOINT_PAUSE, UINT_MAX, &checkpoint_pause_at);
	env_uint(HOOK_WRITE_FAIL_AT, UINT_MAX, &write_fail_at);
	write_fail_loses_batch = test_hook(HOOK_WRITE_FAIL_LOSES_BATCH);
#endif

	if (ckpt_env) {
		unsigned long long v = strtoull(ckpt_env, NULL, 10);

		if (v > 0)
			checkpoint_interval = v;
	}

	abort_on(scan_workq.workers);
	abort_on(scan_writer_open());
	seen_inodes_init();

	/*
	 * Compile the exclude set here: this runs once, on the main thread,
	 * before any walker exists, and every add_exclude_pattern() caller
	 * (option parsing, then hashfile replay) has already run. After this
	 * the set is read-only, so the walkers need no lock.
	 */
	if (excludes) {
		char *err = NULL;

		if (glob_set_compile(excludes, &err)) {
			eprintf("Error: %s\n", err);
			g_free(err);
			abort_on(1);
		}
	}

	layout_donors_init();
	scan_workq_start(options.io_threads);
}

void filescan_free(void)
{
	scan_workq_drain();		/* wait for all queued files to finish */
	scan_writer_close();		/* all workers have joined */
	subvol_cache_free();
	verified_dev_free();
	seen_inodes_free();
	layout_donors_free();

	g_clear_pointer(&excludes, glob_set_free);
}
