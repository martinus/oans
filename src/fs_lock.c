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

/*
 * Set while seeding the roots -- on the main thread, before any walker
 * exists -- and thereafter read by the walkers. The dedupe verdict and its
 * counters are touched only by the single file consumer, so none of it needs
 * a lock.
 */
static struct locked_fs locked_fs;

/*
 * Test hook (DUPEREMOVE_FORCE_FS_PROBE): drop the allowlist fast path so the
 * probe decides for btrfs and XFS too. Without it the accept branch is
 * unreachable in tests -- the only filesystems known to answer yes are exactly
 * the two that never reach the probe (test_fs_probe.py).
 *
 * Read once in fs_lock_init(), on the main thread: probe_fs() runs on the
 * walker threads (the btrfs per-device recheck), and a lazy getenv() there
 * would be a race between workers for no reason.
 */
static bool force_fs_probe;

/*
 * Set when a seeded root is rejected because it could not be locked onto a
 * supported filesystem: its UUID could not be read (e.g. XFS on a pre-6.4
 * kernel run without root) or it lives on a different fs than the one the
 * hashfile is locked on. Together with a zero seed count this turns an
 * otherwise silent "Nothing to deduplicate" no-op into a hard error.
 */
static bool seed_fs_lock_failed;
static unsigned int nr_roots_seeded;

/*
 * Scan roots named explicitly by the user (argv, or a "-" stdin list) that
 * could not be resolved or stat()ed (#146), or live on another filesystem
 * (#282).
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
 * Cache of devices already confirmed to belong to the locked filesystem.
 *
 * On btrfs, fs_lock_same_fs() verifies each directory lives on the locked fs
 * by comparing its fs UUID, because subvolumes have distinct st_dev values so
 * a plain device compare can't span them. That costs an open()+statfs()+ioctl
 * per directory. Since the answer is stable per device, remember each
 * confirmed device and skip the recheck for every later directory on the same
 * subvolume. The walker threads share it, hence the mutex.
 */
static GHashTable *verified_devs;	/* set of dev_t */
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

void fs_lock_init(void)
{
	force_fs_probe = test_hook(HOOK_FORCE_FS_PROBE) != NULL;
}

void fs_lock_reset(void)
{
	memset(&locked_fs, 0, sizeof(locked_fs));
	seed_fs_lock_failed = false;
	nr_roots_seeded = 0;
	nr_roots_unusable = 0;
	fs_lock_free();
}

void fs_lock_free(void)
{
	g_clear_pointer(&verified_devs, g_hash_table_destroy);
}

const struct locked_fs *fs_lock_get(void)
{
	return &locked_fs;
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
typedef int (*fs_probe_fn)(const char *path, struct fs_probe *probe,
			   bool btrfs_only);

/*
 * The filesystems oans knows how to deduplicate on by name. This is a fast
 * path, not the definition: anything else is asked directly for FIDEDUPERANGE
 * (#224). Keeping the two named here means the validated filesystems never
 * depend on the probe -- their behaviour is exactly what it always was.
 */
static bool is_fs_allowlisted(const struct statfs *fs)
{
	/* Test hook, read once in fs_lock_init(): pretend nothing is known so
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
static int probe_fs(const char *path, struct fs_probe *probe, bool btrfs_only)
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
			int err = errno;

			/* perror()'s text, through the log sink (live-block.md) */
			eprintf("unable to read and parse /proc/self/mountinfo: "
				"%s\n", strerror(err));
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
		 * a null locked UUID reads as "not locked yet" (#282).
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

/*
 * A root refused before it could be locked onto a supported filesystem.
 * Returns false, which the seeding hands back.
 */
static bool seed_reject(void)
{
	seed_fs_lock_failed = true;
	return false;
}

/*
 * `path` is not on the filesystem this run is locked to (#282). A root the user
 * named - on the command line or the stdin list - is then a root the run does
 * not cover: say so, and count it so the run exits 2. It used to be dropped
 * with no message and exit 0, and a replay kept dropping it. A filesystem
 * mounted below a root stays out as before, and -v says so.
 */
static bool other_fs(const char *path, bool root)
{
	if (root) {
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

/*
 * Whether `path` lives on the locked filesystem, once one is locked: a root
 * (`root`) or a directory found below one.
 */
static bool same_fs(fs_probe_fn probe_fn, const char *path,
		    const struct statx *st, bool root)
{
	struct fs_probe probe = {0,};
	dev_t dev;

	if (!locked_fs.is_btrfs)
		return locked_fs.dev == stx_to_dev(st) || other_fs(path, root);

	/*
	 * On btrfs each subvolume has a distinct st_dev, so verify by fs UUID
	 * rather than by device. That costs an open()+fstatfs()+ioctl, so cache
	 * devices already confirmed to be on the locked fs and skip the recheck.
	 */
	dev = stx_to_dev(st);
	if (verified_dev_get(dev))
		return true;

	if (probe_fn(path, &probe, true)) {
		if (root)
			nr_roots_unusable++;
		return false;
	}

	if (!probe.is_btrfs || uuid_compare(probe.uuid, locked_fs.uuid) != 0)
		return other_fs(path, root);

	verified_dev_put(dev);
	return true;
}

/* Lock onto the filesystem of the root at `path`, which `probe` describes. */
static void lock_onto(const struct statx *st, const struct fs_probe *probe)
{
	uuid_copy(locked_fs.uuid, probe->uuid);
	locked_fs.dev = stx_to_dev(st);
	locked_fs.is_btrfs = probe->is_btrfs;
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
	locked_fs.dedupe = probe->supported ? DEDUPE_SUPPORT_YES
					    : DEDUPE_SUPPORT_UNKNOWN;
}

static bool lock_root(fs_probe_fn probe_fn, const char *path,
		      const struct statx *st)
{
	struct fs_probe probe = {0,};

	/* No hashfile UUID: lock onto this root's filesystem. */
	if (uuid_is_null(locked_fs.uuid)) {
		dprintf("Empty hashfile, locking on the current file\n");
		if (probe_fn(path, &probe, false))
			return seed_reject();
		lock_onto(st, &probe);
		return true;
	}

	/*
	 * The hashfile pinned the UUID, but no root has been locked yet: this
	 * one must be on that filesystem, and supplies the runtime data.
	 */
	if (locked_fs.dev == 0) {
		if (probe_fn(path, &probe, false))
			return seed_reject();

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
			nr_roots_unusable++;
			return seed_reject();
		}

		lock_onto(st, &probe);
		return true;
	}

	return same_fs(probe_fn, path, st, true);
}

bool fs_lock_pinned(void)
{
	return !uuid_is_null(locked_fs.uuid);
}

void fs_lock_pin(const uuid_t uuid)
{
	if (!uuid_is_null(uuid))
		uuid_copy(locked_fs.uuid, uuid);
}

bool fs_lock_root(const char *path, const struct statx *st)
{
	return lock_root(probe_fs, path, st);
}

void fs_lock_root_unlocked(void)
{
	seed_reject();
}

void fs_lock_root_unusable(void)
{
	nr_roots_unusable++;
}

void fs_lock_root_seeded(void)
{
	nr_roots_seeded++;
}

bool fs_lock_same_fs(const char *path, const struct statx *st)
{
	/* Every path asked about is below a seeded root, so a root is locked:
	 * nothing here writes the lock, which the walkers share. */
	abort_on(locked_fs.dev == 0);
	return same_fs(probe_fs, path, st, false);
}

unsigned int fs_lock_roots_unusable(void)
{
	return nr_roots_unusable;
}

bool fs_lock_seed_failed(void)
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

/* Settled as unusable: say so. The caller stops the walk. */
static bool settle_refuse(void)
{
	report_fs_unusable();
	filescan_count_skip(SCAN_SKIP_UNSUPPORTED_FS);
	return false;
}

/*
 * A file that cannot host the probe: the walk offers the next one, until
 * FS_PROBE_MAX_UNASKED of them have gone by with the question still open.
 */
bool fs_lock_settle_unasked(const char *path, const char *why)
{
	if (verbose) {
		declare_display_path(disp, path);

		vprintf("Not asking %s about FIDEDUPERANGE support: %s\n",
			disp, why);
	}
	if (++locked_fs.dedupe_probe_unasked < FS_PROBE_MAX_UNASKED)
		return true;
	return settle_refuse();
}

/*
 * A file answered. A file can fail to answer for reasons of its own, so an
 * inconclusive result moves on to the next file rather than condemning the
 * tree, until FS_PROBE_MAX_TRIES of them have.
 */
bool fs_lock_settle(const char *path, enum dedupe_support answer)
{
	switch (answer) {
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

	return settle_refuse();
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
bool fs_lock_report_unusable(void)
{
	if (interrupted() || locked_fs.dedupe != DEDUPE_SUPPORT_UNKNOWN)
		return false;

	report_fs_unusable();
	return true;
}
