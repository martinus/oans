/*
 * scan_roots.c
 *
 * The roots a scan was pointed at and the walk's filter below them: which
 * files a scan reaches. Moved out of file_scan.c, whose consumer decides what
 * each file it is handed means to the hashfile.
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
#include <limits.h>
#include <fcntl.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <inttypes.h>

#include <glib.h>

#include "dbfile.h"
#include "debug.h"
#include "exclude.h"
#include "fs_lock.h"
#include "scan_stats.h"
#include "scan_walk.h"
#include "subvol_cache.h"
#include "term.h"
#include "util.h"

#include "scan_roots.h"

void scan_roots_begin(struct scan_rootset *r)
{
	if (r->paths)
		g_ptr_array_free(r->paths, TRUE);
	r->paths = g_ptr_array_new_with_free_func(g_free);
}

void scan_roots_free(struct scan_rootset *r)
{
	if (r->paths)
		g_ptr_array_free(r->paths, TRUE);
	r->paths = NULL;
}

/* The root `path` is under, or NULL. */
static const char *path_under_a_root(const struct scan_rootset *r,
				     const char *path)
{
	for (guint i = 0; i < r->paths->len; i++) {
		const char *root = g_ptr_array_index(r->paths, i);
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

bool scan_fd_is_readonly_subvol(const struct scan_rootset *r, int fd)
{
	struct stat st;

	if (!fs_lock_get(r->lock)->is_btrfs)
		return false;

	if (fstat(fd, &st))
		return false;

	return ro_subvol_lookup(r->subvols, fd, st.st_dev, NULL);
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
static bool scan_filter(const struct scan_rootset *r, const char *path,
			const struct statx *st)
{
	if (is_excluded(path, S_ISDIR(st->stx_mode))) {
		filescan_count_skip(r->stats, SCAN_SKIP_EXCLUDED);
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
		filescan_count_skip(r->stats, SCAN_SKIP_NOT_REGULAR);
		return false;
	}

	if (S_ISREG(st->stx_mode) && st->stx_size < r->min_filesize) {
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping file below --min-filesize: %s "
				"(%llu < %"PRIu64")\n", disp, st->stx_size,
				r->min_filesize);
		}
		filescan_count_skip(r->stats, SCAN_SKIP_TOO_SMALL);
		return false;
	}

	if (S_ISREG(st->stx_mode) && r->max_filesize &&
	    st->stx_size > r->max_filesize) {
		if (verbose) {
			declare_display_path(disp, path);

			vprintf("Skipping file above --max-filesize: %s "
				"(%llu > %"PRIu64")\n", disp, st->stx_size,
				r->max_filesize);
		}
		filescan_count_skip(r->stats, SCAN_SKIP_TOO_LARGE);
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
	if (fs_lock_get(r->lock)->is_btrfs && r->skip_readonly_subvols &&
	    dev_is_readonly_subvol(r->subvols, stx_to_dev(st), path,
				   r->stats)) {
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
static bool check_child(const struct scan_rootset *r, const char *path,
			const struct statx *st)
{
	if (!scan_filter(r, path, st))
		return false;
	return S_ISREG(st->stx_mode) || fs_lock_same_fs(r->lock, path, st);
}

bool scan_roots_admit(const struct scan_rootset *r, const char *path,
		      const struct statx *st)
{
	return check_child(r, path, st);
}

/*
 * A root the user named: the filter, then lock onto its filesystem or check
 * it against the lock. Main thread, while seeding, before any walker exists.
 * A replayed hashfile pins the filesystem it was written on, so it is asked
 * for its UUID while nothing else has pinned one.
 */
static bool check_root(const struct scan_rootset *r, struct dbhandle *db,
		       const char *path, const struct statx *st)
{
	struct dbfile_config cfg;

	if (!scan_filter(r, path, st))
		return false;

	if (!fs_lock_pinned(r->lock)) {
		dprintf("Looking our fs uuid from the hashfile\n");
		if (dbfile_get_config(db, &cfg)) {
			fs_lock_root_unlocked(r->lock);
			return false;
		}
		fs_lock_pin(r->lock, cfg.fs_uuid);
	}
	return fs_lock_root(r->lock, path, st);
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
 * __scan_file() has recorded their inodes (scan_seen.c).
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
static bool walk_would_reach(const struct scan_rootset *r, const char *root,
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
		if (!r->recurse)
			return false;
		*p = '\0';
		/* longpath-ok: as for the file below; declining is safe. */
		if (statx(AT_FDCWD, dir, AT_SYMLINK_NOFOLLOW,
			  STATX_BASIC_STATS, &st) ||
		    !(st.stx_mask & STATX_BASIC_STATS) ||
		    !S_ISDIR(st.stx_mode) || !check_child(r, dir, &st))
			return false;
	}
}

void scan_roots_seed_checkpointed(const struct scan_rootset *r,
				  struct dbhandle *db)
{
	char **paths;
	int n, seeded = 0;

	/* No hashfile, no checkpoints. */
	if (!r->checkpoints)
		return;
	if (dbfile_load_checkpointed_paths(db, &paths, &n))
		return;

	for (int i = 0; i < n; i++) {
		struct statx st;

		const char *root = path_under_a_root(r, paths[i]);

		if (!root || !walk_would_reach(r, root, paths[i]))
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
		if (!check_child(r, paths[i], &st))
			continue;

		scan_walk_push_file(r->walk, paths[i], &st);
		seeded++;
	}

	if (seeded)
		vprintf("Resuming %d partially hashed file%s before the walk\n",
			seeded, seeded == 1 ? "" : "s");

	for (int i = 0; i < n; i++)
		free(paths[i]);
	free(paths);
}

int scan_roots_add(struct scan_rootset *r, char *in_path, struct dbhandle *db)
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
			filescan_count_skip(r->stats, SCAN_SKIP_PATH_TOO_LONG);
			fs_lock_root_unusable(r->lock);
			return 0;
		}
		declare_display_path(disp, in_path);

		eprintf("Error %d: %s while getting path to file %s. "
			"Skipping.\n",
			errno, strerror(errno), disp);
		filescan_count_errno_skip(r->stats, errno);
		fs_lock_root_unusable(r->lock);
		return 0;
	}

	/* longpath-ok: `path` is the realpath'd root, so it fits by construction. */
	ret = statx(0, path, 0, STATX_BASIC_STATS, &st);
	if (ret || !(st.stx_mask & STATX_BASIC_STATS)) {
		declare_display_path(disp, path);

		eprintf("Error %d: %s while stating file %s. "
			"Skipping.\n",
			errno, strerror(errno), disp);
		filescan_count_errno_skip(r->stats, errno);
		fs_lock_root_unusable(r->lock);
		return 0;
	}

	/*
	 * Seed the parallel walk. check_root() here runs on the main thread and
	 * locks onto the target filesystem before any walker starts. Regular
	 * files go straight to the consumer queue; directories are handed to
	 * the walker pool. filescan_walk_run() then
	 * does the actual traversal and scanning.
	 */
	if (!check_root(r, db, path, &st))
		return 0;

	g_ptr_array_add(r->paths, g_strdup(path));
	if (S_ISREG(st.stx_mode))
		scan_walk_push_file(r->walk, path, &st);
	else
		scan_walk_push_dir(r->walk, strdup(path));
	fs_lock_root_seeded(r->lock);
	return 0;
}
