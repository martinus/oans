/*
 * scan_phase.c - the run's first phase, the scan of the roots, and the prune
 * that follows it.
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
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
/* After a libc header, which is what defines __GLIBC__. */
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "dbfile.h"
#include "debug.h"
#include "exclude.h"
#include "file_scan.h"
#include "fs_lock.h"
#include "interrupt.h"
#include "progress.h"
#include "prune.h"
#include "scan_stats.h"
#include "term.h"

#include "cli.h"
#include "hashfile_admin.h"
#include "report.h"

#include "scan_phase.h"

static int add_one_stdin_file(char *path, void *arg)
{
	if (scan_file(arg, path)) {
		declare_display_path(disp, path);

		eprintf("Error: cannot add %s into the lookup list\n",
			disp);
		return 1;
	}
	return 0;
}

static int add_files_from_stdin(struct filescan *fs)
{
	return for_each_stdin_line(add_one_stdin_file, fs);
}

static int scan_files_from_cmdline(struct filescan *fs, int numfiles,
				   char **files)
{
	int i;

	for (i = 0; i < numfiles; i++) {
		char *name = files[i];

		if (scan_file(fs, name)) {
			/* escape-ok: a command-line argument, typed by whoever runs oans. */
			eprintf("Error: cannot scan %s\n", name);
			return 1;
		}
	}

	return 0;
}

/*
 * Hand what the scan freed back to the system. The file queue, the seen-inode
 * set and the csum workers' buffers are gone once filescan_free() returns, but
 * glibc keeps their pages in its arenas, so the report or the dedupe phase
 * ran at the scan's high-water mark: 5.4M-file warm rerun, the report at
 * ~280 MB, ~130 MB after a trim of 12-15 ms (#413).
 */
static void release_scan_memory(void)
{
#ifdef __GLIBC__
	malloc_trim(0);
#endif
}

/*
 * The run's file count: what was queued for hashing, or, for a scan cut short,
 * the files that got their hashes, read or copied.
 */
static uint64_t files_done(uint64_t queued, const struct scan_totals *scan,
			   const struct layout_copy_stats *copied,
			   bool cut_short)
{
	return cut_short ? scan->hashed_files + copied->files : queued;
}

int scan_files(struct dedupe_driver *dd, struct filescan *fs,
	       const struct options *cfg,
	       bool stdin_list, char **roots, int nroots, struct dbhandle *db,
	       uint64_t *files_scanned, uint64_t *skips)
{
	int ret;
	struct filescan_params params = config_scan_params(cfg);
	/* Run the progress thread whenever there's an output to feed - the live
	 * display (unless -q) or the JSON stream. The run/join calls must gate on
	 * the same thing, so decide once. */
	bool want_progress = !quiet || cfg->progress_json;

	if (filescan_init(fs, &params, dbfile_config_top_seq(&dd->config)))
		return 1;
	/* A hashfile stays on the filesystem it was written on. Pinned before
	 * any root, so the UUID stored back below is it even when none locks. */
	fs_lock_pin(&fs->lock, dd->config.fs_uuid);
	filescan_walk_begin(fs);
	if (want_progress)
		pscan_run();

	/* Seed the walk with the roots (this only queues them). */
	if (stdin_list)
		ret = add_files_from_stdin(fs);
	else
		ret = scan_files_from_cmdline(fs, nroots, roots);

	/* Run the parallel walk + scan over everything seeded above. */
	if (!ret)
		ret = filescan_walk_run(fs, db);
	if (filescan_batch_lost(fs))
		ret = 1;

	/*
	 * Nothing could be locked onto a usable filesystem, so the walk saw no
	 * files. Fail loudly rather than printing a misleading "Nothing to
	 * deduplicate" and exiting 0. The most common cause is XFS on a kernel
	 * older than 6.4 scanned without root (its UUID needs libblkid).
	 */
	if (!ret && fs_lock_seed_failed(filescan_fs_lock(fs))) {
		eprintf("Error: none of the given paths are on a filesystem oans "
			"can deduplicate. It needs FIDEDUPERANGE, which btrfs "
			"and XFS provide; for XFS on a kernel older than 6.4, "
			"run oans as root.\n");
		ret = 1;
	}

	/*
	 * The walk ended without establishing that this filesystem supports
	 * FIDEDUPERANGE. Nothing was proved, so say so rather than exiting 0 on
	 * a filesystem that may well be unusable.
	 */
	if (!ret && fs_lock_report_unusable(filescan_fs_lock(fs)))
		ret = 1;

	/* Only once the walk actually ran: after a failure every pattern would
	 * trivially have "matched nothing" and would bury the real error. */
	if (!ret)
		filescan_report_excludes();

	pscan_finish_listing();
	filescan_free(fs);
	release_scan_memory();
	/* The csum workers write until filescan_free() has drained them (#274). */
	if (filescan_batch_lost(fs))
		ret = 1;
	if (want_progress) {
		/*
		 * A live dedupe phase (the only one that keeps drawing the block)
		 * runs when deduping on an interactive, non-verbose tty. Tell the
		 * scan to leave its worker block in place for it; otherwise (incl.
		 * JSON mode) the area is wiped clean.
		 *
		 * An interrupted run has no dedupe phase to hand the block to
		 * (process_duplicates returns before pdedupe_begin), so it must be
		 * wiped here or the worker rows are stranded on screen - the #179
		 * failure, which is what "a live block" and "a live printer" being
		 * different things keeps producing. So must one that could use
		 * none of its roots, which run() ends after the scan.
		 */
		bool dedupe_live = cfg->run_dedupe && !verbose &&
				   !cfg->progress_json && !interrupted() &&
				   !ret && isatty(STDOUT_FILENO) &&
				   !fs_lock_none_usable(filescan_fs_lock(fs));

		pscan_join(dedupe_live);
	}

	/* What the dedupe summary's first rows say the scan covered. */
	filescan_get_totals(filescan_stats(fs), &dd->scanned);

	/*
	 * Latch the per-run file count here, while the scan owns the progress
	 * counters: the dedupe phase reuses them, so a later read would be 0.
	 */
	if (files_scanned) {
		struct layout_copy_stats copied = filescan_layout_copied(fs);

		*files_scanned = files_done(pscan_files_scanned(), &dd->scanned,
					    &copied, ret || interrupted());
	}

	/*
	 * Same latch point, same reason (#145): read the walk's skip counters
	 * here, while the scan still owns them.
	 */
	if (skips)
		filescan_get_skips(filescan_stats(fs), skips);

	report_scan_stats(fs, cfg->scan_stats);

	if (ret)
		return ret;

	/*
	 * Note: the find-dupes indexes are built later, in process_duplicates(),
	 * so the (deferred, potentially slow) build happens under the live dedupe
	 * block rather than during a frozen gap after hashing.
	 *
	 * Sync the locked filesystem informations in the hashfile
	 */
	uuid_copy(dd->config.fs_uuid, fs_lock_get(filescan_fs_lock(fs))->uuid);
	ret = dbfile_sync_config(db, &dd->config);
	if (ret)
		return ret;

	return 0;
}

/* Say which stored roots look unmounted: rows below them, no files. */
static void report_kept_rows(const struct prune_keep *away)
{
	for (int i = 0; i < away->n; i++) {
		const struct prune_keep_root *r = &away->roots[i];

		if (!r->rows)
			continue;

		declare_display_path(disp, r->path);

		eprintf("Warning: stored path \"%s\" is %s, but the hashfile "
			"holds %lld file%s of it. It is probably not mounted, "
			"so this run removes nothing of it; one that names the "
			"paths still there does.\n", disp,
			r->missing ? "missing" : "empty", (long long)r->rows,
			r->rows == 1 ? "" : "s");
	}
}

/* Drop the rows of files that are gone or left out by now, and say how many. */
void prune_and_report(struct dedupe_driver *dd, struct filescan *fs,
		      struct dbhandle *db)
{
	struct prune_report pr = { .keep = &dd->away };
	int64_t pruned = filescan_prune_deleted(fs, db, &pr);
	int64_t deleted = pruned - pr.rejected;

	if (pruned > 0 && deleted)
		qprintf("Pruned %lld deleted file%s from the hashfile\n",
			(long long)deleted, deleted == 1 ? "" : "s");
	if (pruned > 0 && pr.rejected)
		qprintf("Dropped %lld file%s from the hashfile that this scan "
			"leaves out\n",
			(long long)pr.rejected, pr.rejected == 1 ? "" : "s");
	/*
	 * Not only -v: the prune is by existence, so a filesystem that is not
	 * mounted right now loses its rows, and they are hashed again once it
	 * is back (#288).
	 */
	if (pr.in_gone_dirs && pr.gone_dir) {
		declare_display_path(dir, pr.gone_dir);

		eprintf("Note: %lld of them were in directories that are gone "
			"too, such as %s. If that is a filesystem that is not "
			"mounted right now, its files are hashed again once it "
			"is back.\n",
			(long long)pr.in_gone_dirs, dir);
	}
	free(pr.gone_dir);
	report_kept_rows(&dd->away);
}
