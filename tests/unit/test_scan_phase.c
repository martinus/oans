/*
 * The scan phase (scan_phase.c): what it answers and counts. The walk itself is
 * test_scan_walk.c's; the prune is tested through process_duplicates()
 * (test_dedupe_driver.c).
 *
 * Compiled as part of tu_scan_phase.c, which #includes the source: files_done()
 * is static.
 */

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
	/* Its files would be above what a stopped pass is done with. */
	dd.config.dedupe_seq = 5;
	dd.config.unfinished.hi = 9;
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
	mu_assert_int_eq(9, (int)fs.top_seq);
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
