/*
 * dedupe_report.c - the end-of-dedupe summary. Moved out of run_dedupe.c's
 * dedupe_phase_end(), which now only returns the figures.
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

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <glib.h>

#include "dedupe_report.h"
#include "log.h"
#include "term.h"
#include "util.h"

/*
 * "1 changed since scan, 2 failed": only the causes that actually occurred.
 * Three numbers where two are usually 0 read as noise and bury the one that
 * matters. Both forms of the summary report it - "print only errors and a
 * one-line summary" makes these the half of -q's contract that must survive
 * (#148). Returns the total, 0 when the line is not printed; *sole is the
 * cause's name when only one occurred, else NULL.
 */
static uint64_t not_deduped_causes(const struct dedupe_report *r, GString *out,
				   const char **sole)
{
	const struct {
		uint64_t n;
		const char *what;
	} causes[] = {
		{ r->dest_changed, "changed since scan" },
		{ r->dest_differs, "content mismatch" },
		{ r->dest_errors,  "failed" },
	};
	const char *sep = "";
	uint64_t total = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(causes); i++) {
		if (!causes[i].n)
			continue;
		g_string_append_printf(out, "%s%"PRIu64" %s", sep, causes[i].n,
				       causes[i].what);
		*sole = *sep ? NULL : causes[i].what;
		sep = ", ";
		total += causes[i].n;
	}
	return total;
}

/*
 * One row of the full summary's table: a label, a count and a size, each
 * column right-aligned to its widest value, or a note in place of the size.
 * An empty count or size leaves its column blank.
 */
struct summary_row {
	const char	*label;
	char		count[28];
	char		size[32];
	const char	*size_color;	/* "" or col_green (Reclaimed) */
	/* Instead of a size: text where the sizes start, and a dim tail. */
	const char	*note;
	const char	*note_dim;
};

#define SUMMARY_ROWS_MAX	8
/*
 * The least width of the count column ("999,999,999") and of the size column
 * (human_size()'s widest, "1023.9 MiB"): the tables of two runs, one above the
 * other, line up. A wider value still widens its column.
 */
#define SUMMARY_COUNT_W		11
#define SUMMARY_SIZE_W		10

struct summary_table {
	struct summary_row	rows[SUMMARY_ROWS_MAX];
	unsigned int		n;
};

static struct summary_row *summary_add(struct summary_table *t,
				       const char *label)
{
	struct summary_row *row;

	abort_on(t->n >= SUMMARY_ROWS_MAX);
	row = &t->rows[t->n++];

	*row = (struct summary_row){ .label = label, .size_color = "" };
	return row;
}

static void summary_count(struct summary_row *row, uint64_t n)
{
	group_u64_snprintf(n, row->count, sizeof(row->count));
}

static void summary_size(struct summary_row *row, uint64_t bytes)
{
	human_size_snprintf(bytes, row->size, sizeof(row->size));
}

static int summary_max(int w, const char *s)
{
	int len = (int)strlen(s);

	return len > w ? len : w;
}

/*
 * Print the table, one log_printf() per row. Columns are two spaces apart;
 * a count-only row ends at its count, the size column's padding unprinted.
 */
static void summary_print(const struct summary_table *t)
{
	int label_w = 0, count_w = SUMMARY_COUNT_W, size_w = SUMMARY_SIZE_W;

	for (unsigned int i = 0; i < t->n; i++) {
		label_w = summary_max(label_w, t->rows[i].label);
		count_w = summary_max(count_w, t->rows[i].count);
		size_w = summary_max(size_w, t->rows[i].size);
	}

	log_printf(stdout, "%s%sSummary%s\n", col_bold, col_blue, col_reset);
	for (unsigned int i = 0; i < t->n; i++) {
		const struct summary_row *row = &t->rows[i];
		g_autoptr(GString) line = g_string_new("  ");

		g_string_append_printf(line, "%s%s%s%*s  %*s", col_dim,
				       row->label, col_reset,
				       label_w - (int)strlen(row->label), "",
				       count_w, row->count);
		if (row->size[0])
			g_string_append_printf(line, "  %s%*s%s",
					       row->size_color, size_w,
					       row->size, *row->size_color ?
					       col_reset : "");
		else if (row->note)
			g_string_append_printf(line, "  %s", row->note);
		if (row->note_dim)
			g_string_append_printf(line, " %s%s%s", col_dim,
					       row->note_dim, col_reset);
		log_printf(stdout, "%s\n", line->str);
	}
}

/*
 * The full summary: what the scan covered, what the dedupe phase did, then
 * why some destinations were left alone. Every figure is printed, zeros
 * included, so a run that changed nothing says so in the same shape.
 */
static void print_summary_table(const struct dedupe_report *r,
				const struct scan_totals *scan, double elapsed,
				uint64_t not_deduped, const char *causes)
{
	struct summary_table t = { .n = 0 };
	struct summary_row *row;

	row = summary_add(&t, "Files scanned");
	summary_count(row, scan->files);
	summary_size(row, scan->bytes);

	row = summary_add(&t, "Files hashed");
	summary_count(row, scan->hashed_files);
	summary_size(row, scan->hashed_bytes);

	row = summary_add(&t, "Files deduped");
	summary_count(row, r->dest_deduped);

	row = summary_add(&t, "Duplicate groups");
	summary_count(row, r->groups);

	row = summary_add(&t, "Reclaimed");
	summary_size(row, r->reclaimed);
	row->size_color = col_green;

	row = summary_add(&t, "Elapsed");
	snprintf(row->size, sizeof(row->size), "%.1f s", elapsed);

	if (not_deduped) {
		row = summary_add(&t, "Not deduped");
		summary_count(row, not_deduped);
		row->note = causes;
		row->note_dim = "(rerun with -v for detail)";
	}
	if (r->dest_already_shared) {
		row = summary_add(&t, "Already shared");
		summary_count(row, r->dest_already_shared);
		row->note = r->dest_already_shared == 1 ?
			    "file skipped (no work needed)" :
			    "files skipped (no work needed)";
	}
	summary_print(&t);
}

void dedupe_report_print(const struct dedupe_report *r,
			 const struct scan_totals *scan, double elapsed)
{
	g_autoptr(GString) causes = g_string_new(NULL);
	const char *sole = NULL;
	uint64_t not_deduped = not_deduped_causes(r, causes, &sole);

	if (r->single_groups_skipped)
		vprintf("%"PRIu64" groups skipped: fewer than two members loaded\n",
			r->single_groups_skipped);

	/*
	 * -q is the mode the shipped systemd unit runs, so it gets one honest
	 * line: the same Reclaimed figure the full block reports, not the
	 * fiemap net-change diagnostic (which counts the surviving copy too,
	 * ~2x for pairs) that used to be the only thing -q printed.
	 */
	if (quiet) {
		if (r->groups == 0)
			log_printf(stdout, "Nothing to deduplicate (%.1fs)\n",
				   elapsed);
		else
			log_printf(stdout, "Reclaimed %s across %"PRIu64
				   " group%s in %.1fs\n",
				   human_size(r->reclaimed), r->groups,
				   r->groups == 1 ? "" : "s", elapsed);

		if (not_deduped)
			log_printf(stdout, "Not deduped: %s (rerun with -v "
				   "for detail)\n", causes->str);
	} else {
		/* One cause: its name; the count column has the number. */
		print_summary_table(r, scan, elapsed, not_deduped,
				    sole ? sole : causes->str);
	}

	/*
	 * Stable, exact machine-readable line for scripts: printed whenever the
	 * output is piped/redirected, which is what `oans -qd ... | grep 'net
	 * change'` and a journal capture both are - so those keep working.
	 *
	 * Not printed for -q on a terminal: there the honest Reclaimed
	 * one-liner above is what a human wants, and this figure counts the
	 * surviving copy too (#148). The phase decides (stdout not a tty) and
	 * measures net_shared only then, so the line never prints a hard 0.
	 */
	if (r->net_shared_measured)
		log_printf(stdout, "Comparison of extent info shows a net change "
			   "in shared extents of: %s\n",
			   pretty_size(r->net_shared));
}
