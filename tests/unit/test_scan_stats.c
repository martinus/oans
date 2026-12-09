/*
 * The scan's skip counters (src/scan_stats.c).
 *
 * Linked, not #included: reaches only scan_stats.h. Each test counts into a
 * struct scan_stats of its own.
 */

MU_TEST(test_scan_stats_an_errno_lands_in_its_bucket) {
	struct scan_stats s = {0};
	uint64_t after[SCAN_SKIP__COUNT];

	filescan_count_errno_skip(&s, EACCES);
	filescan_count_errno_skip(&s, EPERM);
	filescan_count_errno_skip(&s, EIO);
	filescan_count_skip(&s, SCAN_SKIP_EXCLUDED);
	filescan_get_skips(&s, after);

	mu_check(after[SCAN_SKIP_PERMISSION] == 2);
	mu_check(after[SCAN_SKIP_UNREADABLE] == 1);
	mu_check(after[SCAN_SKIP_EXCLUDED] == 1);
	for (unsigned int i = 0; i < SCAN_SKIP__COUNT; i++)
		if (i != SCAN_SKIP_PERMISSION && i != SCAN_SKIP_UNREADABLE &&
		    i != SCAN_SKIP_EXCLUDED)
			mu_check(after[i] == 0);
}

MU_TEST(test_scan_stats_every_bucket_is_named_and_classed) {
	/* The keys are --json and run_history column names: present and
	 * distinct. The first four are problems, the rest configuration. */
	for (unsigned int i = 0; i < SCAN_SKIP__COUNT; i++) {
		mu_check(scan_skip_key(i) && *scan_skip_key(i));
		mu_check(scan_skip_desc(i) && *scan_skip_desc(i));
		mu_check(scan_skip_is_error(i) == (i <= SCAN_SKIP_UNSUPPORTED_FS));
		for (unsigned int j = 0; j < i; j++)
			mu_check(strcmp(scan_skip_key(i), scan_skip_key(j)));
	}
	mu_check(!strcmp(scan_skip_key(SCAN_SKIP_READONLY_SUBVOL),
			 "readonly_subvol"));
}

MU_TEST(test_scan_stats_the_eta_calibration_sums_per_file) {
	struct scan_stats s = {0};
	uint64_t o, h, f, b;

	scan_stats_add_hashed(&s, 10, 200, 4096);
	scan_stats_add_hashed(&s, 5, 100, 1);
	filescan_get_eta_calibration(&s, &o, &h, &f, &b);
	mu_check(o == 15 && h == 300);
	mu_check(f == 2 && b == 4097);
}

/*
 * The summary's totals, each from its own counter: what the consumer
 * examined, and what the csum workers hashed (the calibration's counts).
 */
MU_TEST(test_scan_stats_the_totals_count_examined_and_hashed_files) {
	struct scan_stats s = {0};
	struct scan_totals t;

	scan_stats_add_examined(&s, 100);
	scan_stats_add_examined(&s, 20);
	scan_stats_add_examined(&s, 3);
	scan_stats_add_hashed(&s, 10, 200, 4096);
	scan_stats_add_hashed(&s, 5, 100, 7);
	filescan_get_totals(&s, &t);
	mu_check(t.files == 3 && t.bytes == 123);
	mu_check(t.hashed_files == 2 && t.hashed_bytes == 4103);
}
