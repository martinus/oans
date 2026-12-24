#ifndef	__FS_LOCK_H__
#define	__FS_LOCK_H__

#include <stdbool.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <uuid/uuid.h>

#include <glib.h>

#include "dedupe.h"

struct scan_stats;

/*
 * The one filesystem a run scans (#282), and whether it can be deduplicated
 * (#224): the lock, the roots that could not be used, and the wording of every
 * refusal.
 *
 * Thread confinement, by function:
 *
 *   main thread, before any walker exists   fs_lock_init(),
 *                                           fs_lock_pin(), fs_lock_root(),
 *                                           fs_lock_root_*()
 *   any thread, once the roots are seeded   fs_lock_same_fs(), fs_lock_get()
 *                                           (fs_lock_get() also on the main
 *                                           thread while seeding)
 *   the single file consumer                fs_lock_settle*()
 *   main thread, after the walk             fs_lock_report_unusable(),
 *                                           fs_lock_roots_unusable(),
 *                                           fs_lock_seed_failed(),
 *                                           fs_lock_free()
 *
 * Seeding writes the lock and the walkers only read it, so it needs no lock;
 * the walkers' one shared cache (the devices already verified on btrfs) has a
 * mutex. The settle counters belong to the consumer.
 *
 * The state is a struct fs_lock the scan owns (struct filescan's `lock`),
 * which every function below takes.
 */
struct locked_fs {
	/* Pinned by the hashfile (a replay) or by the first root. */
	uuid_t uuid;
	/* The dev_t may change at each run, so it is learnt at runtime; 0
	 * until a root has been locked. */
	dev_t dev;
	bool is_btrfs;
	/*
	 * Whether this filesystem can be deduplicated (#224). YES straight away
	 * for one oans knows by name; otherwise UNKNOWN until a file is asked
	 * for FIDEDUPERANGE.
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

/*
 * How many files may be asked before giving up on a filesystem oans does not
 * recognise. A file can fail to answer for reasons of its own, so one
 * inconclusive result must not condemn the tree; but a filesystem that never
 * answers must not read the whole tree first either. Files that cannot host
 * the probe at all -- too small, not writable -- are not asked and do not
 * count toward it, but toward FS_PROBE_MAX_UNASKED.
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

static inline dev_t stx_to_dev(const struct statx *stx)
{
	return makedev(stx->stx_dev_major, stx->stx_dev_minor);
}

/* One scan's lock. Only the functions below touch the fields. */
struct fs_lock {
	/*
	 * Set while seeding the roots -- on the main thread, before any
	 * walker exists -- and thereafter read by the walkers. The dedupe
	 * verdict and its counters are touched only by the single file
	 * consumer, so none of it needs a lock.
	 */
	struct locked_fs fs;
	/*
	 * Test hook (DUPEREMOVE_FORCE_FS_PROBE): drop the allowlist fast path
	 * so the probe decides for btrfs and XFS too. Without it the accept
	 * branch is unreachable in tests -- the only filesystems known to
	 * answer yes are exactly the two that never reach the probe
	 * (test_fs_probe.py).
	 *
	 * Read once in fs_lock_init(), on the main thread: probe_fs() runs on
	 * the walker threads (the btrfs per-device recheck), and a lazy
	 * getenv() there would be a race between workers for no reason.
	 */
	bool force_probe;
	/*
	 * Set when a seeded root is rejected because it could not be locked
	 * onto a supported filesystem: its UUID could not be read (e.g. XFS on
	 * a pre-6.4 kernel run without root) or it lives on a different fs
	 * than the one the hashfile is locked on. Together with a zero seed
	 * count this turns an otherwise silent "Nothing to deduplicate" no-op
	 * into a hard error.
	 */
	bool seed_failed;
	unsigned int roots_seeded;
	/*
	 * Scan roots named explicitly by the user (argv, or a "-" stdin list)
	 * that could not be resolved or stat()ed (#146), live on another
	 * filesystem (#282), or could not be locked (seed_failed, above).
	 *
	 * Distinct from the general skip counters: a root is *user input*, so
	 * failing to use one is always worth an error, where a file met
	 * mid-walk that the scanner cannot open is a routine event on a real
	 * NAS tree. Nothing here counts a root dropped by the user's own
	 * configuration - an --exclude match, --min-filesize, a read-only
	 * subvolume - since those are the user asking for the skip.
	 */
	unsigned int roots_unusable;
	/*
	 * Devices already confirmed to belong to the locked filesystem.
	 *
	 * On btrfs, fs_lock_same_fs() verifies each directory lives on the
	 * locked fs by comparing its fs UUID, because subvolumes have distinct
	 * st_dev values so a plain device compare can't span them. That costs
	 * an open()+statfs()+ioctl per directory. Since the answer is stable
	 * per device, remember each confirmed device and skip the recheck for
	 * every later directory on the same subvolume. The walker threads
	 * share it, hence the mutex.
	 */
	GHashTable *verified_devs;	/* set of dev_t */
	GMutex verified_dev_lock;
	/* Where a refused root or filesystem is counted (scan_stats.h). */
	struct scan_stats *stats;
};

/*
 * Start with no lock, counting refusals in `stats`, and read the
 * DUPEREMOVE_FORCE_FS_PROBE hook. Main thread, before the walk.
 */
void fs_lock_init(struct fs_lock *lock, struct scan_stats *stats);
/* Free the walkers' device cache and its mutex. The lock stays readable: the
 * hashfile config and the dedupe phase read it after the walk. */
void fs_lock_free(struct fs_lock *lock);

/* The lock as it stands. Read-only to everyone but this module. */
const struct locked_fs *fs_lock_get(const struct fs_lock *lock);

/*
 * Seeding, on the main thread. fs_lock_pinned() is true once the filesystem's
 * UUID is known; until then the caller looks for one in the hashfile and
 * hands it to fs_lock_pin() (a null UUID pins nothing).
 */
bool fs_lock_pinned(const struct fs_lock *lock);
void fs_lock_pin(struct fs_lock *lock, const uuid_t uuid);

/*
 * A root the user named: lock onto its filesystem, or check it against the
 * lock. False refuses it, having said why and counted it as the case is.
 */
bool fs_lock_root(struct fs_lock *lock, const char *path,
		  const struct statx *st);
/* A root that could not be locked before fs_lock_root() could ask; counted as
 * unusable, like every root fs_lock_root() refuses. */
void fs_lock_root_unlocked(struct fs_lock *lock);
/* A root that could not be resolved or stat()ed (#146). */
void fs_lock_root_unusable(struct fs_lock *lock);
/* A root that was seeded into the walk. */
void fs_lock_root_seeded(struct fs_lock *lock);

/*
 * Whether a directory found below a root lives on the locked filesystem. Safe
 * on the walker threads; the roots must have been seeded (a root locked).
 */
bool fs_lock_same_fs(struct fs_lock *lock, const char *path,
		     const struct statx *st);

/*
 * Settling whether the filesystem can be deduplicated, by asking files (#224),
 * on the single file consumer. Each returns false once it is settled as
 * unusable, having said so; the caller then stops the walk.
 *
 * fs_lock_settle_unasked(): `path` could not host the probe, for reason `why`.
 * fs_lock_settle(): `path` answered `answer`.
 */
bool fs_lock_settle_unasked(struct fs_lock *lock, const char *path,
			    const char *why);
bool fs_lock_settle(struct fs_lock *lock, const char *path,
		    enum dedupe_support answer);

/*
 * Say, once the walk has ended, that it never established this filesystem can
 * be deduplicated; true when it said so (see #224).
 */
bool fs_lock_report_unusable(const struct fs_lock *lock);

/*
 * How many roots named on the command line (or in a "-" stdin list) the run
 * does not cover: not resolved, not stat()ed, on another filesystem, or on one
 * that could not be identified. The
 * caller reports it in the exit status instead of exiting 0. Config-driven
 * skips are deliberately excluded.
 */
unsigned int fs_lock_roots_unusable(const struct fs_lock *lock);

/*
 * True when the run could use none of its roots, at least one of them not for a
 * reason the user asked for (fs_lock_roots_unusable()): it scanned nothing, so
 * it says nothing about what a replay should scan.
 */
bool fs_lock_none_usable(const struct fs_lock *lock);

/*
 * True when no root could be seeded because none could be locked onto a
 * supported filesystem (e.g. XFS whose UUID could not be read without root on
 * an old kernel). Lets the caller fail loudly instead of reporting a silent,
 * successful no-op.
 */
bool fs_lock_seed_failed(const struct fs_lock *lock);

#endif	/* __FS_LOCK_H__ */
