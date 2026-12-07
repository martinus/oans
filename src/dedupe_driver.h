/*
 * dedupe_driver.h - the run's two phases: the scan of the roots, and the
 * dedupe (or, without -d, the report) of what it found.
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

#include <stdbool.h>
#include <stdint.h>

#include "dbfile.h"
#include "file_scan.h"
#include "opt.h"
#include "run_dedupe.h"

/*
 * Read the hashfile's config (the global handle's) before the run: the scan
 * and the dedupe phase write it back, and the dedupe watermark starts from it.
 * Answers dbfile_get_config()'s status.
 */
int dedupe_driver_load_config(struct dbhandle *db);

/*
 * Scan the roots (or, with stdin_list, the paths on stdin) into the hashfile,
 * with `fs` as the scan's state; what it keeps for the prune stays there for
 * process_duplicates() (filescan_release() frees it). *files_scanned and
 * skips[SCAN_SKIP__COUNT] are latched from the scan's counters before they are
 * reused; either may be NULL. Answers 0 or nonzero.
 */
int scan_files(struct filescan *fs, const struct options *cfg,
	       bool stdin_list, char **roots, int nroots, struct dbhandle *db,
	       uint64_t *files_scanned, uint64_t *skips);

/*
 * After the scan: prune deleted files, build the search indexes, then dedupe
 * (-d) or print the duplicates, a window of generations at a time. *report
 * is filled only when the dedupe phase ran. Answers 0, or -1 on a failed load.
 */
int process_duplicates(struct filescan *fs, const struct options *cfg,
		       struct dbhandle *db, struct dedupe_report *report);

#endif	/* OANS_DEDUPE_DRIVER_H */
