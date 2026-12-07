/*
 * The command line (cli_parse()) and the config it starts: the replay's
 * fields, the storage defaults, and the slices each layer gets once main()
 * froze it.
 *
 * Every parse runs through cli(), which captures stdout and stderr at the file
 * descriptors - eprintf(), printf() and getopt's own messages alike - and
 * puts back the globals a parse sets for the layers below (blocksize,
 * verbose/debug/quiet, the exclude set), so no test depends on another's
 * command line.
 */

struct cli_run {
	enum cli_status		status;
	struct run_request	req;
	char			*argv[40];	/* req.files points in here */
	char			*out;		/* stdout, owned */
	char			*err;		/* stderr, owned */
	unsigned int		blocksize;	/* the globals the parse left */
	int			verbose, debug, quiet;
};

static char *cli_slurp(FILE *f)
{
	long len;
	char *buf;

	if (fseek(f, 0, SEEK_END) || (len = ftell(f)) < 0)
		abort();
	rewind(f);
	buf = malloc((size_t)len + 1);
	if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len)
		abort();
	buf[len] = '\0';
	fclose(f);
	return buf;
}

/*
 * Parse `oans <args...>` (NULL-terminated). The exclude set it built stays
 * until cli_done(), so a test can ask it.
 */
static void cli(struct cli_run *r, ...)
{
	unsigned int saved_bs = blocksize;
	int saved_v = verbose, saved_d = debug, saved_q = quiet;
	FILE *o = tmpfile(), *e = tmpfile();
	int so, se, argc = 0;
	const char *a;
	va_list ap;

	if (!o || !e)
		abort();
	memset(r, 0, sizeof(*r));
	r->argv[argc++] = "oans";
	va_start(ap, r);
	while ((a = va_arg(ap, const char *)) != NULL) {
		if ((size_t)argc == ARRAY_SIZE(r->argv) - 1)
			abort();
		r->argv[argc++] = (char *)a;
	}
	va_end(ap);
	r->argv[argc] = NULL;

	exclude_free();
	fflush(stdout);
	fflush(stderr);
	so = dup(STDOUT_FILENO);
	se = dup(STDERR_FILENO);
	if (so < 0 || se < 0 || dup2(fileno(o), STDOUT_FILENO) < 0 ||
	    dup2(fileno(e), STDERR_FILENO) < 0)
		abort();

	r->status = cli_parse(argc, r->argv, &r->req);

	fflush(stdout);
	fflush(stderr);
	if (dup2(so, STDOUT_FILENO) < 0 || dup2(se, STDERR_FILENO) < 0)
		abort();
	close(so);
	close(se);
	r->out = cli_slurp(o);
	r->err = cli_slurp(e);

	r->blocksize = blocksize;
	r->verbose = verbose;
	r->debug = debug;
	r->quiet = quiet;
	blocksize = saved_bs;
	verbose = saved_v;
	debug = saved_d;
	quiet = saved_q;
}

static void cli_done(struct cli_run *r)
{
	free(r->out);
	free(r->err);
	r->out = r->err = NULL;
	run_request_free(&r->req);
	exclude_free();
}

/* A parse that must fail with exactly `msg` on stderr and nothing on stdout. */
#define cli_refuses(r, msg) do {					\
		mu_assert_int_eq(CLI_EXIT_FAILURE, (r)->status);	\
		mu_assert_string_eq(msg, (r)->err);			\
		mu_assert_string_eq("", (r)->out);			\
	} while (0)

static unsigned int cli_default_cpu_threads(void)
{
	unsigned int n = get_num_cpus();

	return n > AUTO_THREADS_CAP ? AUTO_THREADS_CAP : n;
}

MU_TEST(test_cli_defaults) {
	_cleanup_(cli_done) struct cli_run r;
	const struct options *o = &r.req.opts;

	cli(&r, "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_string_eq("", r.err);
	mu_assert_string_eq("", r.out);
	mu_check(r.req.mode == RUN_SCAN);
	mu_assert_int_eq(1, r.req.nfiles);
	mu_assert_string_eq("dir", r.req.files[0]);
	mu_check(!r.req.stdin_list);
	mu_check(!r.req.no_color);
	mu_assert_int_eq(0, r.req.nexcludes);

	mu_assert_int_eq(0, o->run_dedupe);
	mu_check(!o->recurse_dirs);
	mu_assert_int_eq(0, o->io_threads);	/* auto: storage decides */
	mu_assert_int_eq(cli_default_cpu_threads(), o->cpu_threads);
	mu_check(!o->skip_zeroes);
	mu_check(!o->skip_readonly_subvols);
	mu_check(!o->only_whole_files);
	mu_check(!o->do_block_hash);
	mu_check(o->dedupe_same_file);
	mu_assert_int_eq(1024, o->batch_size);
	mu_check(o->hashfile == NULL);
	mu_check(o->min_filesize == 1);
	mu_check(o->max_filesize == 0);
	mu_check(!o->progress_json);
	mu_assert_int_eq(DEFAULT_BLOCKSIZE, r.blocksize);
}

/* Every option at once, each to a value no default and no other has. */
MU_TEST(test_cli_each_option_sets_its_field) {
	_cleanup_(cli_done) struct cli_run r;
	const struct options *o = &r.req.opts;

	cli(&r, "-d", "-r", "--io-threads=3", "--cpu-threads=5",
	    "--skip-zeroes", "--skip-readonly-subvols",
	    "--dedupe-options=nosame,partial", "--batchsize=7",
	    "--hashfile=h.db", "--min-filesize=2K", "--max-filesize=10G",
	    "--progress=json", "--no-color", "--exclude=*.iso",
	    "--exclude=tmp/", "-b", "64K", "-q", "one", "two", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_string_eq("", r.err);
	mu_check(r.req.mode == RUN_SCAN);
	mu_assert_int_eq(2, r.req.nfiles);
	mu_assert_string_eq("one", r.req.files[0]);
	mu_assert_string_eq("two", r.req.files[1]);
	mu_check(!r.req.stdin_list);
	mu_check(r.req.no_color);

	mu_assert_int_eq(1, o->run_dedupe);
	mu_check(o->recurse_dirs);
	mu_assert_int_eq(3, o->io_threads);
	mu_assert_int_eq(5, o->cpu_threads);
	mu_check(o->skip_zeroes);
	mu_check(o->skip_readonly_subvols);
	mu_check(!o->only_whole_files);
	mu_check(o->do_block_hash);
	mu_check(!o->dedupe_same_file);
	mu_assert_int_eq(7, o->batch_size);
	mu_assert_string_eq("h.db", o->hashfile);
	mu_check(o->min_filesize == 2048);
	/* The whole suffix ladder: a lost `* 1024` makes this 10 MiB. */
	mu_check(o->max_filesize == 10ULL << 30);
	mu_check(o->progress_json);
	mu_assert_int_eq(64 * 1024, r.blocksize);
	mu_assert_int_eq(1, r.quiet);

	/* The user's patterns, in order; the hashfile's sidecars are not
	 * stored, they are re-derived on every run. */
	mu_assert_int_eq(2, r.req.nexcludes);
	mu_assert_string_eq("*.iso", r.req.excludes[0]);
	mu_assert_string_eq("tmp/", r.req.excludes[1]);
}

MU_TEST(test_cli_short_forms_and_verbosity) {
	struct cli_run r;

	cli(&r, "-m", "1M", "-B", "9", "-v", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(r.req.opts.min_filesize == 1024 * 1024);
	mu_assert_int_eq(9, r.req.opts.batch_size);
	mu_assert_int_eq(1, r.verbose);
	mu_assert_int_eq(0, r.debug);
	/* -v prints what it adds to the exclude set; nothing here. */
	mu_assert_string_eq("", r.out);
	cli_done(&r);

	/* --debug implies -v. */
	cli(&r, "--debug", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_int_eq(1, r.debug);
	mu_assert_int_eq(1, r.verbose);
	cli_done(&r);

	cli(&r, "--quiet", "dir", NULL);
	mu_assert_int_eq(1, r.quiet);
	cli_done(&r);
}

/* The later of the pair wins, both ways round. */
MU_TEST(test_cli_no_skip_readonly_subvols_undoes_the_skip) {
	struct cli_run r;

	cli(&r, "--skip-readonly-subvols", "--no-skip-readonly-subvols",
	    "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(!r.req.opts.skip_readonly_subvols);
	cli_done(&r);

	cli(&r, "--no-skip-readonly-subvols", "--skip-readonly-subvols",
	    "dir", NULL);
	mu_check(r.req.opts.skip_readonly_subvols);
	cli_done(&r);
}

MU_TEST(test_cli_dedupe_options) {
	struct cli_run r;

	cli(&r, "--dedupe-options=only_whole_files", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(r.req.opts.only_whole_files);
	mu_check(!r.req.opts.do_block_hash);
	mu_check(r.req.opts.dedupe_same_file);
	cli_done(&r);

	/* A later token undoes an earlier one, across options too. */
	cli(&r, "--dedupe-options=nosame,partial",
	    "--dedupe-options=same,nopartial", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(r.req.opts.dedupe_same_file);
	mu_check(!r.req.opts.do_block_hash);
	cli_done(&r);

	cli(&r, "--dedupe-options=only_whole_files,noonly_whole_files", "dir",
	    NULL);
	mu_check(!r.req.opts.only_whole_files);
	cli_done(&r);

	cli(&r, "--dedupe-options=same,bogus", "dir", NULL);
	cli_refuses(&r, "Bad dedupe options specified. Valid dedupe options "
		    "are:\n\t[no]same\n\t[no]only_whole_files\n\t[no]partial\n");
	cli_done(&r);

	cli(&r, "--dedupe-options=partial,only_whole_files", "dir", NULL);
	cli_refuses(&r, "Error: using both only_whole_files and partial "
		    "options have no meaning\n");
	cli_done(&r);
}

/* --io-threads and --cpu-threads: a whole number from 1 to 1024 (#284). */
MU_TEST(test_cli_thread_counts) {
	static const char *const bad[] = {
		"0", "1025", "8x", "-1", "+8", " 8", "", "99999999999999999999",
	};
	struct cli_run r;
	char want[256];

	cli(&r, "--io-threads=1", "--cpu-threads=1024", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_int_eq(1, r.req.opts.io_threads);
	mu_assert_int_eq(1024, r.req.opts.cpu_threads);
	cli_done(&r);

	cli(&r, "--io-threads=1024", "--cpu-threads=1", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_int_eq(1024, r.req.opts.io_threads);
	mu_assert_int_eq(1, r.req.opts.cpu_threads);
	cli_done(&r);

	for (size_t i = 0; i < ARRAY_SIZE(bad); i++) {
		char arg[64];

		snprintf(arg, sizeof(arg), "--io-threads=%s", bad[i]);
		cli(&r, arg, "dir", NULL);
		snprintf(want, sizeof(want), "Error: --io-threads takes a whole "
			 "number from 1 to 1024, \"%s\" found\n", bad[i]);
		cli_refuses(&r, want);
		cli_done(&r);

		snprintf(arg, sizeof(arg), "--cpu-threads=%s", bad[i]);
		cli(&r, arg, "dir", NULL);
		snprintf(want, sizeof(want), "Error: --cpu-threads takes a "
			 "whole number from 1 to 1024, \"%s\" found\n", bad[i]);
		cli_refuses(&r, want);
		cli_done(&r);
	}
}

MU_TEST(test_cli_size_options) {
	struct cli_run r;

	cli(&r, "--min-filesize=0", "dir", NULL);
	cli_refuses(&r, "Error: --min-filesize must be from 1 to "
		    "18446744073709551615, \"0\" found\n");
	cli_done(&r);

	cli(&r, "--max-filesize=0", "dir", NULL);
	cli_refuses(&r, "Error: --max-filesize must be from 1 to "
		    "18446744073709551615, \"0\" found\n");
	cli_done(&r);

	/* parse_size() says what is wrong with a malformed one. */
	cli(&r, "--min-filesize=12Q", "dir", NULL);
	mu_assert_int_eq(CLI_EXIT_FAILURE, r.status);
	mu_check(strstr(r.err, "12Q") != NULL);
	cli_done(&r);

	/* -B: 1 to 2^31, checked before it narrows to unsigned int (#284). */
	cli(&r, "-B", "2147483648", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(r.req.opts.batch_size == 2147483648U);
	cli_done(&r);
	cli(&r, "-B", "2147483649", "dir", NULL);
	cli_refuses(&r, "Error: -B must be from 1 to 2147483648, "
		    "\"2147483649\" found\n");
	cli_done(&r);
	cli(&r, "--batchsize=4G", "dir", NULL);	/* narrowed to 0 */
	cli_refuses(&r, "Error: -B must be from 1 to 2147483648, \"4G\" found\n");
	cli_done(&r);
	cli(&r, "-B", "0", "dir", NULL);
	cli_refuses(&r, "Error: -B must be from 1 to 2147483648, \"0\" found\n");
	cli_done(&r);

	cli(&r, "--min-filesize=2K", "--max-filesize=1K", "dir", NULL);
	cli_refuses(&r, "Error: --max-filesize (1024) is below --min-filesize "
		    "(2048); no file could be scanned.\n");
	cli_done(&r);

	/* Equal is a range of one size. */
	cli(&r, "--min-filesize=1K", "--max-filesize=1K", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	cli_done(&r);
}

/* -b: a multiple of 4K from 4K to 1M (#284, #318). */
MU_TEST(test_cli_blocksize) {
	static const char *const good[] = { "4K", "96K", "1M", "4096" };
	static const unsigned int good_bs[] = { 4096, 96 * 1024, 1 << 20, 4096 };
	static const char *const bad[] = {
		"5000", "6K", "2K", "1028K", "2M", "4294971392",
	};
	struct cli_run r;
	char want[256];

	for (size_t i = 0; i < ARRAY_SIZE(good); i++) {
		cli(&r, "-b", good[i], "dir", NULL);
		mu_assert_int_eq(CLI_RUN, r.status);
		mu_assert_int_eq(good_bs[i], r.blocksize);
		cli_done(&r);
	}
	for (size_t i = 0; i < ARRAY_SIZE(bad); i++) {
		cli(&r, "-b", bad[i], "dir", NULL);
		snprintf(want, sizeof(want), "Error: Blocksize must be a multiple "
			 "of 4K from 4K to 1M, %s found\n", bad[i]);
		cli_refuses(&r, want);
		/* A refused -b leaves the global alone. */
		mu_assert_int_eq(DEFAULT_BLOCKSIZE, r.blocksize);
		cli_done(&r);
	}
}

MU_TEST(test_cli_progress_takes_only_json) {
	struct cli_run r;

	cli(&r, "--progress=text", "dir", NULL);
	cli_refuses(&r, "Error: --progress only supports 'json', 'text' found\n");
	cli_done(&r);
}

/* A rejected pattern stops the run: carrying on scans a wider tree. */
MU_TEST(test_cli_a_bad_exclude_stops_the_run) {
	struct cli_run r;

	cli(&r, "--exclude=[", "dir", NULL);
	mu_assert_int_eq(CLI_EXIT_FAILURE, r.status);
	mu_check(!strncmp(r.err, "Error: ", 7));
	mu_assert_string_eq("", r.out);
	cli_done(&r);

	/* Checked where it stands: an earlier bad option speaks first. */
	cli(&r, "--io-threads=0", "--exclude=[", "dir", NULL);
	cli_refuses(&r, "Error: --io-threads takes a whole number from 1 to "
		    "1024, \"0\" found\n");
	cli_done(&r);
}

/*
 * The hashfile and its sidecars are excluded by absolute path, whatever the
 * spelling on the command line (#282): the walk compares absolute paths, so a
 * relative --hashfile excluded nothing and got hashed.
 */
MU_TEST(test_cli_the_hashfile_and_its_sidecars_are_excluded) {
	_cleanup_(cli_done) struct cli_run r;
	_cleanup_(freep) char *abs = absolute_path("cli-test.db");
	char p[PATH_MAX + 8];

	cli(&r, "--hashfile=cli-test.db", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	exclude_compile();
	mu_check(is_excluded(abs, false));
	snprintf(p, sizeof(p), "%s-wal", abs);
	mu_check(is_excluded(p, false));
	snprintf(p, sizeof(p), "%s-shm", abs);
	mu_check(is_excluded(p, false));
	snprintf(p, sizeof(p), "%s-journal", abs);
	mu_check(!is_excluded(p, false));
	mu_assert_int_eq(0, r.req.nexcludes);
}

MU_TEST(test_cli_report_modes) {
	static const struct {
		const char *opt;
		enum run_mode mode;
	} modes[] = {
		{ "-L", RUN_LIST },
		{ "--stats", RUN_STATS },
		{ "--history", RUN_HISTORY },
		{ "--json", RUN_JSON },
		{ "--prune-block-hashes", RUN_PRUNE_BLOCKS },
	};
	struct cli_run r;

	for (size_t i = 0; i < ARRAY_SIZE(modes); i++) {
		cli(&r, modes[i].opt, "--hashfile=h.db", NULL);
		mu_assert_int_eq(CLI_RUN, r.status);
		mu_check(r.req.mode == modes[i].mode);
		cli_done(&r);

		cli(&r, modes[i].opt, NULL);
		cli_refuses(&r, "Error: --hashfile= option is required with "
			    "'-L', '-R', '--stats', '--history', '--json' or "
			    "'--prune-block-hashes'.\n");
		cli_done(&r);

		cli(&r, modes[i].opt, "--hashfile=h.db", "dir", NULL);
		cli_refuses(&r, "Error: -L/--stats/--history/--json/"
			    "--prune-block-hashes do not take a file list "
			    "argument\n");
		cli_done(&r);
	}

	cli(&r, "-R", "--hashfile=h.db", "a", "b", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(r.req.mode == RUN_REMOVE);
	mu_assert_int_eq(2, r.req.nfiles);
	mu_assert_string_eq("b", r.req.files[1]);
	cli_done(&r);

	/* #318: -R with no paths did nothing and exited 0. */
	cli(&r, "-R", "--hashfile=h.db", NULL);
	cli_refuses(&r, "Error: -R takes the paths to remove, or '-' to read "
		    "them from standard input\n");
	cli_done(&r);

	cli(&r, "-L", "--stats", "--hashfile=h.db", NULL);
	cli_refuses(&r, "Error: use only one of '-L', '-R', '--stats', "
		    "'--history', '--json', '--prune-block-hashes'.\n");
	cli_done(&r);
	cli(&r, "--json", "-R", "--hashfile=h.db", "a", NULL);
	cli_refuses(&r, "Error: use only one of '-L', '-R', '--stats', "
		    "'--history', '--json', '--prune-block-hashes'.\n");
	cli_done(&r);
	/* The same mode twice is still one mode. */
	cli(&r, "--stats", "--stats", "--hashfile=h.db", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(r.req.mode == RUN_STATS);
	cli_done(&r);
}

MU_TEST(test_cli_file_list_and_replay) {
	struct cli_run r;

	cli(&r, "-d", NULL);
	cli_refuses(&r, "Error: a file list argument is required.\n");
	cli_done(&r);

	/* A bare --hashfile is a replay: main() reads the stored config. */
	cli(&r, "--hashfile=h.db", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(r.req.mode == RUN_SCAN);
	mu_assert_int_eq(0, r.req.nfiles);
	mu_check(!r.req.stdin_list);
	cli_done(&r);

	cli(&r, "-", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(r.req.stdin_list);
	cli_done(&r);

	/* Only a lone '-' reads the list from stdin. */
	cli(&r, "-", "other", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_check(!r.req.stdin_list);
	mu_assert_int_eq(2, r.req.nfiles);
	cli_done(&r);

	/* Options after the operands still count (getopt permutes). */
	cli(&r, "dir", "-d", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_int_eq(1, r.req.opts.run_dedupe);
	mu_assert_int_eq(1, r.req.nfiles);
	mu_assert_string_eq("dir", r.req.files[0]);
	cli_done(&r);
}

#define CLI_USAGE "Usage: oans [options] <file|dir>...\n" \
		  "Try 'oans --help' for more information.\n"

/* main() prints the help and the version; the parse says which, and stops. */
MU_TEST(test_cli_help_version_and_usage) {
	struct cli_run r;

	cli(&r, NULL);
	cli_refuses(&r, CLI_USAGE);
	cli_done(&r);

	cli(&r, "-h", NULL);
	mu_assert_int_eq(CLI_HELP, r.status);
	mu_assert_string_eq("", r.out);
	mu_assert_string_eq("", r.err);
	cli_done(&r);

	/* Help ends the parse where it stands: a later bad option is not read. */
	cli(&r, "--help", "--bogus", NULL);
	mu_assert_int_eq(CLI_HELP, r.status);
	mu_assert_string_eq("", r.err);
	cli_done(&r);

	cli(&r, "--version", "--bogus", NULL);
	mu_assert_int_eq(CLI_VERSION, r.status);
	mu_assert_string_eq("", r.out);
	mu_assert_string_eq("", r.err);
	cli_done(&r);

	/* #318: a bad option printed getopt's line and no hint, or (-?)
	 * nothing at all. */
	cli(&r, "--bogus", "dir", NULL);
	cli_refuses(&r, "oans: unrecognized option '--bogus'\n" CLI_USAGE);
	cli_done(&r);
	cli(&r, "-?", "dir", NULL);
	cli_refuses(&r, "oans: invalid option -- '?'\n" CLI_USAGE);
	cli_done(&r);
	cli(&r, "--hashfile", NULL);
	cli_refuses(&r, "oans: option '--hashfile' requires an argument\n"
		    CLI_USAGE);
	cli_done(&r);
	/* An error before --version wins. */
	cli(&r, "--bogus", "--version", NULL);
	cli_refuses(&r, "oans: unrecognized option '--bogus'\n" CLI_USAGE);
	cli_done(&r);
}

/*
 * The stored scan config carries exactly the scan-shaping options. Every field
 * a value no other field has, and every destination starts out holding the
 * opposite of what the copy must put there, so a dropped or crossed copy
 * shows in both directions. The ones it does not carry (threads, -B, the
 * hashfile, --progress) stay as the command line set them, which is why
 * --io-threads and -B still apply on a replay.
 */
MU_TEST(test_config_the_stored_scan_config_round_trips) {
	struct options from = {
		.run_dedupe = 1, .recurse_dirs = true, .skip_zeroes = true,
		.skip_readonly_subvols = true, .only_whole_files = true,
		.do_block_hash = true, .dedupe_same_file = false,
		.min_filesize = 4096, .max_filesize = 8192,
		.io_threads = 9, .cpu_threads = 10, .batch_size = 11,
	};
	/* The opposite of `from` in every field config_to_stored() writes. */
	struct scan_config sc = {
		.dedupe_same_file = 1, .min_filesize = 1, .max_filesize = 0,
	};
	struct options to = {
		.run_dedupe = 0, .dedupe_same_file = true,
		.min_filesize = 1, .max_filesize = 0,
		.io_threads = 3, .cpu_threads = 4, .batch_size = 5,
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
	mu_assert_int_eq(4, to.cpu_threads);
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

/* An explicit --io-threads survives; auto (0) becomes the storage's pick. */
MU_TEST(test_config_storage_defaults_keep_an_explicit_io_threads) {
	struct storage_profile unknown = {0};
	struct options o = { .io_threads = 3 };

	apply_storage_defaults(&o, NULL);
	mu_assert_int_eq(3, o.io_threads);

	o.io_threads = 0;
	apply_storage_defaults(&o, NULL);
	mu_assert_int_eq(storage_recommend_io_threads(&unknown,
						      get_num_cpus()),
			 o.io_threads);
	mu_check(o.io_threads > 0);
}

/*
 * The slices come from the config as main() froze it: parsed, then a replay,
 * then the storage defaults. The replayed values differ from the parsed ones,
 * so a slice taken from the command line alone fails, and each slice field
 * has a value no other field has.
 */
MU_TEST(test_config_each_slice_comes_from_the_frozen_config) {
	_cleanup_(cli_done) struct cli_run r;
	struct scan_config stored = {
		.run_dedupe = 1, .recurse = 1, .skip_zeroes = 1,
		.skip_readonly_subvols = 1, .only_whole_files = 0,
		.do_block_hash = 1, .dedupe_same_file = 0,
		.min_filesize = 3000, .max_filesize = 7000,
	};
	struct filescan_params sp;
	struct search_params se;
	unsigned int saved_bs = blocksize;

	cli(&r, "--hashfile=h.db", "--cpu-threads=6", "-B", "13", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_int_eq(0, r.req.opts.run_dedupe);
	config_from_stored(&r.req.opts, &stored);
	apply_storage_defaults(&r.req.opts, NULL);
	mu_check(r.req.opts.io_threads > 0);

	blocksize = 8192;
	sp = config_scan_params(&r.req.opts);
	se = config_search_params(&r.req.opts);
	blocksize = saved_bs;

	mu_assert_string_eq("h.db", sp.hashfile);
	mu_check(sp.min_filesize == 3000);
	mu_check(sp.max_filesize == 7000);
	mu_assert_int_eq(r.req.opts.io_threads, sp.io_threads);
	mu_assert_int_eq(13, sp.batch_size);
	mu_check(sp.recurse);
	mu_check(sp.skip_readonly_subvols);
	mu_check(sp.keep_cached);		/* -d, replayed */
	mu_assert_int_eq(8192, sp.hash.blocksize);
	mu_check(sp.hash.block_hashes);		/* partial, replayed */
	mu_check(sp.hash.skip_zeroes);
	mu_check(sp.hash.extent_hashes);
	mu_assert_int_eq(0, sp.hash.block_batch_max);	/* scan_hash_start()'s */
	mu_check(!sp.hash.old_hole_digests);

	mu_assert_int_eq(6, se.nthreads);
	mu_check(!se.same_file);
	mu_assert_string_eq("h.db", se.hashfile);
}

/* Each flag a slice derives, off and on. */
MU_TEST(test_config_slice_flags_follow_their_options) {
	struct options o = { .min_filesize = 1, .dedupe_same_file = true };
	struct filescan_params sp;
	struct search_params se;

	sp = config_scan_params(&o);
	mu_check(sp.hashfile == NULL);
	mu_check(!sp.keep_cached);
	mu_check(!sp.recurse);
	mu_check(!sp.skip_readonly_subvols);
	mu_check(!sp.hash.block_hashes);
	mu_check(!sp.hash.skip_zeroes);
	mu_check(sp.hash.extent_hashes);
	se = config_search_params(&o);
	mu_check(se.same_file);
	mu_check(se.hashfile == NULL);

	o.only_whole_files = true;
	o.run_dedupe = 1;
	o.io_threads = 2;
	o.cpu_threads = 7;
	sp = config_scan_params(&o);
	mu_check(!sp.hash.extent_hashes);
	mu_check(sp.keep_cached);
	mu_assert_int_eq(2, sp.io_threads);
	se = config_search_params(&o);
	mu_assert_int_eq(7, se.nthreads);
}

/*
 * Everything a parse decides, flattened, so one option at a time can be
 * compared against the defaults field by field: an option that falls through
 * into the next case sets a field it does not own, which a test passing every
 * option at once cannot see.
 */
struct cli_snap {
	int		run_dedupe;
	bool		recurse, skip_zeroes, skip_ro, whole, block_hash;
	bool		same_file, progress_json, stdin_list, no_color;
	unsigned int	io_threads, cpu_threads, batch_size, blocksize;
	uint64_t	min_filesize, max_filesize;
	const char	*hashfile;	/* NULL or the parse's string */
	enum run_mode	mode;
	int		nfiles, nexcludes, verbose, debug, quiet;
	const char	*file0;		/* the first operand, or NULL */
};

static struct cli_snap cli_snap_defaults(void)
{
	return (struct cli_snap) {
		.same_file = true, .cpu_threads = cli_default_cpu_threads(),
		.batch_size = 1024, .blocksize = DEFAULT_BLOCKSIZE,
		.min_filesize = 1, .mode = RUN_SCAN, .nfiles = 1, .file0 = "dir",
	};
}

static struct cli_snap cli_snap_of(const struct cli_run *r)
{
	const struct options *o = &r->req.opts;

	return (struct cli_snap) {
		.run_dedupe = o->run_dedupe, .recurse = o->recurse_dirs,
		.skip_zeroes = o->skip_zeroes,
		.skip_ro = o->skip_readonly_subvols,
		.whole = o->only_whole_files, .block_hash = o->do_block_hash,
		.same_file = o->dedupe_same_file,
		.progress_json = o->progress_json,
		.stdin_list = r->req.stdin_list, .no_color = r->req.no_color,
		.io_threads = o->io_threads, .cpu_threads = o->cpu_threads,
		.batch_size = o->batch_size, .blocksize = r->blocksize,
		.min_filesize = o->min_filesize, .max_filesize = o->max_filesize,
		.hashfile = o->hashfile, .mode = r->req.mode,
		.nfiles = r->req.nfiles, .nexcludes = r->req.nexcludes,
		.verbose = r->verbose, .debug = r->debug, .quiet = r->quiet,
		.file0 = r->req.nfiles ? r->req.files[0] : NULL,
	};
}

/* The first field where `got` differs from `want`, or NULL. */
static const char *cli_snap_diff(const struct cli_snap *want,
				 const struct cli_snap *got)
{
#define CLI_SNAP_FIELD(f) do { if (want->f != got->f) return #f; } while (0)
#define CLI_SNAP_STR(f) do {						\
		if ((want->f == NULL) != (got->f == NULL) ||		\
		    (want->f && strcmp(want->f, got->f)))		\
			return #f;					\
	} while (0)
	CLI_SNAP_FIELD(run_dedupe);
	CLI_SNAP_FIELD(recurse);
	CLI_SNAP_FIELD(skip_zeroes);
	CLI_SNAP_FIELD(skip_ro);
	CLI_SNAP_FIELD(whole);
	CLI_SNAP_FIELD(block_hash);
	CLI_SNAP_FIELD(same_file);
	CLI_SNAP_FIELD(progress_json);
	CLI_SNAP_FIELD(stdin_list);
	CLI_SNAP_FIELD(no_color);
	CLI_SNAP_FIELD(io_threads);
	CLI_SNAP_FIELD(cpu_threads);
	CLI_SNAP_FIELD(batch_size);
	CLI_SNAP_FIELD(blocksize);
	CLI_SNAP_FIELD(min_filesize);
	CLI_SNAP_FIELD(max_filesize);
	CLI_SNAP_FIELD(mode);
	CLI_SNAP_FIELD(nfiles);
	CLI_SNAP_FIELD(nexcludes);
	CLI_SNAP_FIELD(verbose);
	CLI_SNAP_FIELD(debug);
	CLI_SNAP_FIELD(quiet);
	CLI_SNAP_STR(hashfile);
	CLI_SNAP_STR(file0);
#undef CLI_SNAP_FIELD
#undef CLI_SNAP_STR
	return NULL;
}

static void w_none(struct cli_snap *s) { (void)s; }
static void w_dedupe(struct cli_snap *s) { s->run_dedupe = 1; }
static void w_recurse(struct cli_snap *s) { s->recurse = true; }
static void w_bs64k(struct cli_snap *s) { s->blocksize = 64 * 1024; }
static void w_verbose(struct cli_snap *s) { s->verbose = 1; }
static void w_debug(struct cli_snap *s) { s->debug = s->verbose = 1; }
static void w_hashfile(struct cli_snap *s) { s->hashfile = "h.db"; }
static void w_io3(struct cli_snap *s) { s->io_threads = 3; }
static void w_cpu5(struct cli_snap *s) { s->cpu_threads = 5; }
static void w_zeroes(struct cli_snap *s) { s->skip_zeroes = true; }
static void w_skip_ro(struct cli_snap *s) { s->skip_ro = true; }
static void w_partial(struct cli_snap *s) { s->block_hash = true; }
static void w_nosame(struct cli_snap *s) { s->same_file = false; }
static void w_whole(struct cli_snap *s) { s->whole = true; }
static void w_batch7(struct cli_snap *s) { s->batch_size = 7; }
static void w_json_progress(struct cli_snap *s) { s->progress_json = true; }
static void w_quiet(struct cli_snap *s) { s->quiet = 1; }
static void w_no_color(struct cli_snap *s) { s->no_color = true; }
static void w_min2k(struct cli_snap *s) { s->min_filesize = 2048; }
static void w_max3k(struct cli_snap *s) { s->max_filesize = 3072; }
static void w_exclude(struct cli_snap *s) { s->nexcludes = 1; }
static void w_stdin(struct cli_snap *s) { s->stdin_list = true; s->file0 = "-"; }
/* A report mode: --hashfile=h.db and no operand. */
#define W_MODE(name, m)							\
	static void name(struct cli_snap *s)				\
	{ s->mode = m; s->hashfile = "h.db"; s->nfiles = 0; s->file0 = NULL; }
W_MODE(w_list, RUN_LIST)
W_MODE(w_stats, RUN_STATS)
W_MODE(w_history, RUN_HISTORY)
W_MODE(w_json, RUN_JSON)
W_MODE(w_prune, RUN_PRUNE_BLOCKS)
#undef W_MODE
static void w_remove(struct cli_snap *s)
{
	s->mode = RUN_REMOVE;
	s->hashfile = "h.db";
}

/*
 * One option per parse (plus "dir", unless the row names its own operands),
 * every other field at its default. A value option is also given as a
 * separate word: an argument made optional reads NULL there, and an option
 * made to take one swallows the operand after it.
 */
MU_TEST(test_cli_one_option_sets_only_its_field) {
	static const struct {
		const char *args[5];	/* NULL-terminated */
		bool own_operands;
		void (*want)(struct cli_snap *);
	} rows[] = {
		{ { "-d" }, false, w_dedupe },
		{ { "-r" }, false, w_recurse },
		{ { "-b", "64K" }, false, w_bs64k },
		{ { "-b64K" }, false, w_bs64k },
		{ { "-v" }, false, w_verbose },
		{ { "--debug" }, false, w_debug },
		{ { "--hashfile=h.db" }, false, w_hashfile },
		{ { "--hashfile", "h.db" }, false, w_hashfile },
		{ { "--io-threads=3" }, false, w_io3 },
		{ { "--io-threads", "3" }, false, w_io3 },
		{ { "--cpu-threads=5" }, false, w_cpu5 },
		{ { "--cpu-threads", "5" }, false, w_cpu5 },
		{ { "--skip-zeroes" }, false, w_zeroes },
		{ { "--skip-readonly-subvols" }, false, w_skip_ro },
		{ { "--no-skip-readonly-subvols" }, false, w_none },
		{ { "--dedupe-options=partial" }, false, w_partial },
		{ { "--dedupe-options", "partial" }, false, w_partial },
		{ { "--dedupe-options=nosame" }, false, w_nosame },
		{ { "--dedupe-options=only_whole_files" }, false, w_whole },
		{ { "--dedupe-options=same,nopartial,noonly_whole_files" }, false,
		  w_none },
		{ { "-B", "7" }, false, w_batch7 },
		{ { "--batchsize=7" }, false, w_batch7 },
		{ { "--batchsize", "7" }, false, w_batch7 },
		{ { "--progress=json" }, false, w_json_progress },
		{ { "--progress", "json" }, false, w_json_progress },
		{ { "-q" }, false, w_quiet },
		{ { "--quiet" }, false, w_quiet },
		{ { "--no-color" }, false, w_no_color },
		{ { "-m", "2K" }, false, w_min2k },
		{ { "--min-filesize=2K" }, false, w_min2k },
		{ { "--min-filesize", "2K" }, false, w_min2k },
		{ { "--max-filesize=3K" }, false, w_max3k },
		{ { "--max-filesize", "3K" }, false, w_max3k },
		{ { "--exclude=*.iso" }, false, w_exclude },
		{ { "--exclude", "*.iso" }, false, w_exclude },
		{ { "-L", "--hashfile=h.db" }, true, w_list },
		{ { "--stats", "--hashfile=h.db" }, true, w_stats },
		{ { "--history", "--hashfile=h.db" }, true, w_history },
		{ { "--json", "--hashfile=h.db" }, true, w_json },
		{ { "--prune-block-hashes", "--hashfile=h.db" }, true, w_prune },
		{ { "-R", "--hashfile=h.db", "dir" }, true, w_remove },
		{ { "-" }, true, w_stdin },
		/* The operand right after a flag is still an operand. */
		{ { "--quiet", "dir" }, true, w_quiet },
		{ { "-q", "dir" }, true, w_quiet },
		{ { "--no-color", "dir" }, true, w_no_color },
		{ { "--skip-zeroes", "dir" }, true, w_zeroes },
	};
	static char msg[512];

	for (size_t i = 0; i < ARRAY_SIZE(rows); i++) {
		_cleanup_(cli_done) struct cli_run r;
		const char *a[ARRAY_SIZE(rows[i].args) + 2] = { NULL };
		struct cli_snap want = cli_snap_defaults(), got;
		const char *field;
		size_t n = 0;

		while (rows[i].args[n]) {
			a[n] = rows[i].args[n];
			n++;
		}
		if (!rows[i].own_operands)
			a[n++] = "dir";
		cli(&r, a[0], a[1], a[2], a[3], a[4], a[5], NULL);
		snprintf(msg, sizeof(msg), "row %zu (%s %s): status %d, "
			 "stderr \"%s\"", i, a[0], a[1] ? a[1] : "",
			 (int)r.status, r.err);
		mu_assert(r.status == CLI_RUN && !*r.err && !*r.out, msg);

		rows[i].want(&want);
		got = cli_snap_of(&r);
		field = cli_snap_diff(&want, &got);
		snprintf(msg, sizeof(msg), "row %zu (%s %s): %s is not what the "
			 "option alone sets", i, a[0], a[1] ? a[1] : "",
			 field ? field : "");
		mu_assert(field == NULL, msg);
	}
}

/* The lower bound is 1, inclusive (#284); 0 stays refused. */
MU_TEST(test_cli_one_is_the_smallest_size_and_count) {
	struct cli_run r;

	cli(&r, "-m", "1", "-B", "1", "--max-filesize=1", "--io-threads=1",
	    "--cpu-threads=1", "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_string_eq("", r.err);
	mu_check(r.req.opts.min_filesize == 1);
	mu_check(r.req.opts.max_filesize == 1);
	mu_assert_int_eq(1, r.req.opts.batch_size);
	mu_assert_int_eq(1, r.req.opts.io_threads);
	mu_assert_int_eq(1, r.req.opts.cpu_threads);
	cli_done(&r);

	cli(&r, "-m", "0", "dir", NULL);
	cli_refuses(&r, "Error: --min-filesize must be from 1 to "
		    "18446744073709551615, \"0\" found\n");
	cli_done(&r);
	cli(&r, "--max-filesize=0", "dir", NULL);
	cli_refuses(&r, "Error: --max-filesize must be from 1 to "
		    "18446744073709551615, \"0\" found\n");
	cli_done(&r);
	cli(&r, "-B", "0", "dir", NULL);
	cli_refuses(&r, "Error: -B must be from 1 to 2147483648, \"0\" found\n");
	cli_done(&r);
}

/*
 * The last --hashfile wins, and the earlier string is freed (the ASAN leg sees
 * a leak); only the one in use is excluded from the scan.
 */
MU_TEST(test_cli_a_second_hashfile_replaces_the_first) {
	_cleanup_(cli_done) struct cli_run r;
	_cleanup_(freep) char *first = absolute_path("cli-first.db");
	_cleanup_(freep) char *second = absolute_path("cli-second.db");

	cli(&r, "--hashfile=cli-first.db", "--hashfile", "cli-second.db",
	    "dir", NULL);
	mu_assert_int_eq(CLI_RUN, r.status);
	mu_assert_string_eq("cli-second.db", r.req.opts.hashfile);
	exclude_compile();
	mu_check(is_excluded(second, false));
	mu_check(!is_excluded(first, false));
}
