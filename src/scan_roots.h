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
 * only read after it, on the walker threads too. `paths` is built on the main
 * thread by scan_roots_add() before any walker exists and read there by the
 * seeder, so it needs no lock.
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
	 * The realpath'd roots, in the order given. Only the checkpoint seeder
	 * reads them: a hashfile may hold checkpoints for trees this run was
	 * not asked to look at (one hashfile, several roots on different
	 * days), and hashing those would be scanning what the user did not ask
	 * for. The walk does not need them; it only ever descends from a root.
	 */
	GPtrArray	*paths;
};

/* Start an empty list of roots. Call before scan_roots_add(). */
void scan_roots_begin(struct scan_rootset *r);
void scan_roots_free(struct scan_rootset *r);

/*
 * A root the user named: resolve it, filter it, lock onto its filesystem (or
 * check it against the lock), and seed the walk with it. Main thread, before
 * the walkers start. Returns nonzero on fatal errors only; a root that cannot
 * be used is counted (fs_lock_root_unusable()) and skipped.
 */
int scan_roots_add(struct scan_rootset *r, char *in_path, struct dbhandle *db);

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
 * True when the already-open `fd` lives in a read-only btrfs subvolume. One
 * ioctl per device, cached and shared with the walk's own lookups. False for
 * anything that is not a btrfs subvolume.
 *
 * The csum workers ask, to flag a row FILE_RO_SUBVOL (file_flags.h), which the
 * dedupe phase prefers as a group's source. Under --skip-readonly-subvols the
 * walk keeps such files out of the hashfile, so filescan_init() hands the
 * workers a check that answers false without asking. `dev` is the open
 * file's st_dev, from the fstat open_listed_file() made.
 */
bool scan_fd_is_readonly_subvol(const struct scan_rootset *r, int fd,
				dev_t dev);

#endif	/* __SCAN_ROOTS_H__ */
