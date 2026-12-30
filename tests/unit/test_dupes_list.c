/*
 * The report of a run without -d (dupes_list.c). Tests that compare it with the
 * dedupe phase's producer are in test_dedupe_stream.c, in the same translation
 * unit (tu_dedupe_stream.c); what the whole report prints is
 * test_dedupe_driver.c's.
 */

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
		const struct pass_starts at = pass_starts(&new_config, &cfg);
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
		ret = report_whole_files(db, &at, 1, 1024);
		if (!cases[i].only_whole_files)
			ret |= report_window(db, 0, 1, &at);
		capture_stop(&c, &out, &err);
		mu_assert_int_eq(cases[i].table ? -1 : 0, ret);
		mu_check(!strstr(err, "the list is incomplete") ==
			 !cases[i].table);
		g_free(out);
		g_free(err);
	}
}
