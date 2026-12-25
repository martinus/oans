/*
 * The listing consumer: rename detection, the probe, the row batch.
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
	struct walk_stat st = { .mode = S_IFDIR | 0755 };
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
	struct walk_stat st = { .mode = S_IFREG | 0444, .size = 1 << 20,
				.uid = geteuid() };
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

/* A directory of the test's own, gone when it returns. */
static void scratch_cleanup(char (*dir)[PATH_MAX])
{
	scratch_remove(*dir);
}

/*
 * A file visited under another name than its row's is a hard link only while
 * the old name still is that inode, on that device: the name may be gone, or
 * be another file's by now (two files swapped, a log rotated). Nor does a link
 * this run leaves out keep the row, or the prune drops it and the file is
 * missing from the dedupe phase; one outside the roots does.
 */
MU_TEST(test_a_row_moves_when_its_name_is_stale) {
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	char a[PATH_MAX], b[PATH_MAX];
	g_autofree char *a_link = NULL, *a_skip = NULL, *gone = NULL;
	struct scan_rootset roots = { .recurse = true };
	struct walk_stat ws;
	struct stat st;
	bool before, outside, left_out, itself, plain;

	scratch_make(dir, "rename");
	scratch_file(dir, "a", 1, 'a', a);
	scratch_file(dir, "b", 1, 'b', b);
	a_link = g_build_filename(dir, "a_link", NULL);
	a_skip = g_build_filename(dir, "a.skip", NULL);
	gone = g_build_filename(dir, "gone", NULL);
	if (link(a, a_link) || link(a, a_skip) || stat(a, &st))
		abort();
	ws = (struct walk_stat){ .ino = st.st_ino, .dev = st.st_dev };

	mu_check(!row_name_is_stale(&roots, a, a, &ws));
	mu_check(!row_name_is_stale(&roots, NULL, a, &ws));
	mu_check(!row_name_is_stale(&roots, a_link, a, &ws));
	mu_check(row_name_is_stale(&roots, b, a, &ws));
	mu_check(row_name_is_stale(&roots, gone, a, &ws));
	/* Another subvolume's inode of the same number. */
	ws.dev++;
	mu_check(row_name_is_stale(&roots, a_link, a, &ws));
	ws.dev--;

	exclude_free();
	if (add_exclude_pattern("*.skip"))
		abort();
	exclude_compile();
	scan_roots_begin(&roots);
	before = row_name_is_stale(&roots, a_skip, a, &ws);
	g_hash_table_insert(roots.roots, g_strdup("/elsewhere"),
			    GINT_TO_POINTER(1));
	outside = row_name_is_stale(&roots, a_skip, a, &ws);
	/* A directory root, as scan_roots_add() records it (ROOT_DIR). */
	g_hash_table_insert(roots.roots, g_strdup(dir), GINT_TO_POINTER(1));
	left_out = row_name_is_stale(&roots, a_skip, a, &ws);
	itself = row_name_is_stale(&roots, a_skip, a_skip, &ws);
	plain = row_name_is_stale(&roots, a_link, a, &ws);
	scan_roots_free(&roots);
	exclude_free();

	mu_check(!before);
	mu_check(!outside);
	mu_check(left_out);
	mu_check(!itself);
	mu_check(!plain);
}

/*
 * The consumer's row batch (row_batch_add(), row_batch_flush()): file rows
 * written several under one take of the write lock, then queued for hashing.
 *
 * The fixture is a scan with a writer on the in-memory database and no csum
 * workers, so whatever the consumer queues stays in the queue for the test to
 * read. Inodes 910000 and up are this file's.
 */
static void rb_init(struct filescan *fs)
{
	memset(fs, 0, sizeof(*fs));
	fs->writer = scanw_open(NULL);
	if (!fs->writer)
		abort();
	scan_seen_init(&fs->seen);
	g_mutex_init(&fs->hash.q.lock);
	g_cond_init(&fs->hash.q.cond);
}

/*
 * Pop from the csum queue's largest non-empty bucket, or NULL once drained,
 * blocking on an empty queue: workq_pop() as a worker's blocking pop calls it.
 * The suite's (test_scan_hash.c, test_progress.c too); the workers go through
 * worker_next().
 */
static struct file_to_scan *scan_workq_pop(struct scan_workq *q)
{
	struct file_to_scan *file;

	workq_pop(q, NULL, WORKQ_FOREVER, false, &file);
	return file;
}

/* The files the consumer queued, in queue order; they all share a bucket. */
static unsigned int rb_queued(struct filescan *fs, int64_t *ids,
			      unsigned int max)
{
	struct file_to_scan *f;
	unsigned int n = 0;

	fs->hash.q.draining = true;	/* an empty pop returns, not waits */
	while ((f = scan_workq_pop(&fs->hash.q))) {
		if (n < max)
			ids[n] = f->fileid;
		n++;
		free(f->path);
		free(f->resume);
		free(f);
	}
	fs->hash.q.draining = false;
	return n;
}

/*
 * The fixture's cleanup, also on a failed check's early return: a writer left
 * with its batch open locks the shared in-memory database against every later
 * test, so one failure would read as many.
 */
static void rb_free(struct filescan *fs)
{
	int64_t ignored;

	if (fs->walk.dirq)
		scan_walk_finish(&fs->walk);
	for (unsigned int i = 0; i < fs->rows.n; i++)
		file_cleanup(&fs->rows.rows[i].f);
	fs->rows.n = 0;
	scan_read_flush(fs);
	rb_queued(fs, &ignored, 0);
	scanw_close(fs->writer);
	fs->writer = NULL;
	scan_seen_free_inodes(&fs->seen);
	scan_seen_free_files(&fs->seen);
	g_cond_clear(&fs->hash.q.cond);
	g_mutex_clear(&fs->hash.q.lock);
}

static void rb_add_sized(struct filescan *fs, const char *name, uint64_t ino,
			 size_t size)
{
	struct file f = { .ino = ino, .size = size, .mtime = 1,
			  .dedupe_seq = 1 };

	if (file_set_filename(&f, name))
		abort();
	row_batch_add(fs, &f);
	mu_check(f.filename == NULL);	/* the batch owns it */
}

static void rb_add(struct filescan *fs, const char *name, uint64_t ino)
{
	rb_add_sized(fs, name, ino, 4096);
}

static uint64_t rb_lock_takes(void)
{
	struct dbfile_lock_stats s;

	dbfile_get_thread_lock_stats(&s);
	return s.total;
}

/*
 * Rows wait in the batch, unwritten and unqueued, until it is written: then
 * all of them under one take of the lock, each file marked seen and queued
 * with its own row's id, in the order they came.
 */
MU_TEST(test_batched_rows_are_written_under_one_lock_and_queued_in_order) {
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[4] = {0};
	uint64_t takes;

	rb_init(&fs);
	takes = rb_lock_takes();
	rb_add(&fs, "/rb/a", 910001);
	rb_add(&fs, "/rb/b", 910002);
	rb_add(&fs, "/rb/c", 910003);
	mu_assert_int_eq(0, rb_lock_takes() - takes);
	mu_check(!scan_seen_inode(&fs.seen, 910001, 0));

	row_batch_flush(&fs);
	mu_assert_int_eq(1, rb_lock_takes() - takes);
	mu_assert_int_eq(0, fs.rows.n);
	mu_assert_int_eq(3, rb_queued(&fs, ids, 4));
	mu_check(ids[0] > 0 && ids[0] < ids[1] && ids[1] < ids[2]);
	for (unsigned int i = 0; i < 3; i++) {
		mu_check(scan_seen_inode(&fs.seen, 910001 + i, 0));
		mu_check(scan_seen_file(&fs.seen, ids[i]));
	}
}

/* A full batch is written as the row that fills it comes in. */
MU_TEST(test_a_full_row_batch_is_written_at_once) {
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[1];
	char name[32];

	rb_init(&fs);
	for (unsigned int i = 0; i < ROW_BATCH_MAX + 1; i++) {
		snprintf(name, sizeof(name), "/rb/full%u", i);
		rb_add(&fs, name, 910100 + i);
	}
	mu_assert_int_eq(1, fs.rows.n);
	mu_assert_int_eq(ROW_BATCH_MAX, rb_queued(&fs, ids, 0));
	row_batch_flush(&fs);
}

/*
 * A batch whose files reach ROW_BATCH_BYTES is written at once, however few
 * rows it has: on a warm tree the walk stays ahead of the consumer, so the
 * file queue never runs empty, and the one big changed file among thousands
 * of unchanged ones waited for the end of the walk to be hashed. The next
 * batch counts from zero again.
 */
MU_TEST(test_a_batch_holding_a_big_file_is_written_at_once) {
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[3] = {0};

	rb_init(&fs);
	rb_add(&fs, "/rb/small", 910151);
	mu_assert_int_eq(1, fs.rows.n);
	rb_add_sized(&fs, "/rb/big", 910152, ROW_BATCH_BYTES - 4096);
	mu_assert_int_eq(0, fs.rows.n);
	mu_assert_int_eq(2, rb_queued(&fs, ids, 3));

	rb_add(&fs, "/rb/after", 910153);
	mu_assert_int_eq(1, fs.rows.n);
}

/*
 * The batch through the consumer itself (__scan_file()): two new files wait in
 * it, and a second link to the one that came last has it written first, then
 * is skipped. A batch check that matches any inode writes every row alone; one
 * that looks only at the first row gives the link a row of its own, which
 * replaces the first link's (INSERT OR REPLACE on UNIQUE(ino, subvol)) while
 * that row's id is queued.
 */
MU_TEST(test_the_consumer_batches_new_rows_and_flushes_for_a_waiting_link) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct walk_stat a = { .mode = S_IFREG | 0644, .ino = 910451,
			       .size = 4096, .mtime = 1000000000 };
	struct walk_stat b = a;
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[3] = {0};

	b.ino = 910452;
	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/ca", db, &a));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/cb", db, &b));
	mu_assert_int_eq(2, fs.rows.n);
	mu_assert_int_eq(0, rb_queued(&fs, ids, 3));

	mu_assert_int_eq(0, __scan_file(&fs, "/rb/cb_link", db, &b));
	mu_assert_int_eq(0, fs.rows.n);
	mu_assert_int_eq(2, rb_queued(&fs, ids, 3));
	mu_check(scan_seen_inode(&fs.seen, 910452, 0));
}

/*
 * A row that fails drops its own file only (#274): it is not queued with an id
 * it never got, and its inode stays unseen, so a later link may try again.
 */
MU_TEST(test_a_failed_row_drops_only_its_own_file) {
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[4] = {0};

	rb_init(&fs);
	scanw_set_fault(fs.writer, &(struct scanw_fault){
				.step = SCANW_SAVEPOINT, .nth = 2 });
	rb_add(&fs, "/rb/fa", 910201);
	rb_add(&fs, "/rb/fb", 910202);
	rb_add(&fs, "/rb/fc", 910203);
	row_batch_flush(&fs);

	mu_check(!filescan_batch_lost(&fs));
	mu_assert_int_eq(2, rb_queued(&fs, ids, 4));
	mu_check(scan_seen_inode(&fs.seen, 910201, 0));
	mu_check(!scan_seen_inode(&fs.seen, 910202, 0));
	mu_check(scan_seen_inode(&fs.seen, 910203, 0));
}

/*
 * A batch lost while its rows are written hands out none of their ids: the
 * transaction that gave them is gone, and the next insert would reuse them.
 */
MU_TEST(test_a_lost_batch_queues_none_of_its_rows) {
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[4] = {0};

	rb_init(&fs);
	scanw_set_fault(fs.writer, &(struct scanw_fault){
				.step = SCANW_RELEASE, .nth = 2 });
	rb_add(&fs, "/rb/la", 910301);
	rb_add(&fs, "/rb/lb", 910302);
	row_batch_flush(&fs);

	mu_check(filescan_batch_lost(&fs));
	mu_assert_int_eq(0, rb_queued(&fs, ids, 4));
	mu_check(!scan_seen_inode(&fs.seen, 910301, 0));
	mu_assert_int_eq(0, fs.rows.n);
}

/*
 * A second link to an inode whose row still waits in the batch: the seen-inode
 * set does not know it yet, so the row is written first and the link skipped.
 * Otherwise both rows go in, the second replacing the first (INSERT OR REPLACE
 * on UNIQUE(ino, subvol)) while the first's id is queued for hashing.
 */
MU_TEST(test_a_hardlink_to_a_waiting_row_is_skipped) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct walk_stat st = { .mode = S_IFREG | 0644, .ino = 910401,
				.size = 4096, .mtime = 1000000000 };
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[2] = {0};

	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/link1", db, &st));
	mu_assert_int_eq(1, fs.rows.n);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/link2", db, &st));
	mu_assert_int_eq(0, fs.rows.n);
	mu_assert_int_eq(1, rb_queued(&fs, ids, 2));
}

/*
 * Two files swapped: each one's row holds the other's path by now. Storing the
 * first replaces both old rows, and the second comes with an id read before
 * that. It must get a row of its own, and leave the first one's alone: a
 * worker is about to write the first file's hashes under the id it was given.
 */
MU_TEST(test_two_swapped_files_each_get_a_row_of_their_own) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[3] = {0}, was_a, was_b;
	struct file a = {0}, b = {0}, got = {0};

	was_a = put_file(db, "/rb/sw_a", 910461, 0);
	was_b = put_file(db, "/rb/sw_b", 910462, 0);
	mu_check(was_b > was_a);
	rb_init(&fs);
	/* First the one taking the path of the highest id: reuse shows there. */
	a = (struct file){ .id = was_a, .ino = 910461, .size = 4096,
			   .mtime = 1, .dedupe_seq = 1 };
	b = (struct file){ .id = was_b, .ino = 910462, .size = 4096,
			   .mtime = 1, .dedupe_seq = 1 };
	if (file_set_filename(&a, "/rb/sw_b") ||
	    file_set_filename(&b, "/rb/sw_a"))
		abort();
	row_batch_add(&fs, &a);
	row_batch_add(&fs, &b);
	row_batch_flush(&fs);

	mu_assert_int_eq(2, rb_queued(&fs, ids, 3));
	/* New ids, never one a file of this scan already had. */
	mu_check(ids[0] > was_b);
	mu_check(ids[1] > ids[0]);

	mu_assert_int_eq(0, dbfile_describe_file(db, 910461, 0, &got));
	mu_check(got.id == ids[0]);
	mu_assert_string_eq("/rb/sw_b", got.filename);
	file_cleanup(&got);
	mu_assert_int_eq(0, dbfile_describe_file(db, 910462, 0, &got));
	mu_check(got.id == ids[1]);
	mu_assert_string_eq("/rb/sw_a", got.filename);
	file_cleanup(&got);
}

/*
 * The consumer writes its waiting rows before it waits on an empty walk: held
 * across the wait, their files would sit unhashed while the walk is slow. A
 * helper thread plays the walk: it hands over a file only once the waiting
 * row's file is in the csum queue, or after 2 s, so a consumer that waits
 * first returns late and fails rather than hangs.
 */
struct rb_walker {
	struct filescan *fs;
	bool saw;
};

static gpointer rb_slow_walker(gpointer arg)
{
	struct rb_walker *rw = arg;
	struct statx st = { .stx_mode = S_IFREG | 0644 };

	for (unsigned int i = 0; i < 2000 && !rw->saw; i++) {
		g_mutex_lock(&rw->fs->hash.q.lock);
		rw->saw = rw->fs->hash.q.occupied != 0;
		g_mutex_unlock(&rw->fs->hash.q.lock);
		if (!rw->saw)
			g_usleep(1000);
	}
	scan_walk_push_file(&rw->fs->walk, "/rb/next", &st);
	return NULL;
}

MU_TEST(test_waiting_rows_are_written_before_the_consumer_waits_on_the_walk) {
	_cleanup_(rb_free) struct filescan fs;
	struct rb_walker rw = { .fs = &fs };
	const struct scan_item *it;
	GThread *t;
	int64_t ids[1];

	rb_init(&fs);
	scan_walk_begin(&fs.walk, &walk_ops, &fs, &fs.stats, 1, false);
	rb_add(&fs, "/rb/w", 910501);
	hang_guard(__func__);
	t = g_thread_new("rb-walker", rb_slow_walker, &rw);
	it = walk_fileq_pop(&fs);
	g_thread_join(t);
	hang_unguard();

	mu_check(it != NULL);
	mu_check(rw.saw);
	mu_assert_int_eq(1, rb_queued(&fs, ids, 1));
}

/*
 * The walk can end without the consumer ever finding the queue empty: the end
 * marker comes right behind the last file. The rows still waiting then are
 * written and queued before the consume loop returns.
 */
MU_TEST(test_the_last_rows_are_written_when_the_walk_ends) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct statx st = { .stx_mode = S_IFREG | 0644, .stx_size = 4096,
			    .stx_mtime = { .tv_sec = 1 } };
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[3] = {0};
	int ret;

	rb_init(&fs);
	/* Settled, so the consume loop asks no file for FIDEDUPERANGE. */
	fs.lock.fs.dedupe = DEDUPE_SUPPORT_YES;
	scan_walk_begin(&fs.walk, &walk_ops, &fs, &fs.stats, 1, false);
	st.stx_ino = 910601;
	scan_walk_push_file(&fs.walk, "/rb/end1", &st);
	st.stx_ino = 910602;
	scan_walk_push_file(&fs.walk, "/rb/end2", &st);

	/* Checked after the unguard, as hang_guard() says. */
	hang_guard(__func__);
	ret = filescan_walk_run(&fs, db);
	hang_unguard();
	mu_assert_int_eq(0, ret);
	mu_assert_int_eq(0, fs.rows.n);
	mu_assert_int_eq(2, rb_queued(&fs, ids, 3));
}

/*
 * Seeding can fail after the walk began (a list on stdin that cannot be read),
 * and then nothing runs it. The queues used to leak, with exit status 42 under
 * valgrind.
 */
MU_TEST(test_a_walk_that_never_ran_is_freed_with_the_scan) {
	struct filescan_params params = { .hash_threads = 1, .walk_threads = 1 };
	struct filescan fs;

	filescan_init(&fs, &params, 0);
	filescan_walk_begin(&fs);
	mu_check(fs.walk.dirq != NULL);
	filescan_free(&fs);
	mu_check(fs.walk.dirq == NULL);
	filescan_release(&fs);
}

/* A scan notes the clock before it hashes, or it copies no file's hashes. */
MU_TEST(test_the_scan_knows_when_it_began) {
	struct filescan_params params = { .hash_threads = 1, .walk_threads = 1 };
	uint64_t before = change_clock_ns(), began;
	struct filescan fs;

	filescan_init(&fs, &params, 0);
	began = fs.hash.change_clock_start;
	filescan_free(&fs);
	filescan_release(&fs);
	mu_check(before > 0);
	mu_check(began >= before && began <= change_clock_ns());
}

/*
 * The layout copy is off without extent hashes, by whose rows a donor is
 * checked: every copy would be declined at the write and the file opened twice.
 */
MU_TEST(test_the_layout_copy_needs_extent_hashes) {
	bool on[2][2];

	for (unsigned int wanted = 0; wanted < 2; wanted++) {
		for (unsigned int extents = 0; extents < 2; extents++) {
			struct filescan_params params = {
				.hash_threads = 1, .walk_threads = 1,
				.layout_copy = wanted,
				.hash.extent_hashes = extents,
			};
			struct filescan fs;

			filescan_init(&fs, &params, 0);
			on[wanted][extents] = layout_copy_on(&fs.layout);
			filescan_free(&fs);
			filescan_release(&fs);
		}
	}
	mu_check(!on[0][0] && !on[0][1] && !on[1][0]);
	mu_check(on[1][1]);
}

/*
 * The listing read transaction is refreshed once COMMIT_INTERVAL_SEC is up,
 * but the consumer looks at the clock for it only every READ_TICK_FILES
 * files: a snapshot overdue since it opened is still the same one after the
 * files before the look, and a new one after it (#261: one never refreshed
 * pins the WAL).
 */
MU_TEST(test_the_listing_snapshot_is_refreshed_at_the_next_look_at_the_clock) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(rb_free) struct filescan fs;
	double stale, before, after;
	bool kept = true, refreshed = true;

	rb_init(&fs);
	scan_read_tick(&fs, db);
	mu_check(fs.read_open);
	/* Twice: the count starts over at each look. */
	for (unsigned int round = 0; round < 2; round++) {
		fs.read_start -= 2 * COMMIT_INTERVAL_SEC;	/* overdue */
		stale = fs.read_start;
		for (unsigned int i = 1; i < READ_TICK_FILES; i++) {
			scan_read_tick(&fs, db);
			kept = kept && fs.read_start == stale;
		}
		before = elapsed_seconds();
		scan_read_tick(&fs, db);
		after = elapsed_seconds();
		/* Now, read at the look, not left over from the last one. */
		refreshed = refreshed && fs.read_open &&
			    fs.read_start >= before && fs.read_start <= after;
	}
	mu_assert(kept, "the clock was read before READ_TICK_FILES files");
	mu_assert(refreshed, "an overdue snapshot was kept");
}

/*
 * The summary's "Files scanned": every regular file the consumer is handed,
 * with its size, whether or not it needs hashing; not a file that stopped
 * being one, and a second link to an inode not again (an rsnapshot tree
 * would show many times its size).
 */
MU_TEST(test_the_consumer_counts_each_regular_file_it_examines) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct walk_stat a = { .mode = S_IFREG | 0644, .ino = 910701,
			       .size = 4096, .mtime = 1000000000 };
	struct walk_stat b = a, dir = { .mode = S_IFDIR | 0755 };
	_cleanup_(rb_free) struct filescan fs;
	struct scan_totals t;

	b.ino = 910702;
	b.size = 10000;
	b.nlink = 3;	/* rsnapshot: one link per snapshot */
	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xa", db, &a));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xb", db, &b));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xdir", db, &dir));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xb_link", db, &b));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xb_link2", db, &b));
	row_batch_flush(&fs);
	filescan_get_totals(&fs.stats, &t);
	mu_check(t.files == 2);
	mu_check(t.bytes == 14096);
	mu_check(t.hashed_files == 0);
}

/*
 * The link set keys on (ino, subvol): a btrfs snapshot repeats inode numbers,
 * and a hard-linked file in each snapshot is a separate file to count.
 */
MU_TEST(test_the_link_set_counts_an_inode_once_per_subvolume) {
	struct scan_seen s;

	scan_seen_init(&s);
	mu_check(scan_seen_first_link(&s, 910901, 256));
	mu_check(scan_seen_first_link(&s, 910901, 257));
	mu_check(!scan_seen_first_link(&s, 910901, 256));
	mu_check(!scan_seen_first_link(&s, 910901, 257));
	scan_seen_free_inodes(&s);
}

/*
 * A rerun: the first link's row is up to date, so the scan writes none and
 * the seen-inode set never learns the inode; the second link (a rename to
 * the hashfile) must still not count as scanned again. Nor is it looked up:
 * on a tree of hard links that is most of the rerun, and a file changed since
 * the first link would move to this one's name.
 */
MU_TEST(test_a_link_to_an_up_to_date_file_is_scanned_once) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct walk_stat st = { .mode = S_IFREG | 0644, .ino = 910801,
				.size = 4096, .nlink = 2, .mtime = 1000 };
	_cleanup_(rb_free) struct filescan fs;
	struct scan_totals t;
	int64_t ids[2] = {0};

	put_file(db, "/rb/up1", 910801, 0);
	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/up1", db, &st));
	mu_assert_int_eq(0, fs.rows.n);		/* up to date: no row */
	mu_check(!scan_seen_inode(&fs.seen, 910801, 0));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/up1_link", db, &st));
	st.mtime++;
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/up1_link", db, &st));
	row_batch_flush(&fs);
	mu_assert_int_eq(0, rb_queued(&fs, ids, 2));
	filescan_get_totals(&fs.stats, &t);
	mu_check(t.files == 1);
	mu_check(t.bytes == 4096);
}

/*
 * An up-to-date row is kept unless an older binary may have got it wrong. One
 * without FILE_ZERO_RUN_CHECKED is hashed again if its file has a whole block
 * of hole, and one whose file cannot be mapped is kept, but not in silence: the
 * file is named (/proc has no FIEMAP), and one whose extents changed all the
 * while is called that, not "Resource temporarily unavailable".
 */
MU_TEST(test_a_row_hashed_with_a_hole_in_it_is_rehashed) {
	const unsigned int old = FILE_SCAN_CHECKED & ~FILE_ZERO_RUN_CHECKED;
	const size_t size = 2 * blocksize;
	struct fiemap *fm = NULL;
	bool dense, sparse, marked, unmapped, named, unstable, changed;
	char dir[PATH_MAX], path[2][PATH_MAX];
	struct capture c;
	char *out, *err;
	unsigned int mark = 0;
	int fd;

	scratch_make(dir, "recheck");
	scratch_file(dir, "dense", size, 'x', path[0]);
	scratch_file(dir, "sparse", size / 2, 'x', path[1]);
	if (truncate(path[1], size))
		abort();
	fd = open(path[1], O_RDONLY);
	if (fd >= 0) {
		fm = do_fiemap(fd);
		close(fd);
	}
	dense = scan_row_ok(path[0], size, old, &mark);
	sparse = scan_row_ok(path[1], size, old, &mark);
	marked = scan_row_ok(path[1], size, FILE_SCAN_CHECKED, &mark);
	capture_start(&c);
	unmapped = scan_row_ok("/proc/self/status", size, old, &mark);
	capture_stop(&c, &out, &err);
	named = strstr(err, "/proc/self/status") != NULL;
	g_free(out);
	g_free(err);
	setenv("DUPEREMOVE_FIEMAP_UNSTABLE", "1", 1);
	test_hooks_load();
	capture_start(&c);
	unstable = scan_row_ok(path[0], size, old, &mark);
	capture_stop(&c, &out, &err);
	unsetenv("DUPEREMOVE_FIEMAP_UNSTABLE");
	test_hooks_load();
	changed = strstr(err, "/dense: extents changed while") != NULL;
	g_free(out);
	g_free(err);
	scratch_remove(dir);

	mu_check(unmapped && named);
	mu_check(dense && marked);
	if (!fm) {
		printf("\n[file_scan] skipping %s: no FIEMAP here\n", __func__);
		return;
	}
	free(fm);
	mu_check(!sparse);
	mu_check(unstable && changed);
}

/*
 * A file seeded from its checkpoint is met again by the walk: its row was
 * written, so the second visit is known, also for a file of one link.
 */
MU_TEST(test_a_seeded_file_is_scanned_once) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct walk_stat st = { .mode = S_IFREG | 0644, .ino = 910812,
				.size = 4096, .nlink = 1, .mtime = 1000 };
	_cleanup_(rb_free) struct filescan fs;
	struct scan_totals t;
	int64_t ids[2];

	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/seeded", db, &st));
	row_batch_flush(&fs);
	mu_assert_int_eq(1, rb_queued(&fs, ids, 2));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/seeded", db, &st));
	filescan_get_totals(&fs.stats, &t);
	mu_check(t.files == 1);
}

/* The row of a small file in `dir`, with `flags`, and what the walk saw. */
static struct walk_stat kinds_row(struct dbhandle *db, const char *dir,
				  uint64_t ino, unsigned int flags,
				  struct file *row)
{
	char name[32], path[PATH_MAX];
	int64_t id;

	snprintf(name, sizeof(name), "kinds%" PRIu64, ino);
	scratch_file(dir, name, 1, 'k', path);
	id = put_file(db, path, ino, 0);
	if (dbfile_set_file_flags(db, id, flags) ||
	    dbfile_describe_file(db, ino, 0, row))
		abort();
	return (struct walk_stat){ .mode = S_IFREG | 0644, .ino = ino,
				   .size = row->size, .mtime = row->mtime,
				   .nlink = 1 };
}

static unsigned int kinds_stored(struct dbhandle *db, uint64_t ino)
{
	_cleanup_(file_cleanup) struct file row = {0};

	if (dbfile_describe_file(db, ino, 0, &row))
		abort();
	return row.flags;
}

/*
 * An unchanged file is up to date only if its row has every kind of hash this
 * run needs. One hashed without is hashed again; one hashed with more is not.
 */
MU_TEST(test_a_row_lacking_a_needed_kind_is_not_up_to_date) {
	const unsigned int ext = FILE_EXTENT_HASHES, blk = FILE_BLOCK_HASHES;
	const unsigned int has[] = { 0, ext, blk, ext | blk };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	uint64_t ino = 910900;

	scratch_make(dir, "kinds");
	for (unsigned int i = 0; i < ARRAY_SIZE(has); i++) {
		for (unsigned int j = 0; j < ARRAY_SIZE(has); j++) {
			_cleanup_(file_cleanup) struct file row = {0};
			_cleanup_(rb_free) struct filescan fs;
			struct walk_stat st = kinds_row(db, dir, ++ino, has[i] |
					FILE_SCAN_CHECKED |
					FILE_HASH_KINDS_KNOWN, &row);

			rb_init(&fs);
			fs.params.hash.extent_hashes = has[j] & ext;
			fs.params.hash.block_hashes = has[j] & blk;
			mu_assert_int_eq(0, __scan_file(&fs, row.filename, db,
							&st));
			/* Without only the extent hashes it may be a deduped
			 * file with copies: settled once the walk is over. */
			mu_assert_int_eq((has[j] & ~has[i] & blk) != 0,
					 fs.rows.n);
			rehash_lone_files(&fs, db);
			mu_assert_int_eq((has[j] & ~has[i]) != 0, fs.rows.n);
		}
	}
}

/*
 * Files whose extent rows the dedupe deleted (#469). One with a copy stands,
 * whether the walk came across it or only the hashfile knows it; also when the
 * copy is hashed again in this run and has no row to be found by, as it may
 * turn out the same. One left alone is hashed again, in a generation of this
 * run, unless it cannot be opened. `known` is what the rows say of their kinds.
 */
static void deduped_files_left_alone(unsigned int known)
{
	enum { PAIR1, PAIR2, SEEN, UNSEEN, CHANGED, ITS_COPY, ALONE, GONE, N };
	static const unsigned char group[N] = { 1, 1, 2, 2, 3, 3, 4, 5 };
	const uint64_t ino = 910970;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	g_autofree char *out = NULL, *err = NULL;
	g_autofree char *gone = NULL;
	_cleanup_(rb_free) struct filescan fs;
	struct walk_stat st[N];
	struct file row[N] = {0};
	struct capture cap;
	int before;

	scratch_make(dir, "lone");
	rb_init(&fs);
	fs.params.hash.extent_hashes = true;
	fs.watermark = 7;
	mu_check(!dbfile_create_search_indexes(db));
	/* All rows first: an older binary's gets its bits written during the
	 * scan, and the open batch would lock this handle out. */
	for (int i = 0; i < N; i++) {
		unsigned char digest[DIGEST_LEN];

		st[i] = kinds_row(db, dir, ino + i, 0, &row[i]);
		digest_of(digest, 200 + group[i]);
		if (dbfile_update_scanned_file(db, row[i].id, digest,
					       FILE_SCAN_CHECKED | known, 1))
			abort();
	}
	st[CHANGED].mtime++;
	unlink(row[GONE].filename);
	gone = g_strdup(row[GONE].filename);
	capture_start(&cap);
	for (int i = 0; i < N; i++) {
		if (i != UNSEEN)
			__scan_file(&fs, row[i].filename, db, &st[i]);
		if (i == ALONE)		/* below two roots */
			__scan_file(&fs, row[i].filename, db, &st[i]);
		file_cleanup(&row[i]);
	}
	scanw_close(fs.writer);
	fs.writer = scanw_open(NULL);
	before = (int)fs.rows.n;
	exec(db, "delete from files where ino = 910974");	/* CHANGED */
	rehash_lone_files(&fs, db);
	capture_stop(&cap, &out, &err);

	mu_assert_int_eq(1, before);
	mu_check(fs.rows.rows[0].f.ino == ino + CHANGED);
	mu_assert_int_eq(2, (int)fs.rows.n);
	mu_check(fs.rows.rows[1].f.ino == ino + ALONE);
	mu_check(fs.rows.rows[1].f.dedupe_seq == 8);
	mu_check(fs.rows.rows[1].f.mtime == st[ALONE].mtime);
	/* GONE keeps what it has, without a word on every run. */
	mu_assert_string_eq("", err);
	for (int i = 0; i < SCAN_SKIP__COUNT; i++)
		mu_check(!fs.stats.skips[i]);
	mu_check(fs.seen.nlone == 0);
}

MU_TEST(test_a_deduped_file_left_alone_is_hashed_again) {
	deduped_files_left_alone(FILE_HASH_KINDS_KNOWN);
}

/* 1.16.1 and older deleted the extent rows as well, and said nothing. */
MU_TEST(test_an_older_binarys_deduped_file_is_treated_as_this_ones) {
	deduped_files_left_alone(0);
}

/*
 * A file that kept its extent rows needs no hashing once it is alone: a new
 * generation has the next dedupe look at them, without their addresses, which
 * may be out of date. With a copy it stays as it is,
 * and one whose rows an older binary deleted is hashed again.
 */
MU_TEST(test_a_lone_file_that_kept_its_extents_is_not_hashed) {
	enum { KEPT, NO_ROWS, PAIR1, PAIR2, N };
	static const unsigned char group[N] = { 1, 2, 3, 3 };
	const unsigned int bits = FILE_EXTENT_HASHES | FILE_EXTENTS_KEPT;
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	_cleanup_(rb_free) struct filescan fs;
	g_autofree char *path = NULL;
	struct extent_csum ext = { .poff = 40960, .len = 4096 };
	struct walk_stat st[N];
	struct file row[N] = {0};
	const uint64_t ino = 911010;
	const char *kept, *pair;
	int walked, hashed;

	scratch_make(dir, "kept");
	path = g_strdup_printf("%s/hashfile", dir);
	db = dbfile_open_handle(path);
	if (!db || dbfile_create_search_indexes(db))
		abort();
	for (int i = 0; i < N; i++) {
		unsigned char digest[DIGEST_LEN];

		st[i] = kinds_row(db, dir, ino + i, 0, &row[i]);
		digest_of(digest, 220 + group[i]);
		if (dbfile_update_scanned_file(db, row[i].id, digest,
				FILE_SCAN_CHECKED | FILE_HASH_KINDS_KNOWN |
				(i == PAIR2 ? 0 : bits), 1) ||
		    (i != NO_ROWS &&
		     dbfile_store_extent_hashes(db, row[i].id, 1, &ext)))
			abort();
	}
	rb_init(&fs);
	scanw_close(fs.writer);
	fs.writer = scanw_open(path);
	fs.params.hash.extent_hashes = true;
	fs.watermark = 7;
	for (int i = 0; i < N; i++) {
		__scan_file(&fs, row[i].filename, db, &st[i]);
		file_cleanup(&row[i]);
	}
	walked = (int)fs.rows.n;
	rehash_lone_files(&fs, db);
	hashed = (int)fs.rows.n;
	mu_assert_int_eq(0, walked);
	mu_assert_int_eq(1, hashed);
	mu_check(fs.rows.rows[0].f.ino == ino + NO_ROWS);
	scan_read_flush(&fs);
	kept = "select dedupe_seq = 8 and flags & (64 | 2048) = 64 "
	       "from files where ino = 911010 and not exists (select 1 from "
	       "extents where fileid = files.id and poff <> 0)";
	pair = "select dedupe_seq < 8 and flags & (64 | 2048) = (64 | 2048) "
	       "from files where ino = 911012 and exists (select 1 from "
	       "extents where fileid = files.id and poff <> 0)";
	mu_check(dbfile_query_u64(db->db, kept) == 1);
	mu_check(dbfile_query_u64(db->db, pair) == 1);
}

/*
 * ... and is hashed again by the run that finds it alone, on disk too, where
 * the listing's snapshot does not show what the writer noted of its hashes.
 */
MU_TEST(test_an_older_row_is_looked_at_in_the_run_that_marks_it) {
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	_cleanup_(file_cleanup) struct file row = {0};
	_cleanup_(rb_free) struct filescan fs;
	g_autofree char *path = NULL;
	struct walk_stat st;

	scratch_make(dir, "older");
	path = g_strdup_printf("%s/hashfile", dir);
	db = dbfile_open_handle(path);
	if (!db)
		abort();
	st = kinds_row(db, dir, 910990, FILE_SCAN_CHECKED, &row);
	rb_init(&fs);
	scanw_close(fs.writer);
	fs.writer = scanw_open(path);
	fs.params.hash.extent_hashes = true;
	mu_assert_int_eq(0, __scan_file(&fs, row.filename, db, &st));
	mu_assert_int_eq(0, fs.rows.n);
	mu_check(!(kinds_stored(db, 910990) & FILE_HASH_KINDS_KNOWN));
	rehash_lone_files(&fs, db);
	mu_assert_int_eq(1, fs.rows.n);
	scan_read_flush(&fs);
}

/*
 * Of a deduped pair one file was replaced by the same content (rename()): a new
 * inode. The refresh of the listing's snapshot shows its new row, which has no
 * digest yet. Taken for "no copy left", the other one was hashed again, in every
 * run that found its copy replaced.
 */
MU_TEST(test_a_file_whose_copy_waits_to_be_hashed_is_left_alone) {
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	_cleanup_(rb_free) struct filescan fs;
	g_autofree char *path = NULL;
	unsigned char digest[DIGEST_LEN];
	struct walk_stat st[2];
	struct file row[2] = {0};
	int waiting, hashed;

	scratch_make(dir, "waits");
	path = g_strdup_printf("%s/hashfile", dir);
	db = dbfile_open_handle(path);
	if (!db || dbfile_create_search_indexes(db))
		abort();
	digest_of(digest, 210);
	for (int i = 0; i < 2; i++) {
		st[i] = kinds_row(db, dir, 910995 + i, 0, &row[i]);
		if (dbfile_update_scanned_file(db, row[i].id, digest,
					       FILE_SCAN_CHECKED |
					       FILE_HASH_KINDS_KNOWN, 1))
			abort();
	}
	rb_init(&fs);
	scanw_close(fs.writer);
	fs.writer = scanw_open(path);
	fs.params.hash.extent_hashes = true;
	st[1].ino = 910999;
	for (int i = 0; i < 2; i++) {
		__scan_file(&fs, row[i].filename, db, &st[i]);
		file_cleanup(&row[i]);
	}
	waiting = (int)fs.rows.n;
	row_batch_flush(&fs);
	scan_read_flush(&fs);
	rehash_lone_files(&fs, db);
	hashed = (int)fs.rows.n;
	scan_read_flush(&fs);
	mu_assert_int_eq(1, waiting);
	mu_assert_int_eq(0, hashed);
	mu_check(!dbfile_query_u64(db->db, "select count(*) from files "
				   "where ino = 910996"));
}

/* An only_whole_files run has no use for extent hashes, and looks for no copy. */
MU_TEST(test_an_only_whole_files_run_leaves_a_deduped_file_alone) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	_cleanup_(file_cleanup) struct file row = {0};
	_cleanup_(rb_free) struct filescan fs;
	struct walk_stat st;

	scratch_make(dir, "whole");
	rb_init(&fs);
	st = kinds_row(db, dir, 910980,
		       FILE_SCAN_CHECKED | FILE_HASH_KINDS_KNOWN, &row);
	__scan_file(&fs, row.filename, db, &st);
	mu_check(fs.seen.nlone == 0);
	rehash_lone_files(&fs, db);
	mu_assert_int_eq(0, (int)fs.rows.n);
}

/*
 * A file that lacks a kind but cannot be opened keeps its row and the hashes it
 * has: a new row would drop them, and hashing could not put any back.
 */
MU_TEST(test_a_file_that_cannot_be_opened_keeps_its_hashes) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	_cleanup_(file_cleanup) struct file row = {0};
	const unsigned int flags = FILE_SCAN_CHECKED | FILE_HASH_KINDS_KNOWN |
				   FILE_EXTENT_HASHES;
	g_autofree char *out = NULL, *err = NULL;
	_cleanup_(rb_free) struct filescan fs;
	struct walk_stat st;
	struct capture cap;

	scratch_make(dir, "unreadable");
	st = kinds_row(db, dir, 910960, flags, &row);
	rb_init(&fs);
	fs.params.hash.block_hashes = true;
	/* Any failed open; root reads a file of mode 0. */
	unlink(row.filename);
	capture_start(&cap);
	__scan_file(&fs, row.filename, db, &st);
	capture_stop(&cap, &out, &err);
	mu_assert_int_eq(0, fs.rows.n);
	mu_check(kinds_stored(db, 910960) == flags);
	mu_check(strstr(err, row.filename) != NULL);
}

/*
 * A row from a binary that did not say which hashes it computed: the stored
 * ones tell, once. What they tell is written down, whichever kind this run
 * needs, and a later run goes by that. What the row said before stays: the
 * kernel refused this file.
 */
MU_TEST(test_an_older_row_is_asked_for_its_hashes_once) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct extent_csum ext = { .loff = 0, .poff = 4096, .len = 4096 };
	const unsigned int asked = FILE_SCAN_CHECKED | FILE_EXTENT_HASHES |
				   FILE_HASH_KINDS_KNOWN | FILE_DEDUPE_REFUSED;
	_cleanup_(scratch_cleanup) char dir[PATH_MAX];
	_cleanup_(file_cleanup) struct file row = {0}, bare = {0};
	struct walk_stat st, none;

	scratch_make(dir, "older");
	st = kinds_row(db, dir, 910951,
		       FILE_SCAN_CHECKED | FILE_DEDUPE_REFUSED, &row);
	none = kinds_row(db, dir, 910952, FILE_SCAN_CHECKED, &bare);
	mu_check(!dbfile_store_extent_hashes(db, row.id, 1, &ext));
	{
		_cleanup_(rb_free) struct filescan fs;

		rb_init(&fs);
		mu_assert_int_eq(0, __scan_file(&fs, row.filename, db, &st));
		mu_assert_int_eq(0, fs.rows.n);
	}
	mu_check(kinds_stored(db, 910951) == asked);
	mu_check(!dbfile_exec(db->db, "delete from extents"));

	_cleanup_(rb_free) struct filescan fs;

	rb_init(&fs);
	fs.params.hash.extent_hashes = true;
	mu_assert_int_eq(0, __scan_file(&fs, row.filename, db, &st));
	mu_assert_int_eq(0, fs.rows.n);
	/* Without either kind, as a deduped file: settled after the walk. */
	mu_assert_int_eq(0, __scan_file(&fs, bare.filename, db, &none));
	mu_assert_int_eq(0, fs.rows.n);
	rehash_lone_files(&fs, db);
	mu_assert_int_eq(1, fs.rows.n);
	mu_check(fs.rows.rows[0].f.ino == 910952);
}
