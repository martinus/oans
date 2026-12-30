/*
 * dupes_list.c - the report of a run without -d: the whole-file groups one
 * after the other, then extents and blocks by generation window.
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

#include "dbfile.h"
#include "debug.h"
#include "dedupe_load.h"
#include "filerec.h"
#include "find_dupes.h"
#include "hash-tree.h"
#include "interrupt.h"
#include "results-tree.h"
#include "run_dedupe.h"

#include "dedupe_marks.h"

#include "dupes_list.h"

/*
 * Report-only path (no -d): print the whole-file groups of a pass, a chunk of
 * about max_files at a time. The dedupe path is stream_file_groups(). After a
 * failure it still prints what it has; -1 then, and stderr says that the list
 * is incomplete.
 */
static int report_file_groups(struct dbhandle *db, const struct file_pass *fp,
			      unsigned int max_files)
{
	struct dbfile_file_pass *pass;
	bool more = true;
	int ret;

	vprintf("Loading identical files...\n");
	pass = dbfile_file_pass_begin(db, fp, max_files);
	ret = pass ? 0 : -1;
	while (!ret && more && !interrupted()) {
		struct results_tree res;

		/* Report path is sequential: drop the last chunk's filerecs. */
		free_all_filerecs();
		init_results_tree(&res);
		ret = dedupe_load_same_files(pass, &res, &more);
		print_dupes_table(&res, true);
		free_results_tree(&res);
	}
	dbfile_file_pass_end(pass);
	if (ret)
		eprintf("Error looking for identical files; the list is "
			"incomplete\n");
	return ret ? -1 : 0;
}

/* All that are not deduped yet, up to generation `max`. */
static int report_whole_files(struct dbhandle *db, const struct pass_starts *start,
			      unsigned int max, unsigned int max_files)
{
	struct file_pass pass[2];
	unsigned int n = file_passes(start, max, pass);
	int ret = 0;

	for (unsigned int i = 0; i < n; i++)
		if (report_file_groups(db, &pass[i], max_files))
			ret = -1;
	return ret;
}

/* The same for the extent groups, and in partial mode the blocks, of
 * generations (seq_lo, seq_hi], each pass from its own start on. */
static int report_window(struct dbhandle *db, unsigned int seq_lo,
			 unsigned int seq_hi, const struct pass_starts *start)
{
	unsigned int extents_lo = MAX(seq_lo, start->extents);
	unsigned int blocks_lo = MAX(seq_lo, start->blocks);
	bool failed = false;
	struct results_tree res;
	struct hash_tree dups_tree;

	free_all_filerecs();
	init_results_tree(&res);
	init_hash_tree(&dups_tree);

	vprintf("Loading duplicated hashes...\n");
	if (extents_lo < seq_hi)
		failed = dedupe_load_extent_hashes(db, &res, extents_lo, seq_hi);
	vprintf("Found %llu identical extents\n", res.num_extents);
	if (blocks_lo < seq_hi) {
		if (dedupe_load_block_hashes(db, &dups_tree, blocks_lo, seq_hi))
			failed = true;
		else
			failed |= find_additional_dedupe(&dups_tree, &res,
							 blocks_lo);
	}

	print_dupes_table(&res, false);
	free_results_tree(&res);
	free_hash_tree(&dups_tree);

	if (failed)
		eprintf("Error looking for the duplicates of generations "
			"(%u, %u]; the list is incomplete\n", seq_lo, seq_hi);
	return failed ? -1 : 0;
}

int report_duplicates(struct dbhandle *db, const struct pass_starts *start,
		      unsigned int max, unsigned int files_per_pass,
		      unsigned int stride)
{
	unsigned int lo, hi = first_window(start);
	bool failed = report_whole_files(db, start, max, files_per_pass);
	int ret;

	while ((ret = next_window(db, max, stride, &lo, &hi)) > 0) {
		if (interrupted()) {
			ret = 0;
			break;
		}
		if (report_window(db, lo, hi, start))
			failed = true;
	}
	if (failed)
		ret = -1;
	return ret;
}
