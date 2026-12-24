/*
 * report.c - what oans prints on stdout with stdio: the read-only report
 * modes (-L, --stats, --history, --json), --prune-block-hashes, the help, the
 * version, the run's header and its scan summary.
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
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib.h>

#include "csum.h"
#include "dbfile.h"
#include "dbfile_report.h"
#include "debug.h"
#include "file_scan.h"
#include "results-tree.h"
#include "progress.h"
#include "scan_stats.h"
#include "term.h"
#include "test_hooks.h"
#include "util.h"

#include "hashfile_admin.h"
#include "scan_config.h"

#include "report.h"

static void print_file(char *filename, char *ino, char *subvol)
{
	declare_display_path(disp, filename);

	if (verbose)
		printf("%s\t%s\t%s\n", disp, ino, subvol);
	else
		printf("%s\n", disp);
}

/* Human duration for the timing lines: ms under a second, else seconds. */
static const char *fmt_dur(char *buf, size_t n, double s)
{
	if (s < 1.0)
		snprintf(buf, n, "%.0f ms", s * 1000.0);
	else
		snprintf(buf, n, "%.2f s", s);
	return buf;
}

/* model_mem_stats() with SQLite's heap figures, which model cannot ask for. */
void show_mem_stats(void)
{
	uint64_t sq_used, sq_highwater;

	dbfile_memory_usage(&sq_used, &sq_highwater);
	model_mem_stats(sq_used, sq_highwater);
}

/* Format a unix timestamp as local time with strftime(3). */
static void fmt_localtime(int64_t ts, const char *fmt, char *buf, size_t n)
{
	time_t t = (time_t)ts;
	struct tm tm;

	localtime_r(&t, &tm);
	strftime(buf, n, fmt, &tm);
}

/* Open the hashfile for a report mode; NULL once it said why not. */
static struct dbhandle *open_report(char *filename)
{
	struct dbhandle *db = dbfile_open_handle_ro(filename);

	if (!db)
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: Could not open \"%s\"\n", filename);
	return db;
}

/*
 * Have `gather` read all of a report into `r`; nonzero once it was said why it
 * could not. A report prints after this, so a failure leaves no half of one.
 *
 * What is read through the handle is one transaction, and while that is open a
 * running scan cannot reuse its WAL. Printing can block for as long as somebody
 * looks at a pager, or for good after a Ctrl-Z, so no report holds a handle
 * while it prints. -L has to: it is a line per file.
 */
static int read_report(char *filename,
		       int (*gather)(struct dbhandle *db, void *r), void *r)
{
	struct dbhandle *db = open_report(filename);
	int ret;

	if (!db)
		return -1;
	ret = gather(db, r);
	dbfile_close_handle(db);
	return ret;
}

/* Everything --stats prints, read before the first line of it. */
struct stats_report {
	struct dbfile_config		cfg;
	struct dbfile_identity		id;
	struct scan_config		sc;
	int				have_sc;
	struct dbfile_stats		st;
	struct dbfile_size_summary	sz;
	uint64_t			groups, dupfiles, reclaim;
	struct dbfile_dup_group		top[10];
	int				ntop;
	double				t_load, t_analysis;
};

static void stats_report_free(struct stats_report *r)
{
	scan_config_free(&r->sc);
	while (r->ntop)
		free(r->top[--r->ntop].path);
}

static int stats_report_read(struct dbhandle *db, void *arg)
{
	struct stats_report *r = arg;
	double t0;

	if (dbfile_get_config(db, &r->cfg) || dbfile_get_identity(db, &r->id))
		return -1;
	r->have_sc = dbfile_load_scan_config(db, &r->sc);
	if (r->have_sc < 0)
		return -1;

	/* files: count/hashed/logical/largest/median, one scan of the sizes. */
	t0 = g_get_monotonic_time() / 1e6;
	if (dbfile_get_stats(db, &r->st) ||
	    dbfile_get_size_summary(db, r->st.num_files, &r->sz))
		return -1;
	r->t_load = g_get_monotonic_time() / 1e6 - t0;

	/* whole-file duplicates: one group-by feeds every figure. */
	t0 = g_get_monotonic_time() / 1e6;
	if (dbfile_dup_summary(db, &r->groups, &r->dupfiles, &r->reclaim,
			       r->top, ARRAY_SIZE(r->top), &r->ntop))
		return -1;
	r->t_analysis = g_get_monotonic_time() / 1e6 - t0;
	return 0;
}

/*
 * Print a human-readable report about a hashfile (folds in the old hashstats
 * tool): identity, contents, how much whole-file duplication it records, and
 * how long the load and the duplicate-analysis queries took on this hashfile.
 */
int print_hashfile_stats(char *filename)
{
	_cleanup_(stats_report_free) struct stats_report r = {0};
	const struct dbfile_config *cfg = &r.cfg;
	const struct dbfile_identity *id = &r.id;
	const struct scan_config *sc = &r.sc;
	struct stat sb;
	char uuid_str[37] = "";
	char htype[9] = "", b1[16], b2[16];
	int k, i;
	uint64_t files, hashed, unhashed, logical;

	if (read_report(filename, stats_report_read, &r))
		return -1;

	uuid_unparse(cfg->fs_uuid, uuid_str);
	memcpy(htype, cfg->hash_type, 8);
	for (k = 7; k >= 0 && (htype[k] == ' ' || htype[k] == '\0'); k--)
		htype[k] = '\0';

	/* escape-ok: oans's own --hashfile argument. */
	printf("%s%soans hashfile%s  %s", col_bold, col_blue, col_reset, filename);
	/* longpath-ok: the hashfile, named by the user, never scanned. */
	if (stat(filename, &sb) == 0)
		printf("  %s(%s on disk)%s", col_dim, human_size(sb.st_size), col_reset);
	printf("\n");
	printf("  %sformat%s          %d.%d%s\n", col_dim, col_reset, cfg->major,
	       cfg->minor, id->app_id == OANS_APP_ID ? "  (oans)" : "");
	printf("  %shashing%s         %s, %s blocks\n", col_dim, col_reset,
	       htype, human_size(cfg->blocksize));
	printf("  %sfilesystem%s      %s\n", col_dim, col_reset, uuid_str);
	if (id->page_count > 0)
		printf("  %sfree space%s      %s   %s(%.1f%% of the file, reclaimed by a VACUUM)%s\n",
		       col_dim, col_reset, human_size(id->freelist * id->page_size),
		       col_dim, 100.0 * id->freelist / id->page_count, col_reset);

	/* --- stored scan config (self-describing hashfile), if any --- */
	if (r.have_sc) {
		char *opts = scan_config_options_str(sc);
		_cleanup_(freep) char *hf = shell_quote(filename);

		/* escape-ok: shell_quote() leaves no control byte. */
		printf("\n%s%sstored scan%s   %s(replayed by: oans --hashfile=%s)%s\n",
		       col_bold, col_blue, col_reset, col_dim, hf, col_reset);
		printf("  %soptions%s         %s\n", col_dim, col_reset, opts);
		free(opts);
		for (i = 0; i < sc->nroots; i++) {
			declare_display_path(disp, sc->roots[i]);

			printf("  %s%s%s %s\n", col_dim,
			       i == 0 ? "paths      " : "           ",
			       col_reset, disp);
		}
		for (i = 0; i < sc->nexcludes; i++) {
			declare_display_path(disp, sc->excludes[i]);

			printf("  %s%s%s %s\n", col_dim,
			       i == 0 ? "excludes   " : "           ",
			       col_reset, disp);
		}
	}

	files = r.st.num_files;
	hashed = r.sz.hashed;
	logical = r.sz.logical;
	unhashed = files - hashed;

	printf("\n%s%sfiles%s\n", col_bold, col_blue, col_reset);
	printf("  %stracked%s         %"PRIu64"\n", col_dim, col_reset, files);
	printf("  %shashed%s          %"PRIu64"\n", col_dim, col_reset, hashed);
	if (unhashed)
		printf("  %sunread%s          %"PRIu64"   %s(no file digest: unique size, or hashing not finished)%s\n",
		       col_dim, col_reset, unhashed, col_dim, col_reset);
	printf("  %sextent hashes%s   %"PRIu64"\n", col_dim, col_reset, r.st.num_e_hashes);
	printf("  %sblock hashes%s    %"PRIu64, col_dim, col_reset, r.st.num_b_hashes);
	/*
	 * Block hashes only serve --dedupe-options=partial. If the stored scan
	 * config no longer uses it they are dead weight that no future run will
	 * read, and nothing reclaims them: they are dropped per file only when a
	 * file is re-hashed, which on a stable tree never happens (#160). Say so
	 * here, where the user is already looking at what the hashfile costs.
	 */
	if (r.st.num_b_hashes && r.have_sc && !sc->do_block_hash)
		printf("   %s(unused by the stored config; "
		       "--prune-block-hashes reclaims them)%s",
		       col_yellow, col_reset);
	printf("\n");
	printf("  %slogical data%s    %s\n", col_dim, col_reset, human_size(logical));
	printf("  %sfile sizes%s      avg %s", col_dim, col_reset,
	       human_size(files ? logical / files : 0));
	printf(" %s·%s median %s", col_dim, col_reset, human_size(r.sz.median));
	printf(" %s·%s largest %s\n", col_dim, col_reset, human_size(r.sz.largest));

	printf("\n%s%swhole-file duplicates%s\n", col_bold, col_blue, col_reset);
	printf("  %sgroups%s          %"PRIu64"\n", col_dim, col_reset, r.groups);
	printf("  %sfiles in groups%s %"PRIu64"\n", col_dim, col_reset, r.dupfiles);
	printf("  %sduplicated%s      %s%s%s   %s(%.1f%% of tracked data; logical - already"
	       " freed if deduped, see --history)%s\n",
	       col_dim, col_reset, col_green, human_size(r.reclaim), col_reset,
	       col_dim, logical ? 100.0 * r.reclaim / logical : 0.0, col_reset);
	if (r.ntop)
		printf("  %stop groups%s      %ssize x copies · duplicated · example%s\n",
		       col_dim, col_reset, col_dim, col_reset);
	for (i = 0; i < r.ntop; i++) {
		char szb[48], wb[32];

		snprintf(szb, sizeof(szb), "%s x %"PRIu64, human_size(r.top[i].size),
			 r.top[i].count);
		snprintf(wb, sizeof(wb), "%s", human_size(r.top[i].waste));
		const char *raw = r.top[i].path ? r.top[i].path : "";
		declare_display_path(example, raw);

		printf("    %-18s %s%10s%s  %s\n", szb, col_dim, wb, col_reset,
		       example);
	}

	printf("\n%s%stiming%s\n", col_bold, col_blue, col_reset);
	printf("  %sload%s            %s\n", col_dim, col_reset,
	       fmt_dur(b1, sizeof(b1), r.t_load));
	printf("  %sdup analysis%s    %s   %s(the group-by over %"PRIu64" files)%s\n",
	       col_dim, col_reset, fmt_dur(b2, sizeof(b2), r.t_analysis),
	       col_dim, hashed, col_reset);
	return 0;
}

/*
 * Print s as a JSON string literal (quotes + minimal escaping).
 *
 * JSON text is UTF-8, and a path is any bytes: a byte that starts no valid
 * UTF-8 sequence (a Latin-1 name, say) is written as \u00NN of the byte, as if
 * it were Latin-1. Lossy - a real U+00E9 and a raw 0xE9 byte print the same -
 * but the output stays valid JSON, where passing the byte through made every
 * consumer reject the whole object.
 */
static void print_json_str(const char *s)
{
	putchar('"');
	for (; *s; s++) {
		const unsigned char *p = (const unsigned char *)s;
		unsigned char c = *p, cp;
		/* Same policy as sanitize_ctrl(), a different rendering: JSON
		 * spells a dangerous byte \u00NN. Asking one classifier keeps
		 * the two from drifting apart. */
		size_t n = ctrl_seq_len(p, &cp);

		if (n) {
			printf("\\u%04x", cp);
			s += n - 1;
		} else if (c == '"' || c == '\\') {
			printf("\\%c", c);
		} else if ((n = utf8_seq_len(p))) {
			fwrite(s, 1, n, stdout);
			s += n - 1;
		} else {
			printf("\\u%04x", c);
		}
	}
	putchar('"');
}

/* One --history timeline row. */
static void print_history_row(const struct dbfile_run_row *row)
{
	char when[32];

	fmt_localtime(row->ts, "%Y-%m-%d %H:%M", when, sizeof(when));
	printf("    %s  %10s  %7.1fs  %9"PRIu64"  %s", when,
	       human_size(row->reclaimed), row->duration_ms / 1000.0,
	       row->files_scanned, row->deduped ? "dedupe" : "scan");
	/*
	 * A degraded run must be visible in the timeline, not only in --json:
	 * "0 B reclaimed" looks identical to a healthy run on a clean tree
	 * (#145).
	 */
	if (row->skipped)
		printf("  %s(%"PRId64" skipped)%s",
		       col_yellow, row->skipped, col_reset);
	printf("\n");
}

/* Everything --history prints. */
struct history_report {
	struct run_summary	sum;
	struct dbfile_run_row	rows[20];
	int			nrows;
};

static int history_report_read(struct dbhandle *db, void *arg)
{
	struct history_report *r = arg;

	return dbfile_get_run_summary(db, &r->sum) ||
	       dbfile_get_recent_runs(db, r->rows, ARRAY_SIZE(r->rows),
				      &r->nrows);
}

int print_hashfile_history(char *filename)
{
	struct history_report r;
	const struct run_summary *sum = &r.sum;
	char since[32];

	if (read_report(filename, history_report_read, &r))
		return -1;

	/* escape-ok: oans's own --hashfile argument. */
	printf("%s%soans history%s  %s\n", col_bold, col_blue, col_reset, filename);
	if (sum->runs == 0) {
		printf("  %sno runs recorded yet%s\n", col_dim, col_reset);
		return 0;
	}

	fmt_localtime(sum->first_ts, "%Y-%m-%d", since, sizeof(since));
	printf("  %ssince%s        %s  %s(%"PRIu64" run%s)%s\n", col_dim, col_reset,
	       since, col_dim, sum->runs, sum->runs == 1 ? "" : "s", col_reset);
	printf("  %sreclaimed%s    %s%s%s total\n", col_dim, col_reset, col_green,
	       human_size(sum->total_reclaimed), col_reset);
	printf("  %sfiles hashed%s %"PRIu64" %s(cumulative)%s\n", col_dim, col_reset,
	       sum->total_files, col_dim, col_reset);

	printf("\n  %srecent%s   %sdate · reclaimed · elapsed · files · mode%s\n",
	       col_dim, col_reset, col_dim, col_reset);
	for (int i = 0; i < r.nrows; i++)
		print_history_row(&r.rows[i]);
	return 0;
}

/* Everything --json prints. */
struct metrics_report {
	struct dbfile_config	cfg;
	struct dbfile_stats	st;
	struct run_summary	sum;
	struct scan_config	sc;
	int			have_sc;
	uint64_t		logical, hashed, groups, dupfiles, reclaimable;
};

static int metrics_report_read(struct dbhandle *db, void *arg)
{
	struct metrics_report *r = arg;

	if (dbfile_get_config(db, &r->cfg) ||
	    dbfile_get_run_summary(db, &r->sum) ||
	    dbfile_get_stats(db, &r->st) ||
	    dbfile_get_file_totals(db, &r->logical, &r->hashed) ||
	    dbfile_dup_summary(db, &r->groups, &r->dupfiles, &r->reclaimable,
			       NULL, 0, NULL))
		return -1;
	r->have_sc = dbfile_load_scan_config(db, &r->sc);
	return r->have_sc < 0 ? -1 : 0;
}

int print_metrics_json(char *filename)
{
	struct metrics_report r = {0};
	const struct run_summary *sum = &r.sum;

	if (read_report(filename, metrics_report_read, &r))
		return -1;

	printf("{\n  \"hashfile\": ");
	print_json_str(filename);
	printf(",\n");
	printf("  \"format\": \"%d.%d\",\n", r.cfg.major, r.cfg.minor);
	printf("  \"block_size\": %u,\n", r.cfg.blocksize);
	printf("  \"files_tracked\": %"PRIu64",\n", r.st.num_files);
	printf("  \"files_hashed\": %"PRIu64",\n", r.hashed);
	printf("  \"extent_hashes\": %"PRIu64",\n", r.st.num_e_hashes);
	printf("  \"block_hashes\": %"PRIu64",\n", r.st.num_b_hashes);
	printf("  \"logical_bytes\": %"PRIu64",\n", r.logical);
	printf("  \"dup_groups\": %"PRIu64",\n", r.groups);
	printf("  \"dup_files\": %"PRIu64",\n", r.dupfiles);
	/* Logical upper bound; real disk freed is smaller on compressed fs. */
	printf("  \"reclaimable_logical_bytes\": %"PRIu64",\n", r.reclaimable);
	printf("  \"runs\": %"PRIu64",\n", sum->runs);
	printf("  \"reclaimed_total_bytes\": %"PRIu64",\n", sum->total_reclaimed);
	/*
	 * Split so a dashboard can alarm on the latest run rather than on a
	 * lifetime total, which only ever grows and so cannot distinguish "last
	 * night lost a subtree" from "one run did, months ago" (#145).
	 */
	printf("  \"scan_skipped_last_run\": {\n");
	printf("    \"permission\": %"PRIu64",\n", sum->last_skip_permission);
	printf("    \"unreadable\": %"PRIu64",\n", sum->last_skip_unreadable);
	printf("    \"path_too_long\": %"PRIu64",\n", sum->last_skip_path_too_long);
	printf("    \"unsupported_fs\": %"PRIu64"\n", sum->last_skip_unsupported_fs);
	printf("  },\n");
	printf("  \"scan_skipped_errors_total\": %"PRIu64",\n", sum->total_skip_errors);
	/*
	 * Whether the stored config deduplicates at all. A job seeded without -d
	 * reports 0 reclaimed forever, which is also what a healthy job on a
	 * clean tree reports - this is what tells them apart (#149). null, not
	 * absent, when no run has stored a configuration: a consumer can test
	 * the key without guarding for it.
	 */
	printf("  \"scan_configured_dedupe\": %s,\n",
	       r.have_sc == 0 ? "null" : r.sc.run_dedupe ? "true" : "false");
	scan_config_free(&r.sc);
	/*
	 * Deliberately outside the error object: a skipped snapshot is a saving,
	 * not a fault, but it does mean the run covered less than the tree (#156).
	 */
	printf("  \"readonly_subvols_skipped_last_run\": %"PRIu64",\n",
	       sum->last_readonly_subvols);
	printf("  \"last_run_ts\": %"PRId64"\n", sum->last_ts);
	printf("}\n");
	return 0;
}

/*
 * --prune-block-hashes: drop the blocks table and compact (#160).
 *
 * Block hashes serve only --dedupe-options=partial. They are removed per file
 * by dbfile_remove_hashes() when a file is re-hashed, but a hashfile's whole
 * point is that unchanged files are *not* re-hashed - so on a stable tree, a
 * user who ran partial once carries those rows forever, and they can be the
 * bulk of the file (a fully-mapped 1 TiB at -b 4K stores ~8 GiB of digests).
 *
 * Explicit rather than automatic: dropping them silently on any non-partial run
 * would make the next partial run re-hash the whole tree, which is exactly the
 * kind of invisible cost the hashfile exists to avoid.
 */
int prune_block_hashes(char *filename)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	struct stat sb;
	uint64_t before_bytes = 0, after_bytes = 0;
	int64_t dropped;

	if (!hashfile_exists(filename, "nothing to prune"))
		return -1;
	db = dbfile_open_handle(filename);
	if (!db) {
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: Could not open \"%s\"\n", filename);
		return -1;
	}

	/* longpath-ok: the hashfile, named by the user, never scanned. */
	if (stat(filename, &sb) == 0)
		before_bytes = sb.st_size;

	dropped = dbfile_drop_block_hashes(db);
	if (dropped < 0)
		return -1;

	if (dropped == 0) {
		printf("No block hashes stored; nothing to prune.\n");
		return 0;
	}

	/*
	 * Unconditional, unlike the scan path's dbfile_maybe_vacuum(): we just
	 * freed the pages the user asked us to reclaim, so deferring compaction
	 * behind a 25%-free threshold would report a saving that has not
	 * happened yet.
	 */
	printf("Dropped %"PRId64" block hash%s; compacting ... ", dropped,
	       dropped == 1 ? "" : "es");
	fflush(stdout);
	if (dbfile_vacuum(db)) {
		printf("\n");
		return -1;
	}
	printf("done\n");

	/*
	 * Close before measuring: in WAL mode VACUUM writes through the WAL and
	 * the main database file does not shrink until the checkpoint that
	 * closing performs. stat()ing here instead reports the pre-VACUUM size
	 * and cheerfully claims "0 B freed" after reclaiming most of the file.
	 */
	dbfile_close_handle(db);
	db = NULL;

	/* longpath-ok: the hashfile, named by the user, never scanned. */
	if (stat(filename, &sb) == 0)
		after_bytes = sb.st_size;

	if (before_bytes && after_bytes && after_bytes <= before_bytes)
		printf("Hashfile %s -> %s (%s freed)\n",
		       human_size(before_bytes), human_size(after_bytes),
		       human_size(before_bytes - after_bytes));

	printf("Note: a later --dedupe-options=partial run will re-hash the "
	       "tree to rebuild them.\n");
	return 0;
}

int list_db_files(char *filename)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = open_report(filename);

	/* Prints as it reads, see read_report(). */
	return db ? dbfile_iter_files(db, &print_file) : -1;
}

/*
 * The next open() would otherwise become the closed one of 0, 1 and 2 and take
 * what is printed: the filesystem probe opens a scanned file for writing.
 * The root directory is always there, and neither a read nor a write of it
 * succeeds, so stdout_lost() and a file list on stdin fail as on a closed one.
 */
void std_fds_claim(void)
{
	for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; fd++)
		/* The lowest free number is fd: those below it are taken. */
		if (fcntl(fd, F_GETFD) == -1)
			/* longpath-ok: a fixed name, never a scanned file. */
			(void)!open("/", O_RDONLY | O_DIRECTORY);
}

/*
 * stdio keeps an error flag for a failed write but not its errno, so a reader
 * that is gone is told by poll(): POLLERR on a pipe nobody reads. It usually
 * kills the run with SIGPIPE; where the signal is ignored (a systemd unit's
 * default) the run goes on and ends as if it had been read.
 */
bool stdout_lost(void)
{
	struct pollfd out = { .fd = STDOUT_FILENO };

	fflush(stdout);
	if (!ferror(stdout))
		return false;
	if (poll(&out, 1, 0) > 0 && (out.revents & (POLLERR | POLLHUP)))
		return false;
	eprintf("Error: the output is incomplete, writing to standard output "
		"failed\n");
	return true;
}

void print_version(void)
{
	char *s = NULL;
#ifdef	DEBUG_BUILD
	s = " (debug build)";
#endif
	/* The integration suite reads this to skip what needs a hook (#295). */
	printf("oans %s%s%s\n", VERSTRING, s ? s : "",
	       OANS_TEST_HOOKS ? "" : " (without test hooks)");
}

/*
 * Full help text, printed for -h/--help. Self-contained (the man page is not
 * consulted, so this works from an uninstalled build); points at 'man 8 oans'
 * for the complete reference.
 */
void help(void)
{
	printf(
"Usage: oans [options] <file|dir>...\n"
"\n"
"Find duplicate data across files and, with -d, ask the kernel to make them\n"
"share storage - reclaiming duplicated space without changing file contents.\n"
"Works on btrfs and xfs. Pass files/directories to scan, or a single '-' to\n"
"read the list from standard input.\n"
"\n"
"Operation:\n"
"  -d                          deduplicate: submit matching extents to the kernel\n"
"  -r                          recurse into subdirectories\n"
"      --hashfile=FILE         store hashes in FILE (SQLite) for incremental runs;\n"
"                              a bare 'oans --hashfile=FILE' replays the last run\n"
"\n"
"Scan tuning:\n"
"  -b SIZE                     hashing block size, a multiple of 4K from 4K\n"
"                              to 1M (default 128K)\n"
"  -B, --batchsize=N           files per scan generation (default 1024)\n"
"  -m, --min-filesize=SIZE     skip files smaller than SIZE (default 1)\n"
"      --max-filesize=SIZE     skip files larger than SIZE (default: no limit)\n"
"      --skip-zeroes           detect and skip all-zero blocks\n"
"      --exclude=PATTERN       exclude matching paths (may be repeated)\n"
"      --dedupe-options=OPT    [no]same, [no]partial, [no]only_whole_files\n"
"\n"
"Threads (each automatic by default; -v prints the counts):\n"
"      --walk-threads=N        directory walkers\n"
"      --hash-threads=N        file readers and hashers\n"
"      --dedupe-threads=N      dedupe (FIDEDUPERANGE) workers\n"
"      --search-threads=N      partial-mode block search (default nproc, cap 8)\n"
"      --io-threads=N          shorthand: walk, hash and dedupe at N; a pool's\n"
"                              own option wins\n"
"      --cpu-threads=N         old name of --search-threads\n"
"      --priority=low|normal   low (default): nice 19 and idle I/O, like the\n"
"                              systemd unit; normal: keep the inherited one\n"
"\n"
"Reporting and maintenance (require --hashfile; each exits after running):\n"
"      --stats                 summarize the hashfile\n"
"      --history               show the run history and lifetime totals\n"
"      --json                  print hashfile metrics as JSON\n"
"  -L                          list files tracked in the hashfile\n"
"  -R <file>...                remove the named paths from the hashfile\n"
"      --prune-block-hashes    drop stored block hashes and compact the\n"
"                              hashfile (only used by --dedupe-options=partial)\n"
"\n"
"Other:\n"
"  -q, --quiet                 print only errors and a one-line summary\n"
"  -v                          verbose output\n"
"      --progress=json         stream machine-readable progress (JSONL) to stderr\n"
"      --skip-readonly-subvols, --no-skip-readonly-subvols\n"
"                              keep read-only subvolumes (snapshots) out of\n"
"                              the scan, or scan them (default)\n"
"      --no-color              disable colored output\n"
"      --debug                 print debug messages (implies -v)\n"
"      --version               print version and exit\n"
"  -h, --help                  show this help and exit\n"
"\n"
"Full reference: man 8 oans (or docs/man/oans.md in the source tree).\n");
}

void print_header(const struct options *cfg)
{
	vprintf("Using %uK blocks\n", blocksize / 1024);
	vprintf("Using %s hashing\n", cfg->do_block_hash ? "block+extent" : "extent");
#ifdef	DEBUG_BUILD
	printf("Debug build, performance may be impacted.\n");
#endif
	/*
	 * No "Scanning files..." banner: the live stage line (scanning / hashing
	 * / dedupe / done) is the single source of phase truth now, and a banner
	 * left above the worker block contradicts that unified view.
	 */
}

/*
 * The consumer's line of DUPEREMOVE_SCAN_STATS: where the single consumer's
 * time went (waiting on the walkers, the row lookup, the batched row writes
 * with their write-lock wait, the handoff to the csum queue), and the write lock split
 * between the consumer's loop and everything else (the csum workers, and the
 * main thread outside the loop). Tells a starved csum pool's cause: walkers
 * too slow, the consumer's own work, or the lock it shares with the workers.
 */
static void report_consumer_stats(const struct scan_consumer_stats *c,
				  uint64_t lock_total, uint64_t lock_contended,
				  uint64_t lock_wait_ns)
{
	const struct dbfile_lock_stats *l = &c->lock;

	eprintf("scan-stats: consumer files=%" PRIu64 " loop=%.3fs"
		" walk-wait=%.3fs (%" PRIu64 " empty) describe=%.3fs"
		" row-write=%.3fs (%" PRIu64 " rows in %" PRIu64 " batches,"
		" lock-wait=%.3fs, contended %" PRIu64 " of %" PRIu64 ")"
		" handoff=%.3fs; write-lock acquisitions=%"
		PRIu64 " contended=%" PRIu64 " lock-wait=%.3fs, others"
		" acquisitions=%" PRIu64 " contended=%" PRIu64
		" lock-wait=%.3fs\n",
		c->files, c->loop_ns / 1e9, c->walk_wait_ns / 1e9, c->empty,
		c->describe_ns / 1e9, c->row_ns / 1e9, c->rows, c->row_batches,
		c->row_lock.wait_ns / 1e9, c->row_lock.contended,
		c->row_lock.total, c->handoff_ns / 1e9, l->total,
		l->contended, l->wait_ns / 1e9, lock_total - l->total,
		lock_contended - l->contended,
		(lock_wait_ns - l->wait_ns) / 1e9);
}

/*
 * DUPEREMOVE_SCAN_STATS' lines on how long the write lock was held: every take
 * by any thread, then the scan writer's commits and checkpoints, which may hold
 * it far longer than a unit does.
 */
static void report_lock_holds(const struct scanw_stats *w)
{
	struct dbfile_lock_holds h;

	dbfile_get_lock_holds(&h);
	eprintf("scan-stats: write-lock holds=%" PRIu64 " total=%.6fs"
		" avg=%.1fus max=%.6fs (<1ms %" PRIu64 ", <10ms %" PRIu64
		", <100ms %" PRIu64 ", >=100ms %" PRIu64 ")\n",
		h.count, h.total_ns / 1e9,
		h.count ? h.total_ns / 1e3 / h.count : 0.0, h.max_ns / 1e9,
		h.hist[0], h.hist[1], h.hist[2], h.hist[3]);
	eprintf("scan-stats: scan-writer commits=%" PRIu64 " total=%.6fs"
		" max=%.6fs; checkpoints=%" PRIu64 " total=%.6fs max=%.6fs;"
		" autocheckpoints=%" PRIu64 " total=%.6fs max=%.6fs;"
		" wal-frames max=%" PRIu64 "; cache-pages written=%d"
		" spilled=%d; slow-holds=%" PRIu64 "\n",
		w->commits.count, w->commits.total_ns / 1e9,
		w->commits.max_ns / 1e9, w->checkpoints.count,
		w->checkpoints.total_ns / 1e9, w->checkpoints.max_ns / 1e9,
		w->autocheckpoints.count, w->autocheckpoints.total_ns / 1e9,
		w->autocheckpoints.max_ns / 1e9, w->wal_frames_max,
		w->cache_writes, w->cache_spills, w->slow_holds);
}

/*
 * DUPEREMOVE_SCAN_STATS' line on where the csum workers' time went, summed over
 * the workers: the phases of struct csum_phases, then the rest of their lives
 * (`other`), and that sum against the pool's size times its wall time. To the
 * microsecond: a small tree's phases are each well under a millisecond.
 */
static void report_csum_phases(const struct filescan *fs, unsigned int workers)
{
	static const char *const names[CSUM_PHASES] = {
		[CSUM_QUEUE] = "queue", [CSUM_OPEN] = "open",
		[CSUM_FIEMAP] = "fiemap", [CSUM_READ] = "read",
		[CSUM_HASH] = "hash", [CSUM_LOCK_WAIT] = "lock-wait",
		[CSUM_HOLD] = "holding",
	};
	struct csum_phases ph;
	uint64_t wall_ns, named = 0;
	GString *line = g_string_new(NULL);

	filescan_get_csum_phases(fs, &ph, &wall_ns);
	g_string_append_printf(line, "scan-stats: csum-phases workers=%u"
			       " wall=%.6fs", workers, wall_ns / 1e9);
	for (unsigned int i = 0; i < CSUM_PHASES; i++) {
		named += ph.ns[i];
		g_string_append_printf(line, " %s=%.6fs", names[i],
				       ph.ns[i] / 1e9);
	}
	/* Signed: phases that overlapped would show as a negative rest. */
	g_string_append_printf(line, " other=%.6fs; sum=%.6fs of %ux%.6fs=%.6fs\n",
			       ((double)ph.life_ns - (double)named) / 1e9,
			       ph.life_ns / 1e9, workers, wall_ns / 1e9,
			       workers * (wall_ns / 1e9));
	eprintf("%s", line->str);
	g_string_free(line, TRUE);
}

/*
 * DUPEREMOVE_SCAN_STATS' line on how the csum workers wrote their finished
 * files: how many, in how many takes of the write lock, and why each batch was
 * written (enum hash_flush).
 */
static void report_csum_batches(const struct filescan *fs)
{
	static const char *const names[HASH_FLUSHES] = {
		[HASH_FLUSH_FULL] = "full", [HASH_FLUSH_ALONE] = "alone",
		[HASH_FLUSH_WAIT] = "wait", [HASH_FLUSH_END] = "end",
	};
	struct hash_batch_stats b;
	uint64_t flushes = 0;
	GString *line = g_string_new(NULL);

	filescan_get_csum_batches(fs, &b);
	for (unsigned int i = 0; i < HASH_FLUSHES; i++)
		flushes += b.flushes[i];
	g_string_append_printf(line, "scan-stats: csum-batches files=%" PRIu64
			       " batches=%" PRIu64 " (", b.files, flushes);
	for (unsigned int i = 0; i < HASH_FLUSHES; i++)
		g_string_append_printf(line, "%s%s %" PRIu64, i ? ", " : "",
				       names[i], b.flushes[i]);
	g_string_append(line, ")\n");
	eprintf("%s", line->str);
	g_string_free(line, TRUE);
}

/*
 * Print the scan contention diagnostics gathered this run, gated on
 * DUPEREMOVE_SCAN_STATS so a benchmark run can ask for the hard numbers without
 * the timing distortion of full -v output. empty_waits/pops says how often the
 * csum workers starved for the single producer; contended/total says how often
 * a writer had to block on the WAL write lock. Starvation-dominated means the
 * serial producer is the limiter; lock-dominated means the write lock is.
 */
void report_scan_stats(const struct filescan *fs, bool on)
{
	uint64_t pops, empty_waits, lock_total, lock_contended, lock_wait_ns;
	uint64_t over_ns, hash_ns, cal_files, cal_bytes;
	unsigned int workers;

	if (!on)
		return;

	filescan_get_workq_stats(fs, &workers, &pops, &empty_waits);
	dbfile_get_lock_stats(&lock_total, &lock_contended, &lock_wait_ns);
	eprintf("scan-stats: walk walkers=%u\n", filescan_walk_threads(fs));
	{
		struct layout_copy_stats copied = filescan_layout_copied(fs);

		eprintf("scan-stats: layout-copies files=%"PRIu64" bytes-not-read=%"PRIu64"\n",
			copied.files, copied.bytes);
	}

	/* eprintf, not fprintf: this lands while the scan block is still on
	 * screen, and an unrouted line strands a row of it (#179). */
	eprintf(
		"scan-stats: csum-queue workers=%u pops=%" PRIu64
		" empty-waits=%" PRIu64
		" (%.1f%% starved); write-lock acquisitions=%" PRIu64
		" contended=%" PRIu64 " (%.1f%%); lock-wait total=%.2fs"
		" avg=%.1fus\n",
		workers, pops, empty_waits,
		pops ? 100.0 * empty_waits / pops : 0.0,
		lock_total, lock_contended,
		lock_total ? 100.0 * lock_contended / lock_total : 0.0,
		lock_wait_ns / 1e9,
		lock_contended ? lock_wait_ns / 1e3 / lock_contended : 0.0);
	report_consumer_stats(filescan_consumer_stats(fs), lock_total,
			      lock_contended, lock_wait_ns);
	report_lock_holds(filescan_writer_stats(fs));
	report_csum_phases(fs, workers);
	report_csum_batches(fs);

	/*
	 * ETA calibration: the ratio of measured per-file overhead to per-byte
	 * hash time is the ideal ETA file weight for this storage; compare it to
	 * the fixed weight actually used (see progress.c). Handy for tuning the
	 * weight on real hardware - e.g. a NAS/HDD.
	 */
	filescan_get_eta_calibration(filescan_stats(fs), &over_ns, &hash_ns,
				     &cal_files, &cal_bytes);
	if (cal_files && hash_ns) {
		double over_per_file = (double)over_ns / cal_files;
		double hash_per_byte = (double)hash_ns / cal_bytes;

		eprintf(
			"eta-calibration: overhead=%.1fus/file hash=%.2fs/GiB"
			" -> ideal weight %.0f KiB/file (using %" PRIu64 " KiB)\n",
			over_per_file / 1e3,
			hash_per_byte * (double)(1ULL << 30) / 1e9,
			over_per_file / hash_per_byte / 1024.0,
			pscan_eta_file_weight() / 1024);
	}
}

/*
 * Report the walk's skip counters (#145).
 *
 * Printed even under -q: quiet's contract is "errors and a one-line summary",
 * and an unattended run that lost a whole subtree to a permissions change is
 * exactly the error a journal must carry. The config-driven buckets are
 * verbose-only - they are the user's own --exclude and --min-filesize doing
 * their job, and 812 of them read as alarming next to the one that matters.
 *
 * Assembled into one string and printed in one call: this lands while the live
 * block is still on screen, and each print erases and redraws it (#179).
 */
void report_scan_skips(const uint64_t *skips,
		       const struct layout_copy_stats *copied)
{
	GString *out = g_string_new(NULL);
	const char *sep = "";
	unsigned int i;

	for (i = 0; i < SCAN_SKIP__COUNT; i++) {
		if (!skips[i] || !scan_skip_is_error(i))
			continue;
		if (!*sep)
			g_string_append_printf(out, "  %sSkipped%s        ",
					       col_dim, col_reset);
		g_string_append_printf(out, "%s%"PRIu64" %s", sep, skips[i],
				       scan_skip_desc(i));
		sep = ", ";
	}
	if (*sep)
		g_string_append_printf(out, " %s(rerun with -v for detail)%s\n",
				       col_dim, col_reset);

	/*
	 * Read-only subvolumes are reported outside -v, unlike the other
	 * config-driven buckets: this is the one that *shrinks the scan the user
	 * asked for*, so it says plainly how much of the tree went unlooked-at.
	 * Only reachable via --skip-readonly-subvols now that including them is
	 * the default (#182), but a scan that quietly covers less is worth a
	 * line either way.
	 */
	if (skips[SCAN_SKIP_READONLY_SUBVOL])
		g_string_append_printf(out,
			"  %sSnapshots%s      %"PRIu64" read-only subvolume%s skipped "
			"%s(--skip-readonly-subvols)%s\n",
			col_dim, col_reset, skips[SCAN_SKIP_READONLY_SUBVOL],
			skips[SCAN_SKIP_READONLY_SUBVOL] == 1 ? "" : "s",
			col_dim, col_reset);

	if (verbose) {
		sep = "";
		for (i = 0; i < SCAN_SKIP__COUNT; i++) {
			if (!skips[i] || scan_skip_is_error(i) ||
			    i == SCAN_SKIP_READONLY_SUBVOL)
				continue;
			if (!*sep)
				g_string_append_printf(out, "  %sNot scanned%s    ",
						       col_dim, col_reset);
			g_string_append_printf(out, "%s%"PRIu64" %s", sep,
					       skips[i], scan_skip_desc(i));
			sep = ", ";
		}
		if (*sep)
			g_string_append_c(out, '\n');
	}

	/*
	 * Snapshot-aware scan (#206). Worth a line outside -v for the same
	 * reason the read-only-subvolume count is: it says the run did much
	 * less work than the file count suggests, which otherwise looks like
	 * something went wrong.
	 */
	if (copied->files)
		g_string_append_printf(out,
			"  %sSame layout%s    %"PRIu64" file%s matched an "
			"already-hashed layout %s(%s not read)%s\n",
			col_dim, col_reset, copied->files,
			copied->files == 1 ? "" : "s",
			col_dim, human_size(copied->bytes), col_reset);

	if (out->len)
		log_printf(stdout, "%s", out->str);
	g_string_free(out, TRUE);
}
