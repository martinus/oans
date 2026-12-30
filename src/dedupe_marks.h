/*
 * dedupe_marks.h - how far the dedupe is: the watermark of each pass, the place
 * of a whole-file pass that was stopped, and the windows of generations between
 * them. Each function's rules are at its definition.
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

#ifndef	OANS_DEDUPE_MARKS_H
#define	OANS_DEDUPE_MARKS_H

#include "dbfile.h"
#include "dedupe_queue.h"
#include "dedupe_state.h"
#include "opt.h"

/* Where the passes of a run with these options start. */
struct pass_starts pass_starts(const struct dbfile_config *c,
			       const struct options *cfg);

/* The whole-file passes up to generation `max`: how many of pass[] it set. */
unsigned int file_passes(const struct pass_starts *s, unsigned int max,
			 struct file_pass pass[2]);

/* Where the windows of extents and blocks start. */
unsigned int first_window(const struct pass_starts *s);

/* The next window (*lo, *hi] with a file: 1, 0 when none is left, or -1. */
int next_window(struct dbhandle *db, unsigned int max, unsigned int stride,
		unsigned int *lo, unsigned int *hi);

/* The dedupe phase's on_complete(); ctx is the struct dedupe_driver. */
void dedupe_advance_seq(void *ctx, const struct dedupe_mark *mark);

/* A load of generations above seq_lo failed: no watermark goes past it. */
void load_failed(struct dedupe_driver *dd, unsigned int seq_lo);

#endif	/* OANS_DEDUPE_MARKS_H */
