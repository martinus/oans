#ifndef	__SCAN_ROOTS_H__
#define	__SCAN_ROOTS_H__

/*
 * Which files a scan reaches: the roots it was pointed at, and the filter the
 * walk applies below them (exclude, file type, size limits, read-only
 * subvolumes, the locked filesystem). The consumer (file_scan.c) decides what
 * each file means to the hashfile; nothing here writes to it.
 */

#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>

#include <glib.h>

struct dbhandle;
struct fs_lock;
struct scan_stats;
struct subvol_cache;
struct scan_walk;

/*
 * Part of struct filescan. The filter's fields are set by filescan_init() and
 * only read after it, on the walker threads too. `roots` is built on the main
 * thread by scan_roots_add() before any walker exists and read there by the
 * seeder, the consumer and the prune, so it needs no lock.
 */
struct scan_rootset {
	uint64_t	min_filesize;	/* skip regular files smaller than this */
	uint64_t	max_filesize;	/* ... and larger than this; 0: no limit */
	bool		recurse;	/* -r: descend below the roots */
	bool		skip_readonly_subvols;
	bool		checkpoints;	/* a hashfile, which may hold checkpoints */
	/*
	 * The scan's filesystem lock (fs_lock.h): seeding locks it, the
	 * filter and the walkers read it.
	 */
	struct fs_lock	*lock;
	/* The scan's skip counters (scan_stats.h). */
	struct scan_stats *stats;
	/* The scan's read-only subvolume cache (subvol_cache.h). */
	struct subvol_cache *subvols;
	/* The walk the roots and checkpointed files are seeded into. */
	struct scan_walk *walk;
	/*
	 * The realpath'd roots, each with what became of it (enum root_kind,
	 * scan_roots.c). The checkpoint seeder and the prune read them: a
	 * hashfile may hold rows and checkpoints of trees this run was not
	 * asked to look at (one hashfile, several roots on different days), and
	 * those are not this run's to hash or drop. The walk does not need
	 * them; it only ever descends from a root.
	 */
	GHashTable	*roots;
	bool		have_dir;	/* one of them is a directory */
	/*
	 * One root lies below another, so the walk may meet a file twice
	 * (scan_roots_find_overlap()).
	 */
	bool		overlap;
};

/* Start an empty set of roots. Call before scan_roots_add(). */
void scan_roots_begin(struct scan_rootset *r);
void scan_roots_free(struct scan_rootset *r);

/*
 * A root the user named: resolve it, filter it, lock onto its filesystem (or
 * check it against the lock), and seed the walk with it. Main thread, before
 * the walkers start. Returns nonzero on fatal errors only; a root that cannot
 * be used is counted (fs_lock_root_unusable()) and skipped, one named before
 * is skipped.
 */
int scan_roots_add(struct scan_rootset *r, char *in_path, struct dbhandle *db);

/* Set `overlap`. After the last root, before the walk. */
void scan_roots_find_overlap(struct scan_rootset *r);

/*
 * Whether to take an entry met below a root: the filter, then, for a
 * directory, the locked filesystem. Safe on the walker threads.
 */
bool scan_roots_admit(const struct scan_rootset *r, const char *path,
		      const struct statx *st);

/*
 * Queue every file a checkpoint is waiting on that the walk would reach,
 * ahead of the walk (#159, #281). After the roots, before the walkers start.
 */
void scan_roots_seed_checkpointed(const struct scan_rootset *r,
				  struct dbhandle *db);

/*
 * Whether this run's configuration keeps the walk from ever taking `path`, by
 * where it lies: under a root it left out, or in or below something excluded,
 * or below a read-only subvolume it skips. False for a path outside the roots
 * and, without -r, for one deeper than the walk goes: the run was not asked
 * about those. Main thread.
 */
bool scan_roots_reject_path(const struct scan_rootset *r, const char *path);

/*
 * Whether a stored row, of inode (ino, subvol) at `path`, describes a file this
 * run would not take: scan_roots_reject_path(), or by what is at `path` now,
 * which is no regular file, outside the size limits, in a skipped read-only
 * subvolume, or another inode. For the prune, about rows the walk did not
 * confirm: such a row must not reach the dedupe phase. Counts no skip. It stats
 * the path; one that cannot be stat'ed is not rejected.
 */
bool scan_roots_reject_row(const struct scan_rootset *r, const char *path,
			   uint64_t ino, uint64_t subvol);

/*
 * True when the already-open `fd` lives in a read-only btrfs subvolume. One
 * ioctl per device, cached and shared with the walk's own lookups. False for
 * anything that is not a btrfs subvolume.
 *
 * The csum workers ask, to flag a row FILE_RO_SUBVOL (file_flags.h), which the
 * dedupe phase prefers as a group's source. Under --skip-readonly-subvols the
 * walk keeps such files out of the hashfile, so filescan_init() hands the
 * workers a check that answers false without an fstat().
 */
bool scan_fd_is_readonly_subvol(const struct scan_rootset *r, int fd);

#endif	/* __SCAN_ROOTS_H__ */
