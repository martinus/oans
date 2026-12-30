/*
 * dedupe_queue.h - the dedupe phase's worker pool and its batches.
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

#ifndef	__DEDUPE_QUEUE_H__
#define	__DEDUPE_QUEUE_H__

#include <stdbool.h>
#include <unistd.h>

#include <glib.h>

#include "csum.h"
#include "list.h"
#include "results-tree.h"

struct dedupe_env;
struct dedupe_queue;

/*
 * Streaming dedupe pipeline (Stage 2). One thread pool serves the whole phase;
 * the main thread is a bounded producer that loads batch i+1 while batch i
 * dedupes, so the pool never drains between batches or between the whole-file
 * and extent passes.
 *
 * A batch owns its two results trees (whole-file + extent; the two passes'
 * filerec sets are disjoint thanks to the static whole-file exclusion in
 * GET_DUPLICATE_EXTENTS) and holds one lifetime ref on every filerec it loaded,
 * released at completion. The producer admits at most DEDUPE_MAX_INFLIGHT
 * batches (RAM double buffer) and reaps them strictly in the order it sealed
 * them, so a durable watermark only moves to a batch's mark once that batch and
 * all earlier ones are done - preserving the Ctrl+C invariant.
 */
#define DEDUPE_MAX_INFLIGHT	2

/*
 * How far the phase is once a batch and all before it are done: handed to the
 * phase's on_complete, by which the front end moves its watermarks.
 */
enum dedupe_pass {
	DEDUPE_PASS_FILES,	/* whole-file groups, by (digest, size) */
	DEDUPE_PASS_WINDOWS,	/* extents and blocks, by generation */
};
struct dedupe_mark {
	enum dedupe_pass	pass;
	/* The pass is done with every generation up to this one. */
	unsigned int		seq_hi;
	/*
	 * A whole-file pass, which has work of all its generations until its
	 * last batch: it is done with every group up to `group`, if any, for the
	 * generations up to `pass_hi`.
	 */
	unsigned int		pass_hi;
	bool			any_group;
	struct file_group_key	group;
};

/*
 * A batch's life, one way only: LOADING from dedupe_begin_batch() while the
 * producer loads and pushes its groups, SEALED from dedupe_seal_batch() once
 * every item is pushed. It joins the in-flight FIFO at its seal, so the batch
 * being loaded is the queue's open_batch, not a list entry. free_batch() frees
 * a SEALED batch; a checking build poisons it, so a second reap or seal sees
 * neither state.
 */
enum batch_state {
	BATCH_LOADING,	/* 0: calloc's */
	BATCH_SEALED,
};

typedef void (*dedupe_complete_fn)(void *ctx, const struct dedupe_mark *mark);

struct dedupe_batch {
	struct results_tree	res_files;	/* whole-file groups */
	struct results_tree	res_extents;	/* extent groups */
	GPtrArray		*held;		/* filerecs to put at completion */
	struct dedupe_mark	mark;		/* for on_complete at the reap */
	_Atomic int		outstanding;	/* work items not yet finished */
	/* LOADING from the calloc; dedupe_seal_batch() sets SEALED under
	 * producer_mutex, and workers read it there
	 * (batch_maybe_complete_locked()). */
	enum batch_state	state;
	bool			cut_short;	/* a group was skipped on a signal */
	struct list_head	list;		/* in-flight FIFO, seal order */
	struct dedupe_queue	*queue;		/* the queue that made it */
};

/* One unit of pool work: dedupe this group, then account against its batch. */
struct dedupe_work_item {
	struct dupe_extents	*dext;
	struct dedupe_batch	*batch;
	bool			whole_file;
};

/*
 * The pool and the batches in flight, from dedupe_queue_open() to
 * dedupe_queue_close(). Part of the phase (struct dedupe_phase, run_dedupe.h);
 * the open resets every field but the locks, which dedupe_phase_begin() sets
 * up.
 */
struct dedupe_queue {
	GThreadPool		*dedupe_pool;
	/*
	 * Address only: the happens-before token workers publish on when they
	 * finish, collected in dedupe_queue_close(). Deliberately not
	 * dedupe_pool, which that teardown clears out from under a worker's
	 * tail. See tsan.h.
	 */
	char			dedupe_pool_token;
	GMutex			producer_mutex;	/* guards the in-flight list + counts */
	GCond			producer_cond;	/* producer waits; workers/seal signal */
	/* Every batch from its seal to its reap, in seal order. */
	struct list_head	inflight_batches;
	unsigned int		inflight_count;
	/*
	 * The batch the producer is loading into, between dedupe_begin_batch()
	 * and dedupe_seal_batch(); NULL the rest of the time. Producer thread
	 * only; read by the L2 checks in free_batch() and dedupe_drain().
	 */
	struct dedupe_batch	*open_batch;
	/*
	 * Set when a reaped batch was cut short by a signal: from then on no
	 * batch moves the watermark, not even a later one that did finish,
	 * because a mark covers all batches before it and this one has groups
	 * left. Producer thread only.
	 */
	bool			watermark_frozen;
	/*
	 * Test hook (DUPEREMOVE_DEDUPE_DELAY_MS): hold each dedupe worker back
	 * so a batch is still in flight while the producer loads the next one.
	 * That is the ordering #227 needs - a reap has to land in the middle of
	 * a load - and on a test-sized tree a batch otherwise finishes long
	 * before the next load starts, so the window never opens. Read once on
	 * the producer thread in dedupe_queue_open(); unset in normal use, so
	 * this costs one predictable-branch load per group.
	 */
	useconds_t		dedupe_delay_us;
	/* Called on the producer thread when a batch (and all earlier ones)
	 * complete, to advance the durable watermarks. Provided by the caller
	 * of the phase, with its context. */
	dedupe_complete_fn	batch_complete_cb;
	void			*batch_complete_ctx;
	/* What the workers hand each group's dedupe (dedupe_plan.h). */
	struct dedupe_env	*env;
};

/* Reset the queue and start its pool of `nthreads` workers. */
void dedupe_queue_open(struct dedupe_queue *q,
		       dedupe_complete_fn on_complete,
		       void *on_complete_ctx,
		       struct dedupe_env *env, unsigned int nthreads);
/* Drain every in-flight batch, then tear the pool down. */
void dedupe_queue_close(struct dedupe_queue *q);

struct dedupe_batch *dedupe_queue_begin_batch(struct dedupe_queue *q,
					      struct dedupe_mark mark);
void dedupe_queue_seal_batch(struct dedupe_queue *q, struct dedupe_batch *b);
void dedupe_queue_await_slot(struct dedupe_queue *q);
void dedupe_queue_drain(struct dedupe_queue *q);

#endif	/* __DEDUPE_QUEUE_H__ */
