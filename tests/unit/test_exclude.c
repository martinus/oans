/*
 * The scan's --exclude set (src/exclude.c): what the walk asks of it. The
 * pattern syntax itself is test_glob.c's.
 *
 * Compiled as part of tu_exclude.c, which #includes the source.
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

/*
 * A pattern can hold any byte: a replayed one comes out of the hashfile, and
 * the shell hands over whatever a file name had. No message about one puts its
 * escape sequences on the terminal.
 */
MU_TEST(test_exclude_messages_escape_the_pattern) {
	char *out, *err;
	struct capture c;
	int saved_v = verbose, bad;

	exclude_free();
	verbose = 1;
	capture_start(&c);
	add_exclude_pattern("e\033c");
	bad = add_exclude_pattern("bad\033[");
	exclude_compile();
	is_excluded("/srv/e\033c", false);
	exclude_free();
	add_exclude_pattern("n\033c");
	exclude_compile();
	filescan_report_excludes();
	capture_stop(&c, &out, &err);
	verbose = saved_v;
	exclude_free();

	mu_assert_int_eq(1, bad);
	mu_check(!strchr(out, '\033'));
	mu_check(!strchr(err, '\033'));
	/* Each message was printed, and names its pattern. */
	mu_check(strstr(out, "Adding exclude pattern: e") != NULL);
	mu_check(strstr(out, "Excluding: /srv/e") != NULL);
	mu_check(strstr(out, "(matches e") != NULL);
	mu_check(strstr(err, "Error: ") != NULL);
	mu_check(strstr(err, "--exclude pattern \"n") != NULL);
	g_free(out);
	g_free(err);
}
