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
#include "prune.h"

static int __scan_file(struct filescan *fs, const char *path,
		       struct dbhandle *db, const struct walk_stat *st);
static void row_batch_flush(struct filescan *fs);
static void rehash_lone_files(struct filescan *fs, struct dbhandle *db);
static bool fs_dedupe_probe_settled(struct fs_lock *lock,
				    struct scan_walk *walk, const char *path,
				    const struct walk_stat *st);

bool filescan_batch_lost(const struct filescan *fs)
{
	return fs->writer ? scanw_batch_lost(fs->writer) : fs->batch_lost;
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
static void scan_read_flush(struct filescan *fs)
{
	if (!fs->read_open)
		return;
	dbfile_snapshot_end(fs->read_db);
	fs->read_open = false;

	scanw_checkpoint(fs->writer);
}

/* Seconds until the listing read transaction is due for a refresh. */
static double scan_read_left(const struct filescan *fs, double now)
{
	return fs->read_start + COMMIT_INTERVAL_SEC - now;
}

/*
 * How many files an open listing read transaction sees between two looks at
 * the clock for its refresh. The refresh is due every COMMIT_INTERVAL_SEC, and
 * a look per file was a few percent of a warm rerun's consumer (#413).
 */
#ifndef READ_TICK_FILES
#define READ_TICK_FILES	64
#endif

/*
 * Keep one read transaction open across the per-file change-detection lookups,
 * refreshed on the COMMIT_INTERVAL_SEC cadence, checked every READ_TICK_FILES
 * files. Listing thread only. This runs only when a file arrives:
 * walk_fileq_wait() and the end of the walk end the snapshot when none does.
 */
static void scan_read_tick(struct filescan *fs, struct dbhandle *db)
{
	double now;

	fs->read_db = db;
	if (fs->read_open && ++fs->read_ticks < READ_TICK_FILES)
		return;
	fs->read_ticks = 0;
	now = elapsed_seconds();
	if (scan_read_left(fs, now) <= 0)
		scan_read_flush(fs);
	if (!fs->read_open && dbfile_snapshot_begin(db) == 0) {
		fs->read_open = true;
		fs->read_start = now;
	}
}

/* Flush and drop the writer. Call while no worker thread is running. */
static void scan_writer_close(struct filescan *fs)
{
	if (!fs->writer)
		return;
	fs->batch_lost = scanw_close(fs->writer);
	fs->writer = NULL;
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

static const struct scan_walk_ops walk_ops = {
	.admit = walk_admit,
	.stopped = walk_stopped,
};

/* Set up the walk queues. Call before seeding roots via scan_file(). */
void filescan_walk_begin(struct filescan *fs)
{
	scan_roots_begin(&fs->roots);
	scan_walk_begin(&fs->walk, &walk_ops, fs, &fs->stats,
			fs->params.walk_threads, fs->params.recurse);
}

/* The entry point for files passed by the user */
int scan_file(struct filescan *fs, char *name)
{
	return scan_roots_add(&fs->roots, name);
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
 * Wait for the next item from the walk; NULL once it is over. While the
 * listing read transaction is open, wait no longer than its refresh deadline,
 * then end it and wait as long as it takes: a consumer idle on a slow walk must
 * not pin the WAL (#261).
 */
static const struct scan_item *walk_fileq_wait(struct filescan *fs)
{
	if (fs->read_open) {
		double left = MAX(scan_read_left(fs, elapsed_seconds()), 0);
		const struct scan_item *it;

		if (scan_walk_next_within(&fs->walk,
					  (uint64_t)(left * G_USEC_PER_SEC),
					  &it))
			return it;
		scan_read_flush(fs);
	}
	return scan_walk_next(&fs->walk);
}

/*
 * Next item from the walk, for the consumer; NULL once it is over. A file
 * already taken or queued comes without a look at the clock. A pop that finds
 * the queue empty is counted, and with DUPEREMOVE_SCAN_STATS its wait timed:
 * the time the consumer starved for the walkers.
 *
 * File rows waiting in the batch are written before the consumer waits, never
 * held across the wait: their files would sit unhashed while the walk is slow,
 * and the csum workers idle.
 */
static const struct scan_item *walk_fileq_pop(struct filescan *fs)
{
	const struct scan_item *it;
	uint64_t t0;

	if (scan_walk_try_next(&fs->walk, &it))
		return it;
	fs->consumer.empty++;
	row_batch_flush(fs);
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
	const struct scan_item *it;
	struct dbfile_lock_stats lock0;
	uint64_t loop0;
	int ret = 0;

	/* Ahead of the walkers, so these sit at the head of the file queue. */
	scan_roots_seed_checkpointed(&fs->roots, db);

	loop0 = consumer_now(fs);
	lock0 = consumer_lock(fs);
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
				ret = __scan_file(fs, it->path, db, &it->st);
		} else {
			interrupt_report();
		}
	}
	if (!ret)
		rehash_lone_files(fs, db);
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

	/* The csum workers may write for hours yet; don't pin the WAL (#261). */
	scan_read_flush(fs);
	scan_hash_listing_done(&fs->hash);

	scan_walk_finish(&fs->walk);
	return ret;
}

/*
 * Whether the row of the inode visited as `path` (st) must take that name.
 *
 * Another link still at the stored path means a hard link, and the row stands.
 * Any other inode there does not: the file was renamed and its old name taken
 * (two files swapped, a log rotated). A row kept under that name would send the
 * dedupe phase to the wrong file, and be deleted once the name's new owner is
 * stored. The device tells btrfs subvolumes apart, whose inode numbers repeat.
 *
 * A link this run leaves out (an --exclude added since, say) does not hold the
 * row either: the dedupe phase opens a file by its row's name, so the row moves
 * to the name the run was let in by. A name outside the roots is not this run's
 * to judge and stays.
 */
static bool row_name_is_stale(const struct scan_rootset *roots,
			      const char *path_in_db, const char *path,
			      const struct walk_stat *st)
{
	struct stat old;

	if (!path_in_db || path_in_db[0] == '\0' || strcmp(path_in_db, path) == 0)
		return false;

	/* longpath: the scan records paths over PATH_MAX (#117). */
	return longpath_lstat(path_in_db, &old) != 0 ||
	       old.st_ino != st->ino || old.st_dev != st->dev ||
	       scan_roots_reject_path(roots, path_in_db);
}

/* Write one batched file row (struct scan_row). */
static int file_row_work(struct dbhandle *wdb, void *arg)
{
	struct scan_row *r = arg;
	struct file *dbfile = &r->f;

	/*
	 * The file has a row from a previous run, which we rescan: drop its old
	 * hashes. A new file has no row (id 0) and so no hashes; the two deletes
	 * were a fifth of the consumer's time under the write lock on a first
	 * scan (.claude/rules/hashfile-sqlite.md).
	 */
	if (dbfile->id)
		dbfile_remove_hashes(wdb, dbfile->id);

	/*
	 * Replaces the row of this inode and the row holding this path, which
	 * after a rename are two. Only ever delete a row by inserting its
	 * replacement: SQLite takes the next id above every existing one, so
	 * ids then only grow, and an id another file of this scan read or was
	 * given never comes to name a different file.
	 */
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
static void row_batch_add(struct filescan *fs, struct file *dbfile)
{
	struct scan_row_batch *b = &fs->rows;

	b->rows[b->n++] = (struct scan_row){ .f = *dbfile };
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
				    const struct walk_stat *st)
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
	    st->uid == geteuid()) {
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
	if (fd != -1 && !dedupe_probe_len(fd, st->size))
		return fs_probe_not_asked(lock, walk, path, "it is too small");

	support = fd == -1 ? DEDUPE_SUPPORT_UNKNOWN
			   : dedupe_probe_fd(fd, st->size);
	/*
	 * Through a read-only fd, a kernel that predates owner dedupe answers
	 * EINVAL for the file, not the filesystem.
	 */
	if (owned_fallback && support == DEDUPE_SUPPORT_UNKNOWN)
		return fs_probe_not_asked(lock, walk, path, "it is not writable");

	return fs_lock_settle(lock, path, support) || fs_probe_refused(walk);
}

/*
 * Open a listed file, or say and count why not and return -1; the name may be
 * anything by now (open_listed_file()).
 */
static int open_or_skip(struct filescan *fs, const char *path)
{
	bool not_regular;
	int fd = open_listed_file(path, &not_regular);

	if (fd == -1 && not_regular) {
		filescan_count_skip(&fs->stats, SCAN_SKIP_NOT_REGULAR);
	} else if (fd == -1) {
		declare_display_path(disp, path);

		eprintf("Error %d: %s while opening file \"%s\". "
			"Skipping.\n", errno, strerror(errno), disp);
		filescan_count_errno_skip(&fs->stats, errno);
	}
	return fd;
}

struct checked_unit {
	int64_t fileid;
	unsigned int flags;
};

/* Mark a row this binary has checked; a failure costs one more check. */
static int mark_checked_work(struct dbhandle *wdb, void *arg)
{
	struct checked_unit *u = arg;

	dbfile_add_file_flags(wdb, u->fileid, u->flags);
	return 0;
}
static const struct scanw_ops mark_checked_ops = { .work = mark_checked_work,
						   .name = "mark-checked" };

/*
 * Whether an up-to-date row can stand, for a row an older binary hashed. An
 * unchanged file is never hashed again, so whatever such a binary got wrong
 * would stay for good. Four things, each only possible next to a
 * preallocated extent or a hole:
 *
 * - #273: a whole read buffer was filled with zeroes whenever it touched an
 *   UNWRITTEN extent, so the digest may be wrong (FILE_UNWRITTEN_CHECKED);
 * - the extent holding EOF, running past the file size and followed by a
 *   preallocated extent, got no row (FILE_EOF_EXTENT_CHECKED);
 * - a hole the scan read rather than skipped was hashed into the next data
 *   extent's digest (FILE_HOLE_EXTENT_CHECKED,
 *   hash_core_extent_digests_changed());
 * - a hole went into the file digest as its offset and length
 *   (FILE_ZERO_RUN_CHECKED, hash_core_zero_runs_changed()).
 *
 * One fiemap per such row, once: a file that has none gets the bits (added to
 * *mark) and is not asked again, and one that has any is rehashed, which sets
 * them too.
 *
 * A file that cannot be opened or mapped keeps its row and is asked again
 * next run: hashing would fail on it the same way.
 */
static bool scan_row_ok(const char *path, uint64_t size, unsigned int flags,
			unsigned int *mark)
{
	bool not_regular;
	_cleanup_(closefd) int fd = open_listed_file(path, &not_regular);
	_cleanup_(freep) struct fiemap *fiemap = NULL;

	if (fd == -1)
		return true;
	fiemap = do_fiemap(fd);
	if (!fiemap) {
		int err = errno;
		declare_display_path(disp, path);

		if (err == EAGAIN)
			eprintf("%s: extents changed while mapping it. Keeping "
				"what an earlier run stored for it - it is "
				"probably still being written; the next run "
				"will check it.\n", disp);
		else
			eprintf("Unable to map the extents of %s: %s. Keeping "
				"what an earlier run stored for it.\n", disp,
				strerror(err));
		return true;
	}

	if (!(flags & FILE_ZERO_RUN_CHECKED) &&
	    hash_core_zero_runs_changed(fiemap, size, blocksize,
					HASH_ZERO_MAX))
		return false;
	if (!(flags & FILE_HOLE_EXTENT_CHECKED) &&
	    hash_core_extent_digests_changed(fiemap, blocksize, size))
		return false;

	for (unsigned int i = 0; i < fiemap->fm_mapped_extents; i++) {
		struct fiemap_extent *e = &fiemap->fm_extents[i];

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

	*mark |= hash_core_map_flags(fiemap, size);
	return true;
}

/*
 * The row's flags, saying which kinds of hashes the file has. A row an older
 * binary wrote does not say; its stored hashes are asked.
 */
static unsigned int row_kinds(struct dbhandle *db, const struct file *row)
{
	if (row->flags & FILE_HASH_KINDS_KNOWN)
		return row->flags;
	return row->flags | FILE_HASH_KINDS_KNOWN |
	       dbfile_stored_hash_kinds(db, row->id);
}

/*
 * Whether the row, which has the kinds `has` (row_kinds()), is of a hashed file
 * as the dedupe leaves the members of a whole-file group: without extent hashes
 * (dbfile_remove_extent_hashes()), or with those it kept, which no extent pass
 * looks at. An only_whole_files run stores none either.
 */
static bool row_was_deduped(const struct file *row, unsigned int has)
{
	return row->digest_valid && !(has & FILE_INLINED) &&
	       (!(has & FILE_EXTENT_HASHES) || has & FILE_EXTENTS_KEPT);
}

/*
 * Whether the row of an unchanged file, hashed to its end, can stand. It needs
 * every kind of hash this run computes (`has` is its row_kinds()): the file is
 * not hashed again, so a run with other --dedupe-options than the one that
 * hashed it would find nothing in it. A file that cannot be opened keeps the
 * hashes it has, as in scan_row_ok(): hashing would only lose them.
 *
 * One that lacks only the extent hashes stands for now: rehash_lone_files()
 * decides, once the walk has seen its copies.
 *
 * What an older binary's row turned out to have is written down, so it is asked
 * once.
 */
static bool row_is_current(struct filescan *fs, const char *path,
			   const struct file *row, unsigned int has)
{
	unsigned int mark = has & ~row->flags;
	unsigned int lacks = hash_core_kinds(&fs->params.hash) & ~has;

	if (lacks && !(lacks == FILE_EXTENT_HASHES && row_was_deduped(row, has))) {
		_cleanup_(closefd) int fd = open_or_skip(fs, path);

		return fd == -1;
	}
	if ((row->flags & FILE_SCAN_CHECKED) != FILE_SCAN_CHECKED &&
	    !scan_row_ok(path, row->size, row->flags, &mark))
		return false;
	if (mark)
		scanw_unit(fs->writer, &mark_checked_ops,
			   &(struct checked_unit){ row->id, mark });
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
 * Have the next dedupe look at a file's extent hashes (rehash_lone_files()).
 * Their addresses are of the last dedupe of its copies, and nothing vouches for
 * them: a file moved since by another program would be culled as shared with
 * whatever is there now.
 */
static int unkeep_work(struct dbhandle *wdb, void *arg)
{
	struct seq_unit *u = arg;

	return dbfile_update_dedupe_seq(wdb, u->fileid, u->seq) ||
	       dbfile_update_extent_poff(wdb, u->fileid, 0, INT64_MAX, 0) ||
	       dbfile_clear_file_flags(wdb, u->fileid, FILE_EXTENTS_KEPT);
}
static const struct scanw_ops unkeep_ops = { .work = unkeep_work,
					     .name = "unkeep" };

/*
 * Returns nonzero on fatal errors only
 * This function queues the file for a csum worker (scan_hash_queue())
 * The roots' filter must have taken path first (scan_roots_add() for a root,
 * scan_roots_admit() below one), and it must be a regular file when listed.
 */
static int __scan_file(struct filescan *fs, const char *path,
		       struct dbhandle *db, const struct walk_stat *st)
{
	int ret;
	_cleanup_(file_cleanup) struct file dbfile = {0,};
	bool file_renamed, unchanged, current, resumed = false;
	unsigned int has;
	struct scan_resume resume = {0,};
	struct dbfile_lock_stats lock0;
	uint64_t t0;

	/*
	 * Every producer stats without following symlinks and checks the mode,
	 * so this is a file that stopped being one; skip it rather than abort
	 * the run and lose the open batch (#278).
	 */
	if (!S_ISREG(st->mode)) {
		filescan_count_skip(&fs->stats, SCAN_SKIP_NOT_REGULAR);
		return 0;
	}

	pscan_examined();	/* count every file the listing walk visits */
	scan_read_tick(fs, db);

	if (fs_lock_get(&fs->lock)->is_btrfs &&
	    !subvol_cache_get(&fs->subvols, st->dev, &dbfile.subvol)) {
		_cleanup_(closefd) int fd = open_or_skip(fs, path);

		if (fd == -1)
			return 0;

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
			filescan_count_errno_skip(&fs->stats, ret);
			return 0;
		}

		subvol_cache_put(&fs->subvols, st->dev, dbfile.subvol);
	}

	/*
	 * The inode's row still waits in the row batch: write it, which marks
	 * the inode seen, so the check below skips this link as it would one
	 * whose row is already written.
	 */
	if (row_batch_has_inode(&fs->rows, st->ino, dbfile.subvol))
		row_batch_flush(fs);

	/*
	 * Another hardlink to an inode we already wrote this scan. Its filerec
	 * is pending in the uncommitted batch and thus invisible to the read
	 * connection below, so re-storing it would corrupt the batch (see
	 * scan_seen.c). One filerec per inode is enough, so skip it.
	 */
	if (scan_seen_inode(&fs->seen, st->ino, dbfile.subvol))
		return 0;

	/*
	 * A later link of an inode whose row stood. The set above does not know
	 * it, since no row was written; the first link has settled the row's
	 * name too. So a rerun over a tree of hard links (rsnapshot) looks up
	 * each inode once, and "Files scanned" counts it once.
	 */
	if (st->nlink > 1 &&
	    !scan_seen_first_link(&fs->seen, st->ino, dbfile.subvol))
		return 0;
	scan_stats_add_examined(&fs->stats, st->size);

	/*
	 * Check the database to see if that file need rescan or not.
	 */
	t0 = consumer_now(fs);
	ret = dbfile_describe_file(db, st->ino, dbfile.subvol, &dbfile);
	fs->consumer.describe_ns += consumer_now(fs) - t0;
	if (ret) {
		vprintf("dbfile_describe_file failed\n");
		return 0;
	}

	file_renamed = row_name_is_stale(&fs->roots, dbfile.filename, path, st);
	unchanged = dbfile.mtime == st->mtime
		    && dbfile.size == st->size;

	has = dbfile.digest_valid ? row_kinds(db, &dbfile) : 0;
	current = unchanged && dbfile.digest_valid && !file_renamed &&
		  row_is_current(fs, path, &dbfile, has);
	if (fs->params.hash.extent_hashes && row_was_deduped(&dbfile, has))
		scan_seen_deduped(&fs->seen, (unsigned char *)dbfile.digest,
				  st->ino, dbfile.subvol, current);

	/* Database is up-to-date, nothing more to do */
	if (current) {
		/* still on disk: prune can skip it */
		scan_seen_mark_file(&fs->seen, dbfile.id);
		return 0;
	}

	unsigned int seq = scan_next_seq(fs);

	dbfile.ino = st->ino;
	dbfile.size = st->size;
	if (file_set_filename(&dbfile, path)) {
		declare_display_path(disp, path);

		eprintf("Out of memory storing \"%s\". Skipping.\n",
			disp);
		filescan_count_skip(&fs->stats, SCAN_SKIP_UNREADABLE);
		return 0;
	}
	dbfile.mtime = st->mtime;
	dbfile.dedupe_seq = seq;

	/*
	 * No digest, but the file is as an earlier run last saw it: that run was
	 * interrupted partway through hashing it, and may have left enough state
	 * to carry on from (#159). Only its own hashing is picked up - the row
	 * itself stays exactly as it was, since rewriting it would cascade the
	 * checkpoint and the hashes already stored straight back out. (Which is
	 * what happens to a checkpoint this run cannot use.)
	 *
	 * The interrupted run must have computed every kind of hash this one
	 * needs, or the part before the checkpoint stays without. An older
	 * binary's row does not say (FILE_HASH_KINDS_KNOWN) and its rows cannot
	 * tell, since none may be complete yet: such a file starts over, once.
	 */
	if (dbfile.id && unchanged && !dbfile.digest_valid && !file_renamed &&
	    !(hash_core_kinds(&fs->params.hash) & ~dbfile.flags))
		resumed = scan_hash_resume(&fs->hash, db, dbfile.id,
					   dbfile.size, dbfile.mtime,
					   dbfile.filename, &resume);

	if (!resumed) {
		row_batch_add(fs, &dbfile);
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
	scan_hash_queue(&fs->hash, path, dbfile.id, st->size, dbfile.mtime,
			&resume);
	fs->consumer.handoff_ns += consumer_now(fs) - t0;
	return 0;
}

/*
 * No extent pass looks at a file with whole-file copies, and the dedupe deleted
 * the extent hashes of those it moved. Once a file's copies are gone it needs
 * that pass, or what its extents share with other files is never found (#469).
 * So after the walk, take each file it saw no copy of (scan_seen_deduped()) and
 * the hashfile knows none of. One that kept its hashes (FILE_EXTENTS_KEPT) goes
 * into this run's generation as it is. Any other is hashed again; its new row has
 * the extent hashes' bit, also when there was no extent to store (preallocated
 * ones only). Either way this happens once.
 *
 * A copy deleted or rewritten since the last run still has its old row here, or
 * was just seen with it: the rows are settled only after the scan, by the prune
 * and the csum workers. So the next run finds the file left alone, not this one.
 *
 * A copy that was replaced (rename() over it: rsync, a package manager) is a new
 * inode, which the walk finds no row of. Once a refresh of the listing's snapshot
 * shows its new row it has no digest until a worker is done with it. Hashing the
 * file then would repeat on every run that finds the copy replaced, as the next
 * dedupe drops the extent hashes again; so a row of the same size without a
 * digest counts as a copy (dbfile_may_have_copy()), and the next run decides.
 */
static void rehash_lone_files(struct filescan *fs, struct dbhandle *db)
{
	uint64_t ino, subvol;
	size_t pos = 0;

	if (test_hook(HOOK_LISTING_REFRESH)) {
		/* As a refresh that comes due between the walk and here. */
		row_batch_flush(fs);
		scan_read_flush(fs);
	}
	while (!interrupted() && !filescan_batch_lost(fs) &&
	       scan_seen_next_lone(&fs->seen, &pos, &ino, &subvol)) {
		_cleanup_(file_cleanup) struct file row = {0,};
		_cleanup_(closefd) int fd = -1;
		bool not_regular;

		scan_read_tick(fs, db);
		/* The row may have gone to a file renamed to its name. An older
		 * binary's is asked again: its new bits may still be in the
		 * writer's batch. */
		if (dbfile_describe_file(db, ino, subvol, &row) || !row.id ||
		    !row_was_deduped(&row, row_kinds(db, &row)) ||
		    dbfile_may_have_copy(db, row.id))
			continue;
		/* An older binary deletes the rows and leaves the bit. */
		if (row.flags & FILE_EXTENTS_KEPT &&
		    dbfile_stored_hash_kinds(db, row.id) & FILE_EXTENT_HASHES) {
			scanw_unit(fs->writer, &unkeep_ops, &(struct seq_unit){
					row.id, scan_next_seq(fs) });
			continue;
		}
		/* Keeps what it has when it cannot be read. That is no skip,
		 * and not worth a line on every run: its row is up to date. */
		fd = open_listed_file(row.filename, &not_regular);
		if (fd == -1)
			continue;
		row.ino = ino;
		row.subvol = subvol;
		row.dedupe_seq = scan_next_seq(fs);
		row_batch_add(fs, &row);
	}
	scan_seen_free_copies(&fs->seen);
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

int filescan_init(struct filescan *fs, const struct filescan_params *p,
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
	/* First: a full disk can fail it, and nothing is there to undo yet. */
	fs->writer = scanw_open(fs->params.hashfile);
	if (!fs->writer)
		return 1;
	fs->filter_live = true;
	g_mutex_init(&fs->subvols.ro_lock);
	fs_lock_init(&fs->lock, &fs->stats);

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
	return 0;
}

void filescan_free(struct filescan *fs)
{
	/* Begun but never run: seeding failed, e.g. on a stdin list that could
	 * not be read. */
	if (fs->walk.dirq)
		scan_walk_finish(&fs->walk);
	scan_hash_drain(&fs->hash);	/* wait for all queued files to finish */
	scan_writer_close(fs);		/* all workers have joined */
	/* The scan's stats end here: the dedupe phase reads no clock for them. */
	if (fs->params.stats)
		dbfile_lock_timing(false);
	fs_lock_free(&fs->lock);
	scan_seen_free_inodes(&fs->seen);
	layout_copy_free(&fs->layout);
	/* The prune still asks the rest: filescan_release(). */
}

/* The prune's oracles (prune.h), on the scan. */
static bool row_was_seen(int64_t id, void *ctx)
{
	const struct filescan *fs = ctx;

	return scan_seen_file(&fs->seen, id);
}

static bool row_is_left_out(const struct dbfile_path_row *row, void *ctx)
{
	const struct filescan *fs = ctx;

	return scan_roots_reject_row(&fs->roots, row->filename, row->ino,
				     row->subvol);
}

int64_t filescan_prune_deleted(struct filescan *fs, struct dbhandle *db,
			       struct prune_report *report)
{
	const struct prune_oracles ask = {
		.seen = row_was_seen,
		.reject = row_is_left_out,
		.ctx = fs,
	};
	int64_t pruned = prune_missing_files(db, &ask, report);

	filescan_release(fs);
	return pruned;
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
	if (!fs->filter_live)
		return;
	fs->filter_live = false;
	scan_roots_free(&fs->roots);
	/* Walkers (joined in filescan_walk_run()) and csum workers were its readers. */
	subvol_cache_free(&fs->subvols);
	ro_subvol_cache_free(&fs->subvols);
	g_mutex_clear(&fs->subvols.ro_lock);
	exclude_free();
}
