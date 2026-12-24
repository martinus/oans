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
#include "longpath.h"
#include "scan_stats.h"
#include "scan_walk.h"
#include "subvol_cache.h"
#include "term.h"
#include "util.h"

#include "scan_roots.h"

/* What became of a root the user named; the values of scan_rootset.roots. */
enum root_kind {
	ROOT_FILE,
	ROOT_DIR,
	/*
	 * Left out by this run's own options (--exclude, a size limit,
	 * --skip-readonly-subvols), or neither a file nor a directory. A root
	 * that could not be used (gone, on another filesystem) is not recorded:
	 * that says nothing about the rows below it.
	 */
	ROOT_REJECTED,
};

void scan_roots_begin(struct scan_rootset *r)
{
	scan_roots_free(r);
	r->roots = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

void scan_roots_free(struct scan_rootset *r)
{
	g_clear_pointer(&r->roots, g_hash_table_destroy);
	r->have_dir = false;
	r->overlap = false;
}

static void root_record(struct scan_rootset *r, const char *path,
			enum root_kind kind)
{
	g_hash_table_insert(r->roots, g_strdup(path), GINT_TO_POINTER(kind));
	if (kind == ROOT_DIR)
		r->have_dir = true;
}

/*
 * The nearest root at or above `path`: what became of it, and the length of
 * its part of `path` (0 for "/"), after which `path` ends or has a '/'. The
 * nearest one decides: the walk from a root further up comes past it, and
 * without -r only the nearest can reach `path` at all.
 */
static bool nearest_root(const struct scan_rootset *r, const char *path,
			 enum root_kind *kind, size_t *len)
{
	g_autofree char *p = g_strdup(path);
	gpointer val;

	if (!r->roots)
		return false;
	for (;;) {
		char *slash;

		if (g_hash_table_lookup_extended(r->roots, *p ? p : "/", NULL,
						 &val)) {
			*kind = GPOINTER_TO_INT(val);
			*len = strlen(p);
			return true;
		}
		slash = strrchr(p, '/');
		if (!slash)
			return false;
		*slash = '\0';
	}
}

/* nearest_root(), for a path the walk from it would go as deep as. */
static bool root_in_reach(const struct scan_rootset *r, const char *path,
			  enum root_kind *kind, size_t *len)
{
	return nearest_root(r, path, kind, len) &&
	       (r->recurse || !path[*len] || !strchr(path + *len + 1, '/'));
}

void scan_roots_find_overlap(struct scan_rootset *r)
{
	GHashTableIter it;
	gpointer key, val;

	/* A list of files on stdin can hold a million of them. */
	if (!r->have_dir)
		return;
	g_hash_table_iter_init(&it, r->roots);
	while (!r->overlap && g_hash_table_iter_next(&it, &key, &val)) {
		g_autofree char *parent = g_path_get_dirname(key);
		enum root_kind above;
		size_t len;

		r->overlap = GPOINTER_TO_INT(val) != ROOT_REJECTED &&
			     strcmp(parent, key) != 0 &&
			     nearest_root(r, parent, &above, &len) &&
			     above == ROOT_DIR;
	}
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

/* scan_filter_config()'s verdict on a path the configuration lets in. */
#define SCAN_ADMITTED	SCAN_SKIP__COUNT

/* Whether a file of this type and size is one to scan, or why not. */
static enum scan_skip_bucket filter_stat(const struct scan_rootset *r,
					 mode_t mode, uint64_t size)
{
	if (S_ISDIR(mode))
		return SCAN_ADMITTED;
	if (!S_ISREG(mode))
		return SCAN_SKIP_NOT_REGULAR;
	if (size < r->min_filesize)
		return SCAN_SKIP_TOO_SMALL;
	if (r->max_filesize && size > r->max_filesize)
		return SCAN_SKIP_TOO_LARGE;
	return SCAN_ADMITTED;
}

/*
 * Whether the user's configuration lets `path` in, by its name, type and size:
 * - not excluded;
 * - a regular file or a directory;
 * - a file within --min-filesize and --max-filesize.
 * Answers SCAN_ADMITTED or the reason to skip it, and counts nothing.
 */
static enum scan_skip_bucket scan_filter_config(const struct scan_rootset *r,
					 const char *path, mode_t mode,
					 uint64_t size)
{
	if (is_excluded(path, S_ISDIR(mode)))
		return SCAN_SKIP_EXCLUDED;
	return filter_stat(r, mode, size);
}

/*
 * Whether --skip-readonly-subvols leaves `path` (on device `dev`) out; a newly
 * found read-only subvolume is counted in `count_in`, if given.
 *
 * The option keeps snapshots out of the scan (#156, #182).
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
 * Non-btrfs filesystems have no subvolumes at all, and until the first root is
 * locked nothing is known to be btrfs: check_root() asks again after it.
 */
static bool in_skipped_subvol(const struct scan_rootset *r, const char *path,
			      dev_t dev, struct scan_stats *count_in)
{
	return r->skip_readonly_subvols && fs_lock_get(r->lock)->is_btrfs &&
	       dev_is_readonly_subvol(r->subvols, dev, path, count_in);
}

/* Say under -v why `path` is skipped. */
static void explain_skip(const struct scan_rootset *r, const char *path,
			 uint64_t size, enum scan_skip_bucket why)
{
	declare_display_path(disp, path);

	if (why == SCAN_SKIP_NOT_REGULAR)
		vprintf("Skipping non-regular/non-directory file %s\n", disp);
	else if (why == SCAN_SKIP_TOO_SMALL)
		vprintf("Skipping file below --min-filesize: %s "
			"(%"PRIu64" < %"PRIu64")\n", disp, size,
			r->min_filesize);
	else if (why == SCAN_SKIP_TOO_LARGE)
		vprintf("Skipping file above --max-filesize: %s "
			"(%"PRIu64" > %"PRIu64")\n", disp, size,
			r->max_filesize);
	/* is_excluded() has named the pattern. */
}

/* The same for a path the scan met: counted, and named under -v. */
static bool skip_subvol(const struct scan_rootset *r, const char *path,
			const struct statx *st)
{
	if (!in_skipped_subvol(r, path, stx_to_dev(st), r->stats))
		return false;
	if (verbose) {
		declare_display_path(disp, path);

		vprintf("Skipping read-only subvolume: %s\n", disp);
	}
	return true;
}

/*
 * The walk's filter: scan_filter_config(), then the read-only subvolumes, with
 * every skip counted.
 *
 * Whether `path` lives on the locked filesystem is fs_lock's question, which
 * check_root() and check_child() ask next. Safe on the walker threads: the
 * exclude set is read-only once compiled, the lock once the roots are seeded,
 * and the read-only subvolume cache has its own mutex.
 */
static bool scan_filter(const struct scan_rootset *r, const char *path,
			const struct statx *st)
{
	enum scan_skip_bucket why = scan_filter_config(r, path, st->stx_mode,
						st->stx_size);

	if (why != SCAN_ADMITTED) {
		/* This runs per directory entry, and escaping the name
		 * allocates - so pay it only when -v will actually print. */
		if (verbose)
			explain_skip(r, path, st->stx_size, why);
		filescan_count_skip(r->stats, why);
		return false;
	}

	/*
	 * After the config skips so an explicit --exclude still wins, and
	 * before the locked-fs probe so a snapshot costs one ioctl rather than
	 * a full probe.
	 */
	return !skip_subvol(r, path, st);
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
static bool check_root(struct scan_rootset *r, struct dbhandle *db,
		       const char *path, const struct statx *st)
{
	struct dbfile_config cfg;

	if (!scan_filter(r, path, st)) {
		root_record(r, path, ROOT_REJECTED);
		return false;
	}

	if (!fs_lock_pinned(r->lock)) {
		dprintf("Looking our fs uuid from the hashfile\n");
		if (dbfile_get_config(db, &cfg)) {
			fs_lock_root_unlocked(r->lock);
			return false;
		}
		fs_lock_pin(r->lock, cfg.fs_uuid);
	}
	if (!fs_lock_root(r->lock, path, st))
		return false;
	/*
	 * The first root has only now shown the filesystem to be btrfs, so the
	 * filter could not ask about its subvolume. Nothing below a directory
	 * would get past the filter either, but a file named as the root would.
	 */
	if (skip_subvol(r, path, st)) {
		root_record(r, path, ROOT_REJECTED);
		return false;
	}
	return true;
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
static bool walk_would_reach(const struct scan_rootset *r, const char *path)
{
	_cleanup_(freep) char *dir = strdup(path);
	enum root_kind kind;
	size_t len;
	char *p;

	if (!dir || !nearest_root(r, path, &kind, &len) ||
	    kind == ROOT_REJECTED)
		return false;
	if (!dir[len])
		return true;			/* the root itself */
	for (p = dir + len;; *p = '/') {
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

		if (!walk_would_reach(r, paths[i]))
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

bool scan_roots_reject_path(const struct scan_rootset *r, const char *path)
{
	g_autofree char *dir = NULL;
	enum root_kind kind;
	size_t len, n;

	if (!root_in_reach(r, path, &kind, &len))
		return false;
	if (kind == ROOT_REJECTED)
		return true;
	if (!path[len])
		return false;			/* a root it took */

	/*
	 * Zeroed past the end: PCRE2's JIT reads a word at a time, and memcheck
	 * flags a branch on what follows a stored row's path (process_dir()).
	 */
	n = strlen(path);
	dir = g_malloc0(n + 1 + NAME_MAX);
	memcpy(dir, path, n);
	for (char *p = strchr(dir + len + 1, '/'); p; p = strchr(p + 1, '/')) {
		struct stat st;
		bool rejected;

		*p = '\0';
		rejected = is_excluded(dir, true) ||
			   (r->skip_readonly_subvols &&
			    longpath_lstat(dir, &st) == 0 &&
			    in_skipped_subvol(r, dir, st.st_dev, NULL));
		*p = '/';
		if (rejected)
			return true;
	}
	return is_excluded(dir, false);
}

bool scan_roots_reject_row(const struct scan_rootset *r, const char *path,
			   uint64_t ino, uint64_t subvol)
{
	enum root_kind kind;
	uint64_t now;
	struct stat st;
	size_t len;

	if (scan_roots_reject_path(r, path))
		return true;
	if (!root_in_reach(r, path, &kind, &len))
		return false;
	/* Unreadable, or gone this instant: nothing to say about it. */
	if (longpath_lstat(path, &st))
		return false;
	if (!S_ISREG(st.st_mode) ||
	    filter_stat(r, st.st_mode, st.st_size) != SCAN_ADMITTED)
		return true;
	/*
	 * Another file has the name now, and that file has a row under another
	 * of its names, or could not be scanned: this row's file is gone. The
	 * subvolume too, since a snapshot repeats inode numbers; one the scan
	 * met no file of is not known here.
	 */
	if (st.st_ino != ino)
		return true;
	if (fs_lock_get(r->lock)->is_btrfs &&
	    subvol_cache_get(r->subvols, st.st_dev, &now) && now != subvol)
		return true;
	return in_skipped_subvol(r, path, st.st_dev, NULL);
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

	/* Named twice: walking it again would find nothing new. */
	if (g_hash_table_contains(r->roots, path))
		return 0;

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

	root_record(r, path, S_ISREG(st.stx_mode) ? ROOT_FILE : ROOT_DIR);
	if (S_ISREG(st.stx_mode))
		scan_walk_push_file(r->walk, path, &st);
	else
		scan_walk_push_dir(r->walk, strdup(path));
	fs_lock_root_seeded(r->lock);
	return 0;
}
