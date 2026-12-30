/*
 * oans.c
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


#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "debug.h"
#include "dbfile.h"
#include "file_scan.h"
#include "filerec.h"
#include "fs_lock.h"
#include "interrupt.h"
#include "priority.h"
#include "progress.h"
#include "scan_stats.h"
#include "term.h"
#include "test_hooks.h"
#include "threads.h"
#include "tsan.h"
#include "util.h"

#include "cli.h"
#include "dedupe_driver.h"
#include "hashfile_admin.h"
#include "report.h"
#include "scan_config.h"
#include "scan_phase.h"

/*
 * Exit status for a run that completed but covered less than it was asked to:
 * a root named on the command line could not be resolved or stat()ed (#146).
 *
 * Distinct from 1 so a wrapper can tell "degraded" from "broken" without
 * parsing --json: a typo, an unmounted path or a renamed share leaves the good
 * roots scanned and deduped, and only the status says something was missed.
 * Previously this was indistinguishable from success, so a Type=oneshot
 * systemd unit could never notice it and OnFailure= never fired.
 */
#define EXIT_INCOMPLETE		2

/* What a scan run covers: the operands, or the roots a replay stored. */
struct scan_roots {
	char	**roots;
	int	n;
	bool	replaying;	/* from the hashfile's stored scan config */
};

/* What a run did, for the --progress=json done event. */
struct run_result {
	uint64_t	files_scanned;
	uint64_t	groups;
	uint64_t	reclaimed;
	bool		incomplete;	/* it exits EXIT_INCOMPLETE */
};

/*
 * The modes that read or change the hashfile without a scan, or INT_MIN for a
 * scan. They answer -1 when the hashfile cannot be opened, which a shell sees
 * as 255, and some pass a SQLite code through; main() makes every failure 1,
 * as EXIT STATUS says (#275, #284).
 */
static int run_hashfile_mode(const struct run_request *req)
{
	switch (req->mode) {
	case RUN_LIST:
		return list_db_files(req->opts.hashfile);
	case RUN_REMOVE:
		return rm_db_files(req->opts.hashfile, req->stdin_list,
				   req->nfiles, req->files);
	case RUN_STATS:
		return print_hashfile_stats(req->opts.hashfile);
	case RUN_HISTORY:
		return print_hashfile_history(req->opts.hashfile);
	case RUN_JSON:
		return print_metrics_json(req->opts.hashfile);
	case RUN_PRUNE_BLOCKS:
		return prune_block_hashes(req->opts.hashfile);
	case RUN_SCAN:
		break;
	}
	return INT_MIN;
}

/* Nice 19 and the idle I/O class unless --priority=normal; -v says which. */
static void set_priority(bool normal)
{
	char desc[128];
	int err;

	if (!normal) {
		err = priority_lower();
		if (err)
			vprintf("Could not lower the priority to nice 19 and the "
				"idle I/O class: %s\n", strerror(err));
	}
	if (verbose) {
		priority_describe(desc, sizeof(desc));
		vprintf("Priority: %s (--priority=%s)\n", desc,
			normal ? "normal" : "low");
	}
}

/*
 * The run proper, on the frozen config: scan the roots, store the config,
 * find and (with -d) dedupe the duplicates, record the run. `res` (zeroed)
 * has what was done, also after a failure.
 */
static int run(const struct run_request *req, struct dedupe_driver *dd,
	       struct dbhandle *db, const struct scan_roots *sr,
	       struct run_result *res)
{
	const struct options *cfg = &req->opts;
	/* The scan's state; the prune in process_duplicates() reads its seen-set. */
	_cleanup_(filescan_release) struct filescan fs = {0};
	int ret;
	uint64_t scan_skips[SCAN_SKIP__COUNT] = {0};

	print_header(cfg);

	ret = dbfile_prune_unscanned_files(db);
	if (ret) {
		eprintf("Unable to prune unscanned files\n");
		return ret;
	}

	ret = scan_files(dd, &fs, cfg, req->stdin_list, sr->roots, sr->n, db,
			 &res->files_scanned, scan_skips);
	if (ret)
		return ret;

	{
		struct layout_copy_stats copied = filescan_layout_copied(&fs);

		report_scan_skips(scan_skips, &copied);
	}

	/*
	 * The run looked at nothing, so it says nothing about the hashfile: one
	 * mistyped path must not replace the stored config with an empty root
	 * list, nor cost the rows of another filesystem that is not mounted.
	 */
	if (fs_lock_none_usable(filescan_fs_lock(&fs))) {
		eprintf("Error: none of the paths could be scanned%s.\n",
			cfg->hashfile ? "; the hashfile is unchanged" : "");
		res->incomplete = true;
		return EXIT_INCOMPLETE;
	}

	/* Remember this run so a later bare `oans --hashfile=X` replays it. */
	if (!sr->replaying && !req->stdin_list && cfg->hashfile)
		persist_scan_config(req, db, sr->roots, sr->n);

	/*
	 * process_duplicates() does the post-scan prep (prune deleted files,
	 * build the find-dupes indexes, count groups) under the live dedupe
	 * block, so those seconds animate instead of freezing the display.
	 */
	{
		struct dedupe_report report = { 0 };

		if (process_duplicates(dd, &fs, cfg, db, &report))
			ret = 1;
		res->groups = report.groups;
		res->reclaimed = report.reclaimed;

		/*
		 * Append this run to the hashfile's history (fuels
		 * --history/--json) - but not an interrupted one, which covered
		 * an arbitrary prefix of the tree. Recording it would make
		 * --history read as a completed scan of everything, and its
		 * skip counters would look like a healthy run's.
		 */
		if (cfg->hashfile && !interrupted()) {
			struct run_record rec = {
				.ts = time(NULL),
				.duration_ms = (int64_t)(elapsed_seconds() * 1000.0),
				.files_scanned = res->files_scanned,
				.reclaimed = res->reclaimed,
				.groups = res->groups,
				.deduped = cfg->run_dedupe,
				.skip_permission = scan_skips[SCAN_SKIP_PERMISSION],
				.skip_unreadable = scan_skips[SCAN_SKIP_UNREADABLE],
				.skip_path_too_long = scan_skips[SCAN_SKIP_PATH_TOO_LONG],
				.skip_unsupported_fs = scan_skips[SCAN_SKIP_UNSUPPORTED_FS],
				.readonly_subvols = scan_skips[SCAN_SKIP_READONLY_SUBVOL],
			};
			if (dbfile_record_run(db, &rec))
				ret = 1;
		}
	}

	/*
	 * Reclaim space if a prune this run left the hashfile mostly free - but
	 * never on the way out of a Ctrl-C. A VACUUM rewrites the whole file and
	 * cannot be interrupted, so it is the longest thing an interrupted run
	 * could still do, and the run that was asked to stop is the last one that
	 * should do it. The next complete run compacts instead.
	 */
	if (cfg->hashfile && !interrupted())
		dbfile_maybe_vacuum(db);

	/*
	 * Report the unusable root only once the run is otherwise complete: the
	 * remaining roots are still scanned and deduped, exactly as before. An
	 * existing failure keeps its own status - this must not mask a real one.
	 */
	/*
	 * A replayed root that has vanished counts too, and is the case that
	 * matters most: a timer whose stored config lost one of three shares to
	 * an unmount goes on narrowing every run, exiting 0 each time. Losing
	 * *every* root already fails hard above, before any pruning. A root that
	 * is an empty directory the hashfile has files of is the same case: an
	 * unmount usually leaves the mount point behind.
	 */
	if (!ret && (fs_lock_roots_unusable(filescan_fs_lock(&fs)) ||
		     dd->away.missing || prune_keep_any(&dd->away))) {
		ret = EXIT_INCOMPLETE;
		res->incomplete = true;
	}
	return ret;
}

/*
 * Open the hashfile and settle what the scan covers: the operands, or the
 * roots a bare `oans --hashfile=X` replays into `replay`. The last writes to
 * the config, the replay's options and the storage defaults, happen here.
 * Answers 0, or the run's failure status once it said why.
 */
static int open_scan(struct run_request *req, struct dedupe_driver *dd,
		     struct dbhandle **db, struct scan_config *replay,
		     struct scan_roots *sr)
{
	int ret;

	/*
	 * A bare replay reads a stored configuration, so there must be a
	 * hashfile to read it from: opening one creates it, and a typo in the
	 * path then left an empty hashfile behind (#284). And that hashfile
	 * must hold one: the open below rebuilds a duperemove hashfile, which
	 * has none, so the refused replay left it empty.
	 */
	if (req->nfiles == 0 && !req->stdin_list &&
	    (!hashfile_exists(req->opts.hashfile,
			      "no files given to scan or replay") ||
	     !can_replay(req->opts.hashfile)))
		return 1;

	*db = dbfile_open_scan_handle(req->opts.hashfile,
				      req->opts.blocksize_given);
	if (!*db)
		return 1;	/* EXIT STATUS in the man page (#284) */

	ret = dedupe_driver_load_config(dd, *db);
	if (ret)
		return ret;

	sr->n = req->nfiles;
	sr->roots = req->files;

	/*
	 * Self-describing hashfile: with no file arguments, replay the scan
	 * config (options + roots + excludes) the last run stored.
	 */
	if (sr->n == 0 && !req->stdin_list) {
		if (replay_scan_config(*db, &req->opts, replay, &dd->away))
			return 1;
		sr->n = replay->nroots;
		sr->roots = replay->roots;
		sr->replaying = true;
	}

	/*
	 * Pick the thread counts to suit the target's storage (unless set
	 * explicitly). A file list on stdin names no root up front - roots[0]
	 * is "-", which would probe whatever happens to be called that in the
	 * cwd - so it gets the default for unknown media.
	 */
	apply_storage_defaults(&req->opts,
			       req->stdin_list ? NULL : sr->roots[0]);
	return 0;
}

/*
 * The exit status of a scan run that ended with `ret`; after the last print.
 *
 * Output nobody got, or a real error, is 1, as EXIT STATUS says: `ret` is
 * whatever the error's source returned - a SQLite code, an errno - and
 * SQLITE_INTERNAL is 2, which reads as EXIT_INCOMPLETE. Then what a shell
 * reports for a signalled child, so a wrapper sees "interrupted". It comes
 * second because an error found on the way out is the more useful status and
 * not the signal's doing, but replaces an incomplete run's (#284: a replay that
 * had lost a root exited 2 when interrupted).
 */
static int final_status(int ret, bool incomplete)
{
	if (stdout_lost() || (ret && !incomplete))
		return 1;
	if (interrupted())
		return 128 + interrupt_signo();
	return ret;
}

int main(int argc, char **argv)
{
	int ret;
	struct scan_roots sr = {0};
	struct run_result res = {0};
	struct scan_config replay = {0};
	struct dedupe_driver dd = {0};
	_cleanup_(run_request_free) struct run_request req = {0};
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;

	/*
	 * static: stdout keeps this buffer until exit() flushes it, after main()
	 * has returned. A buffer in main()'s frame would be flushed from a dead
	 * frame (C11 7.21.5.6), and a partial line - a progress line without
	 * its '\n' - would be written from freed stack.
	 */
	static char stdbuf[BUFSIZ];

	std_fds_claim();	/* before anything opens a file */
	setvbuf(stdout, stdbuf, _IOLBF, BUFSIZ);

	/* Before any thread starts: every message prints above the live
	 * progress block while one is up (#179). */
	log_set_sink(progress_log_sink);

	/* Once, before any thread: from here on the hooks are only read. */
	test_hooks_load();
	oans_tsan_init();	/* TSAN builds only; see tsan.h */
	dbfile_sqlite_config();	/* before any hashfile is opened */

	init_filerec();

	/* Help, the version and a refused command line end the run here. */
	switch (cli_parse(argc, argv, &req)) {
	case CLI_RUN:
		break;
	case CLI_HELP:
		help();
		exit(stdout_lost() ? 1 : 0);
	case CLI_VERSION:
		print_version();
		exit(stdout_lost() ? 1 : 0);
	case CLI_EXIT_FAILURE:
		exit(1);
	}

	color_init(req.no_color);
	progress_set_json(req.opts.progress_json);
	start_timer();

	/*
	 * From here on a SIGINT/SIGTERM unwinds the run through its normal exit
	 * path instead of killing it, so the open write batch is committed
	 * rather than discarded (#201). Installed after option parsing: nothing
	 * before this point has produced work worth saving.
	 */
	interrupt_install();
	pool_push_init();

	/* Allow larger than unusal amount of open files. On linux
	 * this should bw increase form 1K to 512K open files
	 * simultaneously.
	 *
	 * On multicore SSD machines it's not hard to get to 1K open
	 * files.
	 */
	increase_limits();

	/* -L, -R, --stats, --history, --json, --prune-block-hashes end here,
	 * at the inherited priority: no threads, and the user waits on them. */
	ret = run_hashfile_mode(&req);
	if (ret != INT_MIN)
		return stdout_lost() || ret ? 1 : 0;

	/* Before any thread: threads inherit it. */
	set_priority(req.normal_priority);

	ret = open_scan(&req, &dd, &db, &replay, &sr);

	/*
	 * The config is frozen from here on: run() and everything it starts see
	 * it only through `const`, and each layer gets its slice as an argument.
	 */
	if (!ret)
		ret = run(&req, &dd, db, &sr, &res);

	/* Whatever block a phase did not end - a failed scan, a signal in the
	 * gap before the dedupe phase - goes, and the cursor comes back (#286). */
	progress_abandon();

	scan_config_free(&replay);
	prune_keep_free(&dd.away);
	free_all_filerecs();

#ifdef DEBUG_BUILD
	show_mem_stats();
#else
	if (ret == ENOMEM || debug)
		show_mem_stats();
#endif

	ret = final_status(ret, res.incomplete);

	/* Here and nowhere else, so that a run that failed or was interrupted
	 * ends its --progress=json stream like any other (a no-op without). */
	pscan_json_done(res.files_scanned, res.groups, res.reclaimed, ret);
	return ret;
}
