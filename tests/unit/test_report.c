/*
 * What oans prints on stdout with stdio (report.c): the report modes on a
 * hashfile in the scratch directory, the JSON string escaping, the --history
 * row, the scan summary and --prune-block-hashes.
 *
 * Compiled as part of tu_report.c, which #includes report.c: fmt_dur(),
 * print_json_str() and print_history_row() are static. Colours are off in
 * the suite (term.c's col_* stay ""), and every print is captured at the file
 * descriptors (capture_start(), fixtures.h).
 */

/* What was on stdout when the last handle was closed, in bytes. */
static off_t rp_printed_at_close;

void rp_close_handle(struct dbhandle *db)
{
	if (db) {
		fflush(stdout);
		rp_printed_at_close = lseek(STDOUT_FILENO, 0, SEEK_CUR);
	}
	dbfile_close_handle(db);
}

/* A hashfile `name` in a fresh scratch directory `dir`; its path in `path`. */
static struct dbhandle *rp_hashfile(char *dir, const char *name, char **path)
{
	struct dbhandle *db;

	scratch_make(dir, "report");
	*path = g_strdup_printf("%s/%s", dir, name);
	db = dbfile_open_handle(*path);
	if (!db)
		abort();
	return db;
}

/* A hashed file row of `size` bytes whose whole-file digest is `dig`'s. */
static int64_t rp_file(struct dbhandle *db, const char *name, uint64_t ino,
		       uint64_t size, unsigned int dig)
{
	int64_t id = put_row(db, name, ino, 0, size, 1);
	unsigned char d[DIGEST_LEN];

	digest_of(d, dig);
	if (dbfile_update_scanned_file(db, id, d, 0, 1))
		abort();
	return id;
}

/* `n` block hashes for file `id`, each digest distinct. */
static void rp_blocks(struct dbhandle *db, int64_t id, unsigned int n)
{
	struct block_csum *b = g_new0(struct block_csum, n);

	for (unsigned int i = 0; i < n; i++) {
		b[i].loff = (uint64_t)i * 4096;
		digest_of(b[i].digest, 1000 + i);
	}
	if (dbfile_store_block_hashes(db, id, n, b))
		abort();
	g_free(b);
}

static void rp_store_config(struct dbhandle *db, int run_dedupe,
			    int do_block_hash)
{
	char *roots[] = { "/data/a", "/data/e\x1b[2Jvil" };
	char *excludes[] = { "*.tmp" };
	struct scan_config sc = {
		.run_dedupe = run_dedupe, .recurse = 1,
		.do_block_hash = do_block_hash, .dedupe_same_file = 1,
		.min_filesize = 1, .roots = roots, .nroots = 2,
		.excludes = excludes, .nexcludes = 1,
	};

	if (dbfile_store_scan_config(db, &sc))
		abort();
}

static void rp_set_tz_utc(char **saved)
{
	const char *tz = getenv("TZ");

	*saved = tz ? g_strdup(tz) : NULL;
	setenv("TZ", "UTC0", 1);
	tzset();
}

static void rp_restore_tz(char *saved)
{
	if (saved)
		setenv("TZ", saved, 1);
	else
		unsetenv("TZ");
	tzset();
	g_free(saved);
}

MU_TEST(test_report_durations_are_milliseconds_below_a_second) {
	char b[16];

	mu_assert_string_eq("0 ms", fmt_dur(b, sizeof(b), 0.0));
	mu_assert_string_eq("250 ms", fmt_dur(b, sizeof(b), 0.25));
	mu_assert_string_eq("999 ms", fmt_dur(b, sizeof(b), 0.999));
	mu_assert_string_eq("1.00 s", fmt_dur(b, sizeof(b), 1.0));
	mu_assert_string_eq("2.50 s", fmt_dur(b, sizeof(b), 2.5));
	mu_assert_string_eq("61.00 s", fmt_dur(b, sizeof(b), 61.0));
}

/*
 * print_json_str() writes a JSON string literal: quote and backslash escaped,
 * every byte a terminal acts on as \u00NN (the C0 controls, DEL, and a C1
 * control by its code point, not its two UTF-8 bytes), valid UTF-8 through as
 * it is, and any other byte as \u00NN of the byte, so the object stays valid
 * JSON for a path that is not UTF-8 (#202, untrusted-names.md).
 */
MU_TEST(test_report_json_strings_escape_quotes_controls_and_raw_bytes) {
	static const struct { const char *in, *want; } cases[] = {
		{ "plain/name", "\"plain/name\"" },
		{ "", "\"\"" },
		{ "q\"b\\s", "\"q\\\"b\\\\s\"" },
		{ "\x1b[31mred", "\"\\u001b[31mred\"" },
		{ "tab\there\nnl\r", "\"tab\\u0009here\\u000anl\\u000d\"" },
		{ "del\x7f", "\"del\\u007f\"" },
		{ "csi\xc2\x9b" "2J", "\"csi\\u009b2J\"" },
		{ "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80",
		  "\"caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80\"" },
		{ "latin\xe9", "\"latin\\u00e9\"" },
		{ "\xed\xa0\x80", "\"\\u00ed\\u00a0\\u0080\"" },
		{ "\xc2\xa0nbsp", "\"\xc2\xa0nbsp\"" },
	};
	char *got[ARRAY_SIZE(cases)];
	struct capture c;
	char *err;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		capture_start(&c);
		print_json_str(cases[i].in);
		capture_stop(&c, &got[i], &err);
		g_free(err);
	}
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		bool same = strcmp(cases[i].want, got[i]) == 0;

		if (!same)
			printf("\ncase %zu: got %s want %s\n", i, got[i],
			       cases[i].want);
		g_free(got[i]);
		mu_check(same);
	}
}

/*
 * One --history row: local date and time, reclaimed, elapsed, files, mode,
 * and a degraded run's skip count, which must show in the timeline and not
 * only in --json: "0 B reclaimed" looks the same as a healthy run (#145).
 */
MU_TEST(test_report_a_history_row_shows_a_degraded_run) {
	struct dbfile_run_row degraded = {
		.ts = 1700000000, .reclaimed = 1536, .duration_ms = 2500,
		.files_scanned = 42, .deduped = 1, .skipped = 3,
	};
	struct dbfile_run_row healthy = {
		.ts = 1700000060, .reclaimed = 0, .duration_ms = 12000,
		.files_scanned = 7, .deduped = 0, .skipped = 0,
	};
	struct capture c;
	char *out, *err, *tz;

	rp_set_tz_utc(&tz);
	capture_start(&c);
	print_history_row(&degraded);
	print_history_row(&healthy);
	capture_stop(&c, &out, &err);
	rp_restore_tz(tz);

	mu_assert_string_eq(
		"    2023-11-14 22:13     1.5 KiB      2.5s         42  dedupe"
		"  (3 skipped)\n"
		"    2023-11-14 22:14         0 B     12.0s          7  scan\n",
		out);
	mu_assert_string_eq("", err);
	g_free(out);
	g_free(err);
}

/* Two runs, the second the latest, and four files: two copies, one unique,
 * one not hashed yet. */
static void rp_fill(struct dbhandle *db)
{
	struct dbfile_config cfg;
	struct run_record r1 = {
		.ts = 1000, .duration_ms = 2500, .files_scanned = 10,
		.reclaimed = 100, .groups = 1, .deduped = 1,
		.skip_permission = 5,
	};
	struct run_record r2 = {
		.ts = 2000, .duration_ms = 12000, .files_scanned = 20,
		.reclaimed = 50, .groups = 0, .deduped = 0,
		.skip_permission = 1, .skip_unreadable = 2,
		.skip_path_too_long = 3, .skip_unsupported_fs = 4,
		.readonly_subvols = 7,
	};
	int64_t a;

	if (dbfile_get_config(db, &cfg))
		abort();
	cfg.blocksize = 65536;
	if (dbfile_sync_config(db, &cfg))
		abort();
	a = rp_file(db, "/data/a", 1, 4096, 1);
	rp_file(db, "/data/b", 2, 4096, 1);
	rp_file(db, "/data/c", 3, 1000, 3);
	put_unscanned_file(db, "/data/d", 4, 0);
	rp_blocks(db, a, 3);
	if (dbfile_record_run(db, &r1) || dbfile_record_run(db, &r2))
		abort();
}

/*
 * --json on a known hashfile, every figure from the rows put in: 4 files, 3
 * hashed, 4096 + 4096 + 1000 + 4096 logical bytes, one group of two copies
 * (4096 reclaimable), the latest run's skips and the lifetime total of all
 * of them (5 + 1 + 2 + 3 + 4). With no stored scan config the dedupe flag is
 * null, not false (#149); then false and true as stored. The hashfile's own
 * name is escaped like any other string.
 */
MU_TEST(test_report_json_metrics_of_a_hashfile) {
	char dir[PATH_MAX], *path, *want;
	struct dbhandle *db = rp_hashfile(dir, "h\x1b[1m.db", &path);
	char *out[3], *err[3];
	struct capture c;
	int ret[3];

	rp_fill(db);
	dbfile_close_handle(db);

	capture_start(&c);
	ret[0] = print_metrics_json(path);
	capture_stop(&c, &out[0], &err[0]);

	db = dbfile_open_handle(path);
	rp_store_config(db, 0, 0);
	dbfile_close_handle(db);
	capture_start(&c);
	ret[1] = print_metrics_json(path);
	capture_stop(&c, &out[1], &err[1]);

	db = dbfile_open_handle(path);
	rp_store_config(db, 1, 0);
	dbfile_close_handle(db);
	capture_start(&c);
	ret[2] = print_metrics_json(path);
	capture_stop(&c, &out[2], &err[2]);
	scratch_remove(dir);

	want = g_strdup_printf(
		 "{\n"
		 "  \"hashfile\": \"%s/h\\u001b[1m.db\",\n"
		 "  \"format\": \"%d.%d\",\n"
		 "  \"block_size\": 65536,\n"
		 "  \"files_tracked\": 4,\n"
		 "  \"files_hashed\": 3,\n"
		 "  \"extent_hashes\": 0,\n"
		 "  \"block_hashes\": 3,\n"
		 "  \"logical_bytes\": 13288,\n"
		 "  \"dup_groups\": 1,\n"
		 "  \"dup_files\": 2,\n"
		 "  \"reclaimable_logical_bytes\": 4096,\n"
		 "  \"runs\": 2,\n"
		 "  \"reclaimed_total_bytes\": 150,\n"
		 "  \"scan_skipped_last_run\": {\n"
		 "    \"permission\": 1,\n"
		 "    \"unreadable\": 2,\n"
		 "    \"path_too_long\": 3,\n"
		 "    \"unsupported_fs\": 4\n"
		 "  },\n"
		 "  \"scan_skipped_errors_total\": 15,\n"
		 "  \"scan_configured_dedupe\": null,\n"
		 "  \"readonly_subvols_skipped_last_run\": 7,\n"
		 "  \"last_run_ts\": 2000\n"
		 "}\n", dir, DB_FILE_MAJOR, DB_FILE_MINOR);

	mu_assert_int_eq(0, ret[0]);
	mu_assert_string_eq(want, out[0]);
	mu_assert_string_eq("", err[0]);
	mu_assert_int_eq(0, ret[1]);
	mu_check(strstr(out[1], "\n  \"scan_configured_dedupe\": false,\n"));
	mu_assert_int_eq(0, ret[2]);
	mu_check(strstr(out[2], "\n  \"scan_configured_dedupe\": true,\n"));
	g_free(want);
	g_free(path);
	for (int i = 0; i < 3; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * --history: the lifetime totals, then the runs newest first. A hashfile with
 * no runs says so and nothing more.
 */
MU_TEST(test_report_history_of_a_hashfile) {
	char dir[PATH_MAX], *path, *want, *want_empty;
	struct dbhandle *db = rp_hashfile(dir, "hist.db", &path);
	char *out[2], *err[2], *tz;
	struct capture c;
	int ret[2];

	dbfile_close_handle(db);
	rp_set_tz_utc(&tz);
	capture_start(&c);
	ret[0] = print_hashfile_history(path);
	capture_stop(&c, &out[0], &err[0]);

	db = dbfile_open_handle(path);
	rp_fill(db);
	dbfile_close_handle(db);
	capture_start(&c);
	ret[1] = print_hashfile_history(path);
	capture_stop(&c, &out[1], &err[1]);
	rp_restore_tz(tz);
	scratch_remove(dir);

	want_empty = g_strdup_printf(
		 "oans history  %s\n  no runs recorded yet\n", path);
	want = g_strdup_printf(
		 "oans history  %s\n"
		 "  since        1970-01-01  (2 runs)\n"
		 "  reclaimed    150 B total\n"
		 "  files hashed 30 (cumulative)\n"
		 "\n  recent   date \xc2\xb7 reclaimed \xc2\xb7 elapsed \xc2\xb7 "
		 "files \xc2\xb7 mode\n"
		 "    1970-01-01 00:33        50 B     12.0s         20  scan"
		 "  (10 skipped)\n"
		 "    1970-01-01 00:16       100 B      2.5s         10  dedupe"
		 "  (5 skipped)\n", path);

	mu_assert_int_eq(0, ret[0]);
	mu_assert_string_eq(want_empty, out[0]);
	mu_assert_string_eq("", err[0]);
	mu_assert_int_eq(0, ret[1]);
	mu_assert_string_eq(want, out[1]);
	mu_assert_string_eq("", err[1]);
	g_free(want);
	g_free(want_empty);
	g_free(path);
	for (int i = 0; i < 2; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * -L: one name per line, escaped (#202), and with -v the inode and subvolume
 * after a tab. The listing has no order, so each line is looked for.
 */
MU_TEST(test_report_list_escapes_the_names) {
	char dir[PATH_MAX], *path;
	struct dbhandle *db = rp_hashfile(dir, "list.db", &path);
	int saved_v = verbose, ret[2];
	char *out[2], *err[2];
	struct capture c;

	put_row(db, "/a/plain", 11, 5, 4096, 1);
	put_row(db, "/a/e\x1b[2Jvil", 12, 6, 4096, 1);
	dbfile_close_handle(db);

	capture_start(&c);
	ret[0] = list_db_files(path);
	capture_stop(&c, &out[0], &err[0]);
	verbose = 1;
	capture_start(&c);
	ret[1] = list_db_files(path);
	capture_stop(&c, &out[1], &err[1]);
	verbose = saved_v;
	scratch_remove(dir);

	mu_assert_int_eq(0, ret[0]);
	mu_assert_int_eq((int)strlen("/a/plain\n/a/e\\x1b[2Jvil\n"),
			 (int)strlen(out[0]));
	mu_check(!strncmp(out[0], "/a/plain\n", 9) ||
		 strstr(out[0], "\n/a/plain\n"));
	mu_check(!strncmp(out[0], "/a/e\\x1b[2Jvil\n", 15) ||
		 strstr(out[0], "\n/a/e\\x1b[2Jvil\n"));
	mu_assert_string_eq("", err[0]);
	mu_assert_int_eq(0, ret[1]);
	mu_assert_int_eq((int)strlen("/a/plain\t11\t5\n/a/e\\x1b[2Jvil\t12\t6\n"),
			 (int)strlen(out[1]));
	mu_check(strstr(out[1], "/a/plain\t11\t5\n"));
	mu_check(strstr(out[1], "/a/e\\x1b[2Jvil\t12\t6\n"));
	g_free(path);
	for (int i = 0; i < 2; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * --stats: the stored scan with its roots escaped, the file counts, and the
 * block-hash note (#160): block hashes the stored config no longer uses are
 * dead weight nothing reclaims, so --stats says so - and only then.
 */
MU_TEST(test_report_stats_show_the_stored_scan_and_unused_block_hashes) {
	char dir[PATH_MAX], *path, *head, *stored;
	struct dbhandle *db = rp_hashfile(dir, "stats.db", &path);
	char *out[2], *err[2];
	struct capture c;
	int ret[2];

	rp_fill(db);
	rp_store_config(db, 1, 0);
	dbfile_close_handle(db);
	capture_start(&c);
	ret[0] = print_hashfile_stats(path);
	capture_stop(&c, &out[0], &err[0]);

	db = dbfile_open_handle(path);
	rp_store_config(db, 1, 1);
	dbfile_close_handle(db);
	capture_start(&c);
	ret[1] = print_hashfile_stats(path);
	capture_stop(&c, &out[1], &err[1]);
	scratch_remove(dir);

	head = g_strdup_printf("oans hashfile  %s  (", path);
	mu_assert_int_eq(0, ret[0]);
	mu_check(!strncmp(out[0], head, strlen(head)));
	stored = g_strdup_printf(
		 "\nstored scan   (replayed by: oans --hashfile=%s)\n"
		 "  options         -r -d\n"
		 "  paths       /data/a\n"
		 "              /data/e\\x1b[2Jvil\n"
		 "  excludes    *.tmp\n", path);
	mu_check(strstr(out[0], stored));
	mu_check(strstr(out[0], "  (oans)\n  hashing "));
	mu_check(strstr(out[0], "64.0 KiB blocks\n"));
	mu_check(strstr(out[0], "\n  free space      "));
	mu_check(strstr(out[0], "\n  tracked         4\n"
				"  hashed          3\n"
				"  unread          1   "));
	mu_check(strstr(out[0], "\n  block hashes    3   (unused by the stored "
				"config; --prune-block-hashes reclaims "
				"them)\n"));
	mu_check(strstr(out[0], "\n  groups          1\n"
				"  files in groups 2\n"));
	mu_assert_string_eq("", err[0]);

	mu_assert_int_eq(0, ret[1]);
	mu_check(strstr(out[1], "--dedupe-options=partial\n"));
	mu_check(strstr(out[1], "\n  block hashes    3\n"));
	mu_assert_string_eq("", err[1]);
	g_free(head);
	g_free(stored);
	g_free(path);
	for (int i = 0; i < 2; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * A report mode on a hashfile that is not there: opening one creates it, so
 * --prune-block-hashes checks first and leaves no empty hashfile behind
 * (#284). The read-only modes refuse without creating one either.
 */
MU_TEST(test_report_a_missing_hashfile_is_not_created) {
	char dir[PATH_MAX], *path, *want;
	char *out[2], *err[2];
	struct capture c;
	struct stat st;
	bool created[2];
	int ret[2];

	scratch_make(dir, "report");
	path = g_strdup_printf("%s/typo.db", dir);
	capture_start(&c);
	ret[0] = prune_block_hashes(path);
	capture_stop(&c, &out[0], &err[0]);
	created[0] = stat(path, &st) == 0;
	capture_start(&c);
	ret[1] = print_hashfile_history(path);
	capture_stop(&c, &out[1], &err[1]);
	created[1] = stat(path, &st) == 0;
	scratch_remove(dir);

	want = g_strdup_printf("Error: nothing to prune, and there is no "
			       "hashfile %s: %s\n", path, strerror(ENOENT));
	mu_assert_int_eq(-1, ret[0]);
	mu_check(!created[0]);
	mu_assert_string_eq("", out[0]);
	mu_assert_string_eq(want, err[0]);
	mu_check(ret[1] != 0);
	mu_check(!created[1]);
	mu_assert_string_eq("", out[1]);
	g_free(want);
	g_free(path);
	for (int i = 0; i < 2; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * --prune-block-hashes drops every block row, compacts, and reports the size
 * it measured after closing the hashfile: in WAL mode the VACUUM reaches the
 * main file only at the checkpoint the close does, so a size taken before it
 * claimed "0 B freed" after reclaiming most of the file (#160). A second run
 * has nothing to drop.
 */
MU_TEST(test_report_prune_block_hashes_measures_after_closing) {
	char dir[PATH_MAX], *path, *want, *tail;
	struct dbhandle *db = rp_hashfile(dir, "prune.db", &path);
	char *out[3], *err[3];
	struct stat before, after;
	struct capture c;
	int ret[3];
	int64_t one;

	rp_blocks(db, rp_file(db, "/data/a", 1, 4096, 1), 2000);
	one = rp_file(db, "/data/b", 2, 4096, 2);
	dbfile_close_handle(db);
	if (stat(path, &before))
		abort();

	capture_start(&c);
	ret[0] = prune_block_hashes(path);
	capture_stop(&c, &out[0], &err[0]);
	if (stat(path, &after))
		abort();
	capture_start(&c);
	ret[1] = prune_block_hashes(path);
	capture_stop(&c, &out[1], &err[1]);

	db = dbfile_open_handle(path);
	rp_blocks(db, one, 1);
	dbfile_close_handle(db);
	capture_start(&c);
	ret[2] = prune_block_hashes(path);
	capture_stop(&c, &out[2], &err[2]);
	scratch_remove(dir);

	mu_assert_int_eq(0, ret[0]);
	mu_check(after.st_size < before.st_size);
	want = g_strdup_printf(
		 "Dropped 2000 block hashes; compacting ... done\n"
		 "Hashfile %s -> ", human_size((uint64_t)before.st_size));
	mu_check(!strncmp(out[0], want, strlen(want)));
	tail = g_strdup_printf(" -> %s (%s freed)\n"
		 "Note: a later --dedupe-options=partial run will re-hash the "
		 "tree to rebuild them.\n",
		 human_size((uint64_t)after.st_size),
		 human_size((uint64_t)(before.st_size - after.st_size)));
	mu_check(strstr(out[0], tail));
	mu_assert_string_eq("", err[0]);
	g_free(want);
	g_free(tail);
	g_free(path);

	mu_assert_int_eq(0, ret[1]);
	mu_assert_string_eq("No block hashes stored; nothing to prune.\n",
			    out[1]);
	mu_assert_int_eq(0, ret[2]);
	mu_check(!strncmp(out[2], "Dropped 1 block hash; compacting ... done\n",
			  strlen("Dropped 1 block hash; compacting ... done\n")));
	for (int i = 0; i < 3; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * The scan summary's skip lines (#145): the error buckets on one line even
 * without -v, the read-only subvolumes on their own, the config-driven
 * buckets only with -v. One string, so the live block redraws once (#179).
 */
MU_TEST(test_report_scan_skips_error_buckets_always_the_rest_with_v) {
	uint64_t skips[SCAN_SKIP__COUNT] = {0};
	uint64_t none[SCAN_SKIP__COUNT] = {0};
	const struct layout_copy_stats no_copies = {0};
	const struct layout_copy_stats copies = { .files = 2,
						  .bytes = 3ull << 20 };
	int saved_v = verbose;
	char *out[4], *err[4];
	struct capture c;
	const char *want_quiet =
		"  Skipped        2 permission denied, 1 path too long "
		"(rerun with -v for detail)\n"
		"  Snapshots      1 read-only subvolume skipped "
		"(--skip-readonly-subvols)\n";
	const char *want_v_tail =
		"  Not scanned    4 excluded, 1 not a regular file\n";

	skips[SCAN_SKIP_PERMISSION] = 2;
	skips[SCAN_SKIP_PATH_TOO_LONG] = 1;
	skips[SCAN_SKIP_READONLY_SUBVOL] = 1;
	skips[SCAN_SKIP_EXCLUDED] = 4;
	skips[SCAN_SKIP_NOT_REGULAR] = 1;

	verbose = 0;
	capture_start(&c);
	report_scan_skips(skips, &no_copies);
	capture_stop(&c, &out[0], &err[0]);
	verbose = 1;
	capture_start(&c);
	report_scan_skips(skips, &no_copies);
	capture_stop(&c, &out[1], &err[1]);
	verbose = 0;
	capture_start(&c);
	report_scan_skips(none, &no_copies);
	capture_stop(&c, &out[2], &err[2]);
	capture_start(&c);
	report_scan_skips(none, &copies);
	capture_stop(&c, &out[3], &err[3]);
	verbose = saved_v;

	mu_assert_string_eq(want_quiet, out[0]);
	mu_check(!strncmp(out[1], want_quiet, strlen(want_quiet)));
	mu_assert_string_eq(want_v_tail, out[1] + strlen(want_quiet));
	mu_assert_string_eq("", out[2]);
	/* The colours are off: stdout is captured, not a terminal. */
	mu_assert_string_eq("  Same layout    2 files matched an already-hashed "
			    "layout (3.0 MiB not read)\n", out[3]);
	for (int i = 0; i < 4; i++) {
		mu_assert_string_eq("", err[i]);
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * A scan that commits after every statement a report runs: one hashed file, a
 * copy of /data/c, and one run whose files_scanned is the number of runs then
 * recorded. rp_meddle_open() is SQLite's auto extension, called for every
 * connection opened while it is registered, so it reaches the one the report
 * opens for itself; the scan's own is open before.
 */
static struct dbhandle *rp_scan;
static unsigned int rp_commits;

static int rp_meddle(unsigned int type [[maybe_unused]],
		     void *ctx [[maybe_unused]], void *stmt [[maybe_unused]],
		     void *ns [[maybe_unused]])
{
	struct run_record rec = { .ts = 3000, .reclaimed = 1000 };
	char name[32];

	rp_commits++;
	snprintf(name, sizeof(name), "/new/%u", rp_commits);
	rp_file(rp_scan, name, 100 + rp_commits, 1000, 3);
	rec.files_scanned = 2 + rp_commits;
	if (dbfile_record_run(rp_scan, &rec))
		abort();
	return 0;
}

static int rp_meddle_open(sqlite3 *db, char **err [[maybe_unused]],
			  const void *api [[maybe_unused]])
{
	return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, rp_meddle, NULL);
}

/* The number after `key` in a report, or -1. */
static long long rp_num(const char *out, const char *key)
{
	const char *p = strstr(out, key);

	return p ? strtoll(p + strlen(key), NULL, 10) : -1;
}

/*
 * The figures of one report are one snapshot, whatever commits meanwhile: read
 * by a statement each, --json reported more files hashed than tracked. rp_fill()
 * leaves 4 files, 3 hashed, 2 in a group, and 2 runs of 150 bytes; `k` commits
 * later all of them have moved by k, or by 1000 k bytes.
 */
MU_TEST(test_report_figures_are_one_snapshot_while_a_scan_commits) {
	void (*ext)(void) = (void (*)(void))rp_meddle_open;
	int (*const report[3])(char *) = {
		print_metrics_json, print_hashfile_stats, print_hashfile_history,
	};
	char dir[PATH_MAX], *path, *out[3], *err[3];
	unsigned int commits[3];
	const char *newest;
	struct capture c;
	int ret[3];
	long long k;

	for (int i = 0; i < 3; i++) {
		rp_scan = rp_hashfile(dir, "busy.db", &path);
		rp_fill(rp_scan);
		rp_commits = 0;
		sqlite3_auto_extension(ext);
		capture_start(&c);
		ret[i] = report[i](path);
		capture_stop(&c, &out[i], &err[i]);
		sqlite3_cancel_auto_extension(ext);
		commits[i] = rp_commits;
		dbfile_close_handle(rp_scan);
		scratch_remove(dir);
		g_free(path);
	}

	for (int i = 0; i < 3; i++) {
		mu_assert_int_eq(0, ret[i]);
		mu_assert_string_eq("", err[i]);
		mu_check(commits[i] > 2);	/* or nothing was tested */
	}

	k = rp_num(out[0], "\"files_tracked\": ") - 4;
	mu_check(k > 0);
	mu_check(rp_num(out[0], "\"files_hashed\": ") == 3 + k);
	mu_check(rp_num(out[0], "\"logical_bytes\": ") == 13288 + 1000 * k);
	mu_check(rp_num(out[0], "\"dup_files\": ") == 3 + k);
	mu_check(rp_num(out[0], "\"runs\": ") == 2 + k);
	mu_check(rp_num(out[0], "\"reclaimed_total_bytes\": ") == 150 + 1000 * k);

	k = rp_num(out[1], "  tracked ") - 4;
	mu_check(k > 0);
	mu_check(rp_num(out[1], "  hashed ") == 3 + k);
	mu_check(rp_num(out[1], "  files in groups ") == 3 + k);

	k = rp_num(out[2], "  (") - 2;		/* "since <date>  (N runs)" */
	mu_check(k > 0);
	newest = strstr(out[2], " 0.0s ");
	mu_check(newest != NULL);
	mu_check(rp_num(newest, " 0.0s ") == 2 + k);

	for (int i = 0; i < 3; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * A report reads everything, closes the hashfile and prints then: somebody
 * looking at a pager for an hour would otherwise keep a running scan from
 * reusing its WAL for as long.
 */
MU_TEST(test_report_the_hashfile_is_closed_before_the_first_line) {
	int (*const report[3])(char *) = {
		print_metrics_json, print_hashfile_stats, print_hashfile_history,
	};
	char dir[PATH_MAX], *path, *out[3], *err[3];
	struct dbhandle *db = rp_hashfile(dir, "paused.db", &path);
	struct capture c;
	off_t printed[3];
	int ret[3];

	rp_fill(db);
	rp_store_config(db, 1, 0);
	dbfile_close_handle(db);
	for (int i = 0; i < 3; i++) {
		rp_printed_at_close = -1;
		capture_start(&c);
		ret[i] = report[i](path);
		capture_stop(&c, &out[i], &err[i]);
		printed[i] = rp_printed_at_close;
	}
	scratch_remove(dir);
	g_free(path);

	for (int i = 0; i < 3; i++) {
		mu_assert_int_eq(0, ret[i]);
		mu_check(strlen(out[i]) > 0);
		mu_check(printed[i] == 0);
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * Fails the rp_fail_at'th statement of every connection opened while it is an
 * auto extension: SQLite calls the trace as the statement starts, and stops it
 * at its next look at the interrupt flag. One too short to look succeeds.
 */
static unsigned int rp_fail_at, rp_statements;

static int rp_fail(unsigned int type [[maybe_unused]], void *db,
		   void *stmt [[maybe_unused]], void *sql [[maybe_unused]])
{
	if (++rp_statements == rp_fail_at)
		sqlite3_interrupt(db);
	return 0;
}

static int rp_fail_open(sqlite3 *db, char **err [[maybe_unused]],
			const void *api [[maybe_unused]])
{
	return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, rp_fail, db);
}

/* The report without --stats' last section, which is about this run's time. */
static char *rp_figures(char *out)
{
	char *timing = strstr(out, "\ntiming\n");

	if (timing)
		*timing = '\0';
	return out;
}

/*
 * Whichever query of a report fails, it prints no figure and says why: a 0
 * for what could not be read reached the dashboard as "nothing tracked", with
 * exit 0. Each statement in turn is made to fail; `failed` counts the runs
 * that noticed, and every other run printed what an undisturbed one does.
 */
MU_TEST(test_report_a_query_that_fails_is_an_error_and_not_a_zero) {
	void (*ext)(void) = (void (*)(void))rp_fail_open;
	int (*const report[3])(char *) = {
		print_metrics_json, print_hashfile_stats, print_hashfile_history,
	};
	/* The queries of its own each report has; opening the hashfile and
	 * loading the stored config are more. */
	static const unsigned int queries[3] = { 8, 5, 3 };
	char dir[PATH_MAX], *path, *want, *out, *err;
	struct dbhandle *db = rp_hashfile(dir, "bad.db", &path);
	unsigned int failed[3] = {0}, wrong[3] = {0};
	struct capture c;
	int ret;

	rp_fill(db);
	rp_store_config(db, 1, 0);
	dbfile_close_handle(db);
	for (int i = 0; i < 3; i++) {
		capture_start(&c);
		if (report[i](path))
			abort();
		capture_stop(&c, &want, &err);
		g_free(err);
		rp_figures(want);
		rp_fail_at = 0;
		do {
			rp_fail_at++;
			rp_statements = 0;
			sqlite3_auto_extension(ext);
			capture_start(&c);
			ret = report[i](path);
			capture_stop(&c, &out, &err);
			sqlite3_cancel_auto_extension(ext);
			if (ret)
				failed[i]++;
			if (ret ? *out || !*err : strcmp(want, rp_figures(out)))
				wrong[i]++;
			g_free(out);
			g_free(err);
		} while (rp_statements >= rp_fail_at);
		g_free(want);
	}
	scratch_remove(dir);
	g_free(path);

	for (int i = 0; i < 3; i++) {
		mu_assert_int_eq(0, wrong[i]);
		mu_check(failed[i] >= queries[i]);
	}
}

/*
 * Printed to a full disk (/dev/full), the output is lost and stdout_lost()
 * says so. Into a pipe nobody reads (`oans ... | head`, with SIGPIPE ignored)
 * the write fails too, but nobody missed anything: false, and silent.
 */
MU_TEST(test_report_lost_output_is_noticed_but_not_a_gone_reader) {
	void (*saved)(int) = signal(SIGPIPE, SIG_IGN);
	int full = open("/dev/full", O_WRONLY), p[2];
	bool lost[3], failed[3];
	struct capture c;
	char *out, *err;

	if (full < 0 || pipe(p))
		abort();
	close(p[0]);
	capture_start(&c);
	for (int i = 0; i < 3; i++) {
		if (i)
			dup2(i == 1 ? p[1] : full, STDOUT_FILENO);
		printf("a report\n");
		lost[i] = stdout_lost();
		failed[i] = ferror(stdout);
		clearerr(stdout);
	}
	capture_stop(&c, &out, &err);
	close(full);
	close(p[1]);
	signal(SIGPIPE, saved);

	mu_check(!failed[0] && !lost[0]);
	mu_check(failed[1] && !lost[1]);
	mu_check(failed[2] && lost[2]);
	mu_assert_string_eq("a report\n", out);
	mu_assert_string_eq("Error: the output is incomplete, writing to "
			    "standard output failed\n", err);
	g_free(out);
	g_free(err);
}

/*
 * With stdin, stdout or stderr closed the next open() takes its number, and
 * what oans prints would go into that file. std_fds_claim() puts something
 * there that no write succeeds on, nor a read, whichever of them are closed;
 * and it leaves an open one alone.
 */
MU_TEST(test_report_a_closed_standard_fd_is_not_the_next_file_opened) {
	int saved[3], next[8];
	bool kept[8] = {0}, useless[8] = {0};
	char byte = 0;

	fflush(stdout);
	fflush(stderr);
	for (int fd = 0; fd < 3; fd++)
		saved[fd] = fcntl(fd, F_DUPFD, 10);
	for (int closed = 0; closed < 8; closed++) {
		struct stat was[3], is[3];

		for (int fd = 0; fd < 3; fd++) {
			dup2(saved[fd], fd);
			fstat(fd, &was[fd]);
		}
		for (int fd = 0; fd < 3; fd++)
			if (closed & (1 << fd))
				close(fd);
		std_fds_claim();
		next[closed] = open("/dev/null", O_RDWR);
		close(next[closed]);
		kept[closed] = useless[closed] = true;
		for (int fd = 0; fd < 3; fd++) {
			if (fstat(fd, &is[fd]))
				kept[closed] = false;
			else if (closed & (1 << fd))
				useless[closed] &= write(fd, "x", 1) < 0 &&
						   read(fd, &byte, 1) < 0;
			else
				kept[closed] &= was[fd].st_ino == is[fd].st_ino;
		}
	}
	for (int fd = 0; fd < 3; fd++) {
		dup2(saved[fd], fd);
		close(saved[fd]);
	}

	for (int closed = 0; closed < 8; closed++) {
		mu_check(next[closed] > STDERR_FILENO);
		mu_check(kept[closed] && useless[closed]);
	}
}
