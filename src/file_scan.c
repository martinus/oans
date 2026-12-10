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
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <linux/limits.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <inttypes.h>
#include <sys/sysmacros.h>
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
#include "dbfile_scan.h"
#include "util.h"
#include "term.h"
#include "fiemap.h"
#include "dedupe.h"
#include "progress.h"
#include "longpath.h"
#include "scan_stats.h"
#include "subvol_cache.h"
#include "exclude.h"
#include "fs_lock.h"
#include "scan_walk.h"
#include "scan_hash.h"
#include "hash_core.h"
#include "layout_copy.h"
#include "scan_lookup.h"

static int __scan_file(struct filescan *fs, char *path, struct dbhandle *db,
		       struct statx *st, const struct walk_note *note);
static void row_batch_flush(struct filescan *fs);
static bool fs_dedupe_probe_settled(struct fs_lock *lock,
				    struct scan_walk *walk, const char *path,
				    const struct statx *st);

bool filescan_batch_lost(const struct filescan *fs)
{
	return fs->writer ? scanw_batch_lost(fs->writer) : fs->batch_lost;
}

/*
 * The listing flush, on the COMMIT_INTERVAL_SEC cadence: let every read
 * snapshot of the scan go - the consumer's own (read_open) and the walkers'
 * (scan_lookups_close() waits for them, scan_lookup.h) - then commit the write
 * batch and checkpoint while none is open, then let the walkers take new ones.
 *
 * An open snapshot pins the WAL (#261): a checkpoint cannot copy frames past
 * it, and the WAL restarts from its start only once a checkpoint has copied all
 * of it. A new snapshot taken at once always lags the last commit, so without
 * this gap no checkpoint would ever copy everything, and the WAL would only
 * grow. Listing thread only, without the write lock.
 */
static void scan_read_flush(struct filescan *fs)
{
	scan_lookups_close(&fs->lookups);
	if (fs->read_open) {
		dbfile_snapshot_end(fs->read_db);
		fs->read_open = false;
	}
	scanw_checkpoint(fs->writer);
	scan_lookups_open(&fs->lookups);
	fs->flush_start = elapsed_seconds();
}

/* Seconds until the next listing flush is due. */
static double scan_read_left(const struct filescan *fs, double now)
{
	return fs->flush_start + COMMIT_INTERVAL_SEC - now;
}

/*
 * Flush once it is due (scan_read_flush()). The consumer asks on every file it
 * is handed, whether or not it reads the hashfile itself: the walkers' snapshots
 * are let go only here, on the walk's way out, and when they are old.
 */
static void scan_read_due(struct filescan *fs)
{
	if (scan_read_left(fs, elapsed_seconds()) <= 0)
		scan_read_flush(fs);
}

/*
 * Keep one read transaction open across the consumer's own change-detection
 * lookups (the files no walker described, and resumes), until the next flush.
 * Listing thread only.
 */
static void scan_read_tick(struct filescan *fs, struct dbhandle *db)
{
	fs->read_db = db;
	scan_read_due(fs);
	if (!fs->read_open && dbfile_snapshot_begin(db) == 0)
		fs->read_open = true;
}

/* Flush and drop the writer. Call while no worker thread is running. */
static void scan_writer_close(struct filescan *fs)
{
	if (!fs->writer)
		return;
	fs->batch_lost = scanw_close(fs->writer);
	fs->writer = NULL;
}

static inline uint64_t timestamp_to_nano(struct statx_timestamp t)
{
	return t.tv_sec * 1000000000 + t.tv_nsec;
}

/*
 * What the walkers (scan_walk.c) ask, with the scan as their context: whether
 * to take an entry below a root (scan_roots_admit() is walker-safe), and
 * whether to stop - a write batch lost to a failed hashfile write ends the
 * scan, and the walk with it.
 */
static bool walk_admit(const char *path, const struct statx *st, void *ctx)
{
	const struct filescan *fs = ctx;

	return scan_roots_admit(&fs->roots, path, st);
}

static bool walk_stopped(void *ctx)
{
	return filescan_batch_lost(ctx);
}

/*
 * Each walker's hashfile lookups (scan_lookup.c), on the scan's lookup state:
 * its own connection and subvolume-id cache, made on its thread when it
 * starts, its snapshot let go when it waits for work. The fs lock was settled
 * by the seeding, before any walker started.
 */
static void *walk_lookup_begin(void *ctx)
{
	struct filescan *fs = ctx;

	return scan_lookup_begin(&fs->lookups,
				 fs_lock_get(&fs->lock)->is_btrfs);
}

static void walk_lookup_end(void *ctx, void *wctx)
{
	struct filescan *fs = ctx;

	scan_lookup_end(&fs->lookups, wctx);
}

static void walk_lookup_idle(void *ctx, void *wctx)
{
	struct filescan *fs = ctx;

	scan_lookup_idle(&fs->lookups, wctx);
}

static void walk_lookup_tick(void *ctx, void *wctx)
{
	struct filescan *fs = ctx;

	scan_lookup_tick(&fs->lookups, wctx);
}

static bool walk_describe(const char *path, const struct statx *st,
			  void *note, void *ctx, void *wctx)
{
	struct filescan *fs = ctx;

	return scan_lookup_describe(&fs->lookups, wctx, path, st, note);
}

static const struct scan_walk_ops walk_ops = {
	.admit = walk_admit,
	.stopped = walk_stopped,
	.walker_begin = walk_lookup_begin,
	.walker_end = walk_lookup_end,
	.walker_idle = walk_lookup_idle,
	.walker_tick = walk_lookup_tick,
	.describe = walk_describe,
	.note_size = sizeof(struct walk_note),
};

/* Set up the walk queues. Call before seeding roots via scan_file(). */
void filescan_walk_begin(struct filescan *fs)
{
	scan_roots_begin(&fs->roots);
	scan_walk_begin(&fs->walk, &walk_ops, fs, &fs->stats,
			fs->params.walk_threads, fs->params.recurse);
}

/* The entry point for files passed by the user */
int scan_file(struct filescan *fs, char *name, struct dbhandle *db)
{
	return scan_roots_add(&fs->roots, name, db);
}

/*
 * Now, for the consumer's timers (struct scan_consumer_stats); 0 without
 * DUPEREMOVE_SCAN_STATS, so a normal run reads no clock.
 */
static uint64_t consumer_now(const struct filescan *fs)
{
	return fs->params.stats ? mono_ns() : 0;
}

/* The consumer thread's write-lock counters; zero without the stats. */
static struct dbfile_lock_stats consumer_lock(const struct filescan *fs)
{
	struct dbfile_lock_stats s = {0};

	if (fs->params.stats)
		dbfile_get_thread_lock_stats(&s);
	return s;
}

/* Add what the consumer spent on the write lock since `before` to `acc`. */
static void consumer_lock_add(const struct filescan *fs,
			      struct dbfile_lock_stats *acc,
			      const struct dbfile_lock_stats *before)
{
	struct dbfile_lock_stats now;

	if (!fs->params.stats)
		return;
	dbfile_get_thread_lock_stats(&now);
	dbfile_lock_stats_add_since(acc, before, &now);
}

/*
 * Wait for the next item from the walk; NULL once it is over. While a read
 * snapshot is open, the consumer's or a walker's, wait no longer than the next
 * flush, then flush and wait as long as it takes: a consumer idle on a slow
 * walk must not pin the WAL (#261).
 */
static struct scan_item *walk_fileq_wait(struct filescan *fs)
{
	if (fs->read_open || scan_lookups_held(&fs->lookups)) {
		double left = MAX(scan_read_left(fs, elapsed_seconds()), 0);
		struct scan_item *it;

		if (scan_walk_next_within(&fs->walk,
					  (uint64_t)(left * G_USEC_PER_SEC),
					  &it))
			return it;
		scan_read_flush(fs);
	}
	return scan_walk_next(&fs->walk);
}

/*
 * Next item from the walk, for the consumer; NULL once it is over. With
 * DUPEREMOVE_SCAN_STATS, a pop that finds the queue empty is counted and its
 * wait timed: the time the consumer starved for the walkers.
 *
 * File rows waiting in the batch are written before the consumer waits, never
 * held across the wait: their files would sit unhashed while the walk is slow,
 * and the csum workers idle.
 */
static struct scan_item *walk_fileq_pop(struct filescan *fs)
{
	struct scan_item *it;
	uint64_t t0;

	if (fs->params.stats || fs->rows.n) {
		if (scan_walk_try_next(&fs->walk, &it))
			return it;
		if (fs->params.stats)
			fs->consumer.empty++;
		row_batch_flush(fs);
	}
	t0 = consumer_now(fs);
	it = walk_fileq_wait(fs);
	fs->consumer.walk_wait_ns += consumer_now(fs) - t0;
	return it;
}

/*
 * Start the walkers and consume every file they find on the current thread.
 * The roots have already been seeded (scan_file), so the filesystem is
 * locked.
 */
int filescan_walk_run(struct filescan *fs, struct dbhandle *db)
{
	struct scan_item *it;
	struct dbfile_lock_stats lock0;
	uint64_t loop0;
	int ret = 0;

	/* Ahead of the walkers, so these sit at the head of the file queue. */
	scan_roots_seed_checkpointed(&fs->roots, db);

	/* The file `db` opened, not --hashfile: that may name no file. */
	fs->lookups.hashfile = dbfile_path(db);
	loop0 = consumer_now(fs);
	lock0 = consumer_lock(fs);
	fs->flush_start = elapsed_seconds();
	scan_walk_start(&fs->walk);

	/* Consumer: single-threaded __scan_file() for every file found. */
	while ((it = walk_fileq_pop(fs))) {
		fs->consumer.files++;
		if (!ret && !interrupted() && !filescan_batch_lost(fs)) {
			/*
			 * On a filesystem oans does not know by name, the first
			 * files settle whether it can be deduplicated at all,
			 * before any of them is hashed. This belongs here and
			 * not in __scan_file(): it is a verdict about the run,
			 * not about the file, and this is the loop that owns
			 * run-level control flow - interrupted() sits right
			 * beside it. Deliberately not routed through
			 * fs_lock_seed_failed() either: that reports roots
			 * which could never be locked at all, and only fires
			 * when none was seeded.
			 */
			const struct locked_fs *lk = fs_lock_get(&fs->lock);

			if (lk->dedupe != DEDUPE_SUPPORT_YES &&
			    !fs_dedupe_probe_settled(&fs->lock, &fs->walk,
						     it->path, &it->st))
				ret = 1;
			else
				ret = __scan_file(fs, it->path, db, &it->st,
						  it->note);
		} else {
			interrupt_report();
		}
		free(it);
	}
	/*
	 * The walk can end without an empty pop: the last rows go now. So do
	 * the rows of an interrupted, refused or lost scan, which only drains
	 * the walk from here on: written and queued as they would have been
	 * (an interrupt leaves them digest-less, for the next startup to
	 * prune; a lost batch writes none).
	 */
	row_batch_flush(fs);
	fs->consumer.loop_ns += consumer_now(fs) - loop0;
	consumer_lock_add(fs, &fs->consumer.lock, &lock0);

	/*
	 * The csum workers may write for hours yet; don't pin the WAL (#261).
	 * The walkers let their snapshots go as they end, so the flush follows
	 * their join.
	 */
	scan_walk_finish(&fs->walk);
	scan_read_flush(fs);
	scan_hash_listing_done(&fs->hash);
	return ret;
}

/* Write one batched file row (struct scan_row). */
static int file_row_work(struct dbhandle *wdb, void *arg)
{
	struct scan_row *r = arg;
	struct file *dbfile = &r->f;

	if (r->renamed && dbfile_rename_file(wdb, dbfile->id, dbfile->filename)) {
		vprintf("dbfile_rename_file failed\n");
		return -1;
	}

	/*
	 * The file has a row from a previous run, which we rescan: drop its old
	 * hashes. A new file has no row (id 0) and so no hashes; the two deletes
	 * were a fifth of the consumer's time under the write lock on a first
	 * scan (.claude/rules/hashfile-sqlite.md).
	 */
	if (dbfile->id)
		dbfile_remove_hashes(wdb, dbfile->id);

	/* Upsert the file record */
	r->fileid = dbfile_store_file_info(wdb, dbfile);
	return r->fileid ? 0 : -1;
}

/*
 * Write the file rows waiting in the batch (struct scan_row_batch), all under
 * one take of the write lock but each its own unit: a row that fails drops
 * only its own file, as one scanw_unit() per file did (#274). Then, in the
 * order they came, mark each written file seen and queue it for hashing. A row
 * is written before its file is hashed, and its id known before anything uses
 * it (.claude/rules/hash-resume.md).
 *
 * No id from a batch lost meanwhile is handed out, and the scan stops
 * (filescan_batch_lost()). The rows before a commit that fell due within this
 * call stay on disk all the same, digest-less: the next startup prunes them.
 */
static void row_batch_flush(struct filescan *fs)
{
	static const struct scanw_ops ops = { .work = file_row_work,
					      .name = "file-row" };
	struct scan_row_batch *b = &fs->rows;
	struct scan_resume none = {0,};
	struct dbfile_lock_stats lock0;
	uint64_t t0;
	bool lost;

	if (!b->n)
		return;

	t0 = consumer_now(fs);
	lock0 = consumer_lock(fs);
	scanw_units(fs->writer, &ops, b->rows, sizeof(b->rows[0]), b->n);
	fs->consumer.row_ns += consumer_now(fs) - t0;
	consumer_lock_add(fs, &fs->consumer.row_lock, &lock0);
	fs->consumer.rows += b->n;
	fs->consumer.row_batches++;

	lost = filescan_batch_lost(fs);
	for (unsigned int i = 0; i < b->n; i++) {
		struct scan_row *r = &b->rows[i];

		if (r->fileid && !lost) {
			/* on disk: the prune can skip it */
			scan_seen_mark_file(&fs->seen, r->fileid);
			/* Remember this inode so later hardlinks are skipped. */
			scan_seen_mark_inode(&fs->seen, r->f.ino, r->f.subvol);

			t0 = consumer_now(fs);
			scan_hash_queue(&fs->hash, r->f.filename, r->fileid,
					r->f.size, r->f.mtime, &none);
			fs->consumer.handoff_ns += consumer_now(fs) - t0;
		}
		file_cleanup(&r->f);
	}
	b->n = 0;
	b->bytes = 0;
}

/*
 * Put a file's row in the batch, for a scan that starts at the beginning: the
 * write drops whatever a previous run recorded about it and upserts the record
 * the hashing will fill in. Takes over dbfile->filename. Writes the batch once
 * it is full, or holds ROW_BATCH_BYTES of files.
 */
static void row_batch_add(struct filescan *fs, struct file *dbfile,
			  bool renamed)
{
	struct scan_row_batch *b = &fs->rows;

	b->rows[b->n++] = (struct scan_row){ .f = *dbfile, .renamed = renamed };
	dbfile->filename = NULL;
	b->bytes += dbfile->size;
	if (b->n == ROW_BATCH_MAX || b->bytes >= ROW_BATCH_BYTES)
		row_batch_flush(fs);
}

/* Whether a row for this inode waits in the batch. */
static bool row_batch_has_inode(const struct scan_row_batch *b, uint64_t ino,
				uint64_t subvol)
{
	for (unsigned int i = 0; i < b->n; i++)
		if (b->rows[i].f.ino == ino && b->rows[i].f.subvol == subvol)
			return true;
	return false;
}

/*
 * The dedupe generation for the next file this run hashes. Starts one above the
 * stored watermark and steps every --batchsize files, so a long scan is broken
 * into generations the dedupe phase can process incrementally.
 *
 * Consumer thread only, hence no lock.
 */
static unsigned int scan_next_seq(struct filescan *fs)
{
	if (fs->seq == 0)
		fs->seq = fs->watermark + 1;

	if (fs->params.batch_size != 0 &&
	    ++fs->counter >= fs->params.batch_size) {
		fs->seq++;
		fs->counter = 0;
	}
	return fs->seq;
}

/*
 * The locked filesystem is settled as unusable, and fs_lock has said so: stop
 * the walk. Returns false, which fs_dedupe_probe_settled() hands back.
 */
static bool fs_probe_refused(struct scan_walk *walk)
{
	/*
	 * The walkers have to stop too. Without this they readdir/statx the
	 * whole tree after the error is already on screen - minutes of pure
	 * metadata I/O on a big one, which reads as a hang - because the
	 * consumer's error stops the hashing, not the walk that feeds it.
	 */
	scan_walk_abort(walk);
	return false;
}

/*
 * A file that cannot host the probe: the walk offers the next one, until
 * FS_PROBE_MAX_UNASKED of them have gone by with the question still open.
 */
static bool fs_probe_not_asked(struct fs_lock *lock, struct scan_walk *walk,
			       const char *path, const char *why)
{
	return fs_lock_settle_unasked(lock, path, why) ||
	       fs_probe_refused(walk);
}

/*
 * Settle whether the locked filesystem can be deduplicated, by asking one of
 * its files for FIDEDUPERANGE (#224). Returns false only once the answer is
 * settled as unusable -- a definite no, or enough files having declined that
 * continuing would mean reading the tree to learn nothing.
 *
 * Called from the single file consumer. This side opens and asks the file;
 * fs_lock_settle() and fs_lock_settle_unasked() keep the verdict and the
 * counters, and word the refusal.
 */
static bool fs_dedupe_probe_settled(struct fs_lock *lock,
				    struct scan_walk *walk, const char *path,
				    const struct statx *st)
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
		return fs_probe_not_asked(lock, walk, path,
					  "it cannot be opened for it");
	if (fd != -1 && !dedupe_probe_len(fd, st->stx_size))
		return fs_probe_not_asked(lock, walk, path, "it is too small");

	support = fd == -1 ? DEDUPE_SUPPORT_UNKNOWN
			   : dedupe_probe_fd(fd, st->stx_size);
	/*
	 * Through a read-only fd, a kernel that predates owner dedupe answers
	 * EINVAL for the file, not the filesystem.
	 */
	if (owned_fallback && support == DEDUPE_SUPPORT_UNKNOWN)
		return fs_probe_not_asked(lock, walk, path, "it is not writable");

	return fs_lock_settle(lock, path, support) || fs_probe_refused(walk);
}

/* Mark a row this binary has checked; a failure costs one more fiemap. */
static int mark_checked_work(struct dbhandle *wdb, void *arg)
{
	dbfile_add_file_flags(wdb, *(int64_t *)arg, FILE_SCAN_CHECKED);
	return 0;
}
static const struct scanw_ops mark_checked_ops = { .work = mark_checked_work,
						   .name = "mark-checked" };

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
 *   extent's digest (FILE_HOLE_EXTENT_CHECKED,
 *   hash_core_hole_read_before()).
 *
 * One fiemap per such row, once: a file that has none gets the bits and is
 * not asked again, and one that has any is rehashed, which sets them too.
 *
 * A file that cannot be opened or mapped keeps its row and is asked again
 * next run: hashing would fail on it the same way.
 */
static bool scan_row_ok(struct filescan *fs, const char *path, int64_t fileid,
			uint64_t size, unsigned int flags)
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
		    e->fe_logical < size &&
		    hash_core_hole_read_before(fiemap, i, blocksize))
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

	scanw_unit(fs->writer, &mark_checked_ops, &fileid);
	return true;
}

struct seq_unit {
	int64_t fileid;
	unsigned int seq;
};

/* Move a resumed file's row into this run's generation (see below). */
static int seq_work(struct dbhandle *wdb, void *arg)
{
	struct seq_unit *u = arg;

	dbfile_update_dedupe_seq(wdb, u->fileid, u->seq);
	return 0;
}
static const struct scanw_ops seq_ops = { .work = seq_work,
					  .name = "resume-seq" };

/*
 * The subvolume of a file no walker described, from the consumer's own cache,
 * or by opening the file once per device. False when the file is skipped (it
 * cannot be opened or asked, or is no longer a regular file), counted and
 * reported.
 */
static bool consumer_subvol(struct filescan *fs, const char *path,
			    const struct statx *st, uint64_t *subvol)
{
	_cleanup_(closefd) int fd = -1;
	bool not_regular;
	int ret;

	*subvol = 0;
	if (!fs_lock_get(&fs->lock)->is_btrfs ||
	    subvol_cache_get(&fs->subvols, stx_to_dev(st), subvol))
		return true;

	fd = open_listed_file(path, &not_regular);
	if (fd == -1 && not_regular) {
		filescan_count_skip(&fs->stats, SCAN_SKIP_NOT_REGULAR);
		return false;
	}
	if (fd == -1) {
		declare_display_path(disp, path);

		eprintf("Error %d: %s while opening file \"%s\". "
			"Skipping.\n", errno, strerror(errno), disp);
		filescan_count_errno_skip(&fs->stats, errno);
		return false;
	}

	/*
	 * Inodes between subvolumes on a btrfs file system can have the same
	 * i_ino. Get the subvolume id of our file so hard link detection works.
	 * This is constant within a subvolume (one st_dev), so cache it per
	 * device.
	 */
	ret = lookup_btrfs_subvol(fd, subvol);
	if (ret) {
		declare_display_path(disp, path);

		eprintf("Error %d: %s while finding subvol for file "
			"\"%s\". Skipping.\n", ret, strerror(ret), disp);
		filescan_count_errno_skip(&fs->stats, ret);
		return false;
	}

	subvol_cache_put(&fs->subvols, stx_to_dev(st), *subvol);
	return true;
}

/*
 * Returns nonzero on fatal errors only
 * This function queues the file for a csum worker (scan_hash_queue())
 * The roots' filter must have taken path first (scan_roots_add() for a root,
 * scan_roots_admit() below one), and it must be a regular file when listed.
 *
 * `note` is what the walker that found the file read about it (walk_describe():
 * its subvolume and its hashfile row), or NULL, and the consumer then looks
 * both up itself. Everything that decides on them stays here, serialized: the
 * seen-inode check comes first, so a link to an inode this run already wrote
 * never trusts a row read before that write.
 */
static int __scan_file(struct filescan *fs, char *path, struct dbhandle *db,
		       struct statx *st, const struct walk_note *note)
{
	int ret;
	_cleanup_(file_cleanup) struct file dbfile = {0,};
	bool file_renamed, unchanged, resumed = false;
	struct scan_resume resume = {0,};
	struct dbfile_lock_stats lock0;
	uint64_t t0;

	/*
	 * Every producer stats without following symlinks and checks the mode,
	 * so this is a file that stopped being one; skip it rather than abort
	 * the run and lose the open batch (#278).
	 */
	if (!S_ISREG(st->stx_mode)) {
		filescan_count_skip(&fs->stats, SCAN_SKIP_NOT_REGULAR);
		return 0;
	}

	pscan_examined();	/* count every file the listing walk visits */
	scan_read_due(fs);

	if (note)
		dbfile.subvol = note->subvol;
	else if (!consumer_subvol(fs, path, st, &dbfile.subvol))
		return 0;

	/*
	 * The summary's "Files scanned": once per inode, so a tree of hard
	 * links (rsnapshot) does not show many times its size. Not by the
	 * seen-inode set below: an up-to-date file writes no row, so a rerun
	 * would count each of its links.
	 */
	if (st->stx_nlink < 2 ||
	    scan_seen_first_link(&fs->seen, st->stx_ino, dbfile.subvol))
		scan_stats_add_examined(&fs->stats, st->stx_size);

	/*
	 * The inode's row still waits in the row batch: write it, which marks
	 * the inode seen, so the check below skips this link as it would one
	 * whose row is already written.
	 */
	if (row_batch_has_inode(&fs->rows, st->stx_ino, dbfile.subvol))
		row_batch_flush(fs);

	/*
	 * Another hardlink to an inode we already wrote this scan. Its filerec
	 * is pending in the uncommitted batch and thus invisible to the read
	 * connection below, so re-storing it would corrupt the batch (see
	 * scan_seen.c). One filerec per inode is enough, so skip it.
	 */
	if (scan_seen_inode(&fs->seen, st->stx_ino, dbfile.subvol))
		return 0;

	/*
	 * Check the database to see if that file need rescan or not.
	 */
	if (note) {
		dbfile.id = note->id;
		dbfile.mtime = note->mtime;
		dbfile.size = note->size;
		dbfile.flags = note->flags;
		dbfile.digest_valid = note->digest_valid;
		file_renamed = note->renamed;
	} else {
		scan_read_tick(fs, db);
		t0 = consumer_now(fs);
		ret = dbfile_describe_file(db, st->stx_ino, dbfile.subvol,
					   &dbfile);
		fs->consumer.describe_ns += consumer_now(fs) - t0;
		fs->consumer.describes++;
		if (ret) {
			vprintf("dbfile_describe_file failed\n");
			return 0;
		}
		file_renamed = scan_file_renamed(dbfile.filename, path);
	}
	unchanged = dbfile.mtime == timestamp_to_nano(st->stx_mtime)
		    && dbfile.size == st->stx_size;

	/* Database is up-to-date, nothing more to do */
	if (unchanged && dbfile.digest_valid && !file_renamed &&
	    ((dbfile.flags & FILE_SCAN_CHECKED) == FILE_SCAN_CHECKED ||
	     scan_row_ok(fs, path, dbfile.id, dbfile.size, dbfile.flags))) {
		/* still on disk: prune can skip it */
		scan_seen_mark_file(&fs->seen, dbfile.id);
		return 0;
	}

	unsigned int seq = scan_next_seq(fs);

	dbfile.ino = st->stx_ino;
	dbfile.size = st->stx_size;
	if (file_set_filename(&dbfile, path)) {
		declare_display_path(disp, path);

		eprintf("Out of memory storing \"%s\". Skipping.\n",
			disp);
		filescan_count_skip(&fs->stats, SCAN_SKIP_UNREADABLE);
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
	if (dbfile.id && unchanged && !dbfile.digest_valid && !file_renamed) {
		scan_read_tick(fs, db);
		resumed = scan_hash_resume(&fs->hash, db, dbfile.id,
					   dbfile.size, dbfile.mtime,
					   dbfile.filename, &resume);
	}

	if (!resumed) {
		row_batch_add(fs, &dbfile, file_renamed);
		return 0;
	}

	/*
	 * Resuming keeps the existing row - replacing it would cascade away the
	 * checkpoint and the hashes the resume is built on - but moves it into
	 * this run's generation. The one it carries is the interrupted run's,
	 * which a dedupe phase since then may have drawn level with, and a file
	 * at or below that watermark is one dedupe never looks at.
	 *
	 * The batch's rows first, so the hashing queue keeps the listing's
	 * order. Nothing else needs them written: no waiting row is this
	 * file's (the check on the batch's inodes above), and the up-to-date
	 * path's flags unit touches only its own row.
	 */
	row_batch_flush(fs);
	t0 = consumer_now(fs);
	lock0 = consumer_lock(fs);
	scanw_unit(fs->writer, &seq_ops,
		   &(struct seq_unit){ .fileid = dbfile.id, .seq = seq });
	fs->consumer.row_ns += consumer_now(fs) - t0;
	consumer_lock_add(fs, &fs->consumer.row_lock, &lock0);
	fs->consumer.rows++;
	fs->consumer.row_batches++;

	/* on disk: the prune can skip it */
	scan_seen_mark_file(&fs->seen, dbfile.id);
	/* Remember this inode so later hardlinks to it are skipped. */
	scan_seen_mark_inode(&fs->seen, dbfile.ino, dbfile.subvol);

	t0 = consumer_now(fs);
	scan_hash_queue(&fs->hash, path, dbfile.id, st->stx_size, dbfile.mtime,
			&resume);
	fs->consumer.handoff_ns += consumer_now(fs) - t0;
	return 0;
}

/* Under --skip-readonly-subvols the walk lets no such file in (scan_roots.c). */
static bool no_readonly_subvol(const void *ctx, int fd)
{
	(void)ctx;
	(void)fd;
	return false;
}

/* The csum workers' check, on the scan's roots (`ctx`): lock and cache. */
static bool fd_in_readonly_subvol(const void *ctx, int fd)
{
	return scan_fd_is_readonly_subvol(ctx, fd);
}

void filescan_init(struct filescan *fs, const struct filescan_params *p,
		   unsigned int dedupe_seq)
{
	*fs = (struct filescan){
		.params = *p,
		.watermark = dedupe_seq,
		.roots = {
			.min_filesize = p->min_filesize,
			.max_filesize = p->max_filesize,
			.recurse = p->recurse,
			.skip_readonly_subvols = p->skip_readonly_subvols,
			.checkpoints = p->hashfile != NULL,
			.lock = &fs->lock,
			.stats = &fs->stats,
			.subvols = &fs->subvols,
			.walk = &fs->walk,
		},
	};
	g_mutex_init(&fs->subvols.ro_lock);
	fs_lock_init(&fs->lock, &fs->stats);
	scan_lookups_init(&fs->lookups, fs->params.stats);

	fs->writer = scanw_open(fs->params.hashfile);
	abort_on(!fs->writer);
	if (fs->params.stats) {
		/* Before any thread takes the lock. */
		dbfile_lock_timing(true);
		scanw_set_stats(fs->writer, &fs->writer_stats);
	}
#if OANS_TEST_HOOKS
	{
		/*
		 * DUPEREMOVE_WRITE_FAIL_AT=N fails the final write of the Nth
		 * file to finish hashing, as a full disk or an I/O error would
		 * (#274). With DUPEREMOVE_WRITE_FAIL_LOSES_BATCH set, the
		 * failure also rolls back the whole transaction, which is what
		 * SQLite may do by itself on SQLITE_FULL or SQLITE_IOERR.
		 */
		struct scanw_fault f = { .step = SCANW_WRITE };

		test_hook_uint(HOOK_WRITE_FAIL_AT, UINT_MAX, &f.nth);
		f.loses_batch = test_hook(HOOK_WRITE_FAIL_LOSES_BATCH);
		if (f.nth)
			scanw_set_fault(fs->writer, &f);
	}
#endif
	scan_seen_init(&fs->seen);

	/*
	 * Compile the exclude set here: this runs once, on the main thread,
	 * before any walker exists, and every add_exclude_pattern() caller
	 * (option parsing, then hashfile replay) has already run. After this
	 * the set is read-only, so the walkers need no lock.
	 */
	exclude_compile();

	/* Off: DUPEREMOVE_NO_LAYOUT_COPY, the kill switch (layout_copy.c). */
	layout_copy_init(&fs->layout, fs->params.layout_copy);
	scan_hash_start(&fs->hash, &(struct scan_hash_cfg){
		.writer = fs->writer,
		.layout = &fs->layout,
		.stats = &fs->stats,
		.nworkers = fs->params.hash_threads,
		.time_phases = fs->params.stats,
		.hash = fs->params.hash,
		.checkpoints = fs->params.hashfile != NULL,
		.keep_cached = fs->params.keep_cached,
		/*
		 * Bail before the fstat on the default path, so the common
		 * case pays nothing for a feature only
		 * --no-skip-readonly-subvols can reach.
		 */
		.readonly_subvol = fs->params.skip_readonly_subvols ?
				   no_readonly_subvol :
				   fd_in_readonly_subvol,
		.readonly_subvol_ctx = &fs->roots,
	});
}

void filescan_free(struct filescan *fs)
{
	scan_hash_drain(&fs->hash);	/* wait for all queued files to finish */
	scan_writer_close(fs);		/* all workers have joined */
	/* The scan's stats end here: the dedupe phase reads no clock for them. */
	if (fs->params.stats)
		dbfile_lock_timing(false);
	subvol_cache_free(&fs->subvols);
	/* Walkers (joined in filescan_walk_run()) and csum workers were its readers. */
	ro_subvol_cache_free(&fs->subvols);
	g_mutex_clear(&fs->subvols.ro_lock);
	fs_lock_free(&fs->lock);
	/* The walkers, its users, were joined in filescan_walk_run(). */
	scan_lookups_free(&fs->lookups);
	scan_seen_free_inodes(&fs->seen);
	scan_roots_free(&fs->roots);
	layout_copy_free(&fs->layout);

	exclude_free();
}

int64_t filescan_prune_deleted(struct filescan *fs, struct dbhandle *db,
			       struct prune_report *report)
{
	return scan_seen_prune(&fs->seen, db, report);
}

const struct scan_stats *filescan_stats(const struct filescan *fs)
{
	return &fs->stats;
}

const struct scan_consumer_stats *
filescan_consumer_stats(const struct filescan *fs)
{
	return &fs->consumer;
}

const struct scan_lookup_stats *
filescan_lookup_stats(const struct filescan *fs)
{
	return &fs->lookups.stats;
}

const struct fs_lock *filescan_fs_lock(const struct filescan *fs)
{
	return &fs->lock;
}

struct layout_copy_stats filescan_layout_copied(const struct filescan *fs)
{
	return layout_copy_get_stats(&fs->layout);
}

void filescan_get_workq_stats(const struct filescan *fs, unsigned int *workers,
			      uint64_t *pops, uint64_t *empty_waits)
{
	scan_hash_get_workq_stats(&fs->hash, workers, pops, empty_waits);
}

const struct scanw_stats *filescan_writer_stats(const struct filescan *fs)
{
	return &fs->writer_stats;
}

void filescan_get_csum_phases(const struct filescan *fs,
			      struct csum_phases *out, uint64_t *wall_ns)
{
	scan_hash_get_phases(&fs->hash, out, wall_ns);
}

void filescan_get_csum_batches(const struct filescan *fs,
			       struct hash_batch_stats *out)
{
	scan_hash_get_batch_stats(&fs->hash, out);
}

unsigned int filescan_walk_threads(const struct filescan *fs)
{
	return fs->walk.nthreads;
}

void filescan_release(struct filescan *fs)
{
	scan_seen_free_files(&fs->seen);
}
