/*
 * Extent maps: the layout key, the sharing walk, and the ioctl wrapper.
 *
 * Compiled as part of tu_fiemap.c, which is where the sources these tests reach
 * into are #included.
 */
MU_TEST(test_get_extent) {
	/* Three data extents with holes between them:
	 * [0, 4k)   hole   [8k, 12k)   hole   [16k, 20k) */
	struct fm_rec recs[] = {
		{0, 0, 4096, 0}, {8192, 0, 4096, 0}, {16384, 0, 4096, 0}
	};
	struct fiemap *fm = mkmap(recs, ARRAY_SIZE(recs));

	/* Plain lookups (no cursor). */
	mu_check(get_extent(fm, 0, NULL) == &fm->fm_extents[0]);
	mu_check(get_extent(fm, 4095, NULL) == &fm->fm_extents[0]);
	mu_check(get_extent(fm, 4096, NULL) == &fm->fm_extents[1]); /* in hole -> next */
	mu_check(get_extent(fm, 8192, NULL) == &fm->fm_extents[1]);
	mu_check(get_extent(fm, 16384, NULL) == &fm->fm_extents[2]);
	mu_check(get_extent(fm, 20480, NULL) == NULL);             /* past EOF */

	/* A resume cursor must give identical answers for a monotonically
	 * increasing sequence of offsets (the scan access pattern). */
	unsigned int cur = 0;
	size_t offs[] = { 0, 4095, 4096, 8192, 12000, 16384, 19000 };
	for (unsigned int i = 0; i < ARRAY_SIZE(offs); i++)
		mu_check(get_extent(fm, offs[i], &cur) ==
			 get_extent(fm, offs[i], NULL));

	/* A stale cursor pointing past the target must still be correct
	 * (get_extent falls back to a full scan). */
	cur = 2;
	mu_check(get_extent(fm, 0, &cur) == &fm->fm_extents[0]);
	cur = 2;
	mu_check(get_extent(fm, 8192, &cur) == &fm->fm_extents[1]);

	/* Cursor already on the answer while loff sits in the hole just before
	 * it (the sparse scan resuming after a skipped hole): must resolve to
	 * that same extent, so the O(1) resume holds instead of rescanning. */
	cur = 1;
	mu_check(get_extent(fm, 4096, &cur) == &fm->fm_extents[1]);
	mu_check(cur == 1);

	free(fm);
}

/* Whether a map leaves some of a file out: what the scan calls a hole. */
MU_TEST(test_fiemap_has_hole) {
	const uint32_t U = FIEMAP_EXTENT_UNWRITTEN;
	const struct {
		struct fm_rec recs[2];
		unsigned int n;
		uint64_t size;
		bool want;
	} cases[] = {
		{ { {0} }, 0, 0, false },
		{ { {0} }, 0, 1, true },
		{ { { 0, 65536, 8192, 0 } }, 1, 8192, false },
		{ { { 0, 65536, 8192, 0 } }, 1, 5000, false },	/* past EOF */
		{ { { 0, 65536, 8192, 0 } }, 1, 8193, true },
		{ { { 4096, 65536, 4096, 0 } }, 1, 8192, true },
		{ { { 0, 65536, 4096, 0 }, { 4096, 131072, 4096, U } }, 2,
		  8192, false },
		{ { { 0, 65536, 4096, 0 }, { 8192, 131072, 4096, 0 } }, 2,
		  12288, true },
		/* preallocated past EOF, with a gap there */
		{ { { 0, 65536, 4096, 0 }, { 8192, 131072, 4096, U } }, 2,
		  4096, false },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		struct fiemap *fm = mkmap(cases[i].recs, cases[i].n);
		bool got = fiemap_has_hole(fm, cases[i].size);

		free(fm);
		mu_assert_int_eq((int)(i * 2 + cases[i].want),
				 (int)(i * 2 + got));
	}
}

/* Build both maps, compare, free. Keeps each case below to its records. */
MU_TEST(test_fiemap_layout_key) {
	const uint32_t SH = FIEMAP_EXTENT_SHARED;
	const uint32_t ENC = FIEMAP_EXTENT_ENCODED;
	unsigned char a[DIGEST_LEN], b[DIGEST_LEN];

	struct fm_rec two[] = {{0, 4096, 8192, 0}, {8192, 65536, 4096, 0}};

	mu_check(key_of(two, 2, 12288, a));

	/* The same layout, described identically, keys the same. */
	mu_check(key_of(two, 2, 12288, b));
	mu_check(memcmp(a, b, DIGEST_LEN) == 0);

	/* SHARED is a refcount property - deduping an unrelated file must not
	 * change what this file's content is. Same for the positional LAST. */
	struct fm_rec shared[] = {{0, 4096, 8192, SH},
				  {8192, 65536, 4096, SH | FIEMAP_EXTENT_LAST}};

	mu_check(key_of(shared, 2, 12288, b));
	mu_check(memcmp(a, b, DIGEST_LEN) == 0);

	/* Different storage, same shape: different key. */
	struct fm_rec moved[] = {{0, 4096, 8192, 0}, {8192, 69632, 4096, 0}};

	mu_check(key_of(moved, 2, 12288, b));
	mu_check(memcmp(a, b, DIGEST_LEN) != 0);

	/* Same records, different file size - a trailing hole fiemap never
	 * reports, and content the digest does cover. */
	mu_check(key_of(two, 2, 16384, b));
	mu_check(memcmp(a, b, DIGEST_LEN) != 0);

	/* A prefix of the same records must not collide with the whole. */
	mu_check(key_of(two, 1, 12288, b));
	mu_check(memcmp(a, b, DIGEST_LEN) != 0);

	/*
	 * Compressed extents are refused without the file's version (#287).
	 * This said they were fine because the address is only compared - but
	 * it is the extent's address, whatever offset of it the file
	 * references, so two files with different bytes can report identical
	 * records.
	 */
	struct fm_rec enc[] = {{0, 4096, 8192, ENC}};

	mu_check(!key_of(enc, 1, 8192, b));

	/*
	 * More extents than the stack buffer holds, so the heap path runs.
	 * LAYOUT_KEY_STACK_EXTENTS is 32 and every fixture above has one or
	 * two, so that branch - and the record-stride arithmetic that sizes
	 * both buffers - had never been reached.
	 *
	 * Only half of a stride mismatch is visible from here, and it is worth
	 * being exact about which. A stride *wider* than the loop's leaves the
	 * moved word past `bytes` and unhashed, so the last assertion below
	 * catches it. A stride *narrower* feeds the unwritten tail of the
	 * buffer to checksum_block(), which a plain run cannot see - that one
	 * belongs to the valgrind and ASAN legs, the same shape as the missing
	 * memset in running_checksum_init().
	 */
	{
		struct fm_rec many[40];
		unsigned char big[DIGEST_LEN], big2[DIGEST_LEN];

		for (unsigned int i = 0; i < ARRAY_SIZE(many); i++) {
			many[i].log = (uint64_t)i * 8192;
			many[i].phys = (uint64_t)(i + 100) * 4096;
			many[i].len = 4096;
			many[i].flags = 0;
		}

		/* Either side of the boundary, and well past it. */
		mu_check(key_of(many, LAYOUT_KEY_STACK_EXTENTS, 1u << 20, big));
		mu_check(key_of(many, LAYOUT_KEY_STACK_EXTENTS + 1, 1u << 20, big2));
		/* Different counts key differently - which rec[1] alone
		 * guarantees, so this is a sanity check on the fixture rather
		 * than a claim about the boundary. */
		mu_assert(memcmp(big, big2, DIGEST_LEN) != 0,
			  "one extent more than the stack holds keyed the same");

		mu_check(key_of(many, ARRAY_SIZE(many), 1u << 20, big));
		mu_check(key_of(many, ARRAY_SIZE(many), 1u << 20, big2));
		mu_assert(memcmp(big, big2, DIGEST_LEN) == 0,
			  "the heap path is not deterministic");

		/* And it still notices a moved address out there, which is the
		 * whole point of hashing every record rather than a summary. */
		many[ARRAY_SIZE(many) - 1].phys += 4096;
		mu_check(key_of(many, ARRAY_SIZE(many), 1u << 20, big2));
		mu_assert(memcmp(big, big2, DIGEST_LEN) != 0,
			  "a moved address in the last record did not change the key");
	}

	/* Records whose address means nothing, or nothing stable, are refused. */
	struct fm_rec inl[] = {{0, 0, 512, FIEMAP_EXTENT_DATA_INLINE}};
	struct fm_rec delalloc[] = {{0, 0, 8192, FIEMAP_EXTENT_DELALLOC}};
	struct fm_rec unknown[] = {{0, 0, 8192, FIEMAP_EXTENT_UNKNOWN}};
	struct fm_rec crypt[] = {{0, 4096, 8192, FIEMAP_EXTENT_DATA_ENCRYPTED}};
	/* No extent row is stored for this one, to check a donor by. */
	struct fm_rec unwritten[] = {{0, 4096, 8192, FIEMAP_EXTENT_UNWRITTEN}};

	mu_check(!key_of(inl, 1, 512, b));
	mu_check(!key_of(delalloc, 1, 8192, b));
	mu_check(!key_of(unknown, 1, 8192, b));
	mu_check(!key_of(crypt, 1, 8192, b));
	mu_check(!key_of(unwritten, 1, 8192, b));

	/* One bad record poisons the whole file, not just itself. */
	struct fm_rec mixed[] = {{0, 4096, 8192, 0},
				 {8192, 0, 4096, FIEMAP_EXTENT_DELALLOC}};

	mu_check(!key_of(mixed, 2, 12288, b));

	/* A file with no extents at all has no layout to speak of. */
	struct fiemap *empty = mkmap(two, 0);

	mu_check(!fiemap_layout_key(empty, 0, &(struct file_version){
				    .ino = 1, .btime = 1, .ctime = 1 }, b));
	mu_check(!fiemap_all_shared(empty));
	free(empty);
}

/*
 * One compressed record, wherever it is, and the key is of this version of this
 * inode: its records alone do not say which part of the extent it uses. A key
 * without any is of the storage, whoever's it is.
 */
MU_TEST(test_fiemap_layout_key_of_a_compressed_file_is_of_its_version) {
	const uint32_t ENC = FIEMAP_EXTENT_ENCODED;
	const struct file_version v = { .ino = 257, .btime = 5, .ctime = 9 };
	/* No two swapped fields give the same words. */
	const struct file_version other[] = {
		{ .ino = 258, .btime = 5, .ctime = 9 },
		{ .ino = 257, .btime = 6, .ctime = 9 },
		{ .ino = 257, .btime = 5, .ctime = 10 },
	};
	struct fm_rec recs[LAYOUT_KEY_STACK_EXTENTS + 8];
	/* One record, the most that fit on the stack, and more. */
	const unsigned int ns[] = { 1, LAYOUT_KEY_STACK_EXTENTS,
				    ARRAY_SIZE(recs) };

	for (unsigned int i = 0; i < ARRAY_SIZE(recs); i++)
		recs[i] = (struct fm_rec){ i * 8192ULL, (i + 100) * 4096ULL,
					   4096, 0 };
	/* The last record, and then the first: a plain one hides neither. */
	for (unsigned int k = 0; k < 2 * ARRAY_SIZE(ns); k++) {
		unsigned char a[DIGEST_LEN], b[DIGEST_LEN];
		unsigned int n = ns[k / 2], enc = k % 2 ? 0 : n - 1;
		const uint64_t size = 1 << 20;

		mu_check(key_of_version(recs, n, size, v, a));
		for (unsigned int i = 0; i < ARRAY_SIZE(other); i++) {
			mu_check(key_of_version(recs, n, size, other[i], b));
			mu_check(!memcmp(a, b, DIGEST_LEN));
		}

		recs[enc].flags = ENC;
		mu_check(!key_of_version(recs, n, size, (struct file_version){
					 .ino = v.ino, .ctime = v.ctime }, b));
		mu_check(key_of_version(recs, n, size, v, a));
		mu_check(key_of_version(recs, n, size, v, b));
		mu_check(!memcmp(a, b, DIGEST_LEN));
		for (unsigned int i = 0; i < ARRAY_SIZE(other); i++) {
			mu_check(key_of_version(recs, n, size, other[i], b));
			mu_check(memcmp(a, b, DIGEST_LEN) != 0);
		}
		recs[enc].flags = 0;
	}
}

/*
 * The digest a file's stored extent rows are compared with covers the records
 * the scan stores a row for, all of each, and no other.
 */
MU_TEST(test_fiemap_layout_digest_is_of_the_stored_records) {
	struct fm_rec r[] = {{0, 4096, 8192, FIEMAP_EXTENT_SHARED},
			     {8192, 0, 4096, FIEMAP_EXTENT_UNWRITTEN},
			     {12288, 65536, 4096, FIEMAP_EXTENT_ENCODED}};
	unsigned char want[DIGEST_LEN], got[DIGEST_LEN];
	struct running_checksum c;
	struct fiemap *fm = mkmap(r, 3);

	running_checksum_init(&c);
	layout_digest_add(&c, 0, 8192);
	layout_digest_add(&c, 12288, 4096);
	running_checksum_digest(&c, want);
	mu_check(fiemap_layout_digest(fm, got));
	mu_check(!memcmp(want, got, DIGEST_LEN));
	/* The same extents elsewhere are the same rows. */
	fm->fm_extents[2].fe_physical += 4096;
	mu_check(fiemap_layout_digest(fm, got));
	mu_check(!memcmp(want, got, DIGEST_LEN));
	for (int i = 0; i < 2; i++) {
		struct fiemap_extent *e = &fm->fm_extents[2];
		struct fiemap_extent was = *e;

		if (i == 0)
			e->fe_logical += 4096;
		else
			e->fe_length += 4096;
		mu_check(fiemap_layout_digest(fm, got));
		mu_check(memcmp(want, got, DIGEST_LEN));
		*e = was;
	}
	free(fm);
	fm = mkmap(&r[1], 1);
	mu_check(!fiemap_layout_digest(fm, got));
	mu_check(!fiemap_layout_digest(NULL, got));
	free(fm);
}

MU_TEST(test_fiemap_maps_share) {
	const uint32_t SH = FIEMAP_EXTENT_SHARED;
	const uint32_t ENC = FIEMAP_EXTENT_ENCODED;

	/* Identical single records over the whole range. */
	struct fm_rec one[] = {{0, 4096, 8192, SH}};

	mu_check(share(one, 1, 0, one, 1, 0, 8192));

	/* Different stored extent: not shared. */
	struct fm_rec elsewhere[] = {{0, 8192, 8192, SH}};

	mu_check(!share(one, 1, 0, elsewhere, 1, 0, 8192));

	/*
	 * The regression: same storage, but the destination's tail is split at
	 * the block boundary a previous dedupe stopped on.
	 */
	struct fm_rec whole[] = {{0, 4096, 12288, SH | ENC}};
	struct fm_rec split[] = {{0, 4096, 8192, SH | ENC},
				 {8192, 99999, 4096, ENC}};

	mu_check(share(whole, 1, 0, split, 2, 0, 8192));
	/* ... but not once the range reaches into the split-off part. */
	mu_check(!share(whole, 1, 0, split, 2, 0, 12288));

	/*
	 * Matching holes are shared: a sparse cache file is mostly hole, so the
	 * map simply stops before the end of the range.
	 */
	mu_check(share(one, 1, 0, one, 1, 0, 262144));

	/* A hole facing data is a real difference. */
	struct fm_rec then_data[] = {{0, 4096, 8192, SH}, {8192, 8192, 4096, 0}};

	mu_check(!share(one, 1, 0, then_data, 2, 0, 12288));

	/* Interior holes must line up on both sides. */
	struct fm_rec gapped[] = {{0, 4096, 4096, SH}, {8192, 8192, 4096, SH}};
	struct fm_rec packed[] = {{0, 4096, 4096, SH}, {4096, 8192, 4096, SH}};

	mu_check(share(gapped, 2, 0, gapped, 2, 0, 12288));
	mu_check(!share(gapped, 2, 0, packed, 2, 0, 12288));

	/* No stable physical location: never shared, whatever the offsets say. */
	struct fm_rec delalloc[] = {{0, 0, 8192, FIEMAP_EXTENT_DELALLOC}};

	mu_check(!share(delalloc, 1, 0, delalloc, 1, 0, 8192));

	/*
	 * Ranges at different logical offsets, on the same stored extent at the
	 * same offset into it (the extent pass compares mid-file ranges).
	 */
	struct fm_rec at64k[] = {{65536, 4096, 8192, SH}};
	struct fm_rec at128k[] = {{131072, 4096, 8192, SH}};

	mu_check(share(at64k, 1, 65536, at128k, 1, 131072, 8192));

	/*
	 * A record that begins before the range: shared only when both sides
	 * start the same distance into the same stored extent.
	 */
	struct fm_rec big[] = {{0, 4096, 16384, SH}};
	struct fm_rec offset[] = {{4096, 4096, 12288, SH}};

	mu_check(share(big, 1, 8192, big, 1, 8192, 8192));
	mu_check(!share(big, 1, 8192, offset, 1, 8192, 4096));
}

/*
 * #471: uncompressed storage is an address, record start plus the offset into
 * the record, so equal addresses are the same bytes wherever the records begin
 * and end, and the walk goes on through boundaries only one side has.
 */
MU_TEST(test_fiemap_maps_share_by_address) {
	const uint32_t SH = FIEMAP_EXTENT_SHARED;

	/* A copy of [8192, 24576) of the target's extent, a file of its own. */
	struct fm_rec tgt[] = {{0, 1 << 20, 65536, 0}};
	struct fm_rec copy[] = {{0, (1 << 20) + 8192, 16384, SH}};

	mu_check(share(tgt, 1, 8192, copy, 1, 0, 16384));
	mu_check(share(copy, 1, 0, tgt, 1, 8192, 16384));
	mu_check(!share(tgt, 1, 4096, copy, 1, 0, 16384));

	/* Boundaries at 8192 and 16384 against one at 12288, both ways. */
	struct fm_rec thirds[] = {{0, 1 << 20, 8192, SH},
				  {8192, (1 << 20) + 8192, 8192, 0},
				  {16384, (1 << 20) + 16384, 8192, SH}};
	struct fm_rec halves[] = {{0, 1 << 20, 12288, 0},
				  {12288, (1 << 20) + 12288, 12288, SH}};

	mu_check(share(thirds, 3, 0, halves, 2, 0, 24576));
	mu_check(share(halves, 2, 0, thirds, 3, 0, 24576));

	/* The same start and the same end, with one block elsewhere between. */
	struct fm_rec moved[] = {{0, 1 << 20, 12288, 0},
				 {12288, 9 << 20, 4096, SH},
				 {16384, (1 << 20) + 16384, 8192, SH}};

	mu_check(!share(thirds, 3, 0, moved, 3, 0, 24576));
	mu_check(!share(moved, 3, 0, thirds, 3, 0, 24576));
	mu_check(share(thirds, 3, 0, moved, 3, 0, 12288));
}

/*
 * #471: a compressed record names its extent as a whole. A file on any part of
 * an extent the target is on keeps all of it, so which part does not matter,
 * nor how many records say so; an offset is never added to the address.
 */
MU_TEST(test_fiemap_maps_share_by_compressed_extent) {
	const uint32_t SH = FIEMAP_EXTENT_SHARED, ENC = FIEMAP_EXTENT_ENCODED;
	const uint64_t x = 1 << 20, y = x + 36864;

	/* The issue's: a request that ended inside the extent at x. */
	struct fm_rec tgt[] = {{0, x, 131072, SH | ENC},
			       {131072, y, 131072, SH | ENC}};
	struct fm_rec cut[] = {{0, x, 36864, SH | ENC},
			       {36864, x, 94208, SH | ENC},
			       {131072, y, 131072, SH | ENC}};

	mu_check(share(tgt, 2, 0, cut, 3, 0, 262144));
	mu_check(share(cut, 3, 0, tgt, 2, 0, 262144));

	/* y is where an offset of 36864 into x would be. */
	struct fm_rec other[] = {{0, x, 36864, SH | ENC},
				 {36864, y, 94208, ENC}};

	mu_check(!share(tgt, 2, 0, other, 2, 0, 131072));
	mu_check(!share(tgt, 2, 36864, tgt, 2, 131072, 4096));

	/* An address says nothing across the two kinds. */
	struct fm_rec plain[] = {{0, x, 131072, SH}};

	mu_check(!share(tgt, 2, 0, plain, 1, 0, 131072));
	mu_check(!share(plain, 1, 0, tgt, 2, 0, 131072));
}

/* The storage of a range of `n` records, in a fresh array. */
static GArray *storage_of(const struct fm_rec *r, unsigned int n, uint64_t off,
			  uint64_t len)
{
	GArray *out = g_array_new(FALSE, FALSE, sizeof(struct storage_piece));
	struct fiemap *fm = mkmap(r, n);

	fiemap_storage(fm, off, len, out);
	free(fm);
	return out;
}

static bool piece_is(const GArray *a, unsigned int i, uint64_t off,
		     uint64_t addr, uint64_t len)
{
	const struct storage_piece *p =
		&g_array_index(a, struct storage_piece, i);

	return p->off == off && p->addr == addr && p->len == len;
}

/* What releasing the destination frees while the target stays: its storage
 * less the target's, as account_freed() does it. */
static uint64_t unshared(const struct fm_rec *rt, unsigned int nt,
			 const struct fm_rec *rd, unsigned int nd,
			 uint64_t dest_off, uint64_t len)
{
	g_autoptr(GArray) t = storage_of(rt, nt, 0, len);
	g_autoptr(GArray) d = storage_of(rd, nd, dest_off, len);
	struct range_set freed = {0};
	uint64_t bytes = 0;

	for (unsigned int i = 0; i < d->len; i++) {
		struct storage_piece *p =
			&g_array_index(d, struct storage_piece, i);

		bytes += range_set_add(&freed, p->addr, p->addr + p->len);
	}
	for (unsigned int i = 0; i < t->len; i++) {
		struct range held = storage_held(
			&g_array_index(t, struct storage_piece, i));

		bytes -= range_set_remove(&freed, held.start, held.end);
	}
	range_set_free(&freed);
	return bytes;
}

/*
 * The pieces a range is stored in, cut to the range, each with the disk address
 * of its first byte: a record that begins before the range is entered part way.
 * A hole has none, nor has a record without an address: delayed and inline
 * data hold no block that a dedupe could free.
 */
MU_TEST(test_fiemap_storage_cuts_records_to_the_range) {
	struct fm_rec recs[] = {
		{0, 1 << 20, 16384, 0},
		{32768, 2 << 20, 8192, FIEMAP_EXTENT_SHARED},
		{40960, 0, 4096, FIEMAP_EXTENT_DELALLOC},
		{45056, 0, 4096, FIEMAP_EXTENT_DATA_INLINE},
		{49152, 0, 4096, FIEMAP_EXTENT_UNKNOWN},
		{53248, 3 << 20, 8192, 0},
	};
	g_autoptr(GArray) all = storage_of(recs, 6, 0, 61440);
	g_autoptr(GArray) mid = storage_of(recs, 6, 4096, 32768);
	g_autoptr(GArray) edge = storage_of(recs, 6, 16384, 16384);

	mu_assert_int_eq(3, all->len);
	mu_check(piece_is(all, 0, 0, 1 << 20, 16384));
	mu_check(piece_is(all, 1, 32768, 2 << 20, 8192));
	mu_check(piece_is(all, 2, 53248, 3 << 20, 8192));

	mu_assert_int_eq(2, mid->len);
	mu_check(piece_is(mid, 0, 0, (1 << 20) + 4096, 12288));
	mu_check(piece_is(mid, 1, 28672, 2 << 20, 4096));

	/* The records either side touch the hole, and are not in it. */
	mu_assert_int_eq(0, edge->len);
}

/*
 * A compressed extent's records all name its one address. The bytes of a piece
 * get addresses of their own, that no other extent's and no uncompressed
 * piece's meet, and whoever holds a part of the extent holds all of it: the
 * filesystem frees it whole.
 */
MU_TEST(test_fiemap_storage_of_a_compressed_extent) {
	const uint64_t phys = 4097 * 4096, k = 1024;
	const uint32_t ENC = FIEMAP_EXTENT_ENCODED;
	struct fm_rec recs[] = {
		{0, phys, 128 * k, ENC},
		{128 * k, phys + 4096, 128 * k, ENC},
		{256 * k, phys, 128 * k, 0},
	};
	g_autoptr(GArray) a = storage_of(recs, 3, 4 * k, 380 * k);
	struct storage_piece *p = &g_array_index(a, struct storage_piece, 0);
	struct range first, second, plain;

	mu_assert_int_eq(3, a->len);
	mu_check(p[0].off == 0 && p[0].len == 124 * k);
	mu_check(p[1].len == 128 * k && p[2].len == 128 * k);

	first = storage_held(&p[0]);
	second = storage_held(&p[1]);
	plain = storage_held(&p[2]);
	mu_check(first.end - first.start == 128 * k);
	mu_check(p[0].addr == first.start + 4 * k);
	mu_check(p[0].addr + p[0].len == first.end);
	mu_check(second.start == first.end);
	mu_check(second.end - second.start == 128 * k);
	mu_check(p[1].addr == second.start);
	mu_check(plain.start == phys && plain.end == phys + 128 * k);
	mu_check(plain.end < first.start);
}

/*
 * Where a range has data: every record, whether it has an address or not, in
 * whole blocks but for the range's own end, so no call starts inside a block.
 * Without a map all of it may be data.
 */
MU_TEST(test_fiemap_data_covers_every_record_in_whole_blocks) {
	struct fm_rec recs[] = {
		{0, 1 << 20, 8192, 0},
		{40960, 0, 4096, FIEMAP_EXTENT_DELALLOC},
		{81920, 0, 1, FIEMAP_EXTENT_DATA_INLINE},
		{122880, 2 << 20, 8192, 0},
	};
	struct fiemap *fm = mkmap(recs, 4);
	struct range_set data = {0};
	struct range r;

	fiemap_data(fm, 4096, 122880, 4096, &data);
	mu_check(range_set_next(&data, 0, &r) && r.start == 0 && r.end == 4096);
	mu_check(range_set_next(&data, r.end, &r) &&
		 r.start == 36864 && r.end == 40960);
	mu_check(range_set_next(&data, r.end, &r) &&
		 r.start == 77824 && r.end == 81920);
	mu_check(range_set_next(&data, r.end, &r) &&
		 r.start == 118784 && r.end == 122880);
	mu_check(!range_set_next(&data, r.end, &r));
	range_set_free(&data);

	/* Larger blocks than the records; the range ends inside one. */
	fiemap_data(fm, 0, 45000, 16384, &data);
	mu_check(range_set_next(&data, 0, &r) && r.start == 0 && r.end == 16384);
	mu_check(range_set_next(&data, r.end, &r) &&
		 r.start == 32768 && r.end == 45000);
	mu_check(!range_set_next(&data, r.end, &r));
	range_set_free(&data);

	fiemap_data(NULL, 4096, 10000, 4096, &data);
	mu_check(range_set_next(&data, 0, &r) && r.start == 0 && r.end == 10000);
	range_set_free(&data);
	free(fm);
}

/* How much of a range's start is inline: whole blocks, no more than the range,
 * and 0 when the inline data is not where the range starts. */
MU_TEST(test_fiemap_inline_head) {
	struct fm_rec recs[] = {
		{0, 0, 1, FIEMAP_EXTENT_DATA_INLINE | FIEMAP_EXTENT_ENCODED},
		{4096, 1 << 20, 8192, FIEMAP_EXTENT_ENCODED},
		{16384, 0, 4096, FIEMAP_EXTENT_DATA_INLINE},
	};
	struct fiemap *fm = mkmap(recs, 3);

	mu_check(fiemap_inline_head(fm, 0, 12288, 4096) == 4096);
	mu_check(fiemap_inline_head(fm, 0, 60, 4096) == 60);
	mu_check(fiemap_inline_head(fm, 4096, 16384, 4096) == 0);
	mu_check(fiemap_inline_head(fm, 12288, 8192, 4096) == 0);
	mu_check(fiemap_inline_head(fm, 12288, 4096, 4096) == 0);
	mu_check(fiemap_inline_head(fm, 20480, 4096, 4096) == 0);
	mu_check(fiemap_inline_head(NULL, 0, 4096, 4096) == 0);
	free(fm);
}

/*
 * How much deduping a destination frees, the figure a run reports as
 * reclaimed. The kernel's own byte count cannot answer it: FIDEDUPERANGE
 * reports the whole compared length even for a range that already shared the
 * target's storage (#187).
 */
MU_TEST(test_fiemap_storage_measures_what_a_dedupe_frees) {
	const uint32_t SH = FIEMAP_EXTENT_SHARED;
	const uint64_t other_at = 1 << 20;
	struct fm_rec tgt[] = {{0, 4096, 8192, SH}};
	struct fm_rec other[] = {{0, other_at, 8192, 0}};

	/* Already on the target's extent: nothing. A copy of its own: all. */
	mu_check(unshared(tgt, 1, tgt, 1, 0, 8192) == 0);
	mu_check(unshared(tgt, 1, other, 1, 0, 8192) == 8192);

	/*
	 * The case the reported figure got wrong: half the destination already
	 * sits on the target's extent, so only the other half is duplicated.
	 */
	struct fm_rec half[] = {{0, 4096, 4096, SH}, {4096, other_at, 4096, 0}};

	mu_check(unshared(tgt, 1, half, 2, 0, 8192) == 4096);

	/* The target's second block, wherever the destination refers to it. */
	struct fm_rec elsewhere[] = {{0, 8192, 4096, SH}};

	mu_check(unshared(tgt, 1, elsewhere, 1, 0, 8192) == 0);

	/* One block twice in a destination is one block on the disk. */
	struct fm_rec twice[] = {{0, other_at, 4096, SH},
				 {4096, other_at, 4096, SH}};

	mu_check(unshared(tgt, 1, twice, 2, 0, 8192) == 4096);

	/* An all-hole target holds nothing, an all-hole destination frees
	 * nothing. */
	mu_check(unshared(NULL, 0, other, 1, 0, 8192) == 8192);
	mu_check(unshared(tgt, 1, NULL, 0, 0, 8192) == 0);

	/* A compressed extent the target refers to a part of is not freed. */
	struct fm_rec part[] = {{0, 4096, 4096, FIEMAP_EXTENT_ENCODED}};
	struct fm_rec whole[] = {{0, 4096, 8192, FIEMAP_EXTENT_ENCODED}};

	mu_check(unshared(part, 1, whole, 1, 0, 8192) == 0);
}

#define PROP_MAX_RECS	5
static unsigned int gen_layout(struct prop *p, struct fm_rec *out)
{
	unsigned int n = (unsigned int)prop_range(p, 1, PROP_MAX_RECS);
	uint64_t log = 0;

	for (unsigned int i = 0; i < n; i++) {
		if (prop_chance(p, 3))			/* a hole before it */
			log += PROP_BLOCK * prop_range(p, 1, 2);
		out[i].log = log;
		out[i].len = PROP_BLOCK * prop_range(p, 1, 3);
		/* A small pool of addresses, offset so that 0 - which fiemap
		 * uses for "nowhere" - is never one of them. */
		out[i].phys = PROP_BLOCK * prop_range(p, 100, 108);
		out[i].flags = prop_bool(p) ? FIEMAP_EXTENT_SHARED : 0;
		if (prop_chance(p, 40))
			out[i].flags |= FIEMAP_EXTENT_DELALLOC;
		log += out[i].len;
	}
	out[n - 1].flags |= FIEMAP_EXTENT_LAST;
	return n;
}

/*
 * fiemap.c's own definition, not a copy of it. This is a *gate* deciding which
 * cases a property applies to rather than an oracle, so the usual "restate it
 * independently so the test cannot agree with the bug" argument is inverted: a
 * drifted copy here makes the property vacuous or spuriously red.
 */
static bool layout_has_phys(const struct fm_rec *r, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++)
		if (r[i].flags & FIEMAP_NO_PHYS)
			return false;
	return true;
}

/*
 * The shape #186 is about: one dedupe stopped on a block boundary, so the same
 * stored extent is described as two records here and one there. Returns the new
 * record count, or `n` unchanged where there is nothing to split.
 */
static unsigned int split_last_record(struct fm_rec *r, unsigned int n)
{
	if (n >= PROP_MAX_RECS || r[n - 1].len <= PROP_BLOCK)
		return n;
	r[n].log = r[n - 1].log + PROP_BLOCK;
	r[n].phys = r[n - 1].phys + PROP_BLOCK;
	r[n].len = r[n - 1].len - PROP_BLOCK;
	r[n].flags = r[n - 1].flags;
	r[n - 1].len = PROP_BLOCK;
	r[n - 1].flags &= ~(uint32_t)FIEMAP_EXTENT_LAST;
	return n + 1;
}

/*
 * A file as a list of blocks, each a block of a stored extent, for the
 * properties below: what the filesystem knows and fiemap tells only in part.
 */
#define	MB_BLOCKS	16
enum { MB_HOLE, MB_DELALLOC, MB_PLAIN1, MB_PLAIN2, MB_COMP1, MB_COMP2, MB_KINDS };
struct mb { unsigned int ext, off; };

static struct mb mb_any(struct prop *p)
{
	return (struct mb){ (unsigned int)prop_below(p, MB_KINDS),
			    (unsigned int)prop_below(p, 4) };
}

/* Blocks [from, to) of a file, in runs of up to 5 within one extent. */
static void mb_fill(struct prop *p, struct mb *b, unsigned int from,
		    unsigned int to)
{
	while (from < to) {
		struct mb m = mb_any(p);

		if (m.ext == MB_DELALLOC && !prop_chance(p, 8))
			m.ext = MB_PLAIN1;
		for (uint64_t n = prop_range(p, 1, 5); n && from < to; n--) {
			b[from++] = m;
			m.off++;
		}
	}
}

/*
 * The records fiemap has for such a file, cut at random where a filesystem may
 * report one or two. The compressed extents' addresses lie inside the first
 * plain one, a block apart, so that taking one kind for the other, or adding an
 * offset to a compressed one's, finds storage that seems to match.
 */
static unsigned int mb_map(struct prop *p, const struct mb *b,
			   struct fm_rec *out)
{
	static const uint64_t addr[MB_KINDS] = {
		[MB_PLAIN1] = 100, [MB_PLAIN2] = 200,
		[MB_COMP1] = 101, [MB_COMP2] = 102,
	};
	unsigned int n = 0;

	for (unsigned int i = 0; i < MB_BLOCKS; i++) {
		bool comp = b[i].ext >= MB_COMP1;

		if (b[i].ext == MB_HOLE)
			continue;
		if (i && b[i - 1].ext == b[i].ext &&
		    b[i - 1].off + 1 == b[i].off && !prop_chance(p, 5)) {
			out[n - 1].len += PROP_BLOCK;
			continue;
		}
		out[n].log = i * PROP_BLOCK;
		out[n].len = PROP_BLOCK;
		out[n].phys = b[i].ext == MB_DELALLOC ? 0 :
			      (addr[b[i].ext] + (comp ? 0 : b[i].off)) *
			      PROP_BLOCK;
		out[n].flags = comp ? FIEMAP_EXTENT_ENCODED :
			       b[i].ext == MB_DELALLOC ? FIEMAP_EXTENT_DELALLOC : 0;
		n++;
	}
	return n;
}

/* Whether moving a file from block `d` to the target's `t` frees nothing. */
static bool mb_same(struct mb t, struct mb d)
{
	if (t.ext != d.ext || t.ext == MB_DELALLOC)
		return false;
	return t.ext == MB_HOLE || t.ext >= MB_COMP1 || t.off == d.off;
}

/*
 * Two ranges share exactly if every block of them does: the same block of an
 * uncompressed extent, any two of one compressed extent, or two holes (#471).
 * Checked against the blocks, which know the offsets and not the records.
 */
MU_TEST(test_prop_maps_share_exactly_when_every_block_does) {
	unsigned int same = 0, differ = 0;

	declare_prop(p, 20000);

	while (prop_next(&p)) {
		struct mb tgt[MB_BLOCKS], dst[MB_BLOCKS];
		struct fm_rec rt[MB_BLOCKS], rd[MB_BLOCKS];
		unsigned int len = (unsigned int)prop_range(&p, 1, 10);
		unsigned int to = (unsigned int)prop_below(&p, MB_BLOCKS - len + 1);
		unsigned int fro = (unsigned int)prop_below(&p, MB_BLOCKS - len + 1);
		unsigned int nt, nd;
		bool expect = true;

		mb_fill(&p, tgt, 0, MB_BLOCKS);
		mb_fill(&p, dst, 0, MB_BLOCKS);
		memcpy(dst + fro, tgt + to, len * sizeof(*dst));
		if (prop_chance(&p, 3))	/* another part, for one of a plain one */
			dst[fro + prop_below(&p, len)].off++;
		if (prop_chance(&p, 3))
			dst[fro + prop_below(&p, len)] = mb_any(&p);

		for (unsigned int i = 0; i < len; i++)
			expect &= mb_same(tgt[to + i], dst[fro + i]);
		same += expect;
		differ += !expect;

		nt = mb_map(&p, tgt, rt);
		nd = mb_map(&p, dst, rd);
		prop_check(&p, share(rt, nt, to * PROP_BLOCK, rd, nd,
				     fro * PROP_BLOCK, len * PROP_BLOCK) == expect);
	}
	mu_check(same > 2000 && differ > 2000);
}

/* A file of these records, for the functions that map one themselves. */
static struct { const struct fm_rec *recs; unsigned int n; } rf;

static int rf_ioctl(int fd [[maybe_unused]], unsigned long request, void *arg)
{
	struct fiemap *fm = arg;
	unsigned int n = 0;

	if (request != FS_IOC_FIEMAP || !fm->fm_extent_count)
		abort();
	for (unsigned int i = 0; i < rf.n && n < fm->fm_extent_count; i++) {
		const struct fm_rec *r = &rf.recs[i];

		if (r->log + r->len <= fm->fm_start ||
		    r->log >= fm->fm_start + fm->fm_length)
			continue;
		fm->fm_extents[n++] = (struct fiemap_extent){
			.fe_logical = r->log, .fe_physical = r->phys,
			.fe_length = r->len, .fe_flags = r->flags };
	}
	fm->fm_mapped_extents = n;
	return 0;
}

static const struct dedupe_io_ops rf_ops = { .ioctl = rf_ioctl };

/* fiemap_range_poff() of a range of these records; UINT64_MAX for an error. */
static uint64_t poff_of(const struct fm_rec *recs, unsigned int n, uint64_t off,
			uint64_t len)
{
	uint64_t poff = 12345;

	rf.recs = recs;
	rf.n = n;
	return fiemap_range_poff(&rf_ops, 0, off, len, &poff) ? UINT64_MAX : poff;
}

/*
 * The address stored for a deduped range is that of the range, not of the
 * record it lies in, and there is none (0) unless one record covers it.
 */
MU_TEST(test_fiemap_range_poff_answers_for_the_whole_range) {
	const uint64_t at = 1 << 20;
	struct fm_rec recs[] = {
		{4096, at, 16384, 0},
		{20480, 5 * at, 8192, 0},
		{32768, 7 * at, 131072, FIEMAP_EXTENT_ENCODED},
		{163840, 0, 8192, FIEMAP_EXTENT_DELALLOC},
	};

	mu_check(poff_of(recs, 4, 4096, 16384) == at);
	mu_check(poff_of(recs, 4, 8192, 12288) == at + 4096);
	mu_check(poff_of(recs, 4, 8192, 4096) == at + 4096);
	mu_check(poff_of(recs, 4, 36864, 4096) == 7 * at);
	/* Into the next record, a hole behind it, a hole before it. */
	mu_check(poff_of(recs, 4, 4096, 20480) == 0);
	mu_check(poff_of(recs, 4, 20480, 12288) == 0);
	mu_check(poff_of(recs, 4, 0, 8192) == 0);
	/* No address to add an offset to. */
	mu_check(poff_of(recs, 4, 167936, 4096) == 0);
	mu_check(poff_of(recs, 4, 28672, 4096) == UINT64_MAX);
}

/*
 * Two ranges of one length with the same address are what fiemap_maps_share()
 * calls shared: the cull drops a member by its address alone, and one the exact
 * check would send to the kernel must not be among them (#186).
 */
MU_TEST(test_prop_ranges_of_one_address_share) {
	unsigned int equal = 0;

	declare_prop(p, 20000);

	while (prop_next(&p)) {
		struct mb tgt[MB_BLOCKS], dst[MB_BLOCKS];
		struct fm_rec rt[MB_BLOCKS], rd[MB_BLOCKS];
		uint64_t len = prop_range(&p, 1, 4), a, b;
		uint64_t to = prop_below(&p, MB_BLOCKS - len + 1);
		uint64_t fro = prop_below(&p, MB_BLOCKS - len + 1);
		unsigned int nt, nd;

		mb_fill(&p, tgt, 0, MB_BLOCKS);
		mb_fill(&p, dst, 0, MB_BLOCKS);
		if (prop_bool(&p))	/* the same first block */
			dst[fro] = tgt[to];
		if (prop_bool(&p))
			memcpy(dst + fro, tgt + to, len * sizeof(*dst));
		nt = mb_map(&p, tgt, rt);
		nd = mb_map(&p, dst, rd);

		a = poff_of(rt, nt, to * PROP_BLOCK, len * PROP_BLOCK);
		b = poff_of(rd, nd, fro * PROP_BLOCK, len * PROP_BLOCK);
		if (a != b || a == 0 || a == UINT64_MAX)
			continue;
		/* The model's compressed extents lie inside a plain one. */
		if (tgt[to].ext != dst[fro].ext)
			continue;
		equal++;
		prop_check(&p, share(rt, nt, to * PROP_BLOCK, rd, nd,
				     fro * PROP_BLOCK, len * PROP_BLOCK));
	}
	mu_check(equal > 1000);
}

/*
 * The convergence property, from the other end than test_dedupe_idempotent.py
 * reaches it: a range always already shares storage with *itself*, so a second
 * dedupe run over an unchanged tree submits nothing. #186 was three separate
 * ways for this to be false, and what made it survive so long is that the
 * summary reports bytes compared rather than bytes freed - the run says it
 * reclaimed gigabytes either way.
 *
 * Excludes only the records whose address means nothing, which the function
 * refuses by design.
 */
MU_TEST(test_prop_maps_share_with_themselves) {
	declare_prop(p, 20000);

	while (prop_next(&p)) {
		struct fm_rec recs[PROP_MAX_RECS];
		unsigned int n = gen_layout(&p, recs);
		uint64_t end = recs[n - 1].log + recs[n - 1].len;
		uint64_t off = PROP_BLOCK * prop_below(&p, 3);
		uint64_t len = PROP_BLOCK * prop_range(&p, 1, end / PROP_BLOCK + 2);

		if (!layout_has_phys(recs, n))
			continue;
		prop_check(&p, share(recs, n, off, recs, n, off, len));
	}
}

/*
 * A record the kernel cannot pin down poisons the whole comparison, wherever
 * it sits. Deduping past one would be submitted against an address that names
 * nothing - and unlike a miss, which costs one redundant ioctl, believing it
 * skips a dedupe that was real.
 */
MU_TEST(test_prop_maps_never_share_without_a_real_address) {
	declare_prop(p, 20000);

	while (prop_next(&p)) {
		struct fm_rec recs[PROP_MAX_RECS];
		unsigned int n = gen_layout(&p, recs);
		unsigned int bad = (unsigned int)prop_below(&p, n);
		uint64_t len;

		switch (prop_below(&p, 3)) {
		case 0: recs[bad].flags |= FIEMAP_EXTENT_UNKNOWN; break;
		case 1: recs[bad].flags |= FIEMAP_EXTENT_DELALLOC; break;
		default: recs[bad].flags |= FIEMAP_EXTENT_DATA_INLINE; break;
		}
		/* Long enough to reach the poisoned record, so the walk has to
		 * meet it rather than stopping short of it. */
		len = recs[bad].log + recs[bad].len;
		prop_check(&p, !share(recs, n, 0, recs, n, 0, len));
	}
}

/* The disk block behind block `b` of a layout, 0 for none; *data says whether
 * a record covers it at all. The plain reading of a map, block by block. */
static uint64_t layout_block(const struct fm_rec *r, unsigned int n, uint64_t b,
			     bool *data)
{
	uint64_t at = b * PROP_BLOCK;

	*data = false;
	for (unsigned int i = 0; i < n; i++) {
		if (at < r[i].log || at >= r[i].log + r[i].len)
			continue;
		*data = true;
		if (r[i].flags & FIEMAP_NO_PHYS)
			return 0;
		return (r[i].phys + at - r[i].log) / PROP_BLOCK;
	}
	return 0;
}

/* A second layout, mostly a variation on `src`: two drawn independently almost
 * never share anything. */
static unsigned int gen_variation(struct prop *p, const struct fm_rec *src,
				  unsigned int n, struct fm_rec *out)
{
	memcpy(out, src, n * sizeof(*src));
	switch (prop_below(p, 4)) {
	case 0:				/* identical */
		return n;
	case 1:				/* one address moved */
		out[prop_below(p, n)].phys += PROP_BLOCK;
		return n;
	case 2:				/* a split tail */
		return split_last_record(out, n);
	default:			/* something else entirely */
		return gen_layout(p, out);
	}
}

/*
 * What a dedupe frees is the disk blocks the destination is on and the target
 * is not, each once however often a range refers to it (#187, #191), counted
 * here block by block. And a range fiemap_maps_share() calls fully shared,
 * which is then skipped, has nothing to free. Not the converse: it compares
 * the ranges place by place, so a destination on the target's blocks in another
 * order frees nothing and is not shared.
 */
MU_TEST(test_prop_what_a_dedupe_frees_is_what_only_the_destination_is_on) {
	declare_prop(p, 20000);

	while (prop_next(&p)) {
		struct fm_rec tgt[PROP_MAX_RECS], dst[PROP_MAX_RECS];
		unsigned int nt = gen_layout(&p, tgt);
		unsigned int nd = gen_variation(&p, tgt, nt, dst);
		uint64_t blocks = prop_range(&p, 1, 10);
		uint64_t off = prop_below(&p, 3);
		uint64_t len = blocks * PROP_BLOCK, freed, expect = 0;
		bool only[128] = {0}, data;

		for (uint64_t b = 0; b < blocks; b++)
			only[layout_block(dst, nd, off + b, &data)] = true;
		for (uint64_t b = 0; b < blocks; b++)
			only[layout_block(tgt, nt, b, &data)] = false;
		for (unsigned int b = 1; b < ARRAY_SIZE(only); b++)
			expect += only[b] ? PROP_BLOCK : 0;

		freed = unshared(tgt, nt, dst, nd, off * PROP_BLOCK, len);
		prop_check(&p, freed == expect);
		if (share(tgt, nt, 0, dst, nd, off * PROP_BLOCK, len))
			prop_check(&p, freed == 0);
	}
}

/* A block of a range is data exactly if a record covers it. */
MU_TEST(test_prop_fiemap_data_is_all_but_the_holes) {
	declare_prop(p, 20000);

	while (prop_next(&p)) {
		struct fm_rec recs[PROP_MAX_RECS];
		unsigned int n = gen_layout(&p, recs);
		uint64_t off = prop_below(&p, 4), blocks = prop_range(&p, 1, 20);
		struct fiemap *fm = mkmap(recs, n);
		struct range_set set = {0};

		fiemap_data(fm, off * PROP_BLOCK, blocks * PROP_BLOCK,
			    PROP_BLOCK, &set);
		for (uint64_t b = 0; b < blocks; b++) {
			struct range r;
			bool data, in;

			layout_block(recs, n, off + b, &data);
			in = range_set_next(&set, b * PROP_BLOCK, &r) &&
			     r.start <= b * PROP_BLOCK;
			prop_check(&p, in == data);
			prop_check(&p, !in || r.end <= blocks * PROP_BLOCK);
		}
		range_set_free(&set);
		free(fm);
	}
}

/*
 * A tiny alphabet on purpose: with three letters and three metacharacters,
 * patterns and paths collide constantly, where a wide alphabet would generate
 * thousands of cases that match nothing and prove nothing.
 */
/* Paths tried against each compiled pattern. Compiling the automaton is nearly
 * the whole cost of a glob case, so this buys path coverage at no extra
 * regexes - and the suite's own speed matters here beyond the usual reason:
 * the mutation tool derives a mutant's hang timeout from how long a green run
 * takes, so a slow suite reclassifies slow mutants as hangs rather than
 * letting a test catch them. */
static void rows_of(const struct fm_rec *recs, unsigned int n,
		    struct extent_csum *out)
{
	for (unsigned int i = 0; i < n; i++) {
		out[i].loff = recs[i].log;
		out[i].poff = recs[i].phys;
		out[i].len = recs[i].len;
		memset(out[i].digest, (int)i + 1, DIGEST_LEN);
	}
}

/*
 * The re-check accepts exactly the layout it was given and nothing else.
 *
 * Misses are free and false hits are catastrophic: a wrong match copies one
 * file's digest onto another, and nothing downstream can tell that from a file
 * with no duplicate. So both halves are asserted for every generated layout -
 * that the records it stored match, and that no single-field change to any one
 * record still does.
 *
 * Not a tautology: one side is a `struct fiemap`, the other is the rows
 * dbfile_store_extent_hashes() wrote, and only the loop under test relates
 * them. A mutation inside it makes the two sides disagree rather than agreeing
 * with each other.
 */
MU_TEST(test_prop_a_layout_matches_only_itself) {
	declare_prop(p, 300);
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

	while (prop_next(&p)) {
		struct fm_rec recs[PROP_MAX_RECS], probe[PROP_MAX_RECS];
		struct extent_csum rows[PROP_MAX_RECS];
		unsigned int n = gen_layout(&p, recs);
		int64_t donor = prop_donor(db, &p);
		unsigned int k, field;

		rows_of(recs, n, rows);
		if (dbfile_store_extent_hashes(db, donor, n, rows))
			abort();

		memcpy(probe, recs, n * sizeof(*probe));
		prop_check(&p, layout_matches(db, donor, probe, n) == 1);

		/* One field of one record, moved by one block. */
		k = (unsigned int)prop_below(&p, n);
		field = (unsigned int)prop_below(&p, 3);
		if (field == 0)
			probe[k].log += PROP_BLOCK;
		else if (field == 1)
			probe[k].phys += PROP_BLOCK;
		else
			probe[k].len += PROP_BLOCK;
		prop_check(&p, layout_matches(db, donor, probe, n) == 0);

		/* A prefix of the donor is still a miss, both directions. */
		memcpy(probe, recs, n * sizeof(*probe));
		if (n > 1)
			prop_check(&p, layout_matches(db, donor, probe, n - 1) == 0);
	}
}

/*
 * The same *storage* described with different record boundaries reads as a
 * miss. Splitting one record in two covers byte for byte what the donor
 * covers, at the same addresses - so a check that reasoned about coverage
 * would say yes, and it must say no (#186 is the same confusion from the other
 * side, where treating two descriptions as different cost convergence).
 *
 * Its own property rather than a branch of the one above, because it is the
 * one case where "obviously the same bytes" and "the same records" part
 * company, and a generator has to be told to produce it.
 */
MU_TEST(test_prop_a_split_record_is_not_the_layout_it_covers) {
	declare_prop(p, 300);
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

	while (prop_next(&p)) {
		struct fm_rec recs[PROP_MAX_RECS], probe[PROP_MAX_RECS + 1];
		struct extent_csum rows[PROP_MAX_RECS];
		unsigned int n = gen_layout(&p, recs);
		int64_t donor;
		unsigned int k = (unsigned int)prop_below(&p, n);
		unsigned int i, j;
		uint64_t half;

		if (recs[k].len < 2 * PROP_BLOCK)
			continue;		/* nothing to split */
		half = recs[k].len / 2;

		donor = prop_donor(db, &p);
		rows_of(recs, n, rows);
		if (dbfile_store_extent_hashes(db, donor, n, rows))
			abort();

		for (i = 0, j = 0; i < n; i++) {
			probe[j++] = recs[i];
			if (i != k)
				continue;
			probe[j - 1].len = half;
			probe[j] = recs[i];
			probe[j].log += half;
			probe[j].len -= half;
			/* The address is left alone: fe_physical addresses a
			 * whole extent, so an offset into it means nothing on
			 * a compressed one. Same trap as fiemap_maps_share. */
			j++;
		}
		prop_check(&p, layout_matches(db, donor, probe, j) == 0);
	}
}

/*
 * Everything handed to dbfile_store_extent_hashes() comes back at the offsets
 * it was given, and nothing else does.
 *
 * The second clause is what makes the zero-length skip a property rather than
 * a case: an extent naming no bytes must not be stored at any count, at any
 * position in the array, including as the only element. The table above can
 * only ask that at the two shapes it writes down.
 *
 * Read back with SQL rather than through a loader, so a bind index shifted
 * consistently in both directions cannot round-trip.
 */
static void fm_close(struct fm_file *f)
{
	if (f->fd >= 0)
		close(f->fd);
	if (f->path[0])
		unlink(f->path);
}

MU_TEST(test_fiemap_maps_a_real_file) {
	_cleanup_(fm_close) struct fm_file f = fm_open(__func__, 1, false);
	_cleanup_(freep) struct fiemap *fm = NULL;
	unsigned int counted;
	uint64_t covered = 0;

	if (f.fd < 0)
		return;

	counted = fiemap_count_extents(f.fd, 0, ~0ULL);
	mu_assert(counted >= 1, "a written and fsynced file mapped no extents");

	fm = do_fiemap(f.fd);
	mu_check(fm != NULL);
	mu_assert(fm->fm_mapped_extents == counted,
		  "the mapping pass disagreed with the count pass");

	/* Ascending, non-overlapping, and covering what was written. The
	 * filesystem chooses how many records that takes. */
	for (unsigned int i = 0; i < fm->fm_mapped_extents; i++) {
		struct fiemap_extent *e = &fm->fm_extents[i];

		if (i == 0)
			mu_check(e->fe_logical == 0);
		else
			mu_assert(e->fe_logical >= fm->fm_extents[i - 1].fe_logical +
				  fm->fm_extents[i - 1].fe_length,
				  "extents came back out of order or overlapping");
		covered += e->fe_length;
	}
	mu_assert(covered >= f.size, "the extents do not cover the file");

	/*
	 * And the single-ioctl shortcut agrees with the full map. It exists so
	 * the dedupe rescan need not enumerate a huge file, so the one thing
	 * that must hold is that it answers the same as the long way round.
	 */
	{
		uint64_t poff = 0;

		mu_check(fiemap_range_poff(&dedupe_io_sys, f.fd, 0,
					   fm->fm_extents[0].fe_length, &poff) == 0);
		mu_assert(poff == fm->fm_extents[0].fe_physical,
			  "the shortcut disagreed with the full map");
	}
}

/*
 * Fewer slots than extents is what a file that gained extents between the
 * count pass and the map looks like. With no slots the kernel only counts and
 * reports the real number with nothing copied (#288), so every reader walked
 * past the buffer; with too few it fills them and stops, and the map looked
 * complete. Readers take running out of records for a hole, so two maps cut
 * at the same index compared their unknown tails as shared, and a destination
 * was skipped as already deduped. Either way the map must be redone in full,
 * never handed back short.
 */
MU_TEST(test_fiemap_map_never_claims_more_than_it_holds) {
	_cleanup_(fm_close) struct fm_file f = fm_open(__func__, 3, true);
	_cleanup_(freep) struct fiemap *full = NULL;
	_cleanup_(freep) struct fiemap *none = NULL;
	_cleanup_(freep) struct fiemap *one = NULL;
	unsigned int counted;

	if (f.fd < 0)
		return;
	counted = fiemap_count_extents(f.fd, 0, ~0ULL);
	mu_assert(counted >= 2,
		  "the sparse fixture mapped one extent, so no map can be short");
	full = do_fiemap(f.fd);
	mu_check(full != NULL);

	none = fiemap_map(&dedupe_io_sys, f.fd, 0, ~0ULL, 0);
	one = fiemap_map(&dedupe_io_sys, f.fd, 0, ~0ULL, 1);
	mu_assert(none != NULL && one != NULL,
		  "the file did not change, so the retry should have mapped it");
	mu_assert_int_eq(counted, none->fm_mapped_extents);
	mu_assert_int_eq(counted, one->fm_mapped_extents);
	mu_check(none->fm_mapped_extents <= none->fm_extent_count);
	mu_check(one->fm_mapped_extents <= one->fm_extent_count);
	mu_check(memcmp(one->fm_extents, full->fm_extents,
			counted * sizeof(struct fiemap_extent)) == 0);
}

/*
 * A file whose extent count the kernel gets wrong. Two extents that sit next to
 * each other on disk, the first also referenced by another file and the second
 * not, cloned one after the other into one file. btrfs counts without its
 * shared check, so the two have the same flags while it counts and merge into
 * one record; mapped, the first is SHARED and they stay two. That is a
 * deduplicated file, and a 50 GiB VM image was skipped as "extents changed
 * while mapping it" on every run.
 *
 * Where an extent lands is up to the allocator, so the pair is found by asking
 * fiemap rather than assumed. The donors are chunks of one file with a hole
 * between each, written back by one fsync: each chunk is its own extent, and
 * the allocations follow each other within one writeback. Separate donor
 * files, each fsynced in turn, left an I/O wait between two allocations, and
 * under a mutation replay's load (64 suites on one btrfs) other writers took
 * the space in between: 16% of the builds found no pair (#385).
 * Incompressible, since a compressed extent never merges with its neighbour.
 * Skipped where no pair turns up, and where the count is right (XFS).
 */
#define ADJ_DONORS	16
#define ADJ_LEN		(64 * 1024)

struct adj_file {
	int fd;			/* the file with the two extents */
	int keep;		/* the donor, still holding the first extent */
	char path[PATH_MAX];
	char keep_path[PATH_MAX];
};

static void adj_close(struct adj_file *f)
{
	if (f->fd >= 0)
		close(f->fd);
	if (f->keep >= 0)
		close(f->keep);
	if (f->path[0])
		unlink(f->path);
	if (f->keep_path[0])
		unlink(f->keep_path);
}

static int adj_mkstemp(char *path)
{
	int fd;

	if ((size_t)snprintf(path, PATH_MAX, "%s/oans-adj-XXXXXX",
			     test_scratch_dir()) >= PATH_MAX)
		abort();
	fd = mkstemp(path);
	if (fd < 0)
		abort();
	return fd;
}

/* A donor chunk: one plain record of exactly one chunk. */
static bool adj_chunk(const struct fiemap_extent *rec)
{
	return rec->fe_length == ADJ_LEN && rec->fe_logical % (2 * ADJ_LEN) == 0 &&
	       !(rec->fe_flags & ~FIEMAP_EXTENT_LAST);
}

static const char ADJ_NO_PAIR[] = "no two donor chunks were allocated back to back";

/*
 * One round of donors. Returns why the layout could not be built, or NULL
 * with f->fd holding it and f->keep the donor.
 */
static const char *adj_try(struct adj_file *f, uint64_t *seed)
{
	struct {
		struct fiemap fm;
		struct fiemap_extent ext[ADJ_DONORS + 1];
	} m = { .fm = { .fm_length = ~0ULL, .fm_extent_count = ADJ_DONORS + 1 } };
	struct fiemap_extent *recs = m.ext;
	_cleanup_(freep) uint64_t *buf = malloc(ADJ_LEN);
	const struct fiemap_extent *first = NULL, *second = NULL;

	if (!buf)
		abort();
	f->keep = adj_mkstemp(f->keep_path);
	for (int i = 0; i < ADJ_DONORS; i++) {
		for (size_t w = 0; w < ADJ_LEN / sizeof(*buf); w++) {
			*seed ^= *seed << 13;
			*seed ^= *seed >> 7;
			*seed ^= *seed << 17;
			buf[w] = *seed;
		}
		if (pwrite(f->keep, buf, ADJ_LEN, (off_t)i * 2 * ADJ_LEN) != ADJ_LEN)
			abort();
	}
	/* Punched, not skipped over: XFS reports a skipped gap as DELALLOC.
	 * Before the fsync, so the chunks still go out in one writeback. */
	for (int i = 1; i < ADJ_DONORS; i++)
		(void)fallocate(f->keep, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
				(off_t)(2 * i - 1) * ADJ_LEN, ADJ_LEN);
	if (ftruncate(f->keep, (off_t)(2 * ADJ_DONORS - 1) * ADJ_LEN) ||
	    fsync(f->keep))
		abort();
	if (ioctl(f->keep, FS_IOC_FIEMAP, &m.fm) < 0)
		return "the filesystem has no FIEMAP";
	for (uint32_t i = 0; i < m.fm.fm_mapped_extents && !first; i++)
		for (uint32_t j = 0; j < m.fm.fm_mapped_extents; j++)
			if (adj_chunk(&recs[i]) && adj_chunk(&recs[j]) &&
			    recs[i].fe_physical + ADJ_LEN == recs[j].fe_physical) {
				first = &recs[i];
				second = &recs[j];
				break;
			}
	if (!first)
		return ADJ_NO_PAIR;

	f->fd = adj_mkstemp(f->path);
	for (int k = 0; k < 2; k++) {
		struct file_clone_range r = {
			.src_fd = f->keep,
			.src_offset = (k ? second : first)->fe_logical,
			.src_length = ADJ_LEN,
			.dest_offset = (uint64_t)k * ADJ_LEN,
		};

		if (ioctl(f->fd, FICLONERANGE, &r) < 0)
			return "the filesystem cannot clone";
	}
	/* The donor lets go of the second, so only the first is still shared. */
	if (fallocate(f->keep, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
		      (off_t)second->fe_logical, ADJ_LEN))
		return "the filesystem cannot punch a hole";
	return NULL;
}

static struct adj_file adj_open(const char *name)
{
	struct adj_file f = { .fd = -1, .keep = -1 };
	uint64_t seed = 0x9e3779b97f4a7c15ULL;
	const char *why = NULL;

	/* Where the allocator puts a donor is up to it, so try a few rounds. */
	for (int round = 0; round < 8; round++) {
		why = adj_try(&f, &seed);
		if (why != ADJ_NO_PAIR)
			break;
		adj_close(&f);
		f = (struct adj_file){ .fd = -1, .keep = -1 };
	}
	if (!why) {
		struct {
			struct fiemap fm;
			struct fiemap_extent ext[4];
		} m = { .fm = { .fm_length = ~0ULL, .fm_extent_count = 4 } };

		if (ioctl(f.fd, FS_IOC_FIEMAP, &m.fm) < 0)
			abort();
		/* Only btrfs is known to count this short. */
		if (fiemap_count_extents(f.fd, 0, ~0ULL) >= m.fm.fm_mapped_extents)
			why = "the filesystem counts this layout right";
	}
	if (why) {
		printf("\n[fiemap] skipping %s: %s\n", name, why);
		adj_close(&f);
		f = (struct adj_file){ .fd = -1, .keep = -1 };
	}
	return f;
}

MU_TEST(test_fiemap_map_outgrows_a_short_count) {
	_cleanup_(adj_close) struct adj_file f = adj_open(__func__);
	_cleanup_(freep) struct fiemap *fm = NULL;

	if (f.fd < 0)
		return;
	fm = do_fiemap(f.fd);
	mu_assert(fm != NULL, "a file nobody writes was mapped as changed");
	mu_assert_int_eq(2, fm->fm_mapped_extents);
	mu_check(fm->fm_extents[0].fe_flags & FIEMAP_EXTENT_SHARED);
	mu_check(!(fm->fm_extents[1].fe_flags & FIEMAP_EXTENT_SHARED));
	mu_check(fm->fm_extents[1].fe_flags & FIEMAP_EXTENT_LAST);
}

/*
 * A file of three extents whose FS_IOC_FIEMAP the test can fail, and which
 * answers the first count short, as a file that gains an extent just then does:
 * the map's two slots come back full, and the kernel is asked about the rest.
 */
static struct {
	unsigned int calls;
	unsigned int fail_at;		/* 1-based call to fail; 0 none */
	unsigned int first_count;	/* what the first count answers */
	uint32_t flags[8];		/* fm_flags, per call */
	uint64_t start[8];		/* fm_start, per call */
} ff;

static int ff_ioctl(int fd, unsigned long request, void *arg)
{
	struct fiemap *fm = arg;
	unsigned int n = 0;

	if (fd != 77 || request != FS_IOC_FIEMAP || ff.calls >= 8)
		abort();
	ff.start[ff.calls] = fm->fm_start;
	ff.flags[ff.calls++] = fm->fm_flags;
	if (ff.calls == ff.fail_at) {
		errno = EIO;
		return -1;
	}
	for (unsigned int i = 0; i < 3; i++) {
		struct fiemap_extent e = {
			.fe_logical = i * 8192, .fe_length = 4096,
			.fe_physical = (i + 1) * 65536,
			.fe_flags = i == 2 ? FIEMAP_EXTENT_LAST : 0 };

		if (e.fe_logical + e.fe_length <= fm->fm_start ||
		    e.fe_logical - fm->fm_start >= fm->fm_length)
			continue;
		if (fm->fm_extent_count) {
			if (n == fm->fm_extent_count)
				break;
			fm->fm_extents[n] = e;
		}
		n++;
	}
	fm->fm_mapped_extents = n;
	if (ff.calls == 1 && ff.first_count)
		fm->fm_mapped_extents = ff.first_count;
	return 0;
}

static const struct dedupe_io_ops ff_ops = { .ioctl = ff_ioctl };

/*
 * An error from any of the ioctls behind a whole file's map is an error, with
 * its errno, and nothing printed: the caller names the file. The count of a
 * full map's tail failing was read as "no more extents", so the file was
 * stored with the extents that fit and counted as scanned; the first count
 * failing lost the flush (FIEMAP_FLAG_SYNC) without a word.
 */
MU_TEST(test_fiemap_a_failed_ioctl_fails_the_map) {
	/* count, map (2 slots), count of the tail, map (3 slots) */
	const unsigned int calls = 4;
	struct fiemap *fm;
	struct capture c;
	char *out, *err;
	unsigned int got[5];
	bool mapped[5];
	int errs[5];

	capture_start(&c);
	for (unsigned int i = 0; i <= calls; i++) {
		ff = (typeof(ff)){ .fail_at = i, .first_count = 2 };
		errno = 0;
		fm = map_whole_file(&ff_ops, 77);
		errs[i] = errno;
		mapped[i] = fm != NULL;
		got[i] = fm ? fm->fm_mapped_extents : 0;
		free(fm);
	}
	capture_stop(&c, &out, &err);
	mu_check(out[0] == '\0' && err[0] == '\0');
	g_free(out);
	g_free(err);

	mu_assert_int_eq(3, got[0]);
	/* One flush, and only the count of the tail starts past the head. */
	for (unsigned int i = 0; i < calls; i++) {
		mu_check(ff.flags[i] == (i == 0 ? FIEMAP_FLAG_SYNC : 0));
		mu_check((ff.start[i] == 0) == (i != 2));
	}
	for (unsigned int i = 1; i <= calls; i++) {
		mu_check(!mapped[i]);
		mu_assert_int_eq(EIO, errs[i]);
	}
}

/*
 * A range without extents is an answer, an empty map; an error is not, and says
 * so. A count alone has no other answer than 0.
 */
MU_TEST(test_fiemap_range_reports_an_error_but_not_a_hole) {
	_cleanup_(freep) struct fiemap *hole = NULL;
	struct fiemap *failed;
	unsigned int count, flags;
	char *out[3], *err[3];
	struct capture c;

	ff = (typeof(ff)){0};
	capture_start(&c);
	hole = do_fiemap_range(&ff_ops, 77, 4096, 4096);
	capture_stop(&c, &out[0], &err[0]);
	flags = ff.flags[0];

	ff = (typeof(ff)){ .fail_at = 1 };
	capture_start(&c);
	failed = do_fiemap_range(&ff_ops, 77, 0, 4096);
	capture_stop(&c, &out[1], &err[1]);

	capture_start(&c);
	count = fiemap_count_extents(-1, 0, 4096);
	capture_stop(&c, &out[2], &err[2]);

	mu_check(hole && hole->fm_mapped_extents == 0);
	mu_check(!failed);
	mu_assert_int_eq(0, flags);
	mu_assert_int_eq(0, count);
	mu_check(err[0][0] == '\0');
	mu_check(strstr(err[1], strerror(EIO)) != NULL);
	mu_check(strstr(err[2], strerror(EBADF)) != NULL);
	for (unsigned int i = 0; i < 3; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * The part of that decision the records alone can answer. A full buffer whose
 * last record is neither the file's last nor reaches the range's end is
 * "cannot tell", and only then is the kernel asked about the rest.
 */
MU_TEST(test_fiemap_map_complete) {
	const uint32_t LAST = FIEMAP_EXTENT_LAST;
	struct fm_rec three[] = {
		{0, 4096, 4096, 0}, {8192, 16384, 4096, 0}, {16384, 32768, 4096, 0}
	};
	struct fm_rec three_last[] = {
		{0, 4096, 4096, 0}, {8192, 16384, 4096, 0}, {16384, 32768, 4096, LAST}
	};
	struct fiemap *fm = mkmap(three, 3);
	struct fiemap *fl = mkmap(three_last, 3);

	/* Full buffer, tail unaccounted for: could be a hole, could be cut. */
	mu_check(!fiemap_map_complete(fm, 3, 0, 65536));
	mu_check(!fiemap_map_complete(fm, 3, 0, ~0ULL));
	/* Saturates rather than wrapping past the end of the address space. */
	mu_check(!fiemap_map_complete(fm, 3, 4096, ~0ULL));
	/* The file's last extent: nothing can follow it. */
	mu_check(fiemap_map_complete(fl, 3, 0, ~0ULL));
	/* The last record reaches the end of the range asked for. */
	mu_check(fiemap_map_complete(fm, 3, 0, 20480));
	mu_check(fiemap_map_complete(fm, 3, 8192, 10000));
	mu_check(!fiemap_map_complete(fm, 3, 8192, 12289));
	/* A slot to spare: the kernel ran out of extents before slots. */
	mu_check(fiemap_map_complete(fm, 4, 0, 65536));

	/* No slots: an empty answer is complete, a counted one is not (#288). */
	fm->fm_mapped_extents = 0;
	mu_check(fiemap_map_complete(fm, 0, 0, 65536));
	fm->fm_mapped_extents = 2;
	mu_check(!fiemap_map_complete(fm, 0, 0, 65536));
	mu_check(!fiemap_map_complete(fm, 1, 0, 65536));

	free(fm);
	free(fl);
}

/*
 * A range query maps the range asked for. A hole gets a map without records,
 * not NULL: the caller has to tell it from an error, after which nothing is
 * known of the range.
 */
MU_TEST(test_fiemap_range_answers_for_the_range_asked_for) {
	_cleanup_(fm_close) struct fm_file f = fm_open(__func__, 2, true);
	_cleanup_(freep) struct fiemap *first = NULL;
	/* Kept rather than discarded: on the branch where these assertions
	 * fail the map would otherwise leak, and the valgrind unit leg turns
	 * one clear failure into a failure plus an unrelated leak report. */
	_cleanup_(freep) struct fiemap *hole = NULL;
	_cleanup_(freep) struct fiemap *past = NULL;
	uint64_t poff = 0;

	if (f.fd < 0)
		return;

	/* The hole between the two written chunks. */
	hole = do_fiemap_range(&dedupe_io_sys, f.fd, FM_CHUNK, FM_CHUNK);
	mu_assert(hole != NULL, "a hole was reported as an error");
	mu_assert(hole->fm_mapped_extents == 0, "a hole was reported as an extent");
	mu_assert(fiemap_range_poff(&dedupe_io_sys, f.fd, FM_CHUNK, FM_CHUNK, &poff) == -1,
		  "the shortcut found an extent in a hole");

	/* Past the end of the file. */
	past = do_fiemap_range(&dedupe_io_sys, f.fd, f.size + FM_CHUNK, FM_CHUNK);
	mu_assert(past != NULL && past->fm_mapped_extents == 0,
		  "a range past EOF was not reported as empty");
	mu_check(do_fiemap_range(&dedupe_io_sys, -1, 0, FM_CHUNK) == NULL);
	mu_assert_int_eq(0, fiemap_count_extents(-1, 0, ~0ULL));

	/* The first chunk, which is there. */
	first = do_fiemap_range(&dedupe_io_sys, f.fd, 0, FM_CHUNK);
	mu_check(first != NULL);
	mu_assert(first->fm_mapped_extents >= 1, "the first chunk mapped nothing");
	mu_check(first->fm_extents[0].fe_logical == 0);
}

/*
 * Nothing is shared in a file nobody has deduplicated, and saying otherwise
 * would credit the run with space it never freed.
 *
 * This is the counter behind the "net change in shared extents" line. It
 * cannot be tested positively here - making an extent SHARED needs reflink,
 * which this filesystem may not have - but the negative is the direction that
 * matters: a false positive inflates a figure users read as disk saved.
 */
MU_TEST(test_fiemap_counts_nothing_shared_in_a_fresh_file) {
	_cleanup_(fm_close) struct fm_file f = fm_open(__func__, 2, true);
	_cleanup_(freep) struct fiemap *fm = NULL;
	uint64_t shared = 99;

	if (f.fd < 0)
		return;

	/*
	 * Establish that there was something to look at first. Without this,
	 * `shared == 0` is equally satisfied by fiemap mapping nothing at all -
	 * fiemap_count_shared() has nothing to walk then - so the
	 * test would stay green with fiemap_count_extents() stubbed to zero,
	 * and would say nothing about the SHARED test inside the loop.
	 */
	fm = do_fiemap_range(&dedupe_io_sys, f.fd, 0, f.size);
	mu_assert(fm != NULL && fm->fm_mapped_extents >= 1,
		  "the fixture mapped no extents, so nothing below is tested");

	mu_check(fiemap_count_shared(&dedupe_io_sys, f.fd, 0, f.size, &shared) == 0);
	mu_assert(shared == 0, "a freshly written file was reported as sharing");

	/* A range that is entirely hole answers zero rather than failing. */
	shared = 99;
	mu_check(fiemap_count_shared(&dedupe_io_sys, f.fd, FM_CHUNK, FM_CHUNK * 2, &shared) == 0);
	mu_check(shared == 0);
}
