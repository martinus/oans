#ifndef	__SCAN_HASH_H__
#define	__SCAN_HASH_H__

/*
 * The scan's hashing side: the size-bucketed work queue, the csum worker
 * threads, and per file the driver around the hashing core (hash_core.c) -
 * open, fiemap, resume from a checkpoint or copy a layout, hash, checkpoint,
 * store.
 *
 * The listing consumer (file_scan.c) decides what to hash and queues it with
 * scan_hash_queue(); everything a worker writes goes through the scan's
 * batched writer, handed over in scan_hash_start(); a worker writes several
 * small files' final units under one take of its lock (struct done_batch).
 * Nothing here calls back into file_scan.c: what the workers need from it is
 * in scan_hash_cfg. The queue, the workers and their settings are a struct
 * scan_hash the scan owns (struct filescan's `hash`).
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <glib.h>

#include "hash_core.h"

struct dbhandle;
struct file;
struct layout_copy;
struct scan_stats;
struct scan_writer;

/*
 * Where an earlier, interrupted run got to, and the running checksums as they
 * stood there (#159). All zero for the normal case of hashing a file from the
 * beginning: `csum` NULL means "there is nothing to resume".
 *
 * The checksums are restored on the listing thread, so a state this binary
 * cannot read is spotted while the decision to rescan from scratch is still
 * cheap to make. `ext_csum` is the digest of the extent that was mid-flight,
 * with ext_loff/ext_len naming it so the worker can confirm the layout has not
 * been rewritten since; NULL when the offset fell on an extent boundary.
 */
struct scan_resume {
	uint64_t off;
	struct running_checksum *csum;
	struct running_checksum *ext_csum;
	uint64_t ext_loff;
	uint64_t ext_len;
	bool v1;		/* saved by a binary that hashed holes into extents */
};

/* Release checksums nothing has taken ownership of yet. */
void scan_resume_drop(struct scan_resume *resume);

struct file_to_scan {
	char *path;
	int64_t fileid;
	size_t filesize;
	uint64_t mtime;		/* stamped into any checkpoint this file writes */

	/*
	 * A new file with no row yet (scan_hash_queue_new()): its final unit
	 * inserts the row as `fileid`, with these and its digest (#401).
	 */
	bool insert_row;
	unsigned int dedupe_seq;
	uint64_t ino;
	uint64_t subvol;

	/*
	 * NULL for the ordinary case of hashing from the start, which is every
	 * file in almost every run - hence a pointer rather than the struct
	 * inline. A scan queues one of these per listed file and the walk runs
	 * far ahead of the hashing, so this is 32 bytes per *listed* file of
	 * resident memory, ~17 MB on a half-million-file tree.
	 *
	 * Owned by whoever holds this file_to_scan, until the worker adopts the
	 * checksums into its scan context.
	 */
	struct scan_resume *resume;

	/*
	 * Used to record the current file position in the scan queue,
	 * to print the progress bar
	 */
	unsigned long long file_position;

	/* Intrusive FIFO link, owned by the scan work queue (scan_hash.c). */
	struct file_to_scan *next;
};

/* What the workers need, for the whole scan. */
struct scan_hash_cfg {
	struct scan_writer	*writer;	/* the scan's batched writer */
	struct layout_copy	*layout;	/* the scan's donor table (#206) */
	struct scan_stats	*stats;		/* the scan's skip counters */
	unsigned int		nworkers;	/* hash_threads; at least 1 runs */
	/* DUPEREMOVE_SCAN_STATS: time the workers' phases (csum_phases). */
	bool			time_phases;
	/*
	 * blocksize, block_hashes, skip_zeroes, extent_hashes. The test
	 * hooks' block_batch_max and old_hole_digests are scan_hash_start()'s.
	 */
	struct hash_params	hash;
	/* A hashfile outlives the run, so checkpoints are worth taking (#159). */
	bool			checkpoints;
	/* Dedupe follows: leave each hashed file in the page cache for it. */
	bool			keep_cached;
	/*
	 * Whether an open file is in a read-only btrfs subvolume (#197), asked
	 * with readonly_subvol_ctx and the st_dev of the open's own fstat.
	 */
	bool			(*readonly_subvol)(const void *ctx, int fd,
						   dev_t dev);
	const void		*readonly_subvol_ctx;
};

/* Bucket 0 plus one per power of two; fits the u64 occupancy mask. */
#define SCAN_NBUCKETS 64

/*
 * The csum work queue: size-bucketed FIFOs, largest bucket first (scan_hash.c).
 * Pushed by the single consumer, popped by the workers, all under `lock`.
 */
struct scan_workq {
	GMutex lock;
	GCond cond;			/* signalled on push, broadcast on drain */
	/*
	 * Workers waiting on cond: a push signals only when one is, after
	 * unlocking, so the consumer pays no wake-up per file on a busy pool.
	 */
	unsigned int waiters;
	struct file_to_scan *head[SCAN_NBUCKETS];	/* per-bucket FIFO */
	struct file_to_scan *tail[SCAN_NBUCKETS];
	uint64_t occupied;		/* bit b set iff bucket b is non-empty */
	GThread **workers;
	unsigned int nworkers;
	bool draining;			/* no more pushes; drain, then workers exit */
	/*
	 * Diagnostic counters (DUPEREMOVE_SCAN_STATS). pops counts every file
	 * a worker dequeued; empty_waits counts the pops that found the queue
	 * empty and had to wait for the single __scan_file() consumer to feed
	 * them (a worker holding finished files writes them if none comes within
	 * its wait, and that pop still counts once). A high
	 * empty_waits:pops ratio means the workers are starved by the serial
	 * producer; a low one means they are kept busy and any stalls are
	 * elsewhere (e.g. the write lock).
	 */
	_Atomic uint64_t pops;
	_Atomic uint64_t empty_waits;
	unsigned int started;		/* workers started; kept after the drain */
};

/*
 * Where the csum workers' time went (DUPEREMOVE_SCAN_STATS), summed over the
 * workers. Each worker times its own phases and adds them in when it exits.
 * The phases are disjoint; whatever a worker spent outside them (closing the
 * file, the layout copy's lookup, progress bookkeeping) is the rest of its
 * life_ns. Without DUPEREMOVE_SCAN_STATS no worker reads a clock.
 */
enum csum_phase {
	CSUM_QUEUE,	/* waiting for a file to hash */
	CSUM_OPEN,	/* open_listed_file(), its fstat included */
	CSUM_FIEMAP,	/* do_fiemap() */
	CSUM_READ,	/* pread() and posix_fadvise() */
	CSUM_HASH,	/* the hashing core, less its reads and writes */
	CSUM_LOCK_WAIT,	/* blocked on the write lock */
	CSUM_HOLD,	/* holding it: the worker's units */
	CSUM_PHASES
};

struct csum_phases {
	uint64_t	ns[CSUM_PHASES];
	uint64_t	life_ns;	/* the workers' lives, start to exit */
};

/*
 * Why a csum worker wrote the finished files it held (scan_hash.c's batch):
 * DUPEREMOVE_SCAN_STATS counts each write of a non-empty batch by its reason.
 * The flush points: .claude/rules/scan-walk.md.
 */
enum hash_flush {
	HASH_FLUSH_FULL,	/* count or bytes */
	HASH_FLUSH_ALONE,	/* around a lone file */
	HASH_FLUSH_WAIT,	/* no work in time */
	HASH_FLUSH_END,		/* stop or exit */
	HASH_FLUSHES
};

struct hash_batch_stats {
	uint64_t	files;			/* finished files written */
	uint64_t	flushes[HASH_FLUSHES];	/* takes of the write lock */
};

/*
 * One scan's hashing side, owned by the scan (struct filescan's `hash`) and
 * set up by scan_hash_start(). Only the functions below touch the fields.
 * Everything but the queue and the counters is written before any worker
 * starts and only read after.
 */
struct scan_hash {
	struct scan_hash_cfg	cfg;	/* with the test hooks' hash params */
	struct scan_workq	q;
	/* Bytes of one file hashed between checkpoints (#159). */
	uint64_t		checkpoint_interval;
	/* Test hooks: DUPEREMOVE_CHECKPOINT_STOP and _PAUSE (scan_hash.c). */
	unsigned int		checkpoint_stop_after;
	unsigned int		checkpoint_pause_at;
	/*
	 * How long a worker that holds finished files waits on an empty queue
	 * for more work before it writes them (HASH_BATCH_WAIT_US; 0 writes at
	 * once). A unit test's seam, not a knob.
	 */
	gint64			batch_wait_us;
	/* Set once the consumer is done listing. */
	atomic_bool		walk_listed;
	/* The last file's place in the queue; consumer thread only. */
	uint64_t		position;
	/*
	 * DUPEREMOVE_SCAN_STATS: the workers' phases, added under q.lock as
	 * each exits, and the pool's wall time from scan_hash_start() to the
	 * end of scan_hash_drain().
	 */
	struct csum_phases	phases;
	uint64_t		start_ns;
	uint64_t		wall_ns;
	/* The workers' batches, added under q.lock as each exits. */
	struct hash_batch_stats	batches;
};

/*
 * Read the hashing hooks and start cfg->nworkers csum workers on an empty
 * queue. Once, before the first scan_hash_queue() or scan_hash_resume().
 */
void scan_hash_start(struct scan_hash *sh, const struct scan_hash_cfg *cfg);

/*
 * Signal end-of-input and wait for every queued file to finish hashing. The
 * counters stay readable.
 */
void scan_hash_drain(struct scan_hash *sh);

/*
 * Take up hashing a file where an interrupted run left off (#159): true with
 * `resume` filled when there is a checkpoint that describes the file as it is
 * now (`size`, `mtime`) and this binary can read. Otherwise the checkpoint is
 * dropped and the file is hashed from the start. Listing thread only.
 */
bool scan_hash_resume(struct scan_hash *sh, struct dbhandle *db,
		      int64_t fileid, uint64_t size, uint64_t mtime,
		      const char *name, struct scan_resume *resume);

/*
 * Hand a file to the hashing pool. Takes over `resume` (zeroed for the ordinary
 * case of hashing from the start); the worker frees the request when done.
 * Listing thread only.
 */
void scan_hash_queue(struct scan_hash *sh, const char *path, int64_t fileid,
		     uint64_t filesize, uint64_t mtime,
		     struct scan_resume *resume);

/*
 * Whether a new file of @size bytes can have its row inserted by its worker,
 * with its digest, in the final unit (scan_hash_queue_new()): nothing of it is
 * written before that unit. Not a file that goes alone (it may checkpoint), nor
 * one whose block hashes flush mid-file (#161), nor a layout-copy candidate
 * (#206): each of those writes rows that need the file's row first.
 */
bool scan_hash_inserts_row(const struct scan_hash *sh, uint64_t size);

/*
 * Hand a new file to the hashing pool with what its row needs: `row` (its
 * id, path, inode, subvolume, size, mtime and generation; copied). Its worker
 * inserts the row with the digest, in one unit (#401), so the listing writes
 * none. Only for a file scan_hash_inserts_row() takes. Listing thread only.
 */
void scan_hash_queue_new(struct scan_hash *sh, const struct file *row);

/* The listing is over: DUPEREMOVE_CHECKPOINT_PAUSE may stop the run now. */
void scan_hash_listing_done(struct scan_hash *sh);

/*
 * Diagnostic csum-queue counters (DUPEREMOVE_SCAN_STATS): the workers started,
 * files dequeued by them and how many of those dequeues had to block on an
 * empty queue (workers starved by the single-threaded producer).
 */
void scan_hash_get_workq_stats(const struct scan_hash *sh,
			       unsigned int *workers, uint64_t *pops,
			       uint64_t *empty_waits);

/*
 * The csum workers' phases and the pool's wall time (DUPEREMOVE_SCAN_STATS),
 * after scan_hash_drain().
 */
void scan_hash_get_phases(const struct scan_hash *sh, struct csum_phases *out,
			  uint64_t *wall_ns);

/* How the workers wrote their finished files, after scan_hash_drain(). */
void scan_hash_get_batch_stats(const struct scan_hash *sh,
			       struct hash_batch_stats *out);

#endif	/* __SCAN_HASH_H__ */
