/*
 * progress_tty.c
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
 * The live progress block: a blank spacer (it sets the block off from the
 * messages printed above it), the stage line, up to WORKER_ROWS_MAX worker
 * rows (the biggest files in progress, biggest first), a summary line over
 * every worker slot, then the current stage's bar with its numbers on the
 * same line. Each render
 * moves up the rows the last one drew (progress_home()), redraws every row
 * cleared to its end, and erases whatever a taller previous render left below
 * (progress_wipe()). Messages printed while the block is up go above it
 * (progress_printer.c).
 *
 * If stdout is not a tty, no escape codes are printed, so this acts as an
 * append-only progress log.
 *
 * Everything here reads the state it is handed; nothing names the instance.
 */
#include <sys/ioctl.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#include "debug.h"
#include "util.h"
#include "term.h"
#include "progress.h"
#include "progress_int.h"

/*
 * Is a block on screen, with drawn_lines saying how far above the cursor it
 * starts? Everything written while that holds has to go through
 * log_printf(), or the cursor drifts down without drawn_lines following,
 * the next progress_home() lands *inside* the block, and its erase-below both
 * strands the rows it skipped and wipes the message that caused it (#179).
 */
bool progress_block_live(const struct progress_state *ps)
{
	return ps->term.tty && ps->term.drawn_lines != 0;
}

void progress_cursor_hide(struct progress_state *ps)
{
	printf("\33[?25l");
	ps->term.cursor_hidden = true;
}

void progress_cursor_show(struct progress_state *ps)
{
	if (ps->term.cursor_hidden)
		printf("\33[?25h");
	ps->term.cursor_hidden = false;
}

/* Where the block is rendered: see progress_term.rout. */
static FILE *render_to(const struct progress_state *ps)
{
	return ps->term.rout ? ps->term.rout : stdout;
}

#define s_printf(ps, args...) do {					\
	if ((ps)->term.tty)						\
		fprintf(render_to(ps), "\33[K");				\
	fprintf(render_to(ps), args);						\
} while (0)

/* Move the cursor to the top-left of the block drawn in the previous render. */
void progress_home(struct progress_state *ps)
{
	if (progress_block_live(ps))
		printf("\33[%uA\r", ps->term.drawn_lines);
}

/* Erase from the cursor to the end of the screen (removes any rows a taller
 * previous render left below the current one). */
void progress_wipe(struct progress_state *ps)
{
	if (ps->term.tty)
		printf("\33[J");
}

/* Refresh the tty properties. Some ttys (e.g. bare ptys) report a zero
 * width; treat that as "don't truncate". */
void progress_tty_measure(struct progress_state *ps)
{
	struct winsize w;

	if (ps->term.tty && ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0) {
		ps->term.w_col = w.ws_col ? w.ws_col : UINT_MAX;
		ps->term.w_row = w.ws_row ? w.ws_row : UINT_MAX;
	} else {
		ps->term.w_col = ps->term.w_row = UINT_MAX;
	}
}

#define percent(val1, val2) \
	((val2) ? (double) (val1) / (double) (val2) * 100 : 0.0)

#define BUF_LEN 10*1024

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

/* Braille spinner cycle; one frame advances per render (the printer thread in
 * progress_printer.c advances term.spin_frame). */
static const char *const spinner_frames[] = {
	"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏",
};
static const char *spinner_glyph(const struct progress_state *ps)
{
	return ps->term.tty ? spinner_frames[ps->term.spin_frame % ARRAY_SIZE(spinner_frames)]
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
#define STATUS_COL_W	6	/* widest summary_word() ("commit", "dedupe") */
/* Worker-line left column: status + gap(2) before the path. */
#define WORKER_LEFT_W	(STATUS_COL_W + 2)
/* The bar line's columns before its first field: prefix, gap, [bar]. */
#define BAR_LINE_W	(STAGE_PREFIX_W + 2 + 1 + BAR_WIDTH + 1)

/*
 * How long a worker may wait for its next unit of work before its line reads
 * "idle" rather than the status the last one left behind. Longer than a redraw,
 * so the sub-millisecond gaps between two small files never flicker; short
 * enough that a starved pool stops lying within a blink.
 */
#define IDLE_AFTER_US	(2 * REDRAW_MS * G_TIME_SPAN_MILLISECOND)

/*
 * Worker rows at most. A known SSD gets 32 csum workers, and 32 rows, most of
 * them idle at any moment, buried the stage line; the summary line below the
 * rows covers every slot anyway.
 */
#define WORKER_ROWS_MAX	8
/* Cells in the summary line's bar at most; a dim "…" says it was cut. */
#define SUMMARY_BAR_MAX	64
/*
 * Time constant of the summary's moving average. On small files the workers
 * pick up and finish files many times per frame, so one frame's counts are a
 * coin toss; a second averages about ten redraws, and a real shift (the pool
 * starving as the walk ends, or every worker blocking on the lock) still
 * shows within a second or two.
 */
#define SUMMARY_TAU_US	G_TIME_SPAN_SECOND
/* Slots a frame snapshots on the stack; more take one allocation. */
#define VIEWS_ON_STACK	64

/*
 * A line of fields after a bar (the summary and the stage bar line) that
 * drops whole fields from its end: a field is drawn only if it fits, and
 * once one does not, no later one is. A narrow terminal loses the last
 * fields rather than put_fitted() cutting one in half ("· 116"). The first
 * field follows two spaces, every later one the dim " · ".
 */
struct fields {
	unsigned int	width;	/* visible columns the line may take */
	unsigned int	used;	/* columns drawn so far (the bar, the fields) */
	unsigned int	count;	/* fields drawn */
	bool		full;	/* a field was left out: so is every later one */
};

/* Visible columns a block line may take: no limit off a tty, 80 if the tty
 * reports none. */
static unsigned int line_width(const struct progress_state *ps)
{
	if (!ps->term.tty)
		return UINT_MAX;
	return ps->term.w_col == UINT_MAX ? 80 : ps->term.w_col;
}

/* Visible columns of `s`: CSI escapes take none, a UTF-8 character one. */
static unsigned int visible_cols(const char *s)
{
	unsigned int cols = 0;

	while (*s) {
		if (s[0] == '\33' && s[1] == '[') {
			s += 2;
			while (*s && !(*s >= 0x40 && *s <= 0x7e))
				s++;
			if (*s)
				s++;
			continue;
		}
		if (((unsigned char)*s & 0xc0) != 0x80)
			cols++;
		s++;
	}
	return cols;
}

static void put_field(const struct progress_state *ps, struct fields *f,
		      const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void put_field(const struct progress_state *ps, struct fields *f,
		      const char *fmt, ...)
{
	char buf[256];
	unsigned int w;
	va_list ap;

	if (f->full)
		return;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	w = (f->count ? 3 : 2) + visible_cols(buf);
	if (f->used > f->width || w > f->width - f->used) {
		f->full = true;
		return;
	}
	f->used += w;
	if (f->count++)
		fprintf(render_to(ps), " %s·%s ", col_dim, col_reset);
	else
		fputs("  ", render_to(ps));
	fputs(buf, render_to(ps));
}

/*
 * A state's word, in the worker rows and the summary's counts alike. Short:
 * at 80 columns the bar of 32 slots and the busy share left room for the
 * hashing and mapping counts only with the longer words ("wait lock"), and
 * the wait-lock count, the one that shows the workers blocking on the
 * hashfile, was the first dropped. The rows' status column is as wide as the
 * widest (STATUS_COL_W).
 */
static const char *summary_word(enum pscan_thread_status s)
{
	switch (s) {
	case thread_idle:		return "idle";
	case thread_mapping:		return "map";
	case thread_scanning:		return "hash";
	case thread_waiting_lock:	return "lock";
	case thread_committing:		return "commit";
	case thread_deduping:		return "dedupe";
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
 * status outlives the file - see pscan_slot_waiting). view_slot() asks.
 */
static bool reads_idle(enum pscan_thread_status status, gint64 since, gint64 now)
{
	return status == thread_idle || (since && now - since > IDLE_AFTER_US);
}

/*
 * One worker slot as this frame draws it. Each atomic is read once, so a row's
 * place in the sort and what the row shows come from the same instant.
 * file_path is read through `t`: it holds still because the renderer runs
 * under scan.mutex, which pscan_set_file() takes to write it.
 */
struct slot_view {
	struct pscan_thread		*t;
	unsigned int			slot;	/* index in scan.threads: ties */
	enum pscan_thread_status	status;	/* thread_idle if it reads idle */
	uint64_t			done, total;
};

static void view_slot(struct slot_view *v, struct pscan_thread *t,
		      unsigned int slot, gint64 now)
{
	enum pscan_thread_status status = t->status;

	v->t = t;
	v->slot = slot;
	v->status = reads_idle(status, t->waiting_since, now) ? thread_idle : status;
	v->done = t->file_scanned_bytes;
	v->total = t->file_total_bytes;
}

/*
 * The biggest files in progress first, idle slots after every busy one (an
 * idle slot's sizes are stale), ties by slot number. A file keeps its row, and
 * its place, from its first byte to its last; ranking by bytes left put every
 * file that had just started on top of the ones being read.
 */
static int cmp_view(const void *a, const void *b)
{
	const struct slot_view *x = a, *y = b;
	bool xi = x->status == thread_idle, yi = y->status == thread_idle;

	if (xi != yi)
		return xi ? 1 : -1;
	if (!xi && x->total != y->total)
		return x->total > y->total ? -1 : 1;
	return x->slot < y->slot ? -1 : x->slot > y->slot;
}

static void print_thread_progress(struct progress_state *ps,
				  const struct slot_view *v)
{
	char buf[BUF_LEN];
	/* An escaped path can be several times its own length, and the row is
	 * ellipsized to the terminal width afterwards anyway - so size `clean`
	 * for the worst case rather than truncate a name into a different one. */
	char path[PATH_MAX + 4], clean[SANITIZE_CTRL_MAX * PATH_MAX + 1];
	struct pscan_thread *t = v->t;
	const char *src;
	char m_plain[160], m_col[512];
	const char *word = summary_word(v->status);
	const char *wcol = status_color(v->status);
	int avail, termw;

	/* Idle slots are just the dim word - nothing on the right. A pool slot
	 * not registered yet has no `t` at all (frame_slots()). */
	if (v->status == thread_idle) {
		s_printf(ps, "%s%s%s\n", wcol, word, col_reset);
		return;
	}
	src = t->file_path;

	/*
	 * The metrics are built twice: a plain copy (to budget the path width by
	 * visible columns) and a colored copy (what is actually printed). The
	 * done size is bold, the "/" and total are dim, the percent takes the
	 * status color - so the numbers stand out from the path.
	 */
	switch (v->status) {
	case thread_scanning:
	case thread_deduping: {
		char ds[32], ts[32];
		double p = percent(v->done, v->total);

		human_size_snprintf(v->done, ds, sizeof(ds));
		human_size_snprintf(v->total, ts, sizeof(ts));
		snprintf(m_plain, sizeof(m_plain), "%s/%s (%.2f%%)", ds, ts, p);
		snprintf(m_col, sizeof(m_col),
			 "%s%s%s%s/%s%s %s(%.2f%%)%s",
			 col_bold, ds, col_reset, col_dim, ts, col_reset,
			 wcol, p, col_reset);
		break;
	}
	default: {	/* mapping / wait lock / commit: size only, no bytes yet */
		char ss[32];

		human_size_snprintf(v->total, ss, sizeof(ss));
		snprintf(m_plain, sizeof(m_plain), "(size: %s)", ss);
		snprintf(m_col, sizeof(m_col), "%s(size: %s)%s",
			 col_dim, ss, col_reset);
		break;
	}
	}
	/*
	 * Give the path whatever width remains after the status column, a
	 * two-space gap, and the metrics, then shorten its
	 * middle. When the terminal width is unknown (some SSH ptys report 0
	 * columns), fall back to 80 so a long path can't wrap onto a second row
	 * and desync the fixed-height area. Color codes are zero-width, so the
	 * budget is computed from the plain metrics only.
	 */
	termw = (int)(ps->term.w_col == UINT_MAX ? 80 : ps->term.w_col);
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

	snprintf(buf, BUF_LEN, "%s%-*s%s  %s  %s",
		 wcol, STATUS_COL_W, word, col_reset, path, m_col);
	s_printf(ps, "%s\n", buf);
}

/*
 * The summary's states in the order the bar groups them and the counts list
 * them: the work first, then the waits, idle last. struct summary_ema's
 * averages are indexed the same way.
 */
static const enum pscan_thread_status summary_order[] = {
	thread_scanning, thread_deduping, thread_mapping, thread_waiting_lock,
	thread_committing, thread_idle,
};
_Static_assert(ARRAY_SIZE(summary_order) == SUMMARY_STATES,
	       "struct summary_ema holds one average per summary state");

/* Remainders closer than this are a tie, which goes to summary_order. */
#define APPORTION_TIE	1e-9

/*
 * Whole numbers for `k` shares (k <= SUMMARY_STATES) that sum to exactly
 * `total`, by largest remainder: each share's floor, then one more for the
 * shares with the largest remainders until the total is reached. The shares
 * are scaled to `total` first, so a sum a rounding error off still adds up.
 * Equal remainders go in index order, so two states tied at .5 do not trade a
 * cell from frame to frame. All-zero shares give everything to the last one
 * (idle).
 */
static void apportion(const double *share, unsigned int k, unsigned int total,
		      unsigned int *out)
{
	double sum = 0.0, rem[SUMMARY_STATES];
	bool bumped[SUMMARY_STATES] = { false };
	unsigned int given = 0;

	for (unsigned int i = 0; i < k; i++)
		sum += share[i] > 0.0 ? share[i] : 0.0;
	for (unsigned int i = 0; i < k; i++) {
		double q = sum > 0.0 && share[i] > 0.0 ?
			   share[i] * total / sum : 0.0;

		out[i] = (unsigned int)floor(q);
		rem[i] = q - out[i];
		given += out[i];
	}
	if (sum <= 0.0) {
		out[k - 1] = total;
		return;
	}
	while (given < total) {
		unsigned int best = k;

		for (unsigned int i = 0; i < k; i++)
			if (!bumped[i] &&
			    (best == k || rem[i] > rem[best] + APPORTION_TIE))
				best = i;
		if (best == k)		/* every share bumped: float residue */
			best = k - 1;
		bumped[best] = true;
		out[best]++;
		given++;
	}
}

/*
 * One step of the moving average towards this frame's `count` (per state, in
 * summary_order), over `n` slots at monotonic time `now`. The weight is
 * time-based, a = 1 - e^(-dt/tau): renders are not evenly spaced (a routed
 * message redraws between the printer's ticks), and two steps of dt1 and dt2
 * then move the average as far as one of dt1 + dt2. The first frame of a
 * phase, or one over a different slot count, starts at its raw counts rather
 * than ramping up from 0. An all-idle frame shows its counts but does not
 * start the average: a phase draws frames before its workers start (the
 * dedupe phase's "checking for deleted files" takes over the scan's idle
 * slots), and primed there the summary read 1 of 6 busy workers a second
 * later. The first frame with a worker busy starts it.
 */
static void summary_ema_step(struct summary_ema *e, const unsigned int *count,
			     unsigned int n, gint64 now)
{
	double a;

	if (!e->primed || e->n != n) {
		e->primed = false;
		for (unsigned int i = 0; i < SUMMARY_STATES; i++) {
			e->s[i] = count[i];
			if (count[i] && summary_order[i] != thread_idle)
				e->primed = true;
		}
		e->n = n;
		e->last_us = now;
		return;
	}
	a = now > e->last_us ?
	    -expm1(-(double)(now - e->last_us) / SUMMARY_TAU_US) : 0.0;
	for (unsigned int i = 0; i < SUMMARY_STATES; i++)
		e->s[i] += a * (count[i] - e->s[i]);
	e->last_us = now;
}

/*
 * The share of the `n` slots not idle, in percent, rounded; wait lock is
 * busy. From the apportioned cells, not the averages, so it is what a reader
 * gets dividing the counts shown beside it (5 mapping, 27 idle: 16%, where
 * the unrounded averages said 17%).
 */
static unsigned int busy_pct(const unsigned int *cells, unsigned int n)
{
	unsigned int busy = 0;

	for (unsigned int i = 0; i < SUMMARY_STATES; i++)
		if (summary_order[i] != thread_idle)
			busy += cells[i];
	return n ? (200 * busy + n) / (2 * n) : 0;
}

/*
 * The next frame's summary starts at its raw counts again: the dedupe phase
 * takes over the scan's block and slots, and an average of hashing states
 * would take seconds to drain from its counts. Takes scan.mutex, as the
 * renderer that steps the average runs under it.
 */
void progress_tty_summary_reset(struct progress_state *ps)
{
	g_mutex_lock(&ps->scan.mutex);
	ps->term.summary.primed = false;
	g_mutex_unlock(&ps->scan.mutex);
}

/*
 * A bar cell's dot density tells its state, with or without colors: the work
 * full, mapping 6 dots, commit 4, a wait 2 (hashing and deduping never share
 * a pool), idle the dim dot. The color repeats it. With color alone, blue
 * mapping and magenta commit looked alike to a red-blind reader, blue and
 * cyan hashing to a blue-blind one, and a terminal theme can remap any of
 * the eight. Off a tty one letter per state, '-' for idle, as the bar draws
 * '#' and '-'.
 */
static void put_bar_cell(const struct progress_state *ps,
			 enum pscan_thread_status s)
{
	const char *glyph = BAR_FULL;
	char ascii = '-';

	switch (s) {
	case thread_scanning:		ascii = 'h'; break;
	case thread_deduping:		ascii = 'd'; break;
	case thread_mapping:		ascii = 'm'; glyph = "⣶"; break;
	case thread_waiting_lock:	ascii = 'w'; glyph = "⣀"; break;
	case thread_committing:		ascii = 'c'; glyph = "⣤"; break;
	case thread_idle:		break;	/* drawn below */
	}
	if (!ps->term.tty)
		fputc(ascii, render_to(ps));
	else if (s == thread_idle)
		fprintf(render_to(ps), "%s%s%s", col_dim, BAR_EMPTY, col_reset);
	else	/* the color strings are empty with colors off */
		fprintf(render_to(ps), "%s%s%s", status_color(s), glyph,
			col_reset);
}

/*
 * Does this phase's summary list state `s` even at zero? The scan's workers
 * hash, map, wait for the lock and commit; the dedupe's dedupe, wait for the
 * lock and commit (dedupe_queue.c); both go idle. A fixed set keeps every
 * field at its column from frame to frame: leaving out zero counts moved
 * every field after one as it came and went.
 */
static bool phase_state(const struct progress_state *ps,
			enum pscan_thread_status s)
{
	switch (s) {
	case thread_scanning:
	case thread_mapping:
		return !ps->dd.phase;
	case thread_deduping:
		return ps->dd.phase;
	case thread_waiting_lock:
	case thread_committing:
	case thread_idle:
		return true;
	}
	return false;
}

/*
 * The bar: `cells[i]` cells of state summary_order[i], grouped, in that
 * order, at most SUMMARY_BAR_MAX of the `n`, then a dim "…" if that cut it.
 */
static void put_bar(const struct progress_state *ps, const unsigned int *cells,
		    unsigned int n)
{
	unsigned int drawn = 0;

	for (unsigned int i = 0; i < SUMMARY_STATES; i++)
		for (unsigned int c = 0; c < cells[i] && drawn < SUMMARY_BAR_MAX;
		     c++, drawn++)
			put_bar_cell(ps, summary_order[i]);
	if (n > drawn)
		fprintf(render_to(ps), "%s…%s", col_dim, col_reset);
}

/*
 * The line under the worker rows, over every slot (rows or not):
 *
 *   ⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣿⣶⣶⣶⣶⣀···  busy  91% · 24 hash ·  4 map ·  1 lock ·  0 commit ·  3 idle
 *
 * a bar of one cell per slot grouped by state in summary_order, from column 0
 * under the rows' status words, the
 * share of slots not idle, and the count per state in its color. Every field
 * stays at its column from frame to frame: the phase's states are all listed
 * (phase_state(), a zero dim), the counts are padded to the slot count's
 * digits and the share to three. A state outside the phase's set is listed
 * only while a slot is in it, which no worker does. Bar, busy
 * and counts are the moving average of the last second or so (struct
 * summary_ema): on small files the workers change state many times a frame,
 * and the raw counts jumped every redraw. The averages are apportioned to
 * whole slots once, so the bar and the counts agree and add up to the slots.
 * Most important first, and whole fields dropped from the end (struct
 * fields).
 *
 * `v` holds the `nv` slots' snapshots; the line covers `n` slots, at least
 * the busy ones among them: the slots past the busy ones count as idle (see
 * frame_slots()).
 */
static void print_summary(struct progress_state *ps, const struct slot_view *v,
			  unsigned int nv, unsigned int n, gint64 now)
{
	unsigned int count[thread_deduping + 1] = { 0 };
	unsigned int raw[SUMMARY_STATES], cells[SUMMARY_STATES];
	unsigned int bar = n < SUMMARY_BAR_MAX ? n : SUMMARY_BAR_MAX, busy = 0;
	struct fields f = { .width = line_width(ps), .used = bar + (n > bar) };
	int digits = snprintf(NULL, 0, "%u", n);
	struct summary_ema *e = &ps->term.summary;

	for (unsigned int i = 0; i < nv; i++)
		if (v[i].status != thread_idle) {
			count[v[i].status]++;
			busy++;
		}
	count[thread_idle] = n - busy;
	for (unsigned int i = 0; i < SUMMARY_STATES; i++)
		raw[i] = count[summary_order[i]];
	summary_ema_step(e, raw, n, now);
	apportion(e->s, SUMMARY_STATES, n, cells);

	if (ps->term.tty)
		fputs("\33[K", render_to(ps));
	put_bar(ps, cells, n);

	put_field(ps, &f, "busy %s%3u%%%s", col_bold, busy_pct(cells, n),
		  col_reset);
	for (unsigned int i = 0; i < SUMMARY_STATES; i++) {
		enum pscan_thread_status s = summary_order[i];

		if (!cells[i] && !phase_state(ps, s))
			continue;
		put_field(ps, &f, "%s%*u %s%s", cells[i] ? status_color(s) : col_dim,
			  digits, cells[i], summary_word(s), col_reset);
	}
	fputc('\n', render_to(ps));
}

/* The four-word stage line: glyph + word per stage, colored by tri-state. */
unsigned int progress_tty_stage_line(struct progress_state *ps)
{
	if (ps->term.tty)
		fputs("\033[K", render_to(ps));

	for (enum stage s = 0; s < STAGE_COUNT; s++) {
		const char *acc = stage_color(s);

		if (s)
			fputs("   ", render_to(ps));

		switch (ps->stages[s]) {
		case ST_DONE:
			fprintf(render_to(ps), "%s%s%s %s%s%s", col_green, ps->term.tty ? "✔" : "x",
			       col_reset, col_green, stage_name[s], col_reset);
			break;
		case ST_RUNNING:
			fprintf(render_to(ps), "%s%s%s %s%s%s%s", acc, spinner_glyph(ps), col_reset,
			       col_bold, acc, stage_name[s], col_reset);
			break;
		default:	/* ST_PENDING */
			fprintf(render_to(ps), "%s%s %s%s", col_dim, ps->term.tty ? "·" : "-",
			       stage_name[s], col_reset);
			break;
		}
	}
	fputc('\n', render_to(ps));
	return 1;
}

/*
 * A BAR_WIDTH-cell braille bar in the stage accent color. `indet` draws a
 * bouncing lit window (used while the hashing total is still unknown); else the
 * bar fills to `frac` with an 8-level sub-cell for the fractional part.
 */
static void render_bar(const struct progress_state *ps, double frac, bool indet,
		       const char *acc)
{
	fputc('[', render_to(ps));

	if (!ps->term.tty) {	/* plain ASCII for logs / non-tty */
		int f = indet ? 0 : (int)(frac * BAR_WIDTH + 0.5);

		for (int i = 0; i < BAR_WIDTH; i++)
			fputc(i < f ? '#' : '-', render_to(ps));
		fputc(']', render_to(ps));
		return;
	}

	if (indet) {
		int win = 8, span = BAR_WIDTH - win;
		int q = span ? (int)(ps->term.spin_frame % (2u * (unsigned)span)) : 0;
		int pos = q <= span ? q : 2 * span - q;

		for (int i = 0; i < BAR_WIDTH; i++) {
			bool lit = i >= pos && i < pos + win;

			if (lit)
				fprintf(render_to(ps), "%s%s%s", acc, BAR_FULL, col_reset);
			else
				fprintf(render_to(ps), "%s%s%s", col_dim, BAR_EMPTY, col_reset);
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

		fprintf(render_to(ps), "%s", acc);
		for (; printed < full && printed < BAR_WIDTH; printed++)
			fputs(BAR_FULL, render_to(ps));
		if (rem && printed < BAR_WIDTH) {
			fputs(BAR_SUB[rem], render_to(ps));
			printed++;
		}
		fprintf(render_to(ps), "%s%s", col_reset, col_dim);
		for (; printed < BAR_WIDTH; printed++)
			fputs(BAR_EMPTY, render_to(ps));
		fprintf(render_to(ps), "%s", col_reset);
	}
	fputc(']', render_to(ps));
}

/* The current live-edge stage: dedupe once that phase is running, else hashing. */
static enum stage current_stage(const struct progress_state *ps)
{
	return ps->dd.phase ? STAGE_DEDUPE : STAGE_HASH;
}

/*
 * The " · <throughput>/s" field once >1 s of data has been hashed (below
 * that the rate is too noisy to be useful). Hashing overlaps the listing
 * walk, so both the scanning and hashing lines show this same live rate from
 * one definition. bytes_scanned is the per-run sum.
 */
static void put_hash_rate(const struct progress_state *ps, struct fields *f)
{
	double elapsed = elapsed_seconds();

	if (ps->bytes_scanned && elapsed > 1.0)
		put_field(ps, f, "%s/s",
			  human_size((uint64_t)(ps->bytes_scanned / elapsed)));
}

/*
 * The current stage's concrete numbers, as fields after the bar's percent
 * and ETA, with no leading word: the stage line above already names the
 * phase.
 */
static void put_details(const struct progress_state *ps, struct fields *f)
{
	if (ps->dd.phase) {
		uint64_t done = ps->dd.done, queued = ps->dd.queued;
		uint64_t total = ps->dd.estimate > queued ? ps->dd.estimate : queued;
		uint64_t sd = ps->search_processed, st = ps->search_total;
		bool pool_idle = true;

		/*
		 * The dedupe pool drains between batches while the main thread
		 * loads / groups the next batch, so every worker slot sits idle for
		 * a beat. Detect that and surface the current activity, so those
		 * pauses read as work-in-progress rather than a hang.
		 */
		for (unsigned int i = 0; i < ps->scan.thread_count; i++)
			if (ps->scan.threads[i]->status != thread_idle) {
				pool_idle = false;
				break;
			}

		/*
		 * Before the first group is deduped there is no numeric progress
		 * yet - show what the phase is doing (analyzing duplicates, loading
		 * identical files, ...) instead of "0 / ~0".
		 */
		if (done == 0 && ps->dd.activity) {
			put_field(ps, f, "%s", ps->dd.activity);
			if (st)
				put_field(ps, f, "%s/%s files", group_u64(sd),
					  group_u64(st));
			return;
		}

		put_field(ps, f, "%s%s%s / ~%s groups", col_bold, group_u64(done),
			  col_reset, group_u64(total));
		if (ps->dd.batches > 1)
			put_field(ps, f, "batch %u/%u", ps->dd.batch,
				  ps->dd.batches);
		if (st)
			put_field(ps, f, "searching extents %s/%s",
				  group_u64(sd), group_u64(st));
		else if (pool_idle && ps->dd.activity)
			put_field(ps, f, "%s", ps->dd.activity);
		put_field(ps, f, "reclaimed %s%s%s", col_green,
			  human_size(ps->dd.reclaimed), col_reset);
		return;
	}

	if (!ps->scan.listing_completed) {
		/*
		 * files_examined is the cumulative count of files the walk has
		 * visited (reset once at pscan_run); total_files_count is how many
		 * of them need (re)hashing. Both climb monotonically during listing.
		 */
		put_field(ps, f, "%s%s%s files", col_bold,
			  group_u64(ps->scan.files_examined), col_reset);
		put_field(ps, f, "%s%s%s need hashing", col_bold,
			  group_u64(ps->scan.total_files_count), col_reset);
		put_hash_rate(ps, f);	/* hashing overlaps the walk */
		return;
	}

	put_field(ps, f, "%s%s%s / %s files", col_bold,
		  group_u64(ps->files_scanned), col_reset,
		  group_u64(ps->scan.total_files_count));
	put_field(ps, f, "%s / %s", human_size(ps->bytes_scanned),
		  human_size(ps->scan.total_bytes_count));
	put_hash_rate(ps, f);
}

/*
 * The current stage's line: its name, the bar, then the percent, the ETA and
 * the stage's numbers (put_details()) as fields, so a narrow terminal drops
 * the last of them whole.
 */
static unsigned int print_bar_line(struct progress_state *ps)
{
	enum stage cs = current_stage(ps);
	const char *acc = stage_color(cs);
	bool indet = false;
	double frac = 0.0, eta = -1.0;
	unsigned int pct = 0;
	struct fields f = { .width = line_width(ps), .used = BAR_LINE_W };

	if (ps->dd.phase) {
		double elapsed = (g_get_monotonic_time() - ps->dd.start_us) / 1e6;
		uint64_t wdone = ps->dd.work_done_bytes;
		uint64_t wtotal = progress_work_total_clamped(ps);

		if (wtotal) {
			/* Byte-weighted bar: cap at 99% while still running. */
			frac = (double)wdone / wtotal;
			pct = (unsigned int)(100.0 * wdone / wtotal);
			if (pct > 99)
				pct = 99;
			/* Monotone clamp (printer thread only): never step back. */
			if (pct < ps->dd.shown_pct)
				pct = ps->dd.shown_pct;
			else
				ps->dd.shown_pct = pct;
			if (frac < (double)pct / 100.0)
				frac = (double)pct / 100.0;
			eta = dedupe_eta_seconds(wdone, wtotal, elapsed);
		} else {
			/* No work known yet (still analyzing), or the only groups
			 * are zero-length: bounce the bar. The fuzzy group count
			 * still feeds the numbers and JSON, not the bar. */
			indet = true;
		}
	} else if (!ps->scan.listing_completed) {
		/* Hashing total not known until the listing finishes. */
		indet = true;
	} else {
		uint64_t tf = ps->scan.total_files_count, tb = ps->scan.total_bytes_count;
		double elapsed = elapsed_seconds();
		double done = (double)ps->bytes_scanned +
			      (double)ps->eta_file_weight * ps->files_scanned;
		double total = (double)tb + (double)ps->eta_file_weight * tf;

		frac = total > 0.0 ? done / total : 1.0;
		pct = (unsigned int)(frac * 100.0);
		eta = scan_eta_seconds(ps->bytes_scanned, ps->files_scanned, tb, tf,
				       ps->eta_file_weight, elapsed);
	}

	s_printf(ps, "%s%-*s%s  ", acc, STAGE_PREFIX_W, stage_name[cs], col_reset);
	render_bar(ps, frac, indet, acc);
	if (!indet) {
		put_field(ps, &f, "%s%u%%%s", col_bold, pct, col_reset);
		/*
		 * An ETA beyond a year means the inputs are off (a stalled
		 * rate sample or a corrupt total), not a real forecast; the
		 * string is also long enough to push the numbers off the line.
		 * Show nothing until it becomes sane.
		 */
		if (eta > 0.0 && eta < 365.0 * 86400)
			put_field(ps, &f, "ETA ~%s", human_duration(eta));
	}
	put_details(ps, &f);
	fputc('\n', render_to(ps));
	return 1;
}

/*
 * The slots this frame covers (rows and summary). The scan: every slot. The
 * dedupe phase takes over the scan's slots (pscan_join(continues=true)), and
 * a known SSD scans with 32 where the dedupe pool runs --io-threads, 8 say:
 * the summary showed 24 slots idle for the whole phase. So the dedupe phase
 * covers its pool's workers (dd.workers), with every slot no worker holds
 * counted idle, and a pool that has not claimed its slots yet (no scan came
 * first) is already its full size. More busy slots than workers, which the
 * claim order rules out, still all count.
 */
static unsigned int frame_slots(const struct progress_state *ps,
				const struct slot_view *v, unsigned int nv)
{
	unsigned int workers = ps->dd.phase ? ps->dd.workers : 0, busy = 0;

	if (!workers)
		return nv;
	for (unsigned int i = 0; i < nv; i++)
		busy += v[i].status != thread_idle;
	return busy > workers ? busy : workers;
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
 * into a buffer so every line can be cut the same way. `now` is the monotonic
 * time the frame is drawn at (the tests pass their own).
 */
static void render_at(struct progress_state *ps, gint64 now)
{
	unsigned int lines = 0, rows = ps->term.w_row, nv = ps->scan.thread_count;
	unsigned int cols = ps->term.w_col, n, shown;
	struct slot_view stack[VIEWS_ON_STACK], *views = stack;
	static const struct slot_view idle_view = { .status = thread_idle };
	char *buf = NULL;
	size_t size = 0;
	FILE *mem;

	progress_sum_scanned(ps);

	progress_home(ps);	/* back to the top of the block we drew last time */

	/*
	 * One snapshot per slot, so a row's place and its contents, and the
	 * summary's counts, come from the same instant; sorted by file size for
	 * the rows (the `shown` biggest files).
	 */
	if (nv > ARRAY_SIZE(stack))
		views = g_new(struct slot_view, nv);
	for (unsigned int i = 0; i < nv; i++)
		view_slot(&views[i], ps->scan.threads[i], i, now);
	qsort(views, nv, sizeof(*views), cmp_view);
	n = frame_slots(ps, views, nv);
	shown = n < WORKER_ROWS_MAX ? n : WORKER_ROWS_MAX;

	/*
	 * Four rows besides the worker rows (spacer, stage, summary, bar) and
	 * one for the cursor: the rest is what the rows get. The summary covers
	 * every slot, so a row that does not fit is still counted there.
	 */
	if (ps->term.tty && rows && rows != UINT_MAX && shown + 5 > rows)
		shown = rows > 5 ? rows - 5 : 0;

	mem = open_memstream(&buf, &size);
	ps->term.rout = mem;

	/* One blank spacer that sets the block off from the messages above. */
	s_printf(ps, "\n");
	lines++;
	lines += progress_tty_stage_line(ps);

	/* The rows; a slot the dedupe pool has not registered yet is idle. */
	for (unsigned int i = 0; i < shown; i++) {
		print_thread_progress(ps, i < nv ? &views[i] : &idle_view);
		lines++;
	}
	if (n) {
		print_summary(ps, views, nv, n, now);
		lines++;
	}
	lines += print_bar_line(ps);

	if (views != stack)
		g_free(views);

	if (mem) {
		fclose(mem);
		ps->term.rout = NULL;
		for (char *p = buf; p < buf + size;) {
			char *nl = memchr(p, '\n', buf + size - p);
			size_t len = nl ? (size_t)(nl - p) : (size_t)(buf + size - p);

			if (ps->term.tty && cols != UINT_MAX)
				put_fitted(p, len, cols);
			else
				fwrite(p, 1, len, stdout);
			if (nl)
				putchar('\n');
			p += len + (nl ? 1 : 0);
		}
		free(buf);
	}

	progress_wipe(ps);	/* drop any rows a taller previous render left */
	ps->term.drawn_lines = lines;
}

void progress_tty_render(struct progress_state *ps)
{
	render_at(ps, g_get_monotonic_time());
}
