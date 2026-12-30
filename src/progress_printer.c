/*
 * progress_printer.c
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
 */

/*
 * The printer thread that draws the progress (progress_tty.c) or streams it
 * (progress_json.c), the phase starts and ends that run it, and the log sink
 * that prints above the live block. The public entry points bind the one
 * state (`pstate`); everything below them takes it as an argument.
 */
#include <stdatomic.h>
#include <unistd.h>

#include "debug.h"
#include "progress.h"
#include "progress_int.h"

static void printer_start(struct progress_state *ps, GThreadFunc fn)
{
	ps->printer.running = true;
	/* aborts on failure */
	ps->printer.thread = g_thread_new("progress_printer", fn, ps);
}

static void printer_stop(struct progress_state *ps)
{
	if (!ps->printer.thread)
		return;
	g_mutex_lock(&ps->printer.mutex);
	ps->printer.running = false;
	g_cond_signal(&ps->printer.cond);
	g_mutex_unlock(&ps->printer.mutex);
	g_thread_join(ps->printer.thread);
	ps->printer.thread = NULL;
}

/*
 * The printer thread's pause between frames: `ms`, or until printer_stop().
 * A usleep() here held every stop for the rest of the pause: 591 ms of the
 * main thread in g_thread_join() at the end of a piped -r run.
 */
static void printer_wait(struct progress_state *ps, unsigned int ms)
{
	gint64 end = g_get_monotonic_time() + (gint64)ms * G_TIME_SPAN_MILLISECOND;

	g_mutex_lock(&ps->printer.mutex);
	/* A wake that is not the stop (spurious) waits on to the same end. */
	while (ps->printer.running &&
	       g_cond_wait_until(&ps->printer.cond, &ps->printer.mutex, end))
		;
	g_mutex_unlock(&ps->printer.mutex);
}

/* The printer thread drew a frame: wake frame_wait(). Under scan.mutex. */
static void frame_drawn(struct progress_state *ps)
{
	ps->term.frames++;
	g_cond_broadcast(&ps->term.frame_cond);
}

/*
 * Wait until the printer thread has drawn a frame that began after this call,
 * or `timeout_ms` passed; at once if no printer draws frames (none runs, or
 * --progress=json). A frame renders under scan.mutex, so it shows whatever the
 * caller stored before the call. True if a frame was drawn in time.
 */
static bool frame_wait(struct progress_state *ps, unsigned int timeout_ms)
{
	gint64 end = g_get_monotonic_time() +
		     (gint64)timeout_ms * G_TIME_SPAN_MILLISECOND;
	uint64_t seen;
	bool drawn;

	if (!ps->printer.running || ps->json)
		return false;
	g_mutex_lock(&ps->scan.mutex);
	seen = ps->term.frames;
	while (ps->term.frames == seen &&
	       g_cond_wait_until(&ps->term.frame_cond, &ps->scan.mutex, end))
		;
	drawn = ps->term.frames != seen;
	g_mutex_unlock(&ps->scan.mutex);
	return drawn;
}

bool pscan_await_frame(unsigned int timeout_ms)
{
	return frame_wait(&pstate, timeout_ms);
}

static void *pscan_progress_thread(void *p)
{
	struct progress_state *ps = p;
	gint64 json_last = 0;	/* monotonic us of the last JSON emit */
	enum jphase json_last_phase = -1;

	do {
		if (ps->json) {
			gint64 now = g_get_monotonic_time();
			enum jphase phase = progress_json_phase(ps);

			/* Emit ~1/s, but always right away on a phase change so every
			 * phase is reported even on a fast run. The sums are refreshed
			 * only for the emit that reads them: ticking them every 100ms
			 * took scan.mutex - which every worker contends for - to
			 * produce a value that was overwritten unused nine times out of
			 * ten, and never read at all outside the hashing phase. */
			if (phase != json_last_phase || now - json_last >= 1000000) {
				if (phase == JP_HASH) {
					g_mutex_lock(&ps->scan.mutex);
					progress_sum_scanned(ps);
					g_mutex_unlock(&ps->scan.mutex);
				}
				progress_json_emit(ps, phase);
				json_last = now;
				json_last_phase = phase;
			}
			printer_wait(ps, REDRAW_MS);
			continue;
		}

		progress_tty_measure(ps);

		g_mutex_lock(&ps->scan.mutex);
		progress_tty_render(ps);
		frame_drawn(ps);
		g_mutex_unlock(&ps->scan.mutex);

		ps->term.spin_frame++;	/* advance every spinner + the indeterminate bar */

		/* Do not waste too much cpu */
		printer_wait(ps, ps->term.tty ? REDRAW_MS : REDRAW_LOG_MS);
	} while (ps->printer.running);

	return NULL;
}

void pscan_run(void)
{
	struct progress_state *ps = &pstate;

	ps->term.tty = isatty(STDOUT_FILENO);

	/* Scanning and hashing run together from the start; dedupe follows. */
	progress_stage_set(ps, STAGE_SCAN, ST_RUNNING);
	progress_stage_set(ps, STAGE_HASH, ST_RUNNING);
	progress_stage_set(ps, STAGE_DEDUPE, ST_PENDING);
	progress_stage_set(ps, STAGE_DONE, ST_PENDING);
	ps->term.spin_frame = 0;
	ps->scan.files_examined = 0;	/* cumulative walk count, climbs to the total */
	progress_tty_summary_reset(ps);	/* no average from an earlier phase */

	if (ps->term.tty && !ps->json) {
		progress_cursor_hide(ps);
		/*
		 * The relative-redraw model self-manages: the next render draws
		 * the block at the current cursor, and later ones move up
		 * drawn_lines to redraw in place. Just declare "no block drawn yet".
		 */
		ps->term.drawn_lines = 0;
	}

	printer_start(ps, pscan_progress_thread);
}

void pscan_join(bool continues)
{
	struct progress_state *ps = &pstate;

	printer_stop(ps);

	/* The listing is done (STAGE_SCAN) and the csum pool has drained. */
	progress_stage_set(ps, STAGE_HASH, ST_DONE);

	/*
	 * JSON mode draws no block: nothing to leave or wipe. One last hashing
	 * record has the settled totals, as pdedupe_end() does for its phase:
	 * at the printer's ~1/s a fast run's last one showed mid-phase figures.
	 * Then release the scan slots (the dedupe phase re-claims its own).
	 */
	if (ps->json) {
		progress_sum_scanned(ps);
		progress_json_emit(ps, JP_HASH);
		pscan_free_threads(ps);
		return;
	}

	if (continues) {
		/*
		 * A live dedupe phase will keep drawing this same block, so leave
		 * it in place - workers and all - and just refresh it once so
		 * hashing shows ticked. The refresh also settles the bar: the
		 * printer stops the moment the producer says so, which can be
		 * mid-tick. Nothing is wiped or stranded above the dedupe view,
		 * and the worker list never blinks away. Threads, drawn_lines and
		 * the hidden cursor are kept for the dedupe phase (it reuses the
		 * now-idle slots and redraws over this block).
		 *
		 * The thread header shows this frame's drained slots, not the average
		 * of the hashing just finished: one step would move it a tenth
		 * of the way, and the frame stays up under "✔ hashing".
		 */
		progress_tty_summary_reset(ps);
		g_mutex_lock(&ps->scan.mutex);
		progress_tty_render(ps);
		g_mutex_unlock(&ps->scan.mutex);
		return;
	}

	/*
	 * No live dedupe follows (print-only / non-tty / -v): wipe the live area
	 * clean so the report or the next output starts on a fresh line. No
	 * thread header or worker row is left behind.
	 */
	progress_cursor_show(ps);
	progress_home(ps);
	progress_wipe(ps);
	ps->term.drawn_lines = 0;
	pscan_free_threads(ps);
}

/*
 * End a block that no phase is going to end (#286). The scan leaves its block
 * and the hidden cursor for the dedupe phase to take over, and a scan that
 * failed, or a signal landing before that phase began, broke the promise: the
 * block stayed on screen and the user's shell was left without a cursor.
 * main() calls this on the way out; after a phase that ended its block it has
 * nothing to do.
 */
void progress_abandon(void)
{
	struct progress_state *ps = &pstate;

	printer_stop(ps);
	if (!ps->json) {
		if (progress_block_live(ps)) {
			progress_home(ps);
			progress_wipe(ps);
			ps->term.drawn_lines = 0;
		}
		progress_cursor_show(ps);
		fflush(stdout);
	}
	pscan_free_threads(ps);
}

/* Erase the live block, print where it sat (that row becomes scrollback), then
 * redraw the block below the message. */
static void print_above_block(struct progress_state *ps, FILE *stream,
			      const char *fmt, va_list args)
{
	/* JSON mode draws no block, so a routed message is just a plain print
	 * on the caller's stream. */
	if (ps->json) {
		vfprintf(stream, fmt, args);
		fflush(stream);
		return;
	}

	g_mutex_lock(&ps->scan.mutex);

	/*
	 * Redraw only a block that is on screen (#286). Into a file or a pipe
	 * there is none, and every message used to be followed by a full block
	 * dump - 163 lines for a 30-file -v run. And while the search's own
	 * printer runs, the scan block is long gone: redrawing it put a stale
	 * "hashing 0%" block under the next message, for the rest of the run.
	 */
	bool live = progress_block_live(ps);

	if (live) {
		progress_home(ps);
		progress_wipe(ps);
		ps->term.drawn_lines = 0;
	}

	/*
	 * The block lives on stdout; `stream` may be another descriptor pointing
	 * at the same tty. Flush the erase before writing the message, or the
	 * two streams' buffers interleave and the message lands inside the block
	 * it was supposed to replace. When stderr is redirected instead, the
	 * erase+redraw is a harmless wipe/redraw cycle on the tty.
	 */
	fflush(stdout);
	vfprintf(stream, fmt, args);
	fflush(stream);

	if (live)
		progress_tty_render(ps);
	g_mutex_unlock(&ps->scan.mutex);
}

/*
 * Print a message without disturbing the live block (see progress_block_live()).
 * The message lands above the block and scrolls away as history, and always on
 * the caller's `stream`: routing used to force every message to stdout, so
 * whether an eprintf() reached stderr depended on whether a block happened to be
 * up, and `2>errors.log` silently lost exactly the errors raised mid-run (#203).
 *
 * Two states count as "a block to work around", and missing either one is what
 * #179 was: a printer thread is animating it, *or* one is simply sitting there
 * with nobody drawing - the scan hands its block to the dedupe phase
 * (pscan_join(continues=true) ... pdedupe_begin()) with no printer alive across
 * the gap. Testing the printer first also keeps drawn_lines from being read
 * while a printer thread could be writing it.
 *
 * One call is one erase/print/redraw cycle, so callers pass whole lines: a
 * message assembled from several calls would redraw the block between the
 * pieces. log_printf() saves and restores errno around this.
 */
void progress_log_sink(FILE *stream, const char *fmt, va_list args)
{
	struct progress_state *ps = &pstate;

	if (ps->printer.thread || progress_block_live(ps))
		print_above_block(ps, stream, fmt, args);
	else
		vfprintf(stream, fmt, args);
}

/* Emitted once at the end of a run when --progress=json is set. */
void pscan_json_done(uint64_t files_scanned, uint64_t groups,
		     uint64_t reclaimed, int exit_status)
{
	progress_json_done(&pstate, files_scanned, groups, reclaimed,
			   exit_status);
}

void pdedupe_begin(unsigned int batches, unsigned int workers)
{
	struct progress_state *ps = &pstate;
	struct pdedupe_state *dd = &ps->dd;

	dd->done = 0;
	dd->queued = 0;
	dd->reclaimed = 0;
	dd->net_shared = 0;
	dd->estimate = 0;		/* set later via pdedupe_set_estimate() */
	dd->work_done_bytes = 0;
	dd->work_total_bytes = 0;	/* set later via pdedupe_set_work_total() */
	dd->pushed_bytes = 0;
	dd->shown_pct = 0;
	dd->batches = batches;
	dd->batch = 0;			/* set later via pdedupe_set_batch() */
	dd->workers = workers;		/* the block covers the pool, not the scan's slots */
	dd->activity = "analyzing duplicates";
	dd->start_us = g_get_monotonic_time();
	dd->phase = true;

	/* Reaching dedupe means scanning and hashing are behind us. */
	progress_stage_set(ps, STAGE_SCAN, ST_DONE);
	progress_stage_set(ps, STAGE_HASH, ST_DONE);
	progress_stage_set(ps, STAGE_DEDUPE, ST_RUNNING);
	progress_stage_set(ps, STAGE_DONE, ST_PENDING);
	ps->term.spin_frame = 0;
	/*
	 * The dedupe phase keeps the scan's block and slots, so the slot count
	 * alone would not restart the header's average: its first frame would
	 * still count the hashing just finished.
	 */
	progress_tty_summary_reset(ps);

	/*
	 * JSON progress runs regardless of tty/-q/-v (it draws no block). The
	 * interactive block only makes sense on a tty; under -v the per-group
	 * notices would fight the redraws, and -q wants silence. The counters
	 * above accumulate regardless, for the final summary.
	 */
	if (!ps->json && (quiet || verbose || !isatty(STDOUT_FILENO)))
		return;

	if (!ps->json) {
		ps->term.tty = true;
		progress_cursor_hide(ps);	/* a no-op if the scan already did */
		/*
		 * Do NOT reset drawn_lines here: the scan left its block in place
		 * (see pscan_join with continues=true), so the first dedupe render
		 * redraws over that same block, keeping the worker list continuous.
		 * When there was no scan block (drawn_lines already 0) it draws fresh.
		 */
	}
	printer_start(ps, pscan_progress_thread);
}

void pdedupe_end(void)
{
	struct progress_state *ps = &pstate;

	/* Whole run is finished: tick dedupe and done. */
	progress_stage_set(ps, STAGE_DEDUPE, ST_DONE);
	progress_stage_set(ps, STAGE_DONE, ST_DONE);

	if (ps->printer.thread) {
		printer_stop(ps);

		/* Show the cursor again, wipe the live block, and leave the
		 * fully-ticked stage line in place; the caller prints the final
		 * summary below it. (JSON mode drew no block.) */
		if (!ps->json) {
			progress_cursor_show(ps);
			progress_home(ps);
			progress_wipe(ps);
			ps->term.drawn_lines = 0;
			progress_tty_stage_line(ps);
			fflush(stdout);
		}
	}

	/*
	 * Emit one last dedupe record with the settled totals. The ~1/s printer
	 * cadence otherwise leaves the final JSONL record showing mid-phase
	 * progress on a fast run, so machine consumers would never see
	 * work_done_bytes reach work_total_bytes. Done after the printer joins
	 * (single writer to stderr) but before dd.phase clears.
	 */
	if (ps->json)
		progress_json_emit(ps, JP_DEDUPE);

	pscan_free_threads(ps);
	ps->dd.phase = false;
}

static void *psearch_progress_thread(void *p)
{
	struct progress_state *ps = p;
	int last_pos = ps->printer.search_last_pos;

	do {
		int pos;
		int width = 40;

		/* Guard the empty-search case so pos is 0, not NaN (#348). */
		pos = ps->search_total ?
			(float) ps->search_processed / ps->search_total * width : width;

		/* Only update our status every width% */
		if (pos > last_pos) {
			last_pos = pos;

			printf("\r[");
			for(int i = 0; i < width; i++) {
				if (i < pos)
					printf("#");
				else if (i == pos)
					printf("%%");
				else
					printf(" ");
			}
			printf("]");
		}

		/* Do not waste too much cpu */
		printer_wait(ps, 100);
	} while (ps->printer.running);
	printf("\n");
	return NULL;
}

void psearch_run(uint64_t num_filerecs)
{
	struct progress_state *ps = &pstate;

	ps->search_processed = 0;
	ps->search_total = num_filerecs;

	/*
	 * During the dedupe phase the search is rendered as a live count on
	 * the shared status area; the standalone bar is only for runs without
	 * that area (e.g. print-only mode).
	 */
	if (ps->dd.phase) {
		pdedupe_set_activity("searching block-level matches");
		return;
	}
	/*
	 * A bar redrawn with '\r' is for a terminal (#286): into a pipe it wrote
	 * "\r[%    ]" lines, and -q asked for nothing at all. And each search
	 * starts from an empty bar; the position used to be a static that only
	 * the first pass ever saw below the end.
	 */
	if (quiet || ps->json || !isatty(STDOUT_FILENO))
		return;
	ps->printer.search_last_pos = -1;
	printer_start(ps, psearch_progress_thread);
}

void psearch_join(void)
{
	struct progress_state *ps = &pstate;

	if (ps->dd.phase) {
		ps->search_total = 0;
		ps->search_processed = 0;
		return;
	}
	printer_stop(ps);
}
