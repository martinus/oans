/*
 * The hashing core (src/hash_core.c), driven with a synthetic extent map, an
 * in-memory file and a recording sink. No filesystem, no hashfile.
 *
 * Every expected digest is computed here from the bytes the file holds, with
 * the csum API directly, never by running the core a second time: a test that
 * compares the core with itself passes for any bug both runs share. The
 * expected file digest is spelled out as the stream the scan must hash, a run
 * of byte ranges and whole-block hole descriptors.
 *
 * Compiled as part of tu_hash_core.c, which #includes hash_core.c for its
 * statics.
 */

#define HC_K	1024ULL
#define HC_M	(1024ULL * 1024)
#define HC_B	(128 * HC_K)		/* DEFAULT_BLOCKSIZE */

/* An in-memory file: what pread() of it gives. */
struct mem_file {
	const char *data;
	size_t size;
	unsigned int reads;
	uint64_t bytes_read;
	size_t max_read;	/* the largest read asked for */
	int fail_errno;		/* nonzero: every read fails with it */
	size_t shrunk_to;	/* nonzero: reads see EOF here */
};

static ssize_t mem_read(void *arg, void *buf, size_t len, uint64_t off)
{
	struct mem_file *f = arg;
	size_t end = f->shrunk_to ? f->shrunk_to : f->size;

	f->reads++;
	if (len > f->max_read)
		f->max_read = len;
	/*
	 * No read buffer is longer than READ_BUF_LEN: a longer read writes past
	 * it. Fail it, so the test that asked sees a failed file rather than
	 * the core's assert ending the whole suite.
	 */
	if (len > READ_BUF_LEN) {
		errno = EFAULT;
		return -1;
	}
	if (f->fail_errno) {
		errno = f->fail_errno;
		return -1;
	}
	if (off >= end)
		return 0;
	if (len > end - off)
		len = end - off;
	memcpy(buf, f->data + off, len);
	f->bytes_read += len;
	return len;
}

#define HC_MAX_BLOCKS	64
#define HC_MAX_EXTENTS	8

/* What one run of the core handed out, in order. */
struct hc_out {
	enum hash_result res;
	size_t off;
	unsigned char digest[DIGEST_LEN];
	/* flushed batches, then the rows still staged at the end */
	struct block_csum blocks[HC_MAX_BLOCKS];
	unsigned int nblocks;
	unsigned int batches;
	unsigned int batch_len[8];
	struct extent_csum extents[HC_MAX_EXTENTS];
	unsigned int nextents;
	uint64_t progress;
	unsigned int passes;
	/* sink behaviour */
	int blocks_ret;
	uint64_t stop_at;	/* pass: stop once off >= this; 0 never */
	/* pass: once off >= this, take the staged rows and go on, as an
	 * interval checkpoint does; 0 never */
	uint64_t take_at;
	bool taken;
	/* filled at the stop: the checkpoint a driver would write */
	unsigned char *file_state, *ext_state;
	struct hash_extent_state ext;
	size_t stopped_at;
};

static int rec_blocks(void *arg, const struct block_csum *b, unsigned int n)
{
	struct hc_out *o = arg;

	if (o->blocks_ret)
		return o->blocks_ret;
	if (o->nblocks + n > HC_MAX_BLOCKS || o->batches >= 8)
		abort();
	memcpy(o->blocks + o->nblocks, b, n * sizeof(*b));
	o->nblocks += n;
	o->batch_len[o->batches++] = n;
	return 0;
}

static void rec_progress(void *arg, uint64_t bytes)
{
	struct hc_out *o = arg;

	o->progress += bytes;
}

/* Take what the staged rows hold, as a checkpoint or the final store does. */
static void take_rows(struct hc_out *o, struct hash_rows *rows)
{
	if (o->nblocks + rows->blocks_index > HC_MAX_BLOCKS ||
	    o->nextents + rows->extents_index > HC_MAX_EXTENTS)
		abort();
	memcpy(o->blocks + o->nblocks, rows->blocks,
	       rows->blocks_index * sizeof(*rows->blocks));
	o->nblocks += rows->blocks_index;
	hash_rows_blocks_stored(rows);
	memcpy(o->extents + o->nextents, rows->extents,
	       rows->extents_index * sizeof(*rows->extents));
	o->nextents += rows->extents_index;
	rows->extents_index = 0;
}

static int rec_pass(void *arg, struct hash_core *hc)
{
	struct hc_out *o = arg;
	size_t len = running_checksum_state_size();

	o->passes++;
	if (o->take_at && !o->taken && hc->off >= o->take_at) {
		take_rows(o, &hc->rows);
		o->taken = true;
	}
	if (!o->stop_at || hc->off < o->stop_at)
		return 0;
	/* Checkpoint here, as scan_hash.c does, and stop. */
	o->file_state = calloc(1, len);
	o->ext_state = calloc(1, len);
	if (!o->file_state || !o->ext_state ||
	    hash_core_save(hc, o->file_state, o->ext_state, len, &o->ext))
		abort();
	take_rows(o, &hc->rows);
	o->stopped_at = hc->off;
	return 1;
}

/* The hashing defaults: -b 128K, block and extent digests. */
static struct hash_params hc_params(void)
{
	return (struct hash_params){
		.blocksize = HC_B,
		.block_batch_max = BLOCK_BATCH_MAX,
		.block_hashes = true,
		.extent_hashes = true,
	};
}

/*
 * Set up a core for `f` laid out as `recs`, resuming at `resume_off` with the
 * checksums in `from` (a stopped run's hc_out) when that is not NULL.
 */
static void hc_setup(struct hash_core *hc, struct hash_buffer *buf,
		     const struct hash_params *p, struct mem_file *f,
		     struct hc_out *o, const struct fm_rec *recs,
		     unsigned int n)
{
	buf->size = READ_BUF_LEN;
	buf->buf = malloc(READ_BUF_LEN);
	if (!buf->buf)
		abort();
	/* Leftovers of another file, which init must drop. */
	buf->dl_len = 4096;
	buf->dl_offset = 17;
	hash_core_init(hc, p, f->size, buf,
		       &(struct hash_source){ .read = mem_read, .arg = f },
		       &(struct hash_sink){ .blocks = rec_blocks,
					    .progress = rec_progress,
					    .pass = rec_pass, .arg = o });
	hash_core_start(hc);
	hc->fiemap = mkmap(recs, n);
	if (!hash_core_alloc_rows(hc))
		abort();
}

static void hc_finish(struct hash_core *hc, struct hash_buffer *buf,
		      struct hc_out *o)
{
	o->off = hc->off;
	if (o->res == HASH_DONE && hc->off == hc->filesize) {
		take_rows(o, &hc->rows);
		hash_core_finish(hc, o->digest);
	}
	free(hc->fiemap);
	hash_core_free(hc);
	free(buf->buf);
}

/* Hash `f` from the start. */
static void hc_run(const struct hash_params *p, struct mem_file *f,
		   const struct fm_rec *recs, unsigned int n, struct hc_out *o)
{
	struct hash_core hc;
	struct hash_buffer buf;

	hc_setup(&hc, &buf, p, f, o, recs, n);
	o->res = hash_core_run(&hc);
	hc_finish(&hc, &buf, o);
}

/* A segment of the stream the file digest takes. */
struct hc_seg {
	uint64_t off, len;
	bool hole;		/* the (offset, length) descriptor, not bytes */
};

static void want_file_digest(const char *data, const struct hc_seg *segs,
			     unsigned int n, unsigned char *out)
{
	struct running_checksum *c = start_running_checksum();

	for (unsigned int i = 0; i < n; i++) {
		if (segs[i].hole) {
			uint64_t desc[2] = { segs[i].off, segs[i].len };

			add_to_running_checksum(c, (unsigned char *)desc,
						sizeof(desc));
		} else {
			add_to_running_checksum(c, (unsigned char *)data +
						segs[i].off, segs[i].len);
		}
	}
	finish_running_checksum(c, out);
}

static bool digest_is(const unsigned char *got, const char *data,
		      uint64_t off, uint64_t len)
{
	unsigned char want[DIGEST_LEN];

	checksum_block((char *)data + off, len, want);
	return memcmp(got, want, DIGEST_LEN) == 0;
}

/* Extent row i: where it is, how long it says it is, the bytes it digests. */
static bool extent_is(const struct hc_out *o, unsigned int i, uint64_t loff,
		      uint64_t poff, uint64_t len, const char *data,
		      uint64_t hashed)
{
	const struct extent_csum *e = &o->extents[i];

	return i < o->nextents && e->loff == loff && e->poff == poff &&
	       e->len == len && digest_is(e->digest, data, loff, hashed);
}

/* The block rows are exactly one per offset in `offs`, each its bytes. */
static bool blocks_are(const struct hc_out *o, const char *data, size_t size,
		       const uint64_t *offs, unsigned int n, unsigned int bsize)
{
	if (o->nblocks != n)
		return false;
	for (unsigned int i = 0; i < n; i++) {
		uint64_t len = size - offs[i] < bsize ? size - offs[i] : bsize;

		if (o->blocks[i].loff != offs[i] ||
		    !digest_is(o->blocks[i].digest, data, offs[i], len))
			return false;
	}
	return true;
}

/* A file of `size` bytes: data where `recs` maps data, zeroes elsewhere. */
static char *hc_file(size_t size, const struct fm_rec *recs, unsigned int n)
{
	char *data = calloc(1, size ? size : 1);

	if (!data)
		abort();
	for (unsigned int r = 0; r < n; r++) {
		if (recs[r].flags & FIEMAP_SKIP_FLAGS)
			continue;	/* preallocated: reads back as zeroes */
		for (uint64_t i = recs[r].log;
		     i < recs[r].log + recs[r].len && i < size; i++)
			data[i] = (char)((i * 2654435761u) >> 13 | 1);
	}
	return data;
}

/*
 * (a) The extent holding EOF runs past the size: filesystems report whole
 * filesystem blocks. Its row says fe_length, its digest covers the bytes up to
 * EOF, and the final partial hash block is hashed short. With a preallocated
 * extent after it (fallocate -n) it is not FIEMAP_EXTENT_LAST, and keying the
 * allowance on LAST lost its row (#314). An unconditional allowance lost the
 * row of an extent that ends before EOF instead (see the holes test).
 */
MU_TEST(test_hash_core_takes_the_eof_extent_past_the_size) {
	const size_t size = 200000;
	const struct fm_rec last[] = { { 0, HC_M, 204800, FIEMAP_EXTENT_LAST } };
	const struct fm_rec prealloc_after[] = {
		{ 0, HC_M, 204800, 0 },
		{ 204800, 2 * HC_M, HC_M - 204800,
		  FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_LAST } };
	const struct fm_rec *layouts[] = { last, prealloc_after };
	const unsigned int nrecs[] = { 1, 2 };
	const uint64_t blocks[] = { 0, HC_B };
	struct hash_params p = hc_params();

	for (unsigned int l = 0; l < 2; l++) {
		char *data = hc_file(size, layouts[l], nrecs[l]);
		struct mem_file f = { .data = data, .size = size };
		struct hc_out o = {0};
		unsigned char want[DIGEST_LEN];

		hc_run(&p, &f, layouts[l], nrecs[l], &o);
		mu_check(o.res == HASH_DONE && o.off == size);
		want_file_digest(data, (struct hc_seg[]){ { 0, size, false } },
				 1, want);
		mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
		mu_check(o.nextents == 1);
		mu_check(extent_is(&o, 0, 0, HC_M, 204800, data, size));
		mu_check(blocks_are(&o, data, size, blocks, 2, HC_B));
		mu_check(o.progress == HC_B);	/* the partial block is not */
		free(data);
	}
}

/*
 * (b) Holes. Whole hash blocks of hole are skipped, not read, and the file
 * digest takes an (offset, length) descriptor for them (#87); a hole that
 * does not fill a block is read as zeroes. A trailing hole runs to an EOF that
 * need not be on the grid: floored, the file never finished hashing (#152).
 * The extent after a partial-block hole digests its own bytes only, not the
 * hole's zeroes (#315), and an extent that ends before EOF keeps its row.
 *
 *   [0, 16K) data | hole to 2B+32K | data to 4B | hole to 5B+1000 (EOF)
 */
MU_TEST(test_hash_core_skips_whole_hole_blocks_and_reads_partial_ones) {
	const size_t size = 5 * HC_B + 1000;
	const struct fm_rec recs[] = {
		{ 0, HC_M, 16 * HC_K, 0 },
		{ 2 * HC_B + 32 * HC_K, 4 * HC_M, 2 * HC_B - 32 * HC_K,
		  FIEMAP_EXTENT_LAST } };
	const struct hc_seg stream[] = {
		{ 0, HC_B, false },
		{ HC_B, HC_B, true },
		{ 2 * HC_B, 2 * HC_B, false },
		{ 4 * HC_B, HC_B + 1000, true } };
	const uint64_t blocks[] = { 0, 2 * HC_B, 3 * HC_B };
	char *data = hc_file(size, recs, 2);
	struct mem_file f = { .data = data, .size = size };
	struct hash_params p = hc_params();
	struct hc_out o = {0};
	unsigned char want[DIGEST_LEN];

	hc_run(&p, &f, recs, 2, &o);
	mu_check(o.res == HASH_DONE && o.off == size);
	want_file_digest(data, stream, 4, want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(f.bytes_read == 3 * HC_B);	/* never the whole-block holes */
	mu_check(o.progress == size);
	mu_check(o.nextents == 2);
	mu_check(extent_is(&o, 0, 0, HC_M, 16 * HC_K, data, 16 * HC_K));
	mu_check(extent_is(&o, 1, 2 * HC_B + 32 * HC_K, 4 * HC_M,
			   2 * HC_B - 32 * HC_K, data, 2 * HC_B - 32 * HC_K));
	mu_check(blocks_are(&o, data, size, blocks, 3, HC_B));
	free(data);
}

/*
 * DUPEREMOVE_OLD_HOLE_DIGESTS: what binaries before FILE_HOLE_EXTENT_CHECKED
 * stored, so a test can leave the checkpoints they left. The hole bytes the
 * scan reads go into the next extent's digest; the skipped blocks do not. Only
 * the extent digest changes.
 */
MU_TEST(test_hash_core_old_hole_digests_hash_the_read_hole_into_the_extent) {
	const size_t size = 5 * HC_B + 1000;
	const struct fm_rec recs[] = {
		{ 0, HC_M, 16 * HC_K, 0 },
		{ 2 * HC_B + 32 * HC_K, 4 * HC_M, 2 * HC_B - 32 * HC_K,
		  FIEMAP_EXTENT_LAST } };
	char *data = hc_file(size, recs, 2);
	struct mem_file f = { .data = data, .size = size };
	struct hash_params p = hc_params();
	struct hc_out o = {0};
	unsigned char want[DIGEST_LEN];
	struct running_checksum *c = start_running_checksum();

	p.old_hole_digests = true;
	hc_run(&p, &f, recs, 2, &o);
	mu_check(o.res == HASH_DONE && o.off == size);
	add_to_running_checksum(c, (unsigned char *)data + 16 * HC_K,
				HC_B - 16 * HC_K);
	add_to_running_checksum(c, (unsigned char *)data + 2 * HC_B, 2 * HC_B);
	finish_running_checksum(c, want);
	mu_check(o.nextents == 2);
	mu_check(o.extents[1].loff == 2 * HC_B + 32 * HC_K);
	mu_check(memcmp(o.extents[1].digest, want, DIGEST_LEN) == 0);
	free(data);
}

/*
 * (c) -b 96K does not divide the 1 MiB read buffer. A buffer faked with
 * zeroes over a preallocated run must still end on the block grid, or every
 * block hashed after it sits at an offset a plain read would not use and
 * matches no other file's. 96K blocks: 0 and 1 hold data, 2..21 are
 * preallocated (no row), 22 starts with zeroes and ends in data, 22..31 hold
 * data.
 */
MU_TEST(test_hash_core_keeps_a_96k_grid_across_a_faked_buffer) {
	const unsigned int bs = 96 * HC_K;
	const size_t size = 3 * HC_M;
	const uint64_t p_end = 100 * HC_K + 2 * HC_M;
	const struct fm_rec recs[] = {
		{ 0, HC_M, 100 * HC_K, 0 },
		{ 100 * HC_K, 8 * HC_M, 2 * HC_M, FIEMAP_EXTENT_UNWRITTEN },
		{ p_end, 16 * HC_M, size - p_end, FIEMAP_EXTENT_LAST } };
	uint64_t blocks[12];
	char *data = hc_file(size, recs, 3);
	struct mem_file f = { .data = data, .size = size };
	struct hash_params p = hc_params();
	struct hc_out o = {0};
	unsigned char want[DIGEST_LEN];

	blocks[0] = 0;
	blocks[1] = bs;
	for (unsigned int k = 22; k < 32; k++)
		blocks[k - 20] = (uint64_t)k * bs;

	p.blocksize = bs;
	hc_run(&p, &f, recs, 3, &o);
	mu_check(o.res == HASH_DONE && o.off == size);
	want_file_digest(data, (struct hc_seg[]){ { 0, size, false } }, 1,
			 want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(blocks_are(&o, data, size, blocks, 12, bs));
	/*
	 * The faked buffer, [960K, 1920K), was not read: 1M, then 1M from
	 * 1920K, then the last 128K. (The first read's tail, [960K, 1M), is
	 * dropped by the fake.)
	 */
	mu_check(f.bytes_read == 2 * HC_M + 128 * HC_K);
	mu_check(o.progress == size);
	mu_check(o.nextents == 3);
	mu_check(extent_is(&o, 0, 0, HC_M, 100 * HC_K, data, 100 * HC_K));
	mu_check(o.extents[1].len == 0);	/* preallocated: never stored */
	mu_check(extent_is(&o, 2, p_end, 16 * HC_M, size - p_end, data,
			   size - p_end));
	free(data);
}

/*
 * (d) Preallocated extents (#273, #290). Data before a preallocated tail in
 * one read buffer is read and hashed, not faked as zeroes with the tail: that
 * gave two different files one digest. A buffer that holds no data at all may
 * be faked; behind a hole, too. The preallocated extent gets an empty row and
 * no block rows.
 */
MU_TEST(test_hash_core_hashes_data_next_to_a_preallocated_extent) {
	const struct fm_rec tail[] = {
		{ 0, HC_M, 512 * HC_K, 0 },
		{ 512 * HC_K, 2 * HC_M, 512 * HC_K,
		  FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_LAST } };
	/* data [0, 64K), hole, preallocated [8M, 9M) */
	const struct fm_rec gap[] = {
		{ 0, HC_M, 64 * HC_K, 0 },
		{ 8 * HC_M, 2 * HC_M, HC_M,
		  FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_LAST } };
	const uint64_t tail_blocks[] = { 0, HC_B, 2 * HC_B, 3 * HC_B };
	const uint64_t gap_blocks[] = { 0 };
	struct hash_params p = hc_params();
	unsigned char want[DIGEST_LEN];
	char *data = hc_file(HC_M, tail, 2);
	struct mem_file f = { .data = data, .size = HC_M };
	struct hc_out o = {0};

	hc_run(&p, &f, tail, 2, &o);
	mu_check(o.res == HASH_DONE && o.off == HC_M);
	want_file_digest(data, (struct hc_seg[]){ { 0, HC_M, false } }, 1,
			 want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(blocks_are(&o, data, HC_M, tail_blocks, 4, HC_B));
	mu_check(o.nextents == 2);
	mu_check(extent_is(&o, 0, 0, HC_M, 512 * HC_K, data, 512 * HC_K));
	mu_check(o.extents[1].len == 0);
	free(data);

	data = hc_file(9 * HC_M, gap, 2);
	f = (struct mem_file){ .data = data, .size = 9 * HC_M };
	o = (struct hc_out){0};
	hc_run(&p, &f, gap, 2, &o);
	mu_check(o.res == HASH_DONE && o.off == 9 * HC_M);
	want_file_digest(data, (struct hc_seg[]){
				{ 0, HC_B, false },
				{ HC_B, 8 * HC_M - HC_B, true },
				{ 8 * HC_M, HC_M, false } }, 3, want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(f.bytes_read == HC_B);	/* the tail was faked */
	mu_check(blocks_are(&o, data, 9 * HC_M, gap_blocks, 1, HC_B));
	mu_check(o.nextents == 2 && o.extents[1].len == 0);
	free(data);
}

/*
 * (e) A run stopped at a checkpoint and resumed from it, with the checksum
 * states saved and restored as the hashfile carries them, stores what one
 * straight run stores: the rows the checkpoint took plus the resumed run's,
 * and the same file digest (#159). Stopped once inside the first extent and
 * once inside the second, past a partial-block hole, so the extent digest in
 * flight rides along each time and names its extent.
 */
MU_TEST(test_hash_core_resumes_a_checkpoint_to_the_same_digests) {
	const size_t size = 4 * HC_M - 1000;
	const uint64_t e1 = 12 * HC_B + 64 * HC_K;
	const struct fm_rec recs[] = {
		{ 0, HC_M, 12 * HC_B, 0 },
		{ e1, 8 * HC_M, 4 * HC_M - e1, FIEMAP_EXTENT_LAST } };
	const uint64_t stops[] = { 1, 2 * HC_M };
	const uint64_t stop_ext[] = { 0, e1 };
	uint64_t blocks[32];
	char *data = hc_file(size, recs, 2);
	struct hash_params p = hc_params();
	unsigned char want[DIGEST_LEN];

	for (unsigned int k = 0; k < 32; k++)
		blocks[k] = (uint64_t)k * HC_B;
	want_file_digest(data, (struct hc_seg[]){ { 0, size, false } }, 1,
			 want);

	for (unsigned int s = 0; s < 2; s++) {
		struct mem_file f = { .data = data, .size = size };
		struct hc_out o = { .stop_at = stops[s] };
		size_t len = running_checksum_state_size();
		struct hash_core hc;
		struct hash_buffer buf;
		struct running_checksum *fc, *ec;

		hc_run(&p, &f, recs, 2, &o);
		mu_check(o.res == HASH_STOPPED);
		mu_check(o.stopped_at > 0 && o.stopped_at < size);
		mu_check(o.ext.saved && o.ext.loff == stop_ext[s]);
		mu_check(o.ext.len == recs[s].len);

		fc = running_checksum_restore(o.file_state, len);
		ec = running_checksum_restore(o.ext_state, len);
		mu_check(fc && ec);
		o.stop_at = 0;
		f.bytes_read = 0;
		hc_setup(&hc, &buf, &p, &f, &o, recs, 2);
		hash_core_resume(&hc, fc, ec, o.stopped_at);
		o.res = hash_core_run(&hc);
		hc_finish(&hc, &buf, &o);

		mu_check(o.res == HASH_DONE && o.off == size);
		mu_check(f.bytes_read == size - o.stopped_at);
		mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
		mu_check(o.nextents == 2);
		mu_check(extent_is(&o, 0, 0, HC_M, 12 * HC_B, data, 12 * HC_B));
		mu_check(extent_is(&o, 1, e1, 8 * HC_M, 4 * HC_M - e1, data,
				   size - e1));
		mu_check(blocks_are(&o, data, size, blocks, 32, HC_B));
		free(o.file_state);
		free(o.ext_state);
	}
	free(data);
}

/*
 * (f) The edges: an empty file (nothing read, the digest of nothing), a file
 * under one block (one short block, its extent past EOF), and files that are
 * one big hole, block-aligned or not: a descriptor and not one byte read
 * (#87), and finished at an unaligned EOF (#152).
 */
MU_TEST(test_hash_core_hashes_empty_tiny_and_all_hole_files) {
	const struct fm_rec tiny[] = { { 0, HC_M, 8192, FIEMAP_EXTENT_LAST } };
	const uint64_t tiny_blocks[] = { 0 };
	const size_t holes[] = { 10 * HC_M, 10 * HC_M + 123 };
	struct hash_params p = hc_params();
	unsigned char want[DIGEST_LEN];
	struct mem_file f;
	struct hc_out o = {0};
	char *data;

	data = hc_file(0, NULL, 0);
	f = (struct mem_file){ .data = data, .size = 0 };
	hc_run(&p, &f, NULL, 0, &o);
	mu_check(o.res == HASH_DONE && o.off == 0);
	want_file_digest(data, NULL, 0, want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(f.reads == 0 && o.nblocks == 0 && o.nextents == 0);
	free(data);

	data = hc_file(5000, tiny, 1);
	f = (struct mem_file){ .data = data, .size = 5000 };
	o = (struct hc_out){0};
	hc_run(&p, &f, tiny, 1, &o);
	mu_check(o.res == HASH_DONE && o.off == 5000);
	want_file_digest(data, (struct hc_seg[]){ { 0, 5000, false } }, 1,
			 want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(blocks_are(&o, data, 5000, tiny_blocks, 1, HC_B));
	mu_check(o.nextents == 1 &&
		 extent_is(&o, 0, 0, HC_M, 8192, data, 5000));
	/* One read that reaches EOF says so: no pass short of it. */
	mu_check(f.reads == 1 && o.passes == 0);
	free(data);

	for (unsigned int h = 0; h < 2; h++) {
		data = hc_file(holes[h], NULL, 0);
		f = (struct mem_file){ .data = data, .size = holes[h] };
		o = (struct hc_out){0};
		hc_run(&p, &f, NULL, 0, &o);
		mu_check(o.res == HASH_DONE && o.off == holes[h]);
		want_file_digest(data, (struct hc_seg[]){
					{ 0, holes[h], true } }, 1, want);
		mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
		mu_check(f.reads == 0);
		mu_check(o.nblocks == 0 && o.nextents == 0);
		mu_check(o.progress == holes[h]);
		free(data);
	}
}

/*
 * Block digests go to the sink a batch at a time once block_batch_max are
 * staged (#161), in file order, and the rest stays staged for the final
 * store. A failed flush fails the file whatever the sign of the error: a
 * positive SQLite code once passed for a count of bytes hashed.
 */
MU_TEST(test_hash_core_hands_full_block_batches_to_the_sink) {
	const struct fm_rec five[] = { { 0, HC_M, 5 * HC_B, FIEMAP_EXTENT_LAST } };
	const struct fm_rec short_tail[] = { { 0, HC_M, 3 * HC_B,
					       FIEMAP_EXTENT_LAST } };
	const uint64_t blocks[] = { 0, HC_B, 2 * HC_B, 3 * HC_B, 4 * HC_B };
	const int errs[] = { -1, 13 };
	struct hash_params p = hc_params();
	char *data = hc_file(5 * HC_B, five, 1);
	struct mem_file f = { .data = data, .size = 5 * HC_B };
	struct hc_out o = {0};

	p.block_batch_max = 2;
	hc_run(&p, &f, five, 1, &o);
	mu_check(o.res == HASH_DONE);
	mu_check(o.batches == 2 && o.batch_len[0] == 2 && o.batch_len[1] == 2);
	mu_check(blocks_are(&o, data, 5 * HC_B, blocks, 5, HC_B));

	for (unsigned int e = 0; e < 2; e++) {
		f = (struct mem_file){ .data = data, .size = 5 * HC_B };
		o = (struct hc_out){ .blocks_ret = errs[e] };
		hc_run(&p, &f, five, 1, &o);
		mu_check(o.res == HASH_BLOCKS_FAILED);
	}
	free(data);

	/* The flush the final partial block needs fails the same way. */
	data = hc_file(2 * HC_B + 100, short_tail, 1);
	f = (struct mem_file){ .data = data, .size = 2 * HC_B + 100 };
	o = (struct hc_out){ .blocks_ret = -1 };
	hc_run(&p, &f, short_tail, 1, &o);
	mu_check(o.res == HASH_LAST_BLOCK_FAILED);
	free(data);
}

/*
 * The switches: no block rows without block_hashes, no extent rows without
 * extent_hashes (only_whole_files), and skip_zeroes drops a block of zeroes
 * but not the extent it is in. The file digest is the same every time.
 */
MU_TEST(test_hash_core_params_choose_the_rows) {
	const struct fm_rec one[] = { { 0, HC_M, 3 * HC_B, FIEMAP_EXTENT_LAST } };
	const uint64_t nonzero[] = { 0, 2 * HC_B };
	char *data = hc_file(3 * HC_B, one, 1);
	struct mem_file f = { .data = data, .size = 3 * HC_B };
	struct hash_params p = hc_params();
	unsigned char want[DIGEST_LEN];
	struct hc_out o = {0};

	memset(data + HC_B, 0, HC_B);
	want_file_digest(data, (struct hc_seg[]){ { 0, 3 * HC_B, false } }, 1,
			 want);

	p.block_hashes = false;
	hc_run(&p, &f, one, 1, &o);
	mu_check(o.nblocks == 0 && o.nextents == 1);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);

	p = hc_params();
	p.extent_hashes = false;
	o = (struct hc_out){0};
	hc_run(&p, &f, one, 1, &o);
	mu_check(o.nblocks == 3 && o.nextents == 0);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);

	p = hc_params();
	p.skip_zeroes = true;
	o = (struct hc_out){0};
	hc_run(&p, &f, one, 1, &o);
	mu_check(blocks_are(&o, data, 3 * HC_B, nonzero, 2, HC_B));
	mu_check(o.nextents == 1 &&
		 extent_is(&o, 0, 0, HC_M, 3 * HC_B, data, 3 * HC_B));
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	free(data);
}

/*
 * skip_zeroes goes for the final partial block too, however short, and only
 * when all of it is zeroes.
 */
MU_TEST(test_hash_core_skip_zeroes_skips_a_partial_block) {
	const uint64_t blocks[] = { 0, HC_B };
	const size_t tails[] = { 1, 3, 5000 };
	char stale[] = { 0, 1, 1, 1 };

	/* What is behind a short tail is an earlier read's. */
	mu_check(is_block_zeroed(stale, 1) && !is_block_zeroed(stale, 2));
	for (unsigned int c = 0; c < ARRAY_SIZE(tails) * 2; c++) {
		const size_t size = HC_B + tails[c / 2];
		const struct fm_rec one[] = { { 0, HC_M, HC_B + 8 * HC_K,
						FIEMAP_EXTENT_LAST } };
		const bool zeroes = c % 2;
		char *data = hc_file(size, one, 1);
		struct mem_file f = { .data = data, .size = size };
		struct hash_params p = hc_params();
		struct hc_out o = {0};

		memset(data + HC_B, 0, tails[c / 2]);
		if (!zeroes)
			data[size - 1] = 1;
		p.skip_zeroes = true;
		hc_run(&p, &f, one, 1, &o);
		mu_check(o.res == HASH_DONE);
		mu_check(blocks_are(&o, data, size, blocks, zeroes ? 1 : 2,
				    HC_B));
		free(data);
	}
}

/*
 * How a run ends besides EOF: the sink's pass stops it, a read error carries
 * its errno out, and a file that shrank under the read ends short of its size
 * for the caller to see (it stores nothing then).
 */
MU_TEST(test_hash_core_reports_stops_errors_and_a_short_file) {
	const struct fm_rec one[] = { { 0, HC_M, 3 * HC_M, FIEMAP_EXTENT_LAST } };
	char *data = hc_file(3 * HC_M, one, 1);
	struct hash_params p = hc_params();
	struct mem_file f = { .data = data, .size = 3 * HC_M };
	struct hc_out o = { .stop_at = 1 };
	struct hash_core hc;
	struct hash_buffer buf;

	hc_run(&p, &f, one, 1, &o);
	mu_check(o.res == HASH_STOPPED && o.passes == 1);
	mu_check(o.stopped_at == HC_M);
	free(o.file_state);
	free(o.ext_state);

	f = (struct mem_file){ .data = data, .size = 3 * HC_M,
			       .fail_errno = EIO };
	o = (struct hc_out){0};
	hc_setup(&hc, &buf, &p, &f, &o, one, 1);
	o.res = hash_core_run(&hc);
	mu_check(o.res == HASH_READ_FAILED && hc.error == EIO);
	hc_finish(&hc, &buf, &o);

	f = (struct mem_file){ .data = data, .size = 3 * HC_M,
			       .shrunk_to = HC_M + 5 };
	o = (struct hc_out){0};
	hc_run(&p, &f, one, 1, &o);
	mu_check(o.res == HASH_DONE && o.off < 3 * HC_M);
	free(data);
}

/* The extent holding the last byte decides whether a file is inline. */
MU_TEST(test_hash_core_inlined) {
	/* Inline data is reported as long as the file: nothing past its end. */
	const struct fm_rec inl[] = { { 0, 0, 3000,
					FIEMAP_EXTENT_DATA_INLINE |
					FIEMAP_EXTENT_NOT_ALIGNED |
					FIEMAP_EXTENT_LAST } };
	/* A data extent, then the tail inline. */
	const struct fm_rec tail[] = { { 0, HC_M, 4096, 0 },
				       { 4096, 0, 904,
					 FIEMAP_EXTENT_DATA_INLINE |
					 FIEMAP_EXTENT_NOT_ALIGNED |
					 FIEMAP_EXTENT_LAST } };
	const struct fm_rec plain[] = { { 0, HC_M, 4096, FIEMAP_EXTENT_LAST } };
	struct hash_core hc = { .filesize = 3000 };

	hc.fiemap = mkmap(inl, 1);
	mu_check(hash_core_inlined(&hc));
	free(hc.fiemap);
	hc.fiemap = mkmap(tail, 2);
	hc.filesize = 5000;
	mu_check(hash_core_inlined(&hc));
	hc.filesize = 4096;	/* the last byte is in the data extent */
	mu_check(!hash_core_inlined(&hc));
	free(hc.fiemap);
	hc.filesize = 3000;
	hc.fiemap = mkmap(plain, 1);
	mu_check(!hash_core_inlined(&hc));
	free(hc.fiemap);
}

/*
 * A trailing hole shorter than one hash block is read with the data before
 * it, in the last read, and process_extents() runs off the last extent
 * inside that buffer. That is the end of the extents, not an error: taken for
 * one, the file stopped short of its size and was skipped as changed on every
 * run, like the floored trailing hole of #152.
 *
 *   data [0, 16K) | hole to 64K (EOF), -b 128K
 */
MU_TEST(test_hash_core_reads_a_short_trailing_hole_with_the_last_block) {
	const size_t size = 64 * HC_K;
	const struct fm_rec recs[] = { { 0, HC_M, 16 * HC_K,
					 FIEMAP_EXTENT_LAST } };
	const uint64_t blocks[] = { 0 };
	char *data = hc_file(size, recs, 1);
	struct mem_file f = { .data = data, .size = size };
	struct hash_params p = hc_params();
	struct hc_out o = {0};
	unsigned char want[DIGEST_LEN];

	hc_run(&p, &f, recs, 1, &o);
	mu_check(o.res == HASH_DONE && o.off == size);
	want_file_digest(data, (struct hc_seg[]){ { 0, size, false } }, 1,
			 want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(f.bytes_read == size);
	mu_check(blocks_are(&o, data, size, blocks, 1, HC_B));
	mu_check(o.nextents == 1 &&
		 extent_is(&o, 0, 0, HC_M, 16 * HC_K, data, 16 * HC_K));
	free(data);
}

/*
 * A final partial block that is all preallocated gets no row, like every whole
 * block that is; one that holds a byte of data does.
 *
 *   data [0, 128K) | preallocated [128K, 256K + 100) = EOF
 *   data [0, 256K + 50) in fs blocks | preallocated to 256K + 5000 = EOF
 */
MU_TEST(test_hash_core_gives_a_preallocated_partial_block_no_row) {
	const uint64_t blocks[] = { 0, HC_B, 2 * HC_B };
	const struct {
		uint64_t data_end;
		size_t size;
		unsigned int nblocks;
	} cases[] = {
		{ HC_B, 2 * HC_B + 100, 1 },
		{ 2 * HC_B + 4 * HC_K, 2 * HC_B + 5000, 3 },
	};

	for (unsigned int c = 0; c < ARRAY_SIZE(cases); c++) {
		const size_t size = cases[c].size;
		const struct fm_rec recs[] = {
			{ 0, HC_M, cases[c].data_end, 0 },
			{ cases[c].data_end, 4 * HC_M,
			  2 * HC_B + 8 * HC_K - cases[c].data_end,
			  FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_LAST } };
		char *data = hc_file(size, recs, 2);
		struct mem_file f = { .data = data, .size = size };
		struct hash_params p = hc_params();
		struct hc_out o = {0};
		unsigned char want[DIGEST_LEN];

		hc_run(&p, &f, recs, 2, &o);
		mu_check(o.res == HASH_DONE && o.off == size);
		want_file_digest(data, (struct hc_seg[]){ { 0, size, false } },
				 1, want);
		mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
		mu_check(blocks_are(&o, data, size, blocks, cases[c].nblocks,
				    HC_B));
		free(data);
	}
}

/*
 * A preallocated tail shorter than the read buffer, ending at EOF, is read
 * (as zeroes), not faked: a fake is a whole buffer, and one that ran past EOF
 * left the scan beyond the size and the file skipped as changed.
 *
 *   data [0, 1M) | preallocated [1M, 1.5M) = EOF
 */
MU_TEST(test_hash_core_reads_a_preallocated_tail_shorter_than_a_buffer) {
	const size_t size = HC_M + 512 * HC_K;
	const struct fm_rec recs[] = {
		{ 0, HC_M, HC_M, 0 },
		{ HC_M, 4 * HC_M, 512 * HC_K,
		  FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_LAST } };
	uint64_t blocks[8];
	char *data = hc_file(size, recs, 2);
	struct mem_file f = { .data = data, .size = size };
	struct hash_params p = hc_params();
	struct hc_out o = {0};
	unsigned char want[DIGEST_LEN];

	for (unsigned int k = 0; k < 8; k++)
		blocks[k] = (uint64_t)k * HC_B;
	hc_run(&p, &f, recs, 2, &o);
	mu_check(o.res == HASH_DONE && o.off == size);
	want_file_digest(data, (struct hc_seg[]){ { 0, size, false } }, 1,
			 want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(f.bytes_read == size);
	mu_check(o.progress == size);
	/* No block rows for the preallocated blocks, read or not. */
	mu_check(blocks_are(&o, data, size, blocks, 8, HC_B));
	mu_check(o.nextents == 2);
	mu_check(extent_is(&o, 0, 0, HC_M, HC_M, data, HC_M));
	mu_check(o.extents[1].len == 0);
	free(data);
}

/*
 * A checkpoint stores the staged rows and reuses the array from slot 0. The
 * preallocated extent's row that lands there next must say len 0 itself: the
 * slot still holds the data extent the checkpoint took, and a row left as it
 * was stores that extent a second time.
 *
 *   data [0, 2M) | preallocated [2M, 3M) = EOF; rows taken at 2M
 */
MU_TEST(test_hash_core_empties_a_reused_row_for_a_preallocated_extent) {
	const size_t size = 3 * HC_M;
	const struct fm_rec recs[] = {
		{ 0, HC_M, 2 * HC_M, 0 },
		{ 2 * HC_M, 8 * HC_M, HC_M,
		  FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_LAST } };
	char *data = hc_file(size, recs, 2);
	struct mem_file f = { .data = data, .size = size };
	struct hash_params p = hc_params();
	struct hc_out o = { .take_at = 2 * HC_M };
	unsigned char want[DIGEST_LEN];

	hc_run(&p, &f, recs, 2, &o);
	mu_check(o.res == HASH_DONE && o.off == size && o.taken);
	want_file_digest(data, (struct hc_seg[]){ { 0, size, false } }, 1,
			 want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(f.bytes_read == 2 * HC_M);	/* the tail was faked */
	mu_check(o.nextents == 2);
	mu_check(extent_is(&o, 0, 0, HC_M, 2 * HC_M, data, 2 * HC_M));
	mu_check(o.extents[1].len == 0);
	free(data);
}

/*
 * A hole of exactly one hash block, ending where the next extent starts on a
 * block boundary, is a whole-block hole: skipped, a descriptor in the digest
 * (#87). Off by one at that boundary, it was read and hashed as zeroes.
 *
 *   data [0, 128K) | hole [128K, 256K) | data [256K, 512K)
 */
MU_TEST(test_hash_core_skips_a_hole_of_exactly_one_block) {
	const size_t size = 4 * HC_B;
	const struct fm_rec recs[] = {
		{ 0, HC_M, HC_B, 0 },
		{ 2 * HC_B, 4 * HC_M, 2 * HC_B, FIEMAP_EXTENT_LAST } };
	const uint64_t blocks[] = { 0, 2 * HC_B, 3 * HC_B };
	char *data = hc_file(size, recs, 2);
	struct mem_file f = { .data = data, .size = size };
	struct hash_params p = hc_params();
	struct hc_out o = {0};
	unsigned char want[DIGEST_LEN];

	hc_run(&p, &f, recs, 2, &o);
	mu_check(o.res == HASH_DONE && o.off == size);
	want_file_digest(data, (struct hc_seg[]){
				{ 0, HC_B, false },
				{ HC_B, HC_B, true },
				{ 2 * HC_B, 2 * HC_B, false } }, 3, want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(f.bytes_read == 3 * HC_B);
	mu_check(blocks_are(&o, data, size, blocks, 3, HC_B));
	mu_check(o.nextents == 2);
	mu_check(extent_is(&o, 1, 2 * HC_B, 4 * HC_M, 2 * HC_B, data,
			   2 * HC_B));
	free(data);
}

/*
 * -b 96K leaves 64K of every 1 MiB read for the next one. The next read fills
 * only the room behind those leftovers, never a full buffer on top of them,
 * and every byte is read once. Plain contiguous data, so no hole caps a read.
 */
MU_TEST(test_hash_core_carries_leftovers_into_the_next_read) {
	const unsigned int bs = 96 * HC_K;
	const size_t size = 3 * HC_M + 5000;
	const struct fm_rec recs[] = { { 0, HC_M, size + 3192,
					 FIEMAP_EXTENT_LAST } };
	uint64_t blocks[33];
	char *data = hc_file(size, recs, 1);
	struct mem_file f = { .data = data, .size = size };
	struct hash_params p = hc_params();
	struct hc_out o = {0};
	unsigned char want[DIGEST_LEN];

	for (unsigned int k = 0; k < 33; k++)
		blocks[k] = (uint64_t)k * bs;
	p.blocksize = bs;
	hc_run(&p, &f, recs, 1, &o);
	mu_check(o.res == HASH_DONE && o.off == size);
	mu_check(f.max_read <= READ_BUF_LEN);
	mu_check(f.bytes_read == size);
	want_file_digest(data, (struct hc_seg[]){ { 0, size, false } }, 1,
			 want);
	mu_check(memcmp(o.digest, want, DIGEST_LEN) == 0);
	mu_check(blocks_are(&o, data, size, blocks, 33, bs));
	mu_check(o.nextents == 1 &&
		 extent_is(&o, 0, 0, HC_M, size + 3192, data, size));
	free(data);
}

/*
 * The staging arrays: one extent row per fiemap record, and a block array
 * sized from the hash blocks each mapped extent touches - not from the file
 * size, which a sparse file makes huge - capped at one more than the blocks
 * the size can hold and at one batch (#161), plus a slot.
 */
MU_TEST(test_hash_core_sizes_the_staging_rows_from_the_mapped_blocks) {
	struct {
		struct fm_rec recs[3];
		unsigned int n;
		size_t size;
		unsigned int batch;
		unsigned int want_blocks;
	} cases[] = {
		/* 5 blocks, 6 fit the size */
		{ { { 0, HC_M, 5 * HC_B, 0 } }, 1, 5 * HC_B, BLOCK_BATCH_MAX, 6 },
		/* the same, one batch of 2 */
		{ { { 0, HC_M, 5 * HC_B, 0 } }, 1, 5 * HC_B, 2, 3 },
		/* 1 TiB sparse, one 4K extent: one block */
		{ { { 0, HC_M, 4096, 0 } }, 1, 1ULL << 40, BLOCK_BATCH_MAX, 2 },
		/* half a block in, one block long: touches 2 */
		{ { { HC_B / 2, HC_M, HC_B, 0 } }, 1, 2 * HC_B, BLOCK_BATCH_MAX,
		  3 },
		/* two extents in one block count twice, three blocks of size */
		{ { { 0, HC_M, 4096, 0 }, { 8192, 2 * HC_M, 4096, 0 },
		    { HC_B, 3 * HC_M, 4096, 0 } }, 3, 2 * HC_B,
		  BLOCK_BATCH_MAX, 4 },
		/* an extent past a short size: capped at size / bsize + 1 */
		{ { { 0, HC_M, 8 * HC_B, 0 } }, 1, 100, BLOCK_BATCH_MAX, 2 },
	};

	for (unsigned int c = 0; c < ARRAY_SIZE(cases); c++) {
		struct hash_params p = hc_params();
		struct hash_core hc = {0};

		p.block_batch_max = cases[c].batch;
		hc.p = p;
		hc.filesize = cases[c].size;
		hc.fiemap = mkmap(cases[c].recs, cases[c].n);
		mu_check(hash_core_alloc_rows(&hc));
		mu_check(hc.rows.extents_count == cases[c].n);
		mu_check(hc.rows.blocks_count == cases[c].want_blocks);
		free(hc.fiemap);
		hash_core_free(&hc);
	}
}

/*
 * A checkpoint taken with no extent digest in flight (between extents, or in
 * a hole) says so: no extent state, whatever the caller's struct held. A
 * stale "saved" would have the resume look for an extent that is not there.
 */
MU_TEST(test_hash_core_saves_no_extent_state_between_extents) {
	const struct fm_rec one[] = { { 0, HC_M, HC_B, FIEMAP_EXTENT_LAST } };
	size_t len = running_checksum_state_size();
	unsigned char *fs = calloc(1, len), *es = calloc(1, len);
	struct hash_extent_state ext = { .loff = 7, .len = 9, .saved = true };
	struct hash_core hc = { .p = hc_params(), .filesize = HC_B };

	mu_check(fs && es);
	hash_core_start(&hc);
	hc.fiemap = mkmap(one, 1);
	mu_check(hash_core_save(&hc, fs, es, len, &ext) == 0);
	mu_check(!ext.saved && ext.loff == 0 && ext.len == 0);
	free(hc.fiemap);
	hash_core_free(&hc);
	free(fs);
	free(es);
}

MU_TEST(test_is_block_zeroed) {
	char block[100] = {0,};
	// Actual zeroed block
	mu_check(is_block_zeroed(&block, 100) == true);

	// Block has the same content, but not zeroed
	memset(block, 1, 100);
	mu_check(is_block_zeroed(&block, 100) == false);

	// Block do not have the same content
	block[50] = 50;
	mu_check(is_block_zeroed(NULL, 100) == false);

	/* Only the first `bsize` bytes count. */
	memset(block, 0, 100);
	block[60] = 1;
	mu_check(is_block_zeroed(&block, 60) == true);
	mu_check(is_block_zeroed(&block, 61) == false);
}

/*
 * A read buffer may be faked with zeroes only when no byte of it is data
 * (#273). Answering true for any buffer that merely reached a preallocated
 * extent gave two different files one digest.
 */
MU_TEST(test_is_area_ignored) {
	const uint32_t U = FIEMAP_EXTENT_UNWRITTEN, L = FIEMAP_EXTENT_LAST;
	const uint64_t K = 1024, M = 1024 * K;
	/* data [0, 512K), preallocated [512K, 1M) */
	const struct fm_rec tail[] = { { 0, 1 * M, 512 * K, 0 },
				       { 512 * K, 2 * M, 512 * K, U | L } };
	/* data [0, 64K), hole, preallocated [8M, 9M) */
	const struct fm_rec gap[] = { { 0, 1 * M, 64 * K, 0 },
				      { 8 * M, 2 * M, M, U | L } };
	/* preallocated [0, 4K), hole, preallocated [8K, 12K), data [12K, 16K) */
	const struct fm_rec mixed[] = { { 0, 1 * M, 4 * K, U },
					{ 8 * K, 2 * M, 4 * K, U },
					{ 12 * K, 3 * M, 4 * K, L } };
	struct fiemap *fm = mkmap(tail, 2);
	unsigned int cur = 0;

	mu_check(!is_area_ignored(fm, 0, M, NULL));	/* data, then prealloc */
	mu_check(is_area_ignored(fm, 512 * K, 512 * K, NULL));
	mu_check(!is_area_ignored(fm, 508 * K, 4 * K, NULL));	/* last data block */
	mu_check(is_area_ignored(fm, 512 * K, 4 * K, NULL));

	/* The hint is left at the extent the area starts in, not further on. */
	mu_check(!is_area_ignored(fm, 0, M, &cur));
	mu_check(cur == 0);
	mu_check(is_area_ignored(fm, 512 * K, 512 * K, &cur));
	mu_check(cur == 1);
	free(fm);

	/* On a hole, the next extent must start inside the area to count. */
	fm = mkmap(gap, 2);
	mu_check(!is_area_ignored(fm, 0, M, NULL));
	mu_check(!is_area_ignored(fm, 64 * K, M, NULL));
	mu_check(is_area_ignored(fm, 8 * M - 4 * K, 8 * K, NULL));
	free(fm);

	/* Holes between preallocated extents are fine; data anywhere is not. */
	fm = mkmap(mixed, 3);
	mu_check(is_area_ignored(fm, 0, 12 * K, NULL));
	mu_check(!is_area_ignored(fm, 0, 16 * K, NULL));
	mu_check(!is_area_ignored(fm, 8 * K, 8 * K, NULL));
	free(fm);
}

/*
 * Run process_extents() over one buffer holding [0, len) of a file laid out
 * as `recs`, with the file's bytes in `buf` (holes as zeroes, as a read gives
 * them). Leaves what it stored in `rows`; the caller frees rows->extents.
 */
static void extents_of(const struct fm_rec *recs, unsigned int n,
		       char *buf, size_t len, struct hash_rows *rows,
		       bool *csum_left)
{
	struct hash_buffer b = { .buf = buf, .size = len, .dl_len = len };
	struct hash_core hc = { .p = hc_params(), .buffer = &b,
				.filesize = len, .fiemap = mkmap(recs, n) };

	if (process_extents(&hc, len))
		abort();
	*csum_left = hc.extent_open;
	free(hc.fiemap);
	*rows = hc.rows;
}

/*
 * A hole that does not fill whole hash blocks is read, and comes back as
 * zeroes. They are no part of the extent after it, whose row says it starts
 * at fe_logical: hashed in, the same extent behind holes of different sizes
 * got a different digest each time and the extent pass never matched it.
 */
MU_TEST(test_an_extent_digest_leaves_out_the_hole_before_it) {
	const uint64_t K = 1024;
	/* hole [0, 64K), data [64K, 128K) */
	const struct fm_rec lead[] = { { 64 * K, 1024 * K, 64 * K,
					 FIEMAP_EXTENT_LAST } };
	/* data [0, 16K), hole, data [48K, 128K) */
	const struct fm_rec mid[] = { { 0, 1024 * K, 16 * K, 0 },
				      { 48 * K, 2048 * K, 80 * K,
					FIEMAP_EXTENT_LAST } };
	/* data [0, 16K), hole past the buffer, data [1M, 1M + 4K) */
	const struct fm_rec far[] = { { 0, 1024 * K, 16 * K, 0 },
				      { 1024 * K, 2048 * K, 4 * K,
					FIEMAP_EXTENT_LAST } };
	static char buf[128 * 1024];
	unsigned char want[DIGEST_LEN];
	struct hash_rows h = {0,};
	bool left;

	for (size_t i = 0; i < sizeof(buf); i++)
		buf[i] = (char)(i * 7 + 3);

	memset(buf, 0, 64 * K);
	extents_of(lead, 1, buf, sizeof(buf), &h, &left);
	mu_check(h.extents_index == 1);
	mu_check(h.extents[0].loff == 64 * K && h.extents[0].len == 64 * K);
	checksum_block(buf + 64 * K, 64 * K, want);
	mu_check(memcmp(h.extents[0].digest, want, DIGEST_LEN) == 0);
	free(h.extents);

	for (size_t i = 0; i < sizeof(buf); i++)
		buf[i] = (char)(i * 7 + 3);
	memset(buf + 16 * K, 0, 32 * K);
	h = (struct hash_rows){0,};
	extents_of(mid, 2, buf, sizeof(buf), &h, &left);
	mu_check(h.extents_index == 2);
	checksum_block(buf, 16 * K, want);
	mu_check(memcmp(h.extents[0].digest, want, DIGEST_LEN) == 0);
	mu_check(h.extents[1].loff == 48 * K && h.extents[1].len == 80 * K);
	checksum_block(buf + 48 * K, 80 * K, want);
	mu_check(memcmp(h.extents[1].digest, want, DIGEST_LEN) == 0);
	free(h.extents);

	/*
	 * The buffer ends in the hole: nothing of the next extent was read, so
	 * there is no digest in progress for a checkpoint to carry (#159).
	 */
	memset(buf + 16 * K, 0, sizeof(buf) - 16 * K);
	h = (struct hash_rows){0,};
	extents_of(far, 2, buf, sizeof(buf), &h, &left);
	mu_check(h.extents_index == 1);
	mu_check(!left);
	free(h.extents);
}

/*
 * Which gaps a binary older than FILE_HOLE_EXTENT_CHECKED read into the next
 * extent's digest. A row is rehashed for it, and an extent state such a binary
 * checkpointed after one is refused, so a "no" here is a digest kept for good.
 */
MU_TEST(test_hole_read_before) {
	const uint64_t B = DEFAULT_BLOCKSIZE, K = 1024;
	const uint32_t L = FIEMAP_EXTENT_LAST;
	/* Contiguous from 0, and a whole-block hole after whole-block data. */
	const struct fm_rec clean[] = { { 0, 1 * B, B, 0 },
					{ B, 2 * B, B, 0 },
					{ 3 * B, 4 * B, B, L } };
	/* A whole-block hole at the start of the file: skipped, too. */
	const struct fm_rec lead_aligned[] = { { B, 1 * B, B, L } };
	/* A hole at the start that ends mid-block. */
	const struct fm_rec lead_unaligned[] = { { 64 * K, 1 * B, B, L } };
	/* Data that ends mid-block, then a hole up to a block boundary. */
	const struct fm_rec after_short[] = { { 0, 1 * B, 16 * K, 0 },
					      { B, 2 * B, B, L } };
	/* Whole-block data, then a hole that ends mid-block. */
	const struct fm_rec into_block[] = { { 0, 1 * B, B, 0 },
					     { 2 * B + 4 * K, 2 * B, B, L } };
	/* A whole-block hole after a preallocated extent. */
	const struct fm_rec after_prealloc[] = {
		{ 0, 1 * B, B, FIEMAP_EXTENT_UNWRITTEN },
		{ 2 * B, 2 * B, B, L } };
	/* As after_short, with an extent after it that is no gap's end. */
	const struct fm_rec after_short_3[] = { { 0, 1 * B, 16 * K, 0 },
						{ B, 2 * B, B, 0 },
						{ 4 * B, 3 * B, B, L } };
	/* Data that ends mid-block, but no gap after it. */
	const struct fm_rec no_gap[] = { { 0, 1 * B, 16 * K, 0 },
					 { 16 * K, 2 * B, B, L } };
	struct fiemap *fm;

	fm = mkmap(clean, 3);
	mu_check(!hash_core_hole_read_before(fm, 0, B));
	mu_check(!hash_core_hole_read_before(fm, 1, B));
	mu_check(!hash_core_hole_read_before(fm, 2, B));
	free(fm);

	fm = mkmap(lead_aligned, 1);
	mu_check(!hash_core_hole_read_before(fm, 0, B));
	/* At another block size the same hole ends mid-block. */
	mu_check(hash_core_hole_read_before(fm, 0, 96 * K));
	free(fm);

	fm = mkmap(lead_unaligned, 1);
	mu_check(hash_core_hole_read_before(fm, 0, B));
	free(fm);

	fm = mkmap(after_short, 2);
	mu_check(hash_core_hole_read_before(fm, 1, B));
	free(fm);

	/* It is the extent *before* that decides. */
	fm = mkmap(after_short_3, 3);
	mu_check(hash_core_hole_read_before(fm, 1, B));
	mu_check(!hash_core_hole_read_before(fm, 2, B));
	free(fm);

	fm = mkmap(into_block, 2);
	mu_check(hash_core_hole_read_before(fm, 1, B));
	free(fm);

	fm = mkmap(after_prealloc, 2);
	mu_check(hash_core_hole_read_before(fm, 1, B));
	free(fm);

	fm = mkmap(no_gap, 2);
	mu_check(!hash_core_hole_read_before(fm, 1, B));
	free(fm);
}
