/*
 * dedupe_driver.h - the run's dedupe phase or, without -d, its report, after
 * the scan (scan_phase.h).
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

#ifndef	OANS_DEDUPE_DRIVER_H
#define	OANS_DEDUPE_DRIVER_H

#include "dbfile.h"
#include "dedupe_state.h"
#include "file_scan.h"
#include "opt.h"
#include "run_dedupe.h"

/*
 * Start `dd` with the hashfile's config (the run's handle's), before the run:
 * the scan and the dedupe phase write it back, and the dedupe watermark starts
 * from it. Answers dbfile_get_config()'s status.
 */
int dedupe_driver_load_config(struct dedupe_driver *dd, struct dbhandle *db);

/*
 * After the scan: prune deleted files, build the search indexes, then dedupe
 * (-d) or print the duplicates: first the identical files, then what the others
 * have in common, a window of generations at a time. A run
 * that would print none of it (-q without -d or -v) stops after the prune. *report
 * is filled only when the dedupe phase ran. Answers 0, or -1 when a load or a
 * write of the dedupe phase failed.
 */
int process_duplicates(struct dedupe_driver *dd, struct filescan *fs,
		       const struct options *cfg, struct dbhandle *db,
		       struct dedupe_report *report);

#endif	/* OANS_DEDUPE_DRIVER_H */
