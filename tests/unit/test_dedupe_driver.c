/*
 * What a run does after its scan (dedupe_driver.c), through
 * process_duplicates(): the prune, what is counted and loaded, the report's
 * output, and the failures that end the run. The producer is
 * test_dedupe_stream.c's, the watermark test_dedupe_marks.c's.
 */

#include "progress_int.h"

static int dd_connect_deny_min(sqlite3 *db, char **err, const void *api)
{
	(void)err, (void)api;
	return sqlite3_set_authorizer(db, deny_function, "min");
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
		dd.config.dedupe_seq = dd.config.extent_seq = 4;
		if (dbfile_sync_config(db, &dd.config))
			abort();
		quiet = 0;
		capture_start(&c);
		/* The dedupe phase reads through a handle of its own. */
		sqlite3_set_authorizer(db->db, deny_function, "min");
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
		stored[dedupe] = dd_stored(db).extent_seq;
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
 * A hashfile that cannot say which generation is the highest: the run fails
 * before the progress block begins, the watermark stays, and the next run
 * dedupes the files. It read as "no file at all", and the run exited 0 with
 * nothing deduped (#470).
 */
MU_TEST(test_dedupe_driver_an_unknown_highest_generation_fails_the_run) {
	char dir[PATH_MAX], f[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024, .hashfile = path,
			       .run_dedupe = true, .dedupe_threads = 1 };
	struct dedupe_report report = {0};
	struct filescan fs = {0};
	unsigned int stored, known;
	bool said;
	struct capture c;
	int ret;

	scratch_file(dir, "f", 8192, 'a', f);
	put_row(db, f, 1, 0, 8192, 9);
	dd.config.dedupe_seq = 4;
	if (dbfile_sync_config(db, &dd.config))
		abort();
	capture_start(&c);
	sqlite3_set_authorizer(db->db, deny_function, "max");
	ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	sqlite3_set_authorizer(db->db, NULL, NULL);
	capture_stop(&c, &out, &err);
	said = strstr(err, "which files are new since the last dedupe") != NULL;
	stored = dd_stored(db).dedupe_seq;
	known = dd.config.dedupe_seq;
	free_all_filerecs();
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);
	g_free(out);
	g_free(err);

	mu_check(ret != 0);
	mu_check(said);
	mu_assert_int_eq(4, (int)stored);
	mu_assert_int_eq(4, (int)known);
}

/*
 * The files to try again that cannot be stored are a failed write of the
 * phase: the run fails, and the watermark in the file stays below them. A group
 * whose target was replaced is one to try again.
 */
MU_TEST(test_dedupe_driver_retries_that_cannot_be_stored_fail_the_run) {
	char dir[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024, .hashfile = path,
			       .run_dedupe = true, .dedupe_threads = 1 };
	struct dedupe_report report = {0};
	struct filescan fs = {0};
	struct capture c;
	unsigned int stored;
	bool said;
	int ret;

	for (int i = 0; i < 3; i++) {
		char name[2] = { (char)('a' + i), 0 };

		dd_dupe(db, dir, name, 1, 9, i ? 2 : 1);
	}
	/* The target, which has the fewest extents, was replaced. */
	exec(db, "update files set ino = ino + 1000 where nr_extents = 1");
	dd.config.dedupe_seq = 4;
	if (dbfile_sync_config(db, &dd.config))
		abort();
	exec(db, "create trigger t before update of dedupe_seq on files "
		 "begin select raise(abort, 'full'); end");
	capture_start(&c);
	ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &out, &err);
	said = strstr(err, "a write to the hashfile failed while") != NULL;
	stored = dd_stored(db).dedupe_seq;
	free_all_filerecs();
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);
	g_free(out);
	g_free(err);

	mu_check(ret != 0);
	mu_check(said);
	mu_assert_int_eq(4, (int)stored);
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
 * What process_duplicates() does with a root a replay found away: its rows
 * stay, one line says how many and why, and other deleted files go as ever. A
 * root with no row is not mentioned.
 */
MU_TEST(test_dedupe_driver_the_rows_of_a_root_that_is_away_stay) {
	char dir[PATH_MAX], *path, *want;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .hashfile = path, .batch_size = 1024 };
	struct dedupe_report report = {0};
	struct filescan fs = {0};
	int saved_q = quiet, ret;
	struct capture c;
	uint64_t left, left_other;
	char *out, *err;

	dd_file(db, "/oans-away/m\x1b/a", 1, 4096, 1);
	dd_file(db, "/oans-away/m\x1b/b", 2, 4096, 1);
	dd_file(db, "/oans-gone/c", 3, 4096, 1);
	dd_file(db, "/oans-gone2/d", 4, 4096, 1);
	prune_keep_add(&dd.away, "/oans-away/m\x1b", false);
	prune_keep_add(&dd.away, "/oans-gone", true);
	prune_keep_add(&dd.away, "/oans-unknown", true);
	quiet = 1;
	capture_start(&c);
	ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &out, &err);
	quiet = saved_q;
	left = dbfile_query_u64(db->db, "select count(*) from files");
	left_other = dbfile_query_u64(db->db, "select count(*) from files "
				      "where filename = '/oans-gone2/d'");
	prune_keep_free(&dd.away);
	dbfile_close_handle(db);
	scratch_remove(dir);

	want = g_strdup("Warning: stored path \"/oans-away/m\\x1b\" is empty, "
			"but the hashfile holds 2 files of it. It is probably "
			"not mounted, so this run removes nothing of it; one "
			"that names the paths still there does.\n"
			"Warning: stored path \"/oans-gone\" is missing, "
			"but the hashfile holds 1 file of it. It is probably "
			"not mounted, so this run removes nothing of it; one "
			"that names the paths still there does.\n");
	mu_assert_int_eq(0, ret);
	mu_check(left == 3);
	mu_check(left_other == 0);
	mu_check(g_str_has_suffix(err, want));
	mu_check(!strstr(err, "oans-unknown"));
	g_free(want);
	g_free(path);
	g_free(out);
	g_free(err);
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
	unsigned long long filerecs;	/* most loaded at once */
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

	allocs_filerec.max = 0;
	capture_start(&c);
	r->ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &r->out, &r->err);

	quiet = saved_q;
	verbose = saved_v;
	r->filerecs = allocs_filerec.max;
	free_all_filerecs();
	r->rows = dbfile_query_u64(db->db, "select count(*) from files");
	r->indexes = dbfile_query_u64(db->db,
		"select count(*) from sqlite_master where type = 'index' "
		"and name in ('idx_blocks_digest', 'idx_extents_digest_len', "
		"'idx_files_groups')");
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(deleted);
	g_free(path);
}

/*
 * -q without -d prints nothing of the report, so the run stops after the
 * prune: it loads no group (which would make filerecs)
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
 * What the progress block shows of the work: the number of windows, and the
 * groups of whichever pass has some. With nothing left for any it does not even
 * ask.
 */
MU_TEST(test_dedupe_driver_the_work_is_counted_for_each_pass) {
	static const struct {
		unsigned int	files, extents;		/* the watermarks */
		bool		whole;			/* only_whole_files */
		unsigned int	windows, groups;
		unsigned int	hi;			/* a stopped pass */
		int		last;			/* up to this digest */
	} run[] = {
		{ 4, 4, false, 3, 1, 0, 0 },
		{ 4, 4, true, 0, 1, 0, 0 },
		{ 9, 4, false, 3, 0, 0, 0 },
		{ 9, 8, false, 1, 0, 0, 0 },
		{ 9, 5, false, 2, 0, 0, 0 },
		{ 9, 9, false, 0, 0, 0, 0 },
		{ 4, 9, false, 0, 1, 9, 0 },
		{ 4, 9, false, 0, 0, 9, 255 },
		{ 4, 9, false, 0, 1, 6, 255 },
	};
	unsigned int windows[ARRAY_SIZE(run)], groups[ARRAY_SIZE(run)];
	unsigned int last[ARRAY_SIZE(run)];

	for (unsigned int i = 0; i < ARRAY_SIZE(run); i++) {
		char dir[PATH_MAX], *path, *out, *err;
		struct dedupe_driver dd;
		struct dbhandle *db = dd_hashfile(&dd, dir, &path);
		struct options cfg = { .batch_size = 32 * 1024,
				       .hashfile = path,
				       .run_dedupe = true,
				       .only_whole_files = run[i].whole,
				       .dedupe_threads = 1 };
		struct dedupe_report report = {0};
		struct filescan fs = {0};
		struct capture c;

		dd_dupe(db, dir, "a", 1, 9, 1);
		dd_dupe(db, dir, "b", 1, 6, 1);
		dd.config.dedupe_seq = run[i].files;
		dd.config.extent_seq = run[i].extents;
		dd.config.unfinished = place_of(run[i].hi, run[i].last, 0);
		capture_start(&c);
		process_duplicates(&dd, &fs, &cfg, db, &report);
		capture_stop(&c, &out, &err);
		windows[i] = pstate.dd.batches;
		last[i] = pstate.dd.batch;
		groups[i] = (unsigned int)pstate.dd.estimate;
		free_all_filerecs();
		dbfile_close_handle(db);
		scratch_remove(dir);
		g_free(path);
		g_free(out);
		g_free(err);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(run); i++) {
		mu_assert_int_eq((int)run[i].windows, (int)windows[i]);
		/* Each time from 0: the whole-file pass counts none. */
		mu_assert_int_eq((int)run[i].windows, (int)last[i]);
		mu_assert_int_eq((int)run[i].groups, (int)groups[i]);
	}
}
