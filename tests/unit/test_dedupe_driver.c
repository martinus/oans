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

	dd.write_db = db;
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
 * A search worker that cannot open the hashfile leaves its file unsearched, so
 * the window counts as one whose load failed: the run exits 1 and the
 * watermark stays before it. Without -d the groups found are still printed, and
 * that the list is incomplete.
 * Registered ahead of
 * test_the_extent_search_driven_by_its_pool, whose threads keep a handle.
 */
MU_TEST(test_dedupe_driver_a_failed_search_is_a_failed_window) {
	char dir[PATH_MAX], *path, *out, *err, *rep_out, *rep_err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .do_block_hash = true };
	const struct search_params sp = {
		.nthreads = 1,
		.hashfile = "/nonexistent/h.db",
	};
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops sink;
	struct dedupe_phase phase = {0};
	struct dedupe_batch *batch;
	struct block_csum block = { .loff = 0 };
	struct extent_csum ext = { .loff = 0, .len = 8192 };
	int saved_q = quiet, reported;
	struct capture c;
	unsigned int stored;
	int64_t ids[2];

	digest_of(block.digest, 9);
	for (unsigned int i = 1; i <= 2; i++) {
		g_autofree char *name = g_strdup_printf("%s/f%u", dir, i);
		int64_t id = put_row(db, name, i, 0, 8192, 1);
		unsigned char d[DIGEST_LEN];

		ids[i - 1] = id;
		digest_of(d, i);
		if (dbfile_update_scanned_file(db, id, d, 0, 1) ||
		    dbfile_store_block_hashes(db, id, 1, &block))
			abort();
	}

	dd.write_db = db;
	dd.config.dedupe_seq = 0;
	sink = dedupe_sink_for_run(&hs, db, &cfg);
	extents_search_init(&sp);
	capture_start(&c);
	dedupe_phase_begin(&phase, dedupe_advance_seq, &dd, &dedupe_io_sys,
			   &sink, 1);
	batch = dedupe_begin_batch(&phase, 1);
	stream_search_blocks(&dd, db, false, &phase, batch, 0, 1);
	dedupe_seal_batch(&phase, batch);
	dedupe_phase_end(&phase);
	capture_stop(&c, &out, &err);

	/* The report, now with an extent the two files share. */
	digest_of(ext.digest, 10);
	for (unsigned int i = 0; i < 2; i++) {
		ext.poff = 1048576 * i;
		if (dbfile_store_extent_hashes(db, ids[i], 1, &ext))
			abort();
	}
	free_all_filerecs();
	quiet = 0;
	capture_start(&c);
	reported = report_duplicates(&cfg, db, 0, 1, 0);
	capture_stop(&c, &rep_out, &rep_err);
	quiet = saved_q;
	extents_search_free();
	dedupe_sink_hashfile_end(&hs);
	free_all_filerecs();
	stored = dd_stored_seq(db);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	mu_check(dd.load_failed_any);
	mu_assert_int_eq(0, (int)dd.load_failed_at);
	mu_assert_int_eq(0, (int)stored);
	mu_check(strstr(err, "Error searching the blocks of generations (0, 1]"));
	mu_assert_int_eq(-1, reported);
	mu_check(strstr(rep_err, "Couldn't open db file"));
	mu_check(strstr(rep_err, "(0, 1]; the list is incomplete"));
	mu_check(strstr(rep_out, "Showing 2 identical extents"));
	g_free(out);
	g_free(err);
	g_free(rep_out);
	g_free(rep_err);
}

/*
 * Without -d each load that fails makes the report say that it is incomplete,
 * and fail. The loads after it still run.
 */
MU_TEST(test_dedupe_driver_a_report_with_a_failed_load_fails) {
	static const struct {
		const char	*table;
		bool		only_whole_files;
	} cases[] = {
		{ "files", true },
		{ "extents", false },
		{ "blocks", false },
		{ NULL, false },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
		struct options cfg = {
			.do_block_hash = cases[i].table &&
					 !strcmp(cases[i].table, "blocks"),
			.only_whole_files = cases[i].only_whole_files,
		};
		char *out, *err;
		struct capture c;
		int ret;

		if (cases[i].table) {
			g_autofree char *sql = g_strdup_printf(
				"alter table %s rename to kept;"
				"create table %s (x integer)",
				cases[i].table, cases[i].table);

			exec(db, sql);
		}
		capture_start(&c);
		ret = report_duplicates(&cfg, db, 0, 1, 0);
		capture_stop(&c, &out, &err);
		mu_assert_int_eq(cases[i].table ? -1 : 0, ret);
		mu_check(!strstr(err, "the list is incomplete") ==
			 !cases[i].table);
		g_free(out);
		g_free(err);
	}
}
