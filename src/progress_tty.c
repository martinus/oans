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
 * The live progress block: one row per worker slot, a blank spacer, then the
 * stage line, the bar and the detail line of the current stage. Each render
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
#define STATUS_COL_W	9	/* widest worker status ("wait lock") */
/* Worker-line left column: number(3) + gap(2) + status + gap(2) before the path. */
#define WORKER_LEFT_W	(3 + 2 + STATUS_COL_W + 2)

/*
 * How long a worker may wait for its next unit of work before its line reads
 * "idle" rather than the status the last one left behind. Longer than a redraw,
 * so the sub-millisecond gaps between two small files never flicker; short
 * enough that a starved pool stops lying within a blink.
 */
#define IDLE_AFTER_US	(2 * REDRAW_MS * G_TIME_SPAN_MILLISECOND)

/* The dim " · " separator between fields on the bar and detail lines. */
static void detail_sep(const struct progress_state *ps)
{
	fprintf(render_to(ps), " %s·%s ", col_dim, col_reset);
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

static void print_thread_progress(struct progress_state *ps,
				  struct pscan_thread *t, unsigned int slot)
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
		s_printf(ps, "%s%3u%s  %s%s%s\n", col_dim, slot, col_reset,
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

	snprintf(buf, BUF_LEN, "%s%3u%s  %s%-*s%s  %s  %s",
		 col_dim, slot, col_reset,
		 wcol, STATUS_COL_W, word, col_reset, path, m_col);
	s_printf(ps, "%s\n", buf);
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

/* Stage-prefixed progress bar + percent + ETA for the current stage. */
static unsigned int print_bar_line(struct progress_state *ps)
{
	enum stage cs = current_stage(ps);
	const char *acc = stage_color(cs);
	bool indet = false;
	double frac = 0.0, eta = -1.0;
	unsigned int pct = 0;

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
			 * still feeds the detail line and JSON, not the bar. */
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
		fprintf(render_to(ps), "  %s%u%%%s", col_bold, pct, col_reset);
		/*
		 * An ETA beyond a year means the inputs are off (a stalled
		 * rate sample or a corrupt total), not a real forecast; the
		 * string is also long enough to wrap the bar line and desync
		 * the block redraw. Show nothing until it becomes sane.
		 */
		if (eta > 0.0 && eta < 365.0 * 86400) {
			detail_sep(ps);
			fprintf(render_to(ps), "ETA ~%s", human_duration(eta));
		}
	}
	fputc('\n', render_to(ps));
	return 1;
}

/*
 * Append " · <throughput>/s" to the detail line once >1 s of data has been
 * hashed (below that the rate is too noisy to be useful). Hashing overlaps the
 * listing walk, so both the scanning and hashing lines show this same live
 * rate from one definition. bytes_scanned is the per-run sum.
 */
static void print_hash_rate(const struct progress_state *ps)
{
	double elapsed = elapsed_seconds();

	if (ps->bytes_scanned && elapsed > 1.0) {
		detail_sep(ps);
		fprintf(render_to(ps), "%s/s", human_size((uint64_t)(ps->bytes_scanned / elapsed)));
	}
}

/*
 * One line of concrete numbers for the current stage. Indented to line up under
 * the bar (the stage-name prefix + its two spaces) and with no leading word -
 * the stage line above already names the phase.
 */
static unsigned int print_detail_line(struct progress_state *ps)
{
	s_printf(ps, "%*s", STAGE_PREFIX_W + 2, "");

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
		 * identical files, ...) here under the bar instead of "0 / ~0".
		 */
		if (done == 0 && ps->dd.activity) {
			fprintf(render_to(ps), "%s", ps->dd.activity);
			if (st) {
				detail_sep(ps);
				fprintf(render_to(ps), "%s/%s files", group_u64(sd), group_u64(st));
			}
			fputc('\n', render_to(ps));
			return 1;
		}

		fprintf(render_to(ps), "%s%s%s / ~%s groups",
		       col_bold, group_u64(done), col_reset, group_u64(total));
		if (ps->dd.batches > 1) {
			detail_sep(ps);
			fprintf(render_to(ps), "batch %u/%u", ps->dd.batch, ps->dd.batches);
		}
		if (st) {
			detail_sep(ps);
			fprintf(render_to(ps), "searching extents %s/%s", group_u64(sd), group_u64(st));
		} else if (pool_idle && ps->dd.activity) {
			detail_sep(ps);
			fprintf(render_to(ps), "%s", ps->dd.activity);
		}
		detail_sep(ps);
		fprintf(render_to(ps), "reclaimed %s%s%s\n", col_green,
		       human_size(ps->dd.reclaimed), col_reset);
		return 1;
	}

	if (!ps->scan.listing_completed) {
		/*
		 * files_examined is the cumulative count of files the walk has
		 * visited (reset once at pscan_run); total_files_count is how many
		 * of them need (re)hashing. Both climb monotonically during listing.
		 */
		fprintf(render_to(ps), "%s%s%s files", col_bold,
		       group_u64(ps->scan.files_examined), col_reset);
		detail_sep(ps);
		fprintf(render_to(ps), "%s%s%s need hashing", col_bold,
		       group_u64(ps->scan.total_files_count), col_reset);
		print_hash_rate(ps);	/* hashing overlaps the walk */
		fputc('\n', render_to(ps));
		return 1;
	}

	{
		uint64_t tf = ps->scan.total_files_count, tb = ps->scan.total_bytes_count;

		fprintf(render_to(ps), "%s%s%s / %s files", col_bold,
		       group_u64(ps->files_scanned), col_reset, group_u64(tf));
		detail_sep(ps);
		fprintf(render_to(ps), "%s / %s", human_size(ps->bytes_scanned), human_size(tb));
		print_hash_rate(ps);
		fputc('\n', render_to(ps));
		return 1;
	}
}

/* Render the whole live totals block (stage line, bar, detail). */
static unsigned int print_total_progress(struct progress_state *ps)
{
	unsigned int lines = 0;

	lines += progress_tty_stage_line(ps);
	lines += print_bar_line(ps);
	lines += print_detail_line(ps);
	return lines;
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
void progress_tty_render(struct progress_state *ps)
{
	unsigned int lines = 0, rows = ps->term.w_row, workers = ps->scan.thread_count;
	unsigned int cols = ps->term.w_col;
	char *buf = NULL;
	size_t size = 0;
	FILE *mem;

	progress_sum_scanned(ps);

	progress_home(ps);	/* back to the top of the block we drew last time */

	/*
	 * Four rows below the workers (spacer, stage, bar, detail) and one for
	 * the cursor: the rest is what the workers get.
	 */
	if (ps->term.tty && rows && rows != UINT_MAX && workers + 5 > rows)
		workers = rows > 6 ? rows - 6 : 1;

	mem = open_memstream(&buf, &size);
	ps->term.rout = mem;

	/* Worker lines on top, numbered 1..N (the slot index, not the pid). */
	for (unsigned int i = 0; i < workers; i++) {
		print_thread_progress(ps, ps->scan.threads[i], i + 1);
		lines++;
	}
	if (workers < ps->scan.thread_count) {
		s_printf(ps, "%s  … %u more%s\n", col_dim,
			 ps->scan.thread_count - workers, col_reset);
		lines++;
	}

	/* One blank spacer line between the workers and the stage indicator. */
	s_printf(ps, "\n");
	lines++;

	lines += print_total_progress(ps);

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
