#ifndef	__FILE_SCAN_H__
#define	__FILE_SCAN_H__

#include <sys/types.h>
#include <stdbool.h>
#include <stdint.h>

#include "dbfile.h"
#include "hash_core.h"

/*
 * The scan's slice of the run's configuration. The front end builds it from
 * the frozen config, right before filescan_init(), which copies it.
 */
struct filescan_params {
	char		*hashfile;	/* NULL: in memory, so no checkpoints */
	uint64_t	min_filesize;	/* skip regular files smaller than this */
	uint64_t	max_filesize;	/* ... and larger than this; 0: no limit */
	unsigned int	io_threads;	/* walkers and csum workers (0: one walker) */
	unsigned int	batch_size;	/* files per generation (-B) */
	bool		recurse;	/* -r */
	bool		skip_readonly_subvols;
	bool		keep_cached;	/* -d follows: leave files in the page cache */
	bool		layout_copy;	/* false: DUPEREMOVE_NO_LAYOUT_COPY */
	/*
	 * blocksize, block_hashes, skip_zeroes, extent_hashes. The test hooks'
	 * block_batch_max and old_hole_digests are scan_hash_start()'s.
	 */
	struct hash_params hash;
};

/*
 * The hashfile's dedupe watermark: generations at or below it are deduped.
 * The scan stamps new files with the generation after it; the dedupe phase
 * advances it.
 */
extern unsigned int dedupe_seq;

/*
 * Returns nonzero on fatal errors only
 */
int scan_file(char *name, struct dbhandle *db);

/*
 * Parallel directory walk. Bracket the scan_file() seeding calls with
 * filescan_walk_begin()/filescan_walk_run(): begin sets up the walk queues,
 * scan_file() seeds each root, and run() spawns the walker pool and consumes
 * every file found on the calling thread.
 */
void filescan_walk_begin(void);
int filescan_walk_run(struct dbhandle *db);

/*
 * Remove hashfile rows for files deleted from disk since the last scan. Uses
 * the walk's seen-set (built during filescan_walk_run) to skip re-stat()ing
 * files it already confirmed, so call this after scan_files() returns. Returns
 * the number of rows pruned, or -1 on error.
 */
struct prune_report;
int64_t filescan_prune_deleted(struct dbhandle *db,
			       struct prune_report *report);

/*
 * True once a failed hashfile write has cost the scan its open batch (#274).
 * The scan stops, and the run must fail: the next run rehashes those files.
 */
bool filescan_batch_lost(void);

/*
 * True when the already-open `fd` lives in a read-only btrfs subvolume. One
 * ioctl per device, cached and genuinely shared with the walk's own lookups.
 * False for anything that is not a btrfs subvolume, and false by construction
 * whenever the walk is skipping read-only subvolumes (the default), since then
 * none can be in the hashfile to ask about.
 *
 * Used by the dedupe phase, which must never make such a file a dedupe
 * *destination*: FIDEDUPERANGE only ever rewrites the destination, so a
 * read-only member can legally be the source and nothing else (#171).
 */
bool filescan_fd_is_readonly_subvol(int fd);

/*
 * Release scan state that the dedupe phase still needs, so it cannot be freed
 * by filescan_free() while a second consumer is about to read it. Call once,
 * after the dedupe phase.
 */
void filescan_free_late(void);

/*
 * Set up a scan with `p` (copied): the writer, the exclude set, the hashing
 * workers. The copy outlives filescan_free(): the dedupe phase still asks
 * filescan_fd_is_readonly_subvol().
 */
void filescan_init(const struct filescan_params *p);
void filescan_free(void);

#endif	/* __FILE_SCAN_H__ */
