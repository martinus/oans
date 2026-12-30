/*
 * dedupe_driver.c - what a run does after its scan (scan_phase.c): the
 * prune, then the dedupe (dedupe_stream.c) or, without -d, the report
 * (dupes_list.c) of what it found: the whole-file groups one after the other,
 * then extents and blocks by generation window.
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
#include <stdint.h>
#include <stdlib.h>

#include "dbfile.h"
#include "debug.h"
#include "find_dupes.h"
#include "interrupt.h"
#include "progress.h"
#include "test_hooks.h"

#include "cli.h"
#include "dedupe_marks.h"
#include "dedupe_stream.h"
#include "dupes_list.h"
#include "scan_phase.h"

#include "dedupe_driver.h"

/*
 * Read the hashfile's config into the copy the run writes back, so the dedupe
 * watermark starts where the last run left it.
 */
int dedupe_driver_load_config(struct dedupe_driver *dd, struct dbhandle *db)
{
	*dd = (struct dedupe_driver){0};
	return dbfile_get_config(db, &dd->config);
}

/*
 * Whether the run looks for duplicates at all. With -d it dedupes them; without,
 * it only prints them, and -q without -v prints nothing of the report: not the
 * groups (print_dupes_table()), not the -v load lines, not the search's notice
 * (find_additional_dedupe()). The report fills no counter, no run_history row
 * and no --progress=json record either (those come from the dedupe phase), so
 * such a run would load every group only to drop it: 0.7 s of a 1.2 s warm
 * rescan of 223k files.
 */
static bool finds_duplicates(const struct options *cfg)
{
	return cfg->run_dedupe || !quiet || verbose;
}

/*
 * How many files a batch of the dedupe phase is about: members of whole-file
 * groups, or the files of a window of generations for extents and blocks. The
 * scan seals a generation every --batchsize (default 1024) files, and a window
 * of one made each a barrier: the thread pool drained at every 1024 files, so
 * one large group regularly left every other worker idle, thousands of times
 * over on a big hashfile. Merging generations keeps the pool full; the cap
 * keeps the filerec/results memory of a batch bounded.
 */
#define DEDUPE_FILES_PER_PASS	(64 * 1024)

/*
 * `report` is left as the caller set it (zeroed) unless the dedupe phase runs:
 * no -d, an interrupted scan, or a failed read handle dedupe nothing.
 */
int process_duplicates(struct dedupe_driver *dd, struct filescan *fs,
		       const struct options *cfg, struct dbhandle *db,
		       struct dedupe_report *report)
{
	unsigned int max, first;
	unsigned int files_per_pass = DEDUPE_FILES_PER_PASS;
	unsigned int stride, windows;
	int ret = 0;
	/* Tests force many small batches to exercise what spans several. */
	const char *env = test_hook(HOOK_FILES_PER_PASS);
	int env_val = env ? atoi(env) : 0;

	if (env_val > 0)
		files_per_pass = (unsigned int)env_val;
	stride = files_per_pass / cfg->batch_size;

	if (stride < 1)
		stride = 1;

	/*
	 * Start the live dedupe block first, then do the deferred post-scan prep
	 * under it so the seconds it can take on a big hashfile animate instead of
	 * freezing the display. With the printer running, qprintf() routes these
	 * status lines above the block (see progress_log_sink). The prep:
	 *   - drop rows for files deleted from disk since they were scanned, so a
	 *     stale hashfile does not grow and the dedupe phase does not load
	 *     phantom groups (must precede the count and the per-pass loads);
	 *   - build the find-dupes indexes (deferred from the scan so it is not
	 *     maintained per row). Best-effort: the lookups are correct without
	 *     them, so a failure here (e.g. a read-only hashfile) must not abort;
	 *   - estimate the dup-group total so the bar and ETA have a scale.
	 * The pdedupe_set_activity() calls are harmless no-ops without a live block.
	 */
	if (cfg->hashfile)
		qprintf("Hashfile \"%s\" written\n", cfg->hashfile);

	/*
	 * An interrupted scan stops here. The batch is already committed
	 * (filescan_free, on the way out of scan_files), so everything below is
	 * work for a run that is going to continue - and none of it is cheap on
	 * a large hashfile: the prune walks every row, the index build is the
	 * one deferred from the scan, and the group analysis is the query that
	 * measured ~9 s on 2M files. Doing it anyway made Ctrl-C look ignored,
	 * because the run visibly moved on to the dedupe phase and then claimed
	 * "Nothing to deduplicate" when it had simply stopped looking.
	 */
	if (interrupted())
		return 0;

	/*
	 * Before the progress block begins, so there is none to end, and before
	 * anything moves the watermark: the next run does all of it.
	 */
	if (dbfile_max_dedupe_seq(db, &max)) {
		eprintf("Error: cannot tell which files are new since the last "
			"dedupe; the next run looks for their duplicates\n");
		return -1;
	}
	dd->start = pass_starts(&dd->config, cfg);
	first = first_window(&dd->start);
	windows = max > first ? (max - first + stride - 1) / stride : 0;

	if (cfg->run_dedupe)
		pdedupe_begin(windows, cfg->dedupe_threads);

	pdedupe_set_activity("checking for deleted files");
	prune_and_report(dd, fs, db);

	/*
	 * A run that looks for no duplicates stops after the prune: the indexes
	 * serve only the loads below (and the work estimate), and the next run
	 * that loads builds them. A hashfile that has them keeps them up to date
	 * on every scan anyway (dbfile_create_search_indexes()).
	 */
	if (!finds_duplicates(cfg))
		return 0;

	pdedupe_set_activity("building search indexes");
	(void)dbfile_create_search_indexes(db);

	/* Spawn a dedicated thread pool for block-based lookup */
	if (cfg->do_block_hash) {
		struct search_params sp = config_search_params(cfg);

		extents_search_init(&sp);
	}

	/*
	 * Scale the bar, from where the passes start, so both figures match
	 * exactly what the loaders hand the workers however that splits into
	 * batches. Skipped when no pass has anything to do: it is pure display,
	 * and there would be nothing to describe.
	 */
	if (cfg->run_dedupe && (windows || max > dd->start.files)) {
		struct file_pass pass[2];
		uint64_t groups, bytes;

		pdedupe_set_activity("analyzing duplicates");
		dbfile_count_dupe_work(db, pass,
				       file_passes(&dd->start, max, pass),
				       dd->start.extents,
				       cfg->only_whole_files, &groups, &bytes);
		pdedupe_set_estimate(groups);
		pdedupe_set_work_total(bytes);
	}

	if (cfg->run_dedupe) {
		/*
		 * Streaming producer: it owns the per-batch loads, advances
		 * the watermarks as batches complete (in order), and prints the
		 * summary. Filerecs are held per batch and released
		 * at batch completion - no free_all_filerecs() between batches.
		 */
		ret = stream_duplicates(dd, cfg, db, max, files_per_pass,
					stride, report);
	} else {
		ret = report_duplicates(db, &dd->start, max, files_per_pass,
					stride);
	}

	if (cfg->do_block_hash)
		extents_search_free();
	return ret;
}
