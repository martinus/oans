/*
 * The filesystem lock (fs_lock.h): which filesystem a run scans, whether a
 * root or a directory below one lives on it, whether it can be deduplicated,
 * and the wording of every refusal.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <blkid/blkid.h>
#include <libmount/libmount.h>

#include <glib.h>

#include "btrfs-util.h"
#include "debug.h"
#include "fs_lock.h"
#include "interrupt.h"
#include "ioctl.h"
#include "longpath.h"
#include "scan_stats.h"
#include "term.h"
#include "test_hooks.h"
#include "util.h"

/* This is not in linux/magic.h */
#ifndef	XFS_SB_MAGIC
#define	XFS_SB_MAGIC		0x58465342	/* 'XFSB' */
#endif

static bool verified_dev_get(struct fs_lock *lock, dev_t dev)
{
	bool found;

	g_mutex_lock(&lock->verified_dev_lock);
	found = lock->verified_devs &&
		g_hash_table_contains(lock->verified_devs,
				      GSIZE_TO_POINTER((gsize)dev));
	g_mutex_unlock(&lock->verified_dev_lock);
	return found;
}

static void verified_dev_put(struct fs_lock *lock, dev_t dev)
{
	g_mutex_lock(&lock->verified_dev_lock);
	if (!lock->verified_devs)
		lock->verified_devs = g_hash_table_new(g_direct_hash,
						       g_direct_equal);
	g_hash_table_add(lock->verified_devs, GSIZE_TO_POINTER((gsize)dev));
	g_mutex_unlock(&lock->verified_dev_lock);
}

void fs_lock_init(struct fs_lock *lock, struct scan_stats *stats)
{
	*lock = (struct fs_lock){
		.force_probe = test_hook(HOOK_FORCE_FS_PROBE) != NULL,
		.stats = stats,
	};
	g_mutex_init(&lock->verified_dev_lock);
}

void fs_lock_free(struct fs_lock *lock)
{
	g_clear_pointer(&lock->verified_devs, g_hash_table_destroy);
	g_mutex_clear(&lock->verified_dev_lock);
}

const struct locked_fs *fs_lock_get(const struct fs_lock *lock)
{
	return &lock->fs;
}

static inline void mnt_unref_table_cleanup(struct libmnt_table **tb)
{
	if (tb && *tb)
		mnt_unref_table(*tb);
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

/* What the lock needs to know about the fs a path lives on. */
struct fs_probe {
	uuid_t	uuid;
	bool	is_btrfs;
	bool	supported;	/* on the allowlist: usable without probing */
};

/*
 * The seam: everything below asks the filesystem through one of these, so the
 * unit tests drive every lock transition with a stand-in. The public functions
 * pass probe_fs().
 */
typedef int (*fs_probe_fn)(const struct fs_lock *lock, const char *path,
			   struct fs_probe *probe, bool btrfs_only);

/*
 * The filesystems oans knows how to deduplicate on by name. This is a fast
 * path, not the definition: anything else is asked directly for FIDEDUPERANGE
 * (#224). Keeping the two named here means the validated filesystems never
 * depend on the probe -- their behaviour is exactly what it always was.
 */
static bool is_fs_allowlisted(const struct fs_lock *lock,
			      const struct statfs *fs)
{
	/* Test hook, read once in fs_lock_init(): pretend nothing is known so
	 * the probe path runs on btrfs and XFS too. */
	if (lock->force_probe)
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
static int probe_fs(const struct fs_lock *lock, const char *path,
		    struct fs_probe *probe, bool btrfs_only)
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
		filescan_count_errno_skip(lock->stats, errno);
		return 1;
	}

	if (fstatfs(fd, &fs)) {
		eprintf("Error %d: %s while checking fs type on %s\n",
			errno, strerror(errno), dpath);
		filescan_count_errno_skip(lock->stats, errno);
		return 1;
	}
	probe->is_btrfs = fs.f_type == BTRFS_SUPER_MAGIC;
	probe->supported = is_fs_allowlisted(lock, &fs);

	if (probe->is_btrfs) {
		dprintf("probe_fs: %s lives on btrfs\n", dpath);
		ret = btrfs_get_fsuuid(fd, &probe->uuid);
		if (ret) {
			eprintf("%s: btrfs_get_fsuuid failed\n",
				dpath);
			filescan_count_skip(lock->stats,
					    SCAN_SKIP_UNSUPPORTED_FS);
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
		 * "not locked yet" (#282), so libblkid is asked instead, and it
		 * refuses one too.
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
			filescan_count_errno_skip(lock->stats, errno);
			return 1;
		}

		if (st.stx_dev_major == 0) {
			/* A pseudo or network filesystem. Only a root gets here:
			 * the walkers ask with btrfs_only, or not at all. */
			eprintf("Skipping %s: oans cannot identify its "
				"filesystem (it has no UUID and no block "
				"device)\n", dpath);
			filescan_count_skip(lock->stats,
					    SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}

		tb = mnt_new_table_from_file("/proc/self/mountinfo");
		if (!tb) {
			int err = errno;

			/* perror()'s text, through the log sink (live-block.md) */
			eprintf("unable to read and parse /proc/self/mountinfo: "
				"%s\n", strerror(err));
			filescan_count_skip(lock->stats,
					    SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}

		dev = mnt_table_find_devno(tb, stx_to_dev(&st), MNT_ITER_FORWARD);
		if (!dev) {
			eprintf("%s: unable to find the mount infos\n",
					dpath);
			filescan_count_skip(lock->stats,
					    SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}

		fs_source = mnt_fs_get_source(dev);
		first_device = extract_first_device(fs_source);

		if (!first_device) {
			eprintf("Memory allocation failed\n");
			filescan_count_skip(lock->stats, SCAN_SKIP_UNREADABLE);
			return 1;
		}

		uuid_found = blkid_get_tag_value(NULL, "UUID", first_device);
		free(first_device);
		if (!uuid_found) {
			eprintf("libblkid could not get uuid for "
					"device %s. Run blkid as root to "
					"populate the cache.\n",
					mnt_fs_get_source(dev));
			filescan_count_skip(lock->stats,
					    SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}

		/*
		 * A tag that is not in UUID form would leave a null UUID, and
		 * a null locked UUID reads as "not locked yet" (#282).
		 */
		if (uuid_parse(uuid_found, probe->uuid) ||
		    uuid_is_null(probe->uuid)) {
			eprintf("libblkid gave \"%s\" as the UUID of device "
				"%s, which is not one\n", uuid_found,
				mnt_fs_get_source(dev));
			filescan_count_skip(lock->stats,
					    SCAN_SKIP_UNSUPPORTED_FS);
			return 1;
		}
	}
	return 0;
}

/*
 * A root refused before it could be locked onto a supported filesystem.
 * Returns false, which the seeding hands back.
 */
static bool seed_reject(struct fs_lock *lock)
{
	lock->seed_failed = true;
	return false;
}

/*
 * `path` is not on the filesystem this run is locked to (#282). A root the user
 * named - on the command line or the stdin list - is then a root the run does
 * not cover: say so (lock_root() counts it). It used to be dropped with no
 * message and exit 0, and a replay kept dropping it. A filesystem mounted
 * below a root stays out as before, and -v says so.
 */
static bool other_fs(struct fs_lock *lock, const char *path, bool root)
{
	if (root) {
		declare_display_path(disp, path);

		eprintf("Skipping %s: it is on another filesystem than the "
			"first path, and one run scans one filesystem\n", disp);
	} else if (verbose) {
		declare_display_path(disp, path);

		vprintf("Skipping %s: another filesystem is mounted there\n",
			disp);
	}
	return false;
}

/*
 * Whether `path` lives on the locked filesystem, once one is locked: a root
 * (`root`) or a directory found below one.
 */
static bool same_fs(struct fs_lock *lock, fs_probe_fn probe_fn,
		    const char *path, const struct statx *st, bool root)
{
	struct fs_probe probe = {0,};
	dev_t dev;

	if (!lock->fs.is_btrfs)
		return lock->fs.dev == stx_to_dev(st) ||
		       other_fs(lock, path, root);

	/*
	 * On btrfs each subvolume has a distinct st_dev, so verify by fs UUID
	 * rather than by device. That costs an open()+fstatfs()+ioctl, so cache
	 * devices already confirmed to be on the locked fs and skip the recheck.
	 */
	dev = stx_to_dev(st);
	if (verified_dev_get(lock, dev))
		return true;

	if (probe_fn(lock, path, &probe, true))
		return false;

	if (!probe.is_btrfs || uuid_compare(probe.uuid, lock->fs.uuid) != 0)
		return other_fs(lock, path, root);

	verified_dev_put(lock, dev);
	return true;
}

/* Lock onto the filesystem of the root at `path`, which `probe` describes. */
static void lock_onto(struct fs_lock *lock, const struct statx *st,
		      const struct fs_probe *probe)
{
	uuid_copy(lock->fs.uuid, probe->uuid);
	lock->fs.dev = stx_to_dev(st);
	lock->fs.is_btrfs = probe->is_btrfs;
	/*
	 * If it is a filesystem oans knows by name it is usable as-is;
	 * otherwise the verdict waits for a file to be asked for FIDEDUPERANGE
	 * (#224), because the ioctl needs a writable regular file and a root is
	 * normally a directory.
	 *
	 * Deferring costs nothing that matters: the probe happens on the first
	 * file the walk produces, long before any of it is hashed, so an
	 * unsupported filesystem still fails in a second and with one clear
	 * message -- not with a FIEMAP error per file and a misleading "Nothing
	 * to deduplicate" at exit 0, which is what the upfront rejection was
	 * there to prevent. A hashfile records the filesystem's UUID, not
	 * whether it can be deduped, so a replay onto an unrecognised
	 * filesystem still has to ask.
	 */
	lock->fs.dedupe = probe->supported ? DEDUPE_SUPPORT_YES
					    : DEDUPE_SUPPORT_UNKNOWN;
}

static bool lock_or_check_root(struct fs_lock *lock, fs_probe_fn probe_fn,
			       const char *path, const struct statx *st)
{
	struct fs_probe probe = {0,};

	/* No hashfile UUID: lock onto this root's filesystem. */
	if (uuid_is_null(lock->fs.uuid)) {
		dprintf("Empty hashfile, locking on the current file\n");
		if (probe_fn(lock, path, &probe, false))
			return seed_reject(lock);
		lock_onto(lock, st, &probe);
		return true;
	}

	/*
	 * The hashfile pinned the UUID, but no root has been locked yet: this
	 * one must be on that filesystem, and supplies the runtime data.
	 */
	if (lock->fs.dev == 0) {
		if (probe_fn(lock, path, &probe, false))
			return seed_reject(lock);

		if (uuid_compare(probe.uuid, lock->fs.uuid) != 0) {
			declare_display_path(disp, path);
			/* 36-byte uuid + NUL; not UUID_STR_LEN, which older libuuid lacks */
			char found[37], locked[37];

			/* One call: a line in pieces breaks the live block (#179). */
			uuid_unparse(probe.uuid, found);
			uuid_unparse(lock->fs.uuid, locked);
			eprintf("%s lives on fs %s while the hashfile is locked "
				"on fs %s.\n", disp, found, locked);
			filescan_count_skip(lock->stats,
					    SCAN_SKIP_UNSUPPORTED_FS);
			return seed_reject(lock);
		}

		lock_onto(lock, st, &probe);
		return true;
	}

	return same_fs(lock, probe_fn, path, st, true);
}

/* A root refused for whatever reason is one the run does not cover: counted
 * here, once, so the run exits 2. */
static bool lock_root(struct fs_lock *lock, fs_probe_fn probe_fn,
		      const char *path, const struct statx *st)
{
	if (lock_or_check_root(lock, probe_fn, path, st))
		return true;
	lock->roots_unusable++;
	return false;
}

void fs_lock_pin(struct fs_lock *lock, const uuid_t uuid)
{
	if (!uuid_is_null(uuid))
		uuid_copy(lock->fs.uuid, uuid);
}

bool fs_lock_root(struct fs_lock *lock, const char *path,
		  const struct statx *st)
{
	return lock_root(lock, probe_fs, path, st);
}

void fs_lock_root_unusable(struct fs_lock *lock)
{
	lock->roots_unusable++;
}

void fs_lock_root_seeded(struct fs_lock *lock)
{
	lock->roots_seeded++;
}

bool fs_lock_same_fs(struct fs_lock *lock, const char *path,
		     const struct statx *st)
{
	/* Every path asked about is below a seeded root, so a root is locked:
	 * nothing here writes the lock, which the walkers share. */
	abort_on(lock->fs.dev == 0);
	return same_fs(lock, probe_fs, path, st, false);
}

unsigned int fs_lock_roots_unusable(const struct fs_lock *lock)
{
	return lock->roots_unusable;
}

bool fs_lock_none_usable(const struct fs_lock *lock)
{
	return lock->roots_unusable && lock->roots_seeded == 0;
}

bool fs_lock_seed_failed(const struct fs_lock *lock)
{
	return lock->seed_failed && lock->roots_seeded == 0;
}

/*
 * The one place that says this filesystem cannot be deduplicated (#224). Which
 * of the cases it is decides the advice, so they are worded here together
 * rather than assembled by whoever noticed: a definite no; files asked that
 * could not answer (the shape a stacking filesystem produces, and the one a
 * user is least likely to guess); FS_PROBE_MAX_UNASKED files that could not be
 * asked; and a walk that ended without the question ever being put.
 */
static void report_fs_unusable(const struct fs_lock *lock)
{
	if (lock->fs.dedupe == DEDUPE_SUPPORT_NO)
		eprintf("Error: this filesystem does not support "
			"FIDEDUPERANGE.\n");
	else if (lock->fs.dedupe_probe_unasked >= FS_PROBE_MAX_UNASKED)
		eprintf("Error: could not determine whether this filesystem "
			"supports FIDEDUPERANGE - gave up after %u file(s) that "
			"were too small (under two blocks) or not writable, "
			"before any file could answer.\n",
			lock->fs.dedupe_probe_unasked);
	else if (lock->fs.dedupe_probe_tries)
		eprintf("Error: could not determine whether this filesystem "
			"supports FIDEDUPERANGE - %u file(s) were asked and "
			"none could answer. A stacking filesystem such as "
			"overlayfs reports its lower filesystem's refusal this "
			"way.\n", lock->fs.dedupe_probe_tries);
	else if (lock->fs.dedupe_probe_unasked)
		eprintf("Error: no file could test whether this filesystem "
			"supports FIDEDUPERANGE - %u file(s) were too small "
			"(under two blocks) or not writable.\n",
			lock->fs.dedupe_probe_unasked);
	else
		eprintf("Error: no file was available to test whether this "
			"filesystem supports FIDEDUPERANGE.\n");

	if (lock->fs.dedupe != DEDUPE_SUPPORT_NO &&
	    lock->fs.dedupe_probe_unasked)
		eprintf("A file can be asked, and deduplicated, only if the user "
			"running oans may write to it or owns it.\n");
	eprintf("oans needs FIDEDUPERANGE to deduplicate; it is known to work "
		"on btrfs and XFS.\n");
}

/* Settled as unusable: say so. The caller stops the walk. */
static bool settle_refuse(const struct fs_lock *lock)
{
	report_fs_unusable(lock);
	filescan_count_skip(lock->stats, SCAN_SKIP_UNSUPPORTED_FS);
	return false;
}

/*
 * A file that cannot host the probe: the walk offers the next one, until
 * FS_PROBE_MAX_UNASKED of them have gone by with the question still open.
 */
bool fs_lock_settle_unasked(struct fs_lock *lock, const char *path,
			    const char *why)
{
	if (verbose) {
		declare_display_path(disp, path);

		vprintf("Not asking %s about FIDEDUPERANGE support: %s\n",
			disp, why);
	}
	if (++lock->fs.dedupe_probe_unasked < FS_PROBE_MAX_UNASKED)
		return true;
	return settle_refuse(lock);
}

/*
 * A file answered. A file can fail to answer for reasons of its own, so an
 * inconclusive result moves on to the next file rather than condemning the
 * tree, until FS_PROBE_MAX_TRIES of them have.
 */
bool fs_lock_settle(struct fs_lock *lock, const char *path,
		    enum dedupe_support answer)
{
	switch (answer) {
	case DEDUPE_SUPPORT_YES:
		lock->fs.dedupe = DEDUPE_SUPPORT_YES;
		vprintf("Filesystem supports FIDEDUPERANGE; scanning.\n");
		return true;
	case DEDUPE_SUPPORT_UNKNOWN:
		if (++lock->fs.dedupe_probe_tries < FS_PROBE_MAX_TRIES) {
			declare_display_path(disp, path);

			vprintf("Could not settle FIDEDUPERANGE support from "
				"%s; trying another file\n", disp);
			return true;	/* let the walk offer another file */
		}
		break;			/* budget spent; report what we know */
	case DEDUPE_SUPPORT_NO:
		lock->fs.dedupe = DEDUPE_SUPPORT_NO;
		break;
	}

	return settle_refuse(lock);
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
bool fs_lock_report_unusable(const struct fs_lock *lock)
{
	if (interrupted() || lock->fs.dedupe != DEDUPE_SUPPORT_UNKNOWN)
		return false;

	report_fs_unusable(lock);
	return true;
}
