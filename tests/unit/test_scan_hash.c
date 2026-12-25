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
 * many units the watched worker held, and interrupted() answers `stop`.
 */
static struct csum_worker *hb_watched;
static bool hb_stop;
static bool hb_open_stops;	/* open the file, and stop from then on */
static unsigned int hb_calls, hb_held[4];

/*
 * And hf_touch(): when a worker hashes the file `path`, write to it at the
 * chosen point, keeping its size and mtime.
 */
enum hf_when { HF_NEVER, HF_BEFORE_MAP, HF_AFTER_MAP, HF_IN_PASS };
static struct {
	const char	*path;
	enum hf_when	when;
	unsigned int	passes;		/* interrupted() calls since the map */
} hf;
static bool hf_shared;		/* every map says that its extents are shared */

static void hf_touch(enum hf_when now)
{
	struct stat st;
	int fd;

	if (!hf.path || hf.when != now)
		return;
	hf.when = HF_NEVER;
	fd = open(hf.path, O_WRONLY);
	if (fd < 0 || fstat(fd, &st) || pwrite(fd, "changed", 7, 0) != 7 ||
	    futimens(fd, (struct timespec[]){ st.st_atim, st.st_mtim }) ||
	    close(fd))
		abort();
	/* Past the tick of the write, or a watch that starts too late refuses
	 * the file for that alone. */
	g_usleep(20000);
}

struct fiemap *scan_hash_test_fiemap(int fd)
{
	struct fiemap *fm;
	int err;

	hf_touch(HF_BEFORE_MAP);
	fm = do_fiemap(fd);
	err = errno;
	for (unsigned int i = 0; hf_shared && fm && i < fm->fm_mapped_extents; i++)
		fm->fm_extents[i].fe_flags |= FIEMAP_EXTENT_SHARED;
	hf_touch(HF_AFTER_MAP);
	hf.passes = 0;
	errno = err;
	return fm;
}

static const struct timespec *hf_clock;	/* while set, the time it is */

int scan_hash_test_clock(clockid_t clock, struct timespec *now)
{
	if (!hf_clock)
		return clock_gettime(clock, now);
	*now = *hf_clock;
	return 0;
}

static void hb_record(void)
{
	if (hb_calls < G_N_ELEMENTS(hb_held))
		hb_held[hb_calls] = hb_watched->batch.n;
	hb_calls++;
}

bool scan_hash_test_interrupted(void)
{
	if (hf.path && ++hf.passes == 2)
		hf_touch(HF_IN_PASS);
	if (!hb_watched)
		return interrupted();
	hb_record();
	return hb_stop;
}

/* Refuses every file it is asked to open, as a FIFO at the name would be. */
int scan_hash_test_open(const char *path, bool *not_regular)
{
	if (!hb_watched)
		return open_listed_file(path, not_regular);
	hb_record();
	if (hb_open_stops) {
		hb_stop = true;
		return open_listed_file(path, not_regular);
	}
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
	hb_stop = hb_open_stops = false;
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
 * Hash the file at `path` (its row is ids[0]) on this thread, as a csum worker
 * does, and write its final unit.
 */
static void hf_hash(struct csum_worker *wk, int64_t id, const char *path,
		    uint64_t size)
{
	struct file_to_scan *f = calloc(1, sizeof(*f));

	if (!f || !(f->path = strdup(path)))
		abort();
	f->fileid = id;
	f->filesize = size;
	csum_whole_file(wk, f, true);
	done_batch_flush(wk, HASH_FLUSH_END);
	free(wk->buffer.buf);
	wk->buffer.buf = NULL;
}

static bool hf_in_ro_subvol(const void *ctx, int fd)
{
	(void)ctx;
	(void)fd;
	return true;
}

static bool hf_no_ro_subvol(const void *ctx, int fd)
{
	(void)ctx;
	(void)fd;
	return false;
}

/* hb_init() for real files: what csum_whole_file() reads of the scan. */
static void hf_init_n(struct filescan *fs, struct csum_worker *wk, int64_t *ids,
		      unsigned int n, uint64_t ino, struct pscan_thread *slot)
{
	hb_init(fs, wk, ids, n, ino, slot);
	layout_copy_init(&fs->layout, true);
	fs->hash.cfg.layout = &fs->layout;
	fs->hash.cfg.readonly_subvol = hf_no_ro_subvol;
	fs->hash.cfg.hash.block_batch_max = BLOCK_BATCH_MAX;
	fs->hash.cfg.hash.zero_max = HASH_ZERO_MAX;
	fs->hash.cfg.hash.extent_hashes = true;
	fs->hash.change_clock_start = change_clock_ns();
}

static void hf_init(struct filescan *fs, struct csum_worker *wk, int64_t *ids,
		    uint64_t ino, struct pscan_thread *slot)
{
	hf_init_n(fs, wk, ids, 1, ino, slot);
}

/* @size bytes (a multiple of 4) no filesystem compresses. */
static uint32_t *hf_noise(size_t size)
{
	uint32_t *data = malloc(size);

	if (!data)
		abort();
	for (uint32_t i = 0, x = 1; i < size / sizeof(*data); i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		data[i] = x;
	}
	return data;
}

/*
 * Write a file of its own @size incompressible bytes; its map, or NULL where it
 * makes no layout key. Its ctime is past the clock tick when this returns.
 */
static struct fiemap *hf_noise_file(const char *dir, const char *name,
				    size_t size, char *path)
{
	_cleanup_(freep) uint32_t *data = hf_noise(size);
	struct file_version none = {0};
	unsigned char key[DIGEST_LEN];
	struct fiemap *fm;
	int fd;

	scratch_file(dir, name, 0, 0, path);
	fd = open(path, O_WRONLY);
	if (fd < 0 || write(fd, data, size) != (ssize_t)size)
		abort();
	fm = do_fiemap(fd);
	close(fd);
	g_usleep(20000);
	if (fm && !fiemap_layout_key(fm, size, &none, key)) {
		free(fm);
		fm = NULL;
	}
	return fm;
}

/*
 * A file written to while it is hashed is no donor for the layout copy: its map
 * still matches a clone of what it was, but part of its digest is of the new
 * bytes. Written before the map, between map and reads, or between two reads,
 * with size and mtime unchanged after. Left alone, it is one.
 */
MU_TEST(test_a_file_changed_while_hashed_is_no_donor) {
	const enum hf_when when[] = { HF_NEVER, HF_BEFORE_MAP, HF_AFTER_MAP,
				      HF_IN_PASS };
	const size_t size = 3 * READ_BUF_LEN;
	char dir[PATH_MAX];
	char path[PATH_MAX];
	size_t donors[4];
	bool touched[4], mapped = true;
	uint64_t written[4];

	scratch_make(dir, "donor");
	for (unsigned int i = 0; i < 4; i++) {
		_cleanup_(rb_free) struct filescan fs;
		struct pscan_thread slot = {0};
		struct csum_worker wk;
		int64_t ids[1];
		_cleanup_(freep) struct fiemap *fm =
			hf_noise_file(dir, "f", size, path);

		mapped = mapped && fm;

		hf_init(&fs, &wk, ids, 931000 + i, &slot);
		hf.path = path;
		hf.when = when[i];
		hf_hash(&wk, ids[0], path, size);
		touched[i] = hf.when == HF_NEVER;
		hf.path = NULL;
		donors[i] = fs.layout.donors.count;
		written[i] = hb_written(&fs, ids, 1);
		layout_copy_free(&fs.layout);
	}
	scratch_remove(dir);
	if (!mapped) {
		printf("\n[scan_hash] skipping %s: no usable extent map here\n",
		       __func__);
		return;
	}
	for (unsigned int i = 0; i < 4; i++) {
		mu_check(touched[i]);
		mu_assert_int_eq(1, written[i]);
		mu_assert_int_eq(i == 0, donors[i]);
	}
}

/*
 * A write later in the tick of a file's last change leaves the same ctime, so
 * such a file is no donor however it was hashed.
 */
MU_TEST(test_a_file_changed_in_this_tick_is_no_donor) {
	const size_t size = 2 * READ_BUF_LEN;
	char dir[PATH_MAX], path[PATH_MAX];
	size_t donors[2];
	bool mapped;

	scratch_make(dir, "tick");
	{
		_cleanup_(freep) struct fiemap *fm =
			hf_noise_file(dir, "f", size, path);

		mapped = fm;
	}
	for (unsigned int held = 0; held < 2; held++) {
		_cleanup_(rb_free) struct filescan fs;
		struct pscan_thread slot = {0};
		struct csum_worker wk;
		struct stat st;
		int64_t ids[1];

		if (stat(path, &st))
			abort();
		hf_init(&fs, &wk, ids, 931100 + held, &slot);
		hf_clock = held ? &st.st_ctim : NULL;
		hf_hash(&wk, ids[0], path, size);
		hf_clock = NULL;
		donors[held] = fs.layout.donors.count;
		layout_copy_free(&fs.layout);
	}
	scratch_remove(dir);
	mu_assert_int_eq(mapped, donors[0]);
	mu_assert_int_eq(0, donors[1]);
}

/*
 * What the watch itself asks: a file whose last change is in the current clock
 * tick is refused, since a write right after would leave the same ctime; so is
 * a resumed one whose mtime is not the listing's, and one that cannot be
 * stat'ed.
 */
MU_TEST(test_donor_watch_needs_a_settled_file) {
	char dir[PATH_MAX];
	struct scan_resume resume = {0};
	struct file_to_scan fresh = {0}, resumed = { .resume = &resume };
	struct donor_watch w;
	unsigned int refused = 0, same_tick = 0, same_tick_ok = 0;
	bool settled, same, other, bad, version;
	char path[PATH_MAX];
	struct statx sx;
	struct stat st;
	int fd;

	scratch_make(dir, "watch");
	/*
	 * A tick may end between the two calls, but not every time. The ctime
	 * of a file nobody has read yet is mostly that of the tick itself; one
	 * read before may be finer than the clock, and then lies past it.
	 */
	for (unsigned int i = 0; i < 50; i++) {
		struct timespec tick;

		scratch_file(dir, "f", 1, 'x', path);
		fd = open(path, O_RDWR);
		if (fd < 0)
			abort();
		donor_watch_begin(&w, fd, &fresh);
		clock_gettime(CLOCK_REALTIME_COARSE, &tick);
		if (w.version.ctime == time_ns(tick.tv_sec, tick.tv_nsec)) {
			same_tick++;
			same_tick_ok += w.ok;
		}
		close(fd);
		unlink(path);
	}
	scratch_file(dir, "f", 4096, 'x', path);
	fd = open(path, O_RDWR);
	if (fd < 0)
		abort();
	for (unsigned int i = 0; i < 50; i++) {
		if (pwrite(fd, "y", 1, 0) != 1)
			abort();
		donor_watch_begin(&w, fd, &fresh);
		refused += !w.ok;
	}
	g_usleep(20000);
	donor_watch_begin(&w, fd, &fresh);
	settled = w.ok && donor_unchanged(&w, fd);
	if (fstat(fd, &st) || statx(fd, "", AT_EMPTY_PATH, STATX_BTIME, &sx))
		abort();
	version = w.version.ino == st.st_ino &&
		  w.version.ctime == time_ns(st.st_ctim.tv_sec,
					     st.st_ctim.tv_nsec) &&
		  w.version.btime == (sx.stx_mask & STATX_BTIME ?
				      time_ns(sx.stx_btime.tv_sec,
					      sx.stx_btime.tv_nsec) : 0);
	resumed.mtime = st.st_mtim.tv_sec * 1000000000ULL + st.st_mtim.tv_nsec;
	donor_watch_begin(&w, fd, &resumed);
	same = w.ok;
	resumed.mtime--;
	donor_watch_begin(&w, fd, &resumed);
	other = w.ok;
	close(fd);
	donor_watch_begin(&w, fd, &fresh);
	bad = w.ok;
	scratch_remove(dir);

	if (!same_tick)
		printf("[scan_hash] skipping the same-tick case: none seen\n");
	mu_assert_int_eq(0, same_tick_ok);
	mu_check(refused > 0);
	mu_check(version);
	mu_check(settled);
	mu_check(same);
	mu_check(!other);
	mu_check(!bad);
}

/*
 * A file whose extents cannot be mapped is named, with the error, and counted
 * as skipped. It used to print the error alone and count nothing, so a run
 * that left files out ended like a complete one. /proc has no FIEMAP.
 */
MU_TEST(test_a_file_that_cannot_be_mapped_is_named_and_counted) {
	_cleanup_(rb_free) struct filescan fs;
	struct pscan_thread slot = {0};
	uint64_t skips[SCAN_SKIP__COUNT];
	struct csum_worker wk;
	struct capture c;
	char *out, *err, *want;
	int64_t ids[1];
	bool named;

	hf_init(&fs, &wk, ids, 931100, &slot);
	capture_start(&c);
	hf_hash(&wk, ids[0], "/proc/self/status", 4096);
	capture_stop(&c, &out, &err);
	/* procfs has no FIEMAP. */
	want = g_strdup_printf("/proc/self/status: %s.", strerror(EOPNOTSUPP));
	named = strstr(err, want) != NULL;
	g_free(want);
	g_free(out);
	g_free(err);
	filescan_get_skips(&fs.stats, skips);
	layout_copy_free(&fs.layout);

	mu_check(named);
	mu_assert_int_eq(1, skips[SCAN_SKIP_UNREADABLE]);
	mu_assert_int_eq(0, skips[SCAN_SKIP_CHANGED]);
	mu_check(hb_written(&fs, ids, 1) == 0);
}

static int hf_sql_work(struct dbhandle *wdb, void *arg)
{
	return sqlite3_exec(wdb->db, arg, NULL, NULL, NULL);
}

static int hf_count_work(struct dbhandle *wdb, void *arg)
{
	int64_t *id = arg;
	char sql[160];

	snprintf(sql, sizeof(sql), "select (select count(*) from extents where"
		 " fileid = %" PRId64 ") * 100 + (select count(*) from blocks"
		 " where fileid = %" PRId64 ")", *id, *id);
	*id = dbfile_query_u64(wdb->db, sql);
	return 0;
}

struct hf_flags {
	int64_t id;
	unsigned int clear, set;	/* before the row is read */
	unsigned int flags;	/* out */
};

static int hf_flags_work(struct dbhandle *wdb, void *arg)
{
	struct hf_flags *f = arg;
	char sql[128];

	snprintf(sql, sizeof(sql), "update files set flags = flags & ~%u | %u"
		 " where id = %" PRId64, f->clear, f->set, f->id);
	if (sqlite3_exec(wdb->db, sql, NULL, NULL, NULL))
		abort();
	snprintf(sql, sizeof(sql), "select flags from files where id = %" PRId64,
		 f->id);
	f->flags = dbfile_query_u64(wdb->db, sql);
	return 0;
}

/*
 * A row says whether its file has a hole, for the election of a dedupe target.
 * The one hashed says so, and so does an older binary's that its recheck keeps:
 * this hole is within the only block, so it changes no digest. That row did not
 * say which hashes it has either. One look settles both, and what the row said
 * besides stays.
 */
MU_TEST(test_a_row_says_that_its_file_has_a_hole) {
	static const struct scanw_ops ops = { .work = hf_flags_work };
	const unsigned int kinds = FILE_HASH_KINDS_KNOWN | FILE_EXTENT_HASHES;
	const unsigned int old = FILE_SCAN_CHECKED & ~FILE_ZERO_RUN_CHECKED;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	const size_t size = 100000, data[2] = { size, 16384 };
	unsigned int hashed[2], cleared[2], rechecked[2];
	char dir[PATH_MAX], path[PATH_MAX];
	bool kept[2], mapped = true;

	scratch_make(dir, "holes");
	for (unsigned int i = 0; i < 2; i++) {
		_cleanup_(rb_free) struct filescan fs;
		_cleanup_(freep) struct fiemap *fm = NULL;
		struct pscan_thread slot = {0};
		struct csum_worker wk;
		struct hf_flags f = {0};
		struct file row = { .size = size };
		int64_t ids[1];
		int fd;

		scratch_file(dir, "f", data[i], 'x', path);
		if (truncate(path, size))
			abort();
		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			fm = do_fiemap(fd);
			close(fd);
		}
		/* tmpfs has no map, and some filesystems no holes this small. */
		mapped = mapped && fm && fiemap_has_hole(fm, size) == (i == 1);

		hf_init(&fs, &wk, ids, 932000 + i, &slot);
		hf_hash(&wk, ids[0], path, size);
		f.id = ids[0];
		scanw_unit(fs.writer, &ops, &f);
		hashed[i] = f.flags;

		f.clear = ~old;
		f.set = FILE_DEDUPE_REFUSED;
		scanw_unit(fs.writer, &ops, &f);
		cleared[i] = f.flags;
		row.id = ids[0];
		row.flags = f.flags;
		fs.params.hash = fs.hash.cfg.hash;
		kept[i] = row_is_current(&fs, path, &row,
					 row_kinds(db, &row));
		f.clear = f.set = 0;
		scanw_unit(fs.writer, &ops, &f);
		rechecked[i] = f.flags;
		layout_copy_free(&fs.layout);
		unlink(path);
	}
	scratch_remove(dir);
	if (!mapped) {
		printf("\n[scan_hash] skipping %s: no usable extent map here\n",
		       __func__);
		return;
	}
	for (unsigned int i = 0; i < 2; i++) {
		unsigned int want = FILE_SCAN_CHECKED | kinds |
				    (i ? FILE_HAS_HOLE : 0);

		mu_check(kept[i]);
		mu_assert_int_eq(want, hashed[i]);
		mu_assert_int_eq(old | FILE_DEDUPE_REFUSED, cleared[i]);
		mu_assert_int_eq(want | FILE_DEDUPE_REFUSED, rechecked[i]);
	}
}

/*
 * A checkpoint that cannot be written takes its rows back out of the hashfile,
 * so they must still be staged for the next write. They were marked as stored
 * within the failed unit, and the file was finished without them.
 */
MU_TEST(test_a_failed_checkpoint_keeps_its_rows_staged) {
	static const struct scanw_ops sql = { .work = hf_sql_work };
	static const struct scanw_ops count = { .work = hf_count_work };
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	struct extent_csum extents[2] = { { .loff = 0, .poff = 1 << 20,
					    .len = 4096 },
					  { .loff = 4096, .poff = 2 << 20,
					    .len = 4096 } };
	struct block_csum blocks[3] = { { .loff = 0 }, { .loff = 4096 },
					{ .loff = 8192 } };
	struct hash_core hc = { .off = 12288, .filesize = 1 << 20,
				.rows = { .extents = extents,
					  .extents_count = 2,
					  .extents_index = 2,
					  .blocks = blocks,
					  .blocks_count = 3,
					  .blocks_index = 3 } };
	const struct fm_rec recs[] = { { 0, 1 << 20, 65536, 0 } };
	_cleanup_(freep) struct fiemap *map = mkmap(recs, 1);
	static const struct scanw_ops flags = { .work = hf_flags_work };
	struct hf_flags row = {0};
	int64_t ids[1], n[2];
	int failed, stored;

	hb_init(&fs, &wk, ids, 1, 931200, NULL);
	hash_core_start(&hc);
	hc.fiemap = map;
	/* On the writer's own connection, so it goes with it. */
	if (scanw_unit(fs.writer, &sql, "create temp trigger fail_ck before "
		       "insert on scan_checkpoints begin "
		       "select raise(abort, 'test'); end"))
		abort();
	failed = write_checkpoint(fs.writer, &hc, ids[0], 7);
	mu_assert_int_eq(2, hc.rows.extents_index);
	mu_assert_int_eq(3, hc.rows.blocks_index);
	mu_assert_int_eq(0, hc.rows.blocks_flushed);
	n[0] = ids[0];
	scanw_unit(fs.writer, &count, &n[0]);

	if (scanw_unit(fs.writer, &sql, "drop trigger fail_ck"))
		abort();
	stored = write_checkpoint(fs.writer, &hc, ids[0], 7);
	n[1] = ids[0];
	scanw_unit(fs.writer, &count, &n[1]);
	row.id = ids[0];
	scanw_unit(fs.writer, &flags, &row);

	mu_check(failed != 0);
	mu_assert_int_eq(0, n[0]);
	mu_check(stored == 0);
	mu_assert_int_eq(203, n[1]);
	mu_assert_int_eq(0, hc.rows.extents_index);
	mu_assert_int_eq(0, hc.rows.blocks_index);
	mu_assert_int_eq(3, hc.rows.blocks_flushed);
	/* The row says what a finished one of this run says. */
	mu_assert_int_eq(FILE_SCAN_CHECKED | FILE_HAS_HOLE |
			 FILE_HASH_KINDS_KNOWN, row.flags);
}

/*
 * Copies of a donor's hashes (#206) in a worker's batch. The donor's rows are
 * made up, one record each; HC_SIZE is far past HASH_BATCH_BYTES.
 */
#define HC_SIZE	(4 * 1024 * 1024)

static int hc_donor_work(struct dbhandle *wdb, void *arg)
{
	struct file_done_unit *u = arg;
	struct extent_csum rows = { .loff = 0, .poff = 1 << 20,
				    .len = HC_SIZE };

	return dbfile_store_extent_hashes(wdb, u->fileid, 1, &rows) ||
	       dbfile_update_scanned_file(wdb, u->fileid, u->digest, u->flags, 1);
}

/* Make @id a hashed file whose storage a copy unit of @phys == 1 MiB names. */
static void hc_donor(struct filescan *fs, int64_t id)
{
	static const struct scanw_ops ops = { .work = hc_donor_work };
	struct file_done_unit u = hb_unit(fs, id, HC_SIZE);

	if (scanw_unit(fs->writer, &ops, &u))
		abort();
}

/* Put file @id in the batch as a copy of @donor. */
static void hc_add(struct filescan *fs, struct csum_worker *wk, int64_t id,
		   int64_t donor, uint64_t phys)
{
	const struct fm_rec rec[] = { { 0, phys, HC_SIZE, 0 } };
	struct file_to_scan *file = calloc(1, sizeof(*file));
	struct file_done_unit u = {
		.writer = fs->writer, .fileid = id, .donor = donor,
		.fiemap = mkmap(rec, 1), .file = file, .size = HC_SIZE,
	};

	if (!file || !(file->path = strdup("/hb/copy")))
		abort();
	file->fileid = id;
	file->filesize = HC_SIZE;
	done_batch_add(wk, &u);
}

/* Frees the declined copies a test leaves with the worker; how many. */
static unsigned int hc_drop_declined(struct csum_worker *wk)
{
	unsigned int n = 0;

	while (wk->declined) {
		struct file_to_scan *f = wk->declined;

		wk->declined = f->next;
		free_file_to_scan(&f);
		n++;
	}
	return n;
}

/*
 * Copies wait in the batch with the hashed files and are written under the same
 * take of the lock: one take per copy made the lock the scan's bottleneck. They
 * hold no hashes, so their size does not fill it. Each has its donor's digest
 * then, and counts as a file and with its bytes, as the listing counted it: a
 * tree of snapshots ended its scan far below 100%.
 */
MU_TEST(test_copies_are_written_with_the_batch_and_counted) {
	_cleanup_(rb_free) struct filescan fs;
	struct pscan_thread slot = {0};
	struct layout_copy_stats copied;
	struct scan_totals totals;
	struct csum_worker wk;
	int64_t ids[4];
	uint64_t takes;

	hf_init_n(&fs, &wk, ids, 4, 933000, &slot);
	hc_donor(&fs, ids[0]);
	takes = rb_lock_takes();
	hc_add(&fs, &wk, ids[1], ids[0], 1 << 20);
	hb_add(&fs, &wk, ids[2], 4096);
	hc_add(&fs, &wk, ids[3], ids[0], 1 << 20);
	mu_assert_int_eq(0, rb_lock_takes() - takes);
	mu_check(slot.total_scanned_bytes == 0);
	done_batch_flush(&wk, HASH_FLUSH_END);
	mu_assert_int_eq(1, rb_lock_takes() - takes);

	copied = layout_copy_get_stats(&fs.layout);
	filescan_get_totals(&fs.stats, &totals);
	layout_copy_free(&fs.layout);
	mu_check(hb_written(&fs, ids, 4) == 15);
	mu_assert_int_eq(0, hc_drop_declined(&wk));
	mu_assert_int_eq(2, copied.files);
	mu_check(copied.bytes == 2 * HC_SIZE);
	mu_assert_int_eq(3, slot.total_scanned_files);
	mu_check(slot.total_scanned_bytes == 2 * HC_SIZE);
	mu_assert_int_eq(3, wk.batches.files);
	mu_assert_int_eq(1, totals.hashed_files);
}

/*
 * A copy whose donor's rows are gone, or are of other storage by now, or whose
 * write fails, goes back to the worker: no digest, and counted as nothing yet.
 * The files around it are written.
 */
MU_TEST(test_a_declined_copy_goes_back_to_its_worker) {
	_cleanup_(rb_free) struct filescan fs;
	struct pscan_thread slot = {0};
	struct csum_worker wk;
	unsigned int declined;
	uint64_t copied;
	int64_t ids[6];

	hf_init_n(&fs, &wk, ids, 6, 933100, &slot);
	hc_donor(&fs, ids[0]);
	hc_add(&fs, &wk, ids[1], ids[5], 1 << 20);	/* no rows */
	hc_add(&fs, &wk, ids[2], ids[0], 2 << 20);	/* other storage */
	hc_add(&fs, &wk, ids[3], ids[0], 1 << 20);	/* fails */
	hc_add(&fs, &wk, ids[4], ids[0], 1 << 20);
	scanw_set_fault(fs.writer, &(struct scanw_fault){
				.step = SCANW_WRITE, .nth = 1 });
	done_batch_flush(&wk, HASH_FLUSH_END);

	copied = layout_copy_get_stats(&fs.layout).files;
	layout_copy_free(&fs.layout);
	declined = hc_drop_declined(&wk);
	mu_check(!filescan_batch_lost(&fs));
	mu_check(hb_written(&fs, ids, 6) == (1 | 1 << 4));
	mu_assert_int_eq(3, declined);
	mu_assert_int_eq(1, copied);
	mu_assert_int_eq(1, slot.total_scanned_files);
	mu_check(slot.total_scanned_bytes == HC_SIZE);
	mu_assert_int_eq(1, wk.batches.files);
}

/*
 * When the batch is lost the scan stops: its copies are dropped, neither
 * hashed nor counted as copied.
 */
MU_TEST(test_copies_of_a_lost_batch_are_dropped) {
	_cleanup_(rb_free) struct filescan fs;
	struct pscan_thread slot = {0};
	struct csum_worker wk;
	uint64_t copied;
	int64_t ids[3];

	hf_init_n(&fs, &wk, ids, 3, 933200, &slot);
	hc_donor(&fs, ids[0]);
	hc_add(&fs, &wk, ids[1], ids[0], 1 << 20);
	hc_add(&fs, &wk, ids[2], ids[0], 1 << 20);
	scanw_set_fault(fs.writer, &(struct scanw_fault){
				.step = SCANW_WRITE, .nth = 2,
				.loses_batch = true });
	done_batch_flush(&wk, HASH_FLUSH_END);

	copied = layout_copy_get_stats(&fs.layout).files;
	layout_copy_free(&fs.layout);
	mu_check(filescan_batch_lost(&fs));
	mu_assert_int_eq(0, hc_drop_declined(&wk));
	mu_assert_int_eq(0, copied);
	mu_check(slot.total_scanned_bytes == 0);
}

/*
 * An interrupted worker writes the copies it holds like the hashed files, and
 * one declined then is dropped with the queue, unhashed.
 */
MU_TEST(test_an_interrupted_worker_writes_the_copies_it_holds) {
	_cleanup_(rb_free) struct filescan fs;
	struct pscan_thread slot = {0};
	struct csum_worker wk;
	int64_t ids[3];
	uint64_t pops;

	hf_init_n(&fs, &wk, ids, 3, 933300, &slot);
	pops = fs.hash.q.pops;
	hc_donor(&fs, ids[0]);
	hc_add(&fs, &wk, ids[1], ids[0], 1 << 20);
	hc_add(&fs, &wk, ids[2], ids[0], 2 << 20);	/* declined */
	hb_queue(&fs, "/hb/dropped", 4096);
	hb_drain(&fs);
	_cleanup_(hb_unwatch) struct csum_worker *watch = hb_watch(&wk, true);
	worker_run(&wk);

	layout_copy_free(&fs.layout);
	mu_check(hb_written(&fs, ids, 3) == 3);
	mu_check(wk.declined == NULL);
	mu_assert_int_eq(2, hb_calls);	/* interrupted(): both dropped */
	mu_assert_int_eq(1, fs.hash.q.pops - pops);
	mu_assert_int_eq(1, slot.total_scanned_files);
}

/* Offers a file without rows as the donor of the file at @path. */
static bool hc_offer_gone(struct filescan *fs, const struct fiemap *fm,
			  const char *path, uint64_t size, int64_t gone)
{
	unsigned char key[DIGEST_LEN];
	struct file_to_scan fresh = {0};
	struct donor_watch w;
	bool ok;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		abort();
	donor_watch_begin(&w, fd, &fresh);
	close(fd);
	ok = fiemap_layout_key(fm, size, &w.version, key);
	if (ok)
		layout_copy_add(&fs->layout, key, gone);
	return ok;
}

/*
 * A file whose donor is gone when its copy is to be written is hashed by the
 * same worker, though nothing else is queued any more, and counts once, with
 * its bytes once, as hashed. Small, so it waits in the batch until the worker
 * is about to exit, and large, so it is written at once.
 */
MU_TEST(test_a_file_whose_donor_is_gone_is_hashed_and_counted_once) {
	const size_t sizes[] = { 64 * 1024, 2 * READ_BUF_LEN };
	char dir[PATH_MAX], path[PATH_MAX];
	bool mapped = true;
	struct {
		uint64_t written, bytes, files, hashed, copied;
	} got[2];

	scratch_make(dir, "gone");
	hf_shared = true;
	for (unsigned int i = 0; i < 2; i++) {
		_cleanup_(rb_free) struct filescan fs;
		_cleanup_(freep) struct fiemap *fm =
			hf_noise_file(dir, "f", sizes[i], path);
		struct pscan_thread slot = {0};
		struct scan_totals totals;
		struct csum_worker wk;
		struct file_to_scan *f = calloc(1, sizeof(*f));
		int64_t ids[2];

		hf_init_n(&fs, &wk, ids, 2, 933400 + 10 * i, &slot);
		mapped = mapped && fm &&
			 hc_offer_gone(&fs, fm, path, sizes[i], ids[1]);
		if (!f || !(f->path = strdup(path)))
			abort();
		f->fileid = ids[0];
		f->filesize = sizes[i];
		scan_workq_push(&fs.hash.q, f);
		hb_drain(&fs);
		hang_guard(__func__);	/* a copy tried again is declined again */
		worker_run(&wk);
		hang_unguard();
		free(wk.buffer.buf);

		filescan_get_totals(&fs.stats, &totals);
		got[i].written = hb_written(&fs, ids, 1);
		got[i].bytes = slot.total_scanned_bytes;
		got[i].files = slot.total_scanned_files;
		got[i].hashed = totals.hashed_files;
		got[i].copied = layout_copy_get_stats(&fs.layout).files;
		layout_copy_free(&fs.layout);
	}
	hf_shared = false;
	scratch_remove(dir);
	if (!mapped) {
		printf("\n[scan_hash] skipping %s: no usable extent map here\n",
		       __func__);
		return;
	}
	for (unsigned int i = 0; i < 2; i++) {
		mu_assert_int_eq(1, got[i].written);
		mu_check(got[i].bytes == sizes[i]);
		mu_assert_int_eq(1, got[i].files);
		mu_assert_int_eq(1, got[i].hashed);
		mu_assert_int_eq(0, got[i].copied);
	}
}

/*
 * One declined by the write a worker does because no work comes is hashed then,
 * not when the next file or the drain comes.
 */
MU_TEST(test_a_copy_declined_while_the_queue_is_empty_is_hashed_at_once) {
	_cleanup_(rb_free) struct filescan fs;
	_cleanup_(freep) struct fiemap *fm = NULL;
	const size_t size = 64 * 1024;
	char dir[PATH_MAX], path[PATH_MAX];
	struct pscan_thread slot = {0};
	struct csum_worker wk;
	struct file_to_scan *f = calloc(1, sizeof(*f));
	bool mapped;
	int64_t ids[2];
	gint64 took;
	GThread *t;

	scratch_make(dir, "gone");
	fm = hf_noise_file(dir, "f", size, path);
	hf_init_n(&fs, &wk, ids, 2, 933500, &slot);
	fs.hash.q.draining = false;	/* the fixture's own drain */
	mapped = fm && hc_offer_gone(&fs, fm, path, size, ids[1]);
	if (!f || !(f->path = strdup(path)))
		abort();
	f->fileid = ids[0];
	f->filesize = size;
	hf_shared = true;
	scan_workq_push(&fs.hash.q, f);
	t = g_thread_new("hb-worker", hb_worker, &wk);
	took = hb_written_after(&fs, ids, g_get_monotonic_time());
	hb_drain(&fs);
	g_thread_join(t);
	hf_shared = false;
	free(wk.buffer.buf);
	layout_copy_free(&fs.layout);
	scratch_remove(dir);
	if (!mapped) {
		printf("\n[scan_hash] skipping %s: no usable extent map here\n",
		       __func__);
		return;
	}
	mu_check(took >= 0);
}

/*
 * A clone that was made, or whose storage was written, after the scan began is
 * hashed: a file hashed earlier in the run may have held those extents with
 * other bytes, rewritten in place (nodatacow) or freed and used again since. One
 * unchanged since before the scan takes the copy.
 */
MU_TEST(test_a_file_changed_since_the_scan_began_takes_no_copy) {
	const size_t size = 64 * 1024;
	char dir[PATH_MAX], path[PATH_MAX];
	uint64_t copied[2] = {0};
	bool mapped = true;

	scratch_make(dir, "since");
	hf_shared = true;
	for (unsigned int i = 0; i < 2; i++) {
		_cleanup_(rb_free) struct filescan fs;
		_cleanup_(freep) struct fiemap *fm =
			hf_noise_file(dir, "f", size, path);
		struct pscan_thread slot = {0};
		struct csum_worker wk;
		struct stat st;
		int64_t ids[2];

		hf_init_n(&fs, &wk, ids, 2, 933600 + 10 * i, &slot);
		if (stat(path, &st))
			abort();
		/* In the same tick of the clock is not before it. */
		fs.hash.change_clock_start = time_ns(st.st_ctim.tv_sec,
						     st.st_ctim.tv_nsec) + i;
		/* The donor is the file itself, hashed under another id. */
		hf_hash(&wk, ids[0], path, size);
		mapped = mapped && fm && fs.layout.donors.count == 1;
		hf_hash(&wk, ids[1], path, size);
		copied[i] = layout_copy_get_stats(&fs.layout).files;
		layout_copy_free(&fs.layout);
	}
	hf_shared = false;
	scratch_remove(dir);
	if (!mapped) {
		printf("\n[scan_hash] skipping %s: no usable extent map here\n",
		       __func__);
		return;
	}
	mu_assert_int_eq(0, copied[0]);
	mu_assert_int_eq(1, copied[1]);
}

/*
 * A copy's row has the flags its donor's got, or the next run hashes the file
 * after all, and says for itself whether a read-only subvolume holds it.
 */
MU_TEST(test_a_copys_row_has_the_flags_of_a_hashed_one) {
	static const struct scanw_ops flags = { .work = hf_flags_work };
	const size_t size = 64 * 1024;
	_cleanup_(rb_free) struct filescan fs;
	struct pscan_thread slot = {0};
	struct csum_worker wk;
	char dir[PATH_MAX], path[PATH_MAX];
	_cleanup_(freep) struct fiemap *fm = NULL;
	struct hf_flags row[3] = {0};
	uint64_t copied;
	int64_t ids[3];
	int failed = 0;

	scratch_make(dir, "flags");
	hf_shared = true;
	fm = hf_noise_file(dir, "f", size, path);
	hf_init_n(&fs, &wk, ids, 3, 933700, &slot);
	hf_hash(&wk, ids[0], path, size);
	hf_hash(&wk, ids[1], path, size);
	fs.hash.cfg.readonly_subvol = hf_in_ro_subvol;
	hf_hash(&wk, ids[2], path, size);
	hf_shared = false;
	scratch_remove(dir);
	for (unsigned int i = 0; i < 3; i++) {
		row[i].id = ids[i];
		failed += scanw_unit(fs.writer, &flags, &row[i]) != 0;
	}
	copied = layout_copy_get_stats(&fs.layout).files;
	layout_copy_free(&fs.layout);
	if (!fm) {
		printf("\n[scan_hash] skipping %s: no usable extent map here\n",
		       __func__);
		return;
	}
	mu_assert_int_eq(0, failed);
	mu_assert_int_eq(2, copied);
	mu_check(row[0].flags & FILE_EXTENT_HASHES);
	mu_check(!(row[0].flags & FILE_RO_SUBVOL));
	mu_assert_int_eq(row[0].flags, row[1].flags);
	mu_assert_int_eq(row[0].flags | FILE_RO_SUBVOL, row[2].flags);
}

/*
 * The worker takes a declined copy before what is queued, and only that one may
 * not be copied: the next file may.
 */
MU_TEST(test_only_the_declined_file_is_kept_from_a_copy) {
	_cleanup_(rb_free) struct filescan fs;
	struct file_to_scan *first, *second;
	struct file_to_scan declined = {0};
	bool may_first = true, may_second;
	struct csum_worker wk;
	int64_t ids[1];

	hf_init(&fs, &wk, ids, 933800, NULL);
	hb_queue(&fs, "/hb/queued", 1);
	wk.declined = &declined;
	first = worker_next(&wk, &may_first);
	may_second = may_first;
	second = worker_next(&wk, &may_second);
	layout_copy_free(&fs.layout);
	mu_check(first == &declined && !may_first);
	mu_check(second && second != first && may_second);
	free_file_to_scan(&second);
}

/*
 * Which files are keyed: below LAYOUT_COPY_UNSHARED_MIN only one that shares
 * all its extents, since no other has a twin; from there on any. None with the
 * copy off.
 */
MU_TEST(test_a_small_file_is_keyed_only_if_all_its_extents_are_shared) {
	const uint32_t SH = FIEMAP_EXTENT_SHARED;
	const struct fm_rec none[] = { { 0, 1 << 20, 4096, 0 },
				       { 4096, 2 << 20, 4096, 0 } };
	const struct fm_rec part[] = { { 0, 1 << 20, 4096, SH },
				       { 4096, 2 << 20, 4096, 0 } };
	const struct fm_rec tail[] = { { 0, 1 << 20, 4096, 0 },
				       { 4096, 2 << 20, 4096, SH } };
	const struct fm_rec all[] = { { 0, 1 << 20, 4096, SH },
				      { 4096, 2 << 20, 4096, SH } };
	const struct {
		const struct fm_rec *recs;
		unsigned int n;
		uint64_t size;
		bool keyed;
	} cases[] = {
		{ none, 2, READ_BUF_LEN - 1, false },
		{ part, 2, READ_BUF_LEN - 1, false },
		{ tail, 2, READ_BUF_LEN - 1, false },
		{ all, 2, READ_BUF_LEN - 1, true },
		{ all, 1, 1, true },
		{ none, 2, READ_BUF_LEN, true },
		{ all, 2, READ_BUF_LEN, true },
	};
	const struct file_version v = {0};
	struct layout_copy on, off;
	unsigned int right = 0, keyed_off = 0;

	layout_copy_init(&on, true);
	layout_copy_init(&off, false);
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		_cleanup_(freep) struct fiemap *fm = mkmap(cases[i].recs,
							   cases[i].n);
		unsigned char key[DIGEST_LEN];

		right += layout_copy_key(&on, fm, cases[i].size, &v, key) ==
			 cases[i].keyed;
		keyed_off += layout_copy_key(&off, fm, cases[i].size, &v, key);
	}
	layout_copy_free(&on);
	layout_copy_free(&off);
	mu_assert_int_eq(ARRAY_SIZE(cases), right);
	mu_assert_int_eq(0, keyed_off);
}

/*
 * A file the run gives up on mid-way counts for what was read of it, one
 * buffer here, and not as a file: credited like a finished one, an interrupted
 * scan's last hashing record read 100%.
 */
MU_TEST(test_a_file_stopped_midway_credits_only_what_was_read) {
	const size_t size = 3 * READ_BUF_LEN;
	_cleanup_(rb_free) struct filescan fs;
	struct pscan_thread *slot = g_new0(struct pscan_thread, 1);
	struct csum_worker wk;
	char dir[PATH_MAX], path[PATH_MAX];
	uint64_t bytes, files;
	struct fiemap *fm;
	int64_t ids[1];
	int fd;

	scratch_make(dir, "stopped");
	scratch_file(dir, "big", size, 'x', path);
	fd = open(path, O_RDONLY);
	fsync(fd);
	fm = do_fiemap(fd);
	close(fd);
	hb_init(&fs, &wk, ids, 1, 930900, slot);
	if (fm) {
		_cleanup_(hb_unwatch) struct csum_worker *watched [[maybe_unused]] =
			hb_watch(&wk, false);

		fs.hash.cfg.layout = &fs.layout;	/* off */
		hb_open_stops = true;
		hb_queue(&fs, path, size);
		hb_drain(&fs);
		worker_run(&wk);
	}
	bytes = slot->total_scanned_bytes;
	files = slot->total_scanned_files;
	g_free(slot);
	scratch_remove(dir);
	if (!fm) {
		printf("\n[scan] skipping %s: no FIEMAP on %s\n", __func__,
		       test_scratch_dir());
		return;
	}
	free(fm);

	mu_check(bytes == READ_BUF_LEN);
	mu_check(files == 0);
}

/* The hashes a run computes, as the flags its rows carry. */
MU_TEST(test_scan_hash_kinds_follow_the_parameters) {
	const unsigned int known = FILE_HASH_KINDS_KNOWN,
			   e = known | FILE_EXTENT_HASHES,
			   b = known | FILE_BLOCK_HASHES;

	mu_check(hash_core_kinds(&(struct hash_params){0}) == known);
	mu_check(hash_core_kinds(&(struct hash_params){
				 .extent_hashes = true }) == e);
	mu_check(hash_core_kinds(&(struct hash_params){
				 .block_hashes = true }) == b);
	mu_check(hash_core_kinds(&(struct hash_params){
				 .extent_hashes = true,
				 .block_hashes = true }) == (e | b));
}

/*
 * A checkpoint's row says which hashes the run computed up to it, and only
 * those: the run may have carried on from one that computed more.
 */
MU_TEST(test_a_checkpoint_says_which_hashes_its_run_computed) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	int64_t id = put_unscanned_file(db, "/hb/kinds", 930700, 0);
	_cleanup_(freep) void *state = calloc(1, running_checksum_state_size());
	struct scan_checkpoint cp = { .loff = 4096, .size = 8192, .mtime = 1,
				      .file_state = state };
	struct hash_rows rows = {0};
	struct checkpoint_unit u = { .rows = &rows, .fileid = id, .cp = &cp };
	const unsigned int kinds[] = {
		FILE_HASH_KINDS_KNOWN | FILE_BLOCK_HASHES | FILE_EXTENT_HASHES,
		FILE_HASH_KINDS_KNOWN | FILE_EXTENT_HASHES,
	};

	mu_check(state != NULL);
	for (unsigned int i = 0; i < ARRAY_SIZE(kinds); i++) {
		_cleanup_(file_cleanup) struct file got = {0};

		u.flags = kinds[i];
		mu_assert_int_eq(0, checkpoint_work(db, &u));
		mu_assert_int_eq(0, dbfile_describe_file(db, 930700, 0, &got));
		mu_check(got.flags == kinds[i]);
	}
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from scan_checkpoints") == 1);
}

/*
 * A checkpoint without an extent digest in progress is resumed by a run that
 * hashes extents at an extent's end, but not inside a data extent: its own run
 * hashed none (#281). The row's flags say so too, unless the run was an older
 * binary's.
 */
MU_TEST(test_a_resume_needs_the_extents_before_it) {
	static const struct {
		uint64_t off;
		bool extent_hashes, adopted;
	} cases[] = {
		{ 4096, true, true },
		{ 12288, true, false },
		{ 12288, false, true },
	};
	const struct fm_rec recs[] = {
		{ 0, 1 << 20, 4096, 0 },
		{ 8192, 2 << 20, 8192, FIEMAP_EXTENT_LAST },
	};
	_cleanup_(freep) struct fiemap *map = mkmap(recs, ARRAY_SIZE(recs));
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	struct pscan_thread slot = {0};
	int64_t ids[ARRAY_SIZE(cases)];

	hb_init(&fs, &wk, ids, ARRAY_SIZE(cases), 930800, NULL);
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct scan_resume r = { .off = cases[i].off,
					 .csum = start_running_checksum() };
		struct file_to_scan file = { .path = "/hb/resumed",
					     .fileid = ids[i], .resume = &r };
		struct hash_core hc = { .fiemap = map,
				.p.extent_hashes = cases[i].extent_hashes };

		mu_check(adopt_resume(fs.writer, &hc, &file, &slot) ==
			 cases[i].adopted);
		mu_check(r.csum == NULL);
		mu_check(hc.off == (cases[i].adopted ? cases[i].off : 0));
	}
}

struct resume_rows {
	int64_t id;
	const char *sql;		/* before the rest, or NULL */
	struct dbhandle *db;		/* out: the writer's */
	unsigned int extents, blocks, flags;	/* out: what the file has */
};

static int resume_rows_work(struct dbhandle *wdb, void *arg)
{
	struct resume_rows *r = arg;
	g_autofree char *of = g_strdup_printf("where fileid = %" PRId64, r->id);
	g_autofree char *extents = g_strdup_printf(
		"select count(*) from extents %s", of);
	g_autofree char *blocks = g_strdup_printf(
		"select count(*) from blocks %s", of);
	g_autofree char *flags = g_strdup_printf(
		"select flags from files where id = %" PRId64, r->id);

	r->db = wdb;
	if (r->sql)
		exec(wdb, r->sql);
	r->extents = dbfile_query_u64(wdb->db, extents);
	r->blocks = dbfile_query_u64(wdb->db, blocks);
	r->flags = dbfile_query_u64(wdb->db, flags);
	return 0;
}

/*
 * A run without block hashes takes up a file of one that had them: the block
 * rows go, and the row's claim to them, with what is past the checkpoint. When
 * one of these writes fails nothing has changed and the file is not taken up.
 */
MU_TEST(test_a_resume_drops_what_its_run_does_not_compute_or_is_none) {
	const unsigned int head = FILE_HASH_KINDS_KNOWN | FILE_EXTENT_HASHES,
			   both = head | FILE_BLOCK_HASHES;
	static const struct scanw_ops ops = { .work = resume_rows_work };
	const size_t cap = running_checksum_state_size();
	struct extent_csum extents[2] = {
		{ .loff = 0, .poff = 1 << 20, .len = 4096 },
		{ .loff = 4096, .poff = 2 << 20, .len = 4096 },
	};
	struct block_csum blocks[2] = { { .loff = 0 }, { .loff = 4096 } };
	_cleanup_(freep) void *state = calloc(1, cap);
	struct scan_checkpoint cp = { .loff = 4096, .size = 8192, .mtime = 1,
				      .file_state = state };
	struct running_checksum *csum = start_running_checksum();
	_cleanup_(rb_free) struct filescan fs;
	struct csum_worker wk;
	int64_t id;

	mu_check(state && !running_checksum_save(csum, state, cap));
	finish_running_checksum(csum, NULL);
	hb_init(&fs, &wk, &id, 1, 930900, NULL);
	fs.hash.cfg.hash.extent_hashes = true;
	for (int fails = 1; fails >= 0; fails--) {
		struct resume_rows r = { .id = id, .sql = fails ?
			"create temp trigger stop before delete on blocks "
			"begin select raise(abort, 'stop'); end" :
			"drop trigger stop" };
		struct scan_resume resume = {0};
		struct capture c;
		char *out, *err;
		bool resumed;

		scanw_unit(fs.writer, &ops, &r);
		if (fails &&
		    (dbfile_store_extent_hashes(r.db, id, 2, extents) ||
		     dbfile_store_block_hashes(r.db, id, 2, blocks) ||
		     dbfile_set_file_flags(r.db, id, both) ||
		     dbfile_store_checkpoint(r.db, id, &cp)))
			abort();
		capture_start(&c);
		resumed = scan_hash_resume(&fs.hash, r.db, id, 8192, 1, "/hb/r",
					   &resume);
		capture_stop(&c, &out, &err);
		g_free(out);
		g_free(err);
		r.sql = NULL;
		scanw_unit(fs.writer, &ops, &r);
		mu_check(resumed == !fails);
		mu_check(!resume.csum == !!fails);
		scan_resume_drop(&resume);
		mu_assert_int_eq(fails ? 2 : 1, (int)r.extents);
		mu_assert_int_eq(fails ? 2 : 0, (int)r.blocks);
		mu_check(r.flags == (fails ? both : head));
	}
}
