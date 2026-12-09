/*
 * dedupe_report.h - the end-of-dedupe summary, printed by the front end.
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

#ifndef	OANS_DEDUPE_REPORT_H
#define	OANS_DEDUPE_REPORT_H

#include "run_dedupe.h"
#include "scan_stats.h"

/*
 * Print what dedupe_phase_end() returned, through log_printf() one whole line
 * per call: -q's one line, or a table that starts with what the scan covered
 * (`scan`). `elapsed` is the run's wall time so far, in seconds.
 */
void dedupe_report_print(const struct dedupe_report *r,
			 const struct scan_totals *scan, double elapsed);

#endif	/* OANS_DEDUPE_REPORT_H */
