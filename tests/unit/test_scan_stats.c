/*
 * The scan's skip counters (src/scan_stats.c).
 *
 * Linked, not #included: reaches only scan_stats.h. The counters are global
 * and other tests bump them, so these assert on differences.
 */

MU_TEST(test_scan_stats_an_errno_lands_in_its_bucket) {
	uint64_t before[SCAN_SKIP__COUNT], after[SCAN_SKIP__COUNT];

	filescan_get_skips(before);
	filescan_count_errno_skip(EACCES);
	filescan_count_errno_skip(EPERM);
	filescan_count_errno_skip(EIO);
	filescan_count_skip(SCAN_SKIP_EXCLUDED);
	filescan_get_skips(after);

	mu_check(after[SCAN_SKIP_PERMISSION] - before[SCAN_SKIP_PERMISSION] == 2);
	mu_check(after[SCAN_SKIP_UNREADABLE] - before[SCAN_SKIP_UNREADABLE] == 1);
	mu_check(after[SCAN_SKIP_EXCLUDED] - before[SCAN_SKIP_EXCLUDED] == 1);
	for (unsigned int i = 0; i < SCAN_SKIP__COUNT; i++)
		if (i != SCAN_SKIP_PERMISSION && i != SCAN_SKIP_UNREADABLE &&
		    i != SCAN_SKIP_EXCLUDED)
			mu_check(after[i] == before[i]);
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
	uint64_t o0, h0, f0, b0, o1, h1, f1, b1;

	filescan_get_eta_calibration(&o0, &h0, &f0, &b0);
	scan_stats_add_hashed(10, 200, 4096);
	scan_stats_add_hashed(5, 100, 1);
	filescan_get_eta_calibration(&o1, &h1, &f1, &b1);
	mu_check(o1 - o0 == 15 && h1 - h0 == 300);
	mu_check(f1 - f0 == 2 && b1 - b0 == 4097);
}
