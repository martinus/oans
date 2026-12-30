#ifndef	__RUN_DEDUPE_H__
#define	__RUN_DEDUPE_H__

#include <stdbool.h>
#include <stdint.h>

#include "dedupe_plan.h"
#include "dedupe_queue.h"
#include "dedupe_sink.h"

struct results_tree;
struct dedupe_io_ops;

void print_dupes_table(struct results_tree *res, bool whole_file);

/*
 * Streaming dedupe phase (Stage 2). One thread pool serves the whole phase; the
 * caller is a bounded producer that loads batch i+1 while batch i dedupes.
 *
 * Lifecycle:
 *   struct dedupe_phase ph = {0};
 *   sink = dedupe_sink_hashfile(&hs, db);
 *   dedupe_phase_begin(&ph, on_complete, ctx, &dedupe_io_sys, &sink, dedupe_threads);
 *   for each chunk of whole-file groups, then each generation window (lo, hi]:
 *       dedupe_await_slot(&ph);              // block until an in-flight slot frees
 *       batch = dedupe_begin_batch(&ph, mark);
 *       // load whole-file groups into dedupe_batch_files(batch), then:
 *       dedupe_push(&ph, batch, true);
 *       // or extent groups into dedupe_batch_extents(batch), then:
 *       dedupe_push(&ph, batch, false);
 *       // dedupe_batch_set_mark() if the load decides how far it got
 *       dedupe_seal_batch(&ph, batch);       // enqueue + reap completed batches
 *   report = dedupe_phase_end(&ph);          // drain, tear down
 *   dedupe_sink_hashfile_end(&hs);           // commit, stop the sink's timer
 *   dedupe_report_print(&report, ...);       // the front end prints it
 *
 * on_complete(ctx, mark) is called on the producer thread as each batch is
 * reaped, in the order they were sealed, to advance the durable watermarks. All
 * the batch calls must happen on the single producer thread.
 */

/*
 * Everything one dedupe phase keeps between dedupe_phase_begin() and
 * dedupe_phase_end(), owned by the caller (stream_duplicates() in
 * dedupe_driver.c) and passed to every call below. Only run_dedupe.c touches
 * the fields. begin resets every field, so a second phase on one struct starts
 * from zero.
 */
struct dedupe_phase {
	/* What each group's dedupe reads and counts (dedupe_plan.h). */
	struct dedupe_env	env;
	/*
	 * Groups push_results() found with fewer than two members, over the
	 * phase. Producer thread only. One -v line at the end instead of one
	 * line per group: the loaders are not meant to produce them, and when
	 * the whole-file one did (a window holding only a group's target) a
	 * first scan printed thousands.
	 */
	unsigned long long	single_groups_skipped;
	/* The pool and the batches in flight (dedupe_queue.h). */
	struct dedupe_queue	queue;
};

/*
 * What a finished phase hands the front end: every figure of the end-of-dedupe
 * summary, the run_history record and the --progress=json done event. The
 * phase prints none of it.
 */
struct dedupe_report {
	uint64_t	groups;		/* groups whose worker ran to the end */
	uint64_t	reclaimed;	/* space freed (#187), logical bytes */
	/* Fiemap "net change in shared extents": a diagnostic, ~2x for pairs. */
	uint64_t	net_shared;
	/* net_shared was measured (stdout not a tty), so print it; else 0. */
	bool		net_shared_measured;
	/* Destinations the kernel deduped (at least partly), once per group. */
	uint64_t	dest_deduped;
	/* Destinations not deduped, by cause, and those already shared. */
	uint64_t	dest_changed;	/* changed since the scan */
	uint64_t	dest_differs;	/* kernel byte-compare mismatch */
	uint64_t	dest_errors;	/* failed */
	uint64_t	dest_already_shared;
	/* Groups loaded with fewer than two members (a -v line). */
	uint64_t	single_groups_skipped;
};

/*
 * Resets every counter of the phase, so each phase reports only its own. `io`
 * carries every system call the workers make on the files (dedupe_io.h):
 * dedupe_io_sys, or a unit test's in-memory filesystem. `sink` takes what they
 * report to the hashfile (dedupe_sink.h). `nthreads` sizes the pool
 * (--dedupe-threads, resolved by the front end before the config froze).
 */
void dedupe_phase_begin(struct dedupe_phase *ph,
			dedupe_complete_fn on_complete,
			void *on_complete_ctx,
			const struct dedupe_io_ops *io,
			const struct dedupe_sink_ops *sink,
			unsigned int nthreads);
struct dedupe_report dedupe_phase_end(struct dedupe_phase *ph);

void dedupe_await_slot(struct dedupe_phase *ph);
/* Wait for every sealed batch to complete + reap. Only for the block-hash
 * search, whose sources must not move meanwhile; see dedupe_queue.c. */
void dedupe_drain(struct dedupe_phase *ph);
struct dedupe_batch *dedupe_begin_batch(struct dedupe_phase *ph,
				       struct dedupe_mark mark);
/* Before the seal: how far the phase is with this batch, when only its load
 * told. */
void dedupe_batch_set_mark(struct dedupe_batch *b, struct dedupe_mark mark);
struct results_tree *dedupe_batch_files(struct dedupe_batch *b);
struct results_tree *dedupe_batch_extents(struct dedupe_batch *b);
void dedupe_push(struct dedupe_phase *ph, struct dedupe_batch *b,
		 bool whole_file);
void dedupe_seal_batch(struct dedupe_phase *ph, struct dedupe_batch *b);

#endif	/* __RUN_DEDUPE_H__ */
