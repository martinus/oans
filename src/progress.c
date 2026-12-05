/*
 * progress.c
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
#include <sys/ioctl.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <string.h>

#include "debug.h"
#include "opt.h"
#include "util.h"
#include "progress.h"

/*
 * This implements a multi progressbar
 * To do this, it reserves n + 3 lines from the bottom
 * of the screen and save the position
 * Those lines will be used in the following way:
 * one line per thread (up to n lines), and then 3 lines for the
 * totals:
 * ### thread 1 progress
 * ### thread 2 progress
 * ###
 * ### thread n progress
 * ### 	Total bytes
 * ### 	Total files
 * ### 	Listing status
 *
 * n is derived from the maximum number of threads, not from the actual
 * number of thread. In such cases, empty lines will follow the "totals"
 * block.
 *
 * Every time the progress thread tries to print the progress, it:
 * - jump back to the saved position
 * - print one line for each running thread, cleaning the existing line
 * - print the totals (again, cleaning the existing line)
 *
 * A function pscan_printf() is provided to print data while the progress
 * thread is running
 * It will grab the lock and print the data before the "progress" area:
 * - jump back to the saved position
 * - print the data
 * - reserves n + 3 lines
 * - save the new position so that the data is not overwritten
 *
 * If stdout is not a tty, no asci code are printed, so this acts as
 * an append-only progressbar.
 */

static struct pscan_global pscan = {};

/*
 * The one progress thread, and the only thing that ends it.
 *
 * Every render loop below exits on printer_running and nothing else. A loop
 * must never infer that it is finished by comparing counters (say, scanned ==
 * total): a single item counted into a total but not credited back leaves them
 * unequal forever, the loop spins in usleep, and the join blocks for good with
 * all the real work already done. Only the producer knows when the work is
 * over. printer_stop() clears the flag and joins in one step so no caller can
 * do one without the other.
 */
static GThread *printer = NULL;
static _Atomic bool printer_running;

static void printer_start(GThreadFunc fn)
{
	printer_running = true;
	printer = g_thread_new("progress_printer", fn, NULL);	/* aborts on failure */
}

static void printer_stop(void)
{
	if (!printer)
		return;
	printer_running = false;
	g_thread_join(printer);
	printer = NULL;
}

static bool tty;
/*
 * Terminal width, refreshed from TIOCGWINSZ by the printer thread outside
 * pscan.mutex and read by whichever thread renders - the main thread whenever a
 * message is routed around the block. Atomic for the same reason spin_frame is:
 * cosmetic, not worth the critical section, but a plain int here is a race.
 */
static _Atomic unsigned int w_col;
/* Terminal height, refreshed and read the same way. */
static _Atomic unsigned int w_row;

/*
 * Whether this run hid the cursor. Every path that ends a block shows it again,
 * and progress_abandon() is the one that runs when no phase ended it (#286).
 */
static bool cursor_hidden;

static void cursor_hide(void)
{
	printf("\33[?25l");
	cursor_hidden = true;
}

static void cursor_show(void)
{
	if (cursor_hidden)
		printf("\33[?25h");
	cursor_hidden = false;
}

/*
 * When set (--progress=json), the progress thread streams newline-delimited
 * JSON to stderr once a second instead of drawing the ANSI block, and all the
 * cursor/screen handling is skipped. Works whether or not stdout is a tty, so
 * scheduled / non-interactive runs can be monitored. stdout is untouched.
 */
static bool progress_json;

void progress_set_json(bool on)
{
	progress_json = on;
}

/*
 * Rows the live progress block occupied in the last render. The redraw returns
 * to the top of the block by moving the cursor up this many rows (a *relative*
 * move, which stays correct when the terminal scrolls) rather than restoring an
 * absolute saved position (which a scroll invalidates, leaving stale copies of
 * the block piling up). 0 means "no block drawn yet - draw fresh here".
 */
static unsigned int drawn_lines;

/*
 * Is a block on screen, with drawn_lines saying how far above the cursor it
 * starts? Everything written while that holds has to go through
 * progress_printf(), or the cursor drifts down without drawn_lines following,
 * the next progress_home() lands *inside* the block, and its erase-below both
 * strands the rows it skipped and wipes the message that caused it (#179).
 */
static bool block_live(void)
{
	return tty && drawn_lines != 0;
}

/*
 * The unified live display walks a run through four monotonic stages. The stage
 * line shows all four at once, each with a spinner (running), a tick (finished)
 * or a dim dot (pending); the progress bar and detail line below it describe
 * whichever stage is the current live edge. See docs/progress-ui-spec.md.
 */
enum stage { STAGE_SCAN, STAGE_HASH, STAGE_DEDUPE, STAGE_DONE, STAGE_COUNT };
enum stage_state { ST_PENDING, ST_RUNNING, ST_DONE };

/* Written by whichever thread advances a stage and read every redraw by the
 * progress thread, so atomic rather than plain. */
static _Atomic enum stage_state stages[STAGE_COUNT];

static void stage_set(enum stage s, enum stage_state st)
{
	stages[s] = st;
}

/* Sums of the per-thread stats */
static uint64_t files_scanned, bytes_scanned;

/*
 * ETA by weighted progress. Hashing a file costs roughly k*bytes + d: a
 * per-byte rate plus a fixed per-file overhead (open, fiemap, the DB write).
 * Rather than fit k and d - which is ill-conditioned while only big files have
 * been hashed, and blows the ETA up to hours on a cold scan when the per-file
 * overhead spikes under I/O contention - we fix the *ratio* d/k as a constant
 * file weight (in byte-equivalents) and let the elapsed time supply the scale.
 *
 * Each file counts as `weight` bytes of work, so total work = bytes +
 * weight*files is known from the listing up front (no warm-up, no discovery of
 * the small-file tail mid-scan). The remaining fraction is extrapolated by the
 * time already spent, which measures the true speed empirically - parallelism,
 * cache state and device all fold into elapsed/done. A wrong weight only
 * reweights files vs bytes and is self-limiting (too large and it degrades to a
 * plain file-rate ETA; it cannot run away), so a fixed value per storage class
 * is robust where fitting d was not.
 */
#define ETA_FILE_WEIGHT_SSD	(32u << 10)	/* 32 KiB: measured d/k ~30 KiB on flash */
#define ETA_FILE_WEIGHT_HDD	(256u << 10)	/* 256 KiB: measured d/k ~268 KiB on a
						 * 4-HDD btrfs RAID (1.7M files, cold) */
static uint64_t eta_file_weight = ETA_FILE_WEIGHT_SSD;

void pscan_set_storage_rotational(bool rotational)
{
	eta_file_weight = rotational ? ETA_FILE_WEIGHT_HDD : ETA_FILE_WEIGHT_SSD;
}

uint64_t pscan_eta_file_weight(void)
{
	return eta_file_weight;
}

/*
 * Seconds left, or -1 if nothing measurable yet. weight is the per-file work in
 * byte-equivalents. Pure, unit-tested (see tests.c).
 */
static double scan_eta_seconds(uint64_t done_bytes, uint64_t done_files,
			       uint64_t total_bytes, uint64_t total_files,
			       uint64_t weight, double elapsed)
{
	double done = (double)done_bytes + (double)weight * done_files;
	double total = (double)total_bytes + (double)weight * total_files;

	if (done <= 0.0)
		return -1.0;
	if (total <= done)
		return 0.0;
	return elapsed * (total - done) / done;
}

/*
 * Dedupe ETA: linear extrapolation from the rate so far, once enough groups are
 * done for it to be stable. -1 until measurable. Shared by the live bar and the
 * JSON stream so they never diverge.
 */
static double dedupe_eta_seconds(uint64_t done, uint64_t total, double elapsed)
{
	if (done > 20 && elapsed > 2.0 && done < total)
		return (double)(total - done) / (done / elapsed);
	return -1.0;
}

/*
 * Used to track the status of our search extents from blocks
 */
static _Atomic uint64_t search_total, search_processed;

/*
 * Dedupe-phase status. The counters accumulate whether or not the live
 * display runs (they feed the final summary). `phase` switches the shared
 * screen area between scan and dedupe rendering; whether a printer thread is
 * up at all is printer_running's business, not this struct's.
 */
static struct {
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
	const char *_Atomic	activity;	/* static string */
	/* reclaimed: honest disk freed (kernel-deduped bytes). net_shared: fiemap
	 * "net change in shared extents", a diagnostic for the machine-readable
	 * line only (it counts the surviving copy as shared too, so ~2x for pairs). */
	_Atomic uint64_t	reclaimed, net_shared;
} pdd;

/*
 * The byte total to render against: the exact upfront sum, clamped up to the
 * work actually pushed (the byte analog of max(estimate, queued)). With an
 * exact upfront total this only rises for block-hash-discovered groups.
 */
static uint64_t work_total_clamped(void)
{
	uint64_t total = pdd.work_total_bytes, pushed = pdd.pushed_bytes;

	return pushed > total ? pushed : total;
}

/*
 * Where the block is rendered: print_progress()'s buffer while it renders, else
 * stdout. Never reassign stdout itself for this - other threads print to it
 * without the mutex, and a swapped global both races and swallows their lines.
 * Only touched under pscan.mutex.
 */
static FILE *rout;
#define R (rout ? rout : stdout)

#define s_printf(args...) do { if (tty) fprintf(R, "\33[K"); fprintf(R, args); } while (0)

/* Move the cursor to the top-left of the block drawn in the previous render. */
static void progress_home(void)
{
	if (block_live())
		printf("\33[%uA\r", drawn_lines);
}

/* Erase from the cursor to the end of the screen (removes any rows a taller
 * previous render left below the current one). */
static void progress_wipe(void)
{
	if (tty)
		printf("\33[J");
}

#define percent(val1, val2) \
	((val2) ? (double) (val1) / (double) (val2) * 100 : 0.0)

void pscan_finish_listing(void)
{
	pscan.listing_completed = true;
	stage_set(STAGE_SCAN, ST_DONE);
}

void pscan_set_progress(uint64_t added_files, uint64_t added_bytes)
{
	pscan.total_files_count += added_files;
	pscan.total_bytes_count += added_bytes;
}

void pscan_examined(void)
{
	pscan.files_examined++;	/* listing is single-threaded; plain ++ is fine */
}

/* Files that needed (re)hashing this run - the work actually done. Distinct
 * from files_examined, which counts every file the walk visited (including
 * those already up to date). */
uint64_t pscan_files_scanned(void)
{
	return pscan.total_files_count;
}

#define BUF_LEN 10*1024
/*
 * Fit `path` into at most `cols` columns by replacing its middle with a
 * single ellipsis, so both the leading directories and the filename stay
 * readable. The filename end matters more, so it gets the bigger share.
 */
static void ellipsize_path(const char *path, char *out, size_t out_len,
			   int cols)
{
	int len = strlen(path);
	int head, tail;

	/*
	 * Clamp before comparing (#286): a narrow terminal asks for fewer than
	 * eight columns, and a path shorter than eight then made the tail start
	 * before the path.
	 */
	if (cols < 8)
		cols = 8;
	if (cols >= len) {
		snprintf(out, out_len, "%s", path);
		return;
	}

	head = (cols - 1) * 2 / 5;
	tail = cols - 1 - head;
	/* Cut between characters, not inside a UTF-8 one. */
	while (head > 0 && ((unsigned char)path[head] & 0xc0) == 0x80)
		head--;
	while (tail > 0 && ((unsigned char)path[len - tail] & 0xc0) == 0x80)
		tail--;
	snprintf(out, out_len, "%.*s…%s", head, path, path + len - tail);
}

/*
 * Copy a file path into a fixed status-line buffer, always NUL-terminated. A
 * path too long for the buffer (an absolute path over PATH_MAX, #117) is
 * elided by ellipsize_path() above -- the same helper, and so the same single
 * "…" marker, the renderer uses when it later fits the path to the terminal
 * width. Display only; never used to reopen the file.
 *
 * The budget is cols = cap - 3 so head + "…" (3 bytes) + tail + NUL is exactly
 * cap. ellipsize_path() raises cols to 8 below that, where snprintf() would
 * bound the result by truncating -- possibly mid-"…", emitting broken UTF-8 --
 * so buffers too small to elide cleanly get a plain truncating copy instead.
 */
#define ELIDE_MIN_CAP	16

void progress_copy_path(char *dst, size_t cap, const char *src)
{
	size_t n;

	if (cap == 0)
		return;
	if (strlen(src) >= cap && cap >= ELIDE_MIN_CAP) {
		ellipsize_path(src, dst, cap, (int)cap - 3);
		return;
	}

	/*
	 * A plain truncating copy, and the truncation is deliberate - a buffer
	 * too small to elide cleanly is documented above as getting exactly
	 * this. snprintf() does the same thing, but -Wformat-truncation cannot
	 * tell a deliberate truncation from an accidental one and warns at -O2,
	 * so the bound is spelled out instead of implied.
	 */
	n = strlen(src);
	if (n >= cap)
		n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static const char *const stage_name[STAGE_COUNT] = {
	[STAGE_SCAN]	= "scanning",
	[STAGE_HASH]	= "hashing",
	[STAGE_DEDUPE]	= "dedupe",
	[STAGE_DONE]	= "done",
};

/* Accent color per stage (also colors that stage's bar and prefix). */
static const char *stage_color(enum stage s)
{
	switch (s) {
	case STAGE_SCAN:	return col_blue;
	case STAGE_HASH:	return col_cyan;
	case STAGE_DEDUPE:	return col_green;
	default:		return col_green;
	}
}

/* Braille spinner cycle; one frame advances per render (see the timer loop). */
static const char *const spinner_frames[] = {
	"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏",
};
/*
 * Advanced by the printer thread outside pscan.mutex (it is only a cosmetic
 * counter, not worth widening the critical section for), and read by whichever
 * thread renders - which is the main thread whenever a message is routed around
 * the block. Atomic so that is a defined race rather than one tsan is right to
 * flag; a torn read would only pick the wrong spinner frame.
 */
static _Atomic unsigned int spin_frame;

static const char *spinner_glyph(void)
{
	return tty ? spinner_frames[spin_frame % ARRAY_SIZE(spinner_frames)]
		   : "*";
}

/* Progress-bar cells: full, an 8-level sub-cell ramp, and the empty dot. */
static const char *const BAR_SUB[] = {
	" ", "⡀", "⡄", "⡆", "⡇", "⣇", "⣧", "⣷", "⣿",
};
#define BAR_FULL	"⣿"
#define BAR_EMPTY	"·"
#define BAR_WIDTH	40
#define STAGE_PREFIX_W	8	/* widest stage name ("scanning") */
#define STATUS_COL_W	9	/* widest worker status ("wait lock") */
/* Worker-line left column: number(3) + gap(2) + status + gap(2) before the path. */
#define WORKER_LEFT_W	(3 + 2 + STATUS_COL_W + 2)

/* Redraw cadence of the live block: smooth on a tty, sparse into a log. */
#define REDRAW_MS	100
#define REDRAW_LOG_MS	1000

/*
 * How long a worker may wait for its next unit of work before its line reads
 * "idle" rather than the status the last one left behind. Longer than a redraw,
 * so the sub-millisecond gaps between two small files never flicker; short
 * enough that a starved pool stops lying within a blink.
 */
#define IDLE_AFTER_US	(2 * REDRAW_MS * G_TIME_SPAN_MILLISECOND)

/* The dim " · " separator between fields on the bar and detail lines. */
static void detail_sep(void)
{
	fprintf(R, " %s·%s ", col_dim, col_reset);
}

/* Worker status word (no colon) and its color. thread_scanning is "hashing". */
static const char *status_word(enum pscan_thread_status s)
{
	switch (s) {
	case thread_idle:		return "idle";
	case thread_mapping:		return "mapping";
	case thread_scanning:		return "hashing";
	case thread_waiting_lock:	return "wait lock";
	case thread_committing:		return "commit";
	case thread_deduping:		return "deduping";
	}
	return "";
}

static const char *status_color(enum pscan_thread_status s)
{
	switch (s) {
	case thread_idle:		return col_dim;
	case thread_mapping:		return col_blue;
	case thread_scanning:		return col_cyan;
	case thread_waiting_lock:	return col_yellow;
	case thread_committing:		return col_magenta;
	case thread_deduping:		return col_green;
	}
	return col_reset;
}

/*
 * Does this line read as idle? Either the slot is unclaimed, or its worker has
 * been waiting for work long enough that drawing the last file's status would
 * be a lie (a persistent csum worker keeps its line across files, so that
 * status outlives the file - see pscan_slot_waiting).
 */
static bool slot_is_idle(struct pscan_thread *t)
{
	gint64 since = t->waiting_since;

	return t->status == thread_idle ||
	       (since && g_get_monotonic_time() - since > IDLE_AFTER_US);
}

static void print_thread_progress(struct pscan_thread *t, unsigned int slot)
{
	char buf[BUF_LEN];
	/* An escaped path can be several times its own length, and the row is
	 * ellipsized to the terminal width afterwards anyway - so size `clean`
	 * for the worst case rather than truncate a name into a different one. */
	char path[PATH_MAX + 4], clean[SANITIZE_CTRL_MAX * PATH_MAX + 1];
	const char *src = t->file_path;
	char m_plain[160], m_col[512];
	const char *word = status_word(t->status);
	const char *wcol = status_color(t->status);
	int avail, termw;

	/* Idle slots are just the dim number and word - nothing on the right. */
	if (slot_is_idle(t)) {
		s_printf("%s%3u%s  %s%s%s\n", col_dim, slot, col_reset,
			 status_color(thread_idle), status_word(thread_idle),
			 col_reset);
		return;
	}

	/*
	 * The metrics are built twice: a plain copy (to budget the path width by
	 * visible columns) and a colored copy (what is actually printed). The
	 * done size is bold, the "/" and total are dim, the percent takes the
	 * status color - so the numbers stand out from the path.
	 */
	switch (t->status) {
	case thread_scanning:
	case thread_deduping: {
		char ds[32], ts[32];
		double p = percent(t->file_scanned_bytes, t->file_total_bytes);

		human_size_snprintf(t->file_scanned_bytes, ds, sizeof(ds));
		human_size_snprintf(t->file_total_bytes, ts, sizeof(ts));
		snprintf(m_plain, sizeof(m_plain), "%s/%s (%05.2f%%)", ds, ts, p);
		snprintf(m_col, sizeof(m_col),
			 "%s%s%s%s/%s%s %s(%05.2f%%)%s",
			 col_bold, ds, col_reset, col_dim, ts, col_reset,
			 wcol, p, col_reset);
		break;
	}
	default: {	/* mapping / wait lock / commit: size only, no bytes yet */
		char ss[32];

		human_size_snprintf(t->file_total_bytes, ss, sizeof(ss));
		snprintf(m_plain, sizeof(m_plain), "(size: %s)", ss);
		snprintf(m_col, sizeof(m_col), "%s(size: %s)%s",
			 col_dim, ss, col_reset);
		break;
	}
	}

	/*
	 * Give the path whatever width remains after the fixed prefix (number +
	 * status column), a two-space gap, and the metrics, then shorten its
	 * middle. When the terminal width is unknown (some SSH ptys report 0
	 * columns), fall back to 80 so a long path can't wrap onto a second row
	 * and desync the fixed-height area. Color codes are zero-width, so the
	 * budget is computed from the plain metrics only.
	 */
	termw = (int)(w_col == UINT_MAX ? 80 : w_col);
	avail = termw - WORKER_LEFT_W - (int)strlen(m_plain) - 2;	/* -2: gap before metrics */
	/*
	 * Never emit raw control bytes from a filename to the terminal (#353).
	 * This runs per worker row per redraw (~10 Hz), so a name that needs
	 * nothing done to it - every real one - skips the copy entirely.
	 * Escape before ellipsizing, not after: escaping widens the string, so
	 * budgeting on the raw path could wrap the row.
	 */
	if (has_ctrl(t->file_path)) {
		sanitize_ctrl(t->file_path, clean, sizeof(clean));
		src = clean;
	}
	ellipsize_path(src, path, sizeof(path), avail);

	snprintf(buf, BUF_LEN, "%s%3u%s  %s%-*s%s  %s  %s",
		 col_dim, slot, col_reset,
		 wcol, STATUS_COL_W, word, col_reset, path, m_col);
	s_printf("%s\n", buf);
}

/* The four-word stage line: glyph + word per stage, colored by tri-state. */
static unsigned int print_stage_line(void)
{
	if (tty)
		fputs("\033[K", R);

	for (enum stage s = 0; s < STAGE_COUNT; s++) {
		const char *acc = stage_color(s);

		if (s)
			fputs("   ", R);

		switch (stages[s]) {
		case ST_DONE:
			fprintf(R, "%s%s%s %s%s%s", col_green, tty ? "✔" : "x",
			       col_reset, col_green, stage_name[s], col_reset);
			break;
		case ST_RUNNING:
			fprintf(R, "%s%s%s %s%s%s%s", acc, spinner_glyph(), col_reset,
			       col_bold, acc, stage_name[s], col_reset);
			break;
		default:	/* ST_PENDING */
			fprintf(R, "%s%s %s%s", col_dim, tty ? "·" : "-",
			       stage_name[s], col_reset);
			break;
		}
	}
	fputc('\n', R);
	return 1;
}

/*
 * A BAR_WIDTH-cell braille bar in the stage accent color. `indet` draws a
 * bouncing lit window (used while the hashing total is still unknown); else the
 * bar fills to `frac` with an 8-level sub-cell for the fractional part.
 */
static void render_bar(double frac, bool indet, const char *acc)
{
	fputc('[', R);

	if (!tty) {	/* plain ASCII for logs / non-tty */
		int f = indet ? 0 : (int)(frac * BAR_WIDTH + 0.5);

		for (int i = 0; i < BAR_WIDTH; i++)
			fputc(i < f ? '#' : '-', R);
		fputc(']', R);
		return;
	}

	if (indet) {
		int win = 8, span = BAR_WIDTH - win;
		int q = span ? (int)(spin_frame % (2u * (unsigned)span)) : 0;
		int pos = q <= span ? q : 2 * span - q;

		for (int i = 0; i < BAR_WIDTH; i++) {
			bool lit = i >= pos && i < pos + win;

			if (lit)
				fprintf(R, "%s%s%s", acc, BAR_FULL, col_reset);
			else
				fprintf(R, "%s%s%s", col_dim, BAR_EMPTY, col_reset);
		}
	} else {
		int eighths, full, rem, printed = 0;

		if (frac < 0.0)
			frac = 0.0;
		if (frac > 1.0)
			frac = 1.0;
		eighths = (int)(frac * BAR_WIDTH * 8 + 0.5);
		full = eighths / 8;
		rem = eighths % 8;

		fprintf(R, "%s", acc);
		for (; printed < full && printed < BAR_WIDTH; printed++)
			fputs(BAR_FULL, R);
		if (rem && printed < BAR_WIDTH) {
			fputs(BAR_SUB[rem], R);
			printed++;
		}
		fprintf(R, "%s%s", col_reset, col_dim);
		for (; printed < BAR_WIDTH; printed++)
			fputs(BAR_EMPTY, R);
		fprintf(R, "%s", col_reset);
	}
	fputc(']', R);
}

/* The current live-edge stage: dedupe once that phase is running, else hashing. */
static enum stage current_stage(void)
{
	return pdd.phase ? STAGE_DEDUPE : STAGE_HASH;
}

/* Stage-prefixed progress bar + percent + ETA for the current stage. */
static unsigned int print_bar_line(void)
{
	enum stage cs = current_stage();
	const char *acc = stage_color(cs);
	bool indet = false;
	double frac = 0.0, eta = -1.0;
	unsigned int pct = 0;

	if (pdd.phase) {
		double elapsed = (g_get_monotonic_time() - pdd.start_us) / 1e6;
		uint64_t wdone = pdd.work_done_bytes;
		uint64_t wtotal = work_total_clamped();

		if (wtotal) {
			/* Byte-weighted bar: cap at 99% while still running. */
			frac = (double)wdone / wtotal;
			pct = (unsigned int)(100.0 * wdone / wtotal);
			if (pct > 99)
				pct = 99;
			/* Monotone clamp (printer thread only): never step back. */
			if (pct < pdd.shown_pct)
				pct = pdd.shown_pct;
			else
				pdd.shown_pct = pct;
			if (frac < (double)pct / 100.0)
				frac = (double)pct / 100.0;
			eta = dedupe_eta_seconds(wdone, wtotal, elapsed);
		} else {
			/* No work known yet (still analyzing), or the only groups
			 * are zero-length: bounce the bar. The fuzzy group count
			 * still feeds the detail line and JSON, not the bar. */
			indet = true;
		}
	} else if (!pscan.listing_completed) {
		/* Hashing total not known until the listing finishes. */
		indet = true;
	} else {
		uint64_t tf = pscan.total_files_count, tb = pscan.total_bytes_count;
		double elapsed = elapsed_seconds();
		double done = (double)bytes_scanned +
			      (double)eta_file_weight * files_scanned;
		double total = (double)tb + (double)eta_file_weight * tf;

		frac = total > 0.0 ? done / total : 1.0;
		pct = (unsigned int)(frac * 100.0);
		eta = scan_eta_seconds(bytes_scanned, files_scanned, tb, tf,
				       eta_file_weight, elapsed);
	}

	s_printf("%s%-*s%s  ", acc, STAGE_PREFIX_W, stage_name[cs], col_reset);
	render_bar(frac, indet, acc);
	if (!indet) {
		fprintf(R, "  %s%u%%%s", col_bold, pct, col_reset);
		/*
		 * An ETA beyond a year means the inputs are off (a stalled
		 * rate sample or a corrupt total), not a real forecast; the
		 * string is also long enough to wrap the bar line and desync
		 * the block redraw. Show nothing until it becomes sane.
		 */
		if (eta > 0.0 && eta < 365.0 * 86400) {
			detail_sep();
			fprintf(R, "ETA ~%s", human_duration(eta));
		}
	}
	fputc('\n', R);
	return 1;
}

/*
 * Append " · <throughput>/s" to the detail line once >1 s of data has been
 * hashed (below that the rate is too noisy to be useful). Hashing overlaps the
 * listing walk, so both the scanning and hashing lines show this same live
 * rate from one definition. bytes_scanned is the file-scope per-run sum.
 */
static void print_hash_rate(void)
{
	double elapsed = elapsed_seconds();

	if (bytes_scanned && elapsed > 1.0) {
		detail_sep();
		fprintf(R, "%s/s", human_size((uint64_t)(bytes_scanned / elapsed)));
	}
}

/*
 * One line of concrete numbers for the current stage. Indented to line up under
 * the bar (the stage-name prefix + its two spaces) and with no leading word -
 * the stage line above already names the phase.
 */
static unsigned int print_detail_line(void)
{
	s_printf("%*s", STAGE_PREFIX_W + 2, "");

	if (pdd.phase) {
		uint64_t done = pdd.done, queued = pdd.queued;
		uint64_t total = pdd.estimate > queued ? pdd.estimate : queued;
		uint64_t sd = search_processed, st = search_total;
		bool pool_idle = true;

		/*
		 * The dedupe pool drains between batches while the main thread
		 * loads / groups the next batch, so every worker slot sits idle for
		 * a beat. Detect that and surface the current activity, so those
		 * pauses read as work-in-progress rather than a hang.
		 */
		for (unsigned int i = 0; i < pscan.thread_count; i++)
			if (pscan.threads[i]->status != thread_idle) {
				pool_idle = false;
				break;
			}

		/*
		 * Before the first group is deduped there is no numeric progress
		 * yet - show what the phase is doing (analyzing duplicates, loading
		 * identical files, ...) here under the bar instead of "0 / ~0".
		 */
		if (done == 0 && pdd.activity) {
			fprintf(R, "%s", pdd.activity);
			if (st) {
				detail_sep();
				fprintf(R, "%s/%s files", group_u64(sd), group_u64(st));
			}
			fputc('\n', R);
			return 1;
		}

		fprintf(R, "%s%s%s / ~%s groups",
		       col_bold, group_u64(done), col_reset, group_u64(total));
		if (pdd.batches > 1) {
			detail_sep();
			fprintf(R, "batch %u/%u", pdd.batch, pdd.batches);
		}
		if (st) {
			detail_sep();
			fprintf(R, "searching extents %s/%s", group_u64(sd), group_u64(st));
		} else if (pool_idle && pdd.activity) {
			detail_sep();
			fprintf(R, "%s", pdd.activity);
		}
		detail_sep();
		fprintf(R, "reclaimed %s%s%s\n", col_green,
		       human_size(pdd.reclaimed), col_reset);
		return 1;
	}

	if (!pscan.listing_completed) {
		/*
		 * files_examined is the cumulative count of files the walk has
		 * visited (reset once at pscan_run); total_files_count is how many
		 * of them need (re)hashing. Both climb monotonically during listing.
		 */
		fprintf(R, "%s%s%s files", col_bold,
		       group_u64(pscan.files_examined), col_reset);
		detail_sep();
		fprintf(R, "%s%s%s need hashing", col_bold,
		       group_u64(pscan.total_files_count), col_reset);
		print_hash_rate();	/* hashing overlaps the walk */
		fputc('\n', R);
		return 1;
	}

	{
		uint64_t tf = pscan.total_files_count, tb = pscan.total_bytes_count;

		fprintf(R, "%s%s%s / %s files", col_bold,
		       group_u64(files_scanned), col_reset, group_u64(tf));
		detail_sep();
		fprintf(R, "%s / %s", human_size(bytes_scanned), human_size(tb));
		print_hash_rate();
		fputc('\n', R);
		return 1;
	}
}

/* Render the whole live totals block (stage line, bar, detail). */
static unsigned int print_total_progress(void)
{
	unsigned int lines = 0;

	lines += print_stage_line();
	lines += print_bar_line();
	lines += print_detail_line();
	return lines;
}

static void prepare_screen_area(void)
{
	/*
	 * The relative-redraw model self-manages: the next print_progress()
	 * draws the block at the current cursor, and later ones move up
	 * drawn_lines to redraw in place. Just declare "no block drawn yet".
	 */
	drawn_lines = 0;
}

/* Refresh the per-run scanned totals from the live slots. Caller holds mutex. */
static void sum_scanned(void)
{
	files_scanned = bytes_scanned = 0;
	for (unsigned int i = 0; i < pscan.thread_count; i++) {
		files_scanned += pscan.threads[i]->total_scanned_files;
		bytes_scanned += pscan.threads[i]->total_scanned_bytes;
	}
}

/*
 * Copy `line` (one row, without its newline) to stdout, cut to `cols` visible
 * columns. Escape sequences take no column, and a UTF-8 character takes one -
 * every glyph the block draws is one column wide.
 */
static void put_fitted(const char *line, size_t len, unsigned int cols)
{
	unsigned int used = 0;
	size_t i = 0;

	while (i < len) {
		size_t n = 1;

		if (line[i] == '\33') {		/* CSI: ESC [ params final */
			n = 2;
			while (i + n < len && !(line[i + n] >= 0x40 &&
						line[i + n] <= 0x7e))
				n++;
			n++;
		} else {
			if (used == cols)
				break;
			used++;
			while (i + n < len &&
			       ((unsigned char)line[i + n] & 0xc0) == 0x80)
				n++;
		}
		fwrite(line + i, 1, n > len - i ? len - i : n, stdout);
		i += n;
	}
	/* Whatever was cut may have held the SGR reset. */
	if (i < len)
		fputs(col_reset, stdout);
}

/*
 * The block as rows of at most the terminal's width, and no taller than it
 * (#286). Only the worker rows were fitted, so at 80 columns the dedupe detail
 * line wrapped, drawn_lines counted one row too few, and each redraw left a
 * stale row behind; a block taller than the terminal did the same. Rendered
 * into a buffer so every line can be cut the same way.
 */
static void *print_progress(void)
{
	unsigned int lines = 0, rows = w_row, workers = pscan.thread_count;
	unsigned int cols = w_col;
	char *buf = NULL;
	size_t size = 0;
	FILE *mem;

	sum_scanned();

	progress_home();	/* back to the top of the block we drew last time */

	/*
	 * Four rows below the workers (spacer, stage, bar, detail) and one for
	 * the cursor: the rest is what the workers get.
	 */
	if (tty && rows && rows != UINT_MAX && workers + 5 > rows)
		workers = rows > 6 ? rows - 6 : 1;

	mem = open_memstream(&buf, &size);
	rout = mem;

	/* Worker lines on top, numbered 1..N (the slot index, not the pid). */
	for (unsigned int i = 0; i < workers; i++) {
		print_thread_progress(pscan.threads[i], i + 1);
		lines++;
	}
	if (workers < pscan.thread_count) {
		s_printf("%s  … %u more%s\n", col_dim,
			 pscan.thread_count - workers, col_reset);
		lines++;
	}

	/* One blank spacer line between the workers and the stage indicator. */
	s_printf("\n");
	lines++;

	lines += print_total_progress();

	if (mem) {
		fclose(mem);
		rout = NULL;
		for (char *p = buf; p < buf + size;) {
			char *nl = memchr(p, '\n', buf + size - p);
			size_t len = nl ? (size_t)(nl - p) : (size_t)(buf + size - p);

			if (tty && cols != UINT_MAX)
				put_fitted(p, len, cols);
			else
				fwrite(p, 1, len, stdout);
			if (nl)
				putchar('\n');
			p += len + (nl ? 1 : 0);
		}
		free(buf);
	}

	progress_wipe();	/* drop any rows a taller previous render left */
	drawn_lines = lines;

	return NULL;
}

/* The live edge for the JSON stream: scanning and hashing overlap, so the
 * hashing tick begins once the listing is complete; dedupe once it starts. */
enum jphase { JP_SCAN, JP_HASH, JP_DEDUPE };

static enum jphase json_phase(void)
{
	return pdd.phase ? JP_DEDUPE :
	       (pscan.listing_completed ? JP_HASH : JP_SCAN);
}

/*
 * One newline-delimited JSON progress object on stderr for the given phase.
 * Numbers are raw (bytes, file/group counts); *_sec fields are seconds. Fields
 * that are not yet measurable (ETA, rate) are simply omitted. Consumers read a
 * line at a time and can ignore any line that is not valid JSON (e.g. an
 * interleaved error). files_scanned/bytes_scanned are the per-run sums the
 * caller refreshed this tick. See docs/man/oans.md.
 */
static void emit_json_progress(enum jphase phase)
{
	double elapsed = elapsed_seconds();
	/*
	 * Built in memory and written once (#286): a record made of several
	 * fprintf()s on unbuffered stderr could have an eprintf() from a worker
	 * land between them, and the consumer then got two lines that do not
	 * parse.
	 */
	char *buf = NULL;
	size_t size = 0;
	FILE *out = open_memstream(&buf, &size);

	if (!out)
		return;

	switch (phase) {
	case JP_DEDUPE: {
		uint64_t done = pdd.done, queued = pdd.queued;
		uint64_t total = pdd.estimate > queued ? pdd.estimate : queued;
		uint64_t st = search_total, sd = search_processed;
		uint64_t wdone = pdd.work_done_bytes;
		uint64_t wtotal = work_total_clamped();
		double de = (g_get_monotonic_time() - pdd.start_us) / 1e6;
		/* Machine consumers get the byte-weighted ETA when available. */
		double eta = wtotal ? dedupe_eta_seconds(wdone, wtotal, de)
				    : dedupe_eta_seconds(done, total, de);

		/* Raw values (no monotone clamp): consumers want truth. */
		fprintf(out, "{\"phase\":\"dedupe\",\"elapsed_sec\":%.2f,"
			"\"groups\":%" PRIu64 ",\"groups_total\":%" PRIu64 ","
			"\"work_done_bytes\":%" PRIu64 ","
			"\"work_total_bytes\":%" PRIu64 ","
			"\"reclaimed_bytes\":%" PRIu64, elapsed, done, total,
			wdone, wtotal, (uint64_t)pdd.reclaimed);
		if (pdd.activity)
			fprintf(out, ",\"activity\":\"%s\"", pdd.activity);
		if (st)
			fprintf(out, ",\"search_files\":%" PRIu64 ","
				"\"search_files_total\":%" PRIu64, sd, st);
		if (eta > 0.0)
			fprintf(out, ",\"eta_sec\":%.1f", eta);
		break;
	}
	case JP_SCAN:
		fprintf(out, "{\"phase\":\"scanning\",\"elapsed_sec\":%.2f,"
			"\"files_examined\":%" PRIu64 ",\"files_to_hash\":%" PRIu64,
			elapsed, pscan.files_examined, pscan.total_files_count);
		break;
	case JP_HASH: {
		uint64_t tf = pscan.total_files_count, tb = pscan.total_bytes_count;

		fprintf(out, "{\"phase\":\"hashing\",\"elapsed_sec\":%.2f,"
			"\"files\":%" PRIu64 ",\"files_total\":%" PRIu64 ","
			"\"bytes\":%" PRIu64 ",\"bytes_total\":%" PRIu64,
			elapsed, files_scanned, tf, bytes_scanned, tb);
		if (bytes_scanned && elapsed > 1.0) {
			double eta = scan_eta_seconds(bytes_scanned, files_scanned,
						      tb, tf, eta_file_weight, elapsed);

			fprintf(out, ",\"bytes_per_sec\":%.0f",
				bytes_scanned / elapsed);
			if (eta > 0.0)
				fprintf(out, ",\"eta_sec\":%.1f", eta);
		}
		break;
	}
	}
	fprintf(out, "}\n");
	fclose(out);
	fwrite(buf, 1, size, stderr);
	fflush(stderr);
	free(buf);
}

/* Emitted once at the end of a run when --progress=json is set. */
void pscan_json_done(uint64_t files_scanned, uint64_t groups, uint64_t reclaimed)
{
	if (!progress_json)
		return;
	fprintf(stderr, "{\"event\":\"done\",\"elapsed_sec\":%.2f,"
		"\"files_scanned\":%" PRIu64 ",\"groups_deduped\":%" PRIu64 ","
		"\"reclaimed_bytes\":%" PRIu64 "}\n",
		elapsed_seconds(), files_scanned, groups, reclaimed);
	fflush(stderr);
}

static void *pscan_progress_thread(void * p)
{
	struct winsize w;
	gint64 json_last = 0;	/* monotonic us of the last JSON emit */
	enum jphase json_last_phase = -1;

	do {
		if (progress_json) {
			gint64 now = g_get_monotonic_time();
			enum jphase phase = json_phase();

			/* Emit ~1/s, but always right away on a phase change so every
			 * phase is reported even on a fast run. The sums are refreshed
			 * only for the emit that reads them: ticking them every 100ms
			 * took pscan.mutex - which every worker contends for - to
			 * produce a value that was overwritten unused nine times out of
			 * ten, and never read at all outside the hashing phase. */
			if (phase != json_last_phase || now - json_last >= 1000000) {
				if (phase == JP_HASH) {
					g_mutex_lock(&pscan.mutex);
					sum_scanned();
					g_mutex_unlock(&pscan.mutex);
				}
				emit_json_progress(phase);
				json_last = now;
				json_last_phase = phase;
			}
			usleep(REDRAW_MS * 1000);
			continue;
		}

		/* Refresh the tty properties. Some ttys (e.g. bare ptys)
		 * report a zero width; treat that as "don't truncate". */
		if (tty && ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0) {
			w_col = w.ws_col ? w.ws_col : UINT_MAX;
			w_row = w.ws_row ? w.ws_row : UINT_MAX;
		} else {
			w_col = w_row = UINT_MAX;
		}

		g_mutex_lock(&pscan.mutex);
		print_progress();
		g_mutex_unlock(&pscan.mutex);

		spin_frame++;	/* advance every spinner + the indeterminate bar */

		/* Do not waste too much cpu */
		usleep(1000 * (tty ? REDRAW_MS : REDRAW_LOG_MS));
	} while (printer_running);

	return NULL;
}

static void pscan_free_threads(void)
{
	for (unsigned int i = 0; i < pscan.thread_count; i++)
		free(pscan.threads[i]);
	free(pscan.threads);
	pscan.threads = NULL;
	pscan.thread_count = 0;
}

/*
 * Allocate a fresh slot, already claimed by `tid`, and publish it. The status
 * is set before publication: the moment the slot is in pscan.threads a
 * concurrent pscan_claim_slot() may look at it, and a still-idle slot there
 * would be handed to a second worker.
 */
static struct pscan_thread *pscan_register_thread(pid_t tid,
						  enum pscan_thread_status status)
{
	struct pscan_thread *tprogress = calloc(1, sizeof(struct pscan_thread));
	struct pscan_thread **threads;

	abort_on(!tprogress);
	tprogress->tid = tid;
	tprogress->status = status;

	g_mutex_lock(&pscan.mutex);
	threads = realloc(pscan.threads, (pscan.thread_count + 1) *
					 sizeof(struct pscan_thread *));
	abort_on(!threads);
	pscan.threads = threads;
	pscan.threads[pscan.thread_count] = tprogress;
	pscan.thread_count++;
	g_mutex_unlock(&pscan.mutex);
	return tprogress;
}

void pscan_run(void)
{
	tty = isatty(STDOUT_FILENO);

	/* Scanning and hashing run together from the start; dedupe follows. */
	stage_set(STAGE_SCAN, ST_RUNNING);
	stage_set(STAGE_HASH, ST_RUNNING);
	stage_set(STAGE_DEDUPE, ST_PENDING);
	stage_set(STAGE_DONE, ST_PENDING);
	spin_frame = 0;
	pscan.files_examined = 0;	/* cumulative walk count, climbs to the total */

	if (tty && !progress_json) {
		cursor_hide();
		prepare_screen_area();
	}

	printer_start(pscan_progress_thread);
}

void pscan_join(bool continues)
{
	printer_stop();

	/* The listing is done (STAGE_SCAN) and the csum pool has drained. */
	stage_set(STAGE_HASH, ST_DONE);

	/* JSON mode draws no block: nothing to leave or wipe, just release the
	 * scan slots (the dedupe phase re-claims its own). */
	if (progress_json) {
		pscan_free_threads();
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
		 */
		g_mutex_lock(&pscan.mutex);
		print_progress();
		g_mutex_unlock(&pscan.mutex);
		return;
	}

	/*
	 * No live dedupe follows (print-only / non-tty / -v): wipe the live area
	 * clean so the report or the next output starts on a fresh line. No
	 * summary is left behind.
	 */
	cursor_show();
	progress_home();
	progress_wipe();
	drawn_lines = 0;
	pscan_free_threads();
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
	printer_stop();
	if (!progress_json) {
		if (block_live()) {
			progress_home();
			progress_wipe();
			drawn_lines = 0;
		}
		cursor_show();
		fflush(stdout);
	}
	pscan_free_threads();
}

void pscan_reset_thread(struct pscan_thread **progress)
{
	/*
	 * The churning dedupe pool re-claims a slot per work item, so its reset
	 * is just "finish this file's accounting, then park the slot idle" - the
	 * two persistent-slot primitives composed, so the byte reconciliation has
	 * a single source of truth.
	 */
	pscan_finish_file(progress);
	if (progress && *progress)
		pscan_slot_idle(*progress);
}

/*
 * Roll a persistently-held slot from one file to the next: do the per-file
 * accounting pscan_reset_thread() does (reconcile scanned-vs-total bytes, bump
 * the file count) but leave the slot claimed and non-idle, so a worker that
 * hands off directly to its next file never flashes "idle" in the microsecond
 * gap between them. The status/path stay showing the just-finished file until
 * the next one overwrites them. _cleanup_ compatible.
 */
void pscan_finish_file(struct pscan_thread **progress)
{
	uint64_t scanned, total;

	if (!progress || !*progress)
		return;
	scanned = (*progress)->file_scanned_bytes;
	total = (*progress)->file_total_bytes;

	/*
	 * The file may have shrunk between the statx and the end of the scan;
	 * fake-fill the missing bytes so the global progress doesn't diverge.
	 * It may also have grown, so trim the overshoot.
	 */
	if (scanned < total)
		(*progress)->total_scanned_bytes += total - scanned;
	if (scanned > total)
		(*progress)->total_scanned_bytes -= scanned - total;

	(*progress)->total_scanned_files++;
}

/*
 * Point a claimed slot at its current unit of work. The path is a plain string
 * the renderer reads under pscan.mutex, so the write takes that mutex too; the
 * byte fields are atomic and need no lock.
 */
void pscan_set_file(struct pscan_thread *slot, const char *path,
		    uint64_t total_bytes)
{
	if (!slot)
		return;

	g_mutex_lock(&pscan.mutex);
	progress_copy_path(slot->file_path, sizeof(slot->file_path), path);
	g_mutex_unlock(&pscan.mutex);

	slot->file_total_bytes = total_bytes;
	slot->file_scanned_bytes = 0;
}

/*
 * Park a persistently-held slot as idle once its worker has no more work (drain).
 * No per-file accounting - pscan_finish_file() already ran for the last file.
 */
void pscan_slot_idle(struct pscan_thread *slot)
{
	if (!slot)
		return;
	/*
	 * Park the slot under the same mutex pscan_claim_slot() scans with, so
	 * that lock is the handoff edge to whichever worker picks it up next.
	 * (Every other slot field is either _Atomic or written under this mutex.)
	 */
	g_mutex_lock(&pscan.mutex);
	slot->file_path[0] = '\0';
	slot->status = thread_idle;
	slot->waiting_since = 0;
	g_mutex_unlock(&pscan.mutex);
}

/* See progress.h: the worker publishes the wait, slot_is_idle() judges it. */
void pscan_slot_waiting(struct pscan_thread *slot, bool waiting)
{
	if (!slot)
		return;
	slot->waiting_since = waiting ? g_get_monotonic_time() : 0;
}

/* Erase the live block, print where it sat (that row becomes scrollback), then
 * redraw the block below the message. */
static void print_above_block(FILE *stream, const char *fmt, va_list args)
{
	/* JSON mode draws no block, so a routed message is just a plain print
	 * on the caller's stream. */
	if (progress_json) {
		vfprintf(stream, fmt, args);
		fflush(stream);
		return;
	}

	g_mutex_lock(&pscan.mutex);

	/*
	 * Redraw only a block that is on screen (#286). Into a file or a pipe
	 * there is none, and every message used to be followed by a full block
	 * dump - 163 lines for a 30-file -v run. And while the search's own
	 * printer runs, the scan block is long gone: redrawing it put a stale
	 * "hashing 0%" block under the next message, for the rest of the run.
	 */
	bool live = block_live();

	if (live) {
		progress_home();
		progress_wipe();
		drawn_lines = 0;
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
		print_progress();
	g_mutex_unlock(&pscan.mutex);
}

/*
 * Print a message without disturbing the live block (see block_live()). The
 * message lands above the block and scrolls away as history, and always on the
 * caller's `stream`: routing used to force every message to stdout, so whether
 * an eprintf() reached stderr depended on whether a block happened to be up,
 * and `2>errors.log` silently lost exactly the errors raised mid-run (#203).
 *
 * Two states count as "a block to work around", and missing either one is what
 * #179 was: a printer thread is animating it, *or* one is simply sitting there
 * with nobody drawing - the scan hands its block to the dedupe phase
 * (pscan_join(continues=true) ... pdedupe_begin()) with no printer alive across
 * the gap. Testing `printer` first also keeps drawn_lines from being read while
 * a printer thread could be writing it.
 *
 * One call is one erase/print/redraw cycle, so callers pass whole lines: a
 * message assembled from several calls would redraw the block between the
 * pieces.
 */
void progress_printf(FILE *stream, const char *fmt, ...)
{
	va_list args;
	/*
	 * Callers print an error and then count it by errno - `eprintf(...,
	 * strerror(errno)); filescan_count_errno_skip(errno);` is the idiom in
	 * two dozen places - and stdio, the redraw's buffer and free() are all
	 * free to change errno. A permission error then counted as "unreadable".
	 */
	int saved_errno = errno;

	va_start(args, fmt);
	if (printer || block_live())
		print_above_block(stream, fmt, args);
	else
		vfprintf(stream, fmt, args);
	va_end(args);
	errno = saved_errno;
}

/*
 * Claim a per-thread display slot for one unit of work (a file scan, a dedupe
 * group). Worker pools churn OS threads (glib reaps idle pool threads and
 * spawns fresh ones), so slots are claimed per work item and released via
 * pscan_reset_thread() instead of being tied to the OS thread - dead threads
 * can't strand "idle" lines and the number of live slots stays bounded by the
 * pool size instead of growing with thread turnover.
 */
struct pscan_thread *pscan_claim_slot(pid_t tid,
				      enum pscan_thread_status status)
{
	struct pscan_thread *slot = NULL;

	g_mutex_lock(&pscan.mutex);
	for (unsigned int i = 0; i < pscan.thread_count; i++) {
		/*
		 * Only a released slot is free. A persistent worker waiting for
		 * its next file keeps a non-idle status (that is what
		 * waiting_since exists to soften, in the renderer only), so its
		 * line is never handed to a sibling.
		 */
		if (pscan.threads[i]->status == thread_idle) {
			slot = pscan.threads[i];
			slot->tid = tid;
			slot->status = status;
			break;
		}
	}
	g_mutex_unlock(&pscan.mutex);

	if (!slot)
		slot = pscan_register_thread(tid, status);
	return slot;
}

void pdedupe_begin(unsigned int batches)
{
	pdd.done = 0;
	pdd.queued = 0;
	pdd.reclaimed = 0;
	pdd.net_shared = 0;
	pdd.estimate = 0;		/* set later via pdedupe_set_estimate() */
	pdd.work_done_bytes = 0;
	pdd.work_total_bytes = 0;	/* set later via pdedupe_set_work_total() */
	pdd.pushed_bytes = 0;
	pdd.shown_pct = 0;
	pdd.batches = batches;
	pdd.batch = batches ? 1 : 0;
	pdd.activity = "analyzing duplicates";
	pdd.start_us = g_get_monotonic_time();
	pdd.phase = true;

	/* Reaching dedupe means scanning and hashing are behind us. */
	stage_set(STAGE_SCAN, ST_DONE);
	stage_set(STAGE_HASH, ST_DONE);
	stage_set(STAGE_DEDUPE, ST_RUNNING);
	stage_set(STAGE_DONE, ST_PENDING);
	spin_frame = 0;

	/*
	 * JSON progress runs regardless of tty/-q/-v (it draws no block). The
	 * interactive block only makes sense on a tty; under -v the per-group
	 * notices would fight the redraws, and -q wants silence. The counters
	 * above accumulate regardless, for the final summary.
	 */
	if (!progress_json && (quiet || verbose || !isatty(STDOUT_FILENO)))
		return;

	if (!progress_json) {
		tty = true;
		cursor_hide();	/* a no-op if the scan already did */
		/*
		 * Do NOT reset drawn_lines here: the scan left its block in place
		 * (see pscan_join with continues=true), so the first dedupe render
		 * redraws over that same block, keeping the worker list continuous.
		 * When there was no scan block (drawn_lines already 0) it draws fresh.
		 */
	}
	printer_start(pscan_progress_thread);
}

void pdedupe_end(void)
{
	/* Whole run is finished: tick dedupe and done. */
	stage_set(STAGE_DEDUPE, ST_DONE);
	stage_set(STAGE_DONE, ST_DONE);

	if (printer) {
		printer_stop();

		/* Show the cursor again, wipe the live block, and leave the
		 * fully-ticked stage line in place; the caller prints the final
		 * summary below it. (JSON mode drew no block.) */
		if (!progress_json) {
			cursor_show();
			progress_home();
			progress_wipe();
			drawn_lines = 0;
			print_stage_line();
			fflush(stdout);
		}
	}

	/*
	 * Emit one last dedupe record with the settled totals. The ~1/s printer
	 * cadence otherwise leaves the final JSONL record showing mid-phase
	 * progress on a fast run, so machine consumers would never see
	 * work_done_bytes reach work_total_bytes. Done after the printer joins
	 * (single writer to stderr) but before pdd.phase clears.
	 */
	if (progress_json)
		emit_json_progress(JP_DEDUPE);

	pscan_free_threads();
	pdd.phase = false;
}

void pdedupe_set_batch(unsigned int cur)
{
	pdd.batch = cur;
}

void pdedupe_set_activity(const char *activity)
{
	pdd.activity = activity;
}

void pdedupe_set_estimate(uint64_t estimated_groups)
{
	pdd.estimate = estimated_groups;
}

void pdedupe_add_queued(uint64_t ngroups)
{
	atomic_fetch_add(&pdd.queued, ngroups);
}

void pdedupe_set_work_total(uint64_t bytes)
{
	pdd.work_total_bytes = bytes;
}

void pdedupe_add_work_done(uint64_t bytes)
{
	atomic_fetch_add(&pdd.work_done_bytes, bytes);
}

/*
 * A group of W0 = de_len*(de_num_dupes-1) bytes was pushed to the pool. Track
 * the running sum so the renderer can clamp the total up (total = max(upfront,
 * pushed)) - the byte analog of the old max(estimate, queued). With an exact
 * upfront total this only engages for block-hash-discovered work.
 */
void pdedupe_add_pushed_work(uint64_t bytes)
{
	atomic_fetch_add(&pdd.pushed_bytes, bytes);
}

void pdedupe_group_done(uint64_t reclaimed_bytes, uint64_t net_shared_bytes)
{
	atomic_fetch_add(&pdd.done, 1);
	atomic_fetch_add(&pdd.reclaimed, reclaimed_bytes);
	atomic_fetch_add(&pdd.net_shared, net_shared_bytes);
}

void pdedupe_counters(uint64_t *groups, uint64_t *reclaimed, uint64_t *net_shared)
{
	*groups = pdd.done;
	*reclaimed = pdd.reclaimed;
	if (net_shared)
		*net_shared = pdd.net_shared;
}

static int search_last_pos;

static void *psearch_progress_thread(void * p)
{
	int last_pos = search_last_pos;

	do {
		int pos;
		int width = 40;

		/* Guard the empty-search case so pos is 0, not NaN (#348). */
		pos = search_total ?
			(float) search_processed / search_total * width : width;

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
		usleep(100 * 1000);
	} while (printer_running);
	printf("\n");
	return NULL;
}

void psearch_run(uint64_t num_filerecs)
{
	search_processed = 0;
	search_total = num_filerecs;

	/*
	 * During the dedupe phase the search is rendered as a live count on
	 * the shared status area; the standalone bar is only for runs without
	 * that area (e.g. print-only mode).
	 */
	if (pdd.phase) {
		pdedupe_set_activity("searching block-level matches");
		return;
	}
	/*
	 * A bar redrawn with '\r' is for a terminal (#286): into a pipe it wrote
	 * "\r[%    ]" lines, and -q asked for nothing at all. And each search
	 * starts from an empty bar; the position used to be a static that only
	 * the first pass ever saw below the end.
	 */
	if (quiet || progress_json || !isatty(STDOUT_FILENO))
		return;
	search_last_pos = -1;
	printer_start(psearch_progress_thread);
}

void psearch_join(void)
{
	if (pdd.phase) {
		search_total = 0;
		search_processed = 0;
		return;
	}
	printer_stop();
}

void psearch_update_processed_count(unsigned int processed)
{
	atomic_fetch_add(&search_processed, processed);
}
