/*
 * scan_hash.c
 *
 * The scan's hashing side: the work queue, the csum workers, checkpoint and
 * resume, and the driver that feeds each file through the hashing core
 * (hash_core.c) and stores what it produces. Moved out of file_scan.c.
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
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <glib.h>

#include "scan_hash.h"
#include "csum.h"
#include "dbfile.h"
#include "dbfile_scan.h"
#include "debug.h"
#include "fiemap.h"
#include "file_flags.h"
#include "hash_core.h"
#include "interrupt.h"
#include "layout_copy.h"
#include "progress.h"
#include "scan_stats.h"
#include "scan_walk.h"
#include "term.h"
#include "test_hooks.h"
#include "util.h"

/* Now, for a worker's phase timers; 0 without DUPEREMOVE_SCAN_STATS. */
static uint64_t phase_now(const struct csum_phases *ph)
{
	return ph ? mono_ns() : 0;
}

/* Add the time since @t0 (from phase_now()) to phase @p. */
static void phase_add(struct csum_phases *ph, enum csum_phase p, uint64_t t0)
{
	if (ph)
		ph->ns[p] += mono_ns() - t0;
}

/* The calling thread's write-lock wait and hold so far, in ns. */
static uint64_t lock_time_mine(void)
{
	struct dbfile_lock_stats l;

	dbfile_get_thread_lock_stats(&l);
	return l.wait_ns + l.held_ns;
}

/*
 * Scan work queue — approximate longest-processing-time-first (LPT) dispatch.
 *
 * Files are queued as the walk discovers them and hashing starts immediately,
 * exactly as before, but a free csum thread always takes work from the largest
 * non-empty size class first. That keeps every thread busy and avoids the
 * failure mode where a huge file happens to be the last thing left and hashes
 * single-threaded while the other threads sit idle.
 *
 * Rather than order files exactly, they are bucketed by size on a log scale:
 * bucket 0 is everything <1 MiB, then one bucket per power of two above that
 * (1 MiB, 2 MiB, 4 MiB, …). Each bucket is an intrusive FIFO (walk order
 * preserved within a class) and a 64-bit occupancy bitmask names the non-empty
 * buckets, so both push and pop are O(1): pop finds the top bucket with a single
 * count-leading-zeros on the mask, never a scan over buckets. A huge file sits
 * alone in a high bucket and is therefore dispatched first; the only slack vs
 * exact LPT is the <2× size spread within one bucket, which does not matter for
 * the idle-tail we are avoiding. On a tree of only small files everything lands
 * in bucket 0 and this degrades to plain FIFO at zero cost.
 */
/*
 * Files smaller than the floor all share bucket 0. Below this size, ordering by
 * size can't help makespan (a sub-floor file hashes in well under a millisecond,
 * so it is never the straggler LPT avoids) and keeping them in one FIFO
 * preserves walk-order read locality. Above the floor: one bucket per power of
 * two. Raise the floor to reorder fewer files; lower it only for a measured
 * reason.
 */
#define SCAN_BUCKET_FLOOR_LOG2 20	/* 1 MiB */

/* Index of the highest set bit; x must be non-zero. */
static inline unsigned highest_set_bit(uint64_t x)
{
	return 63 - __builtin_clzll(x);
}

static inline unsigned scan_bucket(uint64_t size)
{
	if (size < (1ULL << SCAN_BUCKET_FLOOR_LOG2))	/* below the floor -> bucket 0 */
		return 0;
	/* size >= floor here, so highest_set_bit's precondition holds */
	return highest_set_bit(size) - (SCAN_BUCKET_FLOOR_LOG2 - 1); /* floor->1, 2*floor->2, ... */
}

/*
 * A uint64_t size has its top bit at position <= 63, so the largest possible
 * bucket is 63 - (SCAN_BUCKET_FLOOR_LOG2 - 1). It must index the head/tail
 * arrays and fit the u64 occupancy mask; this guards the invariant if the floor
 * or bucket count change.
 */
_Static_assert(63 - (SCAN_BUCKET_FLOOR_LOG2 - 1) < SCAN_NBUCKETS,
	       "largest scan bucket must fit SCAN_NBUCKETS");

/*
 * How much of one file is hashed between checkpoints (#159).
 *
 * A checkpoint costs a commit of the hashes gathered since the last one plus a
 * few hundred bytes of running-checksum state, so it is only worth taking when
 * the work it protects is worth far more than that. At 1 GiB a checkpoint is
 * seconds of reading on any storage oans runs on, and a file small enough never
 * to reach one is a file that was never at risk: rehashing it costs less than
 * the checkpoint would have.
 *
 * The bound this buys is on *lost work*, not on file size - a 1 TiB file
 * interrupted at 900 GiB resumes having lost at most this much.
 */
#define CHECKPOINT_INTERVAL_BYTES	(1ULL << 30)

/*
 * Test hooks, read once on the main thread in scan_hash_start(), before any
 * worker exists - so the workers see constants and need no synchronisation.
 * Unset (the default) is unchanged behaviour.
 *
 * DUPEREMOVE_BLOCK_BATCH lowers the block batch (sh->cfg.hash.block_batch_max) so
 * the flush path is reachable without writing a multi-hundred-GB file.
 *
 * DUPEREMOVE_CHECKPOINT_BYTES lowers the interval so resume is reachable
 * without a multi-gigabyte file. DUPEREMOVE_CHECKPOINT_STOP abandons a file
 * after that many checkpoints, which is what an interrupted run leaves behind -
 * deterministically, where racing a real signal against a read is not.
 *
 * DUPEREMOVE_CHECKPOINT_PAUSE stops the whole process (SIGSTOP) at that many
 * checkpoints into a file, once the walk has ended, and SIGCONT resumes the
 * hashing. It holds a run in the middle of a large file after the listing is
 * done, so a test can look at the hashfile as the run leaves it there (#261).
 *
 * DUPEREMOVE_HASH_AWAIT_FRAME holds each worker, between showing a file as
 * hashing and reading its first byte, until the progress printer has drawn
 * that row (pscan_await_frame(), at most HASH_AWAIT_FRAME_MS). A pty test then
 * sees the row however fast the machine hashes the rest: a resumed file's
 * remainder took less than one redraw on CI, and no frame showed it. A wait
 * that ends without a frame says so on stderr; the test fails on that line,
 * since a printer that stopped waking it would otherwise pass in 10 s. The
 * worker reads it through test_hook() itself: main() set it before any thread.
 *
 * DUPEREMOVE_OLD_HOLE_DIGESTS (sh->cfg.hash.old_digests) hashes holes as
 * binaries before FILE_HOLE_EXTENT_CHECKED did, so a test can leave the rows and
 * checkpoints such a binary leaves.
 */
#define HASH_AWAIT_FRAME_MS	10000

static inline unsigned int checkpoint_stop_after(const struct scan_hash *sh)
{
#if OANS_TEST_HOOKS
	return sh->checkpoint_stop_after;
#else
	(void)sh;
	return 0;	/* a constant, so the code only it reaches is compiled out (#295) */
#endif
}

static inline unsigned int checkpoint_pause_at(const struct scan_hash *sh)
{
#if OANS_TEST_HOOKS
	return sh->checkpoint_pause_at;
#else
	(void)sh;
	return 0;
#endif
}

void scan_resume_drop(struct scan_resume *resume)
{
	if (resume->csum)
		finish_running_checksum(resume->csum, NULL);
	if (resume->ext_csum)
		finish_running_checksum(resume->ext_csum, NULL);
	resume->csum = resume->ext_csum = NULL;
}

struct resume_unit {
	int64_t fileid;
	bool usable;
	uint64_t loff;
	const struct hash_params *params;	/* what this run computes */
};

/*
 * Keep the rows a usable checkpoint covers, or drop it.
 *
 * Of a kind this run does not compute all rows go, and the row's claim to them
 * in the same unit: the run can be interrupted before it gets to the file, and
 * the next one would resume on a claim whose rows are gone.
 */
static int resume_work(struct dbhandle *wdb, void *arg)
{
	struct resume_unit *u = arg;
	int ret = 0;

	if (!u->usable)
		return dbfile_remove_checkpoint(wdb, u->fileid);
	if (!u->params->block_hashes)
		ret = dbfile_remove_block_hashes(wdb, u->fileid);
	if (!ret && !u->params->extent_hashes)
		ret = dbfile_remove_extent_hashes(wdb, u->fileid);
	if (!ret)
		ret = dbfile_remove_hashes_from(wdb, u->fileid, u->loff);
	return ret;
}

/*
 * Take up hashing a file where an interrupted run left off (#159).
 *
 * True only if there is a checkpoint, it describes the file as it is now, and
 * this binary can read both checksum states in it - so the caller gets either a
 * usable resume point or the ordinary "hash it from the start" path, never a
 * half-adopted one.
 *
 * A checkpoint that fails any of that is deleted rather than left to be
 * re-examined: it describes a file that has since changed, or a running
 * checksum from an xxhash this binary is not linked against, and neither will
 * become valid again. A usable one instead drops the hashes at or past its
 * offset, which are about to be recomputed. There should be none - extent rows
 * are only ever written by a checkpoint - but block rows flush on their own
 * batch cadence (#161), so a run killed between two checkpoints can leave
 * blocks beyond the last one.
 *
 * Of a kind this run does not compute it drops all: the file ends without that
 * kind, so its row will not claim the ones from before the offset.
 */
bool scan_hash_resume(struct scan_hash *sh, struct dbhandle *db,
		      int64_t fileid, uint64_t size,
		      uint64_t mtime, const char *name,
		      struct scan_resume *resume)
{
	size_t cap = running_checksum_state_size();
	_cleanup_(freep) void *file_state = malloc(cap);
	_cleanup_(freep) void *ext_state = malloc(cap);
	struct scan_checkpoint cp = { .file_state = file_state,
				      .ext_state = ext_state };
	static const struct scanw_ops ops = { .work = resume_work,
					      .name = "resume" };
	bool usable = false;

	if (!file_state || !ext_state)
		return false;

	if (!dbfile_load_checkpoint(db, fileid, &cp))
		return false;

	if (cp.size == size && cp.mtime == mtime &&
	    cp.loff > 0 && cp.loff < size) {
		resume->csum = running_checksum_restore(cp.file_state, cap);
		if (cp.has_ext_state)
			resume->ext_csum = running_checksum_restore(cp.ext_state,
								    cap);
		/* Both or neither: half a checkpoint is no checkpoint. */
		usable = resume->csum &&
			 (!cp.has_ext_state || resume->ext_csum);
		if (!usable)
			scan_resume_drop(resume);
	}

	/* If this fails, the caller's new row takes the old rows with it. */
	if (scanw_unit(sh->cfg.writer, &ops,
		       &(struct resume_unit){ .fileid = fileid, .usable = usable,
					      .loff = cp.loff,
					      .params = &sh->cfg.hash })) {
		scan_resume_drop(resume);
		return false;
	}

	if (!usable) {
		if (verbose) {
			declare_display_path(disp, name);

			vprintf("Discarding an unusable checkpoint for %s; "
				"hashing it from the start\n", disp);
		}
		return false;
	}

	resume->off = cp.loff;
	resume->ext_loff = cp.ext_loff;
	resume->ext_len = cp.ext_len;
	if (verbose) {
		declare_display_path(disp, name);

		vprintf("Resuming %s at %"PRIu64" of %"PRIu64" bytes\n",
			disp, cp.loff, size);
	}
	return true;
}

/* Where hashing of this file begins: 0 unless an earlier run got partway. */
static uint64_t file_resume_off(const struct file_to_scan *file)
{
	return file->resume ? file->resume->off : 0;
}

/*
 * Queue a file for hashing. Called only from the single __scan_file() consumer.
 * O(1): append to the tail of its size bucket and mark the bucket occupied.
 */
static void scan_workq_push(struct scan_workq *q, struct file_to_scan *file)
{
	/* Bucket on the work left, not the file's size: a 53 GiB image resumed
	 * with 1 GiB to go is a small job, and sorting it as a huge one is
	 * exactly the straggler the largest-first order exists to avoid. */
	unsigned b = scan_bucket(file->filesize - file_resume_off(file));
	bool wake;

	file->next = NULL;
	g_mutex_lock(&q->lock);
	if (q->occupied & (1ULL << b))
		q->tail[b]->next = file;
	else
		q->head[b] = file;
	q->tail[b] = file;
	q->occupied |= (1ULL << b);
	wake = q->waiters != 0;
	g_mutex_unlock(&q->lock);
	if (wake)
		g_cond_signal(&q->cond);
}

/* workq_pop()'s @wait_us: wait without a limit. */
#define WORKQ_FOREVER	((gint64)-1)

/*
 * Pop from the largest non-empty bucket into *out, NULL once drained. O(1).
 * On an empty queue wait for work or the drain, with @slot showing the wait,
 * but no longer than @wait_us: false then, nothing popped.
 * @starved: an earlier pop of the caller's found the queue empty, so this one
 * counts as starved whether it waits or not.
 */
static bool workq_pop(struct scan_workq *q, struct pscan_thread *slot,
		      gint64 wait_us, bool starved, struct file_to_scan **out)
{
	struct file_to_scan *file;
	gint64 until;
	unsigned b;

	g_mutex_lock(&q->lock);
	if (q->occupied == 0 && !q->draining) {
		starved = true;		/* no work, blocking on the producer */
		until = pscan_slot_waiting(slot, true) + wait_us;
		q->waiters++;
		while (q->occupied == 0 && !q->draining) {
			if (wait_us == WORKQ_FOREVER)
				g_cond_wait(&q->cond, &q->lock);
			else if (!g_cond_wait_until(&q->cond, &q->lock, until))
				break;	/* past the deadline */
		}
		q->waiters--;
		pscan_slot_waiting(slot, false);
		if (q->occupied == 0 && !q->draining) {
			g_mutex_unlock(&q->lock);
			return false;
		}
	}
	if (q->occupied == 0) {
		g_mutex_unlock(&q->lock);
		*out = NULL;		/* draining and empty: worker exits */
		return true;
	}
	b = highest_set_bit(q->occupied);	/* biggest non-empty bucket */
	file = q->head[b];
	q->head[b] = file->next;
	if (!q->head[b]) {
		q->tail[b] = NULL;
		q->occupied &= ~(1ULL << b);
	}
	g_mutex_unlock(&q->lock);

	atomic_fetch_add_explicit(&q->pops, 1, memory_order_relaxed);
	if (starved)
		atomic_fetch_add_explicit(&q->empty_waits, 1,
					  memory_order_relaxed);
	*out = file;
	return true;
}

/* No more pushes: wake every waiting worker, to empty the queue and exit. */
static void workq_drain(struct scan_workq *q)
{
	g_mutex_lock(&q->lock);
	q->draining = true;
	g_cond_broadcast(&q->cond);
	g_mutex_unlock(&q->lock);
}

void scan_hash_queue(struct scan_hash *sh, const char *path, int64_t fileid,
		     uint64_t filesize, uint64_t mtime,
		     struct scan_resume *resume)
{
	struct file_to_scan *file = malloc(sizeof(*file));

	abort_on(!file);
	file->path = strdup(path);
	abort_on(!file->path);
	file->fileid = fileid;
	file->filesize = filesize;
	file->mtime = mtime;
	if (resume->csum) {
		file->resume = malloc(sizeof(*file->resume));
		abort_on(!file->resume);
		*file->resume = *resume;
		resume->csum = resume->ext_csum = NULL;	/* the request owns them */
	} else {
		file->resume = NULL;
	}
	file->file_position = ++sh->position;
	file->next = NULL;

	/* Only the bytes still to be read are this run's work. */
	pscan_set_progress(1, filesize - file_resume_off(file));
	scan_workq_push(&sh->q, file);
}

/*
 * Per-worker streaming read buffer (each scan worker owns one, reused across
 * files): READ_BUF_LEN, see hash_core.h.
 */
static int prepare_buffer(struct hash_buffer *buffer)
{
	if (!buffer)
		goto err;

	memset(buffer, 0, sizeof(struct hash_buffer));
	buffer->buf = calloc(1, READ_BUF_LEN);

	if (!(buffer->buf))
		goto err;

	buffer->size = READ_BUF_LEN;
	return 0;

err:
	eprintf("prepare_buffer failed\n");
	return 1;
}

/*
 * One file on a csum worker: what the hashing core's sink and source need.
 */
struct hash_job {
	struct scan_hash *sh;
	struct file_to_scan *file;
	struct pscan_thread *tprogress;
	struct csum_phases *ph;		/* NULL without DUPEREMOVE_SCAN_STATS */
	int fd;
	/*
	 * Non-zero exactly while a checkpoint row exists for this file, so it
	 * also says whether one has to be retired when the digest lands.
	 */
	uint64_t last_checkpoint;
	unsigned int checkpoints;
	/*
	 * Nothing to resume from without a hashfile - the database dies with
	 * the process - so don't pay for checkpoints there.
	 */
	bool checkpoints_enabled;
};

static ssize_t job_read(void *arg, void *buf, size_t len, uint64_t off)
{
	struct hash_job *job = arg;
	uint64_t t0 = phase_now(job->ph);
	ssize_t ret = pread(job->fd, buf, len, off);

	phase_add(job->ph, CSUM_READ, t0);
	return ret;
}

struct block_batch_unit {
	int64_t fileid;
	const struct block_csum *blocks;
	unsigned int n;
};

static int block_batch_work(struct dbhandle *wdb, void *arg)
{
	struct block_batch_unit *u = arg;

	return dbfile_store_block_hashes(wdb, u->fileid, u->n, u->blocks);
}

/*
 * Write a full batch of block digests to the hashfile, mid-file (#161).
 *
 * Takes the write lock itself: unlike the end-of-file store this runs in the
 * middle of the read+hash loop, with no lock held. Uses the same batched-writer
 * bracket as everything else on the scan path, so the rows join the current
 * transaction rather than forcing a commit of their own.
 */
static int job_blocks(void *arg, const struct block_csum *blocks,
		      unsigned int n)
{
	static const struct scanw_ops ops = { .work = block_batch_work,
					      .name = "block-batch" };
	struct hash_job *job = arg;

	return scanw_unit(job->sh->cfg.writer, &ops,
			  &(struct block_batch_unit){ job->file->fileid,
						      blocks, n });
}

static void job_progress(void *arg, uint64_t bytes)
{
	struct hash_job *job = arg;

	job->tprogress->file_scanned_bytes += bytes;
	job->tprogress->total_scanned_bytes += bytes;
}

struct checkpoint_unit {
	/* Staged, and still so after the unit stored them: whether they are in
	 * the hashfile is known only once the unit is kept, and one that fails
	 * after this rolls them back (write_checkpoint()). */
	struct hash_rows *rows;
	int64_t fileid;
	unsigned int flags;	/* hash_core_row_flags() */
	const struct scan_checkpoint *cp;
};

static int checkpoint_work(struct dbhandle *wdb, void *arg)
{
	struct checkpoint_unit *u = arg;
	int ret;

	ret = dbfile_store_extent_hashes(wdb, u->fileid, u->rows->extents_index,
					 u->rows->extents);
	if (!ret)
		ret = dbfile_store_block_hashes(wdb, u->fileid,
						u->rows->blocks_index,
						u->rows->blocks);
	if (!ret)
		ret = dbfile_store_checkpoint(wdb, u->fileid, u->cp);
	/*
	 * A run that needs a kind this one leaves out must not carry on from
	 * here. Set, not added: a run that resumed one computing more did not
	 * keep that up. No other flag means anything before the digest.
	 */
	if (!ret)
		ret = dbfile_set_file_flags(wdb, u->fileid, u->flags);
	return ret;
}

/*
 * Record how far this file has been hashed, so an interrupted run resumes here
 * rather than at byte zero (#159).
 *
 * Everything the resume needs lands in one transaction: the hashes for the
 * region just covered, and the checkpoint that claims that region is done. That
 * is what makes a kill at any instant safe - the two can never be committed
 * apart, so a resumed scan can neither skip a region nor hash one twice. If it
 * fails, the hashes stay staged for the next write: the scan goes on, and rows
 * dropped here would be missing from a file marked as hashed.
 *
 * Committed rather than left to the batched writer's ten-second cadence: a
 * checkpoint that is still in an open transaction protects nothing, and the
 * point of the exercise is to survive the process dying.
 */
static int write_checkpoint(struct scan_writer *w, struct hash_core *hc,
			    int64_t fileid, uint64_t mtime)
{
	static const struct scanw_ops ops = { .work = checkpoint_work,
					      .commit = true,
					      .name = "hash-checkpoint" };
	int ret;
	size_t len = running_checksum_state_size();
	_cleanup_(freep) void *file_state = malloc(len);
	_cleanup_(freep) void *ext_state = malloc(len);
	struct hash_extent_state ext;
	struct scan_checkpoint cp = {
		.loff		= hc->off,
		.size		= hc->filesize,
		.mtime		= mtime,
		.file_state	= file_state,
		.ext_state	= ext_state,
	};

	if (!file_state || !ext_state)
		return -ENOMEM;

	/*
	 * An extent digest in progress covers bytes the file digest has already
	 * consumed, so it has to be carried too - otherwise resuming would have
	 * to re-read back to the start of the extent, which on a file laid out
	 * as one extent is the whole file. The core records which extent it
	 * belongs to so the resume can tell the layout has not moved under it.
	 */
	ret = hash_core_save(hc, file_state, ext_state, len, &ext);
	if (ret)
		return ret;
	cp.ext_loff = ext.loff;
	cp.ext_len = ext.len;
	cp.has_ext_state = ext.saved;

	ret = scanw_unit(w, &ops,
			 &(struct checkpoint_unit){ &hc->rows, fileid,
					hash_core_row_flags(&hc->p, hc->fiemap,
							    hc->filesize),
					&cp });
	if (ret)
		return ret;
	hc->rows.extents_index = 0;
	hash_rows_blocks_stored(&hc->rows);
	return 0;
}

/*
 * After each pass short of EOF (hash_sink.pass): stop on an interrupt, and
 * checkpoint every checkpoint_interval bytes.
 */
static int job_pass(void *arg, struct hash_core *hc)
{
	struct hash_job *job = arg;
	struct scan_hash *sh = job->sh;
	struct scan_writer *w = sh->cfg.writer;
	struct file_to_scan *file = job->file;
	int ret;

	/*
	 * Interrupted mid-file. A 1 TiB file must not hold the shutdown
	 * for hours, so give up here - but check-point first, off the
	 * usual interval, or everything since the last one is re-read
	 * next run. That checkpoint force-commits the shared batch, so
	 * it also makes every other file in it durable (#159, #201).
	 *
	 * Every pass, not only at the interval (#281): it sat below
	 * the interval test, so a worker noticed Ctrl-C once per GiB,
	 * and never without a hashfile, and this checkpoint could not
	 * fire at all. A lost batch (#274) stops the file too.
	 *
	 * The test hook first: with DUPEREMOVE_INTERRUPT_HOLD it waits here
	 * until another file's tick has raised the signal (interrupt.h).
	 */
	interrupt_test_hold();
	if (interrupted() || scanw_batch_lost(w)) {
		if (job->checkpoints_enabled && hc->off > job->last_checkpoint &&
		    !scanw_batch_lost(w))
			write_checkpoint(w, hc, file->fileid, file->mtime);
		return 1;
	}

	/*
	 * Far enough in to be worth protecting. Any offset here can be
	 * described: hc->off is exactly what the file checksum has
	 * consumed, extents completed before it are staged and ready to
	 * store, and one still in flight rides along in the checkpoint.
	 */
	if (!job->checkpoints_enabled ||
	    hc->off - job->last_checkpoint < sh->checkpoint_interval)
		return 0;

	ret = write_checkpoint(w, hc, file->fileid, file->mtime);
	if (ret) {
		declare_display_path(disp, file->path);

		eprintf("%s: could not checkpoint at %"PRIu64" bytes; "
			"an interrupted run will rehash it from the "
			"start.\n", disp,
			(uint64_t)hc->off);
		job->checkpoints_enabled = false;
		return 0;
	}
	job->last_checkpoint = hc->off;
	job->checkpoints++;

	/* Test hook: hold the run here, mid-file, for a test to look. */
	if (checkpoint_pause_at(sh) &&
	    job->checkpoints == checkpoint_pause_at(sh)) {
		while (!atomic_load(&sh->walk_listed))
			g_usleep(1000);
		raise(SIGSTOP);
	}

	/* Test hook: stand in for the kill this exists to survive. */
	if (checkpoint_stop_after(sh) &&
	    job->checkpoints == checkpoint_stop_after(sh)) {
		declare_display_path(disp, file->path);

		vprintf("%s: stopping after %u checkpoints at %"PRIu64
			" bytes (DUPEREMOVE_CHECKPOINT_STOP)\n",
			disp, job->checkpoints,
			(uint64_t)hc->off);
		return 1;
	}
	return 0;
}

/*
 * Release a queued file - path included, so this is the whole request and a
 * caller that only wants to throw one away needs nothing else. Its resume
 * checksums are dropped too: they belong to the file_to_scan until
 * adopt_resume() hands them to the hashing core, and every early return before
 * that point comes through here.
 */
static void free_file_to_scan(struct file_to_scan **filep)
{
	struct file_to_scan *file = *filep;

	if (!file)
		return;
	if (file->resume) {
		scan_resume_drop(file->resume);
		free(file->resume);
	}
	free(file->path);
	free(file);
}

/*
 * Adopt what an interrupted run left behind, now that the fiemap is in hand.
 *
 * The carried extent digest covers part of one specific extent, so it means
 * nothing if that extent has been rewritten - and mtime and size, what normally
 * stands for "unchanged", need not move when a file is defragmented or deduped
 * by something else. So the one record the resume depends on is checked
 * directly, and if it moved the whole checkpoint is describing a layout that no
 * longer exists (#159).
 *
 * Nothing is taken over until that check passes, so declining costs no unwind:
 * the core is still the from-scratch one. Everything stored for the file
 * goes, though, including the checkpoint itself.
 */
static int decline_resume_work(struct dbhandle *wdb, void *arg)
{
	int64_t fileid = *(int64_t *)arg;

	dbfile_remove_hashes(wdb, fileid);
	dbfile_remove_checkpoint(wdb, fileid);
	return 0;
}

static bool decline_resume(struct scan_writer *w, struct hash_core *hc,
			   struct file_to_scan *file,
			   struct pscan_thread *tprogress, const char *why)
{
	static const struct scanw_ops ops = { .work = decline_resume_work,
					      .name = "decline-resume" };
	struct scan_resume *r = file->resume;

	if (verbose) {
		declare_display_path(disp, file->path);

		vprintf("%s: %s at %"PRIu64" bytes; hashing from the start\n",
			disp, why, r->off);
	}
	scan_resume_drop(r);
	hc->extent_cursor = 0;

	/* The skipped bytes are back on the bill, here and in the run-wide
	 * total __scan_file() sized without them. The row's path and size are
	 * already right. */
	tprogress->file_scanned_bytes = 0;
	pscan_set_progress(0, r->off);
	r->off = 0;

	scanw_unit(w, &ops, &file->fileid);
	return false;
}

static bool adopt_resume(struct scan_writer *w, struct hash_core *hc,
			 struct file_to_scan *file,
			 struct pscan_thread *tprogress)
{
	struct scan_resume *r = file->resume;
	struct fiemap_extent *e = get_extent(hc->fiemap, r->off,
					     &hc->extent_cursor);

	if (r->ext_csum) {
		if (!e || e->fe_logical != r->ext_loff ||
		    e->fe_length != r->ext_len)
			return decline_resume(w, hc, file, tprogress,
				"extent layout changed since the checkpoint");
		/*
		 * An extent digest in progress has hashed part of its extent,
		 * so the offset lies inside it. One that has not reached the
		 * extent yet was started in the hole before it by an older
		 * binary, and holds that hole's zeroes.
		 */
		if (e->fe_logical >= r->off)
			return decline_resume(w, hc, file, tprogress,
				"the checkpoint's extent state covers a hole");
	} else if (hc->p.extent_hashes && e &&
		   e->fe_logical < r->off &&
		   !(e->fe_flags & FIEMAP_SKIP_FLAGS)) {
		/*
		 * No extent digest in progress, yet the offset is inside a data
		 * extent: an only_whole_files run wrote this checkpoint, and it
		 * kept no extent state (#281). Resumed, the extent's digest
		 * would cover only the part from here on - wrong for good, and
		 * silently, since a digest cannot be checked.
		 */
		return decline_resume(w, hc, file, tprogress,
			"the checkpoint carries no extent state");
	}

	/* hash_core_resume() frees the checksums. */
	hash_core_resume(hc, r->csum, r->ext_csum, r->off);
	r->csum = r->ext_csum = NULL;
	return true;
}

/*
 * A file's final write: its digest and every hash still staged, or the copy of
 * those of a file on the same extents (#206). It waits in its worker's batch
 * (struct done_batch) until that is written, so it owns what it writes.
 */
struct file_done_unit {
	struct scan_writer *writer;	/* for its fault point */
	struct pscan_thread *tprogress;	/* NULL: none to show "commit" on */
	struct hash_rows rows;		/* taken over from the hashing core */
	int64_t fileid;
	unsigned char digest[DIGEST_LEN];
	unsigned int flags;
	unsigned int nr_extents;
	bool inlined;
	bool retire_checkpoint;
	bool kept;			/* out: the work wrote all of it */

	/*
	 * A copy: the file to take the hashes from, else 0. The map to check it
	 * by and the request, with which the worker hashes the file if the
	 * check fails, are the unit's. No rows, digest or key then.
	 */
	int64_t donor;
	struct fiemap *fiemap;
	struct file_to_scan *file;

	/* For after the write. */
	unsigned char layout_key[DIGEST_LEN];
	bool has_layout_key;
	uint64_t size;			/* the file's */
	uint64_t bytes_read;		/* by this run: the ETA calibration's */
	uint64_t overhead_ns;		/* setup and finish, so far */
	uint64_t hash_ns;		/* the read+hash loop */
};

/*
 * Declines a copy whose donor's rows are not, or no longer, those of the file's
 * extents. Asked on the writer's connection and in its open batch, so a donor
 * hashed seconds ago is seen, and under the lock the copy is made under.
 */
static int file_done_locked(struct dbhandle *wdb, void *arg)
{
	struct file_done_unit *u = arg;

	if (u->tprogress)
		u->tprogress->status = thread_committing;
	return u->donor && dbfile_layout_matches(wdb, u->donor, u->fiemap) <= 0;
}

static int file_done_work(struct dbhandle *wdb, void *arg)
{
	struct file_done_unit *u = arg;
	int64_t fileid = u->fileid;
	int ret;

	if (u->donor) {
		ret = dbfile_copy_scanned_file(wdb, fileid, u->donor, u->flags);
		if (!ret)
			ret = scanw_fault_point(u->writer);
		u->kept = !ret;
		return ret;
	}

	/*
	 * Do not store the blocks if the file is inlined.
	 *
	 * An inlined extent is at most a page, so such a file can never have
	 * reached block_batch_max and flushed early - if it had, this check
	 * would be skipping only the tail while earlier batches were already
	 * committed. Assert the invariant rather than trust the arithmetic.
	 */
	abort_on(u->inlined && u->rows.blocks_flushed != 0);

	ret = u->inlined ? 0 :
	      dbfile_store_block_hashes(wdb, fileid, u->rows.blocks_index,
					u->rows.blocks);
	if (!ret)
		ret = dbfile_store_extent_hashes(wdb, fileid,
						 u->rows.extents_index,
						 u->rows.extents);
	if (!ret)
		ret = scanw_fault_point(u->writer);
	if (ret)
		return ret;

	/* Flag the file if its last extent is INLINED.
	 * Attempt to deduplicate those will never succeed and will produce a lot
	 * of needless work: https://github.com/markfasheh/duperemove/issues/316
	 */
	ret = dbfile_update_scanned_file(wdb, fileid, u->digest, u->flags,
					 u->nr_extents);
	if (ret)
		return ret;

	/*
	 * The file is hashed, so there is nothing left to resume: retire the
	 * checkpoint alongside the digest that supersedes it (#159). Same
	 * transaction, so the pair a later run reads can never disagree.
	 */
	if (u->retire_checkpoint)
		ret = dbfile_remove_checkpoint(wdb, fileid);
	u->kept = !ret;
	return ret;
}

static const struct scanw_ops file_done_ops = { .locked = file_done_locked,
						.work = file_done_work,
						.name = "file-done" };

/*
 * A csum worker's finished files whose final units are not written yet: up to
 * HASH_BATCH_MAX, or HASH_BATCH_BYTES of hashed files, written under one take
 * of the write lock (scanw_units()), each still its own unit, so one that fails
 * loses only its own file (#274). One take per small file queued 32 workers
 * behind the lock (.claude/rules/dead-ends.md). Worker thread only.
 *
 * When it is written, and why nothing misses the files it holds:
 * .claude/rules/scan-walk.md. A build may pick other caps
 * (CPPFLAGS=-DHASH_BATCH_MAX=N) to measure.
 */
/* Tuned apart from the consumer's row batch (ROW_BATCH_MAX, file_scan.h). */
#ifndef HASH_BATCH_MAX
#define HASH_BATCH_MAX		16
#endif
#ifndef HASH_BATCH_BYTES
#define HASH_BATCH_BYTES	(1024 * 1024)
#endif
/* How long a worker holding finished files waits for work (worker_next()). */
#define HASH_BATCH_WAIT_US	(10 * 1000)

struct done_batch {
	struct file_done_unit	units[HASH_BATCH_MAX];
	unsigned int		n;
	uint64_t		bytes;	/* the hashed files' sizes, summed */
};

/* One csum worker: its batch, its read buffer, its progress slot. */
struct csum_worker {
	struct scan_hash	*sh;
	struct done_batch	batch;
	/* Allocated on first use and reused across files; freed at exit. */
	struct hash_buffer	buffer;
	/*
	 * These csum workers are persistent (nworkers of them, alive for the
	 * whole scan - not a churning glib pool), so each holds a single
	 * progress slot for its lifetime and rolls it from file to file. That
	 * avoids the per-file claim/release that made the display flash "idle"
	 * in the microsecond gap between small files even though the queue was
	 * never actually empty (see pscan_finish_file). Claimed lazily on the
	 * first file with a non-idle status so a still-unclaimed slot is never
	 * reused by a sibling worker; a worker that gets no files never shows a
	 * phantom line. The flip side is that between files the line keeps
	 * showing the last one's status, so bracket the wait for the next file:
	 * a wait long enough to outlast a couple of redraws is what makes the
	 * line read "idle" instead of freezing on the last file's "commit" for
	 * the rest of a walk-bound run.
	 */
	struct pscan_thread	*slot;
	/* DUPEREMOVE_SCAN_STATS: this worker's phases, or NULL. */
	struct csum_phases	*ph;
	struct hash_batch_stats	batches;
	/*
	 * Copies declined at the write, to be hashed. Before anything from the
	 * queue: nobody else knows of them (worker_next()).
	 */
	struct file_to_scan	*declined;
};

/*
 * A file written on its own, as every file once was: one that may write a
 * checkpoint (#159), whose units keep their order and their own commit, and
 * one that takes long enough to hash that the take of the lock is nothing
 * next to it. The batch is written before such a file is hashed, so its
 * files do not wait for it, and the file right after.
 */
static bool file_goes_alone(const struct scan_hash *sh,
			    const struct file_to_scan *file)
{
	return file->resume || file->filesize >= HASH_BATCH_BYTES ||
	       file->filesize >= sh->checkpoint_interval;
}

/*
 * What follows the write of a copy: true when the file is done with. A donor
 * whose rows are gone, or a write that failed, puts it on the worker's list to
 * be hashed, uncounted. If the batch is @lost the scan stops, so it is dropped.
 *
 * Its bytes are counted here and not when it joined the batch, or one that is
 * hashed after all would count them twice.
 */
static bool copy_written(struct csum_worker *wk, struct file_done_unit *u,
			 bool lost)
{
	free(u->fiemap);
	if (!u->kept && !lost) {
		u->file->next = wk->declined;
		wk->declined = u->file;
		return false;
	}
	free_file_to_scan(&u->file);
	if (!lost) {
		layout_copy_count(wk->sh->cfg.layout, u->size);
		if (wk->slot)
			wk->slot->total_scanned_bytes += u->size;
	}
	return true;
}

/*
 * Write the worker's batch under one take of the write lock, then what follows
 * each kept unit's write. A donor is offered only now, so a layout-copy hit
 * finds rows to verify against; if the batch is later lost the donor's rows go
 * with it and the re-check declines.
 *
 * A batch lost partway (a commit fell due within scanw_units() and a later
 * unit lost the transaction) credits none of the flush, though the units
 * before that commit are on disk: the scan stops, and the next run sees
 * their digests.
 */
static void done_batch_flush(struct csum_worker *wk, enum hash_flush why)
{
	struct done_batch *b = &wk->batch;
	const struct scan_hash_cfg *cfg = &wk->sh->cfg;
	unsigned int kept = 0, done = 0;
	uint64_t t0, share;
	bool lost;

	if (!b->n)
		return;

	t0 = mono_ns();
	if (wk->slot)
		wk->slot->status = thread_waiting_lock;
	scanw_units(cfg->writer, &file_done_ops, b->units, sizeof(b->units[0]),
		    b->n);
	/* The write's cost, shared out as each file's overhead. */
	share = (mono_ns() - t0) / b->n;
	lost = scanw_batch_lost(cfg->writer);

	for (unsigned int i = 0; i < b->n; i++) {
		struct file_done_unit *u = &b->units[i];

		if (u->donor) {
			if (!copy_written(wk, u, lost))
				continue;
		} else if (u->kept && !lost) {
			if (u->has_layout_key)
				layout_copy_add(cfg->layout, u->layout_key,
						u->fileid);
			scan_stats_add_hashed(cfg->stats,
					      u->overhead_ns + share,
					      u->hash_ns, u->bytes_read);
		}
		hash_rows_free(&u->rows);
		done++;
		kept += u->kept && !lost;
	}
	pscan_files_done(wk->slot, done);
	wk->batches.files += done;
	wk->batches.flushes[why]++;
	b->n = 0;
	b->bytes = 0;

	/* Test hook, last: these files' rows are in the batch now, so an
	 * interrupt raised here is one the flush is meant to save. */
	while (kept--)
		interrupt_test_file_tick();
}

/* Put a finished file's final unit in the batch; write a full batch. */
static void done_batch_add(struct csum_worker *wk,
			   const struct file_done_unit *u)
{
	struct done_batch *b = &wk->batch;

	b->units[b->n++] = *u;
	if (!u->donor)		/* read nothing, so nothing much to lose */
		b->bytes += u->size;
	if (b->n == HASH_BATCH_MAX || b->bytes >= HASH_BATCH_BYTES)
		done_batch_flush(wk, HASH_FLUSH_FULL);
}

static void close_job_fd(struct hash_job *job)
{
	if (job->fd >= 0)
		close(job->fd);
}

static void free_job_fiemap(struct hash_core *hc)
{
	free(hc->fiemap);
	hash_core_free(hc);
}

/*
 * Whether what a file is hashed to may be copied to its clones (#206): only if
 * nothing wrote to it from before its extents were mapped until after its last
 * byte was read. A write in between moves the file to new extents, so its map
 * still matches a clone's, while part of the digest is of bytes the clone never
 * held.
 *
 * ctime is the witness, since utimensat() can put an mtime back. It is stamped
 * from the coarse clock, so a write in the tick of the first fstat() would not
 * show: that file is no donor. Nor is a resumed one whose head an earlier run
 * hashed at another mtime.
 *
 * Its first look also tells a compressed file's version for the layout key
 * (struct file_version), of the donor and of the file that takes the copy. That
 * one needs no second look: if it was still what the donor was at that look,
 * the digest is of bytes it held then, as if it had been read then and changed
 * after.
 */
struct donor_watch {
	uint64_t		size;
	uint64_t		mtime;
	struct file_version	version;
	bool			ok;
};

/* Nanoseconds, as the walk stores an mtime (mtime_ns(), scan_walk.c). */
static uint64_t time_ns(int64_t sec, uint32_t nsec)
{
	return (uint64_t)sec * 1000000000 + nsec;
}

/* The time file changes are stamped with, now; 0 if it cannot be told. */
static uint64_t change_clock_ns(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_REALTIME_COARSE, &now))
		return 0;
	return time_ns(now.tv_sec, now.tv_nsec);
}

/* What a watch compares, as it is now. */
static bool donor_look(struct donor_watch *w, int fd)
{
	const unsigned int need = STATX_INO | STATX_SIZE | STATX_MTIME |
				  STATX_CTIME;
	struct statx st;

	if (statx(fd, "", AT_EMPTY_PATH, need | STATX_BTIME, &st) ||
	    (st.stx_mask & need) != need)
		return false;
	w->size = st.stx_size;
	w->mtime = time_ns(st.stx_mtime.tv_sec, st.stx_mtime.tv_nsec);
	w->version = (struct file_version){
		.ino = st.stx_ino,
		.btime = st.stx_mask & STATX_BTIME ?
			 time_ns(st.stx_btime.tv_sec, st.stx_btime.tv_nsec) : 0,
		.ctime = time_ns(st.stx_ctime.tv_sec, st.stx_ctime.tv_nsec),
	};
	return true;
}

static void donor_watch_begin(struct donor_watch *w, int fd,
			      const struct file_to_scan *file)
{
	uint64_t now = change_clock_ns();

	w->ok = donor_look(w, fd) && w->version.ctime < now &&
		(!file->resume || w->mtime == file->mtime);
	if (!w->ok)
		w->version.btime = 0;	/* a version of its own, to no key */
}

static bool donor_unchanged(const struct donor_watch *w, int fd)
{
	struct donor_watch now;

	return w->ok && donor_look(&now, fd) && now.size == w->size &&
	       now.mtime == w->mtime &&
	       now.version.ctime == w->version.ctime;
}

/*
 * Whether the file the watch is on may take over a donor's hashes: only one
 * last changed before this scan hashed anything. It has held its extents since,
 * so they were not rewritten in place, nor freed and used again, between the
 * donor's reads and this file's map, and equal records are the same bytes. (What
 * moves a file without a new ctime, a dedupe or a defrag, can still get around
 * this.) A snapshot's copy has its original's ctime, however new the snapshot.
 */
static bool may_take_copy(const struct scan_hash *sh,
			  const struct donor_watch *w)
{
	return w->ok && w->version.ctime < sh->change_clock_start;
}

/*
 * Put the file in the batch as a copy, if one with the same @key was hashed.
 * Then the unit owns @file and the map. Everything it needs is in hand (the map
 * is there because the core hashes per extent), so a miss costs the key and one
 * lookup.
 */
static bool copy_queued(struct csum_worker *wk, struct file_to_scan *file,
			struct hash_core *hc, int fd, const unsigned char *key)
{
	const struct scan_hash_cfg *cfg = &wk->sh->cfg;
	struct file_done_unit u = {
		.writer = cfg->writer,
		.tprogress = wk->slot,
		.fileid = file->fileid,
		.donor = layout_copy_find(cfg->layout, key),
		.fiemap = hc->fiemap,
		.file = file,
		.size = file->filesize,
	};

	if (!u.donor || u.donor == file->fileid)
		return false;

	/* The donor's too, being of the same run and the same layout, but for
	 * where the file lives. */
	u.flags = hash_core_row_flags(&hc->p, hc->fiemap, hc->filesize) |
		  (cfg->readonly_subvol(cfg->readonly_subvol_ctx, fd) ?
		   FILE_RO_SUBVOL : 0);
	hc->fiemap = NULL;
	done_batch_add(wk, &u);
	return true;
}

/* @may_copy: false for a file whose copy was declined at the write. */
static void csum_whole_file(struct csum_worker *wk, struct file_to_scan *file,
			    bool may_copy)
{
	struct scan_hash *sh = wk->sh;
	const struct scan_hash_cfg *cfg = &sh->cfg;
	struct hash_buffer *buffer = &wk->buffer;
	struct pscan_thread *tprogress = wk->slot;
	struct csum_phases *ph = wk->ph;
	uint64_t t0, read0, lock0;
	int ret = 0, err;
	bool not_regular;
	enum hash_result res;

	/* Prevent close on fd 0 if, somehow, an error occurs before we open */
	_cleanup_(close_job_fd) struct hash_job job = {
		.sh = sh,
		.file = file,
		.tprogress = tprogress,
		.ph = ph,
		.fd = -1,
		.checkpoints_enabled = cfg->checkpoints,
	};
	_cleanup_(free_job_fiemap) struct hash_core hc = {0,};
	unsigned char file_digest[DIGEST_LEN];

	/*
	 * The worker owns tprogress across files; roll its per-file accounting
	 * (bytes/count) on every exit path but leave it claimed and non-idle.
	 * Point the new file's fields in before any early return, so the cleanup
	 * always reconciles this file and never re-counts the previous one.
	 */
	abort_on(!tprogress);
	tprogress->status = thread_mapping;	/* open + do_fiemap: no bytes yet */
	/*
	 * A resumed file shows its real size with the bytes an earlier run
	 * already hashed credited up front, so its line reads "3.9 GiB/18.4 GiB
	 * (21%)" and carries on from there. Reporting only the remainder made
	 * the line restart near 0% *and* understate the file - a 18.4 GiB movie
	 * resumed at 3 GiB displayed as 15.4 GiB - which reads exactly like the
	 * resume having failed.
	 *
	 * The global counters are unaffected: this credit never reaches
	 * total_scanned_bytes, which accrues only bytes actually read, and
	 * pscan_finish_file() reconciles against the same real size that
	 * __scan_file() left out of the run-wide total.
	 */
	pscan_set_file(tprogress, file->path, file->filesize);
	tprogress->file_scanned_bytes = file_resume_off(file);
	_cleanup_(pscan_finish_file) struct pscan_thread *finish = tprogress;

	/* Dummy variable used to trigger the cleanup code */
	_cleanup_(free_file_to_scan) struct file_to_scan *clean_file = file;

	/*
	 * Non-zero exactly while a checkpoint row exists for this file. The
	 * resume itself is only taken over once the fiemap can vouch for it,
	 * below; until then this is a from-scratch scan.
	 */
	job.last_checkpoint = file_resume_off(file);

	/* Computed once from the fiemap below, then reused to register this
	 * file as a donor if it hashes cleanly. */
	unsigned char layout_key[DIGEST_LEN];
	bool has_layout_key = false;
	struct donor_watch watch = { .ok = false };

	uint64_t t_start = mono_ns(), t_hash = 0, t_done = 0;	/* calibration */
	uint64_t hashed_from = 0;

	if (!(buffer->buf)) {
		ret = prepare_buffer(buffer);
		if (ret) {
			eprintf("unable to prepare our read buffer\n");
			return;
		}
	}
	hash_core_init(&hc, &cfg->hash, file->filesize, buffer,
		       &(struct hash_source){ .read = job_read, .arg = &job },
		       &(struct hash_sink){ .blocks = job_blocks,
					    .progress = job_progress,
					    .pass = job_pass, .arg = &job });

	/*
	 * All writes go through the single shared scan writer connection,
	 * serialized (and batched) behind the write lock.
	 */
	if (!cfg->writer) {
		eprintf("csum_whole_file: unable to connect to the database\n");
		return;
	}

	hash_core_start(&hc);

	/* Whatever is at the name now, a FIFO above all (see the helper). */
	t0 = phase_now(ph);
	job.fd = open_listed_file(file->path, &not_regular);
	phase_add(ph, CSUM_OPEN, t0);
	if (job.fd == -1 && not_regular) {
		filescan_count_skip(cfg->stats, SCAN_SKIP_NOT_REGULAR);
		return;
	}
	if (job.fd == -1) {
		declare_display_path(disp, file->path);

		eprintf("csum_whole_file: Error %d: %s while opening file \"%s\". "
			"Skipping.\n", errno, strerror(errno),
			disp);
		filescan_count_errno_skip(cfg->stats, errno);
		return;
	}

	/* We read each file once, front to back: ask for aggressive readahead. */
	t0 = phase_now(ph);
	posix_fadvise(job.fd, 0, 0, POSIX_FADV_SEQUENTIAL);
	phase_add(ph, CSUM_READ, t0);

	if (layout_copy_on(cfg->layout))
		donor_watch_begin(&watch, job.fd, file);

	t0 = phase_now(ph);
	hc.fiemap = do_fiemap(job.fd);
	err = errno;
	phase_add(ph, CSUM_FIEMAP, t0);
	if (!hc.fiemap) {
		declare_display_path(disp, file->path);

		if (err == EAGAIN) {
			eprintf("%s: extents changed while mapping it. "
				"Skipped - it is probably still being written; "
				"the next run will hash it.\n", disp);
			filescan_count_skip(cfg->stats, SCAN_SKIP_CHANGED);
		} else {
			eprintf("Unable to map the extents of %s: %s. "
				"Skipping.\n", disp, strerror(err));
			filescan_count_errno_skip(cfg->stats, err);
		}
		return;
	}

	/* Take over the interrupted run's state, if the layout still backs it. */
	if (file->resume &&
	    !adopt_resume(cfg->writer, &hc, file, tprogress))
		job.last_checkpoint = 0;	/* declined, and the row is already gone */

	/*
	 * Another file this run may already have hashed these very extents.
	 * Skipped for a resumed file: it has a running checksum and partial
	 * rows to reconcile, and the case this exists for - a fresh snapshot -
	 * never has either.
	 */
	has_layout_key = layout_copy_key(cfg->layout, hc.fiemap, hc.filesize,
					 &watch.version, layout_key);
	if (has_layout_key && may_copy && !file->resume &&
	    may_take_copy(sh, &watch) &&
	    copy_queued(wk, file, &hc, job.fd, layout_key)) {
		/* The batch has the file, and counts it once it is written. */
		clean_file = NULL;
		finish = NULL;
		return;
	}

	if (!hash_core_alloc_rows(&hc)) {
		eprintf("allocate_hashes failed\n");
		return;
	}

	tprogress->status = thread_scanning;	/* first byte imminent: show % */
	if (test_hook(HOOK_HASH_AWAIT_FRAME) &&
	    !pscan_await_frame(HASH_AWAIT_FRAME_MS))
		eprintf("test hook: no frame drawn within %u ms\n",
			HASH_AWAIT_FRAME_MS);
	t_hash = mono_ns();	/* calibration: setup done, read+hash begins */
	hashed_from = hc.off;	/* past a resumed file's head */

	/*
	 * The core's own time: its reads, and the block flushes and checkpoints
	 * its sink writes, are phases of their own.
	 */
	t0 = phase_now(ph);
	read0 = ph ? ph->ns[CSUM_READ] : 0;
	lock0 = ph ? lock_time_mine() : 0;
	res = hash_core_run(&hc);
	if (ph)
		ph->ns[CSUM_HASH] += mono_ns() - t0 -
				     (ph->ns[CSUM_READ] - read0) -
				     (lock_time_mine() - lock0);
	switch (res) {
	case HASH_DONE:
		break;
	case HASH_STOPPED:
		/* Neither a finished file nor its unread rest: the run stops
		 * here, and the last hashing record must not read 100%. */
		finish = NULL;
		return;
	case HASH_READ_FAILED: {
		declare_display_path(disp, file->path);

		eprintf("Unable to read file %s: %s\n",
			disp, strerror(hc.error));
		filescan_count_errno_skip(cfg->stats, hc.error);
		return;
	}
	case HASH_BLOCKS_FAILED:
		eprintf("process_blocks failed somehow\n");
		return;
	case HASH_LAST_BLOCK_FAILED: {
		declare_display_path(disp, file->path);

		eprintf("Unable to process %s's last block\n",
			disp);
		return;
	}
	}

	/*
	 * The size moved under us while we were reading, so the digest we just
	 * computed describes a state that no longer exists. Drop it rather than
	 * store a hash that matches nothing.
	 */
	if (hc.off != hc.filesize) {
		declare_display_path(disp, file->path);

		eprintf("%s: size changed while hashing (read %"PRIu64" bytes, "
			"expected %"PRIu64"). Skipped - it is probably still "
			"being written; the next run will hash it.\n",
			disp, (uint64_t)hc.off,
			(uint64_t)hc.filesize);
		filescan_count_skip(cfg->stats, SCAN_SKIP_CHANGED);
		return;
	}

	has_layout_key = has_layout_key && donor_unchanged(&watch, job.fd);

	t_done = mono_ns();	/* calibration: read+hash done, finalize/DB follow */

	t0 = phase_now(ph);
	hash_core_finish(&hc, file_digest);
	phase_add(ph, CSUM_HASH, t0);

	/*
	 * We've read the whole file once. In scan/report-only runs we won't
	 * touch it again, so drop it from the page cache — hashing a large tree
	 * shouldn't evict everything else and push page allocation into the
	 * reclaim slowpath. But when dedupe follows (-d), FIDEDUPERANGE has to
	 * byte-compare the very data we just hashed; evicting it here forces a
	 * cold re-read from disk in the dedupe phase (btrfs' in-kernel dedupe
	 * read path is slow cold: ~30x slower on large files). So keep it warm.
	 */
	if (!cfg->keep_cached) {
		t0 = phase_now(ph);
		posix_fadvise(job.fd, 0, 0, POSIX_FADV_DONTNEED);
		phase_add(ph, CSUM_READ, t0);
	}

	/*
	 * Whether the last extent is inlined is a pure fiemap scan; compute it
	 * once here rather than twice under the write lock below.
	 */
	bool inlined = hash_core_inlined(&hc);
	/*
	 * Recorded now, while the fd is open, because the dedupe phase needs a
	 * value that cannot change between its generation windows (#197). The
	 * probe is cached per device, so this is a hash lookup per file.
	 */
	bool rdonly_subvol = cfg->readonly_subvol(cfg->readonly_subvol_ctx,
						  job.fd);

	struct file_done_unit u = {
		.writer = cfg->writer,
		.tprogress = tprogress,
		.rows = hash_core_take_rows(&hc),
		.fileid = file->fileid,
		.flags = hash_core_row_flags(&hc.p, hc.fiemap, hc.filesize) |
			 (inlined ? FILE_INLINED : 0) |
			 (rdonly_subvol ? FILE_RO_SUBVOL : 0),
		.nr_extents = hc.fiemap->fm_mapped_extents,
		.inlined = inlined,
		.retire_checkpoint = job.last_checkpoint != 0,
		.has_layout_key = has_layout_key,
		.size = file->filesize,
		/* The bytes this run read: a resumed file's head was hashed
		 * before. */
		.bytes_read = hc.off - hashed_from,
		/* Calibration: overhead is everything but the byte-proportional
		 * read+hash loop (setup + finalize + DB write; the write's share
		 * is added when the batch is written). */
		.overhead_ns = (t_hash - t_start) + (mono_ns() - t_done),
		.hash_ns = t_done - t_hash,
	};

	memcpy(u.digest, file_digest, DIGEST_LEN);
	if (has_layout_key)
		memcpy(u.layout_key, layout_key, DIGEST_LEN);
	/* The bytes are done; the file counts once its unit is written. */
	pscan_finish_file_bytes(tprogress);
	finish = NULL;
	done_batch_add(wk, &u);
}

/*
 * The next file for the worker to hash, or NULL once the queue is drained.
 * A copy declined at the write comes first, with *@may_copy false: also when it
 * was the write below that declined it, or it would wait for the queue.
 *
 * A worker holding finished files waits only sh->batch_wait_us on an empty
 * queue and keeps them if work comes: a starved pop that wrote at once left
 * batches of about 2 files where 16 fit, and their extra takes of the lock
 * slowed the consumer that would have fed it.
 */
static struct file_to_scan *worker_next(struct csum_worker *wk, bool *may_copy)
{
	struct scan_hash *sh = wk->sh;
	struct file_to_scan *file;
	bool starved = false;
	uint64_t t0;

	while (!wk->declined) {
		bool popped;

		t0 = phase_now(wk->ph);
		popped = workq_pop(&sh->q, wk->slot,
				   wk->batch.n ? sh->batch_wait_us :
						 WORKQ_FOREVER,
				   starved, &file);
		phase_add(wk->ph, CSUM_QUEUE, t0);
		if (popped) {
			*may_copy = true;
			return file;
		}
		done_batch_flush(wk, HASH_FLUSH_WAIT);
		starved = true;
	}

	file = wk->declined;
	wk->declined = file->next;
	*may_copy = false;
	return file;
}

/* A csum worker's loop: hash files until the queue is drained. */
static void worker_run(struct csum_worker *wk)
{
	struct scan_hash *sh = wk->sh;
	struct file_to_scan *file;
	bool alone, may_copy;

	for (;;) {
		file = worker_next(wk, &may_copy);
		if (!file) {
			/* The last write can hand back a declined copy. */
			done_batch_flush(wk, HASH_FLUSH_END);
			if (!wk->declined)
				return;
			continue;
		}
		/*
		 * Stopping: what is done goes into the batch now, for the
		 * scan's close to commit (interrupt.md), and the rest of the
		 * queue is dropped.
		 */
		if (interrupted() || scanw_batch_lost(sh->cfg.writer)) {
			done_batch_flush(wk, HASH_FLUSH_END);
			free_file_to_scan(&file);
			continue;
		}
		alone = file_goes_alone(sh, file);
		if (alone)
			done_batch_flush(wk, HASH_FLUSH_ALONE);
		if (!wk->slot)
			wk->slot = pscan_claim_slot(gettid(), thread_scanning);
		csum_whole_file(wk, file, may_copy);
		if (alone)
			done_batch_flush(wk, HASH_FLUSH_ALONE);
	}
}

static gpointer scan_worker(gpointer arg)
{
	struct scan_hash *sh = arg;
	/* DUPEREMOVE_SCAN_STATS: this worker's phases, added in at exit. */
	struct csum_phases mine = {0};
	struct csum_worker wk = { .sh = sh,
				  .ph = sh->cfg.time_phases ? &mine : NULL };
	struct dbfile_lock_stats lock0 = {0}, lock1;
	uint64_t life0 = phase_now(wk.ph);

	if (wk.ph)
		dbfile_get_thread_lock_stats(&lock0);
	worker_run(&wk);

	if (wk.slot)
		pscan_slot_idle(wk.slot);	/* out of work: park it idle */
	free(wk.buffer.buf);

	g_mutex_lock(&sh->q.lock);
	sh->batches.files += wk.batches.files;
	for (unsigned int i = 0; i < HASH_FLUSHES; i++)
		sh->batches.flushes[i] += wk.batches.flushes[i];
	if (wk.ph) {
		dbfile_get_thread_lock_stats(&lock1);
		mine.ns[CSUM_LOCK_WAIT] = lock1.wait_ns - lock0.wait_ns;
		mine.ns[CSUM_HOLD] = lock1.held_ns - lock0.held_ns;
		mine.life_ns = mono_ns() - life0;
		for (unsigned int i = 0; i < CSUM_PHASES; i++)
			sh->phases.ns[i] += mine.ns[i];
		sh->phases.life_ns += mine.life_ns;
	}
	g_mutex_unlock(&sh->q.lock);
	return NULL;
}

static void scan_workq_start(struct scan_hash *sh, unsigned int nworkers)
{
	struct scan_workq *q = &sh->q;

	abort_on(q->workers);		/* not re-entrant */
	if (nworkers < 1)
		nworkers = 1;
	q->draining = false;
	q->occupied = 0;
	q->workers = calloc(nworkers, sizeof(*q->workers));
	abort_on(!q->workers);
	for (unsigned int i = 0; i < nworkers; i++)
		q->workers[i] = g_thread_new("csum", scan_worker, sh);
	q->nworkers = nworkers;
	q->started = nworkers;
}

void scan_hash_drain(struct scan_hash *sh)
{
	struct scan_workq *q = &sh->q;

	workq_drain(q);
	for (unsigned int i = 0; i < q->nworkers; i++)
		g_thread_join(q->workers[i]);

	free(q->workers);
	q->workers = NULL;
	q->nworkers = 0;
	if (sh->cfg.time_phases)
		sh->wall_ns = mono_ns() - sh->start_ns;
	/* All buckets are empty now (workers drained them); nothing to free. */
	g_cond_clear(&q->cond);
	g_mutex_clear(&q->lock);
}

void scan_hash_listing_done(struct scan_hash *sh)
{
	atomic_store(&sh->walk_listed, true);
}

void scan_hash_get_workq_stats(const struct scan_hash *sh,
			       unsigned int *workers, uint64_t *pops,
			       uint64_t *empty_waits)
{
	*workers = sh->q.started;
	*pops = atomic_load_explicit(&sh->q.pops, memory_order_relaxed);
	*empty_waits = atomic_load_explicit(&sh->q.empty_waits,
					    memory_order_relaxed);
}

void scan_hash_get_phases(const struct scan_hash *sh, struct csum_phases *out,
			  uint64_t *wall_ns)
{
	*out = sh->phases;
	*wall_ns = sh->wall_ns;
}

void scan_hash_get_batch_stats(const struct scan_hash *sh,
			       struct hash_batch_stats *out)
{
	*out = sh->batches;
}

void scan_hash_start(struct scan_hash *sh, const struct scan_hash_cfg *c)
{
	const char *ckpt_env = test_hook(HOOK_CHECKPOINT_BYTES);

	abort_on(sh->q.workers);	/* not re-entrant */
	*sh = (struct scan_hash){
		.cfg = *c,
		.checkpoint_interval = CHECKPOINT_INTERVAL_BYTES,
		.batch_wait_us = HASH_BATCH_WAIT_US,
		.change_clock_start = change_clock_ns(),
	};
	g_mutex_init(&sh->q.lock);
	g_cond_init(&sh->q.cond);
	sh->cfg.hash.block_batch_max = BLOCK_BATCH_MAX;
	sh->cfg.hash.zero_max = HASH_ZERO_MAX;
	sh->cfg.hash.old_digests = test_hook(HOOK_OLD_HOLE_DIGESTS);

	test_hook_uint(HOOK_BLOCK_BATCH, BLOCK_BATCH_MAX,
		       &sh->cfg.hash.block_batch_max);
#if OANS_TEST_HOOKS
	test_hook_uint(HOOK_CHECKPOINT_STOP, UINT_MAX,
		       &sh->checkpoint_stop_after);
	test_hook_uint(HOOK_CHECKPOINT_PAUSE, UINT_MAX,
		       &sh->checkpoint_pause_at);
#endif

	if (ckpt_env) {
		unsigned long long v = strtoull(ckpt_env, NULL, 10);

		if (v > 0)
			sh->checkpoint_interval = v;
	}

	sh->start_ns = c->time_phases ? mono_ns() : 0;
	scan_workq_start(sh, sh->cfg.nworkers);
}
