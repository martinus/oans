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
#include "prune.h"
#include "util.h"
#include "term.h"
#include "fiemap.h"
#include "dedupe.h"
#include "progress.h"
#include "longpath.h"
#include "u128set.h"
#include "scan_stats.h"
#include "subvol_cache.h"
#include "exclude.h"
#include "fs_lock.h"
#include "scan_walk.h"
#include "scan_hash.h"
#include "hash_core.h"
#include "layout_copy.h"

unsigned int dedupe_seq = 0;

static int __scan_file(char *path, struct dbhandle *db, struct statx *st);
static bool fs_dedupe_probe_settled(const char *path,
				    const struct statx *st);
static bool seen_inode(uint64_t ino, uint64_t subvol);
static void mark_inode_seen(uint64_t ino, uint64_t subvol);
static void mark_file_seen(int64_t id);
static void seed_checkpointed_files(struct dbhandle *db);
/*
 * What filescan_init() set up for the run.
 *
 * - params: the scan's slice of the frozen configuration, copied in
 *   filescan_init() and never written again. Read by the walkers (the
 *   filter), the consumer and, through filescan_fd_is_readonly_subvol(), the
 *   dedupe phase, so it is not cleared by filescan_free().
 * - writer: the scan's batched writer (dbfile_scan.h): every hashfile write of
 *   the scan is one scanw_unit() on it. Opened in filescan_init() and closed
 *   in filescan_free(), while no worker is running.
 */
static struct {
	struct filescan_params	params;
	struct scan_writer	*writer;
} scan;
/* Whether the closed writer lost its batch: filescan_batch_lost() outlives it. */
static bool scan_batch_lost;
static struct dbhandle *scan_read_db;	/* listing handle whose reads we batch */
static bool scan_read_open;
static double scan_read_start;

bool filescan_batch_lost(void)
{
	return scan.writer ? scanw_batch_lost(scan.writer) : scan_batch_lost;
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
	dbfile_snapshot_end(scan_read_db);
	scan_read_open = false;

	scanw_checkpoint(scan.writer);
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
	if (!scan_read_open && dbfile_snapshot_begin(db) == 0) {
		scan_read_open = true;
		scan_read_start = now;
	}
}

/* Flush and drop the writer. Call while no worker thread is running. */
static void scan_writer_close(void)
{
	if (!scan.writer)
		return;
	scan_batch_lost = scanw_close(scan.writer);
	scan.writer = NULL;
}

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

/*
 * Deliberately NOT called from filescan_free(): the dedupe phase queries the
 * read-only-subvolume cache long after the walk is over (see
 * filescan_fd_is_readonly_subvol), so freeing it there would empty it exactly
 * when the second consumer starts and silently re-probe every device.
 */
void filescan_free_late(void)
{
	ro_subvol_cache_free();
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
	if (!fs_lock_get()->is_btrfs || scan.params.skip_readonly_subvols)
		return false;

	if (fstat(fd, &st))
		return false;

	return ro_subvol_lookup(fd, st.st_dev, false);
}

static inline uint64_t timestamp_to_nano(struct statx_timestamp t)
{
	return t.tv_sec * 1000000000 + t.tv_nsec;
}

/*
 * The walk's filter: whether the user's configuration lets `path` in.
 * - not excluded;
 * - a regular file or a directory;
 * - a file within --min-filesize and --max-filesize;
 * - not in a read-only subvolume under --skip-readonly-subvols.
 *
 * Whether it lives on the locked filesystem is fs_lock's question, which
 * check_root() and check_child() ask next. Safe on the walker threads: the
 * exclude set is read-only once compiled, the lock once the roots are seeded,
 * and the read-only subvolume cache has its own mutex.
 */
static bool scan_filter(const char *path, const struct statx *st)
{
	if (is_excluded(path, S_ISDIR(st->stx_mode))) {
		filescan_count_skip(SCAN_SKIP_EXCLUDED);
		return false;
	}

	if (!S_ISREG(st->stx_mode) && !S_ISDIR(st->stx_mode)) {
		/* This runs per directory entry, and escaping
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

	if (S_ISREG(st->stx_mode) && st->stx_size < scan.params.min_filesize) {
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping file below --min-filesize: %s "
				"(%llu < %"PRIu64")\n", disp, st->stx_size,
				scan.params.min_filesize);
		}
		filescan_count_skip(SCAN_SKIP_TOO_SMALL);
		return false;
	}

	if (S_ISREG(st->stx_mode) && scan.params.max_filesize &&
	    st->stx_size > scan.params.max_filesize) {
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping file above --max-filesize: %s "
				"(%llu > %"PRIu64")\n", disp, st->stx_size,
				scan.params.max_filesize);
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
	if (fs_lock_get()->is_btrfs && scan.params.skip_readonly_subvols &&
	    dev_is_readonly_subvol(stx_to_dev(st), path)) {
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping read-only subvolume: %s\n", disp);
		}
		return false;
	}

	return true;
}

/*
 * A path met below a root: a directory entry on a walker, or a checkpointed
 * file or one of its directories on the main thread. A directory must be on
 * the locked filesystem; a regular file needs no check of its own, since its
 * parent was checked. Walker-safe, like scan_filter().
 */
static bool check_child(const char *path, const struct statx *st)
{
	if (!scan_filter(path, st))
		return false;
	return S_ISREG(st->stx_mode) || fs_lock_same_fs(path, st);
}

/*
 * A root the user named: the filter, then lock onto its filesystem or check
 * it against the lock. Main thread, while seeding, before any walker exists.
 * A replayed hashfile pins the filesystem it was written on, so it is asked
 * for its UUID while nothing else has pinned one.
 */
static bool check_root(struct dbhandle *db, const char *path,
		       const struct statx *st)
{
	struct dbfile_config cfg;

	if (!scan_filter(path, st))
		return false;

	if (!fs_lock_pinned()) {
		dprintf("Looking our fs uuid from the hashfile\n");
		if (dbfile_get_config(db, &cfg)) {
			fs_lock_root_unlocked();
			return false;
		}
		fs_lock_pin(cfg.fs_uuid);
	}
	return fs_lock_root(path, st);
}

/*
 * What the walkers (scan_walk.c) ask: whether to take an entry below a root
 * (check_child() is walker-safe), and whether to stop - a write batch lost to
 * a failed hashfile write ends the scan, and the walk with it.
 */
static const struct scan_walk_ops walk_ops = {
	.admit = check_child,
	.stopped = filescan_batch_lost,
};

/* Set up the walk queues. Call before seeding roots via scan_file(). */
void filescan_walk_begin(void)
{
	const char *walk_override;
	unsigned int walk_nthreads;

	walk_nthreads = scan.params.io_threads ? scan.params.io_threads : 1;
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
	scan_walk_begin(&walk_ops, walk_nthreads, scan.params.recurse);
	fs_lock_reset();
}

/*
 * Next item from the walk, for the consumer; NULL once it is over. While the
 * listing read transaction is open, wait no longer than its refresh deadline,
 * then end it and wait as long as it takes: a consumer idle on a slow walk must
 * not pin the WAL (#261).
 */
static struct scan_item *walk_fileq_pop(void)
{
	if (scan_read_open) {
		double left = MAX(scan_read_left(elapsed_seconds()), 0);
		struct scan_item *it;

		if (scan_walk_next_within((uint64_t)(left * G_USEC_PER_SEC),
					  &it))
			return it;
		scan_read_flush();
	}
	return scan_walk_next();
}

/*
 * Start the walkers and consume every file they find on the current thread.
 * The roots have already been seeded (scan_file), so the filesystem is
 * locked.
 */
int filescan_walk_run(struct dbhandle *db)
{
	struct scan_item *it;
	int ret = 0;

	/* Ahead of the walkers, so these sit at the head of the file queue. */
	seed_checkpointed_files(db);

	scan_walk_start();

	/* Consumer: single-threaded __scan_file() for every file found. */
	while ((it = walk_fileq_pop())) {
		if (!ret && !interrupted() && !filescan_batch_lost()) {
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
			if (fs_lock_get()->dedupe != DEDUPE_SUPPORT_YES &&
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
	scan_hash_listing_done();

	scan_walk_finish();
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

struct file_row_unit {
	struct file *dbfile;
	char *path;
	bool file_renamed;
	int64_t fileid;		/* out */
};

static int file_row_work(struct dbhandle *wdb, void *arg)
{
	struct file_row_unit *u = arg;
	struct file *dbfile = u->dbfile;

	if (u->file_renamed && dbfile_rename_file(wdb, dbfile->id, u->path)) {
		vprintf("dbfile_rename_file failed\n");
		return -1;
	}

	if (dbfile->mtime != 0 || dbfile->size != 0) {
		/*
		 * The file was scanned in a previous run.
		 * We will rescan it, so let's remove old hashes
		 */
		dbfile_remove_hashes(wdb, dbfile->id);
	}

	/* Upsert the file record */
	u->fileid = dbfile_store_file_info(wdb, dbfile);
	return u->fileid ? 0 : -1;
}

/*
 * Write the file's row for a scan that starts at the beginning: drop whatever a
 * previous run recorded about it and upsert the record the hashing will fill
 * in. Returns its id, or 0 if the row could not be written.
 */
static int64_t store_file_row(struct file *dbfile, char *path, bool file_renamed)
{
	static const struct scanw_ops ops = { .work = file_row_work };
	struct file_row_unit u = { .dbfile = dbfile, .path = path,
				   .file_renamed = file_renamed };

	/*
	 * The id even if keeping the unit failed: that loses the batch, which
	 * stops the scan before the id is used.
	 */
	scanw_unit(scan.writer, &ops, &u);
	return u.fileid;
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

	if (scan.params.batch_size != 0 && ++counter >= scan.params.batch_size) {
		seq++;
		counter = 0;
	}
	return seq;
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
static bool walk_would_reach(const char *root, const char *path)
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
		if (!scan.params.recurse)
			return false;
		*p = '\0';
		/* longpath-ok: as for the file below; declining is safe. */
		if (statx(AT_FDCWD, dir, AT_SYMLINK_NOFOLLOW,
			  STATX_BASIC_STATS, &st) ||
		    !(st.stx_mask & STATX_BASIC_STATS) ||
		    !S_ISDIR(st.stx_mode) || !check_child(dir, &st))
			return false;
	}
}

static void seed_checkpointed_files(struct dbhandle *db)
{
	char **paths;
	int n, seeded = 0;

	/* No hashfile, no checkpoints. */
	if (!scan.params.hashfile)
		return;
	if (dbfile_load_checkpointed_paths(db, &paths, &n))
		return;

	for (int i = 0; i < n; i++) {
		struct statx st;

		const char *root = path_under_a_root(paths[i]);

		if (!root || !walk_would_reach(root, paths[i]))
			continue;
		/* longpath-ok: seeding is only a shortcut, so declining is
		 * always safe - a path over PATH_MAX fails here and is left to
		 * the walk, which reaches it from a directory fd (#117). */
		if (statx(AT_FDCWD, paths[i], AT_SYMLINK_NOFOLLOW,
			  STATX_BASIC_STATS, &st) ||
		    !(st.stx_mask & STATX_BASIC_STATS) || !S_ISREG(st.stx_mode))
			continue;
		/* Not a root, so a rejection must not count as a root that
		 * failed to lock. */
		if (!check_child(paths[i], &st))
			continue;

		scan_walk_push_file(paths[i], &st);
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
 * The locked filesystem is settled as unusable, and fs_lock has said so: stop
 * the walk. Returns false, which fs_dedupe_probe_settled() hands back.
 */
static bool fs_probe_refused(void)
{
	/*
	 * The walkers have to stop too. Without this they readdir/statx the
	 * whole tree after the error is already on screen - minutes of pure
	 * metadata I/O on a big one, which reads as a hang - because the
	 * consumer's error stops the hashing, not the walk that feeds it.
	 */
	scan_walk_abort();
	return false;
}

/*
 * A file that cannot host the probe: the walk offers the next one, until
 * FS_PROBE_MAX_UNASKED of them have gone by with the question still open.
 */
static bool fs_probe_not_asked(const char *path, const char *why)
{
	return fs_lock_settle_unasked(path, why) || fs_probe_refused();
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

	return fs_lock_settle(path, support) || fs_probe_refused();
}

/* Mark a row this binary has checked; a failure costs one more fiemap. */
static int mark_checked_work(struct dbhandle *wdb, void *arg)
{
	dbfile_add_file_flags(wdb, *(int64_t *)arg, FILE_SCAN_CHECKED);
	return 0;
}
static const struct scanw_ops mark_checked_ops = { .work = mark_checked_work };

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

	scanw_unit(scan.writer, &mark_checked_ops, &fileid);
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
static const struct scanw_ops seq_ops = { .work = seq_work };

/*
 * Returns nonzero on fatal errors only
 * This function queues the file for a csum worker (scan_hash_queue())
 * The caller must call check_root() or check_child() before and must not call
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

	if (fs_lock_get()->is_btrfs &&
	    !subvol_cache_get(stx_to_dev(st), &dbfile.subvol)) {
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
		resumed = scan_hash_resume(db, dbfile.id, dbfile.size,
				      dbfile.mtime, dbfile.filename, &resume);

	/*
	 * Resuming keeps the existing row - replacing it would cascade away the
	 * checkpoint and the hashes the resume is built on - but moves it into
	 * this run's generation. The one it carries is the interrupted run's,
	 * which a dedupe phase since then may have drawn level with, and a file
	 * at or below that watermark is one dedupe never looks at.
	 */
	if (resumed) {
		struct seq_unit u = { .fileid = dbfile.id, .seq = seq };

		fileid = dbfile.id;
		scanw_unit(scan.writer, &seq_ops, &u);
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

	scan_hash_queue(path, fileid, st->stx_size, dbfile.mtime, &resume);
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
			fs_lock_root_unusable();
			return 0;
		}
		declare_display_path(disp, in_path);

		eprintf("Error %d: %s while getting path to file %s. "
			"Skipping.\n",
			errno, strerror(errno), disp);
		filescan_count_errno_skip(errno);
		fs_lock_root_unusable();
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
		fs_lock_root_unusable();
		return 0;
	}

	/*
	 * Seed the parallel walk. check_root() here runs on the main thread and
	 * locks onto the target filesystem before any walker starts. Regular
	 * files go straight to the consumer queue; directories are handed to
	 * the walker pool. filescan_walk_run() then
	 * does the actual traversal and scanning.
	 */
	if (!check_root(db, path, &st))
		return 0;

	g_ptr_array_add(scan_root_paths, g_strdup(path));
	if (S_ISREG(st.stx_mode))
		scan_walk_push_file(path, &st);
	else
		scan_walk_push_dir(strdup(path));
	fs_lock_root_seeded();
	return 0;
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
 *
 * A u128set (inline keys, no per-entry node or malloc, roughly half a
 * GHashTable's ~50 B/file). Probes compare the full 128-bit key, so there are
 * no false positives - a hash-only key could report a distinct inode as "seen"
 * and silently drop a real file.
 */
static struct u128set seen_inodes;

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
	int64_t pruned = prune_missing_files(db, file_was_seen, report);

	free(seen_files);
	seen_files = NULL;
	seen_files_nwords = 0;
	return pruned;
}

static bool seen_inode(uint64_t ino, uint64_t subvol)
{
	return u128set_find(&seen_inodes,
			    (struct u128){ .lo = ino, .hi = subvol }, NULL);
}

/* If the set is uninitialised, or growth OOMs and the set is full, the inode
 * goes unrecorded: the worst case is the pre-fix behavior. */
static void mark_inode_seen(uint64_t ino, uint64_t subvol)
{
	u128set_add(&seen_inodes, (struct u128){ .lo = ino, .hi = subvol }, 0);
}

static void seen_inodes_init(void)
{
	abort_on(!u128set_init(&seen_inodes, 1024, false));
}

static void seen_inodes_free(void)
{
	u128set_free(&seen_inodes);
}

void filescan_init(const struct filescan_params *p)
{
	scan.params = *p;
	fs_lock_init();

	scan.writer = scanw_open(scan.params.hashfile);
	abort_on(!scan.writer);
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
			scanw_set_fault(scan.writer, &f);
	}
#endif
	seen_inodes_init();

	/*
	 * Compile the exclude set here: this runs once, on the main thread,
	 * before any walker exists, and every add_exclude_pattern() caller
	 * (option parsing, then hashfile replay) has already run. After this
	 * the set is read-only, so the walkers need no lock.
	 */
	exclude_compile();

	/*
	 * DUPEREMOVE_NO_LAYOUT_COPY is the layout copy's kill switch, read in
	 * every build (layout_copy.c).
	 */
	layout_copy_init(!getenv("DUPEREMOVE_NO_LAYOUT_COPY"));
	scan_hash_start(&(struct scan_hash_cfg){
		.writer = scan.writer,
		.nworkers = scan.params.io_threads,
		.hash = scan.params.hash,
		.checkpoints = scan.params.hashfile != NULL,
		.keep_cached = scan.params.keep_cached,
		.readonly_subvol = filescan_fd_is_readonly_subvol,
	});
}

void filescan_free(void)
{
	scan_hash_drain();		/* wait for all queued files to finish */
	scan_writer_close();		/* all workers have joined */
	subvol_cache_free();
	fs_lock_free();
	seen_inodes_free();
	layout_copy_free();

	exclude_free();
}
