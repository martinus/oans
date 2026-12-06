#ifndef	__FS_LOCK_H__
#define	__FS_LOCK_H__

#include <stdbool.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <uuid/uuid.h>

#include "dedupe.h"

/*
 * The one filesystem a run scans (#282), and whether it can be deduplicated
 * (#224): the lock, the roots that could not be used, and the wording of every
 * refusal.
 *
 * Thread confinement, by function:
 *
 *   main thread, before any walker exists   fs_lock_init(), fs_lock_reset(),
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

/* Read the DUPEREMOVE_FORCE_FS_PROBE hook. Main thread, before the walk. */
void fs_lock_init(void);
/* Forget the lock and the root counts. Main thread, before seeding. */
void fs_lock_reset(void);
/* Free the walkers' device cache. The lock stays readable: the hashfile
 * config and the dedupe phase read it after the walk. */
void fs_lock_free(void);

/* The lock as it stands. Read-only to everyone but this module. */
const struct locked_fs *fs_lock_get(void);

/*
 * Seeding, on the main thread. fs_lock_pinned() is true once the filesystem's
 * UUID is known; until then the caller looks for one in the hashfile and
 * hands it to fs_lock_pin() (a null UUID pins nothing).
 */
bool fs_lock_pinned(void);
void fs_lock_pin(const uuid_t uuid);

/*
 * A root the user named: lock onto its filesystem, or check it against the
 * lock. False refuses it, having said why and counted it as the case is.
 */
bool fs_lock_root(const char *path, const struct statx *st);
/* A root that could not be locked before fs_lock_root() could ask. */
void fs_lock_root_unlocked(void);
/* A root that could not be resolved or stat()ed (#146). */
void fs_lock_root_unusable(void);
/* A root that was seeded into the walk. */
void fs_lock_root_seeded(void);

/*
 * Whether a directory found below a root lives on the locked filesystem. Safe
 * on the walker threads; the roots must have been seeded (a root locked).
 */
bool fs_lock_same_fs(const char *path, const struct statx *st);

/*
 * Settling whether the filesystem can be deduplicated, by asking files (#224),
 * on the single file consumer. Each returns false once it is settled as
 * unusable, having said so; the caller then stops the walk.
 *
 * fs_lock_settle_unasked(): `path` could not host the probe, for reason `why`.
 * fs_lock_settle(): `path` answered `answer`.
 */
bool fs_lock_settle_unasked(const char *path, const char *why);
bool fs_lock_settle(const char *path, enum dedupe_support answer);

/*
 * Say, once the walk has ended, that it never established this filesystem can
 * be deduplicated; true when it said so (see #224).
 */
bool fs_lock_report_unusable(void);

/*
 * How many roots named on the command line (or in a "-" stdin list) the run
 * does not cover: not resolved, not stat()ed, or on another filesystem. The
 * caller reports it in the exit status instead of exiting 0. Config-driven
 * skips are deliberately excluded.
 */
unsigned int fs_lock_roots_unusable(void);

/*
 * True when no root could be seeded because none could be locked onto a
 * supported filesystem (e.g. XFS whose UUID could not be read without root on
 * an old kernel). Lets the caller fail loudly instead of reporting a silent,
 * successful no-op.
 */
bool fs_lock_seed_failed(void);

#endif	/* __FS_LOCK_H__ */
