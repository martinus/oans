/*
 * run_dedupe.c
 *
 * The streaming dedupe phase: its bookkeeping, the push of each batch's groups
 * to the worker pool (dedupe_queue.c), and the figures it reports.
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
#include <stdatomic.h>

#include <glib.h>

#include "rbtree.h"
#include "list.h"
#include "csum.h"
#include "filerec.h"
#include "results-tree.h"
#include "util.h"
#include "term.h"
#include "progress.h"
#include "debug.h"
#include "threads.h"
#include "ownership.h"

#include "dedupe_sink.h"
#include "dedupe_plan.h"
#include "dedupe_queue.h"
#include "run_dedupe.h"

/*
 * Everything one dedupe phase keeps between dedupe_phase_begin() and
 * dedupe_phase_end(). One instance: a process runs one phase at a time, and
 * begin resets every field but the locks, so a second phase starts from zero.
 */
static struct dedupe_phase {
	/* What each group's dedupe reads and counts (dedupe_plan.h). */
	struct dedupe_env	env;
	/*
	 * Groups push_results() found with fewer than two members, over the
	 * phase. Producer thread only. One -v line at the end instead of one
	 * line per group: the loaders are not meant to produce them, and when
	 * GET_DUPLICATE_FILES did (a window holding only a group's target) a
	 * first scan printed thousands.
	 */
	unsigned long long	single_groups_skipped;
	/* The pool and the batches in flight (dedupe_queue.h). */
	struct dedupe_queue	queue;
} phase = {
	.queue = {
		.inflight_batches = LIST_HEAD_INIT(phase.queue.inflight_batches),
	},
};


void print_dupes_table(struct results_tree *res, bool whole_file)
{
	struct rb_root *root = &res->root;
	struct rb_node *node = rb_first(root);
	struct dupe_extents *dext;
	struct extent *extent;
	char *kind;
	char id[DIGEST_SHORT_HEX];

	if (whole_file)
		kind = "files";
	else
		kind = "extents";

	if (quiet || res->num_dupes == 0)
		return;

	log_printf(stdout, "Simple read and compare of file data found %u "
		   "instances of %s that might benefit from deduplication.\n",
		   res->num_dupes, kind);

	while (1) {
		if (node == NULL)
			break;

		dext = rb_entry(node, struct dupe_extents, de_node);
		digest_to_hex(id, dext->de_hash, DIGEST_SHORT_LEN);

		log_printf(stdout, "Showing %u identical %s of length %s with "
			   "id %s\n", dext->de_num_dupes, kind,
			   pretty_size(dext->de_len), id);
		log_printf(stdout, "Start\t\tFilename\n");
		list_for_each_entry(extent, &dext->de_extents, e_list) {
			/*
			 * Sized to the whole escaped name rather than a fixed
			 * buffer: a path may exceed PATH_MAX (#117), and this
			 * report is what a user feeds back to -R - truncating
			 * one to a valid-looking parent directory made two
			 * distinct members of a group print identically.
			 */
			declare_display_path(name, extent->e_file->filename);

			log_printf(stdout, "%s\t\"%s\"\n",
				   pretty_size(extent->e_loff), name);
		}

		node = rb_next(node);
	}
}

/*
 * The kernel byte-verifies group length times (copies - 1), so that product
 * is the work a group costs. Largest first (longest-processing-time
 * scheduling): a giant group started early runs concurrently with everything
 * else, instead of alone at the tail of the pass while the other workers
 * sit idle.
 */
static int cmp_dext_work(const void *pa, const void *pb)
{
	const struct dupe_extents *a = *(const struct dupe_extents **)pa;
	const struct dupe_extents *b = *(const struct dupe_extents **)pb;
	uint64_t wa = dext_work(a);
	uint64_t wb = dext_work(b);

	return wa > wb ? -1 : wa < wb ? 1 : 0;
}

/*
 * The producer's read of a group: one it has not pushed (L1). A pushed group is
 * its worker's, which may already have freed it.
 */
static inline struct dupe_extents *producer_dext(struct dupe_extents *dext)
{
	ownership_check(dext->de_owner == DEXT_PRODUCER,
			"L1: the producer reads no group it pushed");
	return dext;
}

/*
 * Hold one lifetime ref on every filerec this tree references (released when the
 * batch is reaped), then LPT-sort the groups and push one work item each. The
 * tree is stable here: this runs on the producer thread before any of this
 * batch's items can be dequeued. Errors are fatal.
 */
static void push_results(struct dedupe_batch *batch, struct results_tree *res,
			 bool whole_file)
{
	struct rb_node *node;
	struct dupe_extents *dext;
	struct extent *extent;
	_cleanup_(freep) struct dupe_extents **sorted = NULL;
	unsigned int nr = 0, i;

	sorted = malloc((size_t)res->num_dupes * sizeof(*sorted));
	abort_on(!sorted);	/* OOM: the whole program is out of memory */

	/*
	 * One walk: hold a ref on every filerec the tree references (all dexts -
	 * free_results_tree frees them all at reap), and collect the >=2-member
	 * groups to sort and push.
	 */
	for (node = rb_first(&res->root); node; node = rb_next(node)) {
		dext = producer_dext(rb_entry(node, struct dupe_extents,
					      de_node));

		list_for_each_entry(extent, &dext->de_extents, e_list) {
			filerec_get(extent->e_file);
			g_ptr_array_add(batch->held, extent->e_file);
		}

		/*
		 * Nothing to dedupe, and nothing to settle on the progress bar:
		 * dext_work() is 0 at one member, and the upfront total counts
		 * groups, never a window's share of one.
		 */
		if (dext->de_num_dupes < 2) {
			dprintf("Skipping extent - insufficient duplicates (%u)\n",
				dext->de_num_dupes);
			phase.single_groups_skipped++;
			continue;
		}
		if (nr < res->num_dupes)	/* nr > num_dupes can't happen */
			sorted[nr++] = dext;
	}

	qsort(sorted, nr, sizeof(*sorted), cmp_dext_work);

	for (i = 0; i < nr; i++) {
		struct dedupe_work_item *item = malloc(sizeof(*item));
		/*
		 * The group's byte work, captured BEFORE the push: the moment
		 * the item is in the pool a worker owns the dext and can free
		 * it (an already-shared group is cleaned and freed in
		 * microseconds), so sorted[i] must not be dereferenced after
		 * g_thread_pool_push(). Reading it afterwards once fed
		 * len * (0 - 1) from a freed dext into the pushed-work total,
		 * blowing the progress denominator up to ~2^59 (a frozen bar
		 * and a multi-thousand-year ETA).
		 */
		uint64_t w0 = dext_work(producer_dext(sorted[i]));

		/* A single group can't verify a pebibyte; a value this big is
		 * a corrupt dext, not work. (The freed-dext read this guards
		 * against fed len * (0 - 1): 128 MiB * (2^32 - 1) ~= 2^59, so
		 * the cap must sit well below that.) */
		abort_on(w0 > 1ULL << 50);

		abort_on(!item);	/* OOM */
		item->dext = sorted[i];
		item->batch = batch;
		item->whole_file = whole_file;

		/*
		 * Reserve the slot before the push so a fast worker can't drive
		 * outstanding to 0 (and race completion) before its item is
		 * counted. Completion is still gated on the seal, so the
		 * count only matters once the producer has sealed the batch.
		 */
		atomic_fetch_add(&batch->outstanding, 1);
#ifdef OANS_OWNERSHIP_CHECKS
		/* The worker's from here on: the pool may run it at once. */
		sorted[i]->de_owner = DEXT_WORKER;
#endif
		pool_push(phase.queue.dedupe_pool, item);
		pdedupe_add_queued(1);
		/* Byte analog of add_queued: lets the renderer clamp the total
		 * up for block-hash-discovered groups not in the upfront sum. */
		pdedupe_add_pushed_work(w0);
	}
}

struct results_tree *dedupe_batch_files(struct dedupe_batch *b)
{
	return &b->res_files;
}

struct results_tree *dedupe_batch_extents(struct dedupe_batch *b)
{
	return &b->res_extents;
}

void dedupe_push(struct dedupe_batch *b, bool whole_file)
{
	struct results_tree *res = whole_file ? &b->res_files : &b->res_extents;

	pdedupe_set_activity(whole_file ? "deduplicating identical files"
					: "deduplicating duplicate extents");

	/* The pre-dedupe listing is a wall of text; show it only with -v. */
	if (verbose)
		print_dupes_table(res, whole_file);

	if (RB_EMPTY_ROOT(&res->root))
		return;

	atomic_store_explicit(&phase.env.leading_spaces,
			      num_digits(atomic_fetch_add_explicit(
				      &phase.env.total_dedupe_passes,
				      res->num_dupes,
				      memory_order_relaxed) + res->num_dupes),
			      memory_order_relaxed);

	push_results(b, res, whole_file);
}

/* run_dedupe.h's batch calls, on the phase's one queue (dedupe_queue.c). */
struct dedupe_batch *dedupe_begin_batch(unsigned int seq_hi)
{
	return dedupe_queue_begin_batch(&phase.queue, seq_hi);
}

void dedupe_seal_batch(struct dedupe_batch *b)
{
	dedupe_queue_seal_batch(&phase.queue, b);
}

void dedupe_await_slot(void)
{
	dedupe_queue_await_slot(&phase.queue);
}

void dedupe_drain(void)
{
	dedupe_queue_drain(&phase.queue);
}

/*
 * Open the streaming dedupe phase: one pool for the whole phase. on_complete is
 * invoked (producer thread) as each batch is reaped, in generation order, to
 * advance the durable dedupe_seq watermark.
 */
void dedupe_phase_begin(void (*on_complete)(void *ctx, unsigned int seq_hi),
			void *on_complete_ctx,
			const struct dedupe_io_ops *io,
			const struct dedupe_sink_ops *sink,
			unsigned int nthreads)
{
	/*
	 * Every field but the locks, before any worker exists: a second phase
	 * in one process (the unit suite, a future multi-run) must not report
	 * the first one's counts.
	 */
	phase.env.io = io;
	phase.env.sink = sink;
	/* The report carries this as net_shared_measured, and the printer
	 * prints the net-change line on it: this gates the fiemap work that
	 * produces net_shared, so reporting it without computing it would
	 * print a hard 0. */
	phase.env.report_net_shared = !isatty(STDOUT_FILENO);
	phase.env.curr_dedupe_pass = 0;
	phase.env.total_dedupe_passes = 0;
	phase.env.leading_spaces = 0;
	phase.env.tally.dest_changed = 0;
	phase.env.tally.dest_differs = 0;
	phase.env.tally.dest_errors = 0;
	phase.env.tally.dest_already_shared = 0;
	phase.single_groups_skipped = 0;

	dedupe_queue_open(&phase.queue, on_complete, on_complete_ctx,
			  &phase.env, nthreads);
}

/*
 * Close the dedupe phase: drain every in-flight batch (reaping in generation
 * order so the watermark lands on the last completed generation), tear down the
 * pool, and return the figures for one summary spanning the whole phase. This
 * prints nothing; the front end prints the report (dedupe_report_print()).
 */
struct dedupe_report dedupe_phase_end(void)
{
	struct dedupe_report r = { 0 };

	dedupe_queue_close(&phase.queue);

	/* Every batch was reaped, and with it every ref. */
	filerec_check_unreferenced();

	pdedupe_end();
	pdedupe_counters(&r.groups, &r.reclaimed, &r.net_shared);
	/* Read after the pool joined: every worker's increments are in. */
	r.dest_changed = phase.env.tally.dest_changed;
	r.dest_differs = phase.env.tally.dest_differs;
	r.dest_errors = phase.env.tally.dest_errors;
	r.dest_already_shared = phase.env.tally.dest_already_shared;
	r.single_groups_skipped = phase.single_groups_skipped;
	r.net_shared_measured = phase.env.report_net_shared;
	return r;
}
