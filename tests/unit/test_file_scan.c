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
	struct statx st = { .stx_mode = S_IFDIR | 0755 };
	struct filescan fs = {0};
	uint64_t before[SCAN_SKIP__COUNT], after[SCAN_SKIP__COUNT];

	filescan_get_skips(&fs.stats, before);
	mu_check(__scan_file(&fs, "/nowhere", NULL, &st, NULL) == 0);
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

	mu_check(scan_file_renamed(path_in_db, new_path) == false);

	path_in_db = "/tmp/anotherfile";
	mu_check(scan_file_renamed(path_in_db, new_path) == true);

	/*
	 * Diffents path but the old one still exists.
	 * We use our own file to simulate a hard link
	 */
	mu_check(scan_file_renamed(exec_path, new_path) == false);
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
	scan_lookups_init(&fs->lookups, NULL, false);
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

	if (fs->walk.fileq)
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
	scan_lookups_free(&fs->lookups);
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
	row_batch_add(fs, &f, false);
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
	struct statx a = { .stx_mode = S_IFREG | 0644, .stx_ino = 910451,
			   .stx_size = 4096, .stx_mtime = { .tv_sec = 1 } };
	struct statx b = a;
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[3] = {0};

	b.stx_ino = 910452;
	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/ca", db, &a, NULL));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/cb", db, &b, NULL));
	mu_assert_int_eq(2, fs.rows.n);
	mu_assert_int_eq(0, rb_queued(&fs, ids, 3));

	mu_assert_int_eq(0, __scan_file(&fs, "/rb/cb_link", db, &b, NULL));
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
	struct statx st = { .stx_mode = S_IFREG | 0644, .stx_ino = 910401,
			    .stx_size = 4096, .stx_mtime = { .tv_sec = 1 } };
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[2] = {0};

	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/link1", db, &st, NULL));
	mu_assert_int_eq(1, fs.rows.n);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/link2", db, &st, NULL));
	mu_assert_int_eq(0, fs.rows.n);
	mu_assert_int_eq(1, rb_queued(&fs, ids, 2));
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
	struct scan_item *it;
	GThread *t;
	int64_t ids[1];

	rb_init(&fs);
	scan_walk_begin(&fs.walk, &walk_ops, &fs, &fs.stats, 1, false);
	rb_add(&fs, "/rb/w", 910501);
	t = g_thread_new("rb-walker", rb_slow_walker, &rw);
	it = walk_fileq_pop(&fs);
	g_thread_join(t);

	mu_check(it != NULL);
	free(it);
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

	rb_init(&fs);
	/* Settled, so the consume loop asks no file for FIDEDUPERANGE. */
	fs.lock.fs.dedupe = DEDUPE_SUPPORT_YES;
	scan_walk_begin(&fs.walk, &walk_ops, &fs, &fs.stats, 1, false);
	st.stx_ino = 910601;
	scan_walk_push_file(&fs.walk, "/rb/end1", &st);
	st.stx_ino = 910602;
	scan_walk_push_file(&fs.walk, "/rb/end2", &st);

	mu_assert_int_eq(0, filescan_walk_run(&fs, db));
	mu_assert_int_eq(0, fs.rows.n);
	mu_assert_int_eq(2, rb_queued(&fs, ids, 3));
}

/*
 * The summary's "Files scanned": every regular file the consumer is handed,
 * with its size, whether or not it needs hashing; not a file that stopped
 * being one, and a second link to an inode not again (an rsnapshot tree
 * would show many times its size).
 */
MU_TEST(test_the_consumer_counts_each_regular_file_it_examines) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct statx a = { .stx_mode = S_IFREG | 0644, .stx_ino = 910701,
			   .stx_size = 4096, .stx_mtime = { .tv_sec = 1 } };
	struct statx b = a, dir = { .stx_mode = S_IFDIR | 0755 };
	_cleanup_(rb_free) struct filescan fs;
	struct scan_totals t;

	b.stx_ino = 910702;
	b.stx_size = 10000;
	b.stx_nlink = 3;	/* rsnapshot: one link per snapshot */
	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xa", db, &a, NULL));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xb", db, &b, NULL));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xdir", db, &dir, NULL));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xb_link", db, &b, NULL));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/xb_link2", db, &b, NULL));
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
 * the hashfile) must still not count as scanned again.
 */
MU_TEST(test_a_link_to_an_up_to_date_file_is_scanned_once) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct statx st = { .stx_mode = S_IFREG | 0644, .stx_ino = 910801,
			    .stx_size = 4096, .stx_nlink = 2,
			    .stx_mtime = { .tv_sec = 0, .tv_nsec = 1000 } };
	_cleanup_(rb_free) struct filescan fs;
	struct scan_totals t;
	int64_t ids[2] = {0};

	put_file(db, "/rb/up1", 910801, 0);
	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/up1", db, &st, NULL));
	mu_assert_int_eq(0, fs.rows.n);		/* up to date: no row */
	mu_check(!scan_seen_inode(&fs.seen, 910801, 0));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/up1_link", db, &st, NULL));
	row_batch_flush(&fs);
	rb_queued(&fs, ids, 2);
	filescan_get_totals(&fs.stats, &t);
	mu_check(t.files == 1);
	mu_check(t.bytes == 4096);
}

/*
 * A file a walker described (struct walk_note): the consumer decides on the
 * walker's subvolume and row and reads no hashfile itself (no handle here). An
 * up-to-date row writes nothing and marks the row seen; a changed one is
 * written with the walker's subvolume, keeping the row's id and whether it was
 * renamed.
 */
MU_TEST(test_the_consumer_decides_on_the_walkers_note) {
	struct statx st = { .stx_mode = S_IFREG | 0644, .stx_ino = 911001,
			    .stx_size = 4096, .stx_mtime = { .tv_nsec = 1 } };
	struct walk_note up = { .subvol = 7, .id = 4711, .mtime = 1,
				.size = 4096, .flags = FILE_SCAN_CHECKED,
				.digest_valid = true };
	struct walk_note changed = up;
	_cleanup_(rb_free) struct filescan fs;
	struct scan_row r;

	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/n1", NULL, &st, &up));
	mu_assert_int_eq(0, fs.rows.n);
	mu_check(scan_seen_file(&fs.seen, 4711));

	st.stx_ino = 911002;
	changed.id = 4712;
	changed.mtime = 2;
	changed.renamed = true;
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/n2", NULL, &st, &changed));
	mu_assert_int_eq(1, fs.rows.n);
	r = fs.rows.rows[0];
	mu_check(r.f.id == 4712);
	mu_check(r.f.subvol == 7);
	mu_check(r.f.ino == 911002);
	mu_check(r.f.mtime == 1);	/* the file's, not the row's */
	mu_check(r.renamed);
	mu_assert_string_eq("/rb/n2", r.f.filename);
	mu_assert_int_eq(0, fs.consumer.describes);
}

/*
 * The seen-inode check comes before the note: a walker read a link's row
 * before this run wrote that inode's, so it says "no row" or an old one.
 * Trusting it would give the link a row of its own, which replaces the
 * written one (INSERT OR REPLACE on UNIQUE(ino, subvol)) while its id is
 * queued for hashing.
 */
MU_TEST(test_a_link_to_an_inode_this_run_wrote_ignores_the_note) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct statx st = { .stx_mode = S_IFREG | 0644, .stx_ino = 911101,
			    .stx_size = 4096, .stx_nlink = 2,
			    .stx_mtime = { .tv_sec = 1 } };
	struct walk_note stale = { .subvol = 0 };	/* no row, as read */
	_cleanup_(rb_free) struct filescan fs;
	int64_t ids[2] = {0};

	rb_init(&fs);
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/l1", db, &st, &stale));
	row_batch_flush(&fs);
	mu_assert_int_eq(1, rb_queued(&fs, ids, 2));
	mu_assert_int_eq(0, __scan_file(&fs, "/rb/l2", db, &st, &stale));
	mu_assert_int_eq(0, fs.rows.n);
	mu_assert_int_eq(0, rb_queued(&fs, ids, 2));
}
