/*
 * dedupe_queue.c
 *
 * The dedupe phase's worker pool and its batches: a worker dedupes one group
 * (dedupe_plan.c) and reports it; the producer admits, seals and reaps the
 * batches in generation order.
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

#include <unistd.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>

#include <glib.h>

#include "test_hooks.h"
#include "list.h"
#include "filerec.h"
#include "results-tree.h"
#include "util.h"
#include "progress.h"
#include "debug.h"
#include "fiemap.h"
#include "find_dupes.h"
#include "tsan.h"
#include "interrupt.h"
#include "ownership.h"

#include "dedupe_sink.h"
#include "dedupe_plan.h"
#include "dedupe_queue.h"

/* Ask where a member is after its dedupe: e_poff, 0 when that is not known. The
 * old address must not stay, another file may be there. */
static void fiemap_scan_extent(const struct dedupe_io_ops *io,
			       struct extent *extent)
{
	extent->e_poff = 0;
	if (filerec_open(extent->e_file, true, io))
		return;

	/*
	 * We only need this one range's physical offset. On a large/fragmented
	 * file, do_fiemap() would enumerate every extent just to fetch it.
	 */
	fiemap_range_poff(io, extent->e_file->fd, extent->e_loff,
			  extent_len(extent), &extent->e_poff);
	filerec_close(extent->e_file, io);
}

/* The sink holds its lock: the progress line says "commit" from here. */
static void slot_committing(void *ctx)
{
	struct pscan_thread *slot = ctx;

	slot->status = thread_committing;
}

static void keep_hashes(struct dedupe_sink_row *row,
			enum dedupe_sink_hashes hashes,
			const unsigned char *layout)
{
	row->hashes = hashes;
	memcpy(row->layout, layout, sizeof(row->layout));
}

static int extent_dedupe_worker(struct dedupe_env *env,
				struct dupe_extents *dext,
				struct group_progress *gp, bool whole_file_dedup,
				struct results_tree *res,
				uint64_t *fiemap_bytes)
{
	int ret;
	unsigned long long passno = __atomic_add_fetch(&env->curr_dedupe_pass, 1, __ATOMIC_SEQ_CST);

	struct extent *extent;
	struct pscan_thread *slot = gp->slot;
	struct dedupe_sink_row *rows;
	struct dedupe_keep keep = {0};
	unsigned int members = 0, n = 0;

	ret = dedupe_extent_list(env, dext, gp, res, fiemap_bytes, passno,
				 whole_file_dedup ? &keep : NULL);
	if (ret) {
		if (ret == DEDUPE_EXTENTS_CLEANED)
			return 0;
		/* dedupe_extent_list already printed to stderr for us */
		return ret;
	}

	/*
	 * The group's rows for the hashfile, in member order. Whole-file: every
	 * member, whose extent hashes the sink drops, as the kernel may have
	 * moved it and no extent pass looks at a member anyway. They stay for
	 * the target and one member that was on its storage already: whichever
	 * copies go later (a snapshot, or the live file), the one left is
	 * likely one of these and need not be read again.
	 *
	 * Extent: every member, with its rescanned physical offset.
	 * The rescan happens here, before the sink takes the write lock (#325):
	 * each is an open + FIEMAP + close, about half of what the commit used
	 * to hold dbfile_lock() for, and every other worker's commit (and, with
	 * an in-memory hashfile, the producer's loads) waits on that lock.
	 */
	list_for_each_entry(extent, &dext->de_extents, e_list)
		members++;
	rows = g_new(struct dedupe_sink_row, members);
	list_for_each_entry(extent, &dext->de_extents, e_list) {
		if (!whole_file_dedup)
			fiemap_scan_extent(env->io, extent);
		rows[n++] = (struct dedupe_sink_row){
			.fileid	= extent->e_file->fileid,
			.loff	= extent->e_loff,
			.poff	= extent->e_poff,
			.accepted = extent->e_accepted,
		};
		if (extent == keep.target.member)
			keep_hashes(&rows[n - 1], SINK_HASHES_KEEP,
				    keep.target.layout);
		else if (extent == keep.second.member)
			keep_hashes(&rows[n - 1], SINK_HASHES_KEEP_ONE,
				    keep.second.layout);
	}

	/* "wait lock" until the sink holds it (slot_committing()). The sink
	 * writes the rows together with other groups', or at the batch's reap:
	 * even one commit per group was most of the phase's time under the
	 * write lock (dedupe_load.h). */
	slot->status = thread_waiting_lock;
	env->sink->commit_group(env->sink->arg, &(struct dedupe_sink_group){
		.whole_file	= whole_file_dedup,
		.len		= dext->de_len,
		.n		= n,
		.rows		= rows,
		.locked		= slot_committing,
		.ctx		= slot,
	});
	g_free(rows);

	if (!list_empty(&dext->de_extents))
		results_tree_free_group(res, dext);

	return 0;
}

/* Signal the producer when a batch has no work left to run. Caller must hold
 * producer_mutex. A batch is complete only once every item finished AND the
 * producer sealed it (so an all-fast batch isn't reaped early). */
static void batch_maybe_complete_locked(struct dedupe_batch *batch)
{
	if (batch->outstanding == 0 && batch->state == BATCH_SEALED)
		g_cond_signal(&batch->queue->producer_cond);
}

static void dedupe_worker_body(void *priv)
{
	uint64_t fiemap_bytes = 0ULL;
	struct dedupe_work_item *item = priv;
	struct dupe_extents *dext = item->dext;
	struct dedupe_batch *batch = item->batch;
	struct dedupe_queue *q = batch->queue;
	bool whole_file = item->whole_file;

	/* Before anything below reads the group. */
	ownership_check(dext->de_owner == DEXT_WORKER,
			"L1: a worker runs only a group pushed to it");
	struct results_tree *res = whole_file ? &batch->res_files
					      : &batch->res_extents;
	/*
	 * The row shows the group from the claim on: its first member as the
	 * (provisional) target and, as the work total, the data the kernel has
	 * to byte-verify (group length times the copies to dedupe).
	 */
	_cleanup_(pscan_reset_thread) struct pscan_thread *slot =
		pscan_claim_slot_for(gettid(), thread_deduping,
				     dext_first_path(dext), dext_work(dext));
	/*
	 * The group's total byte work, captured BEFORE any dedupe: the worker
	 * can free dext (results_tree_free_group()), so de_len/de_num_dupes
	 * must not be read afterwards.
	 */
	uint64_t w0 = dext_work(dext);
	struct group_progress gp = { .slot = slot, .work = w0 };

	free(item);	/* the item is consumed; dext/batch captured above */

	if (q->dedupe_delay_us)
		usleep(q->dedupe_delay_us);	/* test hook, see dedupe_queue.h */

	/*
	 * Interrupted (Ctrl-C, systemctl stop): leave this group for the next
	 * run rather than work through the rest of the batch, which can hold
	 * thousands of groups - a stop that takes minutes is killed by
	 * systemd's TimeoutStopSec. The group stays in the results tree, which
	 * the reap frees, and the batch is marked so its generation is not
	 * counted as done: the watermark is what makes the next run load it.
	 * Its work is credited so the bar does not stall below the total.
	 */
	if (interrupted()) {
		pdedupe_add_work_done(w0);
		g_mutex_lock(&q->producer_mutex);
		batch->cut_short = true;
		batch->outstanding--;
		batch_maybe_complete_locked(batch);
		g_mutex_unlock(&q->producer_mutex);
		return;
	}

	extent_dedupe_worker(q->env, dext, &gp, whole_file, res, &fiemap_bytes);

	/*
	 * Settle up the byte bar: credit whatever work never reached the kernel
	 * (poff-cull removals, changed-since-scan, ENOENT/EINVAL failures,
	 * the DEDUPE_EXTENTS_CLEANED early return) in one lump, so every group
	 * credits exactly W0: group_tick() lets the rounds go no further.
	 */
	pdedupe_add_work_done(w0 - gp.ticked);

	/*
	 * The fiemap delta counts the surviving copy as newly shared too (~2x
	 * for pairs), so it is reported only as the "net change in shared
	 * extents" diagnostic; the space reclaimed is account_freed()'s.
	 */
	pdedupe_group_done(fiemap_bytes);

	/* Last one out of this batch wakes the producer to reap it. */
	g_mutex_lock(&q->producer_mutex);
	batch->outstanding--;
	batch_maybe_complete_locked(batch);
	g_mutex_unlock(&q->producer_mutex);
}

/*
 * The pool entry point. The body's _cleanup_ handlers (the progress slot among
 * them) run as it returns, so the ThreadSanitizer release has to sit out here
 * to cover what they write; it pairs with the acquire in the
 * g_thread_pool_free() wrapper. Both calls compile away outside a TSAN build.
 */
static void dedupe_worker(void *priv, void *queue)
{
	struct dedupe_queue *q = queue;

	oans_tsan_work_acquire(priv);
	dedupe_worker_body(priv);
	oans_tsan_work_done(&q->dedupe_pool_token);
}

struct dedupe_batch *dedupe_queue_begin_batch(struct dedupe_queue *q,
					      unsigned int seq_hi)
{
	struct dedupe_batch *b = calloc(1, sizeof(*b));

	abort_on(!b);	/* OOM; calloc zeroed outstanding, state LOADING */
	init_results_tree(&b->res_files);
	init_results_tree(&b->res_extents);
	b->held = g_ptr_array_new();
	b->seq_hi = seq_hi;
	INIT_LIST_HEAD(&b->list);
	b->queue = q;
	ownership_check(q->open_batch == NULL,
			"the producer loads one batch at a time");
	q->open_batch = b;
	return b;
}

/* Reap a completed batch (producer thread): commit its rows (the sink's flush),
 * advance the durable watermark, then free its results trees and drop its
 * filerec refs. */
static void free_batch(struct dedupe_batch *b)
{
	struct dedupe_queue *q = b->queue;
	unsigned int i;

	/*
	 * Dropping the refs below can free these filerecs, and the block-hash
	 * search (--dedupe-options=partial) reads filerecs on its own pool. It
	 * must therefore be idle by now -- find_additional_dedupe() guarantees
	 * that on return. Assert rather than trust it: this was #123, where the
	 * search returned while its workers were still running and a worker
	 * dereferenced a filerec freed right here. A silent UAF is far worse
	 * than an abort.
	 */
	abort_on(!extents_search_idle());

	/*
	 * Nor may a batch be reaped while another one is being loaded (L2). A
	 * batch takes its filerec refs in push_results(), so between a load and
	 * its push the loading batch's groups point at filerecs kept alive only
	 * by the refs of the batches reaped here - and a group spanning two
	 * windows (the anchor member) is exactly that shape. Dropping those
	 * refs here frees the filerec out from under the loading batch, which
	 * then walks into it: issue #227, where dedupe_drain() for the
	 * block-hash search sat in the middle of the load. Reaps belong before
	 * dedupe_begin_batch.
	 */
	rule_check(q->open_batch == NULL,
		   "L2: no batch is reaped while one is loading (#227)");
	ownership_check(b->state == BATCH_SEALED,
			"a batch is reaped once, after its seal");

	/*
	 * Every group of the batch has returned from commit_group() (its
	 * worker's decrement, which the reap observed, came after), but the
	 * sink may still hold their rows in an open transaction: commit them
	 * before the watermark can name the batch's generations. Also when the
	 * watermark is frozen: an interrupted run keeps the rows of the groups
	 * it finished.
	 */
	q->env->sink->flush(q->env->sink->arg);

	/* cut_short was written under producer_mutex before the worker's
	 * last decrement, which the reap observed under the same lock. */
	if (b->cut_short)
		q->watermark_frozen = true;
	if (q->batch_complete_cb && !q->watermark_frozen)
		q->batch_complete_cb(q->batch_complete_ctx, b->seq_hi);

	free_results_tree(&b->res_files);
	free_results_tree(&b->res_extents);
	for (i = 0; i < b->held->len; i++)
		filerec_put(g_ptr_array_index(b->held, i));
	g_ptr_array_free(b->held, TRUE);
	ownership_poison(b, sizeof(*b));	/* a stale reap sees no state */
	free(b);
}

/*
 * Reap completed batches from the front of the in-flight FIFO, in generation
 * order, advancing dedupe_seq only as far as a fully-completed prefix. Called
 * with producer_mutex held; drops it around the per-batch teardown (which does
 * DB I/O) and re-takes it. Producer thread only.
 */
static void reap_ready_locked(struct dedupe_queue *q)
{
	while (!list_empty(&q->inflight_batches)) {
		struct dedupe_batch *b = list_first_entry(&q->inflight_batches,
							  struct dedupe_batch,
							  list);

		if (b->outstanding != 0 || b->state != BATCH_SEALED)
			break;	/* front not done; FIFO order => stop here */

		list_del(&b->list);
		q->inflight_count--;
		g_mutex_unlock(&q->producer_mutex);
		free_batch(b);
		g_mutex_lock(&q->producer_mutex);
	}
}

/* Block the producer until an in-flight slot is free (the RAM double buffer),
 * reaping completed batches while it waits. */
void dedupe_queue_await_slot(struct dedupe_queue *q)
{
	g_mutex_lock(&q->producer_mutex);
	reap_ready_locked(q);
	while (q->inflight_count >= DEDUPE_MAX_INFLIGHT) {
		g_cond_wait(&q->producer_cond, &q->producer_mutex);
		reap_ready_locked(q);
	}
	g_mutex_unlock(&q->producer_mutex);
}

/* Finish a batch: mark it sealed, enqueue it in generation order, and reap it
 * (and any earlier ready batch) if it is already complete. */
void dedupe_queue_seal_batch(struct dedupe_queue *q, struct dedupe_batch *b)
{
	ownership_check(q->open_batch == b && b->state == BATCH_LOADING,
			"a batch is sealed once, after its begin");
	q->open_batch = NULL;
	g_mutex_lock(&q->producer_mutex);
	b->state = BATCH_SEALED;
	list_add_tail(&b->list, &q->inflight_batches);
	q->inflight_count++;
	reap_ready_locked(q);
	g_mutex_unlock(&q->producer_mutex);
}

/*
 * One pool for the whole phase. on_complete is invoked (producer thread) as
 * each batch is reaped, in generation order, to advance the durable dedupe_seq
 * watermark.
 */
void dedupe_queue_open(struct dedupe_queue *q,
		       void (*on_complete)(void *ctx, unsigned int seq_hi),
		       void *on_complete_ctx,
		       struct dedupe_env *env, unsigned int nthreads)
{
	GError *err = NULL;
	const char *delay = test_hook(HOOK_DEDUPE_DELAY_MS);

	/* Every field but the locks, before any worker exists. */
	q->batch_complete_cb = on_complete;
	q->batch_complete_ctx = on_complete_ctx;
	q->env = env;
	q->open_batch = NULL;
	q->watermark_frozen = false;
	q->inflight_count = 0;
	INIT_LIST_HEAD(&q->inflight_batches);
	q->dedupe_delay_us = delay ?
		(useconds_t)strtoul(delay, NULL, 10) * 1000 : 0;

	vprintf("Using %u threads for dedupe phase\n", nthreads);

	q->dedupe_pool = g_thread_pool_new((GFunc) dedupe_worker, q,
					   nthreads, TRUE, &err);
	if (err) {
		/*
		 * Fatal: the phase cannot run without a pool, and limping on
		 * would push items into a NULL pool - never run, so their
		 * batches never complete and dedupe_phase_end() waits forever.
		 */
		eprintf("Unable to create dedupe thread pool: %s\n",
			err->message);
		g_error_free(err);
		abort_on(1);
	}
}

/*
 * Wait until every sealed batch has completed and been reaped (producer
 * thread). Needed by the block-hash search (--dedupe-options=partial): it moves
 * blocks onto others that must stay where they are, so no group of an earlier
 * batch may still move them, nor one of a later batch start to. Everywhere else
 * the pipeline overlap is the whole point - don't add drain points.
 */
void dedupe_queue_drain(struct dedupe_queue *q)
{
	g_mutex_lock(&q->producer_mutex);
	/* It would wait for a batch only the caller can seal, and reap the
	 * ones before it mid-load (#227): a drain belongs before
	 * dedupe_begin_batch(). */
	rule_check(q->open_batch == NULL,
		   "L2: no drain while a batch is loading (#227)");
	while (q->inflight_count > 0) {
		reap_ready_locked(q);
		if (q->inflight_count > 0)
			g_cond_wait(&q->producer_cond, &q->producer_mutex);
	}
	g_mutex_unlock(&q->producer_mutex);
}

/*
 * Drain every in-flight batch (reaping in generation order so the watermark
 * lands on the last completed generation), then tear down the pool.
 */
void dedupe_queue_close(struct dedupe_queue *q)
{
	dedupe_queue_drain(q);

	if (q->dedupe_pool) {
		g_thread_pool_free(q->dedupe_pool, FALSE, TRUE);	/* waits for exit */
		q->dedupe_pool = NULL;
		oans_tsan_work_collect(&q->dedupe_pool_token);
	}
}
