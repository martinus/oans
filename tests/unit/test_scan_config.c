/*
 * The scan config a hashfile stores (scan_config.c): which options it
 * carries, how the replay hint spells them, the replay of a bare
 * `oans --hashfile=X` with its missing roots (#146), and the store.
 *
 * Compiled as part of tu_scan_config.c, which #includes the source:
 * apply_scan_config() and drop_missing_roots() are static. Every replay adds
 * the stored --exclude patterns to the exclude set, so each test frees it.
 */

/*
 * The stored scan config carries exactly the scan-shaping options. Every field
 * a value no other field has, and every destination starts out holding the
 * opposite of what the copy must put there, so a dropped or crossed copy
 * shows in both directions. The ones it does not carry (threads, -B, the
 * hashfile, --progress) stay as the command line set them, which is why
 * the thread options and -B still apply on a replay.
 */
MU_TEST(test_config_the_stored_scan_config_round_trips) {
	struct options from = {
		.run_dedupe = 1, .recurse_dirs = true, .skip_zeroes = true,
		.skip_readonly_subvols = true, .only_whole_files = true,
		.do_block_hash = true, .dedupe_same_file = false,
		.min_filesize = 4096, .max_filesize = 8192,
		.io_threads = 9, .walk_threads = 12, .hash_threads = 13,
		.dedupe_threads = 14, .search_threads = 10, .batch_size = 11,
	};
	/* The opposite of `from` in every field config_to_stored() writes. */
	struct scan_config sc = {
		.dedupe_same_file = 1, .min_filesize = 1, .max_filesize = 0,
	};
	struct options to = {
		.run_dedupe = 0, .dedupe_same_file = true,
		.min_filesize = 1, .max_filesize = 0,
		.io_threads = 3, .walk_threads = 6, .hash_threads = 7,
		.dedupe_threads = 8, .search_threads = 4, .batch_size = 5,
		.hashfile = "h.db", .progress_json = true,
	};

	config_to_stored(&from, &sc);
	mu_assert_int_eq(1, sc.run_dedupe);
	mu_assert_int_eq(1, sc.recurse);
	mu_assert_int_eq(1, sc.skip_zeroes);
	mu_assert_int_eq(1, sc.skip_readonly_subvols);
	mu_assert_int_eq(1, sc.only_whole_files);
	mu_assert_int_eq(1, sc.do_block_hash);
	mu_assert_int_eq(0, sc.dedupe_same_file);
	mu_check(sc.min_filesize == 4096);
	mu_check(sc.max_filesize == 8192);

	config_from_stored(&to, &sc);
	mu_assert_int_eq(1, to.run_dedupe);
	mu_check(to.recurse_dirs);
	mu_check(to.skip_zeroes);
	mu_check(to.skip_readonly_subvols);
	mu_check(to.only_whole_files);
	mu_check(to.do_block_hash);
	mu_check(!to.dedupe_same_file);
	mu_check(to.min_filesize == 4096);
	mu_check(to.max_filesize == 8192);
	mu_assert_int_eq(3, to.io_threads);
	mu_assert_int_eq(6, to.walk_threads);
	mu_assert_int_eq(7, to.hash_threads);
	mu_assert_int_eq(8, to.dedupe_threads);
	mu_assert_int_eq(4, to.search_threads);
	mu_assert_int_eq(5, to.batch_size);
	mu_assert_string_eq("h.db", to.hashfile);
	mu_check(to.progress_json);

	/* And back the other way, every flag the other way round, so a copy
	 * stuck at a constant fails one of the two directions. `from` holds
	 * the opposite of the stored values, and so does `sc` again before it
	 * is written. */
	memset(&sc, 0, sizeof(sc));
	sc.dedupe_same_file = 1;
	sc.min_filesize = 5;
	sc.max_filesize = 6;
	config_from_stored(&from, &sc);
	mu_assert_int_eq(0, from.run_dedupe);
	mu_check(!from.recurse_dirs);
	mu_check(!from.skip_zeroes);
	mu_check(!from.skip_readonly_subvols);
	mu_check(!from.only_whole_files);
	mu_check(!from.do_block_hash);
	mu_check(from.dedupe_same_file);
	mu_check(from.min_filesize == 5);
	mu_check(from.max_filesize == 6);
	sc = (struct scan_config) {
		.run_dedupe = 1, .recurse = 1, .skip_zeroes = 1,
		.skip_readonly_subvols = 1, .only_whole_files = 1,
		.do_block_hash = 1, .dedupe_same_file = 0,
		.min_filesize = 4096, .max_filesize = 8192,
	};
	config_to_stored(&from, &sc);
	mu_assert_int_eq(0, sc.run_dedupe);
	mu_assert_int_eq(0, sc.recurse);
	mu_assert_int_eq(0, sc.skip_zeroes);
	mu_assert_int_eq(0, sc.skip_readonly_subvols);
	mu_assert_int_eq(0, sc.only_whole_files);
	mu_assert_int_eq(0, sc.do_block_hash);
	mu_assert_int_eq(1, sc.dedupe_same_file);
	mu_check(sc.min_filesize == 5);
	mu_check(sc.max_filesize == 6);
}

static char *sc_str(struct scan_config sc)
{
	return scan_config_options_str(&sc);
}

static bool sc_is(char *got, const char *want)
{
	bool same = strcmp(got, want) == 0;

	if (!same)
		printf("\ngot \"%s\" want \"%s\"\n", got, want);
	free(got);
	return same;
}

/*
 * The replay hint's options, one stored setting at a time against the
 * defaults (dedupe_same_file on, min_filesize 1), so a lost setting or a
 * crossed spelling shows: the printed command stores its own config, so a
 * dropped setting is erased by running it (#285).
 */
MU_TEST(test_scan_config_options_spell_each_stored_setting) {
	const struct scan_config d = { .dedupe_same_file = 1,
				       .min_filesize = 1 };
	struct scan_config s;

	mu_check(sc_is(sc_str(d), "(defaults)"));
	s = d; s.recurse = 1;
	mu_check(sc_is(sc_str(s), "-r"));
	s = d; s.run_dedupe = 1;
	mu_check(sc_is(sc_str(s), "-d"));
	s = d; s.skip_zeroes = 1;
	mu_check(sc_is(sc_str(s), "--skip-zeroes"));
	s = d; s.skip_readonly_subvols = 1;
	mu_check(sc_is(sc_str(s), "--skip-readonly-subvols"));
	s = d; s.min_filesize = 2;
	mu_check(sc_is(sc_str(s), "--min-filesize=2"));
	s = d; s.min_filesize = 0;
	mu_check(sc_is(sc_str(s), "(defaults)"));
	s = d; s.max_filesize = 8192;
	mu_check(sc_is(sc_str(s), "--max-filesize=8192"));
	s = d; s.only_whole_files = 1;
	mu_check(sc_is(sc_str(s), "--dedupe-options=only_whole_files"));
	s = d; s.do_block_hash = 1;
	mu_check(sc_is(sc_str(s), "--dedupe-options=partial"));
	s = d; s.dedupe_same_file = 0;
	mu_check(sc_is(sc_str(s), "--dedupe-options=nosame"));
	s = (struct scan_config) {
		.recurse = 1, .run_dedupe = 1, .skip_zeroes = 1,
		.skip_readonly_subvols = 1, .min_filesize = 4096,
		.max_filesize = 8192, .only_whole_files = 1,
		.do_block_hash = 1, .dedupe_same_file = 0,
	};
	mu_check(sc_is(sc_str(s), "-r -d --skip-zeroes --skip-readonly-subvols "
			"--min-filesize=4096 --max-filesize=8192 "
			"--dedupe-options=only_whole_files,partial,nosame"));
}

/* A heap-owned roots array, as dbfile_load_scan_config() hands one over. */
static void sc_roots(struct scan_config *sc, const char *const *roots, int n)
{
	sc->roots = calloc((size_t)n, sizeof(*sc->roots));
	if (!sc->roots)
		abort();
	for (int i = 0; i < n; i++)
		sc->roots[i] = strdup(roots[i]);
	sc->nroots = n;
}

/*
 * A replayed root that is gone is warned about, counted and dropped, the rest
 * kept in order (#146): the count is what makes the run exit 2, so a timer
 * that lost one share to an unmount does not narrow every run while exiting
 * 0. The array is compacted and nroots shrunk, so scan_config_free() frees
 * each survivor once. With every root gone, none survives.
 */
MU_TEST(test_scan_config_missing_roots_are_dropped_and_counted) {
	char dir[PATH_MAX], a_buf[PATH_MAX], b_buf[PATH_MAX];
	char *a, *b, *gone, *also_gone, *want;
	struct scan_config sc = {0}, all_gone = {0};
	int live, dropped = -1, live2, dropped2 = -1;
	char *out[2], *err[2];
	struct capture c;

	scratch_make(dir, "scancfg");
	scratch_file(dir, "a", 1, 'a', a_buf);
	scratch_file(dir, "b", 1, 'b', b_buf);
	a = g_strdup(a_buf);
	b = g_strdup(b_buf);
	gone = g_strdup_printf("%s/gone\x1b[2J", dir);
	also_gone = g_strdup_printf("%s/also", dir);
	want = g_strdup_printf("Warning: stored path \"%s/gone\\x1b[2J\" no "
			       "longer exists, skipping.\n", dir);
	{
		const char *const r[] = { a, gone, b };
		const char *const g[] = { gone, also_gone };

		sc_roots(&sc, r, 3);
		sc_roots(&all_gone, g, 2);
	}

	capture_start(&c);
	live = drop_missing_roots(&sc, &dropped);
	capture_stop(&c, &out[0], &err[0]);
	capture_start(&c);
	live2 = drop_missing_roots(&all_gone, &dropped2);
	capture_stop(&c, &out[1], &err[1]);
	scratch_remove(dir);

	mu_assert_int_eq(2, live);
	mu_assert_int_eq(1, dropped);
	mu_assert_int_eq(2, sc.nroots);
	mu_assert_string_eq(a, sc.roots[0]);
	mu_assert_string_eq(b, sc.roots[1]);
	mu_assert_string_eq(want, err[0]);
	mu_assert_string_eq("", out[0]);

	mu_assert_int_eq(0, live2);
	mu_assert_int_eq(2, dropped2);
	mu_assert_int_eq(0, all_gone.nroots);
	scan_config_free(&sc);
	scan_config_free(&all_gone);
	g_free(a);
	g_free(b);
	g_free(gone);
	g_free(also_gone);
	g_free(want);
	for (int i = 0; i < 2; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * A stored config without -d replays as a hash-only job, which looks like a
 * healthy one forever (#169), so the replay says so with the command that
 * fixes it - carrying every stored setting, the excludes shell-quoted and
 * the roots escaped and quoted (#285). With -d stored it says nothing. The
 * options land in the run's config either way.
 */
MU_TEST(test_scan_config_a_replay_without_d_prints_the_whole_command) {
	char *roots[] = { "/data/x", "/r\x1bX" };
	char *excludes[] = { "*.tmp", "a b" };
	struct scan_config sc = {
		.recurse = 1, .min_filesize = 4096, .dedupe_same_file = 1,
		.roots = roots, .nroots = 2,
		.excludes = excludes, .nexcludes = 2,
	};
	struct options o = { .hashfile = "/h.db", .dedupe_same_file = true,
			     .min_filesize = 1 };
	struct options o_d = { .hashfile = "/h.db" };
	char *out[2], *err[2];
	bool excluded, excluded_spaced;
	struct capture c;
	int ret[2];

	exclude_free();
	capture_start(&c);
	ret[0] = apply_scan_config(&o, &sc);
	capture_stop(&c, &out[0], &err[0]);
	exclude_compile();
	excluded = is_excluded("/data/x/f.tmp", false);
	excluded_spaced = is_excluded("/data/x/a b", false);
	exclude_free();
	sc.run_dedupe = 1;
	capture_start(&c);
	ret[1] = apply_scan_config(&o_d, &sc);
	capture_stop(&c, &out[1], &err[1]);
	exclude_free();

	mu_assert_int_eq(0, ret[0]);
	mu_assert_string_eq("", out[0]);
	mu_assert_string_eq(
		"WARNING: the stored configuration for /h.db has no -d, so this "
		"run will hash but not deduplicate.\n"
		"         Re-run once with -d and the paths to update it:\n"
		"           oans -r -d --min-filesize=4096 --hashfile=/h.db "
		"--exclude='*.tmp' --exclude='a b' '/data/x' '/r\\x1bX'\n",
		err[0]);
	mu_check(o.recurse_dirs);
	mu_check(o.min_filesize == 4096);
	mu_assert_int_eq(0, o.run_dedupe);
	mu_check(excluded);
	mu_check(excluded_spaced);

	mu_assert_int_eq(0, ret[1]);
	mu_assert_string_eq("", out[1]);
	mu_assert_string_eq("", err[1]);
	mu_assert_int_eq(1, o_d.run_dedupe);
	for (int i = 0; i < 2; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/* A stored pattern that no longer parses stops the replay: this is the
 * unattended path, and scanning a wider tree than the job was set up for
 * would go unseen. */
MU_TEST(test_scan_config_a_stored_pattern_that_no_longer_parses_stops) {
	char *excludes[] = { "*.ok", "[" };
	struct scan_config sc = { .run_dedupe = 1, .excludes = excludes,
				  .nexcludes = 2 };
	struct options o = { .hashfile = "/h.db" };
	struct capture c;
	char *out, *err;
	int ret;

	exclude_free();
	capture_start(&c);
	ret = apply_scan_config(&o, &sc);
	capture_stop(&c, &out, &err);
	exclude_free();

	mu_assert_int_eq(1, ret);
	mu_assert_string_eq("", out);
	mu_check(strstr(err, "Error: stored --exclude pattern from a previous "
			     "run is no longer valid; re-run with the paths "
			     "and options to update it.\n"));
	g_free(out);
	g_free(err);
}

/*
 * The store and the replay, round trip on a hashfile: roots canonicalised as
 * the scan does (a root that cannot be is warned about, not dropped
 * silently, since the replay would never cover it), the options and
 * excludes carried; then a replay once every stored root is gone refuses,
 * because scanning nothing lets the prune wipe the hashfile (#146); and a
 * hashfile with nothing stored refuses with the command that records it.
 */
MU_TEST(test_scan_config_store_then_replay) {
	char dir[PATH_MAX], *path, *root, *root_dotted, *missing, *empty_path;
	char *want, *roots[2];
	char *excludes[] = { "*.o" };
	struct run_request req = {
		.opts = { .run_dedupe = 1, .recurse_dirs = true,
			  .min_filesize = 2048, .dedupe_same_file = true },
		.excludes = excludes, .nexcludes = 1,
	};
	struct options o = {0}, o_gone = {0}, o_empty = {0};
	struct scan_config replay = {0}, gone = {0}, none = {0};
	int ret[3], dropped = -1, dropped_gone = -1, dropped_none = -1;
	int saved_q = quiet;
	char *out[4], *err[4];
	struct dbhandle *db;
	struct capture c;

	scratch_make(dir, "scancfg");
	root = g_strdup_printf("%s/root", dir);
	root_dotted = g_strdup_printf("%s/./root", dir);
	missing = g_strdup_printf("%s/missing", dir);
	path = g_strdup_printf("%s/h.db", dir);
	empty_path = g_strdup_printf("%s/empty.db", dir);
	roots[0] = root_dotted;
	roots[1] = missing;
	o.hashfile = o_gone.hashfile = path;
	o_empty.hashfile = empty_path;
	if (mkdir(root, 0755))
		abort();
	req.opts.hashfile = path;
	quiet = 0;

	db = dbfile_open_handle(path);
	capture_start(&c);
	persist_scan_config(&req, db, roots, 2);
	capture_stop(&c, &out[0], &err[0]);

	exclude_free();
	capture_start(&c);
	ret[0] = replay_scan_config(db, &o, &replay, &dropped);
	capture_stop(&c, &out[1], &err[1]);
	exclude_free();

	if (rmdir(root))
		abort();
	capture_start(&c);
	ret[1] = replay_scan_config(db, &o_gone, &gone, &dropped_gone);
	capture_stop(&c, &out[2], &err[2]);
	exclude_free();
	dbfile_close_handle(db);

	db = dbfile_open_handle(empty_path);
	capture_start(&c);
	ret[2] = replay_scan_config(db, &o_empty, &none, &dropped_none);
	capture_stop(&c, &out[3], &err[3]);
	exclude_free();
	dbfile_close_handle(db);
	quiet = saved_q;
	scratch_remove(dir);

	want = g_strdup_printf("Warning: not storing root \"%s\" in the "
		 "hashfile: %s. A later replay of this hashfile will not cover "
		 "it.\n", missing, strerror(ENOENT));
	mu_assert_string_eq("", out[0]);
	mu_assert_string_eq(want, err[0]);

	mu_assert_int_eq(0, ret[0]);
	mu_assert_int_eq(0, dropped);
	mu_assert_int_eq(1, replay.nroots);
	mu_assert_string_eq(root, replay.roots[0]);
	mu_assert_int_eq(1, replay.nexcludes);
	mu_assert_string_eq("*.o", replay.excludes[0]);
	mu_assert_int_eq(1, o.run_dedupe);
	mu_check(o.recurse_dirs);
	mu_check(o.min_filesize == 2048);
	mu_check(o.dedupe_same_file);
	mu_assert_string_eq("Replaying stored scan of 1 path from the "
			    "hashfile.\n", out[1]);
	mu_assert_string_eq("", err[1]);

	mu_assert_int_eq(1, ret[1]);
	mu_assert_int_eq(1, dropped_gone);
	mu_assert_string_eq("", out[2]);
	g_free(want);
	want = g_strdup_printf("Warning: stored path \"%s\" no longer "
		 "exists, skipping.\nError: none of the stored paths exist; "
		 "refusing to run (this would prune the whole hashfile).\n",
		 root);
	mu_assert_string_eq(want, err[2]);

	mu_assert_int_eq(1, ret[2]);
	mu_assert_string_eq("", out[3]);
	g_free(want);
	want = g_strdup_printf("Error: no files given and the hashfile "
		 "has no stored scan configuration to replay.\nRun once with "
		 "the paths to record it, e.g.:\n  oans -dr --hashfile=%s "
		 "<dir>...\n", empty_path);
	mu_assert_string_eq(want, err[3]);
	scan_config_free(&replay);
	scan_config_free(&gone);
	scan_config_free(&none);
	g_free(want);
	g_free(root);
	g_free(root_dotted);
	g_free(missing);
	g_free(path);
	g_free(empty_path);
	for (int i = 0; i < 4; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * The replay's three outcomes through replay_scan_config() itself, on a
 * hashfile whose stored root exists, so only the case under test can stop
 * it. A stored --exclude that no longer parses stops the run before any root
 * is looked at: run anyway, it scans a wider tree than the job was set up
 * for. A config it cannot read (a table gone) stops it with that reason
 * alone. A good one answers 0 with the root, printing nothing under -q.
 */
MU_TEST(test_scan_config_a_replay_stops_on_what_it_cannot_apply) {
	char dir[PATH_MAX], *path, *root, *roots[1];
	char *excludes[] = { "*.ok", "[" };
	const char *refusal = "Error: could not read the stored scan "
			      "configuration; refusing to replay it.\n";
	struct scan_config stored = {
		.run_dedupe = 1, .recurse = 1, .dedupe_same_file = 1,
		.min_filesize = 1, .roots = roots, .nroots = 1,
		.excludes = excludes, .nexcludes = 2,
	};
	struct options o[3] = { 0 };
	struct scan_config replay[3] = { 0 };
	int ret[3], dropped[3] = { -1, -1, -1 };
	int saved_q = quiet;
	char *out[3], *err[3];
	struct dbhandle *db;
	struct capture c;
	size_t len;

	scratch_make(dir, "replay");
	root = g_strdup_printf("%s/root", dir);
	path = g_strdup_printf("%s/h.db", dir);
	if (mkdir(root, 0755))
		abort();
	roots[0] = root;
	for (int i = 0; i < 3; i++)
		o[i].hashfile = path;
	db = dbfile_open_handle(path);
	if (!db || dbfile_store_scan_config(db, &stored))
		abort();
	quiet = 0;

	exclude_free();
	capture_start(&c);
	ret[0] = replay_scan_config(db, &o[0], &replay[0], &dropped[0]);
	capture_stop(&c, &out[0], &err[0]);
	exclude_free();

	stored.nexcludes = 1;		/* only "*.ok" */
	if (dbfile_store_scan_config(db, &stored))
		abort();
	quiet = 1;
	capture_start(&c);
	ret[2] = replay_scan_config(db, &o[2], &replay[2], &dropped[2]);
	capture_stop(&c, &out[2], &err[2]);
	exclude_free();
	quiet = 0;

	exec(db, "DROP TABLE scan_excludes");
	capture_start(&c);
	ret[1] = replay_scan_config(db, &o[1], &replay[1], &dropped[1]);
	capture_stop(&c, &out[1], &err[1]);
	exclude_free();
	dbfile_close_handle(db);
	quiet = saved_q;
	scratch_remove(dir);

	mu_assert_int_eq(1, ret[0]);
	mu_assert_string_eq("", out[0]);
	mu_check(strstr(err[0], "Error: stored --exclude pattern from a "
			"previous run is no longer valid"));
	mu_assert_int_eq(-1, dropped[0]);	/* stopped before the roots */

	mu_assert_int_eq(1, ret[1]);
	mu_assert_string_eq("", out[1]);
	len = strlen(err[1]);
	mu_check(len >= strlen(refusal));
	/* The reason is the last thing said: nothing went on to the roots. */
	mu_assert_string_eq(refusal, err[1] + len - strlen(refusal));
	mu_assert_int_eq(-1, dropped[1]);
	mu_assert_int_eq(0, replay[1].nroots);

	mu_assert_int_eq(0, ret[2]);
	mu_assert_string_eq("", out[2]);
	mu_assert_string_eq("", err[2]);
	mu_assert_int_eq(0, dropped[2]);
	mu_assert_int_eq(1, replay[2].nroots);
	mu_assert_string_eq(root, replay[2].roots[0]);
	mu_assert_int_eq(1, o[2].run_dedupe);
	mu_check(o[2].recurse_dirs);

	for (int i = 0; i < 3; i++) {
		scan_config_free(&replay[i]);
		g_free(out[i]);
		g_free(err[i]);
	}
	g_free(root);
	g_free(path);
}

/*
 * The question asked before the hashfile is opened, which may rebuild it: yes
 * in silence with a stored configuration, no with the reason without one or
 * with one that cannot be read.
 */
MU_TEST(test_scan_config_can_replay_asks_before_the_open) {
	char dir[PATH_MAX], *path, *want, *out[3], *err[3];
	struct scan_config sc = { .recurse = 1 };
	struct dbhandle *db;
	struct capture c;
	bool can[3];

	scratch_make(dir, "canreplay");
	path = g_strdup_printf("%s/h.db", dir);
	for (int i = 0; i < 3; i++) {
		db = dbfile_open_handle(path);
		if (!db || (i == 1 && dbfile_store_scan_config(db, &sc)))
			abort();
		if (i == 2)
			exec(db, "drop table scan_roots");
		dbfile_close_handle(db);
		capture_start(&c);
		can[i] = can_replay(path);
		capture_stop(&c, &out[i], &err[i]);
	}
	scratch_remove(dir);
	want = g_strdup_printf("  oans -dr --hashfile=%s <dir>...\n", path);

	mu_check(!can[0]);
	mu_check(g_str_has_prefix(err[0], "Error: no files given and the "
				  "hashfile has no stored scan configuration"));
	mu_check(g_str_has_suffix(err[0], want));
	mu_check(can[1]);
	mu_assert_string_eq("", err[1]);
	mu_check(!can[2]);
	mu_check(g_str_has_suffix(err[2], "Error: could not read the stored "
			"scan configuration; refusing to replay it.\n"));
	for (int i = 0; i < 3; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
	g_free(want);
	g_free(path);
}
