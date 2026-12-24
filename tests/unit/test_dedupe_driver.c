/*
 * The run's phases (dedupe_driver.c): the dedupe watermark and the report
 * path. The streaming dedupe phase itself is test_run_dedupe.c's, on the fake
 * filesystem; stream_duplicates() hands the phase the real system calls
 * (dedupe_io_sys), so the suite cannot drive it without a filesystem that
 * dedupes, and scan_files() starts the walk, which test_scan_walk.c covers.
 *
 * Compiled as part of tu_dedupe_driver.c, which #includes the source: the
 * watermark's callback and load_failed() are static.
 */

/* A hashfile in a fresh scratch directory, its config read as main() does. */
static struct dbhandle *dd_hashfile(struct dedupe_driver *dd, char *dir,
				    char **path)
{
	struct dbhandle *db;

	scratch_make(dir, "driver");
	*path = g_strdup_printf("%s/h.db", dir);
	db = dbfile_open_handle(*path);
	if (!db || dedupe_driver_load_config(dd, db))
		abort();
	return db;
}

static unsigned int dd_stored_seq(struct dbhandle *db)
{
	struct dbfile_config cfg;

	if (dbfile_get_config(db, &cfg))
		abort();
	return cfg.dedupe_seq;
}

/*
 * The watermark moves forward with each reaped batch and is stored, but never
 * past the lower bound of a window whose load failed (#288): those groups
 * were not all loaded, and a watermark past them leaves them unloaded until
 * their files change. On a first scan that bound is generation 0, which is
 * why the failure is a flag plus a value: a bound of 0 must still hold.
 */
MU_TEST(test_dedupe_driver_the_watermark_stops_at_a_failed_window) {
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	unsigned int seq[6], stored[6];
	unsigned int saved_bs = blocksize, stored_bs;
	struct dbfile_config cfg;
	struct dedupe_sink_hashfile hs = {0};

	dd.write_db = db;
	dd.sink = &hs;
	dd.config.dedupe_seq = 0;		/* a first scan */
	blocksize = 8192;

	dedupe_advance_seq(&dd, 5);
	seq[0] = dd.config.dedupe_seq;
	stored[0] = dd_stored_seq(db);
	if (dbfile_get_config(db, &cfg))
		abort();
	stored_bs = cfg.blocksize;

	load_failed(&dd, 7);
	dedupe_advance_seq(&dd, 9);
	seq[1] = dd.config.dedupe_seq;
	stored[1] = dd_stored_seq(db);

	load_failed(&dd, 8);		/* a later failure moves no bound */
	dedupe_advance_seq(&dd, 12);
	seq[2] = dd.config.dedupe_seq;
	stored[2] = dd_stored_seq(db);

	dedupe_advance_seq(&dd, 3);	/* and nothing moves it back */
	seq[3] = dd.config.dedupe_seq;

	/* A first scan whose first window failed. */
	dd.load_failed_any = false;
	dd.load_failed_at = 0;
	dd.config.dedupe_seq = 0;
	load_failed(&dd, 0);
	dedupe_advance_seq(&dd, 4);
	seq[4] = dd.config.dedupe_seq;
	stored[4] = dd_stored_seq(db);

	blocksize = saved_bs;
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	mu_assert_int_eq(5, (int)seq[0]);
	mu_assert_int_eq(5, (int)stored[0]);
	mu_assert_int_eq(8192, (int)stored_bs);
	mu_assert_int_eq(7, (int)seq[1]);
	mu_assert_int_eq(7, (int)stored[1]);
	mu_assert_int_eq(7, (int)seq[2]);
	mu_assert_int_eq(7, (int)stored[2]);
	mu_assert_int_eq(7, (int)seq[3]);
	mu_assert_int_eq(0, (int)seq[4]);
	mu_assert_int_eq(7, (int)stored[4]);	/* untouched since */
}

/*
 * After a failed write the watermark stays where it was, in memory and in the
 * file, for the rest of the phase: which generations lost rows is not known.
 * Its own write failing is such a failure too, and leaves the value it had.
 */
MU_TEST(test_dedupe_driver_the_watermark_stops_at_a_failed_write) {
	char dir[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct dedupe_sink_hashfile hs = {0};
	unsigned int seq[4], stored[4];
	bool failed[4];
	struct capture c;

	dd.write_db = db;
	dd.sink = &hs;
	capture_start(&c);
	for (unsigned int i = 0; i < 4; i++) {
		if (i == 1)
			exec(db, "create trigger t before insert on config "
				 "begin select raise(abort, 'full'); end");
		if (i == 2)		/* the disk has room again */
			exec(db, "drop trigger t");
		if (i == 3)
			hs.failed = false;
		dedupe_advance_seq(&dd, 5 + i);
		seq[i] = dd.config.dedupe_seq;
		stored[i] = dd_stored_seq(db);
		failed[i] = hs.failed;
	}
	capture_stop(&c, &out, &err);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);
	g_free(out);
	g_free(err);

	mu_assert_int_eq(5, (int)seq[0]);
	mu_assert_int_eq(5, (int)stored[0]);
	mu_check(!failed[0]);
	mu_assert_int_eq(5, (int)seq[1]);	/* its own write failed */
	mu_assert_int_eq(5, (int)stored[1]);
	mu_check(failed[1]);
	mu_assert_int_eq(5, (int)seq[2]);
	mu_assert_int_eq(5, (int)stored[2]);
	mu_assert_int_eq(8, (int)seq[3]);
	mu_assert_int_eq(8, (int)stored[3]);
}

/*
 * The windows keep their grid from the first on, and those without a file are
 * skipped: a hashfile whose highest generation is 2^31 - 1 has two million of
 * them at the default stride.
 */
MU_TEST(test_dedupe_driver_the_next_window_is_one_with_a_file) {
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	unsigned int max = 2000000000;
	/* From `from` on: the next window with a file, or none. */
	static const struct { unsigned int from; int ret; unsigned int lo, hi; }
		want[] = {
		{ 0, 1, 0, 10 },
		{ 10, 1, 20, 30 },
		{ 30, 1, 1999999990, 2000000000 },
		{ 2000000000, 0, 2000000000, 2000000000 },
		{ 2000000010, 0, 2000000010, 2000000010 },
		{ 3, 1, 3, 13 },		/* the grid is `from`'s */
		{ 13, 1, 23, 33 },
		{ 33, 1, 1999999993, 2000000000 },	/* cut off at max */
	};
	unsigned int lo[ARRAY_SIZE(want) + 1], hi[ARRAY_SIZE(want) + 1] = {0};
	int ret[ARRAY_SIZE(want) + 1];

	put_row(db, "/w/a", 1, 1, 4096, 10);
	put_row(db, "/w/b", 2, 1, 4096, 24);
	put_row(db, "/w/c", 3, 1, 4096, max);
	for (size_t i = 0; i < ARRAY_SIZE(want); i++) {
		hi[i] = want[i].from;
		ret[i] = next_window(db, max, 10, &lo[i], &hi[i]);
	}
	exec(db, "delete from files");
	ret[ARRAY_SIZE(want)] = next_window(db, max, 10, &lo[ARRAY_SIZE(want)],
					    &hi[ARRAY_SIZE(want)]);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	for (size_t i = 0; i < ARRAY_SIZE(want); i++) {
		mu_assert_int_eq(want[i].ret, ret[i]);
		mu_assert_int_eq((int)want[i].lo, (int)lo[i]);
		mu_assert_int_eq((int)want[i].hi, (int)hi[i]);
	}
	mu_assert_int_eq(0, ret[ARRAY_SIZE(want)]);	/* no file at all */
}

static int dd_connect_deny_min(sqlite3 *db, char **err, const void *api)
{
	(void)err, (void)api;
	return sqlite3_set_authorizer(db, deny_min, NULL);
}

/*
 * A hashfile that cannot say where the next window is ends the phase as a
 * failed load does: the run fails, and the watermark stays before the files it
 * did not get to. It read as "no more files", and the run exited 0.
 */
MU_TEST(test_dedupe_driver_a_lost_window_fails_the_run) {
	int ret[2];
	bool said[2], failed[2];
	unsigned int failed_at[2], stored[2];

	for (int dedupe = 0; dedupe < 2; dedupe++) {
		char dir[PATH_MAX], f[PATH_MAX], *path, *out, *err;
		struct dedupe_driver dd;
		struct dbhandle *db = dd_hashfile(&dd, dir, &path);
		struct options cfg = { .batch_size = 1024, .hashfile = path,
				       .run_dedupe = dedupe,
				       .dedupe_threads = 1 };
		struct dedupe_report report = {0};
		struct filescan fs = {0};
		int saved_q = quiet;
		struct capture c;

		scratch_file(dir, "f", 8192, 'a', f);
		put_row(db, f, 1, 0, 8192, 9);
		dd.config.dedupe_seq = 4;
		if (dbfile_sync_config(db, &dd.config))
			abort();
		quiet = 0;
		capture_start(&c);
		/* The dedupe phase reads through a handle of its own. */
		sqlite3_set_authorizer(db->db, deny_min, NULL);
		sqlite3_auto_extension((void (*)(void))dd_connect_deny_min);
		ret[dedupe] = process_duplicates(&dd, &fs, &cfg, db, &report);
		sqlite3_cancel_auto_extension(
			(void (*)(void))dd_connect_deny_min);
		sqlite3_set_authorizer(db->db, NULL, NULL);
		capture_stop(&c, &out, &err);
		quiet = saved_q;
		said[dedupe] = strstr(err, "Error: cannot tell which files are "
				      "left to check") != NULL;
		failed[dedupe] = dd.load_failed_any;
		failed_at[dedupe] = dd.load_failed_at;
		stored[dedupe] = dd_stored_seq(db);
		free_all_filerecs();
		dbfile_close_handle(db);
		scratch_remove(dir);
		g_free(path);
		g_free(out);
		g_free(err);
	}
	for (int i = 0; i < 2; i++) {
		mu_check(ret[i] != 0);
		mu_check(said[i]);
		mu_assert_int_eq(4, (int)stored[i]);
	}
	mu_check(failed[1]);
	mu_assert_int_eq(4, (int)failed_at[1]);
}

/*
 * A scan whose writer cannot open the hashfile - the disk filled up since the
 * run opened it - fails the run, before it starts a thread. It aborted.
 */
MU_TEST(test_dedupe_driver_a_scan_without_a_writer_fails) {
	char dir[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024 };
	struct filescan fs = {0};
	uint64_t scanned = 0, skips[SCAN_SKIP__COUNT] = {0};
	char *roots[] = { dir };
	struct capture c;
	int ret;

	cfg.hashfile = g_strdup_printf("%s/gone/h.db", dir);
	capture_start(&c);
	ret = scan_files(&dd, &fs, &cfg, false, roots, 1, db, &scanned, skips);
	capture_stop(&c, &out, &err);
	dbfile_close_handle(db);
	scratch_remove(dir);

	bool said = strstr(err, "Error: cannot open hashfile") != NULL;

	g_free(cfg.hashfile);
	g_free(path);
	g_free(out);
	g_free(err);
	mu_assert_int_eq(1, ret);
	mu_check(said);
}

/* A hashed file row of `size` bytes with whole-file digest `dig`'s. */
static void dd_file(struct dbhandle *db, const char *name, uint64_t ino,
		    uint64_t size, unsigned int dig)
{
	int64_t id = put_row(db, name, ino, 0, size, 1);
	unsigned char d[DIGEST_LEN];

	digest_of(d, dig);
	if (dbfile_update_scanned_file(db, id, d, 0, 1))
		abort();
}

/*
 * Without -d, process_duplicates() prunes the rows of files gone from disk
 * and prints the groups it would dedupe: two files with one digest are a
 * group, the deleted third copy is pruned before the load so it is not in
 * it, and a file with a digest of its own is in none. Nothing is deduped, so
 * the report, which only the dedupe phase fills, keeps what the caller put
 * there.
 */
MU_TEST(test_dedupe_driver_report_mode_prints_the_groups) {
	char dir[PATH_MAX], f1[PATH_MAX], f2[PATH_MAX], f3[PATH_MAX];
	char *path, *deleted, *want, *line1, *line2;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024, .dedupe_same_file = true };
	struct dedupe_report report = { .groups = 77, .reclaimed = 88 };
	struct filescan fs = {0};	/* no scan ran: the prune stat()s every row */
	int saved_q = quiet, saved_v = verbose, ret;
	struct capture c;
	char *out, *err;

	scratch_file(dir, "f1", 8192, 'a', f1);
	scratch_file(dir, "f2", 8192, 'a', f2);
	scratch_file(dir, "f3", 8192, 'b', f3);
	deleted = g_strdup_printf("%s/deleted", dir);
	cfg.hashfile = path;
	dd_file(db, f1, 1, 8192, 1);
	dd_file(db, f2, 2, 8192, 1);
	dd_file(db, deleted, 3, 8192, 1);
	dd_file(db, f3, 4, 8192, 4);
	quiet = 0;
	verbose = 0;

	capture_start(&c);
	ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &out, &err);

	free_all_filerecs();
	quiet = saved_q;
	verbose = saved_v;
	dbfile_close_handle(db);
	scratch_remove(dir);

	want = g_strdup_printf(
		 "Hashfile \"%s\" written\n"
		 "Pruned 1 deleted file from the hashfile\n"
		 "Simple read and compare of file data found 1 instances of "
		 "files that might benefit from deduplication.\n"
		 "Showing 2 identical files of length ", path);
	line1 = g_strdup_printf("\t\"%s\"\n", f1);
	line2 = g_strdup_printf("\t\"%s\"\n", f2);
	mu_assert_int_eq(0, ret);
	mu_check(!strncmp(out, want, strlen(want)));
	mu_check(strstr(out, "Start\t\tFilename\n"));
	mu_check(strstr(out, line1));
	mu_check(strstr(out, line2));
	mu_check(!strstr(out, f3));
	mu_check(!strstr(out, deleted));
	mu_assert_string_eq("", err);
	mu_check(report.groups == 77 && report.reclaimed == 88);
	g_free(want);
	g_free(line1);
	g_free(line2);
	g_free(deleted);
	g_free(path);
	g_free(out);
	g_free(err);
}

/* What a run without -d left behind, and what it printed. */
struct dd_quiet_run {
	int		ret;
	char		*out, *err;
	unsigned long long filerecs;	/* loaded and not yet freed */
	uint64_t	rows;		/* the files table after the prune */
	uint64_t	indexes;	/* search indexes in the hashfile */
};

/*
 * process_duplicates() without -d on two copies of one file plus the row of a
 * deleted third, under the given -q and -v.
 */
static void dd_quiet_run(int q, int v, struct dd_quiet_run *r)
{
	char dir[PATH_MAX], f1[PATH_MAX], f2[PATH_MAX], *path, *deleted;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024, .dedupe_same_file = true };
	struct dedupe_report report = {0};
	struct filescan fs = {0};
	int saved_q = quiet, saved_v = verbose;
	struct capture c;

	scratch_file(dir, "f1", 8192, 'a', f1);
	scratch_file(dir, "f2", 8192, 'a', f2);
	deleted = g_strdup_printf("%s/deleted", dir);
	cfg.hashfile = path;
	dd_file(db, f1, 1, 8192, 1);
	dd_file(db, f2, 2, 8192, 1);
	dd_file(db, deleted, 3, 8192, 1);
	quiet = q;
	verbose = v;

	capture_start(&c);
	r->ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &r->out, &r->err);

	quiet = saved_q;
	verbose = saved_v;
	r->filerecs = num_filerecs;
	free_all_filerecs();
	r->rows = dbfile_query_u64(db->db, "select count(*) from files");
	r->indexes = dbfile_query_u64(db->db,
		"select count(*) from sqlite_master where type = 'index' "
		"and name in ('idx_blocks_digest', 'idx_extents_digest_len', "
		"'idx_files_digest_size')");
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(deleted);
	g_free(path);
}

/*
 * -q without -d prints nothing of the report, so the run stops after the
 * prune: it loads no group (each window's filerecs would still be on the list)
 * and builds no search index, which only the loads use. The prune is the
 * hashfile's upkeep and still runs.
 */
MU_TEST(test_dedupe_driver_quiet_report_mode_loads_nothing) {
	struct dd_quiet_run r;

	dd_quiet_run(1, 0, &r);

	mu_assert_int_eq(0, r.ret);
	mu_assert_string_eq("", r.out);
	mu_assert_string_eq("", r.err);
	mu_check(r.rows == 2);		/* the deleted file's row is gone */
	mu_check(r.filerecs == 0);
	mu_check(r.indexes == 0);
	g_free(r.out);
	g_free(r.err);
}

/*
 * -q -v still prints the loads' -v lines, so it loads as a run without -q
 * does, and builds the indexes for it.
 */
MU_TEST(test_dedupe_driver_quiet_verbose_report_mode_still_loads) {
	struct dd_quiet_run r;

	dd_quiet_run(1, 1, &r);

	mu_assert_int_eq(0, r.ret);
	mu_check(strstr(r.out, "Loading identical files...\n") != NULL);
	mu_check(strstr(r.out, "Found 0 identical extents\n") != NULL);
	mu_check(!strstr(r.out, "Showing "));	/* -q: no table */
	mu_assert_string_eq("", r.err);
	mu_check(r.rows == 2);
	mu_check(r.filerecs == 2);		/* the group's two members */
	mu_check(r.indexes == 3);
	g_free(r.out);
	g_free(r.err);
}

/*
 * DUPEREMOVE_SCAN_STATS' dedupe line counts the write lock's takes between
 * the phase's begin and end only, times their holds in between and no longer,
 * and prints the sink's groups and commits. Off, it reads nothing.
 */
MU_TEST(test_dedupe_driver_scan_stats_count_the_phases_own_lock_takes) {
	struct dedupe_stats st = {0}, off = {0};
	struct dedupe_sink_hashfile hs = {
		.groups = 7, .commits = 3, .commit_ns = 2500000000ULL,
		.aged = 2,
	};
	struct dbfile_lock_holds h0, h1;
	struct capture c;
	char *out, *err;

	dbfile_lock();			/* before the phase: not its own */
	dbfile_unlock();
	dedupe_stats_begin(&st, true);
	for (int i = 0; i < 4; i++) {
		dbfile_lock();
		dbfile_unlock();
	}
	dedupe_stats_end(&st, &hs, true);
	dbfile_get_lock_holds(&h0);
	dbfile_lock();			/* after: no longer timed */
	dbfile_unlock();
	dbfile_get_lock_holds(&h1);

	dedupe_stats_begin(&off, false);
	dbfile_lock();
	dbfile_unlock();
	dedupe_stats_end(&off, &hs, false);

	capture_start(&c);
	dedupe_stats_print(&st);
	capture_stop(&c, &out, &err);

	mu_check(st.acquisitions == 4);
	mu_check(st.contended == 0 && st.wait_ns == 0);
	mu_check(st.holds.count == 4);
	mu_check(h1.count == h0.count);
	mu_check(off.acquisitions == 0 && off.holds.count == 0 &&
		 off.groups == 0);
	mu_assert_string_eq("", out);
	mu_check(g_str_has_prefix(err, "scan-stats: dedupe wall="));
	mu_check(strstr(err, "s groups=7 commits=3 (2.500s, 2 by age); "
			"write-lock acquisitions=4 contended=0 lock-wait=0.000s "
			"holds=4 held=") != NULL);
	g_free(out);
	g_free(err);
}

/*
 * The run's sink commits DEDUPE_COMMIT_GROUPS groups at a time, but in
 * partial mode each group by itself: its search threads open their handles
 * during the phase, and the open writes the config table, which a transaction
 * kept open across groups would refuse them.
 */
MU_TEST(test_dedupe_driver_partial_mode_commits_each_group) {
	struct options partial = { .do_block_hash = true };
	struct options plain = { .do_block_hash = false };
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops ops;
	unsigned int partial_groups, plain_groups;
	struct dbhandle *db = dbfile_open_handle(NULL);

	if (!db)
		abort();
	ops = dedupe_sink_for_run(&hs, db, &partial);
	partial_groups = hs.max_groups;
	dedupe_sink_hashfile_end(&hs);
	ops = dedupe_sink_for_run(&hs, db, &plain);
	plain_groups = hs.max_groups;
	mu_check(ops.arg == &hs && ops.commit_group && ops.flush);
	dedupe_sink_hashfile_end(&hs);
	dbfile_close_handle(db);

	mu_assert_int_eq(1, (int)partial_groups);
	mu_assert_int_eq(DEDUPE_COMMIT_GROUPS, (int)plain_groups);
}

/*
 * The done event's file count: what was queued, or for a scan cut short the
 * files that got their hashes. It said all of them were scanned.
 */
MU_TEST(test_dedupe_driver_a_scan_cut_short_counts_the_files_it_hashed) {
	const struct scan_totals scan = { .files = 50, .hashed_files = 7 };
	const struct layout_copy_stats copied = { .files = 3, .bytes = 11 };

	mu_check(files_done(40, &scan, &copied, false) == 40);
	mu_check(files_done(40, &scan, &copied, true) == 10);
}
