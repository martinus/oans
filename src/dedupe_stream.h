/*
 * dedupe_stream.h - the producer of the dedupe phase (run_dedupe.h).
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

#ifndef	OANS_DEDUPE_STREAM_H
#define	OANS_DEDUPE_STREAM_H

#include "dbfile.h"
#include "dedupe_state.h"
#include "opt.h"
#include "run_dedupe.h"

/*
 * Dedupe what is above the run's passes' starts (dd->start), up to generation
 * `max`: a batch is about files_per_pass files, a window `stride` generations.
 * `db` is the run's handle, which the phase writes on. Prints the summary and
 * leaves it in *report. Ends the progress block process_duplicates() began.
 * Answers 0, or -1 when a load or a write failed.
 */
int stream_duplicates(struct dedupe_driver *dd,
		      const struct options *cfg, struct dbhandle *db,
		      unsigned int max, unsigned int files_per_pass,
		      unsigned int stride, struct dedupe_report *report);

#endif	/* OANS_DEDUPE_STREAM_H */
