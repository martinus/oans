/*
 * The listing consumer: rename detection, the probe.
 *
 * Compiled as part of tu_scan.c, which is where the sources these tests reach
 * into are #included.
 */
/*
 * A file the walk queued can be something else by the time the consumer gets
 * it. That used to abort the run, losing the open write batch (#278); it is
 * skipped and counted, before anything touches the hashfile.
 */
MU_TEST(test_a_file_that_became_a_directory_is_skipped) {
	struct statx st = { .stx_mode = S_IFDIR | 0755 };
	struct filescan fs = {0};
	uint64_t before[SCAN_SKIP__COUNT], after[SCAN_SKIP__COUNT];

	filescan_get_skips(&fs.stats, before);
	mu_check(__scan_file(&fs, "/nowhere", NULL, &st) == 0);
	filescan_get_skips(&fs.stats, after);
	mu_check(after[SCAN_SKIP_NOT_REGULAR] ==
		 before[SCAN_SKIP_NOT_REGULAR] + 1);
}

static void probe_alarm(int sig) { (void)sig; }

/*
 * The FIDEDUPERANGE probe opens a file the walk listed as regular, and a FIFO
 * may sit at that name by now. A 0444 one fails the read-write open with
 * EACCES, and a plain read-only fallback then waits for a writer, holding up
 * the whole walk. It must neither block nor be counted: it says nothing about
 * the filesystem. An alarm without SA_RESTART turns a blocked open into
 * EINTR, so a regression fails here instead of hanging the suite.
 */
MU_TEST(test_the_probe_skips_a_fifo_without_blocking) {
	struct statx st = { .stx_mode = S_IFREG | 0444, .stx_size = 1 << 20,
			    .stx_uid = geteuid() };
	struct sigaction sa = { .sa_handler = probe_alarm }, old;
	struct fs_lock lock;
	struct scan_walk walk = {0};
	struct scan_stats stats = {0};
	struct locked_fs before;
	char path[PATH_MAX];
	bool settled;

	if ((size_t)snprintf(path, sizeof(path), "%s/oans-probe-fifo-%d",
			     test_scratch_dir(), (int)getpid()) >= sizeof(path))
		abort();
	unlink(path);
	if (mkfifo(path, 0444))
		abort();

	fs_lock_init(&lock, &stats);
	before = *fs_lock_get(&lock);
	sigemptyset(&sa.sa_mask);
	sigaction(SIGALRM, &sa, &old);
	alarm(2);
	settled = fs_dedupe_probe_settled(&lock, &walk, path, &st);
	alarm(0);
	sigaction(SIGALRM, &old, NULL);
	unlink(path);

	mu_check(settled);
	mu_check(fs_lock_get(&lock)->dedupe_probe_tries ==
		 before.dedupe_probe_tries);
	mu_check(fs_lock_get(&lock)->dedupe_probe_unasked ==
		 before.dedupe_probe_unasked);
	mu_check(fs_lock_get(&lock)->dedupe == before.dedupe);
	fs_lock_free(&lock);
}

MU_TEST(test_is_file_renamed) {
	char *new_path = "/tmp/somefile";
	char *path_in_db = "/tmp/somefile";

	mu_check(is_file_renamed(path_in_db, new_path) == false);

	path_in_db = "/tmp/anotherfile";
	mu_check(is_file_renamed(path_in_db, new_path) == true);

	/*
	 * Diffents path but the old one still exists.
	 * We use our own file to simulate a hard link
	 */
	mu_check(is_file_renamed(exec_path, new_path) == false);
}
