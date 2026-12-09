/*
 * The csum work queue: size buckets and largest-first dispatch.
 *
 * Compiled as part of tu_scan.c, which #includes scan_hash.c for its statics.
 */
MU_TEST(test_scan_bucket) {
	/* Boundaries: <1 MiB => 0, then one bucket per power of two above 1 MiB. */
	mu_check(scan_bucket(0) == 0);
	mu_check(scan_bucket(1) == 0);
	mu_check(scan_bucket((1u << 20) - 1) == 0);		/* just under 1 MiB */
	mu_check(scan_bucket(1u << 20) == 1);			/* 1 MiB (2^20) */
	mu_check(scan_bucket((1u << 21) - 1) == 1);		/* just under 2 MiB */
	mu_check(scan_bucket(1u << 21) == 2);			/* 2 MiB */
	mu_check(scan_bucket(1u << 22) == 3);			/* 4 MiB */
	mu_check(scan_bucket(1u << 24) == 5);			/* 16 MiB */
	mu_check(scan_bucket(100ull << 20) == 7);		/* 100 MiB (2^26 top bit) */
	mu_check(scan_bucket(8ull << 30) == 14);		/* 8 GiB (2^33) */
	/* Even the largest possible size stays a valid bucket index. */
	mu_check(scan_bucket(~0ull) == 44);			/* 2^63 top bit */
	mu_check(scan_bucket(~0ull) < SCAN_NBUCKETS);
}

MU_TEST(test_scan_workq_priority) {
	/*
	 * A free thread must take the largest-bucket work first, FIFO (walk order)
	 * within a bucket. Drive scan_workq_push/pop directly (no workers): with
	 * items queued, pop() returns immediately in dispatch order.
	 */
	struct scan_workq q = {0};

	struct file_to_scan files[] = {
		{ .filesize = 512u << 10, .file_position = 1 },	/* 512 KiB -> b0 */
		{ .filesize = 8u << 20,   .file_position = 2 },	/* 8 MiB   -> b4 */
		{ .filesize = 2u << 20,   .file_position = 3 },	/* 2 MiB   -> b2 */
		{ .filesize = 8u << 20,   .file_position = 4 },	/* 8 MiB   -> b4 */
		{ .filesize = 100u << 20, .file_position = 5 },	/* 100 MiB -> b7 */
	};
	/* On the stack: GLib needs no init only for a zeroed static. */
	g_mutex_init(&q.lock);
	g_cond_init(&q.cond);
	for (unsigned int i = 0; i < G_N_ELEMENTS(files); i++)
		scan_workq_push(&q, &files[i]);

	/* Biggest bucket first; within b4, FIFO keeps pos2 before pos4. */
	struct file_to_scan *f;
	f = scan_workq_pop(&q); mu_check(f->file_position == 5);	/* b7 */
	f = scan_workq_pop(&q); mu_check(f->file_position == 2);	/* b4 */
	f = scan_workq_pop(&q); mu_check(f->file_position == 4);	/* b4 */
	f = scan_workq_pop(&q); mu_check(f->file_position == 3);	/* b2 */
	f = scan_workq_pop(&q); mu_check(f->file_position == 1);	/* b0 */

	/* Empty + draining => pop returns NULL (worker would exit). */
	q.draining = true;
	mu_check(scan_workq_pop(&q) == NULL);
	/* Five files popped, none after a wait; the NULL is not a pop. */
	mu_check(q.pops == 5);
	mu_check(q.empty_waits == 0);
	g_cond_clear(&q.cond);
	g_mutex_clear(&q.lock);
}


/*
 * A csum worker's batch of finished files (struct done_batch): their final
 * units written several under one take of the write lock, and when.
 *
 * The fixture is test_file_scan.c's scan (rb_init()): a writer on the
 * in-memory database and no csum workers. Its row batch writes the files'
 * rows, and the test runs a worker's loop (worker_run()) on its own thread or
 * this one. Units are made up, not hashed: a digest and a size per file.
 * Inodes 930000 and up are this file's.
 */
static void hb_init(struct filescan *fs, struct csum_worker *wk, int64_t *ids,
		    unsigned int n, uint64_t ino, struct pscan_thread *slot)
{
	char name[32];

	rb_init(fs);
	fs->hash.cfg.writer = fs->writer;
	fs->hash.cfg.stats = &fs->stats;
	fs->hash.cfg.hash.blocksize = 128 * 1024;
	fs->hash.checkpoint_interval = CHECKPOINT_INTERVAL_BYTES;
	for (unsigned int i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "/hb/%" PRIu64, ino + i);
		rb_add(fs, name, ino + i);
	}
	row_batch_flush(fs);
	if (rb_queued(fs, ids, n) != n)
		abort();
	/* @slot: none of the progress block's, or NULL. */
	*wk = (struct csum_worker){ .sh = &fs->hash, .slot = slot };
}

/* A finished file's final unit, as csum_whole_file() leaves it. */
static struct file_done_unit hb_unit(struct filescan *fs, int64_t id,
				     uint64_t size)
{
	struct file_done_unit u = { .writer = fs->writer, .fileid = id,
				    .flags = FILE_SCAN_CHECKED, .size = size };

	memset(u.digest, (int)(id & 0xff) | 1, sizeof(u.digest));
	return u;
}

/* Put a finished file of @size bytes in the worker's batch. */
static void hb_add(struct filescan *fs, struct csum_worker *wk, int64_t id,
		   uint64_t size)
{
	struct file_done_unit u = hb_unit(fs, id, size);

	done_batch_add(wk, &u);
}

struct hb_count {
	const int64_t *ids;
	unsigned int n;
	uint64_t mask;		/* out: bit i set when ids[i] has its digest */
};

static int hb_count_work(struct dbhandle *wdb, void *arg)
{
	struct hb_count *c = arg;
	char sql[96];

	c->mask = 0;
	for (unsigned int i = 0; i < c->n; i++) {
		snprintf(sql, sizeof(sql), "select count(*) from files where"
			 " id = %" PRId64 " and digest is not null", c->ids[i]);
		if (dbfile_query_u64(wdb->db, sql))
			c->mask |= 1ULL << i;
	}
	return 0;
}

/*
 * Which of the files have their digest, through the writer: its open batch is
 * what a worker's write lands in. Takes the write lock.
 */
static uint64_t hb_written(struct filescan *fs, const int64_t *ids,
			   unsigned int n)
{
	static const struct scanw_ops ops = { .work = hb_count_work };
	struct hb_count c = { .ids = ids, .n = n };

	scanw_unit(fs->writer, &ops, &c);
	return c.mask;
}

/* A file to queue that the worker never hashes: it is dropped or refused. */
static void hb_queue(struct filescan *fs, const char *path, uint64_t size)
{
	struct file_to_scan *f = calloc(1, sizeof(*f));

	if (!f || !(f->path = strdup(path)))
		abort();
	f->filesize = size;
	scan_workq_push(&fs->hash.q, f);
}

/*
 * The stand-ins' watch (tu_scan.c's seams): while set, each call records how
 * many units the watched worker held, and interrupted() answers `stop`, or
 * true from call hb_stop_from on. hb_real_open has the open seam open the
 * file after all.
 */
static struct csum_worker *hb_watched;
static bool hb_stop, hb_real_open;
static unsigned int hb_calls, hb_held[4], hb_stop_from = UINT_MAX;

static void hb_record(void)
{
	if (hb_calls < G_N_ELEMENTS(hb_held))
		hb_held[hb_calls] = hb_watched->batch.n;
	hb_calls++;
}

bool scan_hash_test_interrupted(void)
{
	unsigned int call = hb_calls;

	if (!hb_watched)
		return interrupted();
	hb_record();
	return hb_stop || call >= hb_stop_from;
}

/* Refuses every file it is asked to open, as a FIFO at the name would be. */
int scan_hash_test_open(const char *path, bool *not_regular, struct stat *st)
{
	if (!hb_watched)
		return open_listed_file(path, not_regular, st);
	hb_record();
	if (hb_real_open)
		return open_listed_file(path, not_regular);
	*not_regular = true;
	errno = EINVAL;
	return -1;
}

/* Watch @wk until the returned pointer's scope ends (hb_unwatch()). */
static struct csum_worker *hb_watch(struct csum_worker *wk, bool stop)
{
	hb_watched = wk;
	hb_stop = stop;
	hb_calls = 0;
	memset(hb_held, 0xff, sizeof(hb_held));
	return wk;
}

/* Ends the watch and frees the read buffer the worker's refused opens got. */
static void hb_unwatch(struct csum_worker **wk)
{
	free((*wk)->buffer.buf);
	(*wk)->buffer.buf = NULL;
	hb_watched = NULL;
	hb_stop = false;
	hb_stop_from = UINT_MAX;
	hb_real_open = false;
}

/*
 * The advice csum_whole_file() gives while hb_advice_on: the fadvise
 * stand-in's record (tu_scan.c's seam). The real call is made either way.
 */
static bool hb_advice_on;
static unsigned int hb_advice_n;
static int hb_advice[4];

int scan_hash_test_fadvise(int fd, off_t off, off_t len, int advice)
{
	if (hb_advice_on && hb_advice_n < ARRAY_SIZE(hb_advice))
		hb_advice[hb_advice_n++] = advice;
	return posix_fadvise(fd, off, len, advice);
}

/* The device the read-only subvolume check was asked about, or 0. */
static dev_t hb_ro_dev;

static bool hb_readonly_subvol(const void *ctx, int fd, dev_t dev)
{
	(void)ctx;
	(void)fd;
	hb_ro_dev = dev;
	return false;
}

/*
 * hb_init()'s scan set up to hash real files on this thread: their rows, the
 * worker's loop over them (hb_real_run()), and a layout-copy donor table when
 * asked for.
 */
struct hb_real {
	struct filescan fs;
	struct csum_worker wk;
	struct pscan_thread slot;
};

static void hb_real_init(struct hb_real *r, uint64_t ino, bool layout_copy)
{
	int64_t ignored;

	memset(r, 0, sizeof(*r));
	hb_init(&r->fs, &r->wk, &ignored, 0, ino, &r->slot);
	layout_copy_init(&r->fs.layout, layout_copy);
	r->fs.hash.cfg.layout = &r->fs.layout;
	r->fs.hash.cfg.readonly_subvol = hb_readonly_subvol;
	/* A layout copy re-checks the donor's extent rows. */
	r->fs.hash.cfg.hash.extent_hashes = true;
}

static void hb_real_free(struct hb_real *r)
{
	free(r->wk.buffer.buf);
	r->wk.buffer.buf = NULL;
	layout_copy_free(&r->fs.layout);
	rb_free(&r->fs);
}

/* Hash the files added; the advice given is in hb_advice. */
static void hb_real_run(struct hb_real *r)
{
	row_batch_flush(&r->fs);
	r->fs.hash.q.draining = true;
	hb_advice_on = true;
	hb_advice_n = 0;
	hb_ro_dev = 0;
	worker_run(&r->wk);
	hb_advice_on = false;
}

/*
 * A scratch directory for real files to hash, in @dir (PATH_MAX), or false
 * with a named skip line where the filesystem has no FIEMAP (tmpfs): the scan
 * skips every file there. hb_scratch_free() takes it away, also when an
 * assertion returns early.
 */
static bool hb_scratch_make(char *dir, const char *tag, const char *test)
{
	struct fiemap probe = { .fm_length = ~0ULL };
	char path[PATH_MAX];
	bool ok;
	int fd;

	/* A file's, not the directory's: btrfs maps no directory. */
	scratch_make(dir, tag);
	scratch_file(dir, "probe", 0, 0, path);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		abort();
	ok = ioctl(fd, FS_IOC_FIEMAP, &probe) == 0 ||
	     (errno != EOPNOTSUPP && errno != ENOTTY);
	close(fd);
	unlink(path);
	if (!ok) {
		printf("\n[scan_hash] skipping %s: %s has no FIEMAP\n", test,
		       dir);
		scratch_remove(dir);
		dir[0] = '\0';
	}
	return ok;
}

static void hb_scratch_free(char (*dir)[PATH_MAX])
{
	if ((*dir)[0])
		scratch_remove(*dir);
}

/*
 * Hash one real file of @size bytes, written into @dir, with or without a
 * dedupe to follow (@keep_cached). Returns the files the worker wrote.
 */
static unsigned int hb_hash_real_file(const char *dir, size_t size,
				      uint64_t ino, bool keep_cached)
{
	_cleanup_(hb_real_free) struct hb_real r;
	char path[PATH_MAX];

	scratch_file(dir, "f", size, 0x5a, path);
	hb_real_init(&r, ino, false);
	r.fs.hash.cfg.keep_cached = keep_cached;
	rb_add_sized(&r.fs, path, ino, size);
	hb_real_run(&r);
	unlink(path);
	return r.wk.batches.files;
}

/*
 * A file one read takes whole gets no readahead advice (#396): there is no
 * second read to prepare, and it was one of a worker's 11 calls per file. Its
 * pages are dropped after a scan-only run all the same, as a larger file's
 * are: that keeps a tree of small files from evicting everything else. With a
 * dedupe to follow (keep_cached), neither is dropped.
 */
MU_TEST(test_only_a_file_larger_than_one_read_gets_readahead_advice) {
	_cleanup_(hb_scratch_free) char dir[PATH_MAX] = "";

	if (!hb_scratch_make(dir, "advice", __func__))
		return;
	mu_assert_int_eq(1, hb_hash_real_file(dir, 4096, 930700, false));
	mu_assert_int_eq(1, hb_advice_n);
	mu_assert_int_eq(POSIX_FADV_DONTNEED, hb_advice[0]);
	mu_assert_int_eq(1, hb_hash_real_file(dir, READ_BUF_LEN, 930701, false));
	mu_assert_int_eq(1, hb_advice_n);
	mu_assert_int_eq(POSIX_FADV_DONTNEED, hb_advice[0]);

	mu_assert_int_eq(1, hb_hash_real_file(dir, READ_BUF_LEN + 4096,
					      930702, false));
	mu_assert_int_eq(2, hb_advice_n);
	mu_assert_int_eq(POSIX_FADV_SEQUENTIAL, hb_advice[0]);
	mu_assert_int_eq(POSIX_FADV_DONTNEED, hb_advice[1]);

	mu_assert_int_eq(1, hb_hash_real_file(dir, 4096, 930703, true));
	mu_assert_int_eq(0, hb_advice_n);
	mu_assert_int_eq(1, hb_hash_real_file(dir, READ_BUF_LEN + 4096,
					      930704, true));
	mu_assert_int_eq(1, hb_advice_n);
	mu_assert_int_eq(POSIX_FADV_SEQUENTIAL, hb_advice[0]);
}

/*
 * The read-only subvolume check gets the device of the open's own fstat, which
 * it asked for again with a second fstat per file before #396.
 */
MU_TEST(test_the_subvolume_check_gets_the_device_the_open_saw) {
	_cleanup_(hb_scratch_free) char dir[PATH_MAX] = "";
	struct stat st;

	if (!hb_scratch_make(dir, "dev", __func__))
		return;
	if (stat(dir, &st))
		abort();
	mu_assert_int_eq(1, hb_hash_real_file(dir, 4096, 930710, false));
	mu_check(hb_ro_dev == st.st_dev);
}

/*
 * A file whose hashes are copied from a donor of the same extents (#206) gets
 * the device of its own open too: layout_copy_try() asks the subvolume check
 * for it before the copy. Its clone, hashed second, is the check's last call.
 * Random bytes, so a compressing filesystem stores them plain: a compressed
 * (ENCODED) extent never gets a layout key.
 */
MU_TEST(test_a_layout_copy_gets_the_device_the_open_saw) {
	_cleanup_(hb_real_free) struct hb_real r;
	const size_t size = READ_BUF_LEN + 4096;	/* LAYOUT_COPY_MIN_SIZE */
	_cleanup_(hb_scratch_free) char dir[PATH_MAX] = "";
	char donor[PATH_MAX], clone[PATH_MAX];
	_cleanup_(freep) uint64_t *buf = malloc(size);
	uint64_t seed = 0x9e3779b97f4a7c15ULL;
	struct stat st;
	int fd, cfd;

	hb_real_init(&r, 930720, true);
	if (!buf)
		abort();
	for (size_t w = 0; w < size / sizeof(*buf); w++) {
		seed ^= seed << 13;
		seed ^= seed >> 7;
		seed ^= seed << 17;
		buf[w] = seed;
	}
	if (!hb_scratch_make(dir, "copy", __func__))
		return;
	if ((size_t)snprintf(donor, sizeof(donor), "%s/donor", dir) >=
	    sizeof(donor) ||
	    (size_t)snprintf(clone, sizeof(clone), "%s/clone", dir) >=
	    sizeof(clone))
		abort();
	fd = open(donor, O_CREAT | O_RDWR, 0644);
	cfd = open(clone, O_CREAT | O_WRONLY, 0644);
	if (fd < 0 || cfd < 0 || pwrite(fd, buf, size, 0) != (ssize_t)size ||
	    fsync(fd) || fstat(fd, &st))
		abort();
	if (ioctl(cfd, FICLONE, fd) < 0) {
		printf("\n[scan_hash] skipping %s: no FICLONE in %s\n",
		       __func__, dir);
		close(fd);
		close(cfd);
		return;
	}
	close(fd);
	close(cfd);

	rb_add_sized(&r.fs, donor, 930720, size);
	rb_add_sized(&r.fs, clone, 930721, size);
	hb_real_run(&r);

	mu_assert_int_eq(1, atomic_load(&r.fs.layout.copied_files));
	mu_check(hb_ro_dev == st.st_dev);
}

/*
 * Finished files wait in the batch, unwritten, until it holds HASH_BATCH_MAX:
 * the one that fills it has them all written under one take of the lock.
 */
MU_TEST(test_a_full_hash_batch_is_written_under_one_lock) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	int64_t ids[HASH_BATCH_MAX];
	uint64_t takes;

	hb_init(&fs, &wk, ids, HASH_BATCH_MAX, 930000, NULL);
	takes = rb_lock_takes();
	for (unsigned int i = 0; i < HASH_BATCH_MAX - 1; i++)
		hb_add(&fs, &wk, ids[i], 4096);
	mu_assert_int_eq(0, rb_lock_takes() - takes);
	mu_assert_int_eq(HASH_BATCH_MAX - 1, wk.batch.n);

	hb_add(&fs, &wk, ids[HASH_BATCH_MAX - 1], 4096);
	mu_assert_int_eq(1, rb_lock_takes() - takes);
	mu_assert_int_eq(0, wk.batch.n);
	mu_check(hb_written(&fs, ids, HASH_BATCH_MAX) ==
		 (1ULL << HASH_BATCH_MAX) - 1);
	mu_assert_int_eq(1, wk.batches.flushes[HASH_FLUSH_FULL]);
	mu_assert_int_eq(HASH_BATCH_MAX, wk.batches.files);
}

/*
 * A batch whose files reach HASH_BATCH_BYTES is written at once, however few
 * they are; the next one counts from zero again.
 */
MU_TEST(test_a_hash_batch_of_the_byte_cap_is_written_at_once) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	int64_t ids[4];

	hb_init(&fs, &wk, ids, 4, 930100, NULL);
	hb_add(&fs, &wk, ids[0], 4096);
	mu_assert_int_eq(1, wk.batch.n);
	hb_add(&fs, &wk, ids[1], HASH_BATCH_BYTES - 4096);
	mu_assert_int_eq(0, wk.batch.n);
	mu_check(hb_written(&fs, ids, 4) == 3);
	mu_assert_int_eq(1, wk.batches.flushes[HASH_FLUSH_FULL]);

	/* Past the cap, not just on it: a check for exactly the cap misses this. */
	hb_add(&fs, &wk, ids[2], 4096);
	mu_assert_int_eq(1, wk.batch.n);
	hb_add(&fs, &wk, ids[3], HASH_BATCH_BYTES);
	mu_assert_int_eq(0, wk.batch.n);
	mu_check(hb_written(&fs, ids, 4) == 15);
	mu_assert_int_eq(2, wk.batches.flushes[HASH_FLUSH_FULL]);
}

static gpointer hb_worker(gpointer arg)
{
	worker_run(arg);
	return NULL;
}

/* The scan's drain, without the joins. */
static void hb_drain(struct filescan *fs)
{
	workq_drain(&fs->hash.q);
}

/*
 * Poll for up to 5 s until the worker's file has its digest; the time it took
 * from @t0 when it does, or -1.
 */
static gint64 hb_written_after(struct filescan *fs, const int64_t *ids,
			       gint64 t0)
{
	for (unsigned int i = 0; i < 5000; i++) {
		if (hb_written(fs, ids, 1) == 1)
			return g_get_monotonic_time() - t0;
		g_usleep(1000);
	}
	return -1;
}

/*
 * Start the worker on its own thread, holding one finished file, with a wait
 * for work of HB_LONG_WAIT_US, and return once it waits on the empty queue
 * (its slot's waiting_since; up to 5 s). A test whose worker writes in far
 * less than that was not held by the wait.
 */
#define HB_LONG_WAIT_US	(10 * G_USEC_PER_SEC)

static GThread *hb_start_waiting(struct filescan *fs, struct csum_worker *wk,
				 int64_t *ids, uint64_t ino,
				 struct pscan_thread *slot)
{
	GThread *t;

	hb_init(fs, wk, ids, 1, ino, slot);
	fs->hash.batch_wait_us = HB_LONG_WAIT_US;
	hb_add(fs, wk, ids[0], 4096);
	t = g_thread_new("hb-worker", hb_worker, wk);
	for (unsigned int i = 0; i < 5000 && !atomic_load(&slot->waiting_since);
	     i++)
		g_usleep(1000);
	return t;
}

/*
 * A worker that finds the queue empty waits for work before it writes what it
 * holds; none coming within the wait, it writes then, not later: a quiet
 * queue (a slow walk) must not park finished files, unwritten and uncounted,
 * until the scan drains. Nor sooner: on a starved queue a write at once left
 * batches of about 2 files.
 */
MU_TEST(test_a_worker_writes_its_batch_when_no_work_comes_within_its_wait) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	int64_t ids[1];
	GThread *t;
	gint64 t0, took;

	hb_init(&fs, &wk, ids, 1, 930200, NULL);
	fs.hash.batch_wait_us = 50 * 1000;
	hb_add(&fs, &wk, ids[0], 4096);
	t0 = g_get_monotonic_time();
	t = g_thread_new("hb-worker", hb_worker, &wk);
	took = hb_written_after(&fs, ids, t0);
	hb_drain(&fs);
	g_thread_join(t);

	mu_check(took >= 50 * 1000);
	mu_assert_int_eq(1, wk.batches.flushes[HASH_FLUSH_WAIT]);
	mu_assert_int_eq(0, wk.batches.flushes[HASH_FLUSH_END]);
}

/* Poll for up to 5 s until the queue has had @n pops in all. */
static bool hb_popped(struct filescan *fs, uint64_t n)
{
	for (unsigned int i = 0; i < 5000; i++) {
		if (atomic_load(&fs->hash.q.pops) >= n)
			return true;
		g_usleep(1000);
	}
	return false;
}

/*
 * A push wakes a waiting worker (struct scan_workq's waiters), and work that
 * comes within the wait goes on top of the batch: the worker still holds its
 * finished file when it opens the new one (refused here), and writes both
 * only when the drain ends it.
 */
MU_TEST(test_work_that_comes_within_the_wait_keeps_the_batch) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	struct pscan_thread slot = {0};
	int64_t ids[1];
	GThread *t = hb_start_waiting(&fs, &wk, ids, 930250, &slot);
	_cleanup_(hb_unwatch) struct csum_worker *watch = hb_watch(&wk, false);
	uint64_t pops = atomic_load(&fs.hash.q.pops);
	bool woken;

	hb_queue(&fs, "/hb/late", 4096);
	woken = hb_popped(&fs, pops + 1);	/* long before the deadline */
	hb_drain(&fs);
	g_thread_join(t);

	mu_check(woken);
	mu_assert_int_eq(2, hb_calls);	/* interrupted(), then the open */
	mu_assert_int_eq(1, hb_held[1]);
	mu_check(hb_written(&fs, ids, 1) == 1);
	mu_assert_int_eq(0, wk.batches.flushes[HASH_FLUSH_WAIT]);
	mu_assert_int_eq(1, wk.batches.flushes[HASH_FLUSH_END]);
	mu_assert_int_eq(2, slot.total_scanned_files);
}

/*
 * The drain wakes a worker in its wait for work: it exits and writes what it
 * holds at once, so the end of the scan never sits out the wait.
 */
MU_TEST(test_a_drain_during_the_wait_writes_the_batch_at_once) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	struct pscan_thread slot = {0};
	int64_t ids[1];
	GThread *t;
	gint64 t0;

	t = hb_start_waiting(&fs, &wk, ids, 930260, &slot);
	t0 = g_get_monotonic_time();
	hb_drain(&fs);
	g_thread_join(t);

	mu_check(g_get_monotonic_time() - t0 < HB_LONG_WAIT_US / 2);
	mu_check(hb_written(&fs, ids, 1) == 1);
	mu_assert_int_eq(0, wk.batches.flushes[HASH_FLUSH_WAIT]);
	mu_assert_int_eq(1, wk.batches.flushes[HASH_FLUSH_END]);
}

/*
 * A worker that finds the queue drained writes what it holds as it exits: the
 * last files of a scan whose queue never ran empty before the drain.
 */
MU_TEST(test_a_worker_writes_its_batch_when_it_exits) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	int64_t ids[2];

	hb_init(&fs, &wk, ids, 2, 930300, NULL);
	hb_add(&fs, &wk, ids[0], 4096);
	hb_add(&fs, &wk, ids[1], 4096);
	fs.hash.q.draining = true;
	worker_run(&wk);

	mu_assert_int_eq(0, wk.batch.n);
	mu_check(hb_written(&fs, ids, 2) == 3);
	mu_assert_int_eq(1, wk.batches.flushes[HASH_FLUSH_END]);
	mu_assert_int_eq(2, wk.batches.files);
}

/*
 * An interrupted worker writes what it holds before it drops the rest of the
 * queue (interrupt.md): by the second file it drops, its batch is empty.
 */
MU_TEST(test_an_interrupted_worker_writes_its_batch_before_dropping_the_queue) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	int64_t ids[1];
	uint64_t pops;

	hb_init(&fs, &wk, ids, 1, 930400, NULL);
	pops = fs.hash.q.pops;
	hb_add(&fs, &wk, ids[0], 4096);
	hb_queue(&fs, "/hb/dropped1", 4096);
	hb_queue(&fs, "/hb/dropped2", 4096);
	fs.hash.q.draining = true;
	_cleanup_(hb_unwatch) struct csum_worker *watch = hb_watch(&wk, true);
	worker_run(&wk);

	mu_assert_int_eq(2, hb_calls);
	mu_assert_int_eq(1, hb_held[0]);
	mu_assert_int_eq(0, hb_held[1]);
	mu_check(hb_written(&fs, ids, 1) == 1);
	mu_assert_int_eq(1, wk.batches.flushes[HASH_FLUSH_END]);
	mu_assert_int_eq(2, fs.hash.q.pops - pops);	/* both dropped */
}

/*
 * A file that goes alone (here: HASH_BATCH_BYTES) has the batch written before
 * it is opened, so the files done before it do not wait while it is read, and
 * its own units keep their place after theirs, as a checkpoint's must.
 */
MU_TEST(test_the_batch_is_written_before_a_file_that_goes_alone) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	struct pscan_thread slot = {0};
	int64_t ids[1];

	hb_init(&fs, &wk, ids, 1, 930500, &slot);
	hb_add(&fs, &wk, ids[0], 4096);
	hb_queue(&fs, "/hb/big", HASH_BATCH_BYTES);
	fs.hash.q.draining = true;
	_cleanup_(hb_unwatch) struct csum_worker *watch = hb_watch(&wk, false);
	worker_run(&wk);

	mu_assert_int_eq(2, hb_calls);	/* interrupted(), then the open */
	mu_assert_int_eq(0, hb_held[1]);
	mu_check(hb_written(&fs, ids, 1) == 1);
	mu_assert_int_eq(1, wk.batches.flushes[HASH_FLUSH_ALONE]);
	/* The written file, then the refused one. */
	mu_assert_int_eq(2, slot.total_scanned_files);
}

/*
 * A unit that fails in a batch loses only its own file (#274): the others are
 * written, counted as hashed, and the batch goes on.
 */
MU_TEST(test_a_failed_unit_in_a_hash_batch_keeps_the_others) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	int64_t ids[3];
	uint64_t before[4], after[4];

	hb_init(&fs, &wk, ids, 3, 930600, NULL);
	filescan_get_eta_calibration(&fs.stats, &before[0], &before[1],
				     &before[2], &before[3]);
	scanw_set_fault(fs.writer, &(struct scanw_fault){
				.step = SCANW_WRITE, .nth = 2 });
	for (unsigned int i = 0; i < 3; i++)
		hb_add(&fs, &wk, ids[i], 4096);
	done_batch_flush(&wk, HASH_FLUSH_END);
	filescan_get_eta_calibration(&fs.stats, &after[0], &after[1],
				     &after[2], &after[3]);

	mu_check(!filescan_batch_lost(&fs));
	mu_check(hb_written(&fs, ids, 3) == 5);	/* the first and the third */
	mu_assert_int_eq(2, after[2] - before[2]);	/* files hashed */
	mu_assert_int_eq(3, wk.batches.files);
}


/*
 * New files whose final unit inserts their row (#401): ids above every row
 * there is, as the listing would take them (scan_take_id()).
 */
static int hb_max_id_work(struct dbhandle *wdb, void *arg)
{
	*(int64_t *)arg = dbfile_max_file_id(wdb);
	return 0;
}

static int64_t hb_next_id(struct filescan *fs)
{
	static const struct scanw_ops ops = { .work = hb_max_id_work };
	int64_t max = -1;

	scanw_unit(fs->writer, &ops, &max);
	if (max < 0)
		abort();
	return max + 1;
}

/* A new file's final unit: @id and what its row needs, path owned. */
static struct file_done_unit hb_new_unit(struct filescan *fs, int64_t id,
					 const char *path, uint64_t ino)
{
	struct file_done_unit u = hb_unit(fs, id, 4096);

	u.insert_row = true;
	u.path = strdup(path);
	if (!u.path)
		abort();
	u.ino = ino;
	u.subvol = 5;
	u.mtime = 77;
	u.dedupe_seq = 9;
	u.flags = FILE_SCAN_CHECKED | FILE_INLINED;
	u.nr_extents = 3;
	return u;
}

struct hb_row {
	int64_t id;
	int64_t found;	/* out: rows with every field as hb_new_unit() set it */
};

static int hb_row_work(struct dbhandle *wdb, void *arg)
{
	struct hb_row *r = arg;
	char sql[256];

	snprintf(sql, sizeof(sql), "select count(*) from files where id = %"
		 PRId64 " and subvol = 5 and size = 4096 and mtime = 77 and"
		 " dedupe_seq = 9 and flags = %d and nr_extents = 3 and"
		 " digest is not null and path_hash != 0 and filename like"
		 " '/hb/new%%'", r->id, FILE_SCAN_CHECKED | FILE_INLINED);
	r->found = (int64_t)dbfile_query_u64(wdb->db, sql);
	return 0;
}

/* Whether the file's row is there, every field as written. */
static bool hb_row_written(struct filescan *fs, int64_t id)
{
	static const struct scanw_ops ops = { .work = hb_row_work };
	struct hb_row r = { .id = id };

	scanw_unit(fs->writer, &ops, &r);
	return r.found == 1;
}

/*
 * A new file's final unit inserts its row, digest, flags, extent count and
 * generation in one, as the id the listing gave it; a unit that fails takes
 * the row with it and leaves the others (#274).
 */
MU_TEST(test_a_new_files_final_unit_inserts_its_row) {
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	struct file_done_unit u;
	int64_t ids[3];

	hb_init(&fs, &wk, ids, 0, 930700, NULL);
	ids[0] = hb_next_id(&fs);
	for (unsigned int i = 0; i < 3; i++) {
		char name[32];

		ids[i] = ids[0] + 2 * i;	/* gaps: ids the listing gave others */
		snprintf(name, sizeof(name), "/hb/new%u", i);
		u = hb_new_unit(&fs, ids[i], name, 930700 + i);
		done_batch_add(&wk, &u);
	}
	scanw_set_fault(fs.writer, &(struct scanw_fault){
				.step = SCANW_WRITE, .nth = 2 });
	done_batch_flush(&wk, HASH_FLUSH_END);

	mu_check(!filescan_batch_lost(&fs));
	mu_check(hb_row_written(&fs, ids[0]));
	mu_check(!hb_row_written(&fs, ids[1]));
	mu_check(hb_written(&fs, &ids[1], 1) == 0);	/* nor its digest */
	mu_check(hb_row_written(&fs, ids[2]));
}

/*
 * Which new files their workers insert the rows of: none whose rows are needed
 * before the final unit. A file that goes alone (HASH_BATCH_BYTES, the
 * checkpoint interval, lowered by DUPEREMOVE_CHECKPOINT_BYTES), and one whose
 * block hashes could flush mid-file (#161; DUPEREMOVE_BLOCK_BATCH lowers the
 * batch), is written by the listing first.
 */
MU_TEST(test_which_new_files_their_workers_insert) {
	struct layout_copy lc = {0};	/* off */
	struct scan_hash sh = {
		.cfg = { .layout = &lc, .hash = { .blocksize = 4096,
						  .block_batch_max = 16 } },
		.checkpoint_interval = CHECKPOINT_INTERVAL_BYTES,
	};

	mu_check(scan_hash_inserts_row(&sh, 0));
	mu_check(scan_hash_inserts_row(&sh, HASH_BATCH_BYTES - 1));
	mu_check(!scan_hash_inserts_row(&sh, HASH_BATCH_BYTES));

	sh.checkpoint_interval = 64 * 1024;
	mu_check(scan_hash_inserts_row(&sh, 64 * 1024 - 1));
	mu_check(!scan_hash_inserts_row(&sh, 64 * 1024));
	sh.checkpoint_interval = CHECKPOINT_INTERVAL_BYTES;

	/* Without block hashes the batch is no limit. */
	mu_check(scan_hash_inserts_row(&sh, 16 * 4096 + 1));
	sh.cfg.hash.block_hashes = true;
	mu_check(scan_hash_inserts_row(&sh, 16 * 4096 - 1));	/* 16 blocks */
	mu_check(!scan_hash_inserts_row(&sh, 16 * 4096 + 1));	/* 17 */
}

static void hb_close_file(struct fm_file *f)
{
	if (f->fd >= 0)
		close(f->fd);
	if (f->path[0])
		unlink(f->path);
}

/*
 * A new file stopped mid-file writes no checkpoint: it has no row for one to
 * refer to until its final unit. A file with a hole is read in two passes, and
 * the stop comes after the first, where an old file checkpoints.
 */
MU_TEST(test_a_new_file_stopped_mid_file_writes_no_checkpoint) {
	_cleanup_(hb_close_file) struct fm_file f = fm_open(__func__, 2, true);
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	struct pscan_thread slot = {0};
	struct file row = { .ino = 930801, .size = 0, .mtime = 1,
			    .dedupe_seq = 1 };
	int64_t ids[1];
	uint64_t takes;

	if (f.fd < 0)
		return;
	hb_init(&fs, &wk, ids, 0, 930800, &slot);
	fs.hash.cfg.checkpoints = true;
	row.id = hb_next_id(&fs);
	row.filename = f.path;
	row.size = f.size;
	mu_check(scan_hash_inserts_row(&fs.hash, row.size));
	scan_hash_queue_new(&fs.hash, &row);
	fs.hash.q.draining = true;

	_cleanup_(hb_unwatch) struct csum_worker *watch = hb_watch(&wk, false);
	hb_real_open = true;
	hb_stop_from = 2;	/* past the worker's check and the open */
	takes = rb_lock_takes();
	worker_run(&wk);

	mu_assert_int_eq(3, hb_calls);	/* the third: after the first pass */
	mu_assert_int_eq(0, rb_lock_takes() - takes);
	mu_assert_int_eq(0, wk.batches.files);
}
