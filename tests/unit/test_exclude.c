/*
 * The scan's --exclude set (src/exclude.c): what the walk asks of it. The
 * pattern syntax itself is test_glob.c's.
 *
 * Linked, not #included: reaches only exclude.h.
 */

MU_TEST(test_exclude_nothing_is_excluded_without_patterns) {
	exclude_free();
	exclude_compile();		/* no set: nothing to compile */
	mu_check(!is_excluded("/srv/a.iso", false));
	mu_check(!is_excluded("/srv/build", true));
	exclude_free();
}

MU_TEST(test_exclude_matches_the_added_patterns) {
	exclude_free();
	mu_check(add_exclude_pattern("*.iso") == 0);
	mu_check(add_exclude_pattern("build/") == 0);
	add_exclude_path("/h/db[1]");
	exclude_compile();

	mu_check(is_excluded("/srv/img/a.iso", false));
	mu_check(!is_excluded("/srv/img/a.iso.part", false));

	/* A trailing '/' is for directories only: the walk passes is_dir from
	 * the entry's own statx. */
	mu_check(is_excluded("/srv/src/build", true));
	mu_check(!is_excluded("/srv/src/build", false));

	/* A path oans adds itself is literal: its '[' is no class. */
	mu_check(is_excluded("/h/db[1]", false));
	mu_check(!is_excluded("/h/db1", false));

	exclude_free();
	/* Freed means gone, not just emptied of matches. */
	mu_check(!is_excluded("/srv/img/a.iso", false));
}

MU_TEST(test_exclude_a_bad_pattern_is_refused) {
	exclude_free();
	mu_check(add_exclude_pattern("[") != 0);
	exclude_free();
}
