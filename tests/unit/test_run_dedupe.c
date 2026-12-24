/*
 * The streaming dedupe phase (run_dedupe.c), its workers and batches
 * (dedupe_queue.c), one group's plan (dedupe_plan.c) and the requests it builds
 * (dedupe.c).
 *
 * Compiled as part of tu_run_dedupe.c, which #includes all four: the first tests
 * plant counts in `phase` that only real dedupe workers would produce; the rest
 * run the real workers against an in-memory filesystem (below).
 */

#define	RD_MAX_SEQS	8

/* The phase every test runs: one at a time, reused across tests. */
static struct dedupe_phase rd_phase;
static unsigned int rd_seqs[RD_MAX_SEQS];
/* Groups of generations up to rd_seqs[i] the sink had not flushed as the
 * watermark moved there. */
static unsigned int rd_unflushed[RD_MAX_SEQS];
static unsigned int rd_nseqs;

static unsigned int rs_unflushed(unsigned int seq_hi);

static void rd_on_complete(void *ctx [[maybe_unused]], unsigned int seq_hi)
{
	if (rd_nseqs < RD_MAX_SEQS) {
		rd_seqs[rd_nseqs] = seq_hi;
		rd_unflushed[rd_nseqs] = rs_unflushed(seq_hi);
	}
	rd_nseqs++;
}

/*
 * The sink the phase reports to (struct dedupe_sink_ops), recording each call
 * instead of writing a hashfile: the members found gone, and each group's
 * rows. A group keeps its first RS_MAX_ROWS rows; `n` is what it was given.
 * The workers call it from the pool, so it takes a lock, and a test reads it
 * after the phase joined.
 */
#define	RS_MAX_GROUPS	8
#define	RS_MAX_ROWS	256
#define	RS_MAX_GONE	8
#define	RS_MAX_FILES	256	/* of the fake filesystem */

struct rs_group {
	bool			whole_file;
	uint64_t		len;
	unsigned int		n;
	struct dedupe_sink_row	rows[RS_MAX_ROWS];
	/* The worker's progress line as the lock was taken and once held. */
	enum pscan_thread_status before, after;
	/* FIEMAP calls the fake had answered when the sink was called. */
	unsigned int		fiemaps;
	/* Its batch's seq_hi, from rs.seq_of its first row's file; and
	 * whether a flush came after it. */
	unsigned int		seq;
	bool			flushed;
};

static struct {
	GMutex		lock;
	unsigned int	ngroups;
	struct rs_group	groups[RS_MAX_GROUPS];
	unsigned int	ngone;
	char		gone[RS_MAX_GONE][16];
	bool		keep_gone;		/* remove_file() keeps the row;
						 * not reset by rs_reset() */
	unsigned int	flushes;
	/* The fake's files handed to retry_files(), how many entries, and how
	 * many groups were committed at the last call. */
	bool		retry[RS_MAX_FILES];
	bool		refused[RS_MAX_FILES];	/* ... as refused */
	unsigned int	retry_calls, retry_entries, retry_groups;
	unsigned char	retry_digest;		/* its first byte */
	bool		accepted[RS_MAX_FILES];	/* rows with `accepted` */
	/* set_has_hole() calls per file: with true, and with false. */
	unsigned int	hole[RS_MAX_FILES], no_hole[RS_MAX_FILES];
	/* The seq_hi of the batch the fake's file i is loaded into, set by
	 * the test (rs_set_seq()); 0 counts the group under every watermark. */
	unsigned int	seq_of[RS_MAX_FILES];
} rs;

static unsigned int fk_fiemaps(void);

/* The fake's file i has this id plus i. */
#define	FK_FILEID	70000

/* Which of the fake's files `fileid` is; -1 for none. */
static int fk_index(int64_t fileid)
{
	return fileid >= FK_FILEID && fileid < FK_FILEID + RS_MAX_FILES ?
	       (int)(fileid - FK_FILEID) : -1;
}

/* Add the fake's file `fileid` to `set`. Lock held. */
static void rs_set_add(bool *set, int64_t fileid)
{
	int f = fk_index(fileid);

	if (f < 0)
		abort();
	set[f] = true;
}

static void rs_reset(void)
{
	g_mutex_lock(&rs.lock);
	rs.ngroups = rs.ngone = rs.flushes = 0;
	memset(rs.groups, 0, sizeof(rs.groups));
	memset(rs.seq_of, 0, sizeof(rs.seq_of));
	memset(rs.gone, 0, sizeof(rs.gone));
	memset(rs.retry, 0, sizeof(rs.retry));
	memset(rs.refused, 0, sizeof(rs.refused));
	memset(rs.accepted, 0, sizeof(rs.accepted));
	memset(rs.hole, 0, sizeof(rs.hole));
	memset(rs.no_hole, 0, sizeof(rs.no_hole));
	rs.retry_digest = 0;
	rs.retry_calls = rs.retry_entries = rs.retry_groups = 0;
	g_mutex_unlock(&rs.lock);
}

static bool rs_remove_file(void *arg [[maybe_unused]], const char *filename)
{
	g_mutex_lock(&rs.lock);
	if (rs.ngone < RS_MAX_GONE)
		snprintf(rs.gone[rs.ngone], sizeof(rs.gone[0]), "%s", filename);
	rs.ngone++;
	g_mutex_unlock(&rs.lock);
	return !rs.keep_gone;
}

/*
 * The phase hands the worker's progress slot as `ctx`; the recorder reads its
 * status as the real sink's lock is taken, and again after g->locked().
 */
static void rs_commit_group(void *arg [[maybe_unused]],
			    const struct dedupe_sink_group *g)
{
	struct pscan_thread *slot = g->ctx;
	int first = g->n ? fk_index(g->rows[0].fileid) : -1;
	struct rs_group *r;

	g_mutex_lock(&rs.lock);
	r = &rs.groups[rs.ngroups < RS_MAX_GROUPS ? rs.ngroups :
		       RS_MAX_GROUPS - 1];
	rs.ngroups++;
	r->whole_file = g->whole_file;
	r->n = g->n;
	for (unsigned int i = 0; i < g->n && i < RS_MAX_ROWS; i++)
		r->rows[i] = g->rows[i];
	for (unsigned int i = 0; i < g->n; i++)
		if (g->rows[i].accepted)
			rs_set_add(rs.accepted, g->rows[i].fileid);
	r->len = g->len;
	r->fiemaps = fk_fiemaps();
	r->flushed = false;
	r->seq = first < 0 ? 0 : rs.seq_of[first];
	r->before = slot->status;
	g->locked(g->ctx);
	r->after = slot->status;
	g_mutex_unlock(&rs.lock);
}

static void rs_retry_files(void *arg [[maybe_unused]],
			   const unsigned char *digest,
			   const struct dedupe_sink_retry *files,
			   unsigned int n)
{
	g_mutex_lock(&rs.lock);
	rs.retry_calls++;
	rs.retry_entries += n;
	rs.retry_groups = rs.ngroups;
	rs.retry_digest = digest[0];
	for (unsigned int i = 0; i < n; i++) {
		rs_set_add(rs.retry, files[i].fileid);
		if (files[i].refused)
			rs_set_add(rs.refused, files[i].fileid);
	}
	g_mutex_unlock(&rs.lock);
}

/* `set` holds exactly the fake's files idx[0..n). */
static bool rs_set_is(const bool *set, const int *idx, unsigned int n)
{
	unsigned int all = 0;

	for (unsigned int i = 0; i < RS_MAX_FILES; i++)
		all += set[i];
	for (unsigned int i = 0; i < n; i++)
		if (!set[idx[i]])
			return false;
	return all == n;
}

/* Exactly the fake's files idx[0..n) are to be tried again next run. */
static bool rs_retries_are(const int *idx, unsigned int n)
{
	return rs_set_is(rs.retry, idx, n);
}

/* And those of them the kernel refused. */
static bool rs_refused_are(const int *idx, unsigned int n)
{
	return rs_set_is(rs.refused, idx, n);
}

static void rs_set_has_hole(void *arg [[maybe_unused]], int64_t fileid,
			    bool has_hole)
{
	int f = fk_index(fileid);

	if (f < 0)
		abort();
	g_mutex_lock(&rs.lock);
	(has_hole ? rs.hole : rs.no_hole)[f]++;
	g_mutex_unlock(&rs.lock);
}

static void rs_flush(void *arg [[maybe_unused]])
{
	g_mutex_lock(&rs.lock);
	rs.flushes++;
	for (unsigned int k = 0; k < rs.ngroups && k < RS_MAX_GROUPS; k++)
		rs.groups[k].flushed = true;
	g_mutex_unlock(&rs.lock);
}

/*
 * Groups of generations up to seq_hi committed since the last flush. A later
 * batch's group may commit between a reap's flush and its watermark: it is
 * not the watermark's to cover.
 */
static unsigned int rs_unflushed(unsigned int seq_hi)
{
	unsigned int n = 0;

	g_mutex_lock(&rs.lock);
	for (unsigned int k = 0; k < rs.ngroups && k < RS_MAX_GROUPS; k++)
		if (!rs.groups[k].flushed && rs.groups[k].seq <= seq_hi)
			n++;
	g_mutex_unlock(&rs.lock);
	return n;
}

/* The fake's files idx[0..n) load into the batch whose seq_hi is `seq`. */
static void rs_set_seq(const int *idx, unsigned int n, unsigned int seq)
{
	g_mutex_lock(&rs.lock);
	for (unsigned int i = 0; i < n; i++)
		rs.seq_of[idx[i]] = seq;
	g_mutex_unlock(&rs.lock);
}

static const struct dedupe_sink_ops rs_sink = {
	.remove_file	= rs_remove_file,
	.commit_group	= rs_commit_group,
	.retry_files	= rs_retry_files,
	.set_has_hole	= rs_set_has_hole,
	.flush		= rs_flush,
};

/* Group `k` has row `i` for the fake's file `f` at `loff` and `poff`. */
static bool rs_row_at(unsigned int k, unsigned int i, int f, uint64_t loff,
		      uint64_t poff)
{
	const struct dedupe_sink_row *r = &rs.groups[k].rows[i];

	return k < rs.ngroups && i < rs.groups[k].n &&
	       r->fileid == FK_FILEID + f && r->loff == loff && r->poff == poff;
}

/* The same, for an extent at offset 0, as fk_group() loads them. */
static bool rs_row_is(unsigned int k, unsigned int i, int f, uint64_t poff)
{
	return rs_row_at(k, i, f, 0, poff);
}

/* A phase a test opened, and the quiet its end puts back. */
struct rd_run {
	int		quiet;
	bool		open;
};

/*
 * Open a phase as a quiet, one-thread run: quiet keeps pdedupe_begin() from
 * starting a printer when the suite runs on a terminal, and resets the
 * progress counters the report's groups and reclaimed come from.
 */
static void rd_begin_io(struct rd_run *run, const struct dedupe_io_ops *io)
{
	run->quiet = quiet;
	quiet = 1;
	rd_nseqs = 0;
	rs_reset();
	pdedupe_begin(0, 1);
	dedupe_phase_begin(&rd_phase, rd_on_complete, NULL, io, &rs_sink, 1);
	run->open = true;
}

static void rd_begin(struct rd_run *run)
{
	rd_begin_io(run, &dedupe_io_sys);
}

static struct dedupe_report rd_end(struct rd_run *run)
{
	struct dedupe_report r = dedupe_phase_end(&rd_phase);

	quiet = run->quiet;
	run->open = false;
	return r;
}

static void rd_release_held(void);

/*
 * The cleanup handler every run is declared with, `_cleanup_(rd_run_cleanup)
 * struct rd_run run = {0}`: mu_check() returns from the test, and a phase it
 * left open kept quiet at 1 and fk_begin()'s log sink for every later test
 * (25 test_cli.c failures from one). Ends the phase as a test would: puts back
 * and pushes the groups rd_pool_push() held, so no batch waits on them, and
 * seals the batch still loading, which no drain may meet. Then drops the refs
 * the reaps left, as main.c's teardown does: the phase end aborts on one, and
 * the abort would hide the failed test's name (run_dedupe.txt's "a batch
 * takes refs it never records" read "exit -6, no assertion failed").
 */
static void rd_run_cleanup(struct rd_run *run)
{
	struct filerec *f;

	if (!run->open)
		return;
	rd_release_held();
	if (rd_phase.queue.open_batch)
		dedupe_seal_batch(&rd_phase, rd_phase.queue.open_batch);
	dedupe_drain(&rd_phase);
	list_for_each_entry(f, &filerec_head, rec_list)
		f->refs = 0;
	rd_end(run);
	log_set_sink(NULL);
}

/*
 * The dedupe_dest_* counters were never reset: a second phase in one process
 * reported the first one's failures as its own. Every count the report takes
 * from the phase starts from zero again.
 */
MU_TEST(test_dedupe_phase_begin_resets_the_counts) {
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_report r;

	rd_begin(&run);
	rd_phase.env.tally.dest_deduped = 2;
	rd_phase.env.tally.dest_changed = 3;
	rd_phase.env.tally.dest_differs = 5;
	rd_phase.env.tally.dest_errors = 7;
	rd_phase.env.tally.dest_already_shared = 11;
	rd_phase.single_groups_skipped = 13;
	r = rd_end(&run);
	/* Each field from its own counter: distinct values catch a swap. */
	mu_check(r.dest_deduped == 2);
	mu_check(r.dest_changed == 3);
	mu_check(r.dest_differs == 5);
	mu_check(r.dest_errors == 7);
	mu_check(r.dest_already_shared == 11);
	mu_check(r.single_groups_skipped == 13);
	mu_check(r.net_shared_measured == !isatty(STDOUT_FILENO));

	rd_begin(&run);
	r = rd_end(&run);
	mu_check(r.dest_deduped == 0);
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
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	unsigned char digest[DIGEST_LEN] = { 0x5a };
	struct dedupe_batch *b;
	struct filerec *f;
	struct dedupe_report r;

	rd_begin(&run);

	b = dedupe_begin_batch(&rd_phase, 4);
	f = filerec_new("/rd/lone", 4242, 8192);
	mu_check(f != NULL);
	mu_check(insert_one_result(dedupe_batch_files(b), digest, f, 0, 8192,
				   0) == 0);
	dedupe_push(&rd_phase, b, true);
	dedupe_push(&rd_phase, b, false);
	mu_check(f->refs == 1);		/* the batch's ref */
	dedupe_seal_batch(&rd_phase, b);		/* nothing in flight: reaped at once */
	mu_check(filerec_find(4242) == NULL);	/* ref dropped, filerec freed */

	b = dedupe_begin_batch(&rd_phase, 9);
	dedupe_seal_batch(&rd_phase, b);

	r = rd_end(&run);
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
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *b;

	rd_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 3);
	b->cut_short = true;	/* as a worker skipping a group on SIGINT */
	dedupe_seal_batch(&rd_phase, b);
	b = dedupe_begin_batch(&rd_phase, 5);
	dedupe_seal_batch(&rd_phase, b);
	rd_end(&run);
	mu_check(rd_nseqs == 0);

	rd_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 7);
	dedupe_seal_batch(&rd_phase, b);
	rd_end(&run);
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
 * block, address 0 for a hole (fk_punch()), FK_INLINE for inline data. That is
 * all the dedupe path can observe:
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
 *     (-EINVAL whatever is asked), a destination that gets at most so many
 *     bytes per call. Inline data is not shared: the destination gets a new
 *     block, as on btrfs (kernel 7.3). A pair the kernel keeps apart: -EXDEV across `dev`,
 *     -EINVAL between a `nocow` file and one that is not.
 *   - fstat (st_size, st_ino; a file can shrink at its Nth), fstatfs (4 KiB), pread (a count, no bytes: only the
 *     prefetch reads, and it discards them; each file adds up the bytes it
 *     was asked for, so a test sees what was prefetched).
 *   - A file whose FIEMAP fails (EOPNOTSUPP), as on a filesystem without it.
 *
 * Every FIDEDUPERANGE is logged (source, offset, length, destinations), so a
 * test asserts the exact requests. The workers run on the phase's pool, one
 * thread; the fake takes its lock, and the test reads it after the phase
 * joined (fk_end() takes the lock once, for ThreadSanitizer).
 * ---------------------------------------------------------------------------
 */
#define	FK_BS		4096ULL
#define	FK_INLINE	1ULL
#define	FK_FD_BASE	(1 << 22)
#define	FK_MAX_FILES	256
#define	FK_MAX_CALLS	16
#define	FK_MAX_DESTS	128
#define	FK_MIB		(1024ULL * 1024)

struct fk_file {
	char		path[16];
	uint64_t	size;
	uint64_t	scanned;	/* its size at the scan */
	uint64_t	nblocks;
	uint64_t	*tok;		/* content of each block */
	uint64_t	*phys;		/* storage of each block; 0 a hole */
	uint64_t	ino;		/* what fstat() answers */
	bool		gone;		/* open() answers ENOENT */
	bool		refused;	/* loaded as refused in an earlier run */
	bool		has_hole;	/* loaded as a file with a hole */
	bool		may_keep;	/* loaded as worth keeping hashes of */
	bool		open;
	unsigned int	attempts;	/* open() calls, failed ones included */
	unsigned int	opened;
	unsigned int	closed;
	unsigned int	open_fail_from;	/* this attempt on fails; 0 never */
	int		open_errno;
	unsigned int	fail_call;	/* as a destination, from this call on */
	int		fail_errno;
	bool		nodatasum;	/* -EINVAL whatever is asked */
	uint64_t	call_max;	/* a call shares at most this; 0 all */
	bool		takes_none;	/* as a destination: 0 bytes, no error */
	bool		nocow;		/* -EINVAL against a file that is not */
	int		dev;		/* -EXDEV against another one's */
	bool		fiemap_fails;	/* FS_IOC_FIEMAP: EOPNOTSUPP */
	unsigned int	maps;		/* FS_IOC_FIEMAP calls */
	unsigned int	leave_at;	/* fk_leave() after this one; 0 never */
	bool		busy;		/* other batches end at every one */
	unsigned int	fstats;
	unsigned int	shrink_at;	/* this fstat() on, it has shrunk; */
	uint64_t	shrink_to;	/* 0 never */
	uint64_t	read_bytes;	/* what pread() returned, summed */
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
	unsigned int	fiemaps;	/* FS_IOC_FIEMAP calls, failed included */
	uint64_t	next_phys;
	uint64_t	bs;		/* the block size it reports and
					 * aligns to; a multiple of FK_BS */
} fk;

/* The phase of a test that drives a plan itself (pl_plan()). */
static struct dedupe_env pl_env;

static void fk_reset(void)
{
	range_set_free(&pl_env.freed);
	for (unsigned int i = 0; i < fk.nfiles; i++) {
		free(fk.files[i].tok);
		free(fk.files[i].phys);
	}
	memset(fk.files, 0, sizeof(fk.files));
	memset(fk.calls, 0, sizeof(fk.calls));
	fk.nfiles = fk.ncalls = fk.fail_call = fk.stray = fk.fiemaps = 0;
	fk.fail_errno = 0;
	fk.next_phys = 1ULL << 30;
	fk.bs = FK_BS;
}

/* The inode the scan recorded for file `i`; a test that replaces the file
 * changes fk.files[i].ino. */
static uint64_t fk_scanned_ino(int i)
{
	return 500 + (uint64_t)i;
}

/* A new file of `size` bytes; files with the same `content` are identical. */
static int fk_add(uint64_t size, uint64_t content)
{
	int i = fk.nfiles++;
	struct fk_file *f = &fk.files[i];

	if (i >= FK_MAX_FILES)
		abort();	/* the fixture, not a finding */
	snprintf(f->path, sizeof(f->path), "/fk/%d", i);
	f->size = f->scanned = size;
	f->ino = fk_scanned_ino(i);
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

/* `n` blocks of file `i` from `b` on read as zeros, stored as before. */
static void fk_zero(int i, uint64_t b, uint64_t n)
{
	for (; n--; b++)
		fk.files[i].tok[b] = 0;
}

/* The same, stored nowhere. */
static void fk_punch(int i, uint64_t b, uint64_t n)
{
	fk_zero(i, b, n);
	for (; n--; b++)
		fk.files[i].phys[b] = 0;
}

/* The first block of file `i` is inline. */
static void fk_inline(int i)
{
	fk.files[i].phys[0] = FK_INLINE;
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
		if (f->shrink_at && ++f->fstats >= f->shrink_at)
			f->size = f->shrink_to;
		memset(st, 0, sizeof(*st));
		st->st_mode = S_IFREG | 0644;
		st->st_size = (off_t)f->size;
		st->st_ino = f->ino;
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
	if (f) {
		ret = (uint64_t)off >= f->size ? 0 :
		      (ssize_t)MIN((uint64_t)count, f->size - (uint64_t)off);
		f->read_bytes += (uint64_t)ret;
	}
	g_mutex_unlock(&fk.lock);
	return ret;
}

static void fk_fiemap(const struct fk_file *f, struct fiemap *fm)
{
	uint64_t start = fm->fm_start;
	uint64_t end = fm->fm_length > UINT64_MAX - start ? UINT64_MAX :
		       start + fm->fm_length;
	uint64_t b = 0, last = f->nblocks;	/* the last extent's end */
	unsigned int n = 0;

	while (last && !f->phys[last - 1])
		last--;
	while (b < last) {
		uint64_t b0 = b, lo, hi;

		if (!f->phys[b]) {
			b++;
			continue;
		}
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
			if (e->fe_physical == FK_INLINE) {
				e->fe_physical = 0;
				e->fe_flags = FIEMAP_EXTENT_DATA_INLINE |
					      FIEMAP_EXTENT_NOT_ALIGNED |
					      FIEMAP_EXTENT_ENCODED;
			}
			if (b == last)
				e->fe_flags |= FIEMAP_EXTENT_LAST;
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
	uint64_t asked = len;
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
	if (d->dev != s->dev) {
		info->status = -EXDEV;
		return;
	}
	if (d->nodatasum || d->nocow != s->nocow || soff % fk.bs ||
	    info->dest_offset % fk.bs ||
	    info->dest_offset + len > d->size) {
		info->status = -EINVAL;
		return;
	}
	if (d->takes_none) {
		info->status = FILE_DEDUPE_RANGE_SAME;
		return;
	}
	if (d->call_max && len > d->call_max)
		asked = len = d->call_max;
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
	for (uint64_t k = 0; k < nb; k++) {
		uint64_t phys = s->phys[soff / FK_BS + k];

		if (phys == FK_INLINE) {
			phys = fk.next_phys;
			fk.next_phys += 2 * FK_BS;
		}
		d->phys[info->dest_offset / FK_BS + k] = phys;
	}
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

/*
 * A batch of another thread, all of it at once: `f` moves to storage of its
 * own, and what it was on counts as freed in pl_env. Aborts when that set is
 * locked: no map is made, and nothing compared, under its lock.
 */
static void fk_leave(struct fk_file *f)
{
	if (!g_mutex_trylock(&pl_env.freed_lock))
		abort();
	for (uint64_t b = 0; b < f->nblocks; b++) {
		range_set_add(&pl_env.freed, f->phys[b], f->phys[b] + FK_BS);
		f->phys[b] = fk.next_phys;
		fk.next_phys += FK_BS;
	}
	fk.next_phys += FK_BS;	/* the next file's is not adjacent */
	pl_env.freed_changes++;
	g_mutex_unlock(&pl_env.freed_lock);
}

/* Another thread's batch ends, one that has nothing to do with this one's
 * files. It stops some day, or a loop that waits for that would hang the
 * test. */
static void fk_other_batch(unsigned int maps)
{
	if (maps > 100)
		return;
	if (!g_mutex_trylock(&pl_env.freed_lock))
		abort();
	pl_env.freed_changes++;
	g_mutex_unlock(&pl_env.freed_lock);
}

static int fk_ioctl(int fd, unsigned long request, void *arg)
{
	struct fk_file *f;
	int ret = -1;

	g_mutex_lock(&fk.lock);
	f = fk_fd(fd);
	if (!f)
		;
	else if (request == FS_IOC_FIEMAP && f->fiemap_fails) {
		fk.fiemaps++;
		errno = EOPNOTSUPP;
	} else if (request == FS_IOC_FIEMAP) {
		fk.fiemaps++;
		fk_fiemap(f, arg);
		if (++f->maps == f->leave_at)
			fk_leave(f);
		if (f->busy)
			fk_other_batch(f->maps);
		ret = 0;
	} else if (request == FIDEDUPERANGE) {
		ret = fk_dedupe(f, arg);
	} else {
		errno = ENOTTY;
	}
	g_mutex_unlock(&fk.lock);
	return ret;
}

static unsigned int fk_fiemaps(void)
{
	unsigned int n;

	g_mutex_lock(&fk.lock);
	n = fk.fiemaps;
	g_mutex_unlock(&fk.lock);
	return n;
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

/*
 * Open a phase on the fake. What the workers report for the hashfile (poff
 * rescan, extent rows of whole-file members, a vanished file) goes to the
 * recording sink, rs.
 */
static void fk_begin(struct rd_run *run)
{
	rd_log_len = 0;
	rd_log[0] = '\0';
	log_set_sink(rd_log_sink);
	rd_begin_io(run, &fk_io);
	/* The net-change figure reads FIEMAP_EXTENT_SHARED, which the fake
	 * does not model; isatty() would make it depend on the terminal. */
	rd_phase.env.report_net_shared = false;
}

static struct dedupe_report fk_end(struct rd_run *run)
{
	struct dedupe_report r = rd_end(run);

	log_set_sink(NULL);
	/* Pairs with the workers' last unlock: their writes are visible. */
	g_mutex_lock(&fk.lock);
	g_mutex_unlock(&fk.lock);
	g_mutex_lock(&rs.lock);
	g_mutex_unlock(&rs.lock);
	g_mutex_lock(&rd_log_lock);
	g_mutex_unlock(&rd_log_lock);
	return r;
}

/* The filerec of the fake's file i as the loaders make it, or the one it has. */
static struct filerec *fk_rec(int i)
{
	const struct fk_file *f = &fk.files[i];
	struct filerec *rec = filerec_find(FK_FILEID + i);

	if (!rec)
		rec = filerec_new(f->path, FK_FILEID + i, f->scanned);
	if (!rec)
		abort();
	rec->ino = fk_scanned_ino(i);
	rec->refused = f->refused;
	rec->has_hole = f->has_hole;
	rec->may_keep = f->may_keep;
	return rec;
}

/*
 * Load fake files idx[0..n) into batch `b` as one group, idx[0] first (the
 * target): whole-file with poff 0 and of `len` bytes at the scan, as
 * GET_DUPLICATE_FILES loads them, or an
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

		if (whole_file)
			f->scanned = len;
		if (insert_one_result(res, digest, fk_rec(idx[i]), 0, len,
				      whole_file ? 0 : f->phys[0]))
			abort();
	}
}

/* The same for one extent pair, each at block at[i] of its file. */
static void fk_pair_at(struct dedupe_batch *b, const int *idx,
		       const uint64_t *at, uint64_t len)
{
	unsigned char digest[DIGEST_LEN] = { 1 };

	for (int i = 0; i < 2; i++) {
		struct fk_file *f = &fk.files[idx[i]];
		struct filerec *rec = filerec_new(f->path, 70000 + idx[i],
						  f->scanned);

		if (!rec || insert_one_result(dedupe_batch_extents(b), digest,
					      rec, at[i] * FK_BS, len,
					      f->phys[at[i]]))
			abort();
		rec->ino = fk_scanned_ino(idx[i]);
	}
}

/* Push both trees of `b` and seal it, as stream_duplicates() does. */
static void fk_push_seal(struct dedupe_batch *b)
{
	dedupe_push(&rd_phase, b, true);
	dedupe_push(&rd_phase, b, false);
	dedupe_seal_batch(&rd_phase, b);
}

/* One batch holding one group of files idx[0..n), run to the end. */
static struct dedupe_report fk_dedupe_group(bool whole_file, const int *idx,
					    unsigned int n, uint64_t len)
{
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *b;

	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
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

static void *small_stack_body(void *arg)
{
	return arg;
}

/*
 * A thread's stack holds every thread-local variable of the program, and
 * `ulimit -s` sizes it: with a 1 MiB read buffer among them no worker started
 * at 1 MiB or less. The runner links the workers' objects, so their
 * thread-locals are in its threads too.
 */
MU_TEST(test_a_thread_starts_with_a_small_stack) {
	pthread_attr_t attr;
	pthread_t thread;
	void *ret = NULL;
	int arg, rc;

	mu_assert_int_eq(0, pthread_attr_init(&attr));
	mu_assert_int_eq(0, pthread_attr_setstacksize(&attr, 256 * 1024));
	rc = pthread_create(&thread, &attr, small_stack_body, &arg);
	pthread_attr_destroy(&attr);
	mu_assert_int_eq(0, rc);
	mu_assert_int_eq(0, pthread_join(thread, &ret));
	mu_check(ret == &arg);
}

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
	mu_check(r.dest_deduped == N - 1);	/* once each, over 3 calls */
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
	/* The tail's second block is freed too, though 904 bytes long. */
	mu_check(r.reclaimed == 2 * (2 * round + 2 * FK_BS));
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
 * A target that is gone, or another file, when it is opened for the second call
 * is counted as that, not as a failure with "Stale file handle". The members
 * left are deduped with one of those already on its storage, so the group still
 * ends on one copy; the next run gets it all, for the other windows.
 */
MU_TEST(test_dedupe_io_goes_on_when_the_target_is_replaced) {
	enum { N = FK_PER_CALL + 3 };
	const uint64_t len = 2 * FK_BS;
	int idx[N];
	struct dedupe_report r;

	for (int gone = 0; gone < 2; gone++) {
		fk_copies(idx, N, len);
		fk.files[0].open_fail_from = 2;
		fk.files[0].open_errno = gone ? ENOENT : ELOOP;
		r = fk_dedupe_group(true, idx, N, len);

		mu_assert_int_eq(2, fk.ncalls);
		mu_check(fk_call_is(1, FK_PER_CALL, 0, len,
				    idx + FK_PER_CALL + 1, 2));
		mu_check(fk_same_storage(N - 1, 0, len));
		mu_check(r.dest_deduped == N - 1);
		mu_check(r.reclaimed == (N - 1) * len);
		mu_check(r.dest_errors == 0);
		mu_check(r.dest_changed == !gone);
		mu_assert_int_eq(1, rs.ngone);
		mu_assert_string_eq("/fk/0", rs.gone[0]);
		mu_check(rs_retries_are(idx, N));
		mu_check(strstr(rd_log, "re-open") == NULL);
		mu_check(fk_all_closed());
	}
}

/*
 * With no member on its storage, or that one gone as well, the members left
 * elect their own.
 */
MU_TEST(test_dedupe_io_elects_among_the_rest_without_a_copy_of_the_target) {
	enum { N = FK_PER_CALL + 4 };
	const uint64_t len = 2 * FK_BS;
	int idx[N];
	struct dedupe_report r;

	for (int none = 0; none < 2; none++) {
		fk_copies(idx, N, len);
		fk.files[0].open_fail_from = 2;
		fk.files[0].open_errno = ENOENT;
		if (none) {
			for (int i = 1; i <= FK_PER_CALL; i++)
				fk.files[i].tok[0]++;
		} else {
			fk.files[FK_PER_CALL].open_fail_from = 2;
			fk.files[FK_PER_CALL].open_errno = ENOENT;
		}
		r = fk_dedupe_group(true, idx, N, len);

		mu_assert_int_eq(2, fk.ncalls);
		mu_check(fk_call_is(1, FK_PER_CALL + 1, 0, len,
				    idx + FK_PER_CALL + 2, 2));
		mu_check(r.dest_errors == 0);
		mu_check(rs_retries_are(idx, N));
		mu_check(fk_all_closed());
	}
}

/*
 * The target of the refused members is replaced before it took one: the members
 * left elect their own, and do not go to a copy of the first target, which they
 * were refused for. Files: a normal pair, then the NOCOW ones, of which only
 * the first and the last two have the group's content.
 */
MU_TEST(test_dedupe_io_replaces_a_later_target_by_one_of_its_kind) {
	enum { FIRST = 2, N = FIRST + 1 + FK_PER_CALL + 2 };
	const uint64_t len = 2 * FK_BS;
	int idx[N];
	struct dedupe_report r;

	fk_copies(idx, N, len);
	for (int i = FIRST; i < N; i++) {
		fk.files[i].nocow = true;
		if (i > FIRST && i < N - 2)
			fk.files[i].tok[0]++;
	}
	fk.files[FIRST].open_fail_from = 3;
	fk.files[FIRST].open_errno = ENOENT;
	r = fk_dedupe_group(true, idx, N, len);

	mu_assert_int_eq(4, fk.ncalls);
	mu_check(fk_call_is(3, N - 2, 0, len, idx + N - 1, 1));
	mu_check(fk_same_storage(1, 0, len));
	mu_check(fk_same_storage(N - 1, N - 2, len));
	mu_check(r.dest_deduped == 2);
	mu_check(r.dest_errors == 0);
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
	/* File 2 failed, though partly shared: not counted as deduped. */
	mu_check(r.dest_deduped == 1);
	/* All of file 1's blocks, and file 2's first round. */
	mu_check(r.reclaimed == (2 * round + 2 * FK_BS) + round);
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
 * #280: after an EINVAL on its first destination a request is retried in
 * whole blocks (older kernels refuse an unaligned length instead of
 * shortening it) - that request only. A process-wide flag made one NODATASUM
 * mismatch trim every later request, and so leave every later file's tail
 * block unshared for good.
 *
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
	mu_check(r.reclaimed == 0);

	r = fk_dedupe_group(true, b, 2, len);
	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(2, b[0], 0, len, b + 1, 1));
	mu_check(fk_same_storage(b[1], b[0], len));	/* the tail block too */
	mu_check(r.dest_errors == 0);
	mu_check(r.reclaimed == 10 * FK_BS);	/* what the fake stores it in */
	mu_check(fk_all_closed());
}

/*
 * Each way a destination is not deduped lands in its own count: already on
 * the target's storage (skipped before the call), a size that changed since
 * the scan (skipped), content the kernel finds different (DIFFERS). Only the
 * good one is freed, and only it counts as deduped.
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
	mu_check(r.dest_deduped == 1);	/* the good one only */
	mu_check(r.reclaimed == len);
	mu_check(fk_same_storage(good, t, len));
	mu_check(!fk_same_storage(differs, t, len));
	mu_check(fk_all_closed());
}

/*
 * A name that no longer holds the scanned file (another inode; a FIFO or a
 * symlink, test_filerec.c) is a member that changed, not a failure: it is
 * neither read nor written, and -v says why. As the target too. Its row goes:
 * it names no file any more, and the scan may never look there again.
 */
MU_TEST(test_dedupe_io_skips_a_member_that_is_another_file) {
	const uint64_t len = 4 * FK_BS;
	int saved_verbose = verbose;
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	fk.files[idx[0]].ino++;
	fk.files[idx[2]].ino++;
	verbose = 1;
	r = fk_dedupe_group(true, idx, 4, len);
	verbose = saved_verbose;

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[1], 0, len, idx + 3, 1));
	mu_check(r.dest_changed == 2);
	mu_check(r.dest_errors == 0);
	mu_check(r.dest_deduped == 1);
	mu_assert_int_eq(2, rs.ngone);
	mu_assert_string_eq("/fk/0", rs.gone[0]);
	mu_assert_string_eq("/fk/2", rs.gone[1]);
	mu_check(strstr(rd_log, "/fk/2: no longer the file that was scanned.")
		 != NULL);
	mu_check(fk_all_closed());
}

/*
 * The kernel shares nothing between a NOCOW file and a normal one, so the
 * target the loader ranked first leaves the other kind out. Those are deduped
 * among themselves, against the first of them, and are no failures; they are
 * tried again next run, where a new copy of their kind must meet them. A second
 * run over the same files finds them shared and reclaims nothing.
 */
MU_TEST(test_dedupe_io_dedupes_refused_members_among_themselves) {
	const uint64_t len = 4 * FK_BS;
	int idx[5];
	struct dedupe_report r;

	fk_copies(idx, 5, len);
	fk.files[idx[0]].nocow = fk.files[idx[3]].nocow = true;
	r = fk_dedupe_group(true, idx, 5, len);

	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 4));
	mu_check(fk_call_is(1, idx[1], 0, len, (int[]){ idx[2], idx[4] }, 2));
	mu_check(fk_same_storage(idx[3], idx[0], len));
	mu_check(fk_same_storage(idx[2], idx[1], len));
	mu_check(fk_same_storage(idx[4], idx[1], len));
	mu_check(r.dest_deduped == 3);
	mu_check(r.dest_errors == 0);
	mu_check(r.reclaimed == 3 * len);
	mu_check(rs_retries_are((int[]){ idx[1], idx[2], idx[4] }, 3));
	mu_assert_int_eq(1, rs.ngroups);
	mu_check(fk_all_closed());

	r = fk_dedupe_group(true, idx, 5, len);
	mu_assert_int_eq(3, fk.ncalls);
	mu_check(r.dest_deduped == 0);
	mu_check(r.dest_errors == 0);
	mu_check(r.dest_already_shared == 3);
	mu_check(r.reclaimed == 0);
	mu_check(rs_retries_are((int[]){ idx[1], idx[2], idx[4] }, 3));
	mu_check(fk_all_closed());
}

/*
 * #280 with it: an unaligned length is first asked again in whole blocks, and
 * only a member refused then too is left to another target - which is asked for
 * the whole length again, so the tail block is shared.
 */
MU_TEST(test_dedupe_io_retries_whole_blocks_before_another_target) {
	const uint64_t len = 2 * FK_BS + 1808;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	fk.files[idx[0]].nocow = true;
	r = fk_dedupe_group(true, idx, 3, len);

	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 2));
	mu_check(fk_call_is(1, idx[0], 0, 2 * FK_BS, idx + 1, 2));
	mu_check(fk_call_is(2, idx[1], 0, len, idx + 2, 1));
	mu_check(fk_same_storage(idx[2], idx[1], len));
	mu_check(r.dest_deduped == 1);
	mu_check(r.dest_errors == 0);
	mu_check(fk_all_closed());
}

/*
 * A target on a filesystem that cannot dedupe at all fails the call as a whole
 * (EOPNOTSUPP). The members may be on another one, so they are not given up.
 */
MU_TEST(test_dedupe_io_leaves_a_target_that_cannot_dedupe) {
	const uint64_t len = 4 * FK_BS;
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	fk.fail_call = 1;
	fk.fail_errno = EOPNOTSUPP;
	r = fk_dedupe_group(true, idx, 4, len);

	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(1, idx[1], 0, len, idx + 2, 2));
	mu_check(r.dest_deduped == 2);
	mu_check(r.dest_errors == 0);
	mu_check(rs_retries_are(idx + 1, 3));
	mu_check(fk_all_closed());
}

/*
 * A refused member nobody can take is a failure, counted once: left alone by
 * the refusal; tried as a target for others that turn it down too; or left
 * alone because the others cannot be opened any more.
 */
MU_TEST(test_dedupe_io_counts_a_refused_member_left_alone_once) {
	const uint64_t len = 4 * FK_BS;
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	fk.files[idx[1]].nocow = true;
	r = fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.dest_deduped == 1 && r.dest_errors == 1);
	mu_assert_int_eq(1, fk.files[idx[1]].attempts);
	mu_check(rs_retries_are(idx + 1, 1));
	mu_check(fk_all_closed());

	/* 1 is on a filesystem of its own, 2 and 3 are a pair. */
	fk_copies(idx, 4, len);
	fk.files[idx[1]].dev = 1;
	fk.files[idx[2]].dev = fk.files[idx[3]].dev = 2;
	r = fk_dedupe_group(true, idx, 4, len);
	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(1, idx[1], 0, len, idx + 2, 2));
	mu_check(fk_call_is(2, idx[2], 0, len, idx + 3, 1));
	mu_check(r.dest_deduped == 1 && r.dest_errors == 1);
	mu_check(rs_retries_are(idx + 1, 3));
	mu_check(fk_all_closed());

	/* The second target's only member fails, or the first of the two that
	 * would have been it: both failed, either way. */
	for (int gone = 1; gone <= 2; gone++) {
		fk_copies(idx, 3, len);
		fk.files[idx[0]].nocow = true;
		fk.files[idx[gone]].open_fail_from = 2;
		fk.files[idx[gone]].open_errno = EIO;
		r = fk_dedupe_group(true, idx, 3, len);
		mu_assert_int_eq(1, fk.ncalls);
		mu_check(r.dest_deduped == 0 && r.dest_errors == 2);
		mu_check(rs_retries_are(idx + 1, 2));
		mu_check(fk_all_closed());
	}
}

/*
 * Targets nobody shares with are tried MAX_FRUITLESS_TARGETS times in a row
 * and no more: each costs a call for all that are left. A target that took a
 * member starts the count again, so any number of kinds is worked through.
 */
MU_TEST(test_dedupe_io_gives_up_on_a_group_that_refuses_every_pair) {
	enum { LONE = MAX_FRUITLESS_TARGETS + 4, KINDS = LONE - 1 };
	const uint64_t len = 2 * FK_BS;
	int idx[2 * KINDS];
	struct dedupe_report r;

	fk_copies(idx, LONE, len);
	for (int i = 0; i < LONE; i++)
		fk.files[idx[i]].dev = i;
	r = fk_dedupe_group(true, idx, LONE, len);
	mu_assert_int_eq(MAX_FRUITLESS_TARGETS, fk.ncalls);
	mu_check(r.dest_errors == LONE - 1);	/* all but the target */
	mu_check(rs_retries_are(idx + 1, LONE - 1));
	mu_assert_int_eq(LONE - 1, rs.retry_entries);	/* not per target */
	mu_check(fk_all_closed());

	fk_copies(idx, 2 * KINDS, len);
	for (int i = 0; i < 2 * KINDS; i++)
		fk.files[idx[i]].dev = i % KINDS;
	r = fk_dedupe_group(true, idx, 2 * KINDS, len);
	mu_assert_int_eq(KINDS, fk.ncalls);
	mu_check(r.dest_deduped == KINDS);
	mu_check(r.dest_errors == 0);
	mu_check(fk_all_closed());

	/* A pair, one fruitless target less than the bound, and a pair. */
	fk_copies(idx, LONE - 1, len);
	for (int i = 0; i < LONE - 1; i++)
		fk.files[idx[i]].dev = i == 0 ? 1 : i == LONE - 2 ? LONE - 3 : i;
	r = fk_dedupe_group(true, idx, LONE - 1, len);
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(fk_same_storage(idx[LONE - 2], idx[LONE - 3], len));
	mu_check(r.dest_deduped == 2);
	mu_check(r.dest_errors == MAX_FRUITLESS_TARGETS - 1);
	mu_check(fk_all_closed());
}

/*
 * More refused members than a call takes: the second target works through them
 * in batches as the first one did, re-opened for each.
 */
MU_TEST(test_dedupe_io_batches_the_refused_members_too) {
	enum { N = FK_PER_CALL + 12 };
	const uint64_t len = 2 * FK_BS;
	int idx[N];
	struct dedupe_report r;

	fk_copies(idx, N, len);
	fk.files[idx[0]].nocow = true;
	r = fk_dedupe_group(true, idx, N, len);

	mu_assert_int_eq(4, fk.ncalls);
	mu_check(fk_call_is(2, idx[1], 0, len, idx + 2, FK_PER_CALL));
	mu_check(fk_call_is(3, idx[1], 0, len, idx + 2 + FK_PER_CALL,
			    N - 2 - FK_PER_CALL));
	mu_check(r.dest_deduped == N - 2);
	mu_check(r.dest_errors == 0);
	mu_check(fk_all_closed());
}

/*
 * What the next run tries again though it does not change: each member an
 * error kept from being deduped, and the whole group when its target failed -
 * the members then went to another one than those of other windows, and only a
 * run that loads them all brings them together. So too when the target changed,
 * is gone, or is another file now; any other member like that is left to the
 * next scan. The sink hears it once, before the group's rows.
 */
MU_TEST(test_dedupe_io_reports_the_files_to_try_again) {
	const uint64_t len = 4 * FK_BS;
	enum { N = FK_PER_CALL + 3 };
	int saved_verbose = verbose;
	int idx[N];

	/* Will not open; fails in the ioctl; the rest are no errors. */
	fk_copies(idx, 7, len);
	fk.files[idx[1]].open_fail_from = 1;
	fk.files[idx[1]].open_errno = EACCES;
	fk.files[idx[2]].fail_call = 1;
	fk.files[idx[2]].fail_errno = EROFS;
	fk.files[idx[3]].tok[0]++;			/* DIFFERS */
	fk.files[idx[4]].gone = true;
	fk.files[idx[5]].ino++;
	verbose = 1;
	fk_dedupe_group(true, idx, 7, len);
	verbose = saved_verbose;
	mu_check(strstr(rd_log, "\"/fk/2\" had status (-30) "
			"\"Read-only file system\"") != NULL);
	mu_check(rs_retries_are(idx + 1, 2));
	mu_check(rs_refused_are(idx + 2, 1));	/* one never got asked */
	mu_assert_int_eq(1, rs.retry_calls);
	mu_assert_int_eq(0, rs.retry_groups);
	mu_assert_int_eq(1, rs.retry_digest);	/* fk_dedupe_group()'s */
	mu_check(fk_same_storage(idx[6], idx[0], len));

	/* The call as a whole. */
	fk_copies(idx, 3, len);
	fk.fail_call = 1;
	fk.fail_errno = EIO;
	fk_dedupe_group(true, idx, 3, len);
	mu_check(rs_retries_are(idx + 1, 2));

	/* The target will not open, or not again for the second batch. */
	fk_copies(idx, 4, len);
	fk.files[idx[0]].open_fail_from = 1;
	fk.files[idx[0]].open_errno = EACCES;
	fk_dedupe_group(true, idx, 4, len);
	mu_check(rs_retries_are(idx, 4));

	fk_copies(idx, N, len);
	fk.files[idx[0]].open_fail_from = 2;
	fk.files[idx[0]].open_errno = EIO;
	fk_dedupe_group(true, idx, N, len);
	mu_check(rs_retries_are(idx, N));
	mu_check(rs_refused_are(NULL, 0));

	/* Nor does what the next one was refused for keep the group apart. */
	fk_copies(idx, 5, len);
	fk.files[idx[0]].open_fail_from = 1;
	fk.files[idx[0]].open_errno = EACCES;
	fk.files[idx[3]].nocow = fk.files[idx[4]].nocow = true;
	fk_dedupe_group(true, idx, 5, len);
	mu_check(fk_same_storage(idx[4], idx[3], len));
	mu_check(rs_retries_are(idx, 5));
	mu_check(rs_refused_are(idx + 3, 2));

	/* The target is gone, another file, or has another size. */
	for (int i = 0; i < 3; i++) {
		struct dedupe_report r;

		fk_copies(idx, 4, len);
		if (i == 0)
			fk.files[idx[0]].gone = true;
		else if (i == 1)
			fk.files[idx[0]].ino++;
		else
			fk.files[idx[0]].size = len - 1;
		r = fk_dedupe_group(true, idx, 4, len);
		mu_check(rs_retries_are(idx, 4));
		mu_assert_int_eq(1, rs.ngone);
		mu_assert_string_eq("/fk/0", rs.gone[0]);
		mu_check(r.dest_changed == (i > 0));
		mu_check(r.dest_errors == 0);
		mu_check(fk_same_storage(idx[3], idx[1], len));
	}

	/* Nothing failed. */
	fk_copies(idx, 3, len);
	fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(0, rs.retry_calls);
	mu_check(fk_all_closed());
}

/*
 * A destination that got bytes and then EINVAL was not refused by the target,
 * which shared with it: it is a failure at once, and no other target is tried
 * on what is already shared.
 */
MU_TEST(test_dedupe_io_tries_no_other_target_after_a_partial_dedupe) {
	const uint64_t round = 32 * FK_MIB, len = 2 * round;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	for (int i = 1; i < 3; i++) {
		fk.files[idx[i]].fail_call = 2;
		fk.files[idx[i]].fail_errno = EINVAL;
	}
	r = fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(r.dest_errors == 2);
	mu_check(r.reclaimed == 2 * round);
	mu_check(rs_retries_are(idx + 1, 2));
	mu_check(rs_refused_are(NULL, 0));	/* it did take some */
	mu_check(fk_all_closed());
}

/*
 * A member the kernel refused in an earlier run is asked for one block before it
 * is queued, and while it is refused again nothing of it is read: it used to
 * cost up to 32 MiB per run. The others go on as ever, their unaligned tail
 * included: an EINVAL to the probe is no reason to cut their length. With no
 * others, the target is not read either.
 */
MU_TEST(test_dedupe_io_reads_nothing_of_a_member_refused_again) {
	const uint64_t len = 4 * FK_BS + 100;
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	fk.files[idx[1]].nocow = true;
	fk.files[idx[2]].fail_call = 1;
	fk.files[idx[2]].fail_errno = EPERM;
	fk.files[idx[1]].refused = fk.files[idx[2]].refused = true;
	r = fk_dedupe_group(true, idx, 4, len);

	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, FK_BS, idx + 1, 1));
	mu_check(fk_call_is(1, idx[0], 0, FK_BS, idx + 2, 1));
	mu_check(fk_call_is(2, idx[0], 0, len, idx + 3, 1));
	mu_check(fk.files[idx[0]].read_bytes == len);
	mu_check(fk.files[idx[1]].read_bytes == 0);
	mu_check(fk.files[idx[2]].read_bytes == 0);
	mu_check(fk.files[idx[3]].read_bytes == len);
	mu_check(fk_same_storage(idx[3], idx[0], len));
	mu_check(r.dest_deduped == 1);
	mu_check(r.dest_errors == 2);
	mu_check(rs_refused_are(idx + 1, 2));
	mu_check(rs_set_is(rs.accepted, NULL, 0));
	mu_check(fk_all_closed());

	r = fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(5, fk.ncalls);
	mu_check(fk.files[idx[0]].read_bytes == len);	/* as before */
	mu_check(fk_all_closed());
}

/*
 * One that is not refused any more is deduped whole in that run, its first
 * block with the rest, and is forgiven. One found on the target's storage is
 * too. A member the first block tells apart is no failure. The block is cut at
 * the source's EOF, which an extent's length may pass: the kernel fails such a
 * call, and the member looked refused for good.
 */
MU_TEST(test_dedupe_io_forgives_a_member_the_kernel_takes_again) {
	const uint64_t len = 4 * FK_BS;
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	fk_reflink(idx[2], idx[0]);
	fk.files[idx[3]].tok[0]++;
	for (int i = 1; i < 4; i++)
		fk.files[idx[i]].refused = true;
	r = fk_dedupe_group(true, idx, 4, len);
	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, FK_BS, idx + 1, 1));
	mu_check(fk_call_is(1, idx[0], 0, FK_BS, idx + 3, 1));
	mu_check(fk_call_is(2, idx[0], 0, len, idx + 1, 1));
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(r.dest_deduped == 1);
	mu_check(r.dest_already_shared == 1);
	mu_check(r.dest_differs == 1);
	mu_check(r.dest_errors == 0);
	mu_check(r.reclaimed == len);
	mu_check(rs_set_is(rs.accepted, idx + 1, 2));
	mu_assert_int_eq(0, rs.retry_calls);
	mu_check(fk_all_closed());

	fk_copies(idx, 2, FK_BS - 100);
	fk.files[idx[1]].refused = true;
	r = fk_dedupe_group(false, idx, 2, FK_BS);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, FK_BS - 100, idx + 1, 1));
	mu_check(fk_same_storage(idx[1], idx[0], FK_BS));
	mu_check(r.dest_deduped == 1);
	mu_check(r.dest_errors == 0);
	mu_check(rs_set_is(rs.accepted, idx + 1, 1));
}

/*
 * Taken by another target of the same group is not forgiven: the elected one
 * was refused for it in this very run, and will be again.
 */
MU_TEST(test_dedupe_io_does_not_forgive_a_member_another_target_took) {
	const uint64_t len = 4 * FK_BS;
	int idx[4];

	fk_copies(idx, 4, len);
	fk_reflink(idx[2], idx[1]);
	for (int i = 1; i < 4; i++)
		fk.files[idx[i]].nocow = fk.files[idx[i]].refused = true;
	fk_dedupe_group(true, idx, 4, len);
	mu_check(fk_same_storage(idx[3], idx[1], len));
	mu_check(rs_refused_are(idx + 1, 3));
	mu_check(rs_set_is(rs.accepted, NULL, 0));
	mu_check(fk_all_closed());
}

/* Exactly the fake's files idx[0..n) got `calls` (rs.hole, rs.no_hole), one
 * each. */
static bool rs_once_each(const unsigned int *calls, const int *idx,
			 unsigned int n)
{
	unsigned int all = 0;

	for (unsigned int i = 0; i < RS_MAX_FILES; i++)
		all += calls[i];
	for (unsigned int i = 0; i < n; i++)
		if (calls[idx[i]] != 1)
			return false;
	return all == n;
}

/*
 * #475: a copy with its zeroes written out has a hole once it is deduped
 * against a target with one, or was found on its storage, and its row has to
 * say so. A row that does already, and a copy that is not on the target to its
 * end, are left alone.
 */
MU_TEST(test_dedupe_io_reports_the_hole_a_target_gives) {
	const uint64_t len = 8 * FK_BS;
	int idx[5];
	struct dedupe_report r;

	fk_copies(idx, 5, len);
	for (int i = 0; i < 5; i++)
		fk_zero(idx[i], 2, 4);
	fk_punch(idx[0], 2, 4);
	fk_reflink(idx[2], idx[0]);
	fk.files[idx[0]].has_hole = fk.files[idx[3]].has_hole = true;
	fk.files[idx[4]].tok[7]++;
	r = fk_dedupe_group(true, idx, 5, len);
	mu_check(r.dest_deduped == 2 && r.dest_already_shared == 1);
	mu_check(r.dest_differs == 1);
	mu_check(fk.files[idx[1]].phys[2] == 0);
	mu_check(rs_once_each(rs.hole, idx + 1, 2));
	mu_check(rs_once_each(rs.no_hole, NULL, 0));
}

/* The reverse: a dense target (one the kernel cannot write to) fills the holes
 * of its copies. */
MU_TEST(test_dedupe_io_reports_the_holes_a_target_fills) {
	const uint64_t len = 8 * FK_BS;
	int idx[3];

	fk_copies(idx, 3, len);
	for (int i = 0; i < 3; i++)
		fk_zero(idx[i], 2, 4);
	fk_punch(idx[1], 2, 4);
	fk.files[idx[1]].has_hole = true;
	fk_dedupe_group(true, idx, 3, len);
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(rs_once_each(rs.no_hole, idx + 1, 1));
	mu_check(rs_once_each(rs.hole, NULL, 0));
}

/*
 * What a dedupe says nothing about: a part of a file, wherever it lies in
 * either, and a target whose map is not known.
 */
MU_TEST(test_dedupe_io_reports_no_hole_it_does_not_know_of) {
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	const uint64_t len = 8 * FK_BS;
	struct dedupe_report r;
	struct dedupe_batch *b;
	int idx[2];

	fk_copies(idx, 2, len);
	fk_zero(idx[0], 2, 1);
	fk_zero(idx[1], 2, 1);
	fk_punch(idx[0], 2, 1);
	fk_dedupe_group(false, idx, 2, 4 * FK_BS);
	mu_check(fk_same_storage(idx[1], idx[0], 4 * FK_BS));
	mu_check(rs_once_each(rs.hole, NULL, 0));

	/* A whole file deduped against the middle of another, behind a hole. */
	fk_reset();
	idx[0] = fk_add(2 * len, 1);
	idx[1] = fk_add(len, 1);
	fk_punch(idx[0], 0, 4);
	memcpy(fk.files[idx[1]].tok, fk.files[idx[0]].tok + 4,
	       8 * sizeof(uint64_t));
	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_pair_at(b, idx, (uint64_t[]){ 4, 0 }, len);
	fk_push_seal(b);
	r = fk_end(&run);
	mu_check(r.dest_deduped == 1);
	mu_check(rs_once_each(rs.hole, NULL, 0));

	fk_copies(idx, 2, len);
	fk_zero(idx[0], 2, 1);
	fk_zero(idx[1], 2, 1);
	fk_punch(idx[0], 2, 1);
	fk.files[idx[0]].fiemap_fails = true;
	fk.files[idx[1]].has_hole = true;
	fk_dedupe_group(true, idx, 2, len);
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(rs_once_each(rs.hole, NULL, 0));
	mu_check(rs_once_each(rs.no_hole, NULL, 0));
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
 *
 * #191: the two destinations already sharing one extent free it once. Each
 * was measured against the target's storage only, so both were credited in
 * full: twice what releasing that extent frees.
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
	mu_check(r.reclaimed == len);

	r = fk_dedupe_group(false, idx, 3, len);	/* poffs now all equal */
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.reclaimed == 0);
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

/*
 * Put back every group rd_pool_push() held, then really push each: all back
 * before any is pushed, since a worker freeing one group rewrites its
 * neighbours' tree nodes.
 */
static void rd_release_held(void)
{
	rd_hold_pushes = false;
	for (unsigned int i = 0; i < rd_nheld; i++)
		*rd_held[i].dext = rd_held[i].saved;
	for (unsigned int i = 0; i < rd_nheld; i++)
		pool_push(rd_phase.queue.dedupe_pool, rd_held[i].item);
	rd_nheld = 0;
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
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *b;
	struct dedupe_report r;

	fk_reset();
	for (int i = 0; i < 3; i++)
		big[i] = fk_add(4 * FK_BS, 1);
	for (int i = 0; i < 2; i++)
		small[i] = fk_add(2 * FK_BS, 2);

	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_group(b, true, 1, big, 3, 4 * FK_BS);
	fk_group(b, true, 2, small, 2, 2 * FK_BS);
	rd_hold_pushes = true;
	rd_nheld = rd_npushed = 0;
	dedupe_push(&rd_phase, b, true);
	rd_hold_pushes = false;

	/* Largest work first: 4 blocks * 2 copies, then 2 blocks * 1. */
	mu_assert_int_eq(2, rd_nheld);
	mu_assert_int_eq(2, rd_npushed);
	mu_check(rd_pushed[0] == 8 * FK_BS);
	mu_check(rd_pushed[1] == 2 * FK_BS);

	rd_release_held();
	dedupe_push(&rd_phase, b, false);
	dedupe_seal_batch(&rd_phase, b);
	r = fk_end(&run);

	mu_check(r.groups == 2);
	mu_check(r.reclaimed == 2 * 4 * FK_BS + 2 * FK_BS);
	mu_check(fk_all_closed());
	fk_reset();
}

/*
 * #218 and the election: the target is the first member that can be used, and
 * only if another follows it. An unopenable first member hands the target to
 * the next one; a group whose only usable member is its last asks nothing and
 * closes everything it opened (a vanished member is not a failure).
 */
MU_TEST(test_dedupe_io_elects_the_first_usable_member_as_target) {
	const uint64_t len = 2 * FK_BS;
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	fk.files[idx[0]].open_fail_from = 1;
	fk.files[idx[0]].open_errno = EACCES;
	r = fk_dedupe_group(true, idx, 4, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[1], 0, len, idx + 2, 2));
	mu_check(r.dest_errors == 1);
	mu_check(r.reclaimed == 2 * len);
	mu_check(fk_all_closed());

	fk_copies(idx, 2, len);
	fk.files[idx[0]].gone = true;
	r = fk_dedupe_group(true, idx, 2, len);
	mu_assert_int_eq(0, fk.ncalls);
	mu_check(r.dest_errors == 0);
	mu_check(r.dest_changed == 0);
	mu_check(r.reclaimed == 0);
	mu_assert_int_eq(1, fk.files[idx[1]].opened);
	mu_check(fk_all_closed());
}

/*
 * ---------------------------------------------------------------------------
 * The pieces of dedupe_extent_list() on their own (step 4.4): the poff cull's
 * verdict, one member's plan, a batch's fill, and the round iterator that
 * dedupe_extents() drives.
 * ---------------------------------------------------------------------------
 */

#define	PL_MAX	(FK_PER_CALL + 8)

/* One group outside any batch, its filerecs held until pl_free(). Declare it
 * with _cleanup_(pl_free) and `= {0}`, so a failed check still drops the refs:
 * the next pl_group_of() aborted the run on its fresh filerecs. */
struct pl_group {
	struct results_tree	res;
	struct dupe_extents	*dext;
	struct filerec		*rec[PL_MAX];
	unsigned int		n;
};

/* Members named[0..n) at offset 0 with physical offsets poff[0..n), the first
 * the target. Only the names matter to the cull; the planner opens them. */
static void pl_group_of(struct pl_group *g, const char *const *names,
			const uint64_t *poff, unsigned int n, uint64_t len)
{
	unsigned char digest[DIGEST_LEN] = { 0x44 };

	if (n > PL_MAX)
		abort();
	init_results_tree(&g->res);
	g->n = n;
	for (unsigned int i = 0; i < n; i++) {
		g->rec[i] = filerec_new(names[i], 91000 + i, len);
		if (!g->rec[i])
			abort();
		filerec_get(g->rec[i]);
		if (insert_one_result(&g->res, digest, g->rec[i], 0, len,
				      poff[i]))
			abort();
	}
	g->dext = only_group(&g->res);
}

/* Fake files idx[0..n) as one group, loaded as fk_group() loads them. */
static void pl_fk_group(struct pl_group *g, bool whole_file, const int *idx,
			unsigned int n, uint64_t len)
{
	const char *names[PL_MAX];
	uint64_t poff[PL_MAX];

	for (unsigned int i = 0; i < n; i++) {
		names[i] = fk.files[idx[i]].path;
		poff[i] = whole_file ? 0 : fk.files[idx[i]].phys[0];
	}
	pl_group_of(g, names, poff, n, len);
	for (unsigned int i = 0; i < n; i++) {
		g->rec[i]->ino = fk_scanned_ino(idx[i]);
		g->rec[i]->size = whole_file ? len : fk.files[idx[i]].scanned;
		g->rec[i]->refused = fk.files[idx[i]].refused;
	}
}

/* Member i (0-based, list order) of the group, or NULL past its end. */
static struct extent *pl_member(struct pl_group *g, unsigned int i)
{
	struct extent *e;

	list_for_each_entry(e, &g->dext->de_extents, e_list)
		if (i-- == 0)
			return e;
	return NULL;
}

/* Also a cleanup handler; a second call, or one before pl_group_of(), does
 * nothing. */
static void pl_free(struct pl_group *g)
{
	if (!g->n)
		return;
	free_results_tree(&g->res);
	for (unsigned int i = 0; i < g->n; i++)
		filerec_put(g->rec[i]);
	g->n = 0;
}

/* The phase a plan reads: the fake filesystem, the recording sink. */
static struct dedupe_env pl_env = {
	.io	= &fk_io,
	.sink	= &rs_sink,
};

/* A plan on the fake, as dedupe_extent_list() sets one up; the log sink keeps
 * a failed open's message out of the suite's output. */
static struct group_plan pl_plan(struct open_once *open_files, uint64_t len)
{
	rd_log_len = 0;
	rd_log[0] = '\0';
	log_set_sink(rd_log_sink);
	return (struct group_plan) {
		.env		= &pl_env,
		.open_files	= open_files,
		.len		= len,
		.storage	= g_array_new(FALSE, FALSE,
					      sizeof(struct storage_piece)),
	};
}

/* Take READY member `p` into the batch and free its map: how many bytes of
 * storage of its own it brings. */
static uint64_t pl_stored(struct group_plan *plan, struct extent *member,
			  struct member_plan *p)
{
	const struct batch_dest *d = &plan->dest[plan->nr_dests];
	uint64_t bytes = 0;

	batch_take(plan, member, p->map);
	free(p->map);
	p->map = NULL;
	for (unsigned int i = d->piece; i < d->piece + d->nr_pieces; i++)
		bytes += g_array_index(plan->storage, struct storage_piece,
				       i).len;
	return bytes;
}

/*
 * Also a cleanup handler: declare the plan `_cleanup_(pl_plan_end) struct
 * group_plan plan = {0}` after its group and its OPEN_ONCE lists, which the
 * end reads. A second call, or one before pl_plan(), does nothing.
 */
static void pl_plan_end(struct group_plan *plan)
{
	if (!plan->open_files)
		return;
	filerec_close_open_list(plan->open_files);
	group_plan_release(plan);
	log_set_sink(NULL);
	*plan = (struct group_plan){0};
}

/*
 * #186: the cull drops a member only when the stored poffs put it on the
 * *target's* storage. The target and one member on extent A (dropped) and a
 * reflinked pair on extent B (both kept: culled pairwise, one of them went,
 * #191's shape too). A target with poff 0 (whole-file groups, a range in
 * several places) keeps everything, members of poff 0 too.
 */
MU_TEST(test_plan_cull_by_poff_drops_only_what_shares_the_target) {
	const uint64_t len = 16 * FK_BS, a = 1ULL << 30, b = 2ULL << 30;
	const char *const names[] = { "/pl/t", "/pl/on-a", "/pl/b1", "/pl/b2" };
	const uint64_t poff[] = { a, a, b, b };
	_cleanup_(pl_free) struct pl_group g = {0};
	struct extent *t;

	pl_group_of(&g, names, poff, 4, len);
	t = pl_member(&g, 0);

	mu_check(!plan_cull_by_poff(t, t));
	mu_check(plan_cull_by_poff(t, pl_member(&g, 1)));
	mu_check(!plan_cull_by_poff(t, pl_member(&g, 2)));
	mu_check(!plan_cull_by_poff(t, pl_member(&g, 3)));

	t->e_poff = 0;
	mu_check(!plan_cull_by_poff(t, pl_member(&g, 1)));
	pl_member(&g, 1)->e_poff = 0;
	mu_check(!plan_cull_by_poff(t, pl_member(&g, 1)));
}

/*
 * The cull removes exactly the members it drops, keeps the order (the target
 * stays first), and frees a group left with fewer than two.
 */
MU_TEST(test_cull_by_poff_removes_what_it_drops) {
	const uint64_t len = 16 * FK_BS, a = 1ULL << 30, b = 2ULL << 30;
	const char *const names[] = { "/pl/t", "/pl/on-a", "/pl/b1", "/pl/b2" };
	const uint64_t poff[] = { a, a, b, b };
	struct dupe_extents *dext;
	_cleanup_(pl_free) struct pl_group g = {0};

	pl_group_of(&g, names, poff, 4, len);
	dext = g.dext;
	cull_by_poff(&dext, &g.res);
	mu_check(dext == g.dext);
	mu_assert_int_eq(3, dext->de_num_dupes);
	mu_check(pl_member(&g, 0)->e_file == g.rec[0]);
	mu_check(pl_member(&g, 1)->e_file == g.rec[2]);
	mu_check(pl_member(&g, 2)->e_file == g.rec[3]);
	pl_free(&g);

	pl_group_of(&g, names, poff, 2, len);
	dext = g.dext;
	cull_by_poff(&dext, &g.res);
	mu_check(dext == NULL);
	mu_assert_int_eq(0, g.res.num_dupes);
}

/*
 * One member's fate, with no FIDEDUPERANGE: gone (ENOENT), unopenable (any
 * other error), changed since the scan (with its size now), already on the
 * target's storage, or ready with its map - of the whole range here, the
 * partial block at the end stored as a whole one. Before a target is elected nothing
 * is compared. Every member opened stays open for its batch to close.
 */
MU_TEST(test_plan_member_decides_each_fate) {
	const uint64_t len = 4 * FK_BS + 1000;
	int idx[6];
	_cleanup_(pl_free) struct pl_group g = {0};
	struct member_plan p;
	OPEN_ONCE(open_files, &fk_io);
	_cleanup_(pl_plan_end) struct group_plan plan = {0};

	fk_reset();
	idx[0] = fk_add(len, 1);
	idx[1] = fk_add(len, 1);		/* gone */
	idx[2] = fk_add(len, 1);		/* EACCES */
	idx[3] = fk_add(len + 1, 1);		/* changed */
	idx[4] = fk_add(len, 1);		/* on the target's storage */
	fk_reflink(idx[4], idx[0]);
	idx[5] = fk_add(len, 1);
	fk.files[idx[1]].gone = true;
	fk.files[idx[2]].open_fail_from = 1;
	fk.files[idx[2]].open_errno = EACCES;
	pl_fk_group(&g, true, idx, 6, len);
	plan = pl_plan(&open_files, len);

	p = plan_member(&plan, pl_member(&g, 0));
	mu_check(p.fate == MEMBER_READY);
	plan.target = pl_member(&g, 0);

	mu_check(plan_member(&plan, pl_member(&g, 1)).fate == MEMBER_GONE);
	mu_check(plan_member(&plan, pl_member(&g, 2)).fate ==
		 MEMBER_UNOPENABLE);
	p = plan_member(&plan, pl_member(&g, 3));
	mu_check(p.fate == MEMBER_CHANGED);
	mu_check(p.size == len + 1);
	mu_check(plan_member(&plan, pl_member(&g, 4)).fate == MEMBER_SHARED);
	p = plan_member(&plan, pl_member(&g, 5));
	mu_check(p.fate == MEMBER_READY);
	mu_check(pl_stored(&plan, pl_member(&g, 5), &p) == 5 * FK_BS);

	mu_assert_int_eq(0, fk.ncalls);
	mu_check(fk.files[idx[0]].open && fk.files[idx[3]].open &&
		 fk.files[idx[4]].open && fk.files[idx[5]].open);
	mu_check(!fk.files[idx[1]].open && !fk.files[idx[2]].open);
	pl_plan_end(&plan);
	mu_check(fk_all_closed());
}

/*
 * "Changed since the scan", of an extent: a range that reaches the scanned end
 * needs the scanned size, though its length, fiemap's in whole blocks, passes
 * it by up to a block less one byte (4095 allowed on 16 KiB blocks called most
 * shared tails changed, #280). One that ends before it needs only itself.
 */
MU_TEST(test_plan_member_holds_a_last_block_to_the_scanned_size) {
	const uint64_t bs = 4 * FK_BS, len = 4 * bs, more = 3 * bs;
	const struct { uint64_t scanned, now; enum member_fate fate; } c[] = {
		{ len - (bs - 1), len - (bs - 1), MEMBER_READY },
		{ len, len, MEMBER_READY },
		{ len - 100, len - 101, MEMBER_CHANGED },
		{ len - 100, len - 99, MEMBER_CHANGED },
		{ len, len - 1, MEMBER_CHANGED },
		{ len, len + 1, MEMBER_CHANGED },
		{ len + 1, len, MEMBER_READY },
		{ len + more, len + more + 1, MEMBER_READY },
		{ len + more, len - 1, MEMBER_CHANGED },
	};
	int idx[ARRAY_SIZE(c)];
	_cleanup_(pl_free) struct pl_group g = {0};
	OPEN_ONCE(open_files, &fk_io);
	_cleanup_(pl_plan_end) struct group_plan plan = {0};

	fk_reset();
	fk.bs = bs;
	for (unsigned int i = 0; i < ARRAY_SIZE(c); i++) {
		idx[i] = fk_add(c[i].now, 1);
		fk.files[idx[i]].scanned = c[i].scanned;
	}
	pl_fk_group(&g, false, idx, ARRAY_SIZE(c), len);
	plan = pl_plan(&open_files, len);
	for (unsigned int i = 0; i < ARRAY_SIZE(c); i++) {
		struct member_plan p = plan_member(&plan, pl_member(&g, i));

		mu_check(p.fate == c[i].fate);
		mu_check(p.fate != MEMBER_CHANGED || p.size == c[i].now);
	}
	pl_plan_end(&plan);
	mu_check(fk_all_closed());
	fk.bs = FK_BS;
}

/*
 * A ready destination brings its storage, whole blocks of it, and where it or
 * the target has data; each one its own part of the batch's list.
 */
MU_TEST(test_plan_member_lists_the_storage_of_each_destination) {
	const uint64_t len = 16 * FK_BS;
	int idx[4];
	_cleanup_(pl_free) struct pl_group g = {0};
	struct member_plan p;
	OPEN_ONCE(open_files, &fk_io);
	_cleanup_(pl_plan_end) struct group_plan plan = {0};

	fk_two_classes(idx, len);
	idx[3] = fk_add(len, 1);
	pl_fk_group(&g, false, idx, 4, len);
	plan = pl_plan(&open_files, len);

	mu_check(plan_member(&plan, pl_member(&g, 0)).fate == MEMBER_READY);
	plan.target = pl_member(&g, 0);
	for (unsigned int i = 1; i < 4; i++) {
		p = plan_member(&plan, pl_member(&g, i));
		mu_check(p.fate == MEMBER_READY);
		mu_check(pl_stored(&plan, pl_member(&g, i), &p) == len);
	}
	mu_assert_int_eq(3, plan.nr_dests);
	mu_assert_int_eq(2, plan.dest[2].piece);
	mu_check(g_array_index(plan.storage, struct storage_piece, 2).addr ==
		 fk.files[idx[3]].phys[0]);

	mu_assert_int_eq(0, fk.ncalls);
	pl_plan_end(&plan);
	mu_check(fk_all_closed());
}

/*
 * A cleanup handler for a request a test builds, which also frees one in the
 * middle of a test: it clears the pointer. A failed check between
 * new_batch() and free_dedupe_ctxt() leaked the request, and LeakSanitizer
 * then failed the run.
 */
static void dedupe_ctxt_end(struct dedupe_ctxt **ctxt)
{
	free_dedupe_ctxt(*ctxt);
	*ctxt = NULL;
}

/*
 * A batch takes one call's worth of destinations, MAX_DEDUPES_PER_IOCTL - 1,
 * and opens no member past them; the next batch, after the target is
 * re-opened, takes the rest.
 */
MU_TEST(test_fill_batch_takes_one_call_of_destinations) {
	enum { N = FK_PER_CALL + 6 };
	const uint64_t len = 2 * FK_BS;
	int idx[N];
	_cleanup_(pl_free) struct pl_group g = {0};
	OPEN_ONCE(open_files, &fk_io);
	_cleanup_(pl_plan_end) struct group_plan plan = {0};
	struct group_progress gp = { 0 };
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;
	struct extent *next;

	fk_copies(idx, N, len);
	pl_fk_group(&g, true, idx, N, len);
	plan = pl_plan(&open_files, len);

	next = pl_member(&g, 0);
	plan.target = elect_target(&plan, g.dext, &next, &gp);
	mu_check(plan.target == pl_member(&g, 0));
	mu_check(next == pl_member(&g, 1));

	ctxt = new_batch(&plan, g.dext->de_num_dupes, &gp);
	mu_check(ctxt != NULL);
	mu_assert_int_eq(0, fill_batch(&plan, ctxt, g.dext, &next, &gp));
	mu_assert_int_eq(FK_PER_CALL, ctxt->num_queued);
	mu_check(next == pl_member(&g, FK_PER_CALL + 1));
	mu_check(fk.files[idx[FK_PER_CALL]].open);
	mu_assert_int_eq(0, fk.files[idx[FK_PER_CALL + 1]].attempts);
	dedupe_ctxt_end(&ctxt);
	filerec_close_open_list(&open_files);

	mu_check(reopen_target(&plan, g.dext, &next, &gp));
	ctxt = new_batch(&plan, g.dext->de_num_dupes, &gp);
	mu_check(ctxt != NULL);
	mu_assert_int_eq(0, fill_batch(&plan, ctxt, g.dext, &next, &gp));
	mu_assert_int_eq(N - 1 - FK_PER_CALL, ctxt->num_queued);
	mu_check(next == NULL);
	dedupe_ctxt_end(&ctxt);

	mu_assert_int_eq(0, fk.ncalls);
	pl_plan_end(&plan);
	mu_check(fk_all_closed());
}

/*
 * A member the kernel refuses again leaves nothing in the batch, neither its
 * extents, which filled it up (one destination per call, or gigabytes kept),
 * nor its data, which had the others' holes compared.
 */
MU_TEST(test_fill_batch_keeps_nothing_of_a_refused_member) {
	const uint64_t blocks = BATCH_MAX_PIECES + 1, len = blocks * FK_BS;
	int idx[5];
	_cleanup_(pl_free) struct pl_group g = {0};
	OPEN_ONCE(open_files, &fk_io);
	_cleanup_(pl_plan_end) struct group_plan plan = {0};
	struct group_progress gp = { 0 };
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;
	struct extent *next;
	struct range r;

	fk_copies(idx, 5, len);
	for (int i = 1; i < 3; i++) {
		struct fk_file *f = &fk.files[idx[i]];

		f->nocow = f->refused = true;
		for (uint64_t b = 0; b < blocks; b++)
			f->phys[b] = (i * 4 * blocks + 2 * b) * FK_BS;
	}
	for (int i = 0; i < 5; i++)
		if (i == 0 || i > 2)
			fk_punch(idx[i], 1, blocks - 1);
	pl_fk_group(&g, true, idx, 5, len);
	plan = pl_plan(&open_files, len);
	next = pl_member(&g, 0);
	plan.target = elect_target(&plan, g.dext, &next, &gp);
	ctxt = new_batch(&plan, g.dext->de_num_dupes, &gp);
	mu_check(ctxt != NULL);
	mu_assert_int_eq(0, fill_batch(&plan, ctxt, g.dext, &next, &gp));
	mu_check(next == NULL);
	mu_assert_int_eq(2, plan.nr_dests);
	mu_check(plan.dest[0].member == pl_member(&g, 3));
	mu_assert_int_eq(2, plan.storage->len);
	mu_check(range_set_next(&plan.data, 0, &r));
	mu_check(r.start == 0 && r.end == FK_BS);
	mu_check(!range_set_next(&plan.data, FK_BS, &r));
}

/*
 * The round iterator on its own: no filesystem but a block size, the kernel's
 * answers written by the test. ri_answer() answers every destination of the
 * call set up with `bytes` and `status`.
 */
static int ri_fstatfs(int fd [[maybe_unused]], struct statfs *sf)
{
	memset(sf, 0, sizeof(*sf));
	sf->f_bsize = (long)FK_BS;
	return 0;
}

/* The target, descriptor 7, and the destination's file, 8 (ri_request()). */
static const struct filerec *ri_target, *ri_dest;

static int ri_fstat(int fd, struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_size = (off_t)(fd == 7 ? ri_target : ri_dest)->size;
	return 0;
}

static const struct dedupe_io_ops ri_io = {
	.fstat = ri_fstat, .fstatfs = ri_fstatfs,
};

static uint64_t ri_ticks[8];
static unsigned int ri_nticks;

static void ri_tick(void *arg [[maybe_unused]], uint64_t bytes)
{
	if (ri_nticks < G_N_ELEMENTS(ri_ticks))
		ri_ticks[ri_nticks] = bytes;
	ri_nticks++;
}

static void ri_answer(struct dedupe_ctxt *ctxt, uint64_t bytes, int status)
{
	for (unsigned int i = 0; i < ctxt->same->dest_count; i++) {
		ctxt->same->info[i].bytes_deduped = bytes;
		ctxt->same->info[i].status = status;
	}
}

/* A request of `n` destinations, all in file `d` at offsets k * `len`. */
static struct dedupe_ctxt *ri_request(struct filerec *t, struct filerec *d,
				      unsigned int members, unsigned int n,
				      uint64_t len)
{
	struct dedupe_ctxt *ctxt = new_dedupe_ctxt(members, 0, len, t,
						   &ri_io);

	if (!ctxt)
		abort();
	ctxt->progress_fn = ri_tick;
	ri_nticks = 0;
	ri_target = t;
	ri_dest = d;
	for (unsigned int k = 0; k < n; k++)
		if (add_extent_to_dedupe(ctxt, k * len, 0, d, d) < 0)
			abort();
	return ctxt;
}

/*
 * The cleanup handler of a test's /ri/ filerecs, which carry made-up
 * descriptors: drops the fd, so nothing closes a real one, and frees the
 * filerec. A failed check left both registered, and the next test's
 * filerec_new() of the same id.
 */
static void ri_file_end(struct filerec **f)
{
	if (!*f)
		return;
	(*f)->fd = -1;
	filerec_get(*f);
	filerec_put(*f);
}

/* Pop the next result and check it. */
static bool ri_result_is(struct dedupe_ctxt *ctxt, int status, uint64_t shared,
			 const void *tag)
{
	int st;
	uint64_t sh;
	void *t;

	pop_one_dedupe_result(ctxt, &st, &sh, &t);
	return st == status && sh == shared && t == tag;
}

/*
 * A long request is asked in 32 MiB rounds, each where the last one ended,
 * the tail asked whole - unaligned, since both ranges may end at EOF there, and
 * then the kernel shares it. It reports the tail for the first destination too,
 * which ends inside its file, but leaves it out (upstream's
 * generic_remap_check_len()). The progress hears each round's bytes.
 */
MU_TEST(test_dedupe_round_next_splits_a_request_by_length) {
	const uint64_t round = 32 * FK_MIB, len = 2 * round + 5000;
	_cleanup_(ri_file_end) struct filerec *t =
		filerec_new("/ri/t", 92000, len);
	_cleanup_(ri_file_end) struct filerec *d =
		filerec_new("/ri/d", 92001, 2 * len);
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;

	t->fd = 7;
	d->fd = 8;
	ctxt = ri_request(t, d, 3, 2, len);
	for (unsigned int k = 0; k < 3; k++) {
		uint64_t ask = k < 2 ? round : 5000;

		mu_check(dedupe_round_next(ctxt));
		mu_check(ctxt->same->src_offset == k * round);
		mu_check(ctxt->same->src_length == ask);
		mu_assert_int_eq(2, ctxt->same->dest_count);
		for (unsigned int i = 0; i < 2; i++) {
			mu_assert_int_eq(8, (int)ctxt->same->info[i].dest_fd);
			mu_check(ctxt->same->info[i].dest_offset ==
				 i * len + k * round);
		}
		ri_answer(ctxt, ask, 0);
		dedupe_round_done(ctxt);
	}
	mu_check(!dedupe_round_next(ctxt));
	mu_assert_int_eq(3, ri_nticks);
	mu_check(ri_ticks[0] == 2 * round);
	mu_check(ri_ticks[1] == 2 * round);
	mu_check(ri_ticks[2] == 2 * 5000);
	mu_check(ri_result_is(ctxt, 0, 2 * round + FK_BS, d));
	mu_check(ri_result_is(ctxt, 0, len, d));
}

/*
 * A request holds at most one call's destinations, MAX_DEDUPES_PER_IOCTL - 1,
 * and a group smaller than that is sized to it; one round asks them all, in
 * the order they were queued.
 */
MU_TEST(test_dedupe_round_next_asks_one_call_of_destinations) {
	enum { MEMBERS = 2 * MAX_DEDUPES_PER_IOCTL };
	_cleanup_(ri_file_end) struct filerec *t =
		filerec_new("/ri/t", 92000, FK_BS);
	_cleanup_(ri_file_end) struct filerec *d =
		filerec_new("/ri/d", 92001, MEMBERS * FK_BS);
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt =
		new_dedupe_ctxt(MEMBERS, 0, FK_BS, t, &ri_io);
	int rc = -1;

	t->fd = 7;
	d->fd = 8;
	mu_check(ctxt != NULL);
	for (unsigned int k = 0; k < FK_PER_CALL; k++)
		rc = add_extent_to_dedupe(ctxt, k * FK_BS, 0, d, d);
	mu_assert_int_eq(0, rc);
	mu_check(dedupe_round_next(ctxt));
	mu_assert_int_eq(FK_PER_CALL, ctxt->same->dest_count);
	for (unsigned int k = 0; k < FK_PER_CALL; k++)
		mu_check(ctxt->same->info[k].dest_offset == k * FK_BS);
	ri_answer(ctxt, FK_BS, 0);
	dedupe_round_done(ctxt);
	mu_check(!dedupe_round_next(ctxt));
	dedupe_ctxt_end(&ctxt);

	ctxt = new_dedupe_ctxt(3, 0, FK_BS, t, &ri_io);
	mu_check(ctxt != NULL);
	mu_assert_int_eq(1, add_extent_to_dedupe(ctxt, 0, 0, d, d));
	mu_assert_int_eq(0, add_extent_to_dedupe(ctxt, FK_BS, 0, d, d));
}

/*
 * #280: an EINVAL on the first destination of an unaligned request asks the
 * same call again in whole blocks, and its answer replaces the first; the tail
 * under a block is then not asked at all. A request already in whole blocks
 * is not asked again. A round that moved nothing without an error ends the
 * request (upstream #396/#407) instead of asking the same again forever.
 */
MU_TEST(test_dedupe_round_next_retries_einval_in_whole_blocks) {
	const uint64_t whole = 2 * FK_BS, len = whole + 1808;
	_cleanup_(ri_file_end) struct filerec *t =
		filerec_new("/ri/t", 92000, len);
	_cleanup_(ri_file_end) struct filerec *d =
		filerec_new("/ri/d", 92001, len);
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;

	t->fd = 7;
	d->fd = 8;
	ctxt = ri_request(t, d, 2, 1, len);
	mu_check(dedupe_round_next(ctxt));
	mu_check(ctxt->same->src_length == len);
	ri_answer(ctxt, 0, -EINVAL);
	dedupe_round_done(ctxt);
	mu_check(ctxt->retry);
	mu_assert_int_eq(0, ri_nticks);
	mu_check(dedupe_round_next(ctxt));
	mu_check(ctxt->same->src_offset == 0);
	mu_check(ctxt->same->src_length == whole);
	mu_assert_int_eq(1, ctxt->same->dest_count);
	ri_answer(ctxt, whole, 0);
	dedupe_round_done(ctxt);
	mu_check(!ctxt->retry);
	mu_check(!dedupe_round_next(ctxt));
	mu_assert_int_eq(1, ri_nticks);
	mu_check(ri_ticks[0] == whole);
	mu_check(ri_result_is(ctxt, 0, whole, d));
	dedupe_ctxt_end(&ctxt);

	ctxt = ri_request(t, d, 2, 1, whole);
	mu_check(dedupe_round_next(ctxt));
	ri_answer(ctxt, 0, -EINVAL);
	dedupe_round_done(ctxt);
	mu_check(!ctxt->retry);
	mu_check(!dedupe_round_next(ctxt));
	mu_check(ri_result_is(ctxt, -EINVAL, 0, d));
	dedupe_ctxt_end(&ctxt);

	ctxt = ri_request(t, d, 2, 1, whole);
	mu_check(dedupe_round_next(ctxt));
	ri_answer(ctxt, 0, 0);
	dedupe_round_done(ctxt);
	mu_check(!dedupe_round_next(ctxt));
	mu_check(ri_result_is(ctxt, 0, 0, d));
	dedupe_ctxt_end(&ctxt);

}

/* Answer destination `i` of the call set up with `bytes` and no error. */
static void ri_answer_one(struct dedupe_ctxt *ctxt, unsigned int i,
			  uint64_t bytes)
{
	ctxt->same->info[i].bytes_deduped = bytes;
	ctxt->same->info[i].status = 0;
}

/* The call set up asks `n` destinations, the first for `dest_off`, for `len`
 * bytes at `off` of the source. */
static bool ri_call_is(const struct dedupe_ctxt *ctxt, uint64_t off,
		       uint64_t len, unsigned int n, uint64_t dest_off)
{
	return ctxt->same->src_offset == off && ctxt->same->src_length == len &&
	       ctxt->same->dest_count == n &&
	       ctxt->same->info[0].dest_offset == dest_off;
}

/*
 * A call may share less for one destination than for another. Each goes on from
 * where it stands itself: the ones furthest behind are asked first, up to the
 * next one's offset, and from there on together. Three destinations at offsets
 * 0, 8 and 16 blocks got 4, 2 and all 8 blocks.
 */
MU_TEST(test_dedupe_round_next_continues_each_destination_where_it_stands) {
	const uint64_t len = 8 * FK_BS;
	_cleanup_(ri_file_end) struct filerec *t =
		filerec_new("/ri/t", 92000, len);
	_cleanup_(ri_file_end) struct filerec *d =
		filerec_new("/ri/d", 92001, 3 * len);
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;

	t->fd = 7;
	d->fd = 8;
	ctxt = ri_request(t, d, 4, 3, len);
	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, 0, len, 3, 0));
	ri_answer_one(ctxt, 0, 4 * FK_BS);
	ri_answer_one(ctxt, 1, 2 * FK_BS);
	ri_answer_one(ctxt, 2, len);
	dedupe_round_done(ctxt);

	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, 2 * FK_BS, 2 * FK_BS, 1, len + 2 * FK_BS));
	ri_answer_one(ctxt, 0, 2 * FK_BS);
	dedupe_round_done(ctxt);

	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, 4 * FK_BS, 4 * FK_BS, 2, 4 * FK_BS));
	mu_check(ctxt->same->info[1].dest_offset == len + 4 * FK_BS);
	ri_answer(ctxt, 4 * FK_BS, 0);
	dedupe_round_done(ctxt);

	mu_check(!dedupe_round_next(ctxt));
	mu_check(ri_nticks == 3);
	mu_check(ri_ticks[0] == 14 * FK_BS);
	for (unsigned int i = 0; i < 3; i++)
		mu_check(ri_result_is(ctxt, 0, len, d));
}

/*
 * What ends a request ends it per destination too: one that got nothing, with
 * no error, is not asked the same again while another goes on; and one with
 * less than a block left of a request cut to whole blocks is done, however far
 * the other one is.
 */
MU_TEST(test_dedupe_round_next_ends_each_destination_on_its_own) {
	const uint64_t whole = 2 * FK_BS, len = whole + 1808;
	_cleanup_(ri_file_end) struct filerec *t =
		filerec_new("/ri/t", 92000, len);
	_cleanup_(ri_file_end) struct filerec *d =
		filerec_new("/ri/d", 92001, 8 * FK_BS);
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;

	t->fd = 7;
	d->fd = 8;
	ctxt = ri_request(t, d, 3, 2, whole);
	mu_check(dedupe_round_next(ctxt));
	ri_answer_one(ctxt, 0, 0);
	ri_answer_one(ctxt, 1, FK_BS);
	dedupe_round_done(ctxt);
	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, FK_BS, FK_BS, 1, whole + FK_BS));
	ri_answer(ctxt, FK_BS, 0);
	dedupe_round_done(ctxt);
	mu_check(!dedupe_round_next(ctxt));
	mu_check(ri_result_is(ctxt, 0, 0, d));
	mu_check(ri_result_is(ctxt, 0, whole, d));
	dedupe_ctxt_end(&ctxt);

	/* Refused unaligned, so asked again in whole blocks. */
	ctxt = ri_request(t, d, 3, 2, len);
	mu_check(dedupe_round_next(ctxt));
	ri_answer(ctxt, 0, -EINVAL);
	dedupe_round_done(ctxt);
	mu_check(dedupe_round_next(ctxt));
	mu_check(ctxt->same->src_length == whole);
	ri_answer_one(ctxt, 0, whole);
	ri_answer_one(ctxt, 1, FK_BS);
	dedupe_round_done(ctxt);
	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, FK_BS, FK_BS, 1, len + FK_BS));
	ri_answer(ctxt, FK_BS, 0);
	dedupe_round_done(ctxt);
	mu_check(!dedupe_round_next(ctxt));
	mu_check(ri_result_is(ctxt, 0, whole, d));
	mu_check(ri_result_is(ctxt, 0, whole, d));
}

/*
 * The same through the workers: a destination that gets 3 of its 8 blocks per
 * call is shared whole, beside one that gets all at once. Moved on by the
 * largest answer instead, it was compared with the wrong part of the source and
 * left where it was.
 */
MU_TEST(test_dedupe_io_finishes_a_destination_shared_piecemeal) {
	const uint64_t len = 8 * FK_BS;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	fk.files[idx[1]].call_max = 3 * FK_BS;
	r = fk_dedupe_group(true, idx, 3, len);

	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 2));
	mu_check(fk_call_is(1, idx[0], 3 * FK_BS, 5 * FK_BS, idx + 1, 1));
	mu_check(fk_call_is(2, idx[0], 6 * FK_BS, 2 * FK_BS, idx + 1, 1));
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(fk_same_storage(idx[2], idx[0], len));
	mu_check(r.dest_deduped == 2);
	mu_check(r.dest_differs == 0 && r.dest_errors == 0);
	mu_check(r.reclaimed == 2 * len);
	mu_check(fk_all_closed());
}

/*
 * The poff cull runs inside the phase, before any member is opened: a member
 * the scan stored on the target's extent is dropped there, not opened, mapped
 * and counted as already shared by the exact check. A group the cull leaves
 * with one member is skipped whole. A dedupe that went through prints no
 * FAILURE line.
 */
MU_TEST(test_dedupe_io_culls_members_on_the_targets_extent_unopened) {
	const uint64_t len = 16 * FK_BS;
	int idx[3];
	int saved_verbose = verbose;
	struct dedupe_report r;

	fk_reset();
	idx[0] = fk_add(len, 1);
	idx[1] = fk_add(len, 1);
	fk_reflink(idx[1], idx[0]);
	idx[2] = fk_add(len, 1);
	r = fk_dedupe_group(false, idx, 3, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 2, 1));
	mu_check(r.dest_already_shared == 0);
	mu_assert_int_eq(0, fk.files[idx[1]].attempts);
	mu_check(r.reclaimed == len);
	mu_check(strstr(rd_log, "FAILURE") == NULL);
	mu_check(fk_all_closed());

	fk_reset();
	idx[0] = fk_add(len, 1);
	idx[1] = fk_add(len, 1);
	fk_reflink(idx[1], idx[0]);
	verbose = 1;
	r = fk_dedupe_group(false, idx, 2, len);
	verbose = saved_verbose;
	mu_assert_int_eq(0, fk.ncalls);
	mu_check(r.dest_already_shared == 0);
	mu_assert_int_eq(0, fk.files[idx[0]].attempts);
	mu_assert_int_eq(0, fk.files[idx[1]].attempts);
	mu_check(strstr(rd_log, "Skipping - extents are already deduped") !=
		 NULL);
	mu_check(fk_all_closed());
}

/*
 * #280: the whole-block retry asks again for what the first try already read
 * into the page cache, so only the first try is prefetched - each file's
 * range once, at the length first asked.
 */
MU_TEST(test_dedupe_io_does_not_prefetch_a_retry_again) {
	const uint64_t len = 2 * FK_BS + 1808;	/* 10000 */
	int idx[2];
	struct dedupe_report r;

	fk_copies(idx, 2, len);
	fk.files[idx[1]].nodatasum = true;
	r = fk_dedupe_group(true, idx, 2, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(1, idx[0], 0, 2 * FK_BS, idx + 1, 1));
	mu_check(r.dest_errors == 1);
	mu_check(fk.files[idx[0]].read_bytes == len);
	mu_check(fk.files[idx[1]].read_bytes == len);
	mu_check(fk_all_closed());
}

/*
 * A target that cannot be mapped (no FIEMAP) leaves nothing to compare a
 * destination with: it is queued whatever it shares, no part of the range is
 * taken for a hole, and the map is not asked again for the next one.
 */
MU_TEST(test_plan_member_queues_every_member_when_the_target_cannot_be_mapped) {
	const uint64_t len = 4 * FK_BS + 1000;
	int idx[3];
	_cleanup_(pl_free) struct pl_group g = {0};
	struct member_plan p;
	struct range data;
	OPEN_ONCE(open_files, &fk_io);
	_cleanup_(pl_plan_end) struct group_plan plan = {0};

	fk_reset();
	idx[0] = fk_add(len, 1);
	idx[1] = fk_add(len, 1);
	fk_reflink(idx[1], idx[0]);	/* shares it, but nothing can tell */
	idx[2] = fk_add(len, 1);
	fk.files[idx[0]].fiemap_fails = true;
	pl_fk_group(&g, true, idx, 3, len);
	plan = pl_plan(&open_files, len);

	mu_check(plan_member(&plan, pl_member(&g, 0)).fate == MEMBER_READY);
	plan.target = pl_member(&g, 0);
	for (unsigned int i = 1; i < 3; i++) {
		p = plan_member(&plan, pl_member(&g, i));
		mu_check(p.fate == MEMBER_READY);
		mu_check(pl_stored(&plan, pl_member(&g, i), &p) == 5 * FK_BS);
	}
	mu_check(plan.tgt_mapped && plan.tgt_map == NULL);
	mu_check(range_set_next(&plan.data, 0, &data) && data.start == 0 &&
		 data.end == len);

	pl_plan_end(&plan);
	mu_check(fk_all_closed());
}

/*
 * #191: what is counted as freed is not on the target: a destination whose
 * first half already sits on the target's extent frees only its second half.
 */
MU_TEST(test_dedupe_io_counts_no_storage_the_target_is_on) {
	const uint64_t len = 16 * FK_BS;
	int idx[2];
	struct dedupe_report r;

	fk_copies(idx, 2, len);
	for (uint64_t b = 0; b < 8; b++)
		fk.files[idx[1]].phys[b] = fk.files[idx[0]].phys[b];
	r = fk_dedupe_group(true, idx, 2, len);
	mu_check(r.dest_deduped == 1);
	mu_check(r.reclaimed == 8 * FK_BS);
	mu_check(fk_all_closed());
}

/*
 * What a destination without a map leaves is not known, so none of it is
 * counted; it is deduped all the same.
 */
MU_TEST(test_dedupe_io_counts_nothing_freed_for_an_unmapped_destination) {
	const uint64_t len = 4 * FK_BS;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	fk.files[idx[1]].fiemap_fails = true;
	r = fk_dedupe_group(true, idx, 3, len);
	mu_check(r.dest_deduped == 2);
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(r.reclaimed == len);
	mu_check(fk_all_closed());
}

/*
 * Storage counts once per run, not once per group: groups may overlap (partial
 * mode's do), and the members of two may be on one extent. A pair of reflinked
 * files, one in each group, frees its extent once.
 */
MU_TEST(test_dedupe_io_counts_storage_once_across_groups) {
	const uint64_t len = 4 * FK_BS;
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	int idx[4];
	struct dedupe_batch *b;
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	fk_reflink(idx[3], idx[1]);
	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_group(b, true, 1, idx, 2, len);
	fk_group(b, true, 2, idx + 2, 2, len);
	fk_push_seal(b);
	r = fk_end(&run);
	mu_check(r.groups == 2 && r.dest_deduped == 2);
	mu_check(r.reclaimed == len);

	/* Nor is what one run freed held against the next. */
	fk_copies(idx, 2, len);
	r = fk_dedupe_group(true, idx, 2, len);
	mu_check(r.reclaimed == len);
	mu_check(fk_all_closed());
}

/*
 * Storage a later group's target turns out to be on was not freed, and is
 * taken back. The first group has the more work, so it goes first.
 */
MU_TEST(test_dedupe_io_takes_back_storage_a_later_target_is_on) {
	const uint64_t len = 4 * FK_BS;
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	int idx[5];
	struct dedupe_batch *b;
	struct dedupe_report r;

	fk_copies(idx, 5, len);
	fk_reflink(idx[3], idx[1]);
	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_group(b, true, 1, idx, 3, len);
	fk_group(b, true, 2, idx + 3, 2, len);
	fk_push_seal(b);
	r = fk_end(&run);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 2));
	mu_check(r.dest_deduped == 3);
	mu_check(r.reclaimed == 2 * len);	/* files 2 and 4 */
	mu_check(fk_all_closed());
}

/*
 * One of two reflinked destinations fails, the first or the second: their
 * storage, in two extents, stays in use as far as that one did not get, though
 * the other left it.
 */
MU_TEST(test_dedupe_io_counts_no_storage_a_failed_destination_is_on) {
	const uint64_t round = 32 * FK_MIB, len = 2 * round;
	int idx[3];
	struct dedupe_report r;

	for (unsigned int k = 0; k < 4; k++) {
		unsigned int fail_call = 1 + k / 2, fails = 1 + k % 2;

		fk_two_classes(idx, len);
		for (uint64_t b = 100; b < len / FK_BS; b++)
			fk.files[idx[1]].phys[b] += 1ULL << 40;
		fk_reflink(idx[2], idx[1]);
		fk.files[idx[fails]].fail_call = fail_call;
		fk.files[idx[fails]].fail_errno = EIO;
		r = fk_dedupe_group(false, idx, 3, len);
		mu_check(r.dest_deduped == 1 && r.dest_errors == 1);
		mu_check(r.reclaimed == (fail_call - 1) * round);
		mu_check(fk_all_closed());
	}
}

/*
 * The same for a later group's destination that is on such storage and fails.
 */
MU_TEST(test_dedupe_io_takes_back_storage_a_failed_member_kept) {
	const uint64_t len = 4 * FK_BS;
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	int idx[5];
	struct dedupe_batch *b;
	struct dedupe_report r;

	fk_copies(idx, 5, len);
	fk_reflink(idx[4], idx[1]);
	fk.files[idx[4]].fail_call = 1;
	fk.files[idx[4]].fail_errno = EIO;
	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_group(b, true, 1, idx, 3, len);
	fk_group(b, true, 2, idx + 3, 2, len);
	fk_push_seal(b);
	r = fk_end(&run);
	mu_check(r.dest_deduped == 2 && r.dest_errors == 1);
	mu_check(r.reclaimed == len);	/* file 2 */
	mu_check(fk_all_closed());
}

/* Whether pl_env counts all (or, for !all, any) of file i's `len` bytes that
 * were at `was` as freed. */
static bool pl_is_freed(uint64_t was, uint64_t len, bool all)
{
	struct range r;

	if (!range_set_next(&pl_env.freed, was, &r))
		return false;
	return all ? r.start <= was && r.end >= was + len : r.start < was + len;
}

enum af_moves { AF_NOBODY, AF_DEST, AF_DEST_AMID_OTHERS, AF_TARGET_THEN_DEST,
		AF_CASES };

/* A target, a destination that is shared and one that fails, while `moves`. */
static void af_run(enum af_moves moves)
{
	const uint64_t len = 4 * FK_BS;
	int idx[3];
	_cleanup_(pl_free) struct pl_group g = {0};
	OPEN_ONCE(open_files, &fk_io);
	_cleanup_(pl_plan_end) struct group_plan plan = {0};
	struct pscan_thread slot = {0};
	struct group_progress gp = { .slot = &slot, .work = 2 * len };
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;
	struct extent *next;
	uint64_t was[3], changes;
	struct fk_file *target, *failing;
	unsigned int maps;

	fk_copies(idx, 3, len);
	for (int i = 0; i < 3; i++)
		was[i] = fk.files[idx[i]].phys[0];
	target = &fk.files[idx[0]];
	failing = &fk.files[idx[2]];
	failing->fail_call = 1;
	failing->fail_errno = EIO;
	pl_fk_group(&g, true, idx, 3, len);
	plan = pl_plan(&open_files, len);
	next = pl_member(&g, 0);
	plan.target = elect_target(&plan, g.dext, &next, &gp);
	ctxt = new_batch(&plan, g.dext->de_num_dupes, &gp);
	mu_check(ctxt != NULL);
	mu_check(fill_batch(&plan, ctxt, g.dext, &next, &gp) == 0);
	mu_check(plan.nr_dests == 2);

	if (moves == AF_DEST || moves == AF_DEST_AMID_OTHERS)
		fk_leave(failing);
	target->busy = moves == AF_DEST_AMID_OTHERS;
	if (moves == AF_TARGET_THEN_DEST) {
		fk_leave(target);
		failing->leave_at = failing->maps + 2;	/* count, then read */
	}
	maps = target->maps;
	changes = pl_env.freed_changes;
	run_batch(&plan, ctxt, g.dext);

	/* The look at where the files are now is for this case only. */
	mu_check((target->maps == maps) == (moves == AF_NOBODY));
	/* Each look maps it once, in two calls. */
	mu_check(moves != AF_DEST_AMID_OTHERS ||
		 target->maps == maps + 2 * MAX_HELD_LOOKS);
	mu_check(pl_env.freed_changes > changes);
	mu_check(fk_same_storage(idx[1], idx[0], len));
	/* Free is what they left, and nothing that they are on. */
	mu_check(pl_is_freed(was[1], len, true));
	mu_check(pl_is_freed(was[0], len, true) ==
		   (moves == AF_TARGET_THEN_DEST));
	mu_check(pl_is_freed(was[2], len, true) == (moves != AF_NOBODY));
	for (int i = 0; i < 3; i++)
		mu_check(!pl_is_freed(fk.files[idx[i]].phys[0], len, false));
}

/*
 * Another thread's group moves this one's files too (partial mode's groups
 * overlap), while the kernel compares: the maps made before name storage they
 * have left. Either a destination that fails is moved, or the target, and then
 * that destination while the maps are read again, right after its own. Batches
 * that end elsewhere all the time do not have them read without end: 22 times,
 * most of a run's time, for one large group beside thousands of small ones.
 */
MU_TEST(test_account_freed_follows_files_another_batch_moved) {
	for (int m = 0; m < AF_CASES; m++) {
		af_run(m);
		mu_check(fk_all_closed());
	}
}

/*
 * The target shrinks after it was planned, by less than a block: both ends of
 * the range are no longer at EOF, so the kernel leaves the partial block out,
 * and still says it did all of it. What was not shared is not counted, and with
 * nothing shared at all the group is tried again. (The third fstat() is the
 * first after the open's and the planner's.)
 */
MU_TEST(test_dedupe_io_counts_no_tail_a_shrunk_target_lost) {
	const uint64_t small = 3000, len = 2 * FK_BS + 1808;
	int idx[2];
	struct dedupe_report r;

	fk_copies(idx, 2, small);
	fk.files[idx[0]].shrink_at = 3;
	fk.files[idx[0]].shrink_to = small - 1000;
	r = fk_dedupe_group(true, idx, 2, small);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, small - 1000, idx + 1, 1));
	mu_check(!fk_same_storage(idx[1], idx[0], FK_BS));
	mu_check(r.reclaimed == 0);
	mu_check(r.dest_deduped == 0 && r.dest_errors == 0);
	mu_check(r.dest_changed == 1);
	mu_check(rs_retries_are(idx, 2));
	mu_assert_int_eq(1, rs.ngone);
	mu_assert_string_eq("/fk/0", rs.gone[0]);

	fk_copies(idx, 2, len);
	fk.files[idx[0]].shrink_at = 3;
	fk.files[idx[0]].shrink_to = len - 1000;
	r = fk_dedupe_group(true, idx, 2, len);
	mu_check(r.reclaimed == 2 * FK_BS);
	mu_check(r.dest_deduped == 1 && r.dest_changed == 0);
	mu_check(fk_all_closed());
}

/*
 * Copies of a last block, one of which changed its size within that block since
 * the scan. The kernel shares nothing with that one, nor says so, and with its
 * row kept the group came back on every run that did not look at the tree. It
 * is dropped, target or not, and the others are deduped with each other.
 */
MU_TEST(test_dedupe_io_drops_a_file_that_changed_within_its_last_block) {
	const uint64_t size = 3000;
	const int by[] = { -400, 400 };
	int idx[3];

	for (unsigned int k = 0; k < 6; k++) {
		unsigned int c = k / 2;
		int left[2] = { c == 0, c == 2 ? 1 : 2 };
		struct dedupe_report r;

		fk_copies(idx, 3, size);
		fk.files[idx[c]].size += by[k % 2];
		r = fk_dedupe_group(false, idx, 3, FK_BS);
		mu_assert_int_eq(1, fk.ncalls);
		mu_check(fk_call_is(0, idx[left[0]], 0, size, idx + left[1], 1));
		mu_check(fk_same_storage(idx[left[1]], idx[left[0]], FK_BS));
		mu_check(r.dest_deduped == 1 && r.dest_changed == 1);
		mu_check(r.reclaimed == FK_BS);
		mu_assert_int_eq(1, rs.ngone);
		mu_assert_string_eq(fk.files[idx[c]].path, rs.gone[0]);
		mu_check(fk_all_closed());
	}
}

/*
 * A destination that nothing is shared with, and no error, is not a reason to
 * try the group again on every run: only a changed target is, once its row is
 * gone. One that changed itself (after it was planned) loses its row too.
 */
MU_TEST(test_dedupe_io_does_not_retry_what_the_next_run_cannot_change) {
	const uint64_t size = 3000;
	int idx[3];
	struct dedupe_report r;
	_cleanup_(pl_free) struct pl_group g = {0};
	OPEN_ONCE(open_files, &fk_io);
	_cleanup_(pl_plan_end) struct group_plan plan = {0};
	struct pscan_thread slot = {0};
	struct group_progress gp = { .slot = &slot, .work = 2 * FK_BS };
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;
	struct extent *next;

	fk_copies(idx, 3, size);
	fk.files[idx[1]].takes_none = true;
	r = fk_dedupe_group(true, idx, 3, size);
	mu_check(r.dest_deduped == 1 && r.dest_changed == 1);
	mu_check(r.dest_errors == 0 && r.reclaimed == FK_BS);
	mu_assert_int_eq(0, rs.ngone);
	mu_assert_int_eq(0, rs.retry_calls);
	mu_check(fk_all_closed());

	fk_copies(idx, 2, size);
	pl_fk_group(&g, false, idx, 2, FK_BS);
	plan = pl_plan(&open_files, FK_BS);
	next = pl_member(&g, 0);
	plan.target = elect_target(&plan, g.dext, &next, &gp);
	ctxt = new_batch(&plan, g.dext->de_num_dupes, &gp);
	mu_check(ctxt != NULL);
	mu_check(fill_batch(&plan, ctxt, g.dext, &next, &gp) == 0);
	fk.files[idx[1]].size += 100;
	run_batch(&plan, ctxt, g.dext);
	mu_check(!fk_same_storage(idx[1], idx[0], FK_BS));
	mu_assert_int_eq(1, rs.ngone);
	mu_assert_string_eq("/fk/1", rs.gone[0]);
	mu_check(!plan.retry_all);
}

/*
 * A target that now ends before the range, or just at its start, has nothing to
 * ask about; the kernel would refuse the whole call.
 */
MU_TEST(test_dedupe_io_asks_nothing_past_the_end_of_a_shrunk_target) {
	const uint64_t len = 2 * FK_BS, at[2] = { 4, 7 };
	int idx[2];

	for (uint64_t left = 3; left <= 4; left++) {
		_cleanup_(rd_run_cleanup) struct rd_run run = {0};
		struct dedupe_batch *b;
		struct dedupe_report r;

		fk_copies(idx, 2, 10 * FK_BS);
		fk.files[idx[0]].shrink_at = 3;
		fk.files[idx[0]].shrink_to = left * FK_BS;
		fk_begin(&run);
		b = dedupe_begin_batch(&rd_phase, 1);
		fk_pair_at(b, idx, at, len);
		fk_push_seal(b);
		r = fk_end(&run);
		mu_assert_int_eq(0, fk.ncalls);
		mu_check(r.dest_changed == 1 && r.dest_errors == 0);
		mu_check(r.dest_deduped == 0 && r.reclaimed == 0);
		mu_check(rs_retries_are(idx, 2));
		mu_check(fk_all_closed());
	}
}

/*
 * A hole in the target and in every destination is neither asked about nor
 * read, however long: each call covers one stretch of data. What a hole faces
 * anywhere is asked. A second run finds it all shared.
 */
MU_TEST(test_dedupe_io_passes_over_a_hole_of_all_files) {
	const uint64_t blocks = 100 * FK_MIB / FK_BS, len = blocks * FK_BS;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	for (int i = 0; i < 3; i++) {
		fk_punch(idx[i], 0, 5);
		fk_punch(idx[i], 6, blocks - 8);
	}
	/* One of them has zeros on disk for a part of the hole. */
	fk.files[idx[2]].phys[1000] = 1ULL << 40;
	r = fk_dedupe_group(true, idx, 3, len);

	mu_assert_int_eq(3, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 5 * FK_BS, FK_BS, idx + 1, 2));
	mu_check(fk_call_is(1, idx[0], 1000 * FK_BS, FK_BS, idx + 1, 2));
	mu_check(fk_call_is(2, idx[0], len - 2 * FK_BS, 2 * FK_BS, idx + 1, 2));
	for (int i = 0; i < 3; i++)
		mu_check(fk.files[idx[i]].read_bytes == 4 * FK_BS);
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(fk_same_storage(idx[2], idx[0], len));
	mu_check(r.dest_deduped == 2 && r.dest_errors == 0);
	mu_check(r.reclaimed == 2 * 3 * FK_BS + FK_BS);

	r = fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(3, fk.ncalls);
	mu_check(r.dest_already_shared == 2 && r.reclaimed == 0);
	mu_check(fk_all_closed());
}

/* A hole of every destination that faces zeros the target has on disk is asked
 * about: passed over, it never comes to share them, and no run is the last. */
MU_TEST(test_dedupe_io_asks_about_a_hole_the_target_has_data_for) {
	const uint64_t len = 8 * FK_BS;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	fk_zero(idx[0], 0, 8);
	fk_punch(idx[1], 0, 8);
	fk_punch(idx[2], 0, 8);
	r = fk_dedupe_group(true, idx, 3, len);
	mu_check(r.dest_deduped == 2 && r.reclaimed == 0);
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(fk_same_storage(idx[2], idx[0], len));
	mu_check(fk_all_closed());
}

/*
 * The same for ranges inside their files, each at an offset of its own: the
 * maps are read, the holes found and the storage counted from where each begins.
 */
MU_TEST(test_dedupe_io_finds_holes_and_storage_inside_the_files) {
	const uint64_t blocks = 200, len = blocks * FK_BS, size = 2 * len;
	const uint64_t at[2] = { 4, 7 };
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *b;
	struct dedupe_report r;
	int idx[2];

	fk_copies(idx, 2, size);
	for (int i = 0; i < 2; i++) {
		fk.files[idx[i]].tok[at[i]] = 77;
		fk.files[idx[i]].tok[at[i] + blocks - 1] = 78;
		fk_punch(idx[i], at[i] + 1, blocks - 2);
	}
	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_pair_at(b, idx, at, len);
	fk_push_seal(b);
	r = fk_end(&run);

	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk.calls[0].src_off == 4 * FK_BS && fk.calls[0].len == FK_BS);
	mu_check(fk.calls[0].dest_off[0] == 7 * FK_BS);
	mu_check(fk.calls[1].src_off == 203 * FK_BS &&
		 fk.calls[1].len == FK_BS);
	mu_check(fk.calls[1].dest_off[0] == 206 * FK_BS);
	mu_check(r.dest_deduped == 1);
	mu_check(r.reclaimed == 2 * FK_BS);
	mu_check(fk_all_closed());
}

/*
 * A target that is all hole, beside a file of zeros and another hole. The
 * zeros go to the hole and are freed; the holes hold nothing and are left
 * alone. The second run has nothing to do: it reported the whole length again,
 * and so did every one after it.
 */
MU_TEST(test_dedupe_io_dedupes_zeros_against_an_all_hole_target) {
	const uint64_t blocks = 16, len = blocks * FK_BS;
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	fk_punch(idx[0], 0, blocks);
	fk_zero(idx[1], 0, blocks);
	fk_punch(idx[2], 0, blocks);
	r = fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 1));
	mu_check(r.dest_already_shared == 1 && r.dest_deduped == 1);
	mu_check(r.reclaimed == len);

	r = fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.dest_already_shared == 2 && r.reclaimed == 0);
	mu_check(fk_all_closed());
}

/*
 * #477: the target's first block is inline, which the kernel cannot share: it
 * gives a destination a new block each time. So one that has it inline too is
 * asked for the rest only, and one that differs in nothing else is done. One on
 * a block apart gets a new one: that can be all a file still maps of a longer
 * extent, which it keeps on disk (6 MiB of 605 came free). The block is not
 * counted as freed. The next run, which knows nothing of this one, finds
 * nothing to do.
 */
MU_TEST(test_dedupe_io_leaves_out_the_targets_inline_data) {
	const uint64_t len = 8 * FK_BS;
	uint64_t apart, moved;
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	fk_inline(idx[0]);
	fk_inline(idx[1]);
	apart = fk.files[idx[2]].phys[0] = 1ULL << 40;
	fk_reflink(idx[3], idx[0]);
	fk.files[idx[3]].phys[0] = 1ULL << 41;

	r = fk_dedupe_group(true, idx, 4, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, FK_BS, idx + 2, 1));
	mu_check(fk_call_is(1, idx[0], FK_BS, len - FK_BS, idx + 1, 2));
	for (int i = 1; i < 4; i++)
		mu_check(!memcmp(fk.files[idx[i]].phys + 1,
				 fk.files[idx[0]].phys + 1, 7 * sizeof(apart)));
	mu_check(fk.files[idx[1]].phys[0] == FK_INLINE);
	moved = fk.files[idx[2]].phys[0];
	mu_check(moved != apart && moved != FK_INLINE);
	mu_check(fk.files[idx[3]].phys[0] == 1ULL << 41);
	mu_check(r.dest_deduped == 2 && r.dest_already_shared == 1);
	mu_check(r.dest_errors == 0 && r.dest_changed == 0);
	mu_check(r.reclaimed == 2 * (len - FK_BS));
	mu_assert_int_eq(0, rs.retry_calls);

	r = fk_dedupe_group(true, idx, 4, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk.files[idx[2]].phys[0] == moved);
	mu_check(r.dest_deduped == 0 && r.dest_already_shared == 3);
	mu_check(r.dest_errors == 0 && r.reclaimed == 0);
	mu_assert_int_eq(0, rs.retry_calls);
	mu_check(fk_all_closed());
}

/*
 * A destination whose first block is part of a longer extent is asked for it
 * too: left there, it kept all of that extent on disk (0 of 320 MiB came free).
 * Once: it has a block of its own then. What that takes is not free, so it is
 * not counted. One beside it that needs the rest only joins behind the block.
 */
MU_TEST(test_dedupe_io_takes_the_first_block_off_a_longer_extent) {
	const uint64_t len = 8 * FK_BS;
	uint64_t was;
	int idx[3], both[2];
	struct dedupe_report r;

	fk_copies(idx, 3, len);
	both[0] = idx[2];
	both[1] = idx[1];
	fk_inline(idx[0]);
	fk_inline(idx[2]);
	was = fk.files[idx[1]].phys[0];
	r = fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, FK_BS, idx + 1, 1));
	mu_check(fk_call_is(1, idx[0], FK_BS, len - FK_BS, both, 2));
	mu_check(fk.files[idx[1]].phys[0] != was);
	mu_check(fk.files[idx[2]].phys[0] == FK_INLINE);
	mu_check(r.dest_deduped == 2);
	mu_check(r.reclaimed == 2 * (len - FK_BS));

	r = fk_dedupe_group(true, idx, 3, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(r.dest_already_shared == 2 && r.reclaimed == 0);
	mu_check(fk_all_closed());
}

/* Inline data of a destination does move to the target's block, and stays
 * there. It is not on disk as data, so it is not counted. */
MU_TEST(test_dedupe_io_dedupes_inline_data_of_a_destination) {
	const uint64_t len = 8 * FK_BS;
	int idx[2];
	struct dedupe_report r;

	fk_copies(idx, 2, len);
	fk_inline(idx[1]);
	r = fk_dedupe_group(true, idx, 2, len);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 1));
	mu_check(fk_same_storage(idx[0], idx[1], len));
	mu_check(r.dest_deduped == 1);
	mu_check(r.reclaimed == len - FK_BS);

	r = fk_dedupe_group(true, idx, 2, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.dest_already_shared == 1 && r.reclaimed == 0);
	mu_check(fk_all_closed());
}

/*
 * It is not worth a dedupe alone: it frees no data. A run with a fresh hashfile
 * can elect the copy that got a block of its own when the inline one was the
 * target, and that settled pair was deduped again.
 */
MU_TEST(test_dedupe_io_leaves_inline_data_of_a_copy_that_shares_the_rest) {
	const uint64_t len = 8 * FK_BS;
	int idx[2], swapped[2];
	struct dedupe_report r;

	fk_copies(idx, 2, len);
	fk_inline(idx[0]);
	r = fk_dedupe_group(true, idx, 2, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.dest_deduped == 1);

	swapped[0] = idx[1];
	swapped[1] = idx[0];
	r = fk_dedupe_group(true, swapped, 2, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk.files[idx[0]].phys[0] == FK_INLINE);
	mu_check(r.dest_already_shared == 1 && r.dest_deduped == 0);
	mu_check(fk_all_closed());
}

/*
 * Behind the inline block can be less than a block: that decides, though a
 * check of whole blocks leaves it out. And nothing: then there is nothing to do.
 */
MU_TEST(test_dedupe_io_dedupes_a_tail_behind_inline_data) {
	const uint64_t len = FK_BS + 100;
	int idx[2];
	struct dedupe_report r;

	fk_copies(idx, 2, len);
	fk_inline(idx[0]);
	fk_inline(idx[1]);
	r = fk_dedupe_group(true, idx, 2, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], FK_BS, 100, idx + 1, 1));
	mu_check(r.dest_deduped == 1 && r.reclaimed == FK_BS);
	r = fk_dedupe_group(true, idx, 2, len);
	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.dest_already_shared == 1 && r.reclaimed == 0);

	fk_copies(idx, 2, 100);
	fk_inline(idx[0]);
	r = fk_dedupe_group(true, idx, 2, 100);
	mu_assert_int_eq(0, fk.ncalls);
	mu_check(r.dest_already_shared == 1 && r.dest_deduped == 0);
	mu_check(r.dest_errors == 0 && r.dest_changed == 0);
	mu_check(fk_all_closed());
}

/* A member refused in an earlier run is asked for the first block behind the
 * target's inline data: that one it could take on every run. */
MU_TEST(test_dedupe_io_asks_a_refused_member_behind_inline_data) {
	const uint64_t len = 8 * FK_BS;
	int idx[2];
	struct dedupe_report r;

	fk_copies(idx, 2, len);
	fk_inline(idx[0]);
	fk_inline(idx[1]);
	fk.files[idx[1]].refused = true;
	r = fk_dedupe_group(true, idx, 2, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], FK_BS, FK_BS, idx + 1, 1));
	mu_check(fk_call_is(1, idx[0], FK_BS, len - FK_BS, idx + 1, 1));
	mu_check(fk.files[idx[1]].phys[0] == FK_INLINE);
	mu_check(r.dest_deduped == 1);
	mu_check(r.reclaimed == len - FK_BS);
	mu_check(fk_all_closed());
}

/* A piece of storage cut to a part of the range: never to nothing, of which a
 * compressed extent would still hold all. */
MU_TEST(test_piece_within_cuts_a_piece_to_a_part) {
	const struct storage_piece piece = { .off = 10, .addr = 1000, .len = 20 };
	const struct {
		uint64_t from, to;
		bool any;
		struct storage_piece want;
	} cases[] = {
		{ 0, UINT64_MAX, true, { 10, 1000, 20 } },
		{ 0, 10, false, {0} },
		{ 0, 11, true, { 10, 1000, 1 } },
		{ 15, 25, true, { 15, 1005, 10 } },
		{ 15, 15, false, {0} },
		{ 25, 15, false, {0} },
		{ 29, UINT64_MAX, true, { 29, 1019, 1 } },
		{ 30, UINT64_MAX, false, {0} },
		{ 31, UINT64_MAX, false, {0} },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct storage_piece *w = &cases[i].want;
		struct storage_piece p = piece;
		bool any = piece_within(&p, cases[i].from, cases[i].to);

		mu_assert_int_eq((int)(i * 2 + cases[i].any), (int)(i * 2 + any));
		mu_check(!any || (p.off == w->off && p.addr == w->addr &&
				  p.len == w->len));
	}
}

/*
 * The holes of a batch are its own: what a destination of the one before had
 * data in is passed over again.
 */
MU_TEST(test_dedupe_io_finds_the_holes_of_each_batch) {
	enum { N = FK_PER_CALL + 2 };
	const uint64_t len = 16 * FK_BS;
	int idx[N];
	struct dedupe_report r;

	fk_copies(idx, N, len);
	for (int i = 0; i < N; i++) {
		uint64_t at = i == N - 1 ? 9 : 2, phys = fk.files[i].phys[at];

		fk_punch(idx[i], 0, 16);
		if (i)
			fk.files[i].phys[at] = phys;
	}
	r = fk_dedupe_group(true, idx, N, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, 0, 2 * FK_BS, FK_BS, idx + 1, FK_PER_CALL));
	mu_check(fk_call_is(1, 0, 9 * FK_BS, FK_BS, idx + N - 1, 1));
	mu_check(r.reclaimed == (N - 1) * FK_BS);
	mu_check(fk_all_closed());
}

/*
 * A batch ends early when its destinations' extents are too many to keep; the
 * rest go in the next one, and the count is what it was.
 */
MU_TEST(test_dedupe_io_ends_a_batch_of_fragmented_files_early) {
	const uint64_t blocks = BATCH_MAX_PIECES / 2 + 1, len = blocks * FK_BS;
	int idx[4];
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	for (int i = 1; i < 4; i++)
		for (uint64_t b = 0; b < blocks; b++)
			fk.files[idx[i]].phys[b] = (i * 4 * blocks + 2 * b) * FK_BS;
	r = fk_dedupe_group(true, idx, 4, len);
	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 2));
	mu_check(fk_call_is(1, idx[0], 0, len, idx + 3, 1));
	mu_check(r.reclaimed == 3 * len);
	mu_check(fk_all_closed());
}

/*
 * The rounds of a request whose data is in two places: each starts where data
 * does and ends no later, the ticks count the holes passed, so they add up to
 * the request, and what is shared ends with the data.
 */
MU_TEST(test_dedupe_round_next_passes_over_holes) {
	const uint64_t unit = SHORT_HOLE, len = 10 * unit;
	_cleanup_(ri_file_end) struct filerec *t =
		filerec_new("/ri/t", 92000, len);
	_cleanup_(ri_file_end) struct filerec *d =
		filerec_new("/ri/d", 92001, 2 * len);
	_cleanup_(range_set_free) struct range_set data = {0};
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;

	t->fd = 7;
	d->fd = 8;
	range_set_add(&data, 2 * unit, 3 * unit);
	range_set_add(&data, 6 * unit, 8 * unit);
	ctxt = ri_request(t, d, 3, 2, len);
	ctxt->data = &data;
	skip_leading_hole(ctxt);
	mu_assert_int_eq(1, ri_nticks);
	mu_check(ri_ticks[0] == 2 * 2 * unit);

	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, 2 * unit, unit, 2, 2 * unit));
	ri_answer(ctxt, unit, 0);
	dedupe_round_done(ctxt);
	mu_check(ri_ticks[1] == 2 * 4 * unit);

	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, 6 * unit, 2 * unit, 2, 6 * unit));
	ri_answer_one(ctxt, 0, 2 * unit);
	ri_answer_one(ctxt, 1, unit);
	dedupe_round_done(ctxt);
	mu_check(ri_ticks[2] == (4 + 1) * unit);

	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, 7 * unit, unit, 1, len + 7 * unit));
	ri_answer(ctxt, unit, 0);
	dedupe_round_done(ctxt);
	mu_check(ri_ticks[3] == 3 * unit);

	mu_check(!dedupe_round_next(ctxt));
	mu_check(ri_result_is(ctxt, 0, 8 * unit, d));
	mu_check(ri_result_is(ctxt, 0, 8 * unit, d));
}

/* A source that shrank to before where a destination starts: nothing is asked,
 * and the place does not move back, which ticked nearly 2^64 bytes. */
MU_TEST(test_dedupe_round_next_starts_past_a_shrunk_source) {
	_cleanup_(ri_file_end) struct filerec *t =
		filerec_new("/ri/t", 92000, 4 * FK_BS);
	_cleanup_(ri_file_end) struct filerec *d =
		filerec_new("/ri/d", 92001, 4 * FK_BS);
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;
	_cleanup_(range_set_free) struct range_set data = {0};

	t->fd = 7;
	d->fd = 8;
	range_set_add(&data, 2 * FK_BS, 4 * FK_BS);
	ctxt = ri_request(t, d, 2, 0, 4 * FK_BS);
	ctxt->data = &data;
	add_extent_to_dedupe(ctxt, 0, FK_BS, d, d);
	ctxt->orig_len = 100;
	skip_leading_hole(ctxt);
	mu_check(!dedupe_round_next(ctxt));
	mu_assert_int_eq(0, ri_nticks);
	mu_check(ri_result_is(ctxt, 0, 0, d));
}

/*
 * A hole shorter than SHORT_HOLE is asked about with the data around it, one as
 * long is not; and a round ends at 32 MiB, whatever comes together.
 */
MU_TEST(test_dedupe_round_next_takes_short_holes_along) {
	const uint64_t round = 32 * FK_MIB, len = 2 * round;
	_cleanup_(ri_file_end) struct filerec *t =
		filerec_new("/ri/t", 92000, len);
	_cleanup_(ri_file_end) struct filerec *d =
		filerec_new("/ri/d", 92001, len);
	_cleanup_(range_set_free) struct range_set data = {0};
	_cleanup_(dedupe_ctxt_end) struct dedupe_ctxt *ctxt = NULL;
	const uint64_t second = 3 * FK_BS + SHORT_HOLE;

	t->fd = 7;
	d->fd = 8;
	range_set_add(&data, 0, FK_BS);
	range_set_add(&data, 2 * FK_BS, 3 * FK_BS);
	for (uint64_t at = second; at < len; at += SHORT_HOLE)
		range_set_add(&data, at, at + FK_BS);
	ctxt = ri_request(t, d, 2, 1, len);
	ctxt->data = &data;

	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, 0, 3 * FK_BS, 1, 0));
	ri_answer(ctxt, 3 * FK_BS, 0);
	dedupe_round_done(ctxt);
	mu_check(dedupe_round_next(ctxt));
	mu_check(ri_call_is(ctxt, second, round, 1, second));
}

/*
 * A group's work is its length times the copies, up to PDEDUPE_GROUP_WORK_MAX,
 * also where that product passes 2^64. A group of several PiB of sparse files
 * aborted the run. Its rounds count for no more than that.
 */
MU_TEST(test_a_groups_work_has_a_limit) {
	struct pscan_thread *slot = calloc(1, sizeof(*slot));
	struct group_progress gp = { .slot = slot, .work = 10 };
	struct dupe_extents d = { .de_len = 1ULL << 40, .de_num_dupes = 4 };

	mu_check(slot != NULL);
	mu_check(dext_work(&d) == 3ULL << 40);
	d.de_len = 1ULL << 50;
	mu_check(dext_work(&d) == 1ULL << 50);
	d.de_len = 1ULL << 62;
	d.de_num_dupes = 5;	/* 2^64: 0 */
	mu_check(dext_work(&d) == 1ULL << 50);

	group_tick(&gp, 8);
	mu_check(gp.ticked == 8 && slot->file_scanned_bytes == 8);
	group_tick(&gp, 8);
	mu_check(gp.ticked == 10 && slot->file_scanned_bytes == 10);
	free(slot);
}

/*
 * Under -v each skip says why, naming the member and, for a changed one, its
 * size then and now; the call names the group. A member that
 * changed since the scan is "changed" even when it still shares the target's
 * storage: the size check decides before any map is read.
 */
MU_TEST(test_dedupe_io_reports_each_skip_under_verbose) {
	const uint64_t len = 4 * FK_BS;
	int saved_verbose = verbose;
	int t, denied, changed, shared, good;
	struct dedupe_report r;

	fk_reset();
	t = fk_add(len, 1);
	denied = fk_add(len, 1);
	changed = fk_add(len + FK_BS, 1);
	fk_reflink(changed, t);
	shared = fk_add(len, 1);
	fk_reflink(shared, t);
	good = fk_add(len, 1);
	fk.files[denied].open_fail_from = 1;
	fk.files[denied].open_errno = EACCES;
	verbose = 1;
	r = fk_dedupe_group(true, (int[]){ t, denied, changed, shared, good },
			    5, len);
	verbose = saved_verbose;

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, t, 0, len, (int[]){ good }, 1));
	mu_check(r.dest_errors == 1);
	mu_check(r.dest_changed == 1);
	mu_check(r.dest_already_shared == 1);
	mu_check(strstr(rd_log, "/fk/1: Skipping dedupe.\n") != NULL);
	mu_check(strstr(rd_log, "/fk/2: size changed since the scan (from 16384 "
			"to 20480 bytes). Skipped") != NULL);
	mu_check(strstr(rd_log, " /fk/3 already shares the target's extents; "
			"skipping.\n") != NULL);
	mu_check(strstr(rd_log, "Dedupe 1 extents (id: 0100") != NULL);
	mu_check(fk_all_closed());
}

/*
 * #362: --debug names the files of each FIDEDUPERANGE round, and the target
 * of a request clamped to its size, escaped like every other printed name.
 * They went out raw: the name sat in `file ? file->filename : "(null)"` and
 * at the end of `ctxt->ioctl_file->filename`, two shapes lint-escape did not
 * see. An extent's length is fiemap's, rounded up to a block, so it passes
 * EOF and the request is clamped.
 */
MU_TEST(test_dedupe_io_debug_output_escapes_names) {
	const uint64_t size = 3 * FK_BS - 100;
	int saved_debug = debug;
	int idx[2];

	fk_copies(idx, 2, size);
	snprintf(fk.files[idx[0]].path, sizeof(fk.files[0].path),
		 "/fk/\x1b[2J0");
	snprintf(fk.files[idx[1]].path, sizeof(fk.files[0].path), "/fk/\r1");
	debug = 1;
	fk_dedupe_group(false, idx, 2, 3 * FK_BS);
	debug = saved_debug;

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, size, idx + 1, 1));
	mu_check(fk_same_storage(idx[1], idx[0], size));
	mu_check(strstr(rd_log, "Clamping dedupe length for \"/fk/\\x1b[2J0\"")
		 != NULL);
	mu_check(strstr(rd_log, "ioctl_file: \"/fk/\\x1b[2J0\"\n") != NULL);
	mu_check(strstr(rd_log, "info[0]: name: \"/fk/\\r1\", ") != NULL);
	mu_check(rd_log_len < sizeof(rd_log) - 1);	/* all of it, uncut */
	mu_check(strchr(rd_log, '\x1b') == NULL);
	mu_check(strchr(rd_log, '\r') == NULL);
	mu_check(fk_all_closed());
}

/*
 * --debug names the file each destination of a call is in. A request waiting
 * for a later call keeps its index of an earlier one, and was named instead:
 * here /fk/1, first in the first call, got further than /fk/2, which the second
 * call asks alone.
 */
MU_TEST(test_dedupe_io_debug_output_names_the_files_of_the_call) {
	const uint64_t len = 8 * FK_BS;
	int saved_debug = debug;
	int idx[3];

	fk_copies(idx, 3, len);
	fk.files[idx[1]].call_max = 4 * FK_BS;
	fk.files[idx[2]].call_max = 2 * FK_BS;
	debug = 1;
	fk_dedupe_group(true, idx, 3, len);
	debug = saved_debug;

	mu_check(fk_call_is(1, idx[0], 2 * FK_BS, 2 * FK_BS, idx + 2, 1));
	mu_check(strstr(rd_log, "logical_offset: 8192, length: 8192, "
			"dest_count: 1\n(dedupe) info[0]: name: \"/fk/2\"")
		 != NULL);
	mu_check(fk_all_closed());
}

/*
 * What the workers report for the hashfile (step 4.5), through the recording
 * sink rs. A whole-file group drops every member's extent hashes, whether or
 * not it was deduped: the kernel may have remapped them. The worker's line
 * says "wait lock" until the sink holds the lock and "commit" from then on.
 */
MU_TEST(test_dedupe_sink_drops_every_whole_file_members_hashes) {
	int idx[3];
	struct dedupe_report r;

	fk_copies(idx, 3, 2 * FK_BS);
	fk.files[idx[1]].fail_call = 1;		/* this one is not deduped */
	fk.files[idx[1]].fail_errno = EIO;
	r = fk_dedupe_group(true, idx, 3, 2 * FK_BS);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(r.dest_errors == 1);
	mu_assert_int_eq(1, rs.ngroups);
	mu_check(rs.groups[0].whole_file);
	mu_assert_int_eq(3, rs.groups[0].n);
	for (unsigned int i = 0; i < 3; i++)
		mu_check(rs.groups[0].rows[i].fileid == FK_FILEID + idx[i]);
	mu_assert_int_eq(0, rs.ngone);
	mu_check(rs.groups[0].before == thread_waiting_lock);
	mu_check(rs.groups[0].after == thread_committing);
	mu_check(fk_all_closed());
}

/* Row `i` of the group reported is to be dropped, kept, ... */
static bool rs_hashes_are(unsigned int i, enum dedupe_sink_hashes hashes)
{
	return i < rs.groups[0].n && rs.groups[0].rows[i].hashes == hashes;
}

/* It comes with the layout of a file with one extent of `len` at `poff`. */
static bool rs_layout_is(unsigned int i, uint64_t poff, uint64_t len)
{
	unsigned char digest[DIGEST_LEN];
	struct running_checksum c;

	running_checksum_init(&c);
	layout_digest_add(&c, 0, poff, len);
	running_checksum_digest(&c, digest);
	return !memcmp(digest, rs.groups[0].rows[i].layout, DIGEST_LEN);
}

/*
 * The extent hashes of a whole-file group's target may stay, and those of the
 * first member found on its storage that is worth it: nothing moved either. A
 * member that was moved or that failed says nothing of the sort, and an extent
 * group's rows are updated, not kept.
 */
MU_TEST(test_dedupe_sink_is_told_whose_hashes_may_stay) {
	const uint64_t len = 2 * FK_BS;
	uint64_t poff;
	int idx[6];

	fk_copies(idx, 6, len);
	for (int i = 2; i < 5; i++)
		fk_reflink(idx[i], idx[0]);
	for (int i = 0; i < 6; i++)
		fk.files[idx[i]].may_keep = i != 2;
	fk.files[idx[5]].fail_call = 1;
	fk.files[idx[5]].fail_errno = EIO;
	poff = fk.files[idx[0]].phys[0];
	fk_dedupe_group(true, idx, 6, len);
	mu_assert_int_eq(1, rs.ngroups);
	mu_check(rs_hashes_are(0, SINK_HASHES_KEEP));
	mu_check(rs_layout_is(0, poff, len));
	mu_check(rs_hashes_are(1, SINK_HASHES_DROP));		/* moved */
	mu_check(rs_hashes_are(2, SINK_HASHES_DROP));		/* a snapshot */
	mu_check(rs_hashes_are(3, SINK_HASHES_KEEP_ONE));
	mu_check(rs_layout_is(3, poff, len));
	mu_check(rs_hashes_are(4, SINK_HASHES_DROP));		/* one is enough */
	mu_check(rs_hashes_are(5, SINK_HASHES_DROP));		/* failed */

	fk_copies(idx, 3, len);
	fk_reflink(idx[2], idx[0]);
	fk.files[idx[2]].may_keep = true;
	fk_dedupe_group(false, idx, 3, len);
	for (unsigned int i = 0; i < rs.groups[0].n; i++)
		mu_check(rs_hashes_are(i, SINK_HASHES_DROP));
}

/*
 * A target that is not the group's first member is one for this run only: the
 * next run's moves it. So neither its hashes stay nor those of a member on its
 * storage. The first one's do, if it was looked at before it took nobody.
 */
MU_TEST(test_dedupe_sink_keeps_no_hashes_of_a_stand_in_target) {
	const uint64_t len = 2 * FK_BS;
	int idx[4];

	fk_two_classes(idx, len);
	for (int i = 0; i < 3; i++)
		fk.files[idx[i]].may_keep = true;
	fk.files[idx[1]].nocow = fk.files[idx[2]].nocow = true;
	fk_dedupe_group(true, idx, 3, len);
	mu_check(rs_hashes_are(0, SINK_HASHES_KEEP));
	mu_check(rs_hashes_are(1, SINK_HASHES_DROP));
	mu_check(rs_hashes_are(2, SINK_HASHES_DROP));

	fk_two_classes(idx, len);
	for (int i = 0; i < 3; i++)
		fk.files[idx[i]].may_keep = true;
	fk.files[idx[0]].open_fail_from = 1;
	fk.files[idx[0]].open_errno = EACCES;
	fk_dedupe_group(true, idx, 3, len);
	for (unsigned int i = 0; i < 3; i++)
		mu_check(rs_hashes_are(i, SINK_HASHES_DROP));
}

/*
 * An extent group stores each member's physical offset as rescanned after the
 * dedupe: the destinations now sit on the target's storage, not where the scan
 * found them. A member whose rescan fails (its FIEMAP does; it is still
 * deduped) is stored without one: it left the old one. Every rescan is done
 * before the sink is called, so none runs under the hashfile lock (#325).
 */
MU_TEST(test_dedupe_sink_stores_the_rescanned_poff_of_each_extent_member) {
	const uint64_t len = 4 * FK_BS;
	int idx[4];
	uint64_t tgt_phys;

	fk_copies(idx, 4, len);
	tgt_phys = fk.files[idx[0]].phys[0];
	fk.files[idx[2]].fiemap_fails = true;
	fk_dedupe_group(false, idx, 4, len);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 1, 3));
	mu_check(fk_same_storage(idx[2], idx[0], len));
	mu_assert_int_eq(1, rs.ngroups);
	mu_check(!rs.groups[0].whole_file);
	mu_check(rs.groups[0].len == len);
	mu_assert_int_eq(4, rs.groups[0].n);
	mu_check(rs_row_is(0, 0, idx[0], tgt_phys));
	mu_check(rs_row_is(0, 1, idx[1], tgt_phys));
	mu_check(rs_row_is(0, 2, idx[2], 0));
	mu_check(rs_row_is(0, 3, idx[3], tgt_phys));
	mu_check(rs.groups[0].before == thread_waiting_lock);
	mu_check(rs.groups[0].after == thread_committing);
	mu_assert_int_eq(fk.fiemaps, rs.groups[0].fiemaps);
	mu_assert_int_eq(0, rs.ngone);
	mu_check(fk_all_closed());
}

/*
 * An extent dedupe that failed after its first 32 MiB leaves the member on the
 * target's storage up to there. The offset stored for it was that of its first
 * record, the target's: the next run, which has to try the member again, culled
 * it as already shared, and the rest was never deduped. Its row now names no
 * place, and the next run finishes the job.
 */
MU_TEST(test_dedupe_io_finishes_an_extent_that_failed_half_way) {
	const uint64_t round = 32 * FK_MIB, len = 2 * round;
	const unsigned char digest[DIGEST_LEN] = { 1 };
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *b;
	struct dedupe_report r;
	uint64_t poff[2];
	int idx[2];

	fk_copies(idx, 2, len);
	fk.files[idx[1]].fail_call = 2;
	fk.files[idx[1]].fail_errno = EIO;
	r = fk_dedupe_group(false, idx, 2, len);
	mu_check(r.dest_errors == 1);
	mu_check(fk_same_storage(idx[1], idx[0], round));
	mu_check(rs_retries_are(idx + 1, 1));
	mu_check(rs_row_is(0, 0, idx[0], fk.files[idx[0]].phys[0]));
	mu_check(rs_row_is(0, 1, idx[1], 0));
	for (int i = 0; i < 2; i++)
		poff[i] = rs.groups[0].rows[i].poff;

	fk.files[idx[1]].fail_call = 0;
	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	for (int i = 0; i < 2; i++)
		if (insert_one_result(dedupe_batch_extents(b),
				      (unsigned char *)digest, fk_rec(idx[i]),
				      0, len, poff[i]))
			abort();
	fk_push_seal(b);
	r = fk_end(&run);
	mu_check(r.dest_deduped == 1);
	mu_check(fk_same_storage(idx[1], idx[0], len));
	mu_check(rs_row_is(0, 1, idx[1], fk.files[idx[0]].phys[0]));
	mu_check(fk_all_closed());
}

/*
 * A member gone since the scan (ENOENT at open) is reported by name, once, so
 * its files row goes; an unopenable one (EACCES) stays. In an extent group
 * neither rescans, so neither has an offset; the rest still dedupe.
 */
MU_TEST(test_dedupe_sink_forgets_a_member_that_is_gone) {
	const uint64_t len = 4 * FK_BS;
	int idx[4];
	uint64_t tgt_phys;
	struct dedupe_report r;

	fk_copies(idx, 4, len);
	tgt_phys = fk.files[idx[0]].phys[0];
	fk.files[idx[1]].gone = true;
	fk.files[idx[2]].open_fail_from = 1;
	fk.files[idx[2]].open_errno = EACCES;
	r = fk_dedupe_group(false, idx, 4, len);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk_call_is(0, idx[0], 0, len, idx + 3, 1));
	mu_check(r.dest_errors == 1);
	mu_assert_int_eq(1, rs.ngone);
	mu_assert_string_eq(fk.files[idx[1]].path, rs.gone[0]);
	mu_assert_int_eq(1, rs.ngroups);
	mu_assert_int_eq(4, rs.groups[0].n);
	mu_check(rs_row_is(0, 0, idx[0], tgt_phys));
	mu_check(rs_row_is(0, 1, idx[1], 0));
	mu_check(rs_row_is(0, 2, idx[2], 0));
	mu_check(rs_row_is(0, 3, idx[3], tgt_phys));
	mu_check(fk_all_closed());
}

/*
 * One whose row the sink keeps, its root being away, is tried again by the next
 * run; one whose row went is not.
 */
MU_TEST(test_dedupe_sink_tries_a_kept_gone_member_again) {
	const uint64_t len = 4 * FK_BS;

	for (int keep = 0; keep < 2; keep++) {
		int idx[3];

		fk_copies(idx, 3, len);
		fk.files[idx[1]].gone = true;
		rs.keep_gone = keep;
		fk_dedupe_group(true, idx, 3, len);
		rs.keep_gone = false;

		mu_check(fk_same_storage(idx[2], idx[0], len));
		mu_assert_int_eq(1, rs.ngone);
		mu_assert_int_eq(keep, (int)rs.retry_entries);
		mu_assert_int_eq(keep, rs.retry[idx[1]]);
		mu_check(fk_all_closed());
	}
}

/*
 * The sink is flushed as each batch is reaped, before the watermark moves
 * past it, so dedupe_seq never names a generation whose rows the sink still
 * holds uncommitted; and also when a signal froze the watermark, so an
 * interrupted run keeps the rows of the groups it finished.
 */
MU_TEST(test_dedupe_sink_is_flushed_before_the_watermark_moves) {
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *b;
	int idx[6];
	unsigned int frozen_flushes, frozen_unflushed;

	fk_copies(idx, 6, 2 * FK_BS);
	fk_begin(&run);
	rs_set_seq(idx, 2, 1);
	rs_set_seq(idx + 2, 2, 2);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_group(b, true, 1, idx, 2, 2 * FK_BS);
	fk_push_seal(b);
	b = dedupe_begin_batch(&rd_phase, 2);
	fk_group(b, true, 2, idx + 2, 2, 2 * FK_BS);
	fk_push_seal(b);
	fk_end(&run);

	mu_assert_int_eq(2, rs.ngroups);
	mu_assert_int_eq(2, rd_nseqs);
	mu_assert_int_eq(0, rd_unflushed[0]);
	mu_assert_int_eq(0, rd_unflushed[1]);
	mu_check(rs.flushes >= 2);

	/* A batch cut short: no watermark, but its finished group's rows. */
	fk_begin(&run);
	rs_set_seq(idx + 4, 2, 3);
	b = dedupe_begin_batch(&rd_phase, 3);
	fk_group(b, true, 3, idx + 4, 2, 2 * FK_BS);
	b->cut_short = true;	/* as a worker skipping a group on SIGINT */
	fk_push_seal(b);
	fk_end(&run);
	frozen_flushes = rs.flushes;
	frozen_unflushed = rs_unflushed(UINT_MAX);

	mu_assert_int_eq(1, rs.ngroups);
	mu_assert_int_eq(0, rd_nseqs);
	mu_check(frozen_flushes >= 1);
	mu_assert_int_eq(0, frozen_unflushed);
	mu_check(fk_all_closed());
}

/*
 * Load fake files idx[0..n) into batch `b` as one extent group, member i's
 * extent at loff[i] with the physical address the scan saw there.
 */
static void fk_group_at(struct dedupe_batch *b, const int *idx,
			const uint64_t *loff, unsigned int n, uint64_t len)
{
	unsigned char digest[DIGEST_LEN] = { 2 };
	struct results_tree *res = dedupe_batch_extents(b);

	for (unsigned int i = 0; i < n; i++) {
		struct fk_file *f = &fk.files[idx[i]];

		if (insert_one_result(res, digest, fk_rec(idx[i]), loff[i], len,
				      f->phys[loff[i] / FK_BS]))
			abort();
	}
}

/*
 * Each row is the member's own: its extent's offset, and the physical address
 * its rescan finds there. A member whose extent starts two blocks in reports
 * that offset; a destination the kernel refused (EIO) still rescans, on its
 * own storage, so its row keeps its own address rather than the target's.
 */
MU_TEST(test_dedupe_sink_reports_each_members_own_offsets) {
	const uint64_t len = 4 * FK_BS;
	int t, m, f;
	uint64_t tgt_phys, f_phys;
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *b;
	struct dedupe_report r;

	fk_reset();
	t = fk_add(len, 1);
	m = fk_add(len + 2 * FK_BS, 2);
	for (uint64_t k = 0; k < 4; k++)	/* the target's blocks, 2 in */
		fk.files[m].tok[2 + k] = fk.files[t].tok[k];
	f = fk_add(len, 1);
	fk.files[f].fail_call = 1;
	fk.files[f].fail_errno = EIO;
	tgt_phys = fk.files[t].phys[0];
	f_phys = fk.files[f].phys[0];

	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_group_at(b, (int[]){ t, m, f }, (uint64_t[]){ 0, 2 * FK_BS, 0 }, 3,
		    len);
	fk_push_seal(b);
	r = fk_end(&run);

	mu_assert_int_eq(1, fk.ncalls);
	mu_check(fk.calls[0].src == t && fk.calls[0].len == len &&
		 fk.calls[0].ndest == 2);
	mu_check(fk.calls[0].dest[0] == m &&
		 fk.calls[0].dest_off[0] == 2 * FK_BS);
	mu_check(fk.calls[0].dest[1] == f && fk.calls[0].dest_off[1] == 0);
	mu_check(r.dest_errors == 1);
	mu_check(fk.files[m].phys[2] == tgt_phys);	/* m was deduped */
	mu_check(fk.files[f].phys[0] == f_phys);	/* f was not */
	mu_assert_int_eq(1, rs.ngroups);
	mu_check(!rs.groups[0].whole_file);
	mu_assert_int_eq(3, rs.groups[0].n);
	mu_check(rs_row_at(0, 0, t, 0, tgt_phys));
	mu_check(rs_row_at(0, 1, m, 2 * FK_BS, tgt_phys));
	mu_check(rs_row_at(0, 2, f, 0, f_phys));
	mu_check(f_phys != tgt_phys);
	mu_check(fk_all_closed());
}

/*
 * One file can be in an extent group twice. A result names the member by its
 * offset too: with the file's first extent taken for both, the second one
 * would never be offered to another target.
 */
MU_TEST(test_dedupe_io_tells_two_extents_of_one_refused_file_apart) {
	const uint64_t len = 4 * FK_BS;
	int t, m, n;
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *b;
	struct dedupe_report r;

	fk_reset();
	t = fk_add(len, 1);
	fk.files[t].nocow = true;
	m = fk_add(2 * len, 2);
	n = fk_add(len, 1);
	for (uint64_t k = 0; k < 8; k++)
		fk.files[m].tok[k] = fk.files[t].tok[k % 4];

	fk_begin(&run);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_group_at(b, (int[]){ t, m, m, n }, (uint64_t[]){ 0, 0, len, 0 }, 4,
		    len);
	fk_push_seal(b);
	r = fk_end(&run);

	mu_assert_int_eq(2, fk.ncalls);
	mu_check(fk.calls[1].src == m && fk.calls[1].src_off == 0);
	mu_assert_int_eq(2, fk.calls[1].ndest);
	mu_check(fk.calls[1].dest[0] == m && fk.calls[1].dest_off[0] == len);
	mu_check(fk.calls[1].dest[1] == n && fk.calls[1].dest_off[1] == 0);
	mu_check(fk.files[m].phys[4] == fk.files[m].phys[0]);
	mu_check(fk_same_storage(n, m, len));
	mu_check(r.dest_deduped == 2);
	mu_check(r.dest_errors == 0);
	mu_check(fk_all_closed());
}

/*
 * ---------------------------------------------------------------------------
 * The ownership checks (src/ownership.h) on groups and batches, each tripped
 * in a child (in_child(), fixtures.h) and then shown silent on the same body
 * made legal. The children run on this thread and begin no phase: a child
 * must start no thread, so whatever would be pushed is held (rd_pool_push()).
 * ---------------------------------------------------------------------------
 */

/* A group of two fresh filerecs in one of b's trees; `tag` tells groups of a
 * batch apart, `id` their files. */
static void own_group(struct dedupe_batch *b, bool whole_file,
		      unsigned char tag, int64_t id)
{
	unsigned char digest[DIGEST_LEN] = { tag };
	struct results_tree *res = whole_file ? dedupe_batch_files(b)
					      : dedupe_batch_extents(b);

	for (int64_t i = id; i < id + 2; i++) {
		char name[32];
		struct filerec *f;

		snprintf(name, sizeof(name), "/own/%lld", (long long)i);
		f = filerec_new(name, i, 4 * FK_BS);
		if (!f || insert_one_result(res, digest, f, 0, 4 * FK_BS, 0))
			abort();
	}
}

/* Put back every group rd_pool_push() held (and poisoned). */
static void own_unpoison(void)
{
	for (unsigned int i = 0; i < rd_nheld; i++)
		*rd_held[i].dext = rd_held[i].saved;
}

/* A batch with a whole-file and an extent group, nothing pushed yet. */
static struct dedupe_batch *own_batch(void)
{
	struct dedupe_batch *b;

	free_all_filerecs();
	rd_hold_pushes = true;
	rd_nheld = 0;
	b = dedupe_begin_batch(&rd_phase, 1);
	own_group(b, true, 1, 81000);
	own_group(b, false, 2, 81002);
	return b;
}

/* Push the whole-file tree, then the whole-file tree again or, legally, the
 * extent tree. */
static void own_push_twice(void *arg)
{
	struct dedupe_batch *b = own_batch();

	dedupe_push(&rd_phase, b, true);
	own_unpoison();
	dedupe_push(&rd_phase, b, *(bool *)arg);
}

/*
 * L1: a pushed group is its worker's, which may free it at once; the producer
 * reads it no more. Pushing one tree twice would walk every pushed group of it
 * (and hand each to a second worker).
 */
MU_TEST(test_ownership_the_producer_reads_no_group_it_pushed) {
	bool again = true;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_push_twice, &again,
				  "L1: the producer reads no group it pushed"));
	again = false;
	mu_assert_int_eq(CHILD_EXITED, in_child(own_push_twice, &again, NULL));
}

/* Add a third member to the whole-file group, after its push or before. */
static void own_insert(void *arg)
{
	bool after_push = *(bool *)arg;
	unsigned char digest[DIGEST_LEN] = { 1 };
	struct dedupe_batch *b = own_batch();
	struct filerec *f = filerec_new("/own/late", 81009, 4 * FK_BS);

	if (!after_push &&
	    insert_one_result(dedupe_batch_files(b), digest, f, 0, 4 * FK_BS, 0))
		abort();
	dedupe_push(&rd_phase, b, true);
	own_unpoison();
	if (after_push &&
	    insert_one_result(dedupe_batch_files(b), digest, f, 0, 4 * FK_BS, 0))
		abort();
}

/* L1: the worker changes a pushed group's members without a lock, so an
 * insert into it (the partial-mode search, a late loader) races the worker. */
MU_TEST(test_ownership_nothing_inserts_into_a_pushed_group) {
	bool after_push = true;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_insert, &after_push,
				  "L1: nothing inserts into a group once it "
				  "is pushed"));
	after_push = false;
	mu_assert_int_eq(CHILD_EXITED, in_child(own_insert, &after_push, NULL));
}

/*
 * Run one worker on this thread over a fake two-member group, which push
 * handed over or, broken, which it never did. The phase's io and sink, and the
 * queue's env, are set by hand: no phase is begun, so no pool exists.
 */
static void own_work(void *arg)
{
	bool handed_over = *(bool *)arg;
	struct dedupe_work_item *item = malloc(sizeof(*item));
	struct dedupe_batch *b;
	int idx[2];

	free_all_filerecs();
	quiet = 1;
	fk_reset();
	idx[0] = fk_add(4 * FK_BS, 1);
	idx[1] = fk_add(4 * FK_BS, 1);
	rd_phase.env.io = &fk_io;
	rd_phase.env.sink = &rs_sink;
	rd_phase.env.report_net_shared = false;
	rd_phase.queue.env = &rd_phase.env;
	pdedupe_begin(0, 1);
	b = dedupe_begin_batch(&rd_phase, 1);
	fk_group(b, true, 1, idx, 2, 4 * FK_BS);
	if (!item)
		abort();
	item->dext = only_group(dedupe_batch_files(b));
	item->batch = b;
	item->whole_file = true;
	if (handed_over)
		item->dext->de_owner = DEXT_WORKER;
	atomic_fetch_add(&b->outstanding, 1);
	dedupe_worker_body(item);
	if (fk.ncalls != 1)
		abort();	/* the legal run deduped the pair */
}

/* L1, the worker's side: it starts only on a group the producer gave up. */
MU_TEST(test_ownership_a_worker_runs_only_a_group_pushed_to_it) {
	bool handed_over = false;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_work, &handed_over,
				  "L1: a worker runs only a group pushed to it"));
	handed_over = true;
	mu_assert_int_eq(CHILD_EXITED, in_child(own_work, &handed_over, NULL));
}

/* Begin a batch while one is loading or, legally, once it is sealed. */
static void own_begin_twice(void *arg)
{
	struct dedupe_batch *a = dedupe_begin_batch(&rd_phase, 1);

	if (*(bool *)arg)
		dedupe_seal_batch(&rd_phase, a);
	dedupe_begin_batch(&rd_phase, 2);
}

/* The producer loads one batch, rd_phase.queue.open_batch, at a time. */
MU_TEST(test_ownership_the_producer_loads_one_batch_at_a_time) {
	bool sealed = false;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_begin_twice, &sealed,
				  "the producer loads one batch at a time"));
	sealed = true;
	mu_assert_int_eq(CHILD_EXITED, in_child(own_begin_twice, &sealed, NULL));
}

/* Seal a batch with work in flight once, or twice. */
static void own_seal(void *arg)
{
	struct dedupe_batch *b = dedupe_begin_batch(&rd_phase, 1);

	b->outstanding = 1;	/* a group still running keeps it unreaped */
	dedupe_seal_batch(&rd_phase, b);
	if (*(bool *)arg)
		dedupe_seal_batch(&rd_phase, b);
}

/* LOADING -> SEALED happens once. */
MU_TEST(test_ownership_a_batch_is_sealed_once) {
	bool twice = true;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_seal, &twice,
				  "a batch is sealed once, after its begin"));
	twice = false;
	mu_assert_int_eq(CHILD_EXITED, in_child(own_seal, &twice, NULL));
}

/* Reap a batch that is still loading (no longer the open batch, so the L2
 * check passes and only its state is wrong), or one sealed. */
static void own_reap(void *arg)
{
	struct dedupe_batch *b = dedupe_begin_batch(&rd_phase, 1);

	if (*(bool *)arg) {
		dedupe_seal_batch(&rd_phase, b);	/* nothing in flight: reaped here */
		return;
	}
	rd_phase.queue.open_batch = NULL;
	free_batch(b);
}

/* A reap frees a SEALED batch, never a LOADING one. */
MU_TEST(test_ownership_a_batch_is_reaped_only_after_its_seal) {
	bool sealed = false;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_reap, &sealed,
				  "a batch is reaped once, after its seal"));
	sealed = true;
	mu_assert_int_eq(CHILD_EXITED, in_child(own_reap, &sealed, NULL));
}

/*
 * Batch a finishes (its last group done) while b loads, or before b begins;
 * then the producer reaps.
 */
static void own_reap_during_load(void *arg)
{
	bool during = *(bool *)arg;
	struct dedupe_batch *a = dedupe_begin_batch(&rd_phase, 1);
	struct dedupe_batch *b;

	a->outstanding = 1;
	dedupe_seal_batch(&rd_phase, a);
	if (!during) {
		a->outstanding = 0;
		dedupe_await_slot(&rd_phase);
	}
	b = dedupe_begin_batch(&rd_phase, 2);
	if (during) {
		a->outstanding = 0;
		dedupe_await_slot(&rd_phase);
	}
	dedupe_seal_batch(&rd_phase, b);
}

/*
 * L2, #227: between a batch's load and its push, its groups point at filerecs
 * only earlier batches' refs keep alive (a cross-window anchor); a reap then
 * frees them under the loading batch.
 */
MU_TEST(test_ownership_no_batch_is_reaped_while_one_loads) {
	bool during = true;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_reap_during_load, &during,
				  "L2: no batch is reaped while one is loading"));
	during = false;
	mu_assert_int_eq(CHILD_EXITED,
			 in_child(own_reap_during_load, &during, NULL));
}

/* Drain during a load or, legally, before it. */
static void own_drain(void *arg)
{
	bool during = *(bool *)arg;
	struct dedupe_batch *b;

	if (!during)
		dedupe_drain(&rd_phase);
	b = dedupe_begin_batch(&rd_phase, 1);
	if (during)
		dedupe_drain(&rd_phase);
	dedupe_seal_batch(&rd_phase, b);
}

/* L2, #227 as it shipped: the partial-mode drain sat inside the load. It
 * would also wait for a batch only its caller can seal. */
MU_TEST(test_ownership_no_drain_while_a_batch_loads) {
	bool during = true;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_drain, &during,
				  "L2: no drain while a batch is loading"));
	during = false;
	mu_assert_int_eq(CHILD_EXITED, in_child(own_drain, &during, NULL));
}

/* End a phase with a filerec still referenced, or with its ref dropped. */
static void own_phase_end(void *arg)
{
	struct filerec *f;

	free_all_filerecs();
	quiet = 1;
	f = filerec_new("/own/held", 81020, FK_BS);
	filerec_get(f);
	if (!*(bool *)arg)
		filerec_put(f);
	dedupe_phase_end(&rd_phase);
}

/* Every batch drops its refs at its reap, and the phase reaps every batch. */
MU_TEST(test_ownership_no_filerec_is_referenced_at_the_phase_end) {
	bool leaked = true;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_phase_end, &leaked,
				  "a filerec is still referenced when the "
				  "dedupe phase ends"));
	leaked = false;
	mu_assert_int_eq(CHILD_EXITED, in_child(own_phase_end, &leaked, NULL));
}

/*
 * #227's shape, on the real pool: batch A holds a group with anchor file t,
 * and A's last group finishes while batch B, which loads t again, is still
 * loading. Nothing may reap A until B is pushed, when B holds its own ref on
 * t: dropping A's refs first frees t under B's group. A's group is held at
 * its push (rd_pool_push()) and released once B has begun.
 */
MU_TEST(test_dedupe_push_reaps_no_batch_while_one_loads) {
	unsigned char digest[DIGEST_LEN] = { 2 };
	int t, x, y;
	_cleanup_(rd_run_cleanup) struct rd_run run = {0};
	struct dedupe_batch *a, *b;
	struct filerec *anchor;
	struct dedupe_report r;

	fk_reset();
	t = fk_add(4 * FK_BS, 1);
	x = fk_add(4 * FK_BS, 1);
	y = fk_add(4 * FK_BS, 1);

	fk_begin(&run);
	a = dedupe_begin_batch(&rd_phase, 1);
	fk_group(a, true, 1, (int[]){ t, x }, 2, 4 * FK_BS);
	rd_hold_pushes = true;
	rd_nheld = 0;
	dedupe_push(&rd_phase, a, true);
	dedupe_push(&rd_phase, a, false);
	rd_hold_pushes = false;
	dedupe_seal_batch(&rd_phase, a);
	mu_assert_int_eq(1, rd_nheld);

	b = dedupe_begin_batch(&rd_phase, 2);
	anchor = filerec_find(FK_FILEID + t);	/* loaded again, as the anchor */
	mu_check(anchor != NULL && anchor->refs == 1);
	mu_check(insert_one_result(dedupe_batch_files(b), digest, anchor, 0,
				   4 * FK_BS, 0) == 0);
	mu_check(insert_one_result(dedupe_batch_files(b), digest, fk_rec(y), 0,
				   4 * FK_BS, 0) == 0);

	/* A's group runs and finishes; A is complete but not reaped. */
	rd_release_held();
	g_mutex_lock(&rd_phase.queue.producer_mutex);
	while (a->outstanding)
		g_cond_wait(&rd_phase.queue.producer_cond,
			    &rd_phase.queue.producer_mutex);
	g_mutex_unlock(&rd_phase.queue.producer_mutex);

	dedupe_push(&rd_phase, b, true);
	mu_assert_int_eq(2, anchor->refs);	/* A's and B's */
	dedupe_push(&rd_phase, b, false);
	dedupe_seal_batch(&rd_phase, b);
	r = fk_end(&run);

	mu_check(r.groups == 2);
	mu_check(fk_same_storage(x, t, 4 * FK_BS));
	mu_check(fk_same_storage(y, t, 4 * FK_BS));
	mu_check(fk_all_closed());
	fk_reset();
}
