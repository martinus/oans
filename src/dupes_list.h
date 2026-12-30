/*
 * dupes_list.h - the report of a run without -d: the duplicates it would
 * dedupe.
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

#ifndef	OANS_DUPES_LIST_H
#define	OANS_DUPES_LIST_H

#include "dbfile.h"
#include "dedupe_state.h"

/*
 * Print the duplicates that are not deduped yet, up to generation `max`: the
 * whole-file groups, about files_per_pass files at a time, then what the others
 * have in common by windows of `stride` generations. Answers 0, or -1 when a
 * load failed: the list is incomplete then, and stderr says so.
 */
int report_duplicates(struct dbhandle *db, const struct pass_starts *start,
		      unsigned int max, unsigned int files_per_pass,
		      unsigned int stride);

#endif	/* OANS_DUPES_LIST_H */
