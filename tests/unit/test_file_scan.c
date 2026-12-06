/*
 * The listing consumer: rename detection, the inode set, the probe.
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
	uint64_t before[SCAN_SKIP__COUNT], after[SCAN_SKIP__COUNT];

	filescan_get_skips(before);
	mu_check(__scan_file("/nowhere", NULL, &st) == 0);
	filescan_get_skips(after);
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
	unsigned int tries = fs_lock_get()->dedupe_probe_tries;
	unsigned int unasked = fs_lock_get()->dedupe_probe_unasked;
	enum dedupe_support dedupe = fs_lock_get()->dedupe;
	char path[PATH_MAX];
	bool settled;

	if ((size_t)snprintf(path, sizeof(path), "%s/oans-probe-fifo-%d",
			     test_scratch_dir(), (int)getpid()) >= sizeof(path))
		abort();
	unlink(path);
	if (mkfifo(path, 0444))
		abort();

	sigemptyset(&sa.sa_mask);
	sigaction(SIGALRM, &sa, &old);
	alarm(2);
	settled = fs_dedupe_probe_settled(path, &st);
	alarm(0);
	sigaction(SIGALRM, &old, NULL);
	unlink(path);

	mu_check(settled);
	mu_check(fs_lock_get()->dedupe_probe_tries == tries);
	mu_check(fs_lock_get()->dedupe_probe_unasked == unasked);
	mu_check(fs_lock_get()->dedupe == dedupe);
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

MU_TEST(test_seen_inode) {
	/*
	 * The scan skips a dirent whose (ino, subvol) was already written this
	 * scan (a further hardlink to one inode), which is how the batched
	 * writer avoids re-storing - and corrupting - a pending filerec. The
	 * match must be exact on both fields: a hash collision that reported a
	 * distinct inode as "seen" would silently drop a real file.
	 */
	seen_inodes_init();
	mu_check(seen_inodes.keys != NULL);

	mu_check(seen_inode(42, 7) == false);
	mark_inode_seen(42, 7);
	mu_check(seen_inode(42, 7) == true);	/* the hardlink is skipped */

	/* Same ino in another subvol, or another ino here, is a different file
	 * and must not be reported as seen. */
	mu_check(seen_inode(42, 8) == false);
	mu_check(seen_inode(43, 7) == false);

	/* Values whose 64-bit fields are swapped must not alias each other. */
	mark_inode_seen(7, 42);
	mu_check(seen_inode(7, 42) == true);
	mu_check(seen_inode(42, 7) == true);

	/* Stress the grow/rehash path (initial capacity is 1024): insert many
	 * distinct keys, then verify exact membership survives the resizes. */
	for (uint64_t n = 0; n < 5000; n++)
		mark_inode_seen(1000 + n, n & 3);
	for (uint64_t n = 0; n < 5000; n++)
		mu_check(seen_inode(1000 + n, n & 3) == true);
	mu_check(seen_inode(1000 + 5000, 0) == false);	/* never inserted */
	mu_check(seen_inode(999, 0) == false);

	seen_inodes_free();
}
