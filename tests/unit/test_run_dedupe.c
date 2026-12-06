/*
 * The streaming dedupe phase (run_dedupe.c) and the requests it builds
 * (dedupe.c).
 *
 * Compiled as part of tu_run_dedupe.c, which #includes both: the first tests
 * plant counts in `phase` that only real dedupe workers would produce; the rest
 * run the real workers against an in-memory filesystem (below).
 */

#define	RD_MAX_SEQS	8

static unsigned int rd_seqs[RD_MAX_SEQS];
static unsigned int rd_nseqs;

static void rd_on_complete(unsigned int seq_hi)
{
	if (rd_nseqs < RD_MAX_SEQS)
		rd_seqs[rd_nseqs] = seq_hi;
	rd_nseqs++;
}

/*
 * Open a phase as a quiet, one-thread run: quiet keeps pdedupe_begin() from
 * starting a printer when the suite runs on a terminal, and resets the
 * progress counters the report's groups and reclaimed come from.
 */
static void rd_begin_io(int *saved_threads, int *saved_quiet,
			const struct dedupe_io_ops *io)
{
	*saved_threads = options.io_threads;
	*saved_quiet = quiet;
	options.io_threads = 1;
	quiet = 1;
	rd_nseqs = 0;
	pdedupe_begin(0);
	dedupe_phase_begin(rd_on_complete, io);
}

static void rd_begin(int *saved_threads, int *saved_quiet)
{
	rd_begin_io(saved_threads, saved_quiet, &dedupe_io_sys);
}

static struct dedupe_report rd_end(int saved_threads, int saved_quiet)
{
	struct dedupe_report r = dedupe_phase_end();

	options.io_threads = saved_threads;
	quiet = saved_quiet;
	return r;
}

/*
 * The dedupe_dest_* counters were never reset: a second phase in one process
 * reported the first one's failures as its own. Every count the report takes
 * from the phase starts from zero again.
 */
MU_TEST(test_dedupe_phase_begin_resets_the_counts) {
	int threads, q;
	struct dedupe_report r;

	rd_begin(&threads, &q);
	phase.dedupe_dest_changed = 3;
	phase.dedupe_dest_differs = 5;
	phase.dedupe_dest_errors = 7;
	phase.dedupe_dest_already_shared = 11;
	phase.single_groups_skipped = 13;
	r = rd_end(threads, q);
	/* Each field from its own counter: distinct values catch a swap. */
	mu_check(r.dest_changed == 3);
	mu_check(r.dest_differs == 5);
	mu_check(r.dest_errors == 7);
	mu_check(r.dest_already_shared == 11);
	mu_check(r.single_groups_skipped == 13);
	mu_check(r.net_shared_measured == !isatty(STDOUT_FILENO));

	rd_begin(&threads, &q);
	r = rd_end(threads, q);
	mu_check(r.dest_changed == 0);
	mu_check(r.dest_differs == 0);
	mu_check(r.dest_errors == 0);
	mu_check(r.dest_already_shared == 0);
	mu_check(r.single_groups_skipped == 0);
	mu_check(r.groups == 0);
	mu_check(r.reclaimed == 0);
}

/*
 * A group that loaded with one member is counted, not pushed, and its filerec
 * is held until the batch is reaped. Empty and single-only batches still move
 * the watermark, in order.
 */
MU_TEST(test_dedupe_phase_counts_a_lone_member_and_reaps_in_order) {
	int threads, q;
	unsigned char digest[DIGEST_LEN] = { 0x5a };
	struct dedupe_batch *b;
	struct filerec *f;
	struct dedupe_report r;

	rd_begin(&threads, &q);

	b = dedupe_begin_batch(4);
	f = filerec_new("/rd/lone", 4242, 8192);
	mu_check(f != NULL);
	mu_check(insert_one_result(dedupe_batch_files(b), digest, f, 0, 8192,
				   0) == 0);
	dedupe_push(b, true);
	dedupe_push(b, false);
	mu_check(f->refs == 1);		/* the batch's ref */
	dedupe_seal_batch(b);		/* nothing in flight: reaped at once */
	mu_check(filerec_find(4242) == NULL);	/* ref dropped, filerec freed */

	b = dedupe_begin_batch(9);
	dedupe_seal_batch(b);

	r = rd_end(threads, q);
	mu_check(r.single_groups_skipped == 1);
	mu_check(r.groups == 0);
	mu_check(rd_nseqs == 2);
	mu_check(rd_seqs[0] == 4);
	mu_check(rd_seqs[1] == 9);
}

/*
 * A batch cut short by a signal freezes the watermark for the rest of the
 * phase - and only that phase: the next one moves it again.
 */
MU_TEST(test_dedupe_phase_begin_unfreezes_the_watermark) {
	int threads, q;
	struct dedupe_batch *b;

	rd_begin(&threads, &q);
	b = dedupe_begin_batch(3);
	b->cut_short = true;	/* as a worker skipping a group on SIGINT */
	dedupe_seal_batch(b);
	b = dedupe_begin_batch(5);
	dedupe_seal_batch(b);
	rd_end(threads, q);
	mu_check(rd_nseqs == 0);

	rd_begin(&threads, &q);
	b = dedupe_begin_batch(7);
	dedupe_seal_batch(b);
	rd_end(threads, q);
	mu_check(rd_nseqs == 1);
	mu_check(rd_seqs[0] == 7);
}

/*
 * ---------------------------------------------------------------------------
 * An in-memory filesystem behind struct dedupe_io_ops (dedupe_io.h).
 *
 * The workers' paths that matter - a group split into ioctl rounds, a target
 * that will not re-open between them (#317), a destination failing in a later
 * round (#280), the already-shared cull (#186, #191) - used to be reachable
 * only from the integration suite, on a reflink filesystem, and some (a target
 * turning unopenable between two rounds of one group) not even there.
 *
 * A file is a size, one content token and one physical address per 4 KiB
 * block. That is all the dedupe path can observe:
 *
 *   - open/close by path, with a failure planted from the Nth attempt on;
 *     a file marked gone answers ENOENT. Descriptors start at FK_FD_BASE,
 *     above any real one, so a call that escaped the table gets EBADF.
 *   - FS_IOC_FIEMAP: maximal runs of physically contiguous blocks, whole
 *     extents (not clipped to the range), FIEMAP_EXTENT_LAST on the file's
 *     last; with no slots it only counts. No SHARED flag: nothing the tests
 *     run reads it (they turn report_net_shared off).
 *   - FIDEDUPERANGE as vfs_dedupe_file_range(): -ENOMEM over a page of
 *     destinations, EINVAL for the whole call when the source range passes
 *     EOF; per destination -EINVAL for an unaligned offset or a range past its
 *     EOF, a length cut to whole blocks unless both ranges end at EOF, then
 *     DIFFERS or SAME by comparing tokens, and SAME points the destination's
 *     blocks at the source's storage. Planted failures: one destination from
 *     the Nth call on, the whole call at the Nth, a NODATASUM mismatch
 *     (-EINVAL whatever is asked).
 *   - fstat (st_size), fstatfs (4 KiB), pread (a count, no bytes: only the
 *     prefetch reads, and it discards them).
 *
 * Every FIDEDUPERANGE is logged (source, offset, length, destinations), so a
 * test asserts the exact requests. The workers run on the phase's pool, one
 * thread; the fake takes its lock, and the test reads it after the phase
 * joined (fk_end() takes the lock once, for ThreadSanitizer).
 * ---------------------------------------------------------------------------
 */
#define	FK_BS		4096ULL
#define	FK_FD_BASE	(1 << 22)
#define	FK_MAX_FILES	256
#define	FK_MAX_CALLS	16
#define	FK_MAX_DESTS	128
#define	FK_MIB		(1024ULL * 1024)

struct fk_file {
	char		path[16];
	uint64_t	size;
	uint64_t	nblocks;
	uint64_t	*tok;		/* content of each block */
	uint64_t	*phys;		/* storage of each block */
	bool		gone;		/* open() answers ENOENT */
	bool		open;
	unsigned int	attempts;	/* open() calls, failed ones included */
	unsigned int	opened;
	unsigned int	closed;
	unsigned int	open_fail_from;	/* this attempt on fails; 0 never */
	int		open_errno;
	unsigned int	fail_call;	/* as a destination, from this call on */
	int		fail_errno;
	bool		nodatasum;	/* -EINVAL whatever is asked */
};

struct fk_call {
	int		src;
	uint64_t	src_off;
	uint64_t	len;
	unsigned int	ndest;
	int		dest[FK_MAX_DESTS];
	uint64_t	dest_off[FK_MAX_DESTS];
};

static struct {
	GMutex		lock;
	unsigned int	nfiles;
	struct fk_file	files[FK_MAX_FILES];
	unsigned int	ncalls;		/* FIDEDUPERANGE, failed ones included */
	struct fk_call	calls[FK_MAX_CALLS];
	unsigned int	fail_call;	/* the whole call fails; 0 never */
	int		fail_errno;
	unsigned int	stray;		/* calls on a descriptor not open */
	uint64_t	next_phys;
	uint64_t	bs;		/* the block size it reports and
					 * aligns to; a multiple of FK_BS */
} fk;

static void fk_reset(void)
{
	for (unsigned int i = 0; i < fk.nfiles; i++) {
		free(fk.files[i].tok);
		free(fk.files[i].phys);
	}
	memset(fk.files, 0, sizeof(fk.files));
	memset(fk.calls, 0, sizeof(fk.calls));
	fk.nfiles = fk.ncalls = fk.fail_call = fk.stray = 0;
	fk.fail_errno = 0;
	fk.next_phys = 1ULL << 30;
	fk.bs = FK_BS;
}

/* A new file of `size` bytes; files with the same `content` are identical. */
static int fk_add(uint64_t size, uint64_t content)
{
	int i = fk.nfiles++;
	struct fk_file *f = &fk.files[i];

	if (i >= FK_MAX_FILES)
		abort();	/* the fixture, not a finding */
	snprintf(f->path, sizeof(f->path), "/fk/%d", i);
	f->size = size;
	f->nblocks = (size + FK_BS - 1) / FK_BS;
	f->tok = calloc(f->nblocks, sizeof(*f->tok));
	f->phys = calloc(f->nblocks, sizeof(*f->phys));
	if (!f->tok || !f->phys)
		abort();
	for (uint64_t b = 0; b < f->nblocks; b++) {
		f->tok[b] = content * 1000003 + b + 1;
		f->phys[b] = fk.next_phys;
		fk.next_phys += FK_BS;
	}
	/* A gap, so two files' storage never reads as one extent. */
	fk.next_phys += FK_BS;
	return i;
}

/* `dst` shares all of `src`'s storage (and so its content), like a reflink. */
static void fk_reflink(int dst, int src)
{
	struct fk_file *d = &fk.files[dst], *s = &fk.files[src];

	for (uint64_t b = 0; b < d->nblocks && b < s->nblocks; b++) {
		d->tok[b] = s->tok[b];
		d->phys[b] = s->phys[b];
	}
}

/* Do two files' first `len` bytes sit on the same storage? */
static bool fk_same_storage(int a, int b, uint64_t len)
{
	for (uint64_t k = 0; k < (len + FK_BS - 1) / FK_BS; k++)
		if (fk.files[a].phys[k] != fk.files[b].phys[k])
			return false;
	return true;
}

/* The open file behind `fd`, or NULL with errno EBADF. Lock held. */
static struct fk_file *fk_fd(int fd)
{
	if (fd >= FK_FD_BASE && fd < FK_FD_BASE + (int)fk.nfiles &&
	    fk.files[fd - FK_FD_BASE].open)
		return &fk.files[fd - FK_FD_BASE];
	fk.stray++;
	errno = EBADF;
	return NULL;
}

static int fk_open(const char *path, int flags [[maybe_unused]])
{
	int ret = -1, err = ENOENT;

	g_mutex_lock(&fk.lock);
	for (unsigned int i = 0; i < fk.nfiles; i++) {
		struct fk_file *f = &fk.files[i];

		if (strcmp(f->path, path) || f->gone)
			continue;
		f->attempts++;
		if (f->open_fail_from && f->attempts >= f->open_fail_from) {
			err = f->open_errno;
			break;
		}
		if (f->open)
			fk.stray++;	/* filerec_open() opens only at refs 0 */
		f->open = true;
		f->opened++;
		ret = FK_FD_BASE + (int)i;
		break;
	}
	g_mutex_unlock(&fk.lock);
	if (ret < 0)
		errno = err;
	return ret;
}

static int fk_close(int fd)
{
	struct fk_file *f;

	g_mutex_lock(&fk.lock);
	f = fk_fd(fd);
	if (f) {
		f->open = false;
		f->closed++;
	}
	g_mutex_unlock(&fk.lock);
	return f ? 0 : -1;
}

static int fk_fstat(int fd, struct stat *st)
{
	struct fk_file *f;

	g_mutex_lock(&fk.lock);
	f = fk_fd(fd);
	if (f) {
		memset(st, 0, sizeof(*st));
		st->st_mode = S_IFREG | 0644;
		st->st_size = (off_t)f->size;
		st->st_blksize = (blksize_t)fk.bs;
	}
	g_mutex_unlock(&fk.lock);
	return f ? 0 : -1;
}

static int fk_fstatfs(int fd, struct statfs *sf)
{
	struct fk_file *f;

	g_mutex_lock(&fk.lock);
	f = fk_fd(fd);
	if (f) {
		memset(sf, 0, sizeof(*sf));
		sf->f_bsize = (long)fk.bs;
	}
	g_mutex_unlock(&fk.lock);
	return f ? 0 : -1;
}

static ssize_t fk_pread(int fd, void *buf [[maybe_unused]], size_t count,
			off_t off)
{
	struct fk_file *f;
	ssize_t ret = -1;

	g_mutex_lock(&fk.lock);
	f = fk_fd(fd);
	if (f)
		ret = (uint64_t)off >= f->size ? 0 :
		      (ssize_t)MIN((uint64_t)count, f->size - (uint64_t)off);
	g_mutex_unlock(&fk.lock);
	return ret;
}

static void fk_fiemap(const struct fk_file *f, struct fiemap *fm)
{
	uint64_t start = fm->fm_start;
	uint64_t end = fm->fm_length > UINT64_MAX - start ? UINT64_MAX :
		       start + fm->fm_length;
	unsigned int n = 0;
	uint64_t b = 0;

	while (b < f->nblocks) {
		uint64_t b0 = b, lo, hi;

		while (b + 1 < f->nblocks && f->phys[b + 1] == f->phys[b] + FK_BS)
			b++;
		b++;
		lo = b0 * FK_BS;
		hi = b * FK_BS;
		if (hi <= start || lo >= end)
			continue;
		if (fm->fm_extent_count) {
			struct fiemap_extent *e;

			if (n == fm->fm_extent_count)
				break;	/* the kernel stops when the slots do */
			e = &fm->fm_extents[n];
			memset(e, 0, sizeof(*e));
			e->fe_logical = lo;
			e->fe_physical = f->phys[b0];
			e->fe_length = hi - lo;
			if (b == f->nblocks)
				e->fe_flags = FIEMAP_EXTENT_LAST;
		}
		n++;
	}
	fm->fm_mapped_extents = n;
}

/*
 * One destination of a FIDEDUPERANGE, as vfs_dedupe_file_range() and
 * generic_remap_checks() treat it: offsets in whole blocks, both ranges
 * inside EOF, and the length shortened to whole blocks unless both ranges
 * end at EOF. The kernel compares and shares only the shortened length but
 * reports the length asked for in bytes_deduped.
 */
static void fk_dedupe_one(const struct fk_file *s, uint64_t soff, uint64_t len,
			  struct file_dedupe_range_info *info)
{
	struct fk_file *d = fk_fd((int)info->dest_fd);
	const uint64_t asked = len;
	uint64_t nb;

	info->bytes_deduped = 0;
	if (!d) {
		info->status = -EBADF;
		return;
	}
	if (d->fail_call && fk.ncalls >= d->fail_call) {
		info->status = -d->fail_errno;
		return;
	}
	if (d->nodatasum || soff % fk.bs || info->dest_offset % fk.bs ||
	    info->dest_offset + len > d->size) {
		info->status = -EINVAL;
		return;
	}
	if (len % fk.bs && (soff + len != s->size ||
			    info->dest_offset + len != d->size))
		len -= len % fk.bs;

	nb = (len + FK_BS - 1) / FK_BS;
	for (uint64_t k = 0; k < nb; k++) {
		if (s->tok[soff / FK_BS + k] !=
		    d->tok[info->dest_offset / FK_BS + k]) {
			info->status = FILE_DEDUPE_RANGE_DIFFERS;
			return;
		}
	}
	for (uint64_t k = 0; k < nb; k++)
		d->phys[info->dest_offset / FK_BS + k] = s->phys[soff / FK_BS + k];
	info->status = FILE_DEDUPE_RANGE_SAME;
	info->bytes_deduped = asked;
}

static int fk_dedupe(const struct fk_file *s, struct file_dedupe_range *same)
{
	struct fk_call *c = &fk.calls[fk.ncalls < FK_MAX_CALLS ?
				      fk.ncalls : FK_MAX_CALLS - 1];

	fk.ncalls++;
	c->src = (int)(s - fk.files);
	c->src_off = same->src_offset;
	c->len = same->src_length;
	c->ndest = same->dest_count;
	for (unsigned int i = 0; i < same->dest_count && i < FK_MAX_DESTS; i++) {
		c->dest[i] = (int)same->info[i].dest_fd - FK_FD_BASE;
		c->dest_off[i] = same->info[i].dest_offset;
	}

	/* ioctl_file_dedupe_range(): the arguments must fit one page. */
	if (offsetof(struct file_dedupe_range, info) +
	    same->dest_count * sizeof(same->info[0]) > 4096) {
		errno = ENOMEM;
		return -1;
	}
	if (fk.fail_call && fk.ncalls == fk.fail_call) {
		errno = fk.fail_errno;
		return -1;
	}
	if (same->src_offset + same->src_length > s->size) {
		errno = EINVAL;
		return -1;
	}
	for (unsigned int i = 0; i < same->dest_count; i++)
		fk_dedupe_one(s, same->src_offset, same->src_length,
			      &same->info[i]);
	return 0;
}

static int fk_ioctl(int fd, unsigned long request, void *arg)
{
	struct fk_file *f;
	int ret = -1;

	g_mutex_lock(&fk.lock);
	f = fk_fd(fd);
	if (!f)
		;
	else if (request == FS_IOC_FIEMAP) {
		fk_fiemap(f, arg);
		ret = 0;
	} else if (request == FIDEDUPERANGE) {
		ret = fk_dedupe(f, arg);
	} else {
		errno = ENOTTY;
	}
	g_mutex_unlock(&fk.lock);
	return ret;
}

static const struct dedupe_io_ops fk_io = {
	.longpath_open	= fk_open,
	.close		= fk_close,
	.fstat		= fk_fstat,
	.fstatfs	= fk_fstatfs,
	.ioctl		= fk_ioctl,
	.pread		= fk_pread,
};

/* What the workers print, so a test can read a message and stays quiet. */
static GMutex rd_log_lock;
static char rd_log[4096];
static size_t rd_log_len;

static void rd_log_sink(FILE *stream [[maybe_unused]], const char *fmt,
			va_list args)
{
	int n;

	g_mutex_lock(&rd_log_lock);
	n = vsnprintf(rd_log + rd_log_len, sizeof(rd_log) - rd_log_len, fmt,
		      args);
	if (n > 0)
		rd_log_len = MIN(rd_log_len + (size_t)n, sizeof(rd_log) - 1);
	g_mutex_unlock(&rd_log_lock);
}

struct fk_run {
	int		threads;
	int		quiet;
	struct dbhandle	*db;
};

/*
 * Open a phase on the fake. The workers write the hashfile (poff rescan,
 * extent rows of whole-file members, a vanished file), so the phase gets an
 * in-memory one; none of the fake's files has a row in it.
 */
static void fk_begin(struct fk_run *run)
{
	run->db = memdb();
	dbfile_set_gdb(run->db);
	rd_log_len = 0;
	rd_log[0] = '\0';
	log_set_sink(rd_log_sink);
	rd_begin_io(&run->threads, &run->quiet, &fk_io);
	/* The net-change figure reads FIEMAP_EXTENT_SHARED, which the fake
	 * does not model; isatty() would make it depend on the terminal. */
	phase.report_net_shared = false;
}

static struct dedupe_report fk_end(struct fk_run *run)
{
	struct dedupe_report r = rd_end(run->threads, run->quiet);

	log_set_sink(NULL);
	dbfile_set_gdb(NULL);
	dbfile_close_handle(run->db);
	/* Pairs with the workers' last unlock: their writes are visible. */
	g_mutex_lock(&fk.lock);
	g_mutex_unlock(&fk.lock);
	g_mutex_lock(&rd_log_lock);
	g_mutex_unlock(&rd_log_lock);
	return r;
}

/*
 * Load fake files idx[0..n) into batch `b` as one group, idx[0] first (the
 * target): whole-file with poff 0 as GET_DUPLICATE_FILES loads them, or an
 * extent at offset 0 with each member's first physical address, as the scan
 * stored it. `tag` keeps groups of one length apart.
 */
static void fk_group(struct dedupe_batch *b, bool whole_file,
		     unsigned char tag, const int *idx, unsigned int n,
		     uint64_t len)
{
	unsigned char digest[DIGEST_LEN] = { tag };
	struct results_tree *res = whole_file ? dedupe_batch_files(b)
					      : dedupe_batch_extents(b);

	for (unsigned int i = 0; i < n; i++) {
		struct fk_file *f = &fk.files[idx[i]];
		struct filerec *rec = filerec_new(f->path, 70000 + idx[i],
						  f->size);

		if (!rec || insert_one_result(res, digest, rec, 0, len,
					      whole_file ? 0 : f->phys[0]))
			abort();
	}
}

/* Push both trees of `b` and seal it, as stream_duplicates() does. */
static void fk_push_seal(struct dedupe_batch *b)
{
	dedupe_push(b, true);
	dedupe_push(b, false);
	dedupe_seal_batch(b);
}

/* One batch holding one group of files idx[0..n), run to the end. */
static struct dedupe_report fk_dedupe_group(bool whole_file, const int *idx,
					    unsigned int n, uint64_t len)
{
	struct fk_run run;
	struct dedupe_batch *b;

	fk_begin(&run);
	b = dedupe_begin_batch(1);
	fk_group(b, whole_file, 1, idx, n, len);
	fk_push_seal(b);
	return fk_end(&run);
}

/* Every descriptor opened was closed, and nothing used one it did not hold. */
static bool fk_all_closed(void)
{
	for (unsigned int i = 0; i < fk.nfiles; i++)
		if (fk.files[i].open ||
		    fk.files[i].opened != fk.files[i].closed)
			return false;
	return fk.stray == 0;
}

/* Call `k` (0-based) asked for `len` bytes at `off` of `src`, from each of
 * dest[0..n), each at `off` too. */
static bool fk_call_is(unsigned int k, int src, uint64_t off, uint64_t len,
		       const int *dest, unsigned int n)
{
	const struct fk_call *c = &fk.calls[k];

	if (k >= fk.ncalls || c->src != src || c->src_off != off ||
	    c->len != len || c->ndest != n)
		return false;
	for (unsigned int i = 0; i < n; i++)
		if (c->dest[i] != dest[i] || c->dest_off[i] != off)
			return false;
	return true;
}

/* `n` identical files of `size` bytes, indices 0..n-1. */
static void fk_copies(int *idx, unsigned int n, uint64_t size)
{
	fk_reset();
	for (unsigned int i = 0; i < n; i++)
		idx[i] = fk_add(size, 1);
}

#define	FK_PER_CALL	(MAX_DEDUPES_PER_IOCTL - 1)	/* destinations */

/*
 * A group larger than one FIDEDUPERANGE takes is split by destinations: the
 * target and 119 members per call (the kernel takes a page of arguments, and
 * MAX_DEDUPES_PER_IOCTL counts the target), the target re-opened for each.
 */
MU_TEST(test_dedupe_io_splits_a_large_group_by_destinations) {
	enum { N = 2 * FK_PER_CALL + 3 };
	int idx[N];
	struct dedupe_report r;

	fk_copies(idx, N, 2 * FK_BS);
	r = fk_dedupe_group(true, idx, N, 2 * FK_BS);

	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(0, 0, 0, 2 * FK_BS, idx + 1, FK_PER_CALL));
	mu_check(fk_call_is(1, 0, 0, 2 * FK_BS, idx + 1 + FK_PER_CALL,
			    FK_PER_CALL));
	mu_check(fk_call_is(2, 0, 0, 2 * FK_BS, idx + 1 + 2 * FK_PER_CALL, 2));
	mu_check(r.groups == 1);
	mu_check(r.reclaimed == (N - 1) * 2 * FK_BS);
	mu_check(r.dest_errors == 0);
	for (int i = 1; i < N; i++)
		mu_check(fk_same_storage(i, 0, 2 * FK_BS));
	mu_assert_int_eq(3, fk.files[0].opened);	/* once per call */
	mu_check(fk_all_closed());
}

/*
 * A long request is split by length: 32 MiB per call (DEDUPE_ROUND_LEN),
 * each round starting where the last one ended, the unaligned tail asked whole
 * because both files end there - and shared.
 */
MU_TEST(test_dedupe_io_splits_a_long_extent_into_32m_rounds) {
	const uint64_t round = 32 * FK_MIB, len = 2 * round + 5000;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	r = fk_dedupe_group(true, idx, 3, len);

	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(0, 0, 0, round, idx + 1, 2));
	mu_check(fk_call_is(1, 0, round, round, idx + 1, 2));
	mu_check(fk_call_is(2, 0, 2 * round, 5000, idx + 1, 2));
	mu_check(fk_same_storage(1, 0, len));
	mu_check(fk_same_storage(2, 0, len));
	/* Space freed counts whole blocks; the tail's 904 bytes are not
	 * claimed (dedupe_shareable_len). */
	mu_check(r.reclaimed == 2 * (2 * round + FK_BS));
	mu_check(r.dest_errors == 0);
	mu_check(fk_all_closed());
}

/*
 * #218 (upstream #392): a group one member over a call, whose last member
 * cannot be opened. The second round begins with that member, has no request
 * yet, and so left the loop with the re-opened target still open; the
 * assertion that the open list is empty aborted the whole run.
 */
MU_TEST(test_dedupe_io_closes_the_target_when_the_last_member_is_skipped) {
	enum { N = FK_PER_CALL + 2 };
	int idx[N];
	struct dedupe_report r;

	fk_copies(idx, N, 2 * FK_BS);
	fk.files[N - 1].open_fail_from = 1;
	fk.files[N - 1].open_errno = EACCES;
	r = fk_dedupe_group(true, idx, N, 2 * FK_BS);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, 0, 0, 2 * FK_BS, idx + 1, FK_PER_CALL));
	mu_check(r.dest_errors == 1);
	mu_check(r.reclaimed == FK_PER_CALL * 2 * FK_BS);
	mu_assert_int_eq(2, fk.files[0].opened);
	mu_check(fk_all_closed());
}

/*
 * #317: the target cannot be re-opened for the second call. The members not
 * reached are failures the summary counts, and the message names the target -
 * it named the member just deduped, and the rest went uncounted.
 */
MU_TEST(test_dedupe_io_counts_members_a_target_reopen_failure_drops) {
	enum { N = FK_PER_CALL + 3 };
	int idx[N];
	struct dedupe_report r;

	fk_copies(idx, N, 2 * FK_BS);
	fk.files[0].open_fail_from = 2;
	fk.files[0].open_errno = EIO;
	r = fk_dedupe_group(true, idx, N, 2 * FK_BS);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, 0, 0, 2 * FK_BS, idx + 1, FK_PER_CALL));
	mu_check(r.dest_errors == 2);
	mu_check(r.reclaimed == FK_PER_CALL * 2 * FK_BS);
	mu_check(strstr(rd_log, "/fk/0: Could not re-open as target") != NULL);
	mu_check(strstr(rd_log, "2 remaining duplicates") != NULL);
	mu_check(!fk_same_storage(N - 1, 0, 2 * FK_BS));
	mu_check(fk_all_closed());
}

/*
 * #317: a member that cannot be opened for any reason but ENOENT is a failure
 * the summary names; a vanished one is not (its hashfile row is dropped).
 */
MU_TEST(test_dedupe_io_counts_a_member_that_cannot_be_opened) {
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 4, 2 * FK_BS);
	fk.files[1].open_fail_from = 1;
	fk.files[1].open_errno = EACCES;
	fk.files[2].gone = true;
	r = fk_dedupe_group(true, idx, 4, 2 * FK_BS);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, 0, 0, 2 * FK_BS, idx + 3, 1));
	mu_check(r.dest_errors == 1);
	mu_check(r.reclaimed == 2 * FK_BS);
	mu_check(fk_all_closed());
}

/*
 * #280: a destination that fails in a later 32 MiB round keeps the credit of
 * the rounds before it (they are separate calls, and what one shared stays
 * shared), is counted as failed, and is not asked again.
 */
MU_TEST(test_dedupe_io_keeps_earlier_rounds_of_a_destination_failing_later) {
	const uint64_t round = 32 * FK_MIB, len = 2 * round + 5000;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	fk.files[2].fail_call = 2;
	fk.files[2].fail_errno = EIO;
	r = fk_dedupe_group(true, idx, 3, len);

	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(0, 0, 0, round, idx + 1, 2));
	mu_check(fk_call_is(1, 0, round, round, idx + 1, 2));
	mu_check(fk_call_is(2, 0, 2 * round, 5000, idx + 1, 1));
	mu_check(r.dest_errors == 1);
	/* All of file 1's whole blocks, and file 2's first round. */
	mu_check(r.reclaimed == (2 * round + FK_BS) + round);
	mu_check(fk_same_storage(2, 0, round));
	mu_check(!fk_same_storage(2, 0, 2 * round));
	mu_check(fk_all_closed());
}

/*
 * #280: the ioctl itself fails in the second round. No destination got a
 * status, so every one is failed with the call's errno - and still credited
 * what the first round shared.
 */
MU_TEST(test_dedupe_io_reports_earlier_rounds_when_the_ioctl_fails) {
	const uint64_t round = 32 * FK_MIB, len = 2 * round + 5000;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	fk.fail_call = 2;
	fk.fail_errno = EIO;
	r = fk_dedupe_group(true, idx, 3, len);

	mu_assert_int_eq(2, fk.ncalls);
	mu_check(r.dest_errors == 2);
	mu_check(r.reclaimed == 2 * round);
	mu_check(strstr(rd_log, "FAILURE: Dedupe ioctl returns 5") != NULL);
	mu_check(fk_all_closed());
}

/*
 * #280: after an EINVAL on its first destination a request is retried in
 * whole blocks (older kernels refuse an unaligned length instead of
 * shortening it) - that request only. A process-wide flag made one NODATASUM
 * mismatch trim every later request, and so leave every later file's tail
 * block unshared for good.
 */
MU_TEST(test_dedupe_io_aligns_only_the_request_that_got_einval) {
	const uint64_t len = 2 * FK_BS + 1808;	/* 10000 */
	int a[2], b[2];
	struct dedupe_report r;

	fk_reset();
	a[0] = fk_add(len, 1);
	a[1] = fk_add(len, 1);
	b[0] = fk_add(len, 2);
	b[1] = fk_add(len, 2);
	fk.files[a[1]].nodatasum = true;

	r = fk_dedupe_group(true, a, 2, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, a[0], 0, len, a + 1, 1));
	mu_check(fk_call_is(1, a[0], 0, 2 * FK_BS, a + 1, 1));
	mu_check(r.dest_errors == 1);
	mu_check(r.reclaimed == 0);

	r = fk_dedupe_group(true, b, 2, len);
	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(2, b[0], 0, len, b + 1, 1));
	mu_check(fk_same_storage(b[1], b[0], len));	/* the tail block too */
	mu_check(r.dest_errors == 0);
	mu_check(r.reclaimed == 2 * FK_BS);
	mu_check(fk_all_closed());
}

/* #280: an EINVAL on a request that already is whole blocks is about
 * something else; asking again would only get it again. */
MU_TEST(test_dedupe_io_does_not_retry_einval_on_whole_blocks) {
	int idx[2];
	struct dedupe_report r;

	fk_copies(idx, 2, 2 * FK_BS);
	fk.files[1].nodatasum = true;
	r = fk_dedupe_group(true, idx, 2, 2 * FK_BS);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.dest_errors == 1);
	mu_check(fk_all_closed());
}

/*
 * An unaligned length that does not end at EOF: the kernel shortens it to
 * whole blocks, shares those, and reports the length asked for. So one call
 * finishes the request; the partial block stays unshared and unclaimed.
 */
MU_TEST(test_dedupe_io_takes_a_shortened_request_as_done) {
	const uint64_t len = 2 * FK_BS + 1808;	/* 10000 */
	int idx[2];
	struct dedupe_report r;

	fk_copies(idx, 2, 3 * FK_BS + 1000);
	r = fk_dedupe_group(false, idx, 2, len);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 1));
	mu_check(fk_same_storage(idx[1], idx[0], 2 * FK_BS));
	mu_check(fk.files[idx[1]].phys[2] != fk.files[idx[0]].phys[2]);
	mu_check(r.dest_errors == 0);
	mu_check(r.reclaimed == 2 * FK_BS);
	mu_check(fk_all_closed());
}

/*
 * The block size is each filesystem's own: the real one is cached once per
 * process, a fake's is asked every time. A cache shared with the 4 KiB phase
 * before would size the 16 KiB one's retry and claim in 4 KiB blocks.
 */
MU_TEST(test_dedupe_io_asks_each_fake_for_its_block_size) {
	const uint64_t bs = 4 * FK_BS, len = 2 * bs + 7232;	/* 40000 */
	int a[2], b[2];
	struct dedupe_report r;

	fk_copies(a, 2, 2 * FK_BS);
	r = fk_dedupe_group(true, a, 2, 2 * FK_BS);
	mu_check(r.reclaimed == 2 * FK_BS);

	fk_reset();
	fk.bs = bs;
	a[0] = fk_add(len, 1);
	a[1] = fk_add(len, 1);
	b[0] = fk_add(len, 2);
	b[1] = fk_add(len, 2);
	fk.files[a[1]].nodatasum = true;

	r = fk_dedupe_group(true, a, 2, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, a[0], 0, len, a + 1, 1));
	mu_check(fk_call_is(1, a[0], 0, 2 * bs, a + 1, 1));
	mu_check(r.dest_errors == 1);

	r = fk_dedupe_group(true, b, 2, len);
	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(2, b[0], 0, len, b + 1, 1));
	mu_check(fk_same_storage(b[1], b[0], len));
	mu_check(r.reclaimed == 2 * bs);
	mu_check(fk_all_closed());
}

/*
 * Each way a destination is not deduped lands in its own count: already on
 * the target's storage (skipped before the call), a size that changed since
 * the scan (skipped), content the kernel finds different (DIFFERS). Only the
 * good one is freed.
 */
MU_TEST(test_dedupe_io_counts_each_way_a_destination_is_left_alone) {
	const uint64_t len = 4 * FK_BS;
	int t, shared, differs, changed, good;
	struct dedupe_report r;

	fk_reset();
	t = fk_add(len, 1);
	shared = fk_add(len, 1);
	fk_reflink(shared, t);
	differs = fk_add(len, 2);
	changed = fk_add(len + FK_BS, 1);
	good = fk_add(len, 1);
	r = fk_dedupe_group(true, (int[]){ t, shared, differs, changed, good },
			    5, len);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, t, 0, len, (int[]){ differs, good }, 2));
	mu_check(r.dest_already_shared == 1);
	mu_check(r.dest_changed == 1);
	mu_check(r.dest_differs == 1);
	mu_check(r.dest_errors == 0);
	mu_check(r.reclaimed == len);
	mu_check(fk_same_storage(good, t, len));
	mu_check(!fk_same_storage(differs, t, len));
	mu_check(fk_all_closed());
}

/*
 * An extent group whose target sits on one extent and two other members on a
 * second one they share (a reflinked pair). Indices: target, pair, pair.
 */
static void fk_two_classes(int *idx, uint64_t len)
{
	fk_reset();
	idx[0] = fk_add(len, 1);
	idx[1] = fk_add(len, 1);
	idx[2] = fk_add(len, 1);
	fk_reflink(idx[2], idx[1]);
}

/*
 * #186: the cull drops members already on the *target's* storage. Culled
 * pairwise - one survivor per physical extent - the second of the pair was
 * dropped though it is not on the target: only one copy moved per run, the
 * old extent was never freed, and the group never converged. A second run
 * then finds every member on the target and asks nothing.
 */
MU_TEST(test_dedupe_io_culls_against_the_target_not_pairwise) {
	const uint64_t len = 16 * FK_BS;
	int idx[3];
	struct dedupe_report r;

	fk_two_classes(idx, len);
	r = fk_dedupe_group(false, idx, 3, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 2));
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(fk_same_storage(idx[2], idx[0], len));

	r = fk_dedupe_group(false, idx, 3, len);	/* poffs now all equal */
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.reclaimed == 0);
	mu_check(fk_all_closed());
}

/*
 * #191: two destinations already sharing one extent free it once. Each was
 * measured against the target's storage only, so both were credited in full:
 * twice what releasing that extent frees.
 */
MU_TEST(test_dedupe_io_credits_storage_two_destinations_share_once) {
	const uint64_t len = 16 * FK_BS;
	int idx[3];
	struct dedupe_report r;

	fk_two_classes(idx, len);
	r = fk_dedupe_group(false, idx, 3, len);
	mu_check(fk_same_storage(idx[2], idx[0], len));
	mu_check(r.reclaimed == len);
	mu_check(fk_all_closed());
}

/*
 * A pushed group belongs to the worker, which may free it at once (an
 * already-shared group is culled and freed in microseconds). The producer
 * read the group's work after the push, and fed len * (0 - 1) from a freed
 * group into the progress total: a frozen bar and a multi-thousand-year ETA.
 *
 * rd_pool_push() below stands in for that worker: it holds each item and
 * overwrites its group with 0xdb before the producer's next instruction, then
 * the test puts the group back and really pushes it. Whatever the producer
 * credits after the push is read from the poison.
 */
static bool rd_hold_pushes;
static unsigned int rd_nheld;
static struct {
	void			*item;
	struct dupe_extents	*dext;
	struct dupe_extents	saved;
} rd_held[4];
static unsigned int rd_npushed;
static uint64_t rd_pushed[4];

bool rd_pool_push(GThreadPool *pool, void *item)
{
	struct dedupe_work_item *wi = item;

	if (!rd_hold_pushes || rd_nheld == G_N_ELEMENTS(rd_held))
		return pool_push(pool, item);
	rd_held[rd_nheld].item = item;
	rd_held[rd_nheld].dext = wi->dext;
	rd_held[rd_nheld].saved = *wi->dext;
	memset(wi->dext, 0xdb, sizeof(*wi->dext));
	rd_nheld++;
	return true;
}

void rd_add_pushed_work(uint64_t bytes)
{
	if (rd_npushed < G_N_ELEMENTS(rd_pushed))
		rd_pushed[rd_npushed] = bytes;
	rd_npushed++;
	pdedupe_add_pushed_work(bytes);
}

MU_TEST(test_dedupe_push_reads_no_group_after_pushing_it) {
	int big[3], small[2];
	struct fk_run run;
	struct dedupe_batch *b;
	struct dedupe_report r;

	fk_reset();
	for (int i = 0; i < 3; i++)
		big[i] = fk_add(4 * FK_BS, 1);
	for (int i = 0; i < 2; i++)
		small[i] = fk_add(2 * FK_BS, 2);

	fk_begin(&run);
	b = dedupe_begin_batch(1);
	fk_group(b, true, 1, big, 3, 4 * FK_BS);
	fk_group(b, true, 2, small, 2, 2 * FK_BS);
	rd_hold_pushes = true;
	rd_nheld = rd_npushed = 0;
	dedupe_push(b, true);
	rd_hold_pushes = false;

	/* Largest work first: 4 blocks * 2 copies, then 2 blocks * 1. */
	mu_assert_int_eq(2, rd_nheld);
	mu_assert_int_eq(2, rd_npushed);
	mu_check(rd_pushed[0] == 8 * FK_BS);
	mu_check(rd_pushed[1] == 2 * FK_BS);

	/* All back before any is pushed: a worker freeing one group rewrites
	 * its neighbours' tree nodes. */
	for (unsigned int i = 0; i < rd_nheld; i++)
		*rd_held[i].dext = rd_held[i].saved;
	for (unsigned int i = 0; i < rd_nheld; i++)
		pool_push(phase.dedupe_pool, rd_held[i].item);
	dedupe_push(b, false);
	dedupe_seal_batch(b);
	r = fk_end(&run);

	mu_check(r.groups == 2);
	mu_check(r.reclaimed == 2 * 4 * FK_BS + 2 * FK_BS);
	mu_check(fk_all_closed());
	fk_reset();
}
