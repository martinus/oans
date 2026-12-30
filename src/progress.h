#ifndef	__PROGRESS_H__
#define	__PROGRESS_H__

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdarg.h>	/* va_list, for progress_log_sink() */
#include <stdio.h>	/* FILE, for progress_log_sink() */

#include "glib.h"

enum pscan_thread_status {
	thread_idle,
	thread_mapping,		/* "mapping:" - setup before the first byte: open + do_fiemap */
	thread_scanning,
	thread_waiting_lock,
	thread_committing,
	thread_deduping,
};

struct pscan_thread {
	/* Thread id owning this struct */
	pid_t				tid;

	/* Tracks data for the entire thread lifetime */
	/* Summed by the progress thread while their owning worker updates them
	 * (progress_sum_scanned()), so they are atomic rather than plain. Per-file
	 * granularity, so the default ordering costs nothing measurable. */
	_Atomic uint64_t		total_scanned_files;
	_Atomic uint64_t		total_scanned_bytes;

	/* Tracks data for the file currently being processed. Read by the
	 * progress thread while the owning worker updates them, hence atomic;
	 * updated per read chunk at worst, so the ordering costs nothing next to
	 * the I/O. file_path is a string and cannot be atomic - it is written
	 * via pscan_set_file() under the same mutex the renderer reads it. */
	_Atomic uint64_t		file_scanned_bytes;
	_Atomic uint64_t		file_total_bytes;
	char				file_path[PATH_MAX + 1];

	/* Workers advance this outside the progress mutex as they work, while
	 * the renderer reads it every redraw - hence atomic. The idle/claim
	 * handoff itself is ordered by the mutex, not by this field. */
	_Atomic enum pscan_thread_status	status;

	/* Monotonic us at which this slot's worker started waiting for its next
	 * unit of work, or 0 while it has work. Set by the worker, read by the
	 * renderer every redraw - hence atomic. See pscan_slot_waiting(). */
	_Atomic gint64			waiting_since;
};

void pscan_finish_listing(void);

/* Copy a path into a fixed status-line buffer (NUL-terminated; a path too long
 * for it keeps its head and basename around a single "…", the same elision the
 * renderer applies at terminal width). Display only. */
void progress_copy_path(char *dst, size_t cap, const char *src);

/*
 * Enable machine-readable progress: the progress thread streams newline-delimited
 * JSON to stderr (~1/s) instead of drawing the ANSI block, on a tty or not.
 * stdout is left untouched. Call once before pscan_run().
 */
void progress_set_json(bool on);

/*
 * Emit the terminal {"event":"done", ...} line (no-op unless JSON is enabled):
 * the last thing a run prints, once, however it ended. `exit_status` is what
 * the process exits with.
 */
void pscan_json_done(uint64_t files_scanned, uint64_t groups,
		     uint64_t reclaimed, int exit_status);

/*
 * Set the storage class for the scan ETA's per-file work weight (rotational
 * disks carry a much larger per-file seek cost). Call before the scan; defaults
 * to non-rotational.
 */
void pscan_set_storage_rotational(bool rotational);

/* The per-file work weight (bytes) currently used by the scan ETA. */
uint64_t pscan_eta_file_weight(void);

/* Used to increment the global todo list */
void pscan_set_progress(uint64_t added_files, uint64_t added_bytes);

/* Count one file visited by the listing walk (scanned or skipped as up-to-date). */
void pscan_examined(void);
uint64_t pscan_files_scanned(void);

/*
 * Setup the pty and start the progress thread
 * The thread will run until the scan is done, that is:
 * - the listing is completed - pscan_finish_listing() has been called
 * - the sum of all threads progresses equals to the global totals
 */
void pscan_run(void);

/*
 * Wait for the scan progress thread to finish. When `continues` is true a live
 * dedupe phase will keep drawing the same on-screen block, so the worker block
 * is left in place (refreshed to show hashing ticked) instead of being wiped -
 * the worker list never blinks away and nothing is stranded above the dedupe
 * view. When false (print-only / non-tty / -v) the live area is wiped clean.
 */
void pscan_join(bool continues);

/*
 * Per-work-item reset for the churning dedupe pool: finish the current file's
 * accounting (total_scanned_files++, total_scanned_bytes fed up to the file
 * size in case it shrank) and park the slot idle. Equivalent to
 * pscan_finish_file() followed by pscan_slot_idle(); persistent csum workers
 * use those two directly instead so they don't flash idle between files.
 */
void pscan_reset_thread(struct pscan_thread **progress);

/*
 * For a persistently-held slot (one kept by a long-lived worker across many
 * files, rather than re-claimed per file): pscan_finish_file() does the per-file
 * byte/count accounting without going idle, so no "idle" flashes between files;
 * pscan_slot_idle() parks the slot when the worker finally runs out of work.
 */
void pscan_finish_file(struct pscan_thread **progress);
void pscan_slot_idle(struct pscan_thread *slot);

/*
 * pscan_finish_file() in two halves, for a csum worker that writes a finished
 * file's rows later, with others (scan_hash.c's batch): the byte accounting
 * when its hashing ends, and the file count once its rows are written.
 */
void pscan_finish_file_bytes(struct pscan_thread *slot);
void pscan_files_done(struct pscan_thread *slot, unsigned int n);

/*
 * Bracket a persistently-held slot's wait for its next unit of work. Such a
 * slot keeps showing the last file's status between files, which is right for
 * the microsecond gap between two small files and a lie once the worker is
 * starved (the walk is the bottleneck, or nearly everything is up to date).
 * The worker just publishes when the wait started; the renderer decides when
 * that has gone on long enough to draw the line as idle instead. One atomic
 * store (plus a clock read on the `true` side), so it is cheap enough for the
 * per-file path. Returns the time it read, also without a slot, for the
 * caller's own deadline; 0 on the `false` side.
 */
gint64 pscan_slot_waiting(struct pscan_thread *slot, bool waiting);

/*
 * For the DUPEREMOVE_HASH_AWAIT_FRAME hook: block until the printer thread has
 * drawn a frame that shows what the caller stored in its slot before the
 * call, or `timeout_ms` passed. Returns at once, false, when no printer draws
 * frames (-q, --progress=json); true once a frame was drawn.
 */
bool pscan_await_frame(unsigned int timeout_ms);

/*
 * The log sink (log.h) that prints above the live progress block, which owns
 * the bottom of the screen. main() installs it with log_set_sink(); everything
 * then prints through the dprintf/vprintf/qprintf/eprintf macros, never by
 * calling this. One call per whole line; see progress_printer.c for why.
 */
void progress_log_sink(FILE *stream, const char *fmt, va_list args);

/*
 * Dedupe-phase status. Reuses the same reserved screen area, per-thread lines
 * and totals block as the scan, so both phases look alike. The counters are
 * always maintained (they feed the final summary); the live display only runs
 * on a tty and outside -q/-v.
 *
 * The displayed total is max(estimated, queued-so-far) and the percentage is
 * capped at 99% - the estimate is deliberately fuzzy (see
 * dbfile_count_dupe_groups()), and a bar pinned at 100% while work continues
 * is worse than one that finishes from 99%.
 *
 * `workers` is the dedupe pool's thread count: the block's thread header and
 * rows cover that many slots in this phase, not the scan's (an SSD scan leaves 32
 * beside an 8-thread pool).
 */
void pdedupe_begin(unsigned int batches, unsigned int workers);
void pdedupe_end(void);
/* End a block that no phase will end, and show the cursor again. Idempotent. */
void progress_abandon(void);

/*
 * Update the fuzzy group-count estimate after pdedupe_begin(). Lets the phase
 * start (and its live block) before the potentially-slow count runs, so the
 * count happens with the dedupe status ("analyzing duplicates") live under the
 * bar rather than as a stale message printed beforehand.
 */
void pdedupe_set_estimate(uint64_t estimated_groups);

/* Starting generation window cur (1-based) of the batches passed to begin; the
 * whole-file pass before the first has none, and shows no "batch x/y". */
void pdedupe_set_batch(unsigned int cur);

/*
 * What the phase is doing right now ("loading identical files", ...): shown on
 * the status line so the pauses between dedupes are explained. Must be a
 * string literal / static string.
 */
void pdedupe_set_activity(const char *activity);

/* A group was pushed to / finished by the dedupe pool. */
void pdedupe_add_queued(uint64_t ngroups);
void pdedupe_group_done(uint64_t net_shared_bytes);

/*
 * Correct the phase's "Reclaimed" by storage found freed and storage counted
 * so earlier that is in use after all. The caller makes the calls one at a
 * time, or the figure could pass below zero.
 */
void pdedupe_add_reclaimed(uint64_t added, uint64_t removed);

/*
 * Byte-weighted progress for the dedupe bar. The total is the kernel byte-verify
 * volume the phase will do (de_len*(de_num_dupes-1) per group), computed exactly
 * up front by SQL (pdedupe_set_work_total) and ticked as ioctl rounds complete
 * (pdedupe_add_work_done), with a settle-up lump for skipped work. Groups that
 * the block-hash search discovers mid-phase are not in the upfront total; each is
 * added via pdedupe_add_pushed_work at push time and the renderer clamps the
 * total up to that running sum.
 *
 * One group counts for at most PDEDUPE_GROUP_WORK_MAX (1 PiB): only sparse
 * files are longer, their holes cost nothing, and the sums stay far from 2^64.
 */
#define	PDEDUPE_GROUP_WORK_MAX	1125899906842624
void pdedupe_set_work_total(uint64_t bytes);
void pdedupe_add_work_done(uint64_t bytes);
void pdedupe_add_pushed_work(uint64_t bytes);

/*
 * Claim a per-thread display line for one unit of work (file scan / dedupe
 * group) and mark it with `status`; point it at the work with
 * pscan_set_file(). Release it with pscan_reset_thread(). Claim per work item,
 * not per OS thread: pool threads get reaped and respawned, which would strand
 * dead threads' lines and grow the display unboundedly.
 */
struct pscan_thread *pscan_claim_slot(pid_t tid,
				      enum pscan_thread_status status);
/* Claim a slot already pointed at `path` and `total` bytes, in one step. */
struct pscan_thread *pscan_claim_slot_for(pid_t tid,
					  enum pscan_thread_status status,
					  const char *path, uint64_t total);

/*
 * Point a claimed slot at the work it is now doing: copy the display path and
 * set the byte total, resetting progress to zero. Takes the progress mutex, so
 * the renderer never reads a half-written path out from under the worker.
 */
void pscan_set_file(struct pscan_thread *slot, const char *path,
		    uint64_t total_bytes);

/*
 * Read back the accumulated totals (for the end-of-run summary). reclaimed is
 * the storage the run freed (account_freed(), dedupe_plan.c); net_shared is the fiemap
 * "net change in shared extents" diagnostic and may be NULL if not needed.
 */
void pdedupe_counters(uint64_t *groups, uint64_t *reclaimed, uint64_t *net_shared);

/*
 * Start the "extent search" progress thread
 * The thread will run until the search is done, that is when we
 * processed all filerecs
 */
void psearch_run(uint64_t num_filerecs);

/*
 * Wait for the progress thread to finish
 */
void psearch_join(void);

/*
 * extent search: update the number of processed filerecs
 */
void psearch_update_processed_count(unsigned int processed);

#endif	/* __PROGRESS_H__ */
