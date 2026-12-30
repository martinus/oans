/*
 * scan_phase.h - the run's scan of its roots into the hashfile, and the prune
 * of the rows it leaves behind.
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

#ifndef	OANS_SCAN_PHASE_H
#define	OANS_SCAN_PHASE_H

#include <stdbool.h>
#include <stdint.h>

#include "dbfile.h"
#include "dedupe_state.h"
#include "file_scan.h"
#include "opt.h"

/*
 * Scan the roots (or, with stdin_list, the paths on stdin) into the hashfile,
 * with `fs` as the scan's state; what it keeps for the prune stays there for
 * process_duplicates() (filescan_release() frees it). *files_scanned and
 * skips[SCAN_SKIP__COUNT] are latched from the scan's counters before they are
 * reused; either may be NULL. dd->scanned gets the scan's totals. Answers 0
 * or nonzero.
 */
int scan_files(struct dedupe_driver *dd, struct filescan *fs,
	       const struct options *cfg,
	       bool stdin_list, char **roots, int nroots, struct dbhandle *db,
	       uint64_t *files_scanned, uint64_t *skips);

/* Drop the rows of files that are gone or left out by now, and say how many;
 * then which stored roots look unmounted, whose rows stay. */
void prune_and_report(struct dedupe_driver *dd, struct filescan *fs,
		      struct dbhandle *db);

#endif	/* OANS_SCAN_PHASE_H */
