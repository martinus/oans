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

#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>
#include <getopt.h>
#include <inttypes.h>
#include <time.h>
#include <sys/stat.h>

#include <glib.h>

#include "list.h"
#include "test_hooks.h"
#include "csum.h"
#include "filerec.h"
#include "hash-tree.h"
#include "results-tree.h"
#include "dedupe.h"
#include "util.h"
#include "term.h"
#include "btrfs-util.h"
#include "dbfile.h"
#include "memstats.h"
#include "debug.h"
#include "progress.h"
#include "file_scan.h"
#include "interrupt.h"
#include "find_dupes.h"
#include "run_dedupe.h"
#include "storage.h"

#include "opt.h"


static int stdin_filelist = 0;
static unsigned int list_only_opt = 0;
static unsigned int rm_only_opt = 0;
static unsigned int stats_only_opt = 0;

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
static unsigned int prune_blocks_opt = 0;
static unsigned int history_only_opt = 0;
static unsigned int json_only_opt = 0;
static int opt_no_color = 0;

/* User-supplied --exclude patterns, captured for the self-describing hashfile
 * (the auto-added hashfile sidecar patterns are re-derived each run, not here). */
static char **user_excludes;
static int n_user_excludes;
static struct dbfile_config dbfile_cfg;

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

/*
 * Print a human-readable report about a hashfile (folds in the old hashstats
 * tool): identity, contents, how much whole-file duplication it records, and
 * how long the load and the duplicate-analysis queries took on this hashfile.
 */
/*
 * Render a stored scan config's options as the CLI string a replay would use
 * ("-r -d --min-filesize=... --dedupe-options=..."), or "(defaults)" if none.
 * Kept next to the other scan-config policy so the flag spellings stay in one
 * place. Caller frees the result.
 */
static char *scan_config_options_str(const struct scan_config *sc)
{
	GString *s = g_string_new(NULL);
	const char *dtok[3];
	int nd = 0, j;

	if (sc->recurse)
		g_string_append(s, "-r ");
	if (sc->run_dedupe)
		g_string_append(s, "-d ");
	if (sc->skip_zeroes)
		g_string_append(s, "--skip-zeroes ");
	if (sc->skip_readonly_subvols)
		g_string_append(s, "--skip-readonly-subvols ");
	if (sc->min_filesize > 1)
		g_string_append_printf(s, "--min-filesize=%"PRIu64" ", sc->min_filesize);
	if (sc->max_filesize)
		g_string_append_printf(s, "--max-filesize=%"PRIu64" ", sc->max_filesize);

	if (sc->only_whole_files)
		dtok[nd++] = "only_whole_files";
	if (sc->do_block_hash)
		dtok[nd++] = "partial";
	if (!sc->dedupe_same_file)
		dtok[nd++] = "nosame";
	if (nd) {
		g_string_append(s, "--dedupe-options=");
		for (j = 0; j < nd; j++)
			g_string_append_printf(s, "%s%s", j ? "," : "", dtok[j]);
	}

	if (s->len && s->str[s->len - 1] == ' ')
		g_string_truncate(s, s->len - 1);
	if (!s->len)
		g_string_append(s, "(defaults)");
	return g_string_free(s, FALSE);		/* hand the buffer to the caller */
}

struct dup_group { uint64_t size, count, waste; char *path; };

/*
 * One pass over the files table grouped by (digest, size): the whole-file
 * duplicate totals - groups, files in them, and reclaimable logical bytes.
 * When top != NULL it also fills the top `top_cap` groups by reclaimable bytes
 * (example path = the group's shortest filename: min() over a fixed-width
 * length prefix, substr() strips it) and sets *ntop. Callers wanting only the
 * totals pass top = NULL. Shared by --stats and --json.
 *
 * A group is what the dedupe would load (FILEDUP_MEMBER in dbfile.c): inlined
 * files are never deduped, so they are filtered out before grouping.
 */
_Static_assert(FILE_INLINED == 1, "the summary SQL spells FILE_INLINED as 1");
static void compute_dup_summary(sqlite3 *sq, uint64_t *groups, uint64_t *dupfiles,
				uint64_t *reclaim, struct dup_group *top,
				int top_cap, int *ntop)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *s = NULL;
	/* The example-path column and ordering are only needed for the top-N. */
	const char *sql = top ?
		"select size, count(*) c, (count(*)-1)*size w, "
		"substr(min(printf('%010d', length(filename)) || filename), 11) "
		"from files where digest is not null and not (flags & 1) "
		"group by digest, size having c > 1 order by w desc, size desc" :
		"select size, count(*) c, (count(*)-1)*size w from files "
		"where digest is not null and not (flags & 1) "
		"group by digest, size having c > 1";

	*groups = *dupfiles = *reclaim = 0;
	if (ntop)
		*ntop = 0;
	if (sqlite3_prepare_v2(sq, sql, -1, &s, NULL) != SQLITE_OK)
		return;
	while (sqlite3_step(s) == SQLITE_ROW) {
		uint64_t c = sqlite3_column_int64(s, 1);
		uint64_t w = sqlite3_column_int64(s, 2);

		(*groups)++;
		*dupfiles += c;
		*reclaim += w;
		if (top && *ntop < top_cap) {
			const char *fn = (const char *)sqlite3_column_text(s, 3);

			top[*ntop].size = sqlite3_column_int64(s, 0);
			top[*ntop].count = c;
			top[*ntop].waste = w;
			top[*ntop].path = fn ? strdup(fn) : NULL;
			(*ntop)++;
		}
	}
}

/* Format a unix timestamp as local time with strftime(3). */
static void fmt_localtime(int64_t ts, const char *fmt, char *buf, size_t n)
{
	time_t t = (time_t)ts;
	struct tm tm;

	localtime_r(&t, &tm);
	strftime(buf, n, fmt, &tm);
}

static int print_hashfile_stats(char *filename)
{
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = NULL;
	struct dbfile_config cfg;
	struct dbfile_stats st = {0};
	struct stat sb;
	struct dup_group top[10];
	char uuid_str[37] = "";
	char htype[9] = "", b1[16], b2[16];
	int k, ntop = 0, i;
	uint64_t files = 0, hashed = 0, unhashed, logical = 0, app_id, largest = 0, median;
	uint64_t groups = 0, dupfiles = 0, reclaim = 0;
	uint64_t page_size, page_count, freelist;
	double t0, t_load, t_analysis;
	sqlite3 *sq;

	db = dbfile_open_handle_ro(filename);
	if (!db) {
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: Could not open \"%s\"\n", filename);
		return -1;
	}
	sq = db->db;
	if (dbfile_get_config(sq, &cfg))
		return -1;

	/*
	 * Print each section as its data becomes ready, so on a large hashfile
	 * the identity shows instantly instead of after the whole (seconds-long)
	 * analysis. --- identity: config + a few pragmas, effectively free. ---
	 */
	uuid_unparse(cfg.fs_uuid, uuid_str);
	memcpy(htype, cfg.hash_type, 8);
	for (k = 7; k >= 0 && (htype[k] == ' ' || htype[k] == '\0'); k--)
		htype[k] = '\0';
	app_id = dbfile_query_u64(sq, "PRAGMA application_id");
	page_size = dbfile_query_u64(sq, "PRAGMA page_size");
	page_count = dbfile_query_u64(sq, "PRAGMA page_count");
	freelist = dbfile_query_u64(sq, "PRAGMA freelist_count");

	/* escape-ok: oans's own --hashfile argument. */
	printf("%s%soans hashfile%s  %s", col_bold, col_blue, col_reset, filename);
	/* longpath-ok: the hashfile, named by the user, never scanned. */
	if (stat(filename, &sb) == 0)
		printf("  %s(%s on disk)%s", col_dim, human_size(sb.st_size), col_reset);
	printf("\n");
	printf("  %sformat%s          %d.%d%s\n", col_dim, col_reset, cfg.major,
	       cfg.minor, app_id == OANS_APP_ID ? "  (oans)" : "");
	printf("  %shashing%s         %s, %s blocks\n", col_dim, col_reset,
	       htype, human_size(cfg.blocksize));
	printf("  %sfilesystem%s      %s\n", col_dim, col_reset, uuid_str);
	if (page_count > 0)
		printf("  %sfree space%s      %s   %s(%.1f%% of the file, reclaimed by a VACUUM)%s\n",
		       col_dim, col_reset, human_size(freelist * page_size),
		       col_dim, 100.0 * freelist / page_count, col_reset);
	fflush(stdout);

	/* --- stored scan config (self-describing hashfile), if any --- */
	{
		struct scan_config sc;
		int have = dbfile_load_scan_config(db, &sc);

		/* The load printed why; a report must not read it as "none". */
		if (have < 0)
			return -1;
		if (have > 0) {
			char *opts = scan_config_options_str(&sc);

			/* escape-ok: the hashfile is oans's own --hashfile
			 * argument, not a name found in a scanned tree. */
			printf("\n%s%sstored scan%s   %s(replayed by: oans --hashfile=%s)%s\n",
			       col_bold, col_blue, col_reset, col_dim, filename, col_reset);
			printf("  %soptions%s         %s\n", col_dim, col_reset, opts);
			free(opts);
			for (i = 0; i < sc.nroots; i++) {
				declare_display_path(disp, sc.roots[i]);

				printf("  %s%s%s %s\n", col_dim,
				       i == 0 ? "paths      " : "           ",
				       col_reset, disp);
			}
			for (i = 0; i < sc.nexcludes; i++) {
				declare_display_path(disp, sc.excludes[i]);

				printf("  %s%s%s %s\n", col_dim,
				       i == 0 ? "excludes   " : "           ",
				       col_reset, disp);
			}
			fflush(stdout);
			scan_config_free(&sc);
		}
	}

	/*
	 * files: one scan reads every size into an array, from which we get
	 * count/hashed/logical/largest and (after a fast C sort) the median. An
	 * in-memory qsort beats a second SQLite "order by size" over millions of
	 * rows, which is otherwise the most expensive query in the report.
	 */
	t0 = g_get_monotonic_time() / 1e6;
	dbfile_get_stats(db, &st);
	median = 0;
	files = st.num_files;
	{
		uint64_t *sizes = files ? malloc(files * sizeof(*sizes)) : NULL;
		_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *s = NULL;
		size_t n = 0;

		if (sizes && sqlite3_prepare_v2(sq,
			"select size, digest is not null from files",
			-1, &s, NULL) == SQLITE_OK) {
			while (n < files && sqlite3_step(s) == SQLITE_ROW) {
				uint64_t sz = sqlite3_column_int64(s, 0);

				sizes[n++] = sz;
				logical += sz;
				if (sz > largest)
					largest = sz;
				if (sqlite3_column_int(s, 1))
					hashed++;
			}
			qsort(sizes, n, sizeof(*sizes), cmp_u64);
			median = n ? sizes[n / 2] : 0;
		} else {
			/* OOM: fall back to per-figure queries (median sorts in SQL). */
			hashed  = dbfile_query_u64(sq, "select count(*) from files where digest is not null");
			logical = dbfile_query_u64(sq, "select ifnull(sum(size),0) from files");
			largest = dbfile_query_u64(sq, "select ifnull(max(size),0) from files");
			median  = dbfile_query_u64(sq, "select size from files order by size "
				"limit 1 offset (select (count(*)-1)/2 from files)");
		}
		free(sizes);
	}
	unhashed = files - hashed;
	t_load = g_get_monotonic_time() / 1e6 - t0;

	printf("\n%s%sfiles%s\n", col_bold, col_blue, col_reset);
	printf("  %stracked%s         %"PRIu64"\n", col_dim, col_reset, files);
	printf("  %shashed%s          %"PRIu64"\n", col_dim, col_reset, hashed);
	if (unhashed)
		printf("  %sunread%s          %"PRIu64"   %s(no file digest: unique size, or hashing not finished)%s\n",
		       col_dim, col_reset, unhashed, col_dim, col_reset);
	printf("  %sextent hashes%s   %"PRIu64"\n", col_dim, col_reset, st.num_e_hashes);
	printf("  %sblock hashes%s    %"PRIu64, col_dim, col_reset, st.num_b_hashes);
	/*
	 * Block hashes only serve --dedupe-options=partial. If the stored scan
	 * config no longer uses it they are dead weight that no future run will
	 * read, and nothing reclaims them: they are dropped per file only when a
	 * file is re-hashed, which on a stable tree never happens (#160). Say so
	 * here, where the user is already looking at what the hashfile costs.
	 */
	if (st.num_b_hashes) {
		struct scan_config sc = {0};
		int have = dbfile_load_scan_config(db, &sc);

		/* >0 means a config was loaded, 0 that none is stored. */
		if (have < 0)
			return -1;
		if (have > 0 && !sc.do_block_hash)
			printf("   %s(unused by the stored config; "
			       "--prune-block-hashes reclaims them)%s",
			       col_yellow, col_reset);
		scan_config_free(&sc);
	}
	printf("\n");
	printf("  %slogical data%s    %s\n", col_dim, col_reset, human_size(logical));
	printf("  %sfile sizes%s      avg %s", col_dim, col_reset,
	       human_size(files ? logical / files : 0));
	printf(" %s·%s median %s", col_dim, col_reset, human_size(median));
	printf(" %s·%s largest %s\n", col_dim, col_reset, human_size(largest));
	fflush(stdout);

	/* --- whole-file duplicates: ONE group-by feeds every figure below --- */
	t0 = g_get_monotonic_time() / 1e6;
	compute_dup_summary(sq, &groups, &dupfiles, &reclaim, top, 10, &ntop);
	t_analysis = g_get_monotonic_time() / 1e6 - t0;

	printf("\n%s%swhole-file duplicates%s\n", col_bold, col_blue, col_reset);
	printf("  %sgroups%s          %"PRIu64"\n", col_dim, col_reset, groups);
	printf("  %sfiles in groups%s %"PRIu64"\n", col_dim, col_reset, dupfiles);
	printf("  %sduplicated%s      %s%s%s   %s(%.1f%% of tracked data; logical - already"
	       " freed if deduped, see --history)%s\n",
	       col_dim, col_reset, col_green, human_size(reclaim), col_reset,
	       col_dim, logical ? 100.0 * reclaim / logical : 0.0, col_reset);
	if (ntop)
		printf("  %stop groups%s      %ssize x copies · duplicated · example%s\n",
		       col_dim, col_reset, col_dim, col_reset);
	for (i = 0; i < ntop; i++) {
		char szb[48], wb[32];

		snprintf(szb, sizeof(szb), "%s x %"PRIu64, human_size(top[i].size),
			 top[i].count);
		snprintf(wb, sizeof(wb), "%s", human_size(top[i].waste));
		const char *raw = top[i].path ? top[i].path : "";
		declare_display_path(example, raw);

		printf("    %-18s %s%10s%s  %s\n", szb, col_dim, wb, col_reset,
		       example);
		free(top[i].path);
	}
	fflush(stdout);

	printf("\n%s%stiming%s\n", col_bold, col_blue, col_reset);
	printf("  %sload%s            %s\n", col_dim, col_reset,
	       fmt_dur(b1, sizeof(b1), t_load));
	printf("  %sdup analysis%s    %s   %s(the group-by over %"PRIu64" files)%s\n",
	       col_dim, col_reset, fmt_dur(b2, sizeof(b2), t_analysis),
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

static int print_hashfile_history(char *filename)
{
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = NULL;
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	struct run_summary sum;
	char since[32];

	db = dbfile_open_handle_ro(filename);
	if (!db) {
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: Could not open \"%s\"\n", filename);
		return -1;
	}
	if (dbfile_get_run_summary(db, &sum))
		return -1;

	/* escape-ok: oans's own --hashfile argument. */
	printf("%s%soans history%s  %s\n", col_bold, col_blue, col_reset, filename);
	if (sum.runs == 0) {
		printf("  %sno runs recorded yet%s\n", col_dim, col_reset);
		return 0;
	}

	fmt_localtime(sum.first_ts, "%Y-%m-%d", since, sizeof(since));
	printf("  %ssince%s        %s  %s(%"PRIu64" run%s)%s\n", col_dim, col_reset,
	       since, col_dim, sum.runs, sum.runs == 1 ? "" : "s", col_reset);
	printf("  %sreclaimed%s    %s%s%s total\n", col_dim, col_reset, col_green,
	       human_size(sum.total_reclaimed), col_reset);
	printf("  %sfiles hashed%s %"PRIu64" %s(cumulative)%s\n", col_dim, col_reset,
	       sum.total_files, col_dim, col_reset);

	printf("\n  %srecent%s   %sdate · reclaimed · elapsed · files · mode%s\n",
	       col_dim, col_reset, col_dim, col_reset);
	if (sqlite3_prepare_v2(db->db,
		"select ts, reclaimed, duration_ms, files_scanned, deduped, "
		"skip_permission + skip_unreadable + skip_path_too_long "
		"+ skip_unsupported_fs "
		"from run_history order by rowid desc limit 20", -1, &stmt, NULL) == SQLITE_OK) {
		while (sqlite3_step(stmt) == SQLITE_ROW) {
			char when[32];
			int64_t skipped = sqlite3_column_int64(stmt, 5);

			fmt_localtime(sqlite3_column_int64(stmt, 0), "%Y-%m-%d %H:%M",
				      when, sizeof(when));
			printf("    %s  %10s  %7.1fs  %9"PRIu64"  %s", when,
			       human_size(sqlite3_column_int64(stmt, 1)),
			       sqlite3_column_int64(stmt, 2) / 1000.0,
			       (uint64_t)sqlite3_column_int64(stmt, 3),
			       sqlite3_column_int(stmt, 4) ? "dedupe" : "scan");
			/*
			 * A degraded run must be visible in the timeline, not
			 * only in --json: "0 B reclaimed" looks identical to a
			 * healthy run on a clean tree (#145).
			 */
			if (skipped)
				printf("  %s(%"PRId64" skipped)%s",
				       col_yellow, skipped, col_reset);
			printf("\n");
		}
	}
	return 0;
}

static int print_metrics_json(char *filename)
{
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = NULL;
	struct dbfile_config cfg;
	struct dbfile_stats st = {0};
	struct run_summary sum;
	struct scan_config sc = {0};
	uint64_t logical, hashed, groups, dupfiles, reclaimable;
	int have_sc;
	sqlite3 *sq;

	db = dbfile_open_handle_ro(filename);
	if (!db) {
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: Could not open \"%s\"\n", filename);
		return -1;
	}
	sq = db->db;
	if (dbfile_get_config(sq, &cfg) || dbfile_get_run_summary(db, &sum))
		return -1;
	/* Before the first byte of output, so a failure leaves no half object. */
	have_sc = dbfile_load_scan_config(db, &sc);
	if (have_sc < 0)
		return -1;
	dbfile_get_stats(db, &st);

	logical = dbfile_query_u64(sq, "select ifnull(sum(size),0) from files");
	hashed = dbfile_query_u64(sq, "select count(*) from files where digest is not null");
	compute_dup_summary(sq, &groups, &dupfiles, &reclaimable, NULL, 0, NULL);

	printf("{\n  \"hashfile\": ");
	print_json_str(filename);
	printf(",\n");
	printf("  \"format\": \"%d.%d\",\n", cfg.major, cfg.minor);
	printf("  \"block_size\": %u,\n", cfg.blocksize);
	printf("  \"files_tracked\": %"PRIu64",\n", st.num_files);
	printf("  \"files_hashed\": %"PRIu64",\n", hashed);
	printf("  \"extent_hashes\": %"PRIu64",\n", st.num_e_hashes);
	printf("  \"block_hashes\": %"PRIu64",\n", st.num_b_hashes);
	printf("  \"logical_bytes\": %"PRIu64",\n", logical);
	printf("  \"dup_groups\": %"PRIu64",\n", groups);
	printf("  \"dup_files\": %"PRIu64",\n", dupfiles);
	/* Logical upper bound; real disk freed is smaller on compressed fs. */
	printf("  \"reclaimable_logical_bytes\": %"PRIu64",\n", reclaimable);
	printf("  \"runs\": %"PRIu64",\n", sum.runs);
	printf("  \"reclaimed_total_bytes\": %"PRIu64",\n", sum.total_reclaimed);
	/*
	 * Split so a dashboard can alarm on the latest run rather than on a
	 * lifetime total, which only ever grows and so cannot distinguish "last
	 * night lost a subtree" from "one run did, months ago" (#145).
	 */
	printf("  \"scan_skipped_last_run\": {\n");
	printf("    \"permission\": %"PRIu64",\n", sum.last_skip_permission);
	printf("    \"unreadable\": %"PRIu64",\n", sum.last_skip_unreadable);
	printf("    \"path_too_long\": %"PRIu64",\n", sum.last_skip_path_too_long);
	printf("    \"unsupported_fs\": %"PRIu64"\n", sum.last_skip_unsupported_fs);
	printf("  },\n");
	printf("  \"scan_skipped_errors_total\": %"PRIu64",\n", sum.total_skip_errors);
	/*
	 * Whether the stored config deduplicates at all. A job seeded without -d
	 * reports 0 reclaimed forever, which is also what a healthy job on a
	 * clean tree reports - this is what tells them apart (#149). null, not
	 * absent, when no run has stored a configuration: a consumer can test
	 * the key without guarding for it.
	 */
	printf("  \"scan_configured_dedupe\": %s,\n",
	       have_sc == 0 ? "null" : sc.run_dedupe ? "true" : "false");
	scan_config_free(&sc);
	/*
	 * Deliberately outside the error object: a skipped snapshot is a saving,
	 * not a fault, but it does mean the run covered less than the tree (#156).
	 */
	printf("  \"readonly_subvols_skipped_last_run\": %"PRIu64",\n",
	       sum.last_readonly_subvols);
	printf("  \"last_run_ts\": %"PRId64"\n", sum.last_ts);
	printf("}\n");
	return 0;
}

/*
 * Opening a hashfile creates it, so a mode that only makes sense on an
 * existing one checks first: a typo in the path used to leave an empty
 * hashfile behind (#284). Prints why and answers false when it is missing.
 */
static bool hashfile_exists(const char *what)
{
	/* longpath-ok: the hashfile itself. */
	if (access(options.hashfile, F_OK) == 0)
		return true;
	/* escape-ok: oans's own --hashfile argument. */
	eprintf("Error: %s, and there is no hashfile %s: %s\n", what,
		options.hashfile, strerror(errno));
	return false;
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
static int prune_block_hashes(char *filename)
{
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = NULL;
	struct stat sb;
	uint64_t before_bytes = 0, after_bytes = 0;
	int64_t dropped;

	if (!hashfile_exists("nothing to prune"))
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

static int list_db_files(char *filename)
{
	int ret;

	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = dbfile_open_handle_ro(filename);
	if (!db) {
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: Could not open \"%s\"\n", filename);
		return -1;
	}

	ret = dbfile_iter_files(db, &print_file);
	return ret;
}

/*
 * Run cb on every line read from stdin, with the trailing newline stripped.
 * A nonzero cb return stops the loop and is passed through.
 *
 * No length limit here: whether a path is too long is the consumer's business.
 * -R only DELETEs a row by name, which has no length bound, so bounding it here
 * meant a path the scan could store was one -R could never remove -- and
 * `oans -L | oans -R -` silently dropped exactly the deep files #117 added.
 * scan_file() applies its own limit, since it needs a realpath() buffer.
 */
static int for_each_stdin_line(int (*cb)(char *line, void *arg), void *arg)
{
	_cleanup_(freep) char *line = NULL;
	size_t buflen = 0;
	ssize_t len;
	int ret = 0;

	while (!ret && (len = getline(&line, &buflen, stdin)) != -1) {
		if (len > 0 && line[len - 1] == '\n')
			line[--len] = '\0';

		ret = cb(line, arg);
	}
	return ret;
}

/*
 * Remove one path from the hashfile, spelled the way the walk stores it:
 * absolute, with symlinks resolved. Answers 0 when a row went, 1 when the
 * hashfile had none (#282: a relative path used to say "Removed" and remove
 * nothing), and -1 on a database error.
 */
static int rm_one(struct dbhandle *db, const char *name)
{
	_cleanup_(freep) char *abs = absolute_path(name);
	declare_display_path(disp, abs);

	if (dbfile_remove_file(db, abs))
		return -1;
	if (sqlite3_changes(db->db) == 0) {
		eprintf("\"%s\" is not in the hashfile\n", disp);
		return 1;
	}
	vprintf("Removed \"%s\" from hashfile.\n", disp);
	return 0;
}

static int rm_status;

static int rm_one_path(char *path, void *db)
{
	int ret = rm_one(db, path);

	if (ret && !rm_status)
		rm_status = ret < 0 ? -1 : 1;
	return 0;
}

static int rm_db_files(int numfiles, char **files)
{
	int i, ret = 0;
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = NULL;

	if (!hashfile_exists("nothing to remove"))
		return -1;
	db = dbfile_open_handle(options.hashfile);
	if (!db) {
		eprintf("Error: Could not open \"%s\"\n", options.hashfile);
		return -1;
	}

	for (i = 0; i < numfiles; i++) {
		if (strcmp(files[i], "-") == 0)
			for_each_stdin_line(rm_one_path, db);
		else
			rm_one_path(files[i], db);
	}
	ret = rm_status;
	return ret;
}

static void print_version(void)
{
	char *s = NULL;
#ifdef	DEBUG_BUILD
	s = " (debug build)";
#endif
	/* The integration suite reads this to skip what needs a hook (#295). */
	printf("oans %s%s%s\n", VERSTRING, s ? s : "",
	       OANS_TEST_HOOKS ? "" : " (without test hooks)");
}

/* adapted from ocfs2-tools */
static int parse_dedupe_opts(const char *raw_opts)
{
	_cleanup_(freep) char *opts;
	char *token, *next, *p, *arg;
	int print_usage = false;
	int invert, ret = 0;

	opts = strdup(raw_opts);

	for (token = opts; token && *token; token = next) {
		p = strchr(token, ',');
		next = NULL;
		invert = 0;

		if (p) {
			*p = '\0';
			next = p + 1;
		}

		arg = strstr(token, "no");
		if (arg == token) {
			invert = 1;
			token += strlen("no");
		}

		if (strcmp(token, "same") == 0) {
			options.dedupe_same_file = !invert;
		} else if (strcmp(token, "partial") == 0) {
			options.do_block_hash = !invert;
		} else if (strcmp(token, "only_whole_files") == 0) {
			options.only_whole_files = !invert;
		} else {
			print_usage = true;
			break;
		}
	}

	if (print_usage) {
		eprintf("Bad dedupe options specified. Valid dedupe "
			"options are:\n"
			"\t[no]same\n"
			"\t[no]only_whole_files\n"
			"\t[no]partial\n");
		ret = EINVAL;
	}

	return ret;
}

enum {
	DEBUG_OPTION = CHAR_MAX + 1,
	HELP_OPTION,
	VERSION_OPTION,
	HASHFILE_OPTION,
	IO_THREADS_OPTION,
	CPU_THREADS_OPTION,
	SKIP_ZEROES_OPTION,
	SKIP_RO_SUBVOLS_OPTION,
	NO_SKIP_RO_SUBVOLS_OPTION,
	DEDUPE_OPTS_OPTION,
	QUIET_OPTION,
	EXCLUDE_OPTION,
	BATCH_SIZE_OPTION,
	NO_COLOR_OPTION,
	MIN_FILESIZE_OPTION,
	MAX_FILESIZE_OPTION,
	STATS_OPTION,
	PRUNE_BLOCKS_OPTION,
	HISTORY_OPTION,
	JSON_OPTION,
	PROGRESS_OPTION,
};

static int add_one_stdin_file(char *path, void *db)
{
	if (scan_file(path, db)) {
		declare_display_path(disp, path);

		eprintf("Error: cannot add %s into the lookup list\n",
			disp);
		return 1;
	}
	return 0;
}

static int add_files_from_stdin(struct dbhandle *db)
{
	return for_each_stdin_line(add_one_stdin_file, db);
}

static int scan_files_from_cmdline(int numfiles, char **files, struct dbhandle *db)
{
	int i;

	for (i = 0; i < numfiles; i++) {
		char *name = files[i];

		if (scan_file(name, db)) {
			/* escape-ok: a command-line argument, typed by whoever runs oans. */
			eprintf("Error: cannot scan %s\n", name);
			return 1;
		}
	}

	return 0;
}

/* One-line synopsis, printed on a usage error (e.g. run with no arguments). */
static void usage(void)
{
	eprintf("Usage: oans [options] <file|dir>...\n"
		"Try 'oans --help' for more information.\n");
}

/*
 * Full help text, printed for -h/--help. Self-contained (the man page is not
 * consulted, so this works from an uninstalled build); points at 'man 8 oans'
 * for the complete reference.
 */
static void help(void)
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
"Threads:\n"
"      --io-threads=N          threads for the I/O-bound stages (auto by default)\n"
"      --cpu-threads=N         threads for duplicate-finding (default nproc, cap 8)\n"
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
"      --skip-readonly-subvols\n"
"                              keep read-only subvolumes (snapshots) out of\n"
"                              the scan; off by default\n"
"      --no-color              disable colored output\n"
"      --debug                 print debug messages (implies -v)\n"
"      --version               print version and exit\n"
"  -h, --help                  show this help and exit\n"
"\n"
"Full reference: man 8 oans (or docs/man/oans.md in the source tree).\n");
	exit(0);
}

/*
 * Ok this is doing more than just parsing options.
 */
/*
 * A whole number in [1, max] for option `opt`, or an error (#284). strtoul()
 * alone took `8x` as 8 and `-1` as 4294967295 threads, which then tripped an
 * abort_on() in the scan.
 */
static int parse_count(const char *opt, const char *arg, unsigned long max,
		       unsigned int *out)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(arg, &end, 10);
	if (!isdigit((unsigned char)arg[0]) || *end || errno || v < 1 ||
	    v > max) {
		eprintf("Error: %s takes a whole number from 1 to %lu, "
			"\"%s\" found\n", opt, max, arg);
		return -1;
	}
	*out = (unsigned int)v;
	return 0;
}

/* A size option into *out, or an error when it is not in [1, max]. */
static int parse_size_opt(const char *opt, const char *arg, uint64_t max,
			  uint64_t *out)
{
	if (parse_size(arg, out))
		return -1;
	if (*out < 1 || *out > max) {
		eprintf("Error: %s must be from 1 to %" PRIu64 ", \"%s\" "
			"found\n", opt, max, arg);
		return -1;
	}
	return 0;
}

#define MAX_THREADS	1024

static int parse_options(int argc, char **argv, int *filelist_idx)
{
	int c, numfiles;

	static struct option long_ops[] = {
		{ "debug", 0, NULL, DEBUG_OPTION },
		{ "help", 0, NULL, HELP_OPTION },
		{ "version", 0, NULL, VERSION_OPTION },
		{ "hashfile", 1, NULL, HASHFILE_OPTION },
		{ "io-threads", 1, NULL, IO_THREADS_OPTION },
		{ "cpu-threads", 1, NULL, CPU_THREADS_OPTION },
		{ "skip-zeroes", 0, NULL, SKIP_ZEROES_OPTION },
		{ "skip-readonly-subvols", 0, NULL, SKIP_RO_SUBVOLS_OPTION },
		{ "no-skip-readonly-subvols", 0, NULL, NO_SKIP_RO_SUBVOLS_OPTION },
		{ "dedupe-options", 1, NULL, DEDUPE_OPTS_OPTION },
		{ "quiet", 0, NULL, QUIET_OPTION },
		{ "exclude", 1, NULL, EXCLUDE_OPTION },
		{ "batchsize", 1, NULL, BATCH_SIZE_OPTION },
		{ "no-color", 0, NULL, NO_COLOR_OPTION },
		{ "min-filesize", 1, NULL, MIN_FILESIZE_OPTION },
		{ "max-filesize", 1, NULL, MAX_FILESIZE_OPTION },
		{ "stats", 0, NULL, STATS_OPTION },
		{ "prune-block-hashes", 0, NULL, PRUNE_BLOCKS_OPTION },
		{ "history", 0, NULL, HISTORY_OPTION },
		{ "json", 0, NULL, JSON_OPTION },
		{ "progress", 1, NULL, PROGRESS_OPTION },
		{ NULL, 0, NULL, 0}
	};

	if (argc < 2) {
		usage();
		exit(1);
	}

	while ((c = getopt_long(argc, argv, "b:vdrhLRqB:m:", long_ops, NULL))
	       != -1) {
		switch (c) {
		case 'b': {
			uint64_t bs;

			/* Checked before narrowing: 2^32 + 4K used to pass as
			 * 4K (#284). */
			if (parse_size(optarg, &bs))
				return EINVAL;
			/* A multiple of 4K, the smallest filesystem block: a
			 * block that ends inside one can never be shared whole
			 * (5000 used to be accepted). A power of two is not
			 * needed; fill_buffer() keeps the block grid. */
			if (bs < MIN_BLOCKSIZE || bs > MAX_BLOCKSIZE ||
			    bs % MIN_BLOCKSIZE) {
				eprintf("Error: Blocksize must be a multiple of "
					"%uK from %uK to %uM, %s found\n",
					MIN_BLOCKSIZE / 1024, MIN_BLOCKSIZE / 1024,
					MAX_BLOCKSIZE / (1024 * 1024), optarg);
				return EINVAL;
			}
			blocksize = (unsigned int)bs;
			break;
		}
		case 'd':
			options.run_dedupe = 1;
			break;
		case 'r':
			options.recurse_dirs = true;
			break;
		case VERSION_OPTION:
			print_version();
			exit(0);
		case DEBUG_OPTION:
			debug = 1;
			verbose = 1;
			break;
		case 'v':
			verbose = 1;
			break;
		case 'h':
			help(); /* Never returns */
			break;
		case HASHFILE_OPTION:
			options.hashfile = strdup(optarg);
			break;
		case IO_THREADS_OPTION:
			if (parse_count("--io-threads", optarg, MAX_THREADS,
					&options.io_threads))
				return EINVAL;
			break;
		case CPU_THREADS_OPTION:
			if (parse_count("--cpu-threads", optarg, MAX_THREADS,
					&options.cpu_threads))
				return EINVAL;
			break;
		case SKIP_ZEROES_OPTION:
			options.skip_zeroes = true;
			break;
		case SKIP_RO_SUBVOLS_OPTION:
			options.skip_readonly_subvols = true;
			break;
		case NO_SKIP_RO_SUBVOLS_OPTION:
			options.skip_readonly_subvols = false;
			break;
		case DEDUPE_OPTS_OPTION:
			if (parse_dedupe_opts(optarg))
				return EINVAL;
			break;
		case 'L':
			list_only_opt = 1;
			break;
		case 'R':
			rm_only_opt = 1;
			break;
		case PRUNE_BLOCKS_OPTION:
			prune_blocks_opt = 1;
			break;
		case STATS_OPTION:
			stats_only_opt = 1;
			break;
		case HISTORY_OPTION:
			history_only_opt = 1;
			break;
		case JSON_OPTION:
			json_only_opt = 1;
			break;
		case PROGRESS_OPTION:
			if (strcmp(optarg, "json") != 0) {
				eprintf("Error: --progress only supports 'json', "
					"'%s' found\n", optarg);
				return EINVAL;
			}
			options.progress_json = true;
			break;
		case QUIET_OPTION:
		case 'q':
			quiet = 1;
			break;
		case NO_COLOR_OPTION:
			opt_no_color = 1;
			break;
		case MIN_FILESIZE_OPTION:
		case 'm':
			if (parse_size_opt("--min-filesize", optarg, UINT64_MAX,
					   &options.min_filesize))
				return EINVAL;
			break;
		case MAX_FILESIZE_OPTION:
			if (parse_size_opt("--max-filesize", optarg, UINT64_MAX,
					   &options.max_filesize))
				return EINVAL;
			break;
		case EXCLUDE_OPTION:
			/*
			 * A rejected pattern is a typo in the command line, and
			 * carrying on would scan a wider tree than asked for -
			 * silently, since the run would still exit 0.
			 * add_exclude_pattern() has already said what is wrong.
			 */
			if (add_exclude_pattern(optarg))
				return EINVAL;
			user_excludes = realloc(user_excludes,
				(n_user_excludes + 1) * sizeof(*user_excludes));
			abort_on(!user_excludes);
			user_excludes[n_user_excludes++] = strdup(optarg);
			break;
		case BATCH_SIZE_OPTION:
		case 'B': {
			uint64_t n;

			/* 0, or anything that narrowed to 0 like 4G, divided by
			 * zero after the scan (#284). */
			if (parse_size_opt("-B", optarg, 1ULL << 31, &n))
				return EINVAL;
			options.batch_size = (unsigned int)n;
			break;
		}
		case HELP_OPTION:
			help();
			break;
		case '?':
		default:
			/* getopt named the bad option; say where to look. */
			usage();
			return 1;
		}
	}

	numfiles = argc - optind;

	if (options.only_whole_files && options.do_block_hash) {
		eprintf("Error: using both only_whole_files and partial "
			"options have no meaning\n");
		return 1;
	}

	/*
	 * Always add the hashfile and its wal etc to the exclude list
	 * A wildcard would be easier but may exclude extra files silently,
	 * this would be confusing for the user.
	 */
	if (options.hashfile != NULL) {
		_cleanup_(freep) char *abs = absolute_path(options.hashfile);
		char tmp[PATH_MAX + 10] = {0,};

		add_exclude_path(abs);
		snprintf(tmp, PATH_MAX + 9, "%s-wal", abs);
		add_exclude_path(tmp);
		snprintf(tmp, PATH_MAX + 9, "%s-shm", abs);
		add_exclude_path(tmp);
	}

	*filelist_idx = optind;
	if (numfiles == 1 && strcmp(argv[optind], "-") == 0)
		stdin_filelist = 1;

	if (options.max_filesize && options.max_filesize < options.min_filesize) {
		eprintf("Error: --max-filesize (%"PRIu64") is below "
			"--min-filesize (%"PRIu64"); no file could be "
			"scanned.\n", options.max_filesize, options.min_filesize);
		return 1;
	}

	/* -L/-R/--stats/--history/--json are mutually exclusive report modes. */
	unsigned int report_count = list_only_opt + rm_only_opt + stats_only_opt
				  + history_only_opt + json_only_opt
				  + prune_blocks_opt;
	/* Every report mode but -R takes no file list. */
	bool nofile_report = report_count && !rm_only_opt;

	if (report_count > 1) {
		eprintf("Error: use only one of '-L', '-R', '--stats', "
			"'--history', '--json', '--prune-block-hashes'.\n");
		return 1;
	}

	if (report_count) {
		if (!options.hashfile) {
			eprintf("Error: --hashfile= option is required with "
				"'-L', '-R', '--stats', '--history', '--json' "
				"or '--prune-block-hashes'.\n");
			return 1;
		}
		if (rm_only_opt && !numfiles) {
			eprintf("Error: -R takes the paths to remove, or '-' "
				"to read them from standard input\n");
			return 1;
		}
		if (nofile_report && numfiles) {
			eprintf("Error: -L/--stats/--history/--json/"
				"--prune-block-hashes do not take a file list "
				"argument\n");
			return 1;
		}
	}

	/*
	 * A bare `oans --hashfile=X` (no files) is allowed: main() replays the
	 * scan config stored in the hashfile. Without a hashfile there is nothing
	 * to replay, so a file list is still required.
	 */
	if (!nofile_report && numfiles == 0 && !options.hashfile) {
		eprintf("Error: a file list argument is required.\n");
		return 1;
	}

	return 0;
}

static void print_header(void)
{
	vprintf("Using %uK blocks\n", blocksize / 1024);
	vprintf("Using %s hashing\n", options.do_block_hash ? "block+extent" : "extent");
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
 * Report-only path (no -d): load the dupe groups for generations (seq_lo,
 * seq_hi] and print them. The dedupe path uses the streaming pipeline below.
 */
static void report_duplicates(struct dbhandle *db, unsigned int seq_lo,
			      unsigned int seq_hi, unsigned int first_seq)
{
	int ret;
	struct results_tree res;
	struct hash_tree dups_tree;

	init_results_tree(&res);
	init_hash_tree(&dups_tree);

	vprintf("Loading identical files...\n");
	ret = dbfile_load_same_files(db, &res, seq_lo, seq_hi, first_seq);
	if (ret)
		goto out;

	print_dupes_table(&res, true);
	free_results_tree(&res);

	if (!options.only_whole_files) {
		init_results_tree(&res);

		vprintf("Loading duplicated hashes...\n");
		ret = dbfile_load_extent_hashes(db, &res, seq_lo, seq_hi);
		if (ret)
			goto out;

		vprintf("Found %llu identical extents\n", res.num_extents);
		if (options.do_block_hash) {
			ret = dbfile_load_block_hashes(db, &dups_tree,
						       seq_lo, seq_hi);
			if (ret)
				goto out;

			ret = find_additional_dedupe(&res);
			if (ret)
				goto out;
		}

		print_dupes_table(&res, false);
	}

out:
	free_results_tree(&res);
	free_hash_tree(&dups_tree);
}

/*
 * The streaming dedupe producer uses a separate read connection so its per-batch
 * loads don't share a sqlite handle with the workers writing on the global
 * handle. In WAL (hashfile) mode readers don't block the writer; the in-memory
 * shared-cache db has no WAL, so there we reuse the global handle and serialize
 * loads with dbfile_lock() (worker writes take the same lock).
 */
static struct dbhandle *g_dedupe_write_db;	/* global handle, for the watermark */

/* Reaped-batch callback (producer thread): advance the durable dedupe_seq once a
 * batch and all earlier generations are done. Serialized against worker writes
 * on the shared write handle via dbfile_lock(). */
/*
 * The lower bound of the first generation window whose load failed, or 0. A
 * batch whose loader stopped partway still reaps, and moving the watermark
 * past it would leave its groups unloaded until their files change (#288):
 * the watermark stops at the failed window, and the next run loads it again.
 * Producer thread only, like the callback.
 */
static bool load_failed_any;
static unsigned int load_failed_at;

static void dedupe_advance_seq(unsigned int seq_hi)
{
	if (load_failed_any && seq_hi > load_failed_at)
		seq_hi = load_failed_at;
	if (seq_hi <= dedupe_seq)
		return;
	dedupe_seq = seq_hi;
	dbfile_cfg.dedupe_seq = dedupe_seq;
	dbfile_cfg.blocksize = blocksize;
	dbfile_lock();
	dbfile_sync_config(g_dedupe_write_db, &dbfile_cfg);
	dbfile_unlock();
}

/*
 * The in-memory shared-cache db (no WAL) shares its handle with the dedupe
 * workers, so the producer must serialize its loads against worker writes with
 * dbfile_lock(); the hashfile path loads on a separate WAL read connection that
 * doesn't block the writer, so there these are no-ops.
 */
static void load_lock(bool inmem)   { if (inmem) dbfile_lock(); }
static void load_unlock(bool inmem) { if (inmem) dbfile_unlock(); }

static void load_failed(unsigned int seq_lo)
{
	if (!load_failed_any || seq_lo < load_failed_at)
		load_failed_at = seq_lo;
	load_failed_any = true;
}

/* Load one generation window's groups into a batch and submit them. */
static void stream_load_batch(struct dbhandle *pdb, bool inmem,
			      struct dedupe_batch *batch,
			      unsigned int seq_lo, unsigned int seq_hi,
			      unsigned int first_seq)
{
	int ret;

	pdedupe_set_activity("loading identical files");
	load_lock(inmem);
	ret = dbfile_load_same_files(pdb, dedupe_batch_files(batch),
				     seq_lo, seq_hi, first_seq);
	load_unlock(inmem);
	if (ret) {
		eprintf("Error loading whole-file duplicates for generations "
			"(%u, %u]; deduping what was loaded\n", seq_lo, seq_hi);
		load_failed(seq_lo);
	}
	dedupe_push(batch, true);

	if (options.only_whole_files)
		return;

	pdedupe_set_activity("loading duplicate extents");
	load_lock(inmem);
	ret = dbfile_load_extent_hashes(pdb, dedupe_batch_extents(batch),
					seq_lo, seq_hi);
	load_unlock(inmem);
	if (ret) {
		eprintf("Error loading duplicate extents for generations "
			"(%u, %u]; deduping what was loaded\n", seq_lo, seq_hi);
		load_failed(seq_lo);
	}

	if (options.do_block_hash) {
		struct hash_tree dups_tree;

		/*
		 * The previous window's batches were already reaped before this
		 * one was begun (see stream_duplicates), and the filerecs no
		 * batch held were freed at the end of the previous load (below),
		 * so the global filerec list holds only this window's files.
		 */
		init_hash_tree(&dups_tree);
		pdedupe_set_activity("loading duplicate blocks");
		load_lock(inmem);
		ret = dbfile_load_block_hashes(pdb, &dups_tree, seq_lo, seq_hi);
		load_unlock(inmem);
		if (ret) {
			eprintf("Error loading block hashes for generations "
				"(%u, %u]; partial dedupe may be incomplete\n",
				seq_lo, seq_hi);
			load_failed(seq_lo);
		} else
			find_additional_dedupe(dedupe_batch_extents(batch));
		free_hash_tree(&dups_tree);
	}
	dedupe_push(batch, false);

	/*
	 * A file with a duplicate block that the search matched to nothing is
	 * in no group, so no batch holds it. Left on the global list, every
	 * later window's search would walk it again, and the list would grow
	 * for the whole run. Every filerec this batch references holds its ref
	 * now that it is pushed.
	 */
	if (options.do_block_hash)
		filerec_free_unreferenced();
}

/*
 * Streaming dedupe: one persistent pool for the whole phase; the main thread is
 * a bounded producer that loads batch i+1 while batch i dedupes (at most two
 * batches in flight), so the pool never drains between generations or between
 * the whole-file and extent passes. dedupe_seq advances in generation order as
 * batches complete (see dedupe_advance_seq), preserving the Ctrl+C invariant.
 */
static int stream_duplicates(struct dbhandle *db, unsigned int first_seq,
			     unsigned int max, unsigned int stride)
{
	bool inmem = !options.hashfile;
	struct dbhandle *pdb = inmem ? db : dbfile_open_handle(options.hashfile);
	unsigned int pass = 0;

	/*
	 * Nothing is deduped without it, so the run fails (#284); and the
	 * progress block process_duplicates() started is ended here, since the
	 * dedupe phase that would end it never begins (#286).
	 */
	if (!pdb) {
		eprintf("Unable to open a read handle for the dedupe phase\n");
		pdedupe_end();
		return -1;
	}

	g_dedupe_write_db = dbfile_get_handle();
	dedupe_phase_begin(dedupe_advance_seq);

	for (unsigned int i = first_seq; i < max; i += stride) {
		unsigned int hi = i + stride < max ? i + stride : max;
		struct dedupe_batch *batch;

		/*
		 * Interrupted: load no further batches. Groups already running
		 * finish - FIDEDUPERANGE is atomic, and stopping a worker
		 * mid-group would buy nothing - while queued ones are skipped
		 * and keep their batch from moving the watermark (see
		 * dedupe_worker_body()). dedupe_phase_end() reaps in generation
		 * order, so the durable dedupe_seq still names only
		 * fully-processed generations.
		 */
		if (interrupted()) {
			interrupt_report();
			break;
		}

		dedupe_await_slot();		/* bound to 2 batches in flight */

		/*
		 * The block-hash search (--dedupe-options=partial) walks the
		 * GLOBAL filerec list, so the previous window's batches must be
		 * reaped (their filerecs freed) before this one runs, or it
		 * would rescan those files. It has to happen here, before the
		 * batch is begun: reaping drops the refs that keep filerecs
		 * alive, and a batch takes its own refs only once its loaded
		 * groups are pushed. Draining between this batch's load and its
		 * push - where this used to sit - freed a filerec that the
		 * groups just loaded still pointed at (a cross-window anchor is
		 * the same filerec in both windows), and push_results() then
		 * dereferenced it: issue #227. This gives up cross-batch
		 * pipelining in partial mode; the default mode keeps the full
		 * overlap.
		 */
		if (options.do_block_hash)
			dedupe_drain();

		pdedupe_set_batch(++pass);
		batch = dedupe_begin_batch(hi);
		stream_load_batch(pdb, inmem, batch, i, hi, first_seq);
		dedupe_seal_batch(batch);
		interrupt_test_batch_tick();
	}

	dedupe_phase_end();

	if (!inmem)
		dbfile_close_handle(pdb);
	/* A database error while loading is a failed run (#288). */
	return load_failed_any ? -1 : 0;
}

/*
 * How many files' worth of dedupe generations to process per pass. The scan
 * seals a generation every --batchsize (default 1024) files, and processing
 * one generation per pass made each pass a barrier: the thread pool drained
 * at every 1024 files, so one large group regularly left every other worker
 * idle, thousands of times over on a big hashfile. Merging generations keeps
 * the pool full; the cap keeps the per-pass filerec/results memory bounded.
 */
#define DEDUPE_FILES_PER_PASS	(64 * 1024)

static int process_duplicates(struct dbhandle *db)
{
	unsigned int max = get_max_dedupe_seq(db);
	unsigned int first_seq = dedupe_seq;	/* bumped inside the loop */
	unsigned int files_per_pass = DEDUPE_FILES_PER_PASS;
	unsigned int stride, passes;
	int ret = 0;
	/* Tests force many small passes to exercise the cross-generation path. */
	const char *env = test_hook(HOOK_FILES_PER_PASS);
	int env_val = env ? atoi(env) : 0;

	if (env_val > 0)
		files_per_pass = (unsigned int)env_val;
	stride = files_per_pass / options.batch_size;

	if (stride < 1)
		stride = 1;
	passes = max > first_seq ? (max - first_seq + stride - 1) / stride : 0;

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
	if (options.hashfile)
		qprintf("Hashfile \"%s\" written\n", options.hashfile);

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

	if (options.run_dedupe)
		pdedupe_begin(passes);

	pdedupe_set_activity("checking for deleted files");
	{
		struct prune_report pr = {0};
		int64_t pruned = filescan_prune_deleted(db, &pr);

		if (pruned > 0)
			qprintf("Pruned %lld deleted file%s from the hashfile\n",
				(long long)pruned, pruned == 1 ? "" : "s");
		/*
		 * Not only -v: the prune is by existence, so a filesystem that
		 * is not mounted right now loses its rows, and they are hashed
		 * again once it is back (#288).
		 */
		if (pr.in_gone_dirs && pr.gone_dir) {
			declare_display_path(dir, pr.gone_dir);

			eprintf("Note: %lld of them were in directories that are "
				"gone too, such as %s. If that is a filesystem "
				"that is not mounted right now, its files are "
				"hashed again once it is back.\n",
				(long long)pr.in_gone_dirs, dir);
		}
		free(pr.gone_dir);
	}

	pdedupe_set_activity("building search indexes");
	(void)dbfile_create_search_indexes(db);

	/* Spawn a dedicated thread pool for block-based lookup */
	if (options.do_block_hash)
		extents_search_init();

	/*
	 * Scale the bar. first_seq (the phase-start dedupe_seq) is the "old"
	 * watermark, so both figures match exactly what the per-pass loaders
	 * hand the workers however the generations split across passes. Skipped
	 * when there are no passes: it is pure display, and there would be
	 * nothing to describe.
	 */
	if (options.run_dedupe && passes) {
		uint64_t groups, bytes;

		pdedupe_set_activity("analyzing duplicates");
		dbfile_count_dupe_work(db, first_seq, options.only_whole_files,
				       &groups, &bytes);
		pdedupe_set_estimate(groups);
		pdedupe_set_work_total(bytes);
	}

	if (options.run_dedupe) {
		/*
		 * Streaming producer: it owns the per-batch loads, advances
		 * dedupe_seq as batches complete (in generation order), and
		 * prints the summary. Filerecs are held per batch and released
		 * at batch completion - no free_all_filerecs() between batches.
		 */
		ret = stream_duplicates(db, first_seq, max, stride);
	} else {
		for (unsigned int i = first_seq; i < max; i += stride) {
			unsigned int hi = i + stride < max ? i + stride : max;

			if (interrupted())
				break;

			/* Report path is sequential; drop the previous window's
			 * filerecs, which report_duplicates() recreates. */
			free_all_filerecs();
			report_duplicates(db, i, hi, first_seq);
		}
	}

	if (options.do_block_hash)
		extents_search_free();
	return ret;
}

/*
 * Print the scan contention diagnostics gathered this run, gated on
 * DUPEREMOVE_SCAN_STATS so a benchmark run can ask for the hard numbers without
 * the timing distortion of full -v output. empty_waits/pops says how often the
 * csum workers starved for the single producer; contended/total says how often
 * a writer had to block on the WAL write lock. Starvation-dominated means the
 * serial producer is the limiter; lock-dominated means the write lock is.
 */
static void report_scan_stats(void)
{
	uint64_t pops, empty_waits, lock_total, lock_contended, lock_wait_ns;
	uint64_t over_ns, hash_ns, cal_files, cal_bytes;

	if (!getenv("DUPEREMOVE_SCAN_STATS"))
		return;

	filescan_get_workq_stats(&pops, &empty_waits);
	dbfile_get_lock_stats(&lock_total, &lock_contended, &lock_wait_ns);
	{
		uint64_t copies, saved;

		filescan_get_layout_copies(&copies, &saved);
		eprintf("scan-stats: layout-copies files=%"PRIu64" bytes-not-read=%"PRIu64"\n",
			copies, saved);
	}

	/* eprintf, not fprintf: this lands while the scan block is still on
	 * screen, and an unrouted line strands a row of it (#179). */
	eprintf(
		"scan-stats: csum-queue pops=%" PRIu64 " empty-waits=%" PRIu64
		" (%.1f%% starved); write-lock acquisitions=%" PRIu64
		" contended=%" PRIu64 " (%.1f%%); lock-wait total=%.2fs"
		" avg=%.1fus\n",
		pops, empty_waits,
		pops ? 100.0 * empty_waits / pops : 0.0,
		lock_total, lock_contended,
		lock_total ? 100.0 * lock_contended / lock_total : 0.0,
		lock_wait_ns / 1e9,
		lock_contended ? lock_wait_ns / 1e3 / lock_contended : 0.0);

	/*
	 * ETA calibration: the ratio of measured per-file overhead to per-byte
	 * hash time is the ideal ETA file weight for this storage; compare it to
	 * the fixed weight actually used (see progress.c). Handy for tuning the
	 * weight on real hardware - e.g. a NAS/HDD.
	 */
	filescan_get_eta_calibration(&over_ns, &hash_ns, &cal_files, &cal_bytes);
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
static void report_scan_skips(const uint64_t *skips)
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
	{
		uint64_t copies, bytes;

		filescan_get_layout_copies(&copies, &bytes);
		if (copies)
			g_string_append_printf(out,
				"  %sSame layout%s    %"PRIu64" file%s matched an "
				"already-hashed layout %s(%s not read)%s\n",
				col_dim, col_reset, copies, copies == 1 ? "" : "s",
				col_dim, human_size(bytes), col_reset);
	}

	if (out->len)
		log_printf(stdout, "%s", out->str);
	g_string_free(out, TRUE);
}

static int scan_files(char **roots, int nroots, struct dbhandle *db,
		      uint64_t *files_scanned, uint64_t *skips)
{
	int ret;
	/* Run the progress thread whenever there's an output to feed - the live
	 * display (unless -q) or the JSON stream. The run/join calls must gate on
	 * the same thing, so decide once. */
	bool want_progress = !quiet || options.progress_json;

	filescan_init();
	filescan_walk_begin();
	if (want_progress)
		pscan_run();

	/* Seed the walk with the roots (this only queues them). */
	if (stdin_filelist)
		ret = add_files_from_stdin(db);
	else
		ret = scan_files_from_cmdline(nroots, roots, db);

	/* Run the parallel walk + scan over everything seeded above. */
	if (!ret)
		ret = filescan_walk_run(db);
	if (filescan_batch_lost())
		ret = 1;

	/*
	 * Nothing could be locked onto a usable filesystem, so the walk saw no
	 * files. Fail loudly rather than printing a misleading "Nothing to
	 * deduplicate" and exiting 0. The most common cause is XFS on a kernel
	 * older than 6.4 scanned without root (its UUID needs libblkid).
	 */
	if (!ret && filescan_seed_failed()) {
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
	if (!ret && filescan_report_fs_unusable())
		ret = 1;

	/* Only once the walk actually ran: after a failure every pattern would
	 * trivially have "matched nothing" and would bury the real error. */
	if (!ret)
		filescan_report_excludes();

	pscan_finish_listing();
	filescan_free();
	/* The csum workers write until filescan_free() has drained them (#274). */
	if (filescan_batch_lost())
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
		 * different things keeps producing.
		 */
		bool dedupe_live = options.run_dedupe && !verbose &&
				   !options.progress_json && !interrupted() &&
				   !ret && isatty(STDOUT_FILENO);

		pscan_join(dedupe_live);
	}

	/*
	 * Latch the per-run file count here, while the scan owns the progress
	 * counters: the dedupe phase reuses them, so a later read would be 0.
	 */
	if (files_scanned)
		*files_scanned = pscan_files_scanned();

	/*
	 * Same latch point, same reason (#145): read the walk's skip counters
	 * here, while the scan still owns them.
	 */
	if (skips)
		filescan_get_skips(skips);

	report_scan_stats();

	if (ret)
		return ret;

	/*
	 * Note: the find-dupes indexes are built later, in process_duplicates(),
	 * so the (deferred, potentially slow) build happens under the live dedupe
	 * block rather than during a frozen gap after hashing.
	 *
	 * Sync the locked filesystem informations in the hashfile
	 */
	fs_get_locked_uuid(&(dbfile_cfg.fs_uuid));
	ret = dbfile_sync_config(db, &dbfile_cfg);
	if (ret)
		return ret;

	return 0;
}

/* Apply a replayed scan config to the global options (see scan_config). */
static int apply_scan_config(const struct scan_config *sc)
{
	int i;

	options.run_dedupe = sc->run_dedupe;
	options.recurse_dirs = sc->recurse;
	options.skip_zeroes = sc->skip_zeroes;
	options.skip_readonly_subvols = sc->skip_readonly_subvols;
	options.only_whole_files = sc->only_whole_files;
	options.do_block_hash = sc->do_block_hash;
	options.dedupe_same_file = sc->dedupe_same_file;
	options.min_filesize = sc->min_filesize;
	options.max_filesize = sc->max_filesize;

	/*
	 * A stored pattern that no longer parses must stop the run, for the
	 * same reason a bad one on the command line does: carrying on scans a
	 * wider tree than the job was set up for, and this is the *unattended*
	 * path, so nobody would see it. Reachable since 1.6.0 - fnmatch
	 * tolerated syntax the glob parser rejects.
	 */
	for (i = 0; i < sc->nexcludes; i++) {
		if (add_exclude_pattern(sc->excludes[i])) {
			eprintf("Error: stored --exclude pattern from a "
				"previous run is no longer valid; re-run with "
				"the paths and options to update it.\n");
			return 1;
		}
	}

	/*
	 * A replay inherits -d from the run that seeded the hashfile, and the
	 * setup flow makes that easy to get wrong: the docs walk the user
	 * through a first run to establish the hashfile, and the man page
	 * actively suggests a preview run *without* -d. Seed it that way and the
	 * timer inherits run_dedupe = 0 - after which it walks the tree, updates
	 * hashes, records a run, exits 0 and reclaims nothing, every week,
	 * indistinguishably from a healthy job. --history shows a growing list of
	 * runs with 0 B reclaimed, which is also what a healthy job on an
	 * already-deduped tree looks like.
	 *
	 * Not an error: a hash-only scheduled job is a legitimate setup (keeping
	 * a hashfile warm so a later -d run is fast), so refusing would break
	 * working configurations. Just say so, with the command that fixes it -
	 * the whole point of a replay is that the user no longer remembers the
	 * arguments. On stderr, so -q (what the shipped unit runs) still shows it.
	 */
	/*
	 * The command has to carry every stored setting, not only -r and the
	 * roots (#285): it is a normal run, so it stores its own configuration,
	 * and one without the stored excludes and size limits would from then
	 * on scan - and deduplicate - exactly what the job was set up to skip.
	 */
	if (!sc->run_dedupe) {
		struct scan_config with_d = *sc;
		_cleanup_(freep) char *opts = NULL;
		GString *cmd;

		with_d.run_dedupe = 1;
		opts = scan_config_options_str(&with_d);
		cmd = g_string_new(NULL);
		/* escape-ok: oans's own --hashfile argument. */
		g_string_append_printf(cmd, "oans %s --hashfile=%s", opts,
				       options.hashfile);
		for (i = 0; i < sc->nexcludes; i++) {
			gchar *q = g_shell_quote(sc->excludes[i]);

			g_string_append_printf(cmd, " --exclude=%s", q);
			g_free(q);
		}
		for (i = 0; i < sc->nroots; i++) {
			declare_display_path(root, sc->roots[i]);
			gchar *q = g_shell_quote(root);

			g_string_append_printf(cmd, " %s", q);
			g_free(q);
		}
		eprintf("WARNING: the stored configuration for %s has no -d, so "
			"this run will hash but not deduplicate.\n",
			options.hashfile);
		/* escape-ok: the stored roots were escaped above. */
		eprintf("         Re-run once with -d and the paths to update "
			"it:\n           %s\n", cmd->str);
		g_string_free(cmd, TRUE);
	}

	return 0;
}

/*
 * Drop replayed roots that no longer exist (warn on each), compacting the
 * array in place. Returns the number that survive. Refusing to run when none
 * survive is the caller's job: scanning zero roots would let the stat-based
 * prune wipe the whole hashfile (e.g. an unmounted drive).
 */
static int drop_missing_roots(struct scan_config *sc, int *dropped)
{
	int i, live = 0;

	*dropped = 0;

	for (i = 0; i < sc->nroots; i++) {
		struct stat st;

		/* longpath-ok: a stored scan root, which scan_file() already
		 * required to fit PATH_MAX. */
		if (stat(sc->roots[i], &st) == 0) {
			sc->roots[live++] = sc->roots[i];
		} else {
			declare_display_path(disp, sc->roots[i]);

			eprintf("Warning: stored path \"%s\" no longer exists, "
				"skipping.\n", disp);
			free(sc->roots[i]);
			(*dropped)++;
		}
	}
	/* Shrink the count to the compacted survivors; scan_config_free() then
	 * frees exactly those and nothing is double-freed or leaked. */
	sc->nroots = live;
	return live;
}

/*
 * Persist this run's scan-shaping options, roots and user excludes so a later
 * bare `oans --hashfile=X` replays it. Roots are canonicalised (as the scan
 * itself does) so replay is independent of the working directory. Best-effort:
 * a failure only means the next run needs its arguments again.
 */
static void persist_scan_config(struct dbhandle *db, char **roots, int nroots)
{
	struct scan_config sc = {0};
	char **abs = calloc(nroots, sizeof(*abs));
	int i;

	abort_on(!abs);
	for (i = 0; i < nroots; i++) {
		char buf[PATH_MAX];

		/* longpath-ok: a scan root; see scan_file() for the limit and
		 * the message a user gets when a root exceeds it. */
		if (realpath(roots[i], buf)) {
			abs[sc.nroots++] = strdup(buf);
			continue;
		}
		/*
		 * Say so rather than dropping it. This config is what a bare
		 * `oans --hashfile=X` replays, so an omitted root means a later
		 * scheduled run silently covers less ground than this one did --
		 * and the "all roots gone" guard never fires, because the root
		 * was never stored to go missing.
		 */
		declare_display_path(root, roots[i]);

		eprintf("Warning: not storing root \"%s\" in the hashfile: %s. "
			"A later replay of this hashfile will not cover it.\n",
			root, strerror(errno));
	}

	sc.run_dedupe = options.run_dedupe;
	sc.recurse = options.recurse_dirs;
	sc.skip_zeroes = options.skip_zeroes;
	sc.skip_readonly_subvols = options.skip_readonly_subvols;
	sc.only_whole_files = options.only_whole_files;
	sc.do_block_hash = options.do_block_hash;
	sc.dedupe_same_file = options.dedupe_same_file;
	sc.min_filesize = options.min_filesize;
	sc.max_filesize = options.max_filesize;
	sc.roots = abs;
	sc.excludes = user_excludes;
	sc.nexcludes = n_user_excludes;

	if (dbfile_store_scan_config(db, &sc))
		eprintf("Warning: could not store scan configuration in the "
			"hashfile.\n");

	for (i = 0; i < sc.nroots; i++)
		free(abs[i]);
	free(abs);
}

/*
 * Apply the storage-derived defaults from the backing storage of the first scan
 * target: the scan-ETA rotational weight, and (unless the user passed
 * --io-threads) the io-threads default. Spinning disks are seek-bound and want
 * fewer concurrent readers than SSDs; a multi-device btrfs pool scales with its
 * spindle count. One storage_detect() serves both, so the weight is set before
 * the io-threads early return.
 */
static void apply_storage_defaults(const char *root)
{
	struct storage_profile p = {0};

	/*
	 * Detect the backing storage once: it sizes both the io-threads default
	 * and the scan-ETA per-file weight. The weight must be set even when
	 * io-threads is fixed below by an explicit flag, so a NAS/HDD still gets
	 * the rotational weight.
	 */
	if (root)
		storage_detect(root, &p);
	pscan_set_storage_rotational(p.rotational && p.rotational_known);

	if (options.io_threads)		/* explicit --io-threads (0 == auto) */
		return;

	/*
	 * storage_recommend_io_threads() returns the plain CPU-count default for
	 * unknown media, so a failed detect (zeroed profile) still yields a sane
	 * value.
	 */
	options.io_threads = storage_recommend_io_threads(&p, get_num_cpus());

	if (verbose) {
		char desc[96];

		storage_describe(&p, desc, sizeof(desc));
		vprintf("Storage: %s; using --io-threads=%u (override to change)\n",
			desc, options.io_threads);
	}
}

int main(int argc, char **argv)
{
	int ret, filelist_idx = 0;
	int numfiles;
	char **roots;
	bool replaying = false;
	uint64_t files_scanned = 0;
	uint64_t scan_skips[SCAN_SKIP__COUNT] = {0};
	int roots_dropped = 0;	/* replayed roots that no longer exist (#146) */
	bool incomplete = false, signalled = false;
	struct scan_config replay = {0};
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = NULL;

	char stdbuf[BUFSIZ];
	setvbuf(stdout, stdbuf, _IOLBF, BUFSIZ);

	/* Before any thread starts: every message prints above the live
	 * progress block while one is up (#179). */
	log_set_sink(progress_log_sink);

	/* Once, before any thread: from here on the hooks are only read. */
	test_hooks_load();

	init_filerec();

	/*
	 * cpu_threads (the block-search pool) has no storage dependency, so
	 * default it here to the core count, capped: beyond a handful of threads
	 * we mostly add lock contention and a wall of progress lines. An explicit
	 * --cpu-threads (parsed below) overrides. io_threads stays 0 (== auto)
	 * and is resolved from the scan target's storage once the roots are
	 * known, in apply_storage_defaults().
	 */
	options.cpu_threads = get_num_cpus();
	if (options.cpu_threads > AUTO_THREADS_CAP)
		options.cpu_threads = AUTO_THREADS_CAP;

	ret = parse_options(argc, argv, &filelist_idx);
	if (ret) {
		exit(1);
	}

	color_init(opt_no_color);
	progress_set_json(options.progress_json);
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

	/*
	 * The report modes answer -1 when the hashfile cannot be opened, which a
	 * shell sees as 255, and some pass a SQLite code through; EXIT STATUS
	 * says 1 for every failure (#275, #284).
	 */
	ret = INT_MIN;
	if (list_only_opt)
		ret = list_db_files(options.hashfile);
	else if (rm_only_opt)
		ret = rm_db_files(argc - filelist_idx, &argv[filelist_idx]);
	else if (stats_only_opt)
		ret = print_hashfile_stats(options.hashfile);
	else if (history_only_opt)
		ret = print_hashfile_history(options.hashfile);
	else if (json_only_opt)
		ret = print_metrics_json(options.hashfile);
	else if (prune_blocks_opt)
		ret = prune_block_hashes(options.hashfile);
	if (ret != INT_MIN)
		return ret ? 1 : 0;
	ret = 0;

	/*
	 * A bare replay reads a stored configuration, so there must be a
	 * hashfile to read it from: opening one creates it, and a typo in the
	 * path then left an empty hashfile behind (#284).
	 */
	if (argc == filelist_idx && !stdin_filelist &&
	    !hashfile_exists("no files given to scan or replay")) {
		ret = 1;
		goto out;
	}

	db = dbfile_open_handle(options.hashfile);
	if (!db) {
		ret = 1;	/* EXIT STATUS in the man page (#284) */
		goto out;
	}

	dbfile_set_gdb(db);

	ret = dbfile_get_config(db->db, &dbfile_cfg);
	if (ret)
		goto out;

	dedupe_seq = dbfile_cfg.dedupe_seq;

	numfiles = argc - filelist_idx;
	roots = &argv[filelist_idx];

	/*
	 * Self-describing hashfile: with no file arguments, replay the scan
	 * config (options + roots + excludes) the last run stored.
	 */
	if (numfiles == 0 && !stdin_filelist) {
		int have = dbfile_load_scan_config(db, &replay);

		if (have < 0) {
			eprintf("Error: could not read the stored scan "
				"configuration; refusing to replay it.\n");
			ret = 1;
			goto out;
		}
		if (!have) {
			eprintf("Error: no files given and the hashfile has no "
				"stored scan configuration to replay.\n"
				"Run once with the paths to record it, e.g.:\n"
				"  oans -dr --hashfile=%s <dir>...\n",
				options.hashfile);
			ret = 1;
			goto out;
		}

		if (apply_scan_config(&replay)) {
			ret = 1;
			goto out;
		}
		numfiles = drop_missing_roots(&replay, &roots_dropped);
		if (numfiles == 0) {
			eprintf("Error: none of the stored paths exist; refusing "
				"to run (this would prune the whole hashfile).\n");
			ret = 1;
			goto out;
		}
		roots = replay.roots;
		replaying = true;
		qprintf("Replaying stored scan of %d path%s from the hashfile.\n",
			numfiles, numfiles == 1 ? "" : "s");
	}

	/*
	 * Pick io-threads to suit the target's storage (unless set explicitly).
	 * A file list on stdin names no root up front - roots[0] is "-", which
	 * would probe whatever happens to be called that in the cwd - so it
	 * gets the default for unknown media.
	 */
	apply_storage_defaults(stdin_filelist ? NULL : roots[0]);

	print_header();

	ret = dbfile_prune_unscanned_files(db);
	if (ret) {
		eprintf("Unable to prune unscanned files\n");
		goto out;
	}

	ret = scan_files(roots, numfiles, db, &files_scanned, scan_skips);
	if (ret)
		goto out;

	report_scan_skips(scan_skips);

	/* Remember this run so a later bare `oans --hashfile=X` replays it. */
	if (!replaying && !stdin_filelist && options.hashfile)
		persist_scan_config(db, roots, numfiles);

	/*
	 * process_duplicates() does the post-scan prep (prune deleted files,
	 * build the find-dupes indexes, count groups) under the live dedupe
	 * block, so those seconds animate instead of freezing the display.
	 */
	if (process_duplicates(db))
		ret = 1;

	{
		uint64_t groups = 0, reclaimed = 0;

		pdedupe_counters(&groups, &reclaimed, NULL);

		/* Terminal event for --progress=json (a no-op otherwise); before the
		 * hashfile-only history record so in-memory runs report it too. */
		pscan_json_done(files_scanned, groups, reclaimed);

		/*
		 * Append this run to the hashfile's history (fuels
		 * --history/--json) - but not an interrupted one, which covered
		 * an arbitrary prefix of the tree. Recording it would make
		 * --history read as a completed scan of everything, and its
		 * skip counters would look like a healthy run's.
		 */
		if (options.hashfile && !interrupted()) {
			struct run_record rec = {
				.ts = time(NULL),
				.duration_ms = (int64_t)(elapsed_seconds() * 1000.0),
				.files_scanned = files_scanned,
				.reclaimed = reclaimed,
				.groups = groups,
				.deduped = options.run_dedupe,
				.skip_permission = scan_skips[SCAN_SKIP_PERMISSION],
				.skip_unreadable = scan_skips[SCAN_SKIP_UNREADABLE],
				.skip_path_too_long = scan_skips[SCAN_SKIP_PATH_TOO_LONG],
				.skip_unsupported_fs = scan_skips[SCAN_SKIP_UNSUPPORTED_FS],
				.readonly_subvols = scan_skips[SCAN_SKIP_READONLY_SUBVOL],
			};
			dbfile_record_run(db, &rec);
		}
	}

	/*
	 * Reclaim space if a prune this run left the hashfile mostly free - but
	 * never on the way out of a Ctrl-C. A VACUUM rewrites the whole file and
	 * cannot be interrupted, so it is the longest thing an interrupted run
	 * could still do, and the run that was asked to stop is the last one that
	 * should do it. The next complete run compacts instead.
	 */
	if (options.hashfile && !interrupted())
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
	 * *every* root already fails hard above, before any pruning.
	 */
	if (!ret && (filescan_roots_unusable() || roots_dropped)) {
		ret = EXIT_INCOMPLETE;
		incomplete = true;
	}

out:
	/* Whatever block a phase did not end - a failed scan, a signal in the
	 * gap before the dedupe phase - goes, and the cursor comes back (#286). */
	progress_abandon();

	/*
	 * What a shell reports for a signalled child, so a wrapper sees
	 * "interrupted" rather than a distinct oans failure. Last, and only over
	 * a success or an incomplete run (#284: a replay that had lost a root
	 * exited 2 when interrupted): a real error found on the way out is the
	 * more useful status, and it is not the signal's doing.
	 */
	if (interrupted() && (!ret || incomplete)) {
		ret = 128 + interrupt_signo();
		signalled = true;
	}

	scan_config_free(&replay);
	free_all_filerecs();
	/* Outlives filescan_free(): the dedupe phase queries it. */
	filescan_free_late();

#ifdef DEBUG_BUILD
	print_mem_stats();
#else
	if (ret == ENOMEM || debug)
		print_mem_stats();
#endif

	/*
	 * Every other failure carries whatever its source returned - a SQLite
	 * code, an errno - and SQLITE_INTERNAL is 2, which reads as
	 * EXIT_INCOMPLETE. EXIT STATUS says 1 for all of them.
	 */
	if (ret && !incomplete && !signalled)
		ret = 1;
	return ret;
}
