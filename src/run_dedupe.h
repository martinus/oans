#ifndef	__RUN_DEDUPE_H__
#define	__RUN_DEDUPE_H__

#include <stdbool.h>
#include <stdint.h>

struct results_tree;
struct dedupe_io_ops;
struct dedupe_sink_ops;

void print_dupes_table(struct results_tree *res, bool whole_file);

/*
 * Streaming dedupe phase (Stage 2). One thread pool serves the whole phase; the
 * caller is a bounded producer that loads batch i+1 while batch i dedupes.
 *
 * Lifecycle:
 *   dedupe_phase_begin(on_complete, &dedupe_io_sys, &dedupe_sink_hashfile,
 *                      io_threads);
 *   for each generation window (lo, hi]:
 *       dedupe_await_slot();                 // block until an in-flight slot frees
 *       batch = dedupe_begin_batch(hi);
 *       // load whole-file groups into dedupe_batch_files(batch), then:
 *       dedupe_push(batch, true);
 *       // load extent groups into dedupe_batch_extents(batch), then:
 *       dedupe_push(batch, false);
 *       dedupe_seal_batch(batch);            // enqueue + reap completed batches
 *   report = dedupe_phase_end();             // drain, tear down
 *   dedupe_report_print(&report, ...);       // the front end prints it
 *
 * on_complete(seq_hi) is called on the producer thread as each batch is reaped,
 * in generation order, to advance the durable dedupe_seq. All the batch calls
 * must happen on the single producer thread.
 */
struct dedupe_batch;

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
	/* Destinations not deduped, by cause, and those already shared. */
	uint64_t	dest_changed;	/* changed since the scan */
	uint64_t	dest_differs;	/* kernel byte-compare mismatch */
	uint64_t	dest_errors;	/* failed */
	uint64_t	dest_already_shared;
	/* Groups loaded with fewer than two members (a -v line). */
	uint64_t	single_groups_skipped;
};

/*
 * What a worker reports to the hashfile, as rows: the workers make no SQL call
 * and take no hashfile lock themselves. The phase takes the table in
 * dedupe_phase_begin(), like the dedupe_io_ops; oans passes
 * dedupe_sink_hashfile (dedupe_load.h), the unit suite a recorder.
 */

/* One member of a deduped group. */
struct dedupe_sink_row {
	int64_t		fileid;
	uint64_t	loff;	/* extent groups: the extent's logical offset */
	uint64_t	poff;	/* and its physical offset, rescanned after */
};

/* A deduped group's update, members in the group's order. */
struct dedupe_sink_group {
	/*
	 * Whole-file: drop every row's extent hashes (only fileid is read):
	 * the kernel may have remapped them. Extent: store each row's rescanned
	 * poff; a member whose rescan failed has no row.
	 */
	bool				whole_file;
	unsigned int			n;
	const struct dedupe_sink_row	*rows;
	/*
	 * Called once the sink holds its write lock, before it writes: the
	 * worker's progress line turns from "wait lock" to "commit" there.
	 */
	void				(*locked)(void *ctx);
	void				*ctx;
};

struct dedupe_sink_ops {
	/* A member is gone (ENOENT at open): forget its file. */
	void	(*remove_file)(void *arg, const char *filename);
	/*
	 * One group, after its dedupe: called with the group's rows, every one
	 * of them, even none. Takes the write lock, calls g->locked, applies
	 * the rows in one transaction, unlocks.
	 */
	void	(*commit_group)(void *arg, const struct dedupe_sink_group *g);
	void	*arg;
};

/*
 * Resets every counter of the phase, so each phase reports only its own. `io`
 * carries every system call the workers make on the files (dedupe_io.h):
 * dedupe_io_sys, or a unit test's in-memory filesystem. `sink` takes what they
 * report to the hashfile (above). `nthreads` sizes the pool (--io-threads,
 * resolved by the front end before the config froze).
 */
void dedupe_phase_begin(void (*on_complete)(unsigned int seq_hi),
			const struct dedupe_io_ops *io,
			const struct dedupe_sink_ops *sink,
			unsigned int nthreads);
struct dedupe_report dedupe_phase_end(void);

void dedupe_await_slot(void);
/* Wait for every sealed batch to complete + reap. Only for the block-hash
 * search, which walks the global filerec list; see run_dedupe.c. */
void dedupe_drain(void);
struct dedupe_batch *dedupe_begin_batch(unsigned int seq_hi);
struct results_tree *dedupe_batch_files(struct dedupe_batch *b);
struct results_tree *dedupe_batch_extents(struct dedupe_batch *b);
void dedupe_push(struct dedupe_batch *b, bool whole_file);
void dedupe_seal_batch(struct dedupe_batch *b);

#endif	/* __RUN_DEDUPE_H__ */
