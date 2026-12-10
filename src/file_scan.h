#ifndef	__FILE_SCAN_H__
#define	__FILE_SCAN_H__

#include <sys/types.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "dbfile.h"
#include "dbfile_scan.h"
#include "fs_lock.h"
#include "hash_core.h"
#include "layout_copy.h"
#include "scan_hash.h"
#include "scan_lookup.h"
#include "scan_roots.h"
#include "scan_seen.h"
#include "scan_stats.h"
#include "scan_walk.h"
#include "subvol_cache.h"

struct scan_writer;

/*
 * The scan's slice of the run's configuration. The front end builds it from
 * the frozen config, right before filescan_init(), which copies it.
 */
struct filescan_params {
	char		*hashfile;	/* NULL: in memory, so no checkpoints */
	uint64_t	min_filesize;	/* skip regular files smaller than this */
	uint64_t	max_filesize;	/* ... and larger than this; 0: no limit */
	unsigned int	walk_threads;	/* walkers (0: one walker) */
	unsigned int	hash_threads;	/* csum workers (0: one) */
	unsigned int	batch_size;	/* files per generation (-B) */
	bool		recurse;	/* -r */
	bool		skip_readonly_subvols;
	bool		keep_cached;	/* -d follows: leave files in the page cache */
	bool		layout_copy;	/* false: DUPEREMOVE_NO_LAYOUT_COPY */
	bool		stats;		/* DUPEREMOVE_SCAN_STATS: time the consumer */
	/*
	 * blocksize, block_hashes, skip_zeroes, extent_hashes. The test hooks'
	 * block_batch_max and old_hole_digests are scan_hash_start()'s.
	 */
	struct hash_params hash;
};

/*
 * Where the consumer's time went (DUPEREMOVE_SCAN_STATS), over the consume
 * loop in filescan_walk_run(): from starting the walkers to the end of the
 * walk. The phases are disjoint stretches of the loop, so they add up to at
 * most loop_ns; the rest is the consumer's other per-file work (the subvolume
 * lookup, the seen sets, the listing snapshot's refresh). Without
 * DUPEREMOVE_SCAN_STATS only `files` is counted and no clock is read.
 */
struct scan_consumer_stats {
	uint64_t	files;		/* items the walk handed the consumer */
	uint64_t	empty;		/* pops that found the file queue empty */
	uint64_t	loop_ns;	/* the whole consume loop */
	/*
	 * In those empty pops, waiting on the walkers; includes ending the
	 * listing snapshot when the wait outlasts it (#261).
	 */
	uint64_t	walk_wait_ns;
	/*
	 * The consumer's own dbfile_describe_file() calls, for the files no
	 * walker described (struct scan_lookup_stats): a regular-file root, a
	 * scan without --hashfile, a lookup that failed on the walker.
	 */
	uint64_t	describe_ns;
	uint64_t	describes;
	/*
	 * Writing file rows (a batch of them, or a resumed file's seq), lock
	 * wait included; the rows written, and the takes of the lock they cost.
	 */
	uint64_t	row_ns;
	uint64_t	rows;
	uint64_t	row_batches;
	uint64_t	handoff_ns;	/* scan_hash_queue() */
	/* The row writes' write-lock share, and every acquisition in the loop. */
	struct dbfile_lock_stats row_lock;
	struct dbfile_lock_stats lock;
};

/*
 * File rows the consumer has decided to write and not written yet (file_scan.c):
 * written up to ROW_BATCH_MAX at a time under one take of the write lock, so
 * the consumer does not queue behind the csum workers once per file, then
 * queued for hashing in the order they came. Consumer thread only.
 *
 * 16 by measurement (cold 250k tiny files, 32 csum workers, 7950X): the
 * consumer's loop 3.4 -> 2.4 s at an unchanged wall; 64 cut it to 1.9 s but
 * cost 4% wall, the workers waiting longer behind the bigger batches. A build
 * may pick another (CPPFLAGS=-DROW_BATCH_MAX=N) to measure.
 */
/* Tuned apart from the csum workers' batch (HASH_BATCH_MAX, scan_hash.c). */
#ifndef ROW_BATCH_MAX
#define ROW_BATCH_MAX	16
#endif

/*
 * A batch whose files hold this many bytes is written at once, however few
 * rows it has: a walk that runs ahead of the consumer never leaves the file
 * queue empty, and on a mostly unchanged tree the batch would otherwise hold
 * the one big changed file until the end of the walk. A file this size takes
 * far longer to hash (0.5 ms at 2 GB/s) than the take of the lock it costs.
 */
#define ROW_BATCH_BYTES	(1024 * 1024)

struct scan_row {
	struct file	f;		/* the row; f.filename is the path, owned */
	bool		renamed;	/* the stored row has another path */
	int64_t		fileid;		/* out: 0 when it was not written */
};

struct scan_row_batch {
	struct scan_row	rows[ROW_BATCH_MAX];
	unsigned int	n;
	uint64_t	bytes;		/* the rows' file sizes, summed */
};

/*
 * One scan's state, owned by the caller: filescan_init() sets it up,
 * filescan_free() releases all but the seen-file set, which the prune after
 * the scan reads (filescan_prune_deleted()) and filescan_release() frees for
 * a run that ends before it. Zero it before filescan_init(); only the
 * functions below touch its fields.
 *
 * Nothing here is locked (.claude/rules/scan-walk.md). The consumer thread
 * owns it all; other threads only read fields that do not change while they
 * run:
 * - the walker threads read the roots' filter fields (admit), `lock` (set
 *   while seeding; its device cache has a mutex), `params` (describe), and
 *   `writer` and `batch_lost` (stopped, through filescan_batch_lost()), and
 *   use `lookups` (scan_lookup.h: atomics, and a mutex for the gate); each
 *   has its own hashfile connection and subvolume-id cache there;
 * - the csum workers use `writer`, whose own write lock serializes them,
 *   `layout`, which has its own mutex, `hash` (its queue has a mutex, the
 *   rest is fixed by scan_hash_start()) and `lock` (is_btrfs).
 * `writer` and the filter are set by filescan_init(), and the lock by the
 * seeding, before any of those threads exists. filescan_free() closes the writer and sets `batch_lost`
 * only after scan_walk_finish() has joined the walkers (filescan_walk_run())
 * and scan_hash_drain() the csum workers.
 */
struct filescan {
	/* The scan's slice of the frozen configuration; never written again. */
	struct filescan_params	params;
	/*
	 * The scan's batched writer (dbfile_scan.h): every hashfile write of the
	 * scan is one scanw_unit() on it. Opened in filescan_init() and closed
	 * in filescan_free(), while no worker is running.
	 */
	struct scan_writer	*writer;
	/* Whether the closed writer lost its batch; outlives the writer. */
	bool			batch_lost;
	/* The writer's commits and checkpoints (DUPEREMOVE_SCAN_STATS). */
	struct scanw_stats	writer_stats;	/* dbfile_scan.h */

	/*
	 * The consumer's own read transaction (the files no walker described),
	 * and when the last listing flush let it and the walkers' go: one is due
	 * every COMMIT_INTERVAL_SEC (scan_read_flush()).
	 */
	struct dbhandle		*read_db;	/* listing handle whose reads we batch */
	bool			read_open;
	double			flush_start;
	/* The walkers' lookups and their read snapshots (scan_lookup.h). */
	struct scan_lookups	lookups;

	/*
	 * Generations: the stored dedupe watermark, the generation the next file
	 * gets, and how many files it already holds (scan_next_seq()).
	 */
	unsigned int		watermark;
	unsigned int		seq;
	unsigned int		counter;

	/* File rows not written yet; consumer thread only. */
	struct scan_row_batch	rows;

	/* The skip counters and ETA calibration; outlive the scan. */
	struct scan_stats	stats;		/* scan_stats.h */
	/* Per-device btrfs subvolume ids and read-only answers. */
	struct subvol_cache	subvols;	/* subvol_cache.h */
	/* The one filesystem the scan covers; outlives the scan. */
	struct fs_lock		lock;		/* fs_lock.h */
	struct scan_rootset	roots;		/* scan_roots.h */
	/* The directory walk: walker threads and their queues. */
	struct scan_walk	walk;		/* scan_walk.h */
	struct scan_seen	seen;		/* scan_seen.h */
	/* The csum workers' donor table (#206); its counters outlive the scan. */
	struct layout_copy	layout;		/* layout_copy.h */
	/* The csum work queue and workers; its counters outlive the scan. */
	struct scan_hash	hash;		/* scan_hash.h */
	/* Consumer thread only; outlives the scan. */
	struct scan_consumer_stats consumer;
};

/*
 * Set up a scan with `p` (copied): the writer, the exclude set, the hashing
 * workers. `dedupe_seq` is the hashfile's dedupe watermark: generations at or
 * below it are deduped, and the scan stamps new files with the generation
 * after it.
 */
void filescan_init(struct filescan *fs, const struct filescan_params *p,
		   unsigned int dedupe_seq);
void filescan_free(struct filescan *fs);

/* Free what filescan_free() left for the prune. Safe to call twice. */
void filescan_release(struct filescan *fs);

/*
 * Seed the walk with a root the user named. Returns nonzero on fatal errors
 * only.
 */
int scan_file(struct filescan *fs, char *name, struct dbhandle *db);

/*
 * Parallel directory walk. Bracket the scan_file() seeding calls with
 * filescan_walk_begin()/filescan_walk_run(): begin sets up the walk queues,
 * scan_file() seeds each root, and run() spawns the walker pool and consumes
 * every file found on the calling thread.
 */
void filescan_walk_begin(struct filescan *fs);
int filescan_walk_run(struct filescan *fs, struct dbhandle *db);

/*
 * Remove hashfile rows for files deleted from disk since the last scan. Uses
 * the walk's seen-set (built during filescan_walk_run) to skip re-stat()ing
 * files it already confirmed, so call this after filescan_free(). Returns the
 * number of rows pruned, or -1 on error. Frees the seen-set.
 */
struct prune_report;
int64_t filescan_prune_deleted(struct filescan *fs, struct dbhandle *db,
			       struct prune_report *report);

/*
 * True once a failed hashfile write has cost the scan its open batch (#274).
 * The scan stops, and the run must fail: the next run rehashes those files.
 */
bool filescan_batch_lost(const struct filescan *fs);

/* The scan's counters, read after the scan (scan_stats.h). */
const struct scan_stats *filescan_stats(const struct filescan *fs);

/* Where the consumer's time went, read after the scan. */
const struct scan_consumer_stats *
filescan_consumer_stats(const struct filescan *fs);

/* The walkers' hashfile lookups and the listing flushes, after the scan. */
const struct scan_lookup_stats *
filescan_lookup_stats(const struct filescan *fs);

/* The scan's filesystem lock, read after the scan (fs_lock.h). */
const struct fs_lock *filescan_fs_lock(const struct filescan *fs);

/* Files whose hashes were copied from a same-layout file, after the scan. */
struct layout_copy_stats filescan_layout_copied(const struct filescan *fs);

/* The csum queue's worker count and counters (scan_hash_get_workq_stats()),
 * after the scan. */
void filescan_get_workq_stats(const struct filescan *fs, unsigned int *workers,
			      uint64_t *pops, uint64_t *empty_waits);

/*
 * The scan writer's commits and checkpoints and the csum workers' phases, with
 * the csum pool's wall time (DUPEREMOVE_SCAN_STATS), after the scan.
 */
const struct scanw_stats *filescan_writer_stats(const struct filescan *fs);
void filescan_get_csum_phases(const struct filescan *fs,
			      struct csum_phases *out, uint64_t *wall_ns);

/* How the csum workers wrote their finished files, after the scan. */
void filescan_get_csum_batches(const struct filescan *fs,
			       struct hash_batch_stats *out);

/* How many walker threads the scan ran, after the scan. */
unsigned int filescan_walk_threads(const struct filescan *fs);

#endif	/* __FILE_SCAN_H__ */
