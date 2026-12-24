/*
 * --exclude matching, in .gitignore syntax.
 *
 * Compiled as part of tu_glob.c, which is where the sources these tests reach
 * into are #included.
 */
static bool gs_hit(const char *pattern, const char *path, bool is_dir)
{
	char *err = NULL;
	struct glob_set *gs = glob_set_new();
	bool r;

	if (glob_set_add(gs, pattern, &err)) {
		fprintf(stderr, "glob pattern \"%s\" rejected: %s\n", pattern, err);
		abort();
	}
	glob_set_compile(gs);
	r = glob_set_match(gs, path, is_dir, NULL);
	glob_set_free(gs);
	return r;
}

MU_TEST(test_glob_basename) {
	/* The #147 case: a bare name matches at any depth. Under the old
	 * full-path fnmatch these all silently matched nothing. */
	mu_check(gs_hit("@eaDir", "/srv/media/@eaDir", true));
	mu_check(gs_hit("@eaDir", "/srv/a/b/c/@eaDir", true));
	mu_check(gs_hit("node_modules", "/home/u/p/node_modules", true));
	/* ...but only whole components. */
	mu_check(!gs_hit("@eaDir", "/srv/media/@eaDirectory", true));
	mu_check(!gs_hit("@eaDir", "/srv/media/x@eaDir", true));
	mu_check(!gs_hit("node_modules", "/home/u/node_modules_old", true));

	mu_check(gs_hit("*.iso", "/data/img/x.iso", false));
	mu_check(!gs_hit("*.iso", "/data/img/x.iso.part", false));
}

MU_TEST(test_glob_anchored_vs_any_depth) {
	/* Leading '/' anchors at the filesystem root. */
	mu_check(gs_hit("/srv/media/cache*", "/srv/media/cache1", false));
	mu_check(!gs_hit("/srv/media/cache*", "/other/srv/media/cache1", false));

	/* An interior '/' matches at any depth. */
	mu_check(gs_hit("Steam/temp", "/data/Steam/temp", true));
	mu_check(gs_hit("Steam/temp", "/home/u/games/Steam/temp", true));
	mu_check(!gs_hit("Steam/temp", "/data/Steamx/temp", true));
}

MU_TEST(test_glob_wildcards_respect_separators) {
	/* '*' must not cross a '/'. */
	mu_check(gs_hit("/a/*", "/a/b", false));
	mu_check(!gs_hit("/a/*", "/a/b/c", false));

	/* '**' does cross. */
	mu_check(gs_hit("/a/**/t", "/a/t", false));
	mu_check(gs_hit("/a/**/t", "/a/b/t", false));
	mu_check(gs_hit("/a/**/t", "/a/b/c/d/t", false));

	/* '?' is exactly one non-separator. */
	mu_check(gs_hit("a?.txt", "/x/ab.txt", false));
	mu_check(!gs_hit("a?.txt", "/x/abc.txt", false));
	mu_check(!gs_hit("a?.txt", "/x/a/.txt", false));
}

/*
 * `**` not followed by a separator, which is a different branch of
 * glob_to_regex from the `**\/` above and had no test at all - the mutation
 * sweep found nine survivors on those two lines.
 *
 * It is also where this implementation and gitignore disagree, so these cases
 * are as much a record of the disagreement as a check on it. glob.h states two
 * rules that collide - a pattern with no '/' is a basename rule, and `**`
 * crosses directory boundaries - and here the second wins. git resolves it the
 * other way: in gitignore `**` is only special as a whole path component, and
 * inside one it means `*`. Nobody writes `node**` on purpose and the
 * difference only ever excludes more than was asked for, so what is pinned
 * here is what the code does, not what it arguably should.
 */
MU_TEST(test_glob_double_star_without_a_separator) {
	/* Trailing: everything below the named directory, and the directory
	 * itself only if something follows the stars. */
	mu_check(gs_hit("/a/**", "/a/b", false));
	mu_check(gs_hit("/a/**", "/a/b/c/d", false));

	/* Interior, inside one component: the stars cross '/' where a single
	 * '*' would not. This is the divergence from gitignore. */
	mu_check(gs_hit("/a**z", "/ab/cd/z", false));
	mu_check(!gs_hit("/a*z", "/ab/cd/z", false));

	/* And so a bare pattern with '**' stops being purely a basename rule:
	 * it matches through the separator on the left. */
	mu_check(gs_hit("a**", "/a/bbc", false));
	mu_check(!gs_hit("a**", "/bbc", false));

	/* Three or more stars are the same as two - the run is counted, not
	 * matched pairwise. */
	mu_check(gs_hit("/a/***/t", "/a/b/c/t", false));
}

/*
 * A backslash escapes the next character, so a pattern can name a file that
 * has a metacharacter in it. One line of glob_to_regex, no test, and nine
 * surviving mutants on it - including the `i + 1 < len` bound, whose failure
 * is a read one past the end of the pattern.
 */
MU_TEST(test_glob_backslash_escapes) {
	/* An escaped wildcard is a literal, and stops being a wildcard. */
	mu_check(gs_hit("a\\*b", "/x/a*b", false));
	mu_check(!gs_hit("a\\*b", "/x/axxb", false));

	/* Same for the other metacharacters, so a real name gets named. */
	mu_check(gs_hit("a\\?b", "/x/a?b", false));
	mu_check(!gs_hit("a\\?b", "/x/azb", false));
	mu_check(gs_hit("db\\[1].hash", "/var/db[1].hash", false));

	/* The escape consumes exactly one character; what follows is ordinary
	 * again. */
	mu_check(gs_hit("a\\**b", "/x/a*zzb", false));

	/* A trailing backslash has nothing to escape. It must be treated as a
	 * literal rather than reaching past the end of the pattern for a
	 * character that is not there. */
	mu_check(gs_hit("a\\", "/x/a\\", false));
	mu_check(!gs_hit("a\\", "/x/ab", false));
}

MU_TEST(test_glob_character_classes) {
	mu_check(gs_hit("f[0-9].log", "/x/f3.log", false));
	mu_check(!gs_hit("f[0-9].log", "/x/fx.log", false));
	mu_check(gs_hit("f[!0-9].log", "/x/fx.log", false));
	mu_check(!gs_hit("f[!0-9].log", "/x/f3.log", false));
	mu_check(gs_hit("f[abc].log", "/x/fb.log", false));

	/* A '.' in the pattern is a literal, not "any character". */
	mu_check(!gs_hit("a.txt", "/x/axtxt", false));
}

/*
 * #283: a class never matches the separator, negated or not - gitignore
 * matches names, and '/' is never part of one. POSIX classes are PCRE2 syntax
 * too, and used to be mangled into a class of the characters "[:digt".
 */
MU_TEST(test_glob_a_class_is_one_name_character) {
	mu_check(!gs_hit("a[!b]c", "/x/a/c", false));
	mu_check(gs_hit("a[!b]c", "/x/axc", false));
	mu_check(!gs_hit("a[/]c", "/x/a/c", false));
	mu_check(gs_hit("[[:digit:]]x", "/d/5x", false));
	mu_check(!gs_hit("[[:digit:]]x", "/d/ax", false));
	mu_check(gs_hit("f[[:alpha:]0-9]", "/d/f7", false));
}

/*
 * #283: a name that is not valid UTF-8 - old Latin-1 names on a NAS - is
 * matched over bytes. In the UTF-8 regex no wildcard crossed such a byte, so
 * the exclude silently did not apply. A valid UTF-8 name still takes `?` as
 * one character.
 */
MU_TEST(test_glob_a_name_that_is_not_utf8_is_matched) {
	mu_check(gs_hit("*.iso", "/d/caf\xe9.iso", false));
	mu_check(gs_hit("/vol/*/cache", "/vol/\xe9/cache", true));
	mu_check(gs_hit("/vol/**/cache", "/vol/\xe9/x/cache", true));
	mu_check(gs_hit("?.txt", "/vol/\xe9.txt", false));
	mu_check(!gs_hit("?.txt", "/vol/\xe9\xe9.txt", false));

	mu_check(gs_hit("?.txt", "/vol/\xc3\xa9.txt", false));	/* é */
	mu_check(!gs_hit("??.txt", "/vol/\xc3\xa9.txt", false));
}

/*
 * #283: `**` and the any-depth prefix cross a newline in a name, so a crafted
 * name cannot step out from under an exclude; and `$` is the end of the path,
 * not the spot before a trailing newline.
 */
MU_TEST(test_glob_a_newline_in_a_name_is_just_a_character) {
	mu_check(gs_hit("/data/private/**", "/data/private/a\nb", false));
	mu_check(gs_hit("Steam/temp", "/data/x\ny/Steam/temp", true));
	mu_check(gs_hit("foo", "/d/foo", false));
	mu_check(!gs_hit("foo", "/d/foo\n", false));
}

MU_TEST(test_glob_directory_only) {
	/* A trailing '/' restricts the pattern to directories. */
	mu_check(gs_hit("cache/", "/a/cache", true));
	mu_check(!gs_hit("cache/", "/a/cache", false));
	/* Without it, either kind matches. */
	mu_check(gs_hit("cache", "/a/cache", true));
	mu_check(gs_hit("cache", "/a/cache", false));
}

MU_TEST(test_glob_literal_paths_are_not_globs) {
	/* An exact path oans excludes on the user's behalf must match itself
	 * even when it contains regex/glob metacharacters. */
	struct glob_set *gs = glob_set_new();

	glob_set_add_literal(gs, "/tmp/h[1].db");
	glob_set_compile(gs);
	mu_check(glob_set_match(gs, "/tmp/h[1].db", false, NULL));
	mu_check(!glob_set_match(gs, "/tmp/h1.db", false, NULL));
	glob_set_free(gs);
}

MU_TEST(test_glob_reports_matching_pattern_and_counts) {
	char *err = NULL;
	struct glob_set *gs = glob_set_new();
	const char *which = NULL, *pat = NULL;
	bool unmatched = true;

	mu_check(glob_set_add(gs, "*.log", &err) == 0);
	mu_check(glob_set_add(gs, "@eaDir", &err) == 0);
	glob_set_compile(gs);

	mu_check(glob_set_match(gs, "/a/b/x.log", false, &which));
	mu_check(which && strcmp(which, "*.log") == 0);

	mu_check(glob_set_match(gs, "/a/@eaDir", true, &which));
	mu_check(which && strcmp(which, "@eaDir") == 0);

	/* Per-pattern flags back the "matched nothing" warning (#147). */
	mu_check(glob_set_stat(gs, 0, &pat, &unmatched) && !unmatched);
	mu_check(glob_set_stat(gs, 1, &pat, &unmatched) && !unmatched);
	mu_check(!glob_set_stat(gs, 2, &pat, &unmatched));
	glob_set_free(gs);
}

/*
 * Inside a class a backslash escapes the next character, as gitignore has it.
 * It used to be a literal backslash, so `[a\-z]` was the range `\`..`z` and
 * `[\]]` a backslash followed by a stray ']'.
 */
MU_TEST(test_glob_a_backslash_in_a_class_escapes) {
	mu_check(gs_hit("f[a\\-z]", "/x/f-", false));
	mu_check(gs_hit("f[a\\-z]", "/x/fz", false));
	mu_check(!gs_hit("f[a\\-z]", "/x/fb", false));
	mu_check(!gs_hit("f[a\\-z]", "/x/f_", false));	/* in \..z */

	mu_check(gs_hit("f[\\]]", "/x/f]", false));
	mu_check(!gs_hit("f[\\]]", "/x/f\\]", false));
	mu_check(gs_hit("f[!\\]]", "/x/fa", false));
	mu_check(!gs_hit("f[!\\]]", "/x/f]", false));

	/* An escaped backslash is one; an escaped letter is just the letter,
	 * not a PCRE2 escape such as \d. */
	mu_check(gs_hit("f[\\\\]", "/x/f\\", false));
	mu_check(gs_hit("f[\\d]", "/x/fd", false));
	mu_check(!gs_hit("f[\\d]", "/x/f5", false));
	mu_check(gs_hit("f[\\[]", "/x/f[", false));
}

/*
 * The same pattern given twice is one pattern: replayed from the hashfile and
 * repeated on the command line, or naming the hashfile oans already excludes.
 * As two, only the first was credited with a match and the second drew a
 * "matched nothing" warning.
 */
MU_TEST(test_glob_a_repeated_pattern_is_one_pattern) {
	char *err = NULL;
	const char *pat = NULL;
	bool unmatched = true;
	struct glob_set *gs = glob_set_new();

	mu_check(glob_set_add(gs, "*.log", &err) == 0);
	mu_check(glob_set_add(gs, "*.log", &err) == 0);
	glob_set_compile(gs);
	mu_check(glob_set_match(gs, "/a/x.log", false, NULL));
	mu_check(glob_set_stat(gs, 0, &pat, &unmatched) && !unmatched);
	mu_check(!glob_set_stat(gs, 1, &pat, &unmatched));
	glob_set_free(gs);

	/* A user pattern naming an internal literal, in either order. */
	for (int user_first = 0; user_first < 2; user_first++) {
		gs = glob_set_new();
		if (user_first)
			mu_check(glob_set_add(gs, "/d/h.db", &err) == 0);
		glob_set_add_literal(gs, "/d/h.db");
		if (!user_first)
			mu_check(glob_set_add(gs, "/d/h.db", &err) == 0);
		glob_set_compile(gs);
		mu_check(glob_set_match(gs, "/d/h.db", false, NULL));
		mu_check(glob_set_stat(gs, 0, &pat, &unmatched));
		mu_assert_string_eq("/d/h.db", pat);
		mu_check(!unmatched);
		mu_check(!glob_set_stat(gs, 1, &pat, &unmatched));
		glob_set_free(gs);
	}
}

/*
 * Every pattern that matches a path counts as having matched, not only the
 * one the path is reported under: the second of two overlapping patterns drew
 * a false "matched nothing" warning. A literal among them does not hide the
 * rest either, a directory pattern stays uncounted on a file, and the first
 * in add order is the one named.
 */
MU_TEST(test_glob_every_matching_pattern_counts) {
	static const char *const pats[] = {
		"*.iso", "x.iso", "cache/", "/d/x.iso", "y*",
	};
	static const bool want[] = { true, true, false, true, false };
	struct glob_set *gs = glob_set_new();
	const char *which = NULL, *which_after = NULL;
	bool file, dir, cache_unmatched, unmatched[ARRAY_SIZE(pats)];
	char *err = NULL;

	for (size_t i = 0; i < ARRAY_SIZE(pats); i++)
		mu_check(glob_set_add(gs, pats[i], &err) == 0);
	glob_set_compile(gs);
	file = glob_set_match(gs, "/d/x.iso", false, NULL);
	for (unsigned int i = 0; i < ARRAY_SIZE(pats); i++) {
		const char *pat;

		mu_check(glob_set_stat(gs, i, &pat, &unmatched[i]));
	}
	/* The path is reported under its first pattern the second time too,
	 * when the others are marked already. */
	mu_check(glob_set_match(gs, "/e/x.iso", false, &which));
	mu_check(glob_set_match(gs, "/f/x.iso", false, &which_after));
	dir = glob_set_match(gs, "/d/cache", true, NULL);
	mu_check(glob_set_stat(gs, 2, &(const char *){ NULL }, &cache_unmatched));

	mu_check(file);
	for (size_t i = 0; i < ARRAY_SIZE(pats); i++)
		mu_check(unmatched[i] == !want[i]);
	mu_assert_string_eq("*.iso", which);
	mu_assert_string_eq("*.iso", which_after);
	mu_check(dir);
	mu_check(!cache_unmatched);
	glob_set_free(gs);
}

/*
 * The search for the other patterns that match an excluded path ends once it
 * has cost OVERLAP_TRIES_MAX: a pattern that never matches was tried on every such
 * path. The path is excluded as before, and a pattern then passed over is not
 * said to have matched nothing, where one before the hit was still tried.
 */
MU_TEST(test_glob_the_search_for_overlapping_patterns_ends) {
	static const char *const pats[] = { "typo1", "*.o", "typo2", "x*" };
	bool within[ARRAY_SIZE(pats)], past[ARRAY_SIZE(pats)], hit = true;
	struct glob_set *gs = glob_set_new();
	const char *pat, *which = NULL;
	unsigned int start = OVERLAP_TRIES_MAX - 3, tries, tries_after;
	char *err = NULL;

	for (size_t i = 0; i < ARRAY_SIZE(pats); i++)
		mu_check(glob_set_add(gs, pats[i], &err) == 0);
	glob_set_compile(gs);
	/* Two tries for each path, typo2 and x*, so the second runs over. */
	gs->tries = start;
	hit &= glob_set_match(gs, "/d/a.o", false, NULL);
	hit &= glob_set_match(gs, "/d/b.o", false, NULL);
	for (unsigned int i = 0; i < ARRAY_SIZE(pats); i++)
		mu_check(glob_set_stat(gs, i, &pat, &within[i]));
	tries = gs->tries - start;
	hit &= glob_set_match(gs, "/d/x.o", false, &which);
	hit &= !glob_set_match(gs, "/d/other", false, NULL);
	for (unsigned int i = 0; i < ARRAY_SIZE(pats); i++)
		mu_check(glob_set_stat(gs, i, &pat, &past[i]));
	tries_after = gs->tries - start;

	mu_check(hit);
	mu_assert_string_eq("*.o", which);
	mu_assert_int_eq(4, (int)tries);
	mu_assert_int_eq(4, (int)tries_after);
	mu_check(within[0] && !within[1] && within[2] && within[3]);
	mu_check(past[0] && !past[1] && !past[2] && !past[3]);

	/* The lowest index passed over counts, whatever came after it. */
	mark_unchecked(gs, 3);
	mu_assert_int_eq(2, (int)gs->unchecked);
	mark_unchecked(gs, 0);
	mu_assert_int_eq(0, (int)gs->unchecked);
	glob_set_free(gs);
}

/*
 * PCRE2 refuses a regex over 64 KiB compiled. Patterns that reach that only
 * together are split over several regexes, in both forms, and each still
 * matches; the ordinary set stays one regex, so one match per path. 3,000
 * short patterns aborted the run.
 */
MU_TEST(test_glob_any_number_of_patterns_works) {
	/* Both ends and both sides of where halving 1,600 splits them, and some
	 * between: all 1,600 took a third of the suite's time under memcheck. */
	static const unsigned int sample[] = {
		0, 199, 200, 399, 400, 599, 799, 800, 1000, 1199, 1200, 1599,
	};
	struct glob_set *few = glob_set_new(), *many = glob_set_new();
	char *err = NULL;
	unsigned int missed = 0, missed_raw = 0;

	mu_check(glob_set_add(few, "*.a", &err) == 0);
	mu_check(glob_set_add(few, "/b/*", &err) == 0);
	mu_check(glob_set_add(few, "c", &err) == 0);
	glob_set_compile(few);
	mu_check(few->re->len == 1);
	mu_check(few->re_raw->len == 1);
	/* Compiled again, a set does not keep the old regexes. */
	glob_set_compile(few);
	mu_check(few->re->len == 1);
	glob_set_free(few);

	for (unsigned int i = 0; i < 1600; i++) {
		char pat[32];

		snprintf(pat, sizeof(pat), "nomatch%u?", i);
		mu_check(glob_set_add(many, pat, &err) == 0);
	}
	glob_set_compile(many);
	mu_check(many->re->len > 1);
	mu_check(many->re->len < 16);
	mu_check(many->re_raw->len > 1);
	for (size_t i = 0; i < ARRAY_SIZE(sample); i++) {
		/* Zeroed: PCRE2's JIT code reads whole vectors, past the NUL,
		 * which memcheck reports for bytes never written. */
		char path[64] = "";

		snprintf(path, sizeof(path), "/d/nomatch%ux", sample[i]);
		missed += !any_matches(many->re, path);
		/* Tries every pattern for a path, so only for some. */
		if (i % 5 == 0)
			missed += !glob_set_match(many, path, false, NULL);
		snprintf(path, sizeof(path), "/d/nomatch%u\xe9", sample[i]);
		missed_raw += !any_matches(many->re_raw, path);
		if (i % 5 == 0)
			missed_raw += !glob_set_match(many, path, false, NULL);
	}
	mu_check(missed == 0);
	mu_check(missed_raw == 0);
	mu_check(!glob_set_match(many, "/d/nomatch1600x", false, NULL));
	/* The joined regexes alone turn a path away: one that let everything
	 * through would still give right answers, by trying every pattern. */
	mu_check(!any_matches(many->re, "/d/nomatch1600x"));
	mu_check(!any_matches(many->re_raw, "/d/nomatch1600\xe9"));
	glob_set_free(many);
}

/* One pattern too long for PCRE2 on its own is refused when it is added, by
 * name, and not when the set is compiled. */
MU_TEST(test_glob_a_pattern_too_long_is_refused_by_name) {
	struct glob_set *gs = glob_set_new();
	char *pat = g_strnfill(70000, 'd');
	char *err = NULL, *named;

	pat[69999] = '*';
	named = g_strdup_printf("bad exclude pattern \"%s\": ", pat);
	mu_check(glob_set_add(gs, pat, &err) != 0);
	mu_check(err && g_str_has_prefix(err, named));
	g_free(named);
	g_free(err);
	g_free(pat);
	glob_set_free(gs);
}

/*
 * A star that is a whole path component stands for a name, as in git: the
 * any-depth prefix may be empty, so `*` + `/tmp` used to match /tmp itself. `**`
 * still stands for no directory at all, and a star beside other characters
 * for nothing.
 */
MU_TEST(test_glob_a_star_component_is_never_empty) {
	mu_check(!gs_hit("*/tmp", "/tmp", true));
	mu_check(gs_hit("*/tmp", "/x/tmp", true));
	mu_check(gs_hit("*/tmp", "/x/y/tmp", true));
	mu_check(!gs_hit("*/", "/", true));
	mu_check(!gs_hit("/a/*/b", "/a/b", true));
	mu_check(gs_hit("/a/*/b", "/a/x/b", true));
	mu_check(!gs_hit("/*", "/", true));
	mu_check(gs_hit("**/tmp", "/tmp", true));
	mu_check(gs_hit("a*/tmp", "/a/tmp", true));
	mu_check(gs_hit("*a/tmp", "/a/tmp", true));
	mu_check(gs_hit("b*", "/b", false));
}

MU_TEST(test_glob_rejects_malformed) {
	char *err = NULL;
	struct glob_set *gs = glob_set_new();

	mu_check(glob_set_add(gs, "f[abc", &err) != 0);
	mu_check(err != NULL);
	g_free(err);
	glob_set_free(gs);
}

MU_TEST(test_glob_empty_set_matches_nothing) {
	struct glob_set *gs = glob_set_new();

	glob_set_compile(gs);
	mu_check(!glob_set_match(gs, "/anything", false, NULL));
	glob_set_free(gs);
}

/*
 * The property the whole of #159 rests on: hashing a byte stream in one go and
 * hashing it across a save/restore must give the same digest. If it ever did
 * not, a resumed scan would store a digest matching nothing - silently, since
 * nothing downstream can tell a wrong digest from a file that simply has no
 * duplicate.
 */
#define PROP_GLOB_PATHS 8
static void gen_glob_segment(struct prop *p, char *buf, size_t sz)
{
	size_t len = (size_t)prop_range(p, 1, sz - 1);

	for (size_t i = 0; i < len; i++) {
		switch (prop_below(p, 10)) {
		case 0: buf[i] = '*'; break;
		case 1: buf[i] = '?'; break;
		case 2: buf[i] = '.'; break;
		/* An escape, and a range, both inside a class and out. */
		case 5: buf[i] = '\\'; break;
		case 6: buf[i] = '-'; break;
		/* '[' and ']' reach append_class(), and an unmatched '[' is the
		 * one way a pattern can fail to compile - which is what makes
		 * gs_of()'s rejection path live. Without them it was dead:
		 * measured 0 rejections in 12,000 compiles, so both the class
		 * parser and the malformed-pattern branch were sampled zero
		 * times while the comment claimed otherwise. */
		case 3: buf[i] = '['; break;
		case 4: buf[i] = ']'; break;
		default: buf[i] = (char)prop_range(p, 'a', 'c'); break;
		}
	}
	buf[len] = '\0';
}

static void gen_glob_path(struct prop *p, char *buf, size_t sz)
{
	unsigned int segs = (unsigned int)prop_range(p, 1, 3);
	size_t o = 0;

	for (unsigned int s = 0; s < segs && o + 6 < sz; s++) {
		size_t len = (size_t)prop_range(p, 1, 3);

		buf[o++] = '/';
		for (size_t i = 0; i < len; i++) {
			/* A newline and a byte that is not UTF-8 are both
			 * legal in a name, and both used to escape a pattern
			 * (#283). */
			switch (prop_below(p, 12)) {
			case 0: case 1: buf[o++] = '.'; break;
			case 2: buf[o++] = '\n'; break;
			case 3: buf[o++] = (char)0xe9; break;
			default: buf[o++] = (char)prop_range(p, 'a', 'c');
			}
		}
	}
	buf[o] = '\0';
}

static struct glob_set *gs_literal(const char *path)
{
	struct glob_set *gs = glob_set_new();

	glob_set_add_literal(gs, path);
	glob_set_compile(gs);
	return gs;
}

/*
 * Build a set from `n` patterns, or NULL if any of them is malformed - which
 * the generator does produce, since '[' comes out of the same draw as the rest.
 * A rejected pattern must not be laundered into "matches nothing": that would
 * make every property below pass vacuously on exactly the inputs where the
 * compiler had something to say.
 */
static struct glob_set *gs_of(const char *const *pats, unsigned int n)
{
	struct glob_set *gs = glob_set_new();
	char *err = NULL;

	for (unsigned int i = 0; i < n; i++) {
		if (glob_set_add(gs, pats[i], &err)) {
			g_free(err);
			glob_set_free(gs);
			return NULL;
		}
	}
	glob_set_compile(gs);
	return gs;
}

/*
 * The rule the 1.6.0 break was made for (#147): a pattern with no '/' is about
 * the basename and nothing else. Stated without reimplementing the matcher -
 * the path and its own last component have to give the same answer, whatever
 * that answer is - so this cannot pass by agreeing with a second copy of the
 * same bug.
 *
 * `**` is excluded from the pattern, and finding out why is what this property
 * was worth writing for. glob.h states two rules that collide: a pattern with
 * no '/' is a basename rule, and `**` crosses directory boundaries. Here the
 * second wins, so `a**` matches `/a/bbc` - crossing the slash, against a
 * basename that is `bbc` - while `/bbc` alone does not match. git resolves the
 * same collision the other way: in gitignore `**` is only special as a whole
 * path component, and inside one it means `*`. Nobody writes `node**` on
 * purpose and the divergence only ever excludes more than was asked for, so it
 * is left alone here rather than fixed in a test commit; excluded by name so
 * that the property states what is actually promised.
 */
static void squash_doublestars(char *s)
{
	char *w = s;

	for (const char *r = s; *r; r++)
		if (*r != '*' || w == s || w[-1] != '*')
			*w++ = *r;
	*w = '\0';
}

MU_TEST(test_prop_a_bare_pattern_reads_only_the_basename) {
	declare_prop(p, 3000);

	if (prop_skip_jit(__func__))
		return;

	while (prop_next(&p)) {
		char pat[6];
		const char *pats[] = { pat };
		struct glob_set *gs;

		gen_glob_segment(&p, pat, sizeof(pat));
		squash_doublestars(pat);
		gs = gs_of(pats, 1);
		if (!gs)
			continue;

		/* Several paths per compile: building the automaton is nearly
		 * all of what a case costs here - a GRegex compile against a
		 * matcher call - and paths are the axis worth sampling. */
		for (unsigned int k = 0; k < PROP_GLOB_PATHS; k++) {
			char path[24], base[sizeof(path) + 1];
			bool is_dir = prop_bool(&p);
			const char *slash;

			gen_glob_path(&p, path, sizeof(path));
			slash = strrchr(path, '/');
			snprintf(base, sizeof(base), "/%s",
				 slash ? slash + 1 : path);
			prop_check(&p, glob_set_match(gs, path, is_dir, NULL) ==
				       glob_set_match(gs, base, is_dir, NULL));
		}
		glob_set_free(gs);
	}
}

/*
 * --exclude is a union, so adding a pattern can only ever exclude more. The
 * failure this rules out is a shared automaton in which one pattern's
 * compilation changes another's - the patterns are joined into a single
 * regex, and a fragment that leaks a group or an alternation past its own
 * boundary would do exactly that.
 */
MU_TEST(test_prop_adding_a_pattern_never_unexcludes_a_path) {
	declare_prop(p, 3000);

	if (prop_skip_jit(__func__))
		return;

	while (prop_next(&p)) {
		char a[6], b[6];
		const char *one[] = { a };
		const char *both[] = { a, b };
		struct glob_set *gs1, *gs2;

		gen_glob_segment(&p, a, sizeof(a));
		gen_glob_segment(&p, b, sizeof(b));
		gs1 = gs_of(one, 1);
		gs2 = gs_of(both, 2);
		if (!gs1 || !gs2) {
			glob_set_free(gs1);
			glob_set_free(gs2);
			continue;
		}
		for (unsigned int k = 0; k < PROP_GLOB_PATHS; k++) {
			char path[24];
			bool is_dir = prop_bool(&p);

			gen_glob_path(&p, path, sizeof(path));
			if (glob_set_match(gs1, path, is_dir, NULL))
				prop_check(&p, glob_set_match(gs2, path, is_dir, NULL));
		}
		glob_set_free(gs1);
		glob_set_free(gs2);
	}
}

/*
 * A trailing '/' restricts a pattern to directories, and the walk hands
 * `is_dir` straight from the stat. Getting this backwards would exclude every
 * *file* a `cache/` pattern named and none of the directories - and the run
 * would look like it worked, since something was excluded.
 */
MU_TEST(test_prop_a_directory_pattern_never_matches_a_file) {
	declare_prop(p, 3000);

	if (prop_skip_jit(__func__))
		return;

	while (prop_next(&p)) {
		char seg[6], pat[sizeof(seg) + 2];
		const char *pats[] = { pat };
		struct glob_set *gs;

		gen_glob_segment(&p, seg, sizeof(seg));
		snprintf(pat, sizeof(pat), "%s/", seg);
		gs = gs_of(pats, 1);
		if (!gs)
			continue;
		for (unsigned int k = 0; k < PROP_GLOB_PATHS; k++) {
			char path[24];

			gen_glob_path(&p, path, sizeof(path));
			prop_check(&p, !glob_set_match(gs, path, false, NULL));
		}
		glob_set_free(gs);
	}
}

/*
 * A literal is exempt from metacharacter interpretation, which is what keeps a
 * hashfile called `db[1].hash` from being read as a character class - oans adds
 * its own hashfile and the two WAL sidecars this way. So it must match that one
 * path and, being an absolute path rather than a basename rule, nothing else.
 */
MU_TEST(test_prop_a_literal_path_matches_itself_and_nothing_else) {
	declare_prop(p, 20000);

	while (prop_next(&p)) {
		char lit[24], other[24];
		struct glob_set *gs;
		bool is_dir = prop_bool(&p);
		size_t n;

		gen_glob_path(&p, lit, sizeof(lit));
		/* Metacharacters in the *literal*, which is the case it exists
		 * for: as a pattern this would be a class or a wildcard. */
		n = strlen(lit);
		if (n + 3 < sizeof(lit) && prop_bool(&p)) {
			lit[n] = prop_bool(&p) ? '[' : '*';
			lit[n + 1] = 'a';
			lit[n + 2] = '\0';
		}
		gen_glob_path(&p, other, sizeof(other));

		gs = gs_literal(lit);
		prop_check(&p, glob_set_match(gs, lit, is_dir, NULL));
		if (strcmp(lit, other))
			prop_check(&p, !glob_set_match(gs, other, is_dir, NULL));
		glob_set_free(gs);
	}
}

/*
 * The FIDEDUPERANGE probe's answer taxonomy (#224). Worth testing directly and
 * exhaustively: the probe's whole job is turning one ioctl result into a
 * verdict, and what a filesystem returns is exactly what a test host cannot
 * vary. Both wrong answers are bad in different ways -- a wrong NO silently
 * skips a whole tree, a wrong YES brings back per-file dedupe errors -- so
 * anything that is not a clear statement about the filesystem stays UNKNOWN.
 */
/*
 * ---------------------------------------------------------------------------
 * Properties of the hashfile
 *
 * The tables above name a layout and its answer. These name the two
 * relationships that decide whether a snapshot-aware scan is safe at all, and
 * go looking for a layout that breaks them - which is the right shape here,
 * because what makes a layout interesting (a hole, two records that abut, a
 * split at a block boundary) is a fact about extents rather than one anybody
 * sits down and enumerates.
 * ---------------------------------------------------------------------------
 */

/* One donor per case, since a file may hold only one set of extent rows. */
