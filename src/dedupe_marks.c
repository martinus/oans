/*
 * dedupe_marks.c - the watermarks of the dedupe passes and the place of a
 * whole-file pass that was stopped: where a run starts, and what the next one
 * need not look at again.
 *
 * Copyright (C) 2013 SUSE.  All rights reserved.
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
 * Authors: Mark Fasheh <mfasheh@suse.de>
 */

#include <stdbool.h>

#include <glib.h>

#include "csum.h"
#include "dbfile.h"
#include "debug.h"
#include "dedupe_load.h"

#include "dedupe_marks.h"

struct pass_starts pass_starts(const struct dbfile_config *c,
			       const struct options *cfg)
{
	return (struct pass_starts){
		.files = c->dedupe_seq,
		.extents = cfg->only_whole_files ? PASS_LEFT_OUT :
						   c->extent_seq,
		.blocks = cfg->do_block_hash ? c->block_seq : PASS_LEFT_OUT,
		.unfinished = c->unfinished,
	};
}

/*
 * The whole-file passes of a run up to generation `max`, how many: the rest of
 * the one an earlier run was stopped in, and one over all groups for the files
 * scanned since. They cannot be one. A group before the place has had the older
 * files, which are new behind it; and if a file scanned since is elected as its
 * target, the older ones move onto that, also those the stopped run was done
 * with (#272), so for the second pass they have to be old.
 */
unsigned int file_passes(const struct pass_starts *s, unsigned int max,
			 struct file_pass pass[2])
{
	unsigned int n = 0, lo = s->files;

	if (s->unfinished.hi) {
		pass[n++] = (struct file_pass){
			.lo = lo, .hi = s->unfinished.hi,
			.after = s->unfinished.last,
		};
		lo = s->unfinished.hi;
	}
	if (lo < max)
		pass[n++] = (struct file_pass){ .lo = lo, .hi = max };
	return n;
}

/* Where the generation windows start: the whole files have none. */
unsigned int first_window(const struct pass_starts *s)
{
	return MIN(s->extents, s->blocks);
}

/*
 * The next window (*lo, *hi] of generations that has a file, from where the
 * last one ended (*hi; the caller starts it at the first generation) up to
 * `max`. Returns 1, 0 when no file is left, or -1 when the hashfile could not
 * say: nothing after *lo is done then.
 *
 * The windows keep their grid; those without a file have nothing to load, and a
 * hashfile whose highest generation is far off (many small runs, a damaged row)
 * has millions.
 */
int next_window(struct dbhandle *db, unsigned int max,
		unsigned int stride, unsigned int *lo, unsigned int *hi)
{
	unsigned int next = 0;

	*lo = *hi;
	if (*lo < max && dbfile_next_dedupe_seq(db, *lo, &next)) {
		eprintf("Error: cannot tell which files are left to check for "
			"duplicates; the next run checks them\n");
		return -1;
	}
	if (!next)
		return 0;
	*lo += (next - 1 - *lo) / stride * stride;
	*hi = *lo + stride < max ? *lo + stride : max;
	return 1;
}

static bool raise_seq(unsigned int *seq, unsigned int to)
{
	if (to <= *seq)
		return false;
	*seq = to;
	return true;
}

/*
 * Reaped-batch callback (producer thread): advance the durable watermarks once
 * a batch and all earlier ones are done. The last batch of a whole-file pass
 * moves that pass's own; after any other the pass is unfinished, and the next
 * run begins behind the last group done, if one is (an in-memory hashfile gets
 * that place too, and is thrown away). The generation windows move those of
 * extents and blocks (the ones this run does), and never past a load that
 * failed.
 *
 * dedupe_seq has to stay the highest of the three (struct dbfile_config): the
 * whole-file pass goes first, and one that failed holds the windows' marks at
 * where it started too (load_failed_at).
 *
 * Serialized against worker writes on the shared write handle via
 * dbfile_lock(). The reap committed the batch's rows just before (the sink's
 * flush); a worker of a later batch may have opened the sink's transaction
 * again since, and then this write commits with that transaction: later, never
 * before the rows it covers.
 *
 * Nor does it move once a write of this phase failed: which groups' rows that
 * took is not known here, so the next run does every group again from where
 * watermark and place stood, and finds shared what is.
 *
 * Once a file has to be tried again by the next run, the stored watermark and
 * place stay where they are until the phase's end stores all of it
 * (stream_duplicates()): moved past that file's generation or its group, a run
 * killed before its end, or one that cannot store them, would forget it, where
 * now the next one goes over what is since and finds it shared.
 */
void dedupe_advance_seq(void *ctx, const struct dedupe_mark *mark)
{
	struct dedupe_driver *dd = ctx;
	struct dbfile_config moved = dd->config;
	unsigned int seq_hi = mark->seq_hi;
	bool in_memory, moves = false;

	switch (mark->done) {
	case DEDUPE_DONE_GROUPS:
		moves = mark->any_group;
		if (moves)
			moved.unfinished = (struct dbfile_unfinished){
				.hi = seq_hi, .last = mark->group,
			};
		break;
	case DEDUPE_DONE_FILES:
		moves = raise_seq(&moved.dedupe_seq, seq_hi);
		if (moves)
			moved.unfinished = (struct dbfile_unfinished){0};
		break;
	case DEDUPE_DONE_WINDOWS:
		if (dd->load_failed_any && seq_hi > dd->load_failed_at)
			seq_hi = dd->load_failed_at;
		if (dd->start.extents != PASS_LEFT_OUT)
			moves |= raise_seq(&moved.extent_seq, seq_hi);
		if (dd->start.blocks != PASS_LEFT_OUT)
			moves |= raise_seq(&moved.block_seq, seq_hi);
		break;
	}
	if (!moves)
		return;
	in_memory = dedupe_sink_hashfile_retries(dd->sink);
	dbfile_lock();
	if (!dd->sink->failed) {
		moved.blocksize = blocksize;
		if (!in_memory && dbfile_sync_config(dd->write_db, &moved))
			dd->sink->failed = true;
		else
			dd->config = moved;
	}
	dbfile_unlock();
}

void load_failed(struct dedupe_driver *dd, unsigned int seq_lo)
{
	if (!dd->load_failed_any || seq_lo < dd->load_failed_at)
		dd->load_failed_at = seq_lo;
	dd->load_failed_any = true;
}
