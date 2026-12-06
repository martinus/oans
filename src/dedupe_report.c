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
 * (#148). Returns the total, 0 when the line is not printed.
 */
static uint64_t not_deduped_causes(const struct dedupe_report *r, GString *out)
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
		sep = ", ";
		total += causes[i].n;
	}
	return total;
}

void dedupe_report_print(const struct dedupe_report *r, double elapsed)
{
	g_autoptr(GString) causes = g_string_new(NULL);
	uint64_t not_deduped = not_deduped_causes(r, causes);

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
		if (r->groups == 0) {
			log_printf(stdout, "%sNothing to deduplicate.%s\n",
				   col_dim, col_reset);
		} else {
			log_printf(stdout, "%s%sSummary%s\n",
				   col_bold, col_blue, col_reset);
			log_printf(stdout, "  %sReclaimed%s      %s%s%s across "
				   "%"PRIu64" group%s\n",
				   col_dim, col_reset, col_green,
				   human_size(r->reclaimed), col_reset,
				   r->groups, r->groups == 1 ? "" : "s");
			log_printf(stdout, "  %sElapsed%s        %.1fs\n",
				   col_dim, col_reset, elapsed);
		}
		if (not_deduped)
			log_printf(stdout, "  %sNot deduped%s    %s %s(rerun "
				   "with -v for detail)%s\n", col_dim,
				   col_reset, causes->str, col_dim, col_reset);
		if (r->dest_already_shared)
			log_printf(stdout, "  %sAlready shared%s %"PRIu64
				   " file%s skipped (no work needed)\n",
				   col_dim, col_reset, r->dest_already_shared,
				   r->dest_already_shared == 1 ? "" : "s");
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
