#ifndef	__PROGRESS_INT_H__
#define	__PROGRESS_INT_H__

/*
 * The progress unit's private half: the one `struct progress_state` the
 * engines write through progress.h, and the calls its four sources make into
 * each other. Only src/progress*.c include it.
 *
 *   progress.c          the state and its counters (what the engines call)
 *   progress_tty.c      the live block on a terminal, and the plain dump
 *   progress_json.c     --progress=json records
 *   progress_printer.c  the printer thread, the phases' start and end, and
 *                       the log sink that prints above the block
 *
 * Every internal function takes the state (or a part of it) as an argument;
 * only the public entry points (progress.h) name the instance, `pstate`.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>

#include "glib.h"

struct pscan_thread;

/* Redraw cadence of the live block: smooth on a tty, sparse into a log. */
#define REDRAW_MS	100
#define REDRAW_LOG_MS	1000

/*
 * The unified live display walks a run through four monotonic stages. The stage
 * line shows all four at once, each with a spinner (running), a tick (finished)
 * or a dim dot (pending); the progress bar line at the bottom of the block
 * describes whichever stage is the current live edge. See docs/progress-ui-spec.md.
 */
enum stage { STAGE_SCAN, STAGE_HASH, STAGE_DEDUPE, STAGE_DONE, STAGE_COUNT };
enum stage_state { ST_PENDING, ST_RUNNING, ST_DONE };

struct pscan_global {
	/* Written by the listing/scan producer and read concurrently by the
	 * progress thread to render the bar, so these are atomic too. */
	_Atomic uint64_t	total_files_count;
	_Atomic uint64_t	total_bytes_count;
	_Atomic uint64_t	files_examined;	/* visited during listing */
	_Atomic bool		listing_completed;

	/* Each thread tracks its own progress separately */
	GMutex			mutex;
	unsigned int		thread_count;
	struct pscan_thread	**threads;
};

/*
 * Dedupe-phase status. The counters accumulate whether or not the live
 * display runs (they feed the final summary). `phase` switches the shared
 * screen area between scan and dedupe rendering; whether a printer thread is
 * up at all is printer.running's business, not this struct's.
 */
struct pdedupe_state {
	/* phase/activity/estimate are set by the main thread and read every
	 * redraw by the progress thread; atomic for the same reason the
	 * scan-side counters are (volatile orders nothing). */
	_Atomic bool		phase;		/* rendering dedupe, not scan */
	gint64			start_us;	/* phase start, monotonic */

	_Atomic uint64_t	done;		/* groups finished */
	_Atomic uint64_t	queued;		/* groups pushed to the pool */
	_Atomic uint64_t	estimate;	/* fuzzy total, see dbfile */
	/*
	 * Byte-weighted progress: the kernel byte-verify volume the phase will
	 * do. work_total_bytes is the exact upfront SQL sum (grow-only, clamped
	 * up by pushed_bytes if block-hash search discovers extra work);
	 * work_done_bytes is ticked by the workers; shown_pct is the printer
	 * thread's monotone display clamp so the bar never renders backwards.
	 */
	_Atomic uint64_t	work_done_bytes;
	_Atomic uint64_t	work_total_bytes;
	_Atomic uint64_t	pushed_bytes;	/* sum of W0 pushed so far */
	uint64_t		shown_pct;	/* printer thread only */
	/* The producer writes these while the printer reads them (#286). */
	_Atomic unsigned int	batch, batches;
	/*
	 * The dedupe pool's thread count: the slots the block covers in this
	 * phase, though the scan left more (frame_slots() in progress_tty.c).
	 */
	_Atomic unsigned int	workers;
	const char *_Atomic	activity;	/* static string */
	/* reclaimed: honest disk freed (kernel-deduped bytes). net_shared: fiemap
	 * "net change in shared extents", a diagnostic for the machine-readable
	 * line only (it counts the surviving copy as shared too, so ~2x for pairs). */
	_Atomic uint64_t	reclaimed, net_shared;
};

/* States the thread header counts (summary_order in progress_tty.c). */
#define SUMMARY_STATES	6

/*
 * The thread header's moving average of how many slots are in each state
 * (progress_tty.c). The renderer steps it once per frame and
 * progress_tty_summary_reset() clears it; both run under scan.mutex (every
 * caller of progress_tty_render() holds it), which is all that serializes it.
 */
struct summary_ema {
	bool		primed;		/* false: the next frame starts at its counts */
	unsigned int	n;		/* slots the averages are over */
	gint64		last_us;	/* monotonic time of the last step */
	double		s[SUMMARY_STATES];	/* per state, in summary_order */
};

/* The terminal the block is drawn on, and what the last render left there. */
struct progress_term {
	bool			tty;
	/*
	 * Terminal width, refreshed from TIOCGWINSZ by the printer thread outside
	 * scan.mutex and read by whichever thread renders - the main thread
	 * whenever a message is routed around the block. Atomic for the same
	 * reason spin_frame is: cosmetic, not worth the critical section, but a
	 * plain int here is a race.
	 */
	_Atomic unsigned int	w_col;
	/* Terminal height, refreshed and read the same way. */
	_Atomic unsigned int	w_row;
	/*
	 * Whether this run hid the cursor. Every path that ends a block shows it
	 * again, and progress_abandon() is the one that runs when no phase ended
	 * it (#286).
	 */
	bool			cursor_hidden;
	/*
	 * Rows the live progress block occupied in the last render. The redraw
	 * returns to the top of the block by moving the cursor up this many rows
	 * (a *relative* move, which stays correct when the terminal scrolls)
	 * rather than restoring an absolute saved position (which a scroll
	 * invalidates, leaving stale copies of the block piling up). 0 means "no
	 * block drawn yet - draw fresh here".
	 */
	unsigned int		drawn_lines;
	/*
	 * Where the block is rendered: progress_tty_render()'s buffer while it
	 * renders, else stdout. Never reassign stdout itself for this - other
	 * threads print to it without the mutex, and a swapped global both races
	 * and swallows their lines. Only touched under scan.mutex.
	 */
	FILE			*rout;
	/*
	 * Advanced by the printer thread outside scan.mutex (it is only a
	 * cosmetic counter, not worth widening the critical section for), and
	 * read by whichever thread renders - which is the main thread whenever a
	 * message is routed around the block. Atomic so that is a defined race
	 * rather than one tsan is right to flag; a torn read would only pick the
	 * wrong spinner frame.
	 */
	_Atomic unsigned int	spin_frame;
	/*
	 * Frames the printer thread has drawn, and the cond it broadcasts after
	 * each, both under scan.mutex: pscan_await_frame() waits on them for the
	 * DUPEREMOVE_HASH_AWAIT_FRAME hook.
	 */
	uint64_t		frames;
	GCond			frame_cond;
	/* The thread header's smoothed state counts. */
	struct summary_ema	summary;
};

/*
 * The one progress thread, and the only thing that ends it.
 *
 * Every render loop exits on `running` and nothing else. A loop must never
 * infer that it is finished by comparing counters (say, scanned == total): a
 * single item counted into a total but not credited back leaves them unequal
 * forever, the loop keeps drawing, and the join blocks for good with all the
 * real work already done. Only the producer knows when the work is over.
 * printer_stop() clears the flag and joins in one step so no caller can do one
 * without the other.
 *
 * Between frames the thread waits on `cond` until its redraw time, not in
 * usleep(): printer_stop() clears `running` under `mutex` and signals, so the
 * join returns at once instead of waiting out the sleep (up to REDRAW_LOG_MS
 * into a pipe). Both zero-initialised, as GLib allows for static storage.
 */
struct progress_printer {
	GThread			*thread;
	_Atomic bool		running;
	GMutex			mutex;
	GCond			cond;
	/* The standalone search bar's last drawn position; -1 draws afresh. */
	int			search_last_pos;
};

struct progress_state {
	struct pscan_global	scan;
	struct pdedupe_state	dd;

	/* Written by whichever thread advances a stage and read every redraw
	 * by the progress thread, so atomic rather than plain. */
	_Atomic enum stage_state stages[STAGE_COUNT];

	/* Sums of the per-thread stats; see progress_sum_scanned(). */
	uint64_t		files_scanned, bytes_scanned;

	/* Per-file work weight of the scan ETA (bytes); see progress.c. */
	uint64_t		eta_file_weight;

	/* The extent search's file counts. */
	_Atomic uint64_t	search_total, search_processed;

	/*
	 * When set (--progress=json), the progress thread streams
	 * newline-delimited JSON to stderr once a second instead of drawing the
	 * ANSI block, and all the cursor/screen handling is skipped. Works
	 * whether or not stdout is a tty, so scheduled / non-interactive runs can
	 * be monitored. stdout is untouched.
	 */
	bool			json;

	struct progress_term	term;
	struct progress_printer	printer;
};

/*
 * The instance (progress.c). A process-wide singleton because the engines
 * report through progress.h's argument-free calls from any thread, and the
 * log sink log.h installs takes no context either.
 */
extern struct progress_state pstate;

/* progress.c: the state. */
void progress_stage_set(struct progress_state *ps, enum stage s,
			enum stage_state st);
void progress_sum_scanned(struct progress_state *ps);
uint64_t progress_work_total_clamped(const struct progress_state *ps);
double scan_eta_seconds(uint64_t done_bytes, uint64_t done_files,
			uint64_t total_bytes, uint64_t total_files,
			uint64_t weight, double elapsed);
double dedupe_eta_seconds(uint64_t done, uint64_t total, double elapsed);
void pscan_free_threads(struct progress_state *ps);
void ellipsize_path(const char *path, char *out, size_t out_len, int cols);

/* progress_tty.c: the live block. */
bool progress_block_live(const struct progress_state *ps);
void progress_home(struct progress_state *ps);
void progress_wipe(struct progress_state *ps);
void progress_cursor_hide(struct progress_state *ps);
void progress_cursor_show(struct progress_state *ps);
void progress_tty_measure(struct progress_state *ps);
void progress_tty_render(struct progress_state *ps);
void progress_tty_summary_reset(struct progress_state *ps);
unsigned int progress_tty_stage_line(struct progress_state *ps);

/* progress_json.c: --progress=json. */
enum jphase { JP_SCAN, JP_HASH, JP_DEDUPE };
enum jphase progress_json_phase(const struct progress_state *ps);
void progress_json_emit(const struct progress_state *ps, enum jphase phase);
void progress_json_done(const struct progress_state *ps,
			uint64_t files_scanned, uint64_t groups,
			uint64_t reclaimed, int exit_status);

#endif	/* __PROGRESS_INT_H__ */
