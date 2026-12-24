/*
 * The extent search that --dedupe-options=partial runs.
 *
 * Compiled as part of tu_scan.c, which is where the sources these tests reach
 * into are #included.
 */
MU_TEST(test_block_len) {
	struct file_block block;
	struct filerec file;

	block.b_file = &file;

	// First block of the file
	file.size = 10 * 1024 * 1024;
	block.b_loff = 0;
	mu_check(block_len(&block) == blocksize);

	// block in the middle of the file, unaligned
	block.b_loff = 1;
	mu_check(block_len(&block) == blocksize);

	// block in the middle of the file, aligned
	block.b_loff = blocksize * 10;
	mu_check(block_len(&block) == blocksize);

	// block at the end of the file, which is aligned
	file.size = blocksize * 10;
	block.b_loff = blocksize * 9;
	mu_check(block_len(&block) == blocksize);

	// block at the end of the file, which is unaligned
	unsigned int extra = 10;
	file.size = blocksize * 10 + extra;
	block.b_loff = blocksize * 10;
	mu_check(block_len(&block) == extra);

	// loff is passed filesize
	file.size = blocksize * 10 + extra;
	block.b_loff = blocksize * 15;
	mu_check(block_len(&block) == 0);
}

#define FD_BLOCK	4096

/*
 * `blocksize` is a mutable global that block_len() reads, and an earlier test
 * leaves it at 100. Each of these sets it and puts it back, so they neither
 * depend on test order nor impose one.
 *
 * It is the only one that needs saving. The reachable code also reads `debug`,
 * which no test in this file assigns - a future one that does should save it
 * here too. The search's `same_file` is *not* read: only search_extent()
 * consults it, and these call compare_extents() directly.
 */
struct fd_fixture {
	struct hash_tree tree;
	struct results_tree res;
	unsigned int saved_blocksize;
};

static void fd_begin(struct fd_fixture *f)
{
	free_all_filerecs();
	init_hash_tree(&f->tree);
	init_results_tree(&f->res);
	f->saved_blocksize = blocksize;
	blocksize = FD_BLOCK;
}

/*
 * A cleanup handler: declare the fixture with _cleanup_(fd_end) and call
 * fd_begin() before anything can fail. mu_check() returns from the test, and
 * a fixture it skipped left the hash tree holding its filerecs, so the next
 * fd_begin()'s free_all_filerecs() aborted the whole run on the L4 ownership
 * check, and left blocksize at FD_BLOCK for every later test (#423).
 */
static void fd_end(struct fd_fixture *f)
{
	free_results_tree(&f->res);
	free_hash_tree(&f->tree);
	free_all_filerecs();
	blocksize = f->saved_blocksize;
}

/* Blocks at the offsets given, so a file can have a hole where nothing was
 * hashed. The file ends `tail` bytes into its last block, or on a block
 * boundary when `tail` is zero. */
static struct filerec *fd_file_at(struct fd_fixture *f, int64_t id,
				  const unsigned int *digests,
				  const uint64_t *offs, unsigned int n,
				  uint64_t tail)
{
	char name[64];
	struct filerec *file;

	snprintf(name, sizeof(name), "/tree/f%lld", (long long)id);
	file = filerec_new(name, id, offs[n - 1] + (tail ? tail : FD_BLOCK));
	if (!file)
		abort();
	for (unsigned int i = 0; i < n; i++) {
		unsigned char dg[DIGEST_LEN];

		digest_of(dg, digests[i]);
		if (insert_hashed_block(&f->tree, dg, file, offs[i]))
			abort();
	}
	return file;
}

/* The same, with the blocks packed contiguously from zero. */
static struct filerec *fd_file(struct fd_fixture *f, int64_t id,
			       const unsigned int *digests, unsigned int n,
			       uint64_t tail)
{
	uint64_t offs[8];

	if (n > ARRAY_SIZE(offs))
		abort();
	for (unsigned int i = 0; i < n; i++)
		offs[i] = FD_BLOCK * i;
	return fd_file_at(f, id, digests, offs, n, tail);
}

/* A block of a file by offset; aborts if there is none, which would mean the
 * fixture is broken rather than the code under test. */
static struct file_block *fd_block(struct filerec *file, uint64_t loff)
{
	struct file_block *b = first_filerec_block_from(file, loff);

	if (!b || b->b_loff != loff)
		abort();
	return b;
}

/* The search of the `len` bytes of `a` from `a_loff`, with work to spare. */
static struct extent_search fd_search(struct fd_fixture *f, struct filerec *a,
				      uint64_t a_loff, uint64_t len)
{
	struct file_block *first = fd_block(a, a_loff);

	return (struct extent_search){
		.file = a, .first = first, .todo = first, .end = a_loff + len,
		.free_start = true, .budget = UINT64_MAX, .res = &f->res };
}

static void fd_compare(struct fd_fixture *f, struct filerec *a, uint64_t a_loff,
		       struct filerec *b, uint64_t b_loff, uint64_t len)
{
	struct extent_search s = fd_search(f, a, a_loff, len);

	compare_extents(&s, fd_block(b, b_loff));
}

/*
 * A digest that differs in the middle ends the run there, and the search
 * resumes past it rather than stopping - so two separate runs become two
 * groups, not one long one and not one short one.
 */
MU_TEST(test_a_mismatch_splits_the_run_rather_than_ending_the_search) {
	_cleanup_(fd_end) struct fd_fixture f;
	/* Same, different, same-again: two runs of one block each. */
	static const unsigned int left[]  = { 1, 2, 3 };
	static const unsigned int right[] = { 1, 9, 3 };
	struct filerec *a, *b;
	struct rb_node *n;
	unsigned int groups = 0, seen = 0;

	fd_begin(&f);
	a = fd_file(&f, 1, left, ARRAY_SIZE(left), 0);
	b = fd_file(&f, 2, right, ARRAY_SIZE(right), 0);

	fd_compare(&f, a, 0, b, 0, FD_BLOCK * ARRAY_SIZE(left));

	/*
	 * Each matching block is its own group of exactly one block, and
	 * crucially neither *starts* at the mismatched block: a group running
	 * 4096..12287 would cover bytes that differ, which is what this found
	 * when it was first written.
	 */
	for (n = rb_first(&f.res.root); n; n = rb_next(n)) {
		struct dupe_extents *d =
			rb_entry(n, struct dupe_extents, de_node);
		struct extent *e;

		mu_check(d->de_len == FD_BLOCK);
		list_for_each_entry(e, &d->de_extents, e_list) {
			mu_check(e->e_loff == 0 || e->e_loff == FD_BLOCK * 2);
			seen |= e->e_loff == 0 ? 1u : 2u;
		}
		groups++;
	}
	mu_check(groups == 2);
	/* One group at each of the two matching offsets - not both at the same
	 * one, which the per-extent check above would allow. */
	mu_check(seen == 3);
	mu_check(f.res.num_extents == 4);	/* two members per group */
}

/*
 * The two sides are recorded separately, and asymmetric offsets are what makes
 * that observable.
 *
 * record_match() fills recs[], soff[] and eoff[] as pairs, one slot per file.
 * With both files laid out identically - which every other test here does,
 * because it is the natural fixture - slot 0 and slot 1 hold the same numbers,
 * so writing either into both, or reading the wrong one, changes nothing any
 * assertion can see. Putting the matching run at a different offset in each
 * file makes the two slots hold different values, and the pair of recorded
 * offsets then pins which is which.
 *
 * The length is checked too: record_match() ends the range at
 * `block_len(end) + end->b_loff - 1`, an *inclusive* offset, and
 * insert_result() reads a length back out of it as `endoff - startoff + 1`.
 * Those two have to agree, and an off-by-one either way files the group under
 * a length no other extent is filed under - where it silently meets nothing.
 */
MU_TEST(test_each_side_of_a_match_records_its_own_offsets) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int dg[] = { 1, 2, 3 };
	static const uint64_t early[] = { 0, FD_BLOCK, FD_BLOCK * 2 };
	static const uint64_t late[]  = { FD_BLOCK * 2, FD_BLOCK * 3, FD_BLOCK * 4 };
	struct filerec *a, *b;
	struct dupe_extents *d;
	struct extent *e;
	unsigned int seen = 0;

	fd_begin(&f);
	a = fd_file_at(&f, 1, dg, early, ARRAY_SIZE(dg), 0);
	b = fd_file_at(&f, 2, dg, late, ARRAY_SIZE(dg), 0);

	fd_compare(&f, a, 0, b, FD_BLOCK * 2, FD_BLOCK * 8);

	mu_check(f.res.num_dupes == 1);
	d = only_group(&f.res);
	mu_check(d->de_num_dupes == 2);
	mu_check(d->de_len == FD_BLOCK * 3);

	/*
	 * a's copy starts at 0 and b's at two blocks in - each from its own
	 * slot. A slot written from the wrong side puts both at one offset.
	 */
	list_for_each_entry(e, &d->de_extents, e_list) {
		if (e->e_file == a) {
			mu_check(e->e_loff == 0);
			seen |= 1u;
		} else if (e->e_file == b) {
			mu_check(e->e_loff == FD_BLOCK * 2);
			seen |= 2u;
		} else {
			mu_fail("an extent belonging to neither file");
		}
	}
	mu_check(seen == 3);	/* one member from each file, not two of one */
}

/*
 * A run stops where the blocks stop being contiguous, even though they still
 * match.
 *
 * Matching digests are not enough: the recorded range is a span of bytes in
 * both files, so a run that jumps a hole in either one describes bytes that
 * were never compared. The kernel byte-verifies and refuses the request, and
 * the parts that really did match go down with it.
 */
MU_TEST(test_a_run_stops_where_the_blocks_stop_being_contiguous) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int dg[] = { 1, 2, 3 };
	static const uint64_t gapless[] = { 0, FD_BLOCK, FD_BLOCK * 2 };
	/* Same three digests, but the third block sits past a hole. */
	static const uint64_t holed[]   = { 0, FD_BLOCK, FD_BLOCK * 3 };
	struct filerec *a, *b;
	struct dupe_extents *d;
	struct extent *e;

	fd_begin(&f);
	a = fd_file_at(&f, 1, dg, gapless, ARRAY_SIZE(dg), 0);
	b = fd_file_at(&f, 2, dg, holed, ARRAY_SIZE(dg), 0);

	fd_compare(&f, a, 0, b, 0, FD_BLOCK * 4);

	/*
	 * Exactly one group of exactly two blocks, starting at zero. The third
	 * pair matches on digest and is deliberately never recorded: reaching
	 * it would mean a range spanning b's hole, i.e. bytes that were never
	 * compared. Asserting only "not three blocks" would accept every
	 * found-too-short answer as well, which is half of what this is about.
	 */
	mu_check(f.res.num_dupes == 1);
	d = only_group(&f.res);
	mu_check(d->de_num_dupes == 2);
	mu_check(d->de_len == FD_BLOCK * 2);
	mu_check(f.res.num_extents == 2);
	list_for_each_entry(e, &d->de_extents, e_list)
		mu_check(e->e_loff == 0);
}

/*
 * Every run of equal blocks of the two ranges is recorded, and nothing else,
 * against a model that compares slot by slot.
 *
 * A slot is a block of a random digest or none at all: only blocks with a
 * duplicate are in the trees, so a differing block is usually a gap there, and
 * the search used to end at the first one. The two files start at different
 * offsets, so a side mix-up shows, and their gaps differ, so either side is
 * the one behind. The range compared ends anywhere, also inside a block: that
 * block is no part of any run.
 */
#define FD_SLOTS	10
MU_TEST(test_prop_the_search_finds_every_run_of_equal_blocks) {
	declare_prop(p, 400);

	while (prop_next(&p)) {
		_cleanup_(fd_end) struct fd_fixture f;
		unsigned int dg[2][FD_SLOTS], packed[2][FD_SLOTS];
		uint64_t offs[2][FD_SLOTS], base[2];
		struct filerec *file[2];
		uint64_t len = prop_range(&p, 1, FD_SLOTS * FD_BLOCK);
		unsigned int runs = 0, recorded = 0;
		struct rb_node *n;

		fd_begin(&f);
		for (unsigned int s = 0; s < 2; s++) {
			unsigned int k = 0;

			base[s] = (s * 20 + prop_below(&p, 5)) * FD_BLOCK;
			for (unsigned int i = 0; i < FD_SLOTS; i++) {
				/* 0: no block. The first pair matches, as the
				 * caller's always does. */
				dg[s][i] = i ? prop_below(&p, 3) : 1;
				if (!dg[s][i])
					continue;
				packed[s][k] = dg[s][i];
				offs[s][k++] = base[s] + i * FD_BLOCK;
			}
			file[s] = fd_file_at(&f, s + 1, packed[s], offs[s], k, 0);
		}
		fd_compare(&f, file[0], base[0], file[1], base[1], len);

		for (unsigned int i = 0; i < FD_SLOTS; ) {
			unsigned int e = i;
			bool found = false;

			while (e < FD_SLOTS && (e + 1) * FD_BLOCK <= len &&
			       dg[0][e] && dg[0][e] == dg[1][e])
				e++;
			if (e == i) {
				i++;
				continue;
			}
			for (n = rb_first(&f.res.root); n; n = rb_next(n)) {
				struct dupe_extents *d = rb_entry(n,
					struct dupe_extents, de_node);
				struct extent *x;
				unsigned int sides = 0;

				if (d->de_len != (e - i) * FD_BLOCK)
					continue;
				list_for_each_entry(x, &d->de_extents, e_list)
					for (unsigned int s = 0; s < 2; s++)
						if (x->e_file == file[s] &&
						    x->e_loff == base[s] +
								i * FD_BLOCK)
							sides |= 1u << s;
				found |= sides == 3;
			}
			prop_check(&p, found);
			runs++;
			i = e;
		}
		for (n = rb_first(&f.res.root); n; n = rb_next(n))
			recorded += rb_entry(n, struct dupe_extents,
					     de_node)->de_num_dupes;
		prop_check(&p, recorded == 2 * runs);
		prop_check(&p, f.res.num_extents == 2 * runs);
	}
}

/* The files of `res` that hold a member at `loff`. */
static unsigned int fd_members_at(struct results_tree *res, uint64_t loff)
{
	unsigned int n = 0;

	for (struct rb_node *r = rb_first(&res->root); r; r = rb_next(r)) {
		struct extent *e;

		list_for_each_entry(e, &rb_entry(r, struct dupe_extents,
						 de_node)->de_extents, e_list)
			n += e->e_loff == loff;
	}
	return n;
}

/*
 * The work past each pair's first gap has a limit per extent, or a block with
 * many copies (zeroes) would cost a walk over the extent for each. Up to the
 * gap it is free: every copy of the extent's first block is recorded.
 *
 * Block 1 has no copy, so going on costs one step per file, for block 2, and
 * only the last file has that one equal: at the limit it is still found.
 */
MU_TEST(test_going_on_after_a_gap_is_limited_per_extent) {
	static const unsigned int dg[] = { 1, 3 }, other[] = { 1, 9 };
	static const uint64_t offs[] = { 0, FD_BLOCK * 2 };
	const unsigned int limit = SEARCH_MAX_WALKS * 3;

	for (unsigned int over = 0; over < 2; over++) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct file_extent ext = { .loff = 0, .len = FD_BLOCK * 3 };
		const unsigned int others = limit - 1 + over;
		struct filerec *a;

		fd_begin(&f);
		a = fd_file_at(&f, 1, dg, offs, 2, 0);
		for (unsigned int i = 0; i < others; i++)
			fd_file_at(&f, i + 2, other, offs, 2, 0);
		fd_file_at(&f, others + 2, dg, offs, 2, 0);

		search_extent(a, &ext, &f.res);
		mu_check(fd_members_at(&f.res, 0) == others + 2);
		mu_check(fd_members_at(&f.res, FD_BLOCK * 2) == (over ? 0 : 2));
	}
}

/*
 * The same limit for a search that starts past the extent's first block, where
 * every step is paid: two per file here. The extent ends inside a block, and
 * the limit rounds that one up.
 */
MU_TEST(test_a_search_from_a_later_block_is_limited_per_extent) {
	static const unsigned int dg[] = { 1, 3 }, other[] = { 1, 9 };
	static const uint64_t offs[] = { FD_BLOCK, FD_BLOCK * 2 };
	const unsigned int limit = SEARCH_MAX_WALKS * 3;

	for (unsigned int over = 0; over < 2; over++) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct file_extent ext = { .loff = 0, .len = FD_BLOCK * 2 + 100 };
		const unsigned int others = limit / 2 - 1 + over;
		struct filerec *a;

		fd_begin(&f);
		a = fd_file_at(&f, 1, dg, offs, 2, 100);
		for (unsigned int i = 0; i < others; i++)
			fd_file_at(&f, i + 2, other, offs, 2, 100);
		fd_file_at(&f, others + 2, dg, offs, 2, 100);

		search_extent(a, &ext, &f.res);
		/* The first copy matched block 1; none is recorded again. */
		mu_check(fd_members_at(&f.res, FD_BLOCK) == 2);
		mu_check(fd_members_at(&f.res, FD_BLOCK * 2) == (over ? 0 : 2));
	}
}

/*
 * A budget that runs out inside a run records the part compared so far, and
 * the steps are counted down exactly.
 */
MU_TEST(test_a_spent_budget_ends_the_run_where_it_stands) {
	static const unsigned int dg[] = { 1, 2, 3, 4 };

	/* Without a gap the whole run is free, if the caller says so. */
	for (unsigned int free_start = 0; free_start < 2; free_start++) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct extent_search s;
		struct filerec *a, *b;

		fd_begin(&f);
		a = fd_file(&f, 1, dg, ARRAY_SIZE(dg), 0);
		b = fd_file(&f, 2, dg, ARRAY_SIZE(dg), 0);
		s = fd_search(&f, a, 0, FD_BLOCK * ARRAY_SIZE(dg));
		s.free_start = free_start;
		s.budget = 3;

		compare_extents(&s, fd_block(b, 0));
		mu_check(s.budget == (free_start ? 3 : 0));
		mu_check(only_group(&f.res)->de_len ==
			 FD_BLOCK * (free_start ? 4 : 3));
	}
}

/*
 * Past the first gap, a run takes only blocks no earlier copy matched. Two
 * files' versions differ in different places, so the overlapping runs of every
 * pair grew with the square of the versions, each shared by the dedupe phase
 * again. Up to the first gap all are recorded. Once every block is matched
 * nothing more is walked.
 *
 *   slot  0 1 2 3 4
 *   a     1 - 3 4 5
 *   b     1 - 3 9 5
 *   c     1 - 3 4 5
 */
MU_TEST(test_a_later_copy_adds_only_the_blocks_not_matched_yet) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int same[] = { 1, 3, 4, 5 };
	static const unsigned int differs[] = { 1, 3, 9, 5 };
	static const uint64_t offs[] = { 0, FD_BLOCK * 2, FD_BLOCK * 3,
					 FD_BLOCK * 4 };
	struct filerec *a, *b, *c;
	struct extent_search s;

	fd_begin(&f);
	a = fd_file_at(&f, 1, same, offs, 4, 0);
	b = fd_file_at(&f, 2, differs, offs, 4, 0);
	c = fd_file_at(&f, 3, same, offs, 4, 0);
	s = fd_search(&f, a, 0, FD_BLOCK * 5);
	s.budget = 100;

	compare_extents(&s, fd_block(b, 0));
	mu_check(s.budget == 97);
	mu_check(f.res.num_dupes == 3 && f.res.num_extents == 6);

	compare_extents(&s, fd_block(c, 0));
	mu_check(fd_members_at(&f.res, 0) == 3);
	mu_check(fd_members_at(&f.res, FD_BLOCK * 2) == 2);
	mu_check(fd_members_at(&f.res, FD_BLOCK * 3) == 2);
	mu_check(fd_members_at(&f.res, FD_BLOCK * 4) == 2);
	mu_check(f.res.num_dupes == 4);
	/* Slots 2 and 3; after that nothing is left to match. */
	mu_check(s.budget == 95);

	compare_extents(&s, fd_block(c, 0));
	mu_check(s.budget == 95);
}

/*
 * The search starts at the extent's first block that has a copy, not only at
 * its first block, and stays inside the extent on both ends.
 *
 *   extent of a: [-, 2, 3, 4]  with a duplicate block before and after it
 */
MU_TEST(test_the_search_starts_at_the_extents_first_duplicate_block) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int dg[] = { 1, 2, 3, 4, 5 };
	static const uint64_t in_a[] = { 0, FD_BLOCK * 2, FD_BLOCK * 3,
					 FD_BLOCK * 4, FD_BLOCK * 5 };
	struct file_extent ext = { .loff = FD_BLOCK, .len = FD_BLOCK * 4 };
	struct filerec *a, *b;
	struct dupe_extents *d;
	struct extent *e;

	fd_begin(&f);
	a = fd_file_at(&f, 1, dg, in_a, ARRAY_SIZE(dg), 0);
	b = fd_file(&f, 2, dg, ARRAY_SIZE(dg), 0);

	search_extent(a, &ext, &f.res);
	d = only_group(&f.res);
	mu_check(d->de_num_dupes == 2);
	mu_check(d->de_len == FD_BLOCK * 3);
	list_for_each_entry(e, &d->de_extents, e_list)
		mu_check(e->e_loff == (e->e_file == b ? FD_BLOCK : FD_BLOCK * 2));

	/* Nothing in the extent has a copy: the block after it is not its. */
	free_results_tree(&f.res);
	init_results_tree(&f.res);
	ext.len = FD_BLOCK;
	search_extent(a, &ext, &f.res);
	mu_check(f.res.num_dupes == 0);

	/* Nor does the file have one from here on. */
	ext.loff = FD_BLOCK * 6;
	search_extent(a, &ext, &f.res);
	mu_check(f.res.num_dupes == 0);
}

/*
 * A difference is free too as long as neither side has a gap: two duplicate
 * blocks that are not each other's. With the budget spent, the runs around it
 * are found, and the one behind the gap in either file is not.
 */
MU_TEST(test_the_walk_is_free_up_to_the_first_gap) {
	/* Slot 1 differs, slot 3 is missing in one of the files. */
	static const unsigned int whole[] = { 1, 2, 3, 7, 4 };
	static const unsigned int gappy[] = { 1, 9, 3, 4 };
	static const uint64_t gap_at[] = { 0, FD_BLOCK, FD_BLOCK * 2,
					   FD_BLOCK * 4 };

	for (unsigned int side = 0; side < 2; side++) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct extent_search s;
		struct filerec *a, *b;

		fd_begin(&f);
		a = fd_file(&f, 1, whole, ARRAY_SIZE(whole), 0);
		b = fd_file_at(&f, 2, gappy, gap_at, ARRAY_SIZE(gappy), 0);
		if (side) {
			struct filerec *t = a;

			a = b;
			b = t;
		}
		s = fd_search(&f, a, 0, FD_BLOCK * 5);
		s.budget = 0;
		compare_extents(&s, fd_block(b, 0));
		mu_check(fd_members_at(&f.res, 0) == 2);
		mu_check(fd_members_at(&f.res, FD_BLOCK * 2) == 2);
		mu_check(f.res.num_extents == 4);
	}
}

/*
 * The budget goes to the copies at the extent's own offset first: those of a
 * changed copy of the file. Here a padding file listed before it has more
 * copies of the first block than the budget allows walks, each reaching a
 * gap, and the changed copy's run after its gap is still found.
 */
MU_TEST(test_a_copy_at_the_same_offset_is_searched_first) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int dg[] = { 1, 3 };
	static const uint64_t offs[] = { 0, FD_BLOCK * 2 };
	enum { COPIES = SEARCH_MAX_WALKS * 3 + 10 };
	static unsigned int pad[COPIES];
	static uint64_t pad_at[COPIES];
	struct file_extent ext = { .loff = 0, .len = FD_BLOCK * 3 };
	struct filerec *a, *b;
	unsigned int found = 0;

	for (unsigned int i = 0; i < COPIES; i++) {
		pad[i] = 1;
		pad_at[i] = FD_BLOCK * 2 * (i + 1);
	}
	fd_begin(&f);
	fd_file_at(&f, 1, pad, pad_at, COPIES, 0);
	a = fd_file_at(&f, 2, dg, offs, 2, 0);
	b = fd_file_at(&f, 3, dg, offs, 2, 0);

	search_extent(a, &ext, &f.res);
	for (struct rb_node *n = rb_first(&f.res.root); n; n = rb_next(n)) {
		struct extent *e;

		list_for_each_entry(e, &rb_entry(n, struct dupe_extents,
						 de_node)->de_extents, e_list)
			found += e->e_file == b && e->e_loff == FD_BLOCK * 2;
	}
	mu_check(found == 1);
}

/*
 * The last block of a file that is not a whole number of blocks long is
 * shorter, and the recorded length has to say so. Asking the kernel to
 * deduplicate past the end of a file is a request it refuses, so a run
 * measured in whole blocks here is work that fails later with nothing
 * connecting the failure to this decision.
 */
MU_TEST(test_a_short_final_block_shortens_the_recorded_run) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int dg[] = { 1, 2 };
	struct filerec *a, *b;
	struct dupe_extents *d;

	fd_begin(&f);
	/* Both files end 1000 bytes into their second block. */
	a = fd_file(&f, 1, dg, ARRAY_SIZE(dg), 1000);
	b = fd_file(&f, 2, dg, ARRAY_SIZE(dg), 1000);
	mu_check(a->size == FD_BLOCK + 1000);

	fd_compare(&f, a, 0, b, 0, FD_BLOCK * 2);

	mu_check(f.res.num_dupes == 1);
	d = only_group(&f.res);
	/* One whole block plus the 1000-byte tail, not two whole blocks. */
	mu_check(d->de_len == FD_BLOCK + 1000);
}

/*
 * The search driven the way the dedupe phase drives it.
 *
 * This is `--dedupe-options=partial`: a thread pool over the global filerec
 * list, each worker asking the hashfile which of its file's extents nothing
 * else shares, then searching those block by block for matches the extent pass
 * could not see.
 *
 * **One test, several scenarios, and that is not laziness.** The pool must be
 * created once per process, because search_file_extents() caches its database
 * handle in a `static __thread` and GLib caches idle pool threads: a second
 * extents_search_init() hands work to the same OS threads, whose thread-local
 * still points at the handle the first free_pool() released, and whose
 * `if (!db)` is therefore false. ASAN calls that a heap-use-after-free, and it
 * is - but only for a caller that builds the pool twice. Production builds it
 * once around the whole dedupe phase (dedupe_driver.c) and calls the search
 * once per generation window inside, so the handle lives exactly as long as
 * the pool that owns it. Splitting these into four MU_TESTs would test a
 * lifetime oans does not have.
 */
struct search_fixture {
	struct fd_fixture fd;
	int saved_quiet;
};

/*
 * Teardown by scope exit, not at the end of the body: mu_check() *returns* on
 * failure, so a failed assertion would otherwise leave the pool alive with its
 * per-thread handles open - and those handles are the only thing keeping the
 * shared in-memory database alive, so its rows would survive into every later
 * test. One failing assertion cost eight unrelated dbfile tests before this
 * was a cleanup attribute.
 */
static void search_end(struct search_fixture *s)
{
	extents_search_free();
	search_delay_us = 0;
	quiet = s->saved_quiet;
	fd_end(&s->fd);
}

static void search_begin(struct search_fixture *s, struct dbhandle *db)
{
	struct dbfile_config cfg = {0};
	/* In memory, like every memdb() handle: NULL is what the workers open. */
	const struct search_params sp = {
		.nthreads = 2,
		.same_file = false,
		.hashfile = NULL,
	};

	fd_begin(&s->fd);			/* sets the global blocksize */
	s->saved_quiet = quiet;
	/* Silences find_additional_dedupe()'s banner. The progress bar it also
	 * starts cannot be: psearch_progress_thread() printf()s unguarded. */
	quiet = 1;

	/*
	 * The stored config has to agree with the blocksize just set. Every
	 * dbfile_open_handle() runs dbfile_check(), which treats the hashfile's
	 * blocksize as authoritative and writes it back over the global - so a
	 * worker opening its own handle would otherwise undo fd_begin()
	 * mid-test, and the runs come back measured in the wrong unit.
	 */
	cfg.blocksize = blocksize;
	memcpy(cfg.hash_type, HASH_TYPE, 8);
	cfg.major = DB_FILE_MAJOR;
	cfg.minor = DB_FILE_MINOR;
	if (dbfile_sync_config(db, &cfg))
		abort();

	extents_search_init(&sp);
}

/* Between scenarios: the trees and the filerec registry go, and so do the rows,
 * since every memdb() handle is the same shared in-memory database. */
static void search_reset(struct search_fixture *s, struct dbhandle *db)
{
	free_results_tree(&s->fd.res);
	free_hash_tree(&s->fd.tree);
	free_all_filerecs();
	exec(db, "delete from files");		/* hashes cascade */
	init_hash_tree(&s->fd.tree);
	init_results_tree(&s->fd.res);
}

/*
 * A file with `n` blocks, plus one extent row whose digest nothing else shares
 * - which is what makes the search consider the file at all.
 *
 * The row's name and the filerec's differ, deliberately and harmlessly: only
 * the row is looked up by name, and fd_file() names the in-memory file after
 * its id. poff is zero because nothing under test reads it - search_extent()
 * takes only loff and len, and the rest reaches a dprintf.
 */
static void search_file(struct search_fixture *s, struct dbhandle *db,
			const char *name, uint64_t ino, unsigned int extent_dg,
			const unsigned int *blocks, unsigned int n)
{
	struct extent_csum ext[1];
	int64_t id = put_dupe(db, name, ino, extent_dg, FD_BLOCK * n, 1, 0, 1);

	ext[0].loff = 0;
	ext[0].poff = 0;
	ext[0].len = FD_BLOCK * n;
	digest_of(ext[0].digest, extent_dg);
	if (dbfile_store_extent_hashes(db, id, 1, ext))
		abort();

	if (!fd_file(&s->fd, id, blocks, n, 0))
		abort();
}

/* Whether a search fails; its messages are dropped. */
static bool search_fails(struct search_fixture *s)
{
	g_autofree char *out = NULL, *err = NULL;
	struct capture c;
	int ret;

	capture_start(&c);
	ret = find_additional_dedupe(&s->fd.res);
	capture_stop(&c, &out, &err);
	return ret != 0;
}

MU_TEST(test_the_extent_search_driven_by_its_pool) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(search_end) struct search_fixture s = {0};
	static const unsigned int blocks[] = { 11, 12, 13 };
	struct dupe_extents *d;

	search_begin(&s, db);

	/*
	 * A match the extent pass could not see: two extents that hash
	 * differently, holding blocks that agree. If this ever finds nothing,
	 * partial mode has quietly become a no-op - which would otherwise show
	 * up only as "we seem to reclaim less than we used to".
	 */
	search_file(&s, db, "/tree/a", 1, 41, blocks, ARRAY_SIZE(blocks));
	search_file(&s, db, "/tree/b", 2, 42, blocks, ARRAY_SIZE(blocks));

	/*
	 * A file no worker could search fails the search, or the caller moves
	 * the watermark past it. First, while no thread has a handle yet; the
	 * calls after it say that a failure does not stick.
	 */
	search.params.hashfile = "/nonexistent/h.db";
	mu_check(search_fails(&s));
	search.params.hashfile = NULL;

	/*
	 * Hold the workers back for this one call, so the idleness assertion
	 * below is a claim rather than a race the fixture wins by default.
	 * It had to exceed psearch_join()'s latency, not just the workers':
	 * with the wait deleted, find_additional_dedupe() blocked in
	 * psearch_join() -> printer_stop() for the rest of the progress
	 * thread's 100ms sleep (on a terminal), which masked any shorter delay.
	 * Measured then: at 2ms the deletion survives, at 300ms it is caught.
	 * The stop no longer waits out the pause (printer_wait()).
	 *
	 * Set directly rather than via DUPEREMOVE_SEARCH_DELAY_MS because
	 * tests.c #includes find_dupes.c and extents_search_init() reads the
	 * environment. Scoped to this call alone - paying it on all four costs
	 * a second of suite time, and suite runtime feeds the mutation tool's
	 * hang timeout.
	 */
	search_delay_us = 300000;
	mu_check(find_additional_dedupe(&s.fd.res) == 0);
	search_delay_us = 0;
	mu_assert(s.fd.res.num_dupes == 1, "a block-level match was not found");
	d = only_group(&s.fd.res);
	mu_check(d->de_num_dupes == 2);
	mu_check(d->de_len == FD_BLOCK * ARRAY_SIZE(blocks));

	/*
	 * The search is idle by the time it returns, which is #123 rather than
	 * tidiness: each worker holds a filerec from the global list, and the
	 * caller goes straight back to reaping batches - which frees them.
	 * Returning with work in flight lets a worker read a freed filerec.
	 * That reproduced in about one memcheck run in twenty.
	 */
	mu_assert(extents_search_idle(), "the search returned with work still running");

	/* So does an extent query that fails. A table of another shape, not
	 * none: a worker opening its handle only now would create it. */
	exec(db, "alter table extents rename to kept; create table extents(x)");
	mu_check(search_fails(&s));
	exec(db, "drop table extents; alter table kept rename to extents");

	/* A file of no bytes is skipped rather than handed to the pool, and the
	 * two real files still find each other. */
	search_reset(&s, db);
	search_file(&s, db, "/tree/c", 3, 43, blocks, ARRAY_SIZE(blocks));
	search_file(&s, db, "/tree/d", 4, 44, blocks, ARRAY_SIZE(blocks));
	if (!filerec_new("/tree/empty", 99, 0))
		abort();

	mu_check(find_additional_dedupe(&s.fd.res) == 0);
	mu_assert(s.fd.res.num_dupes == 1, "an empty file disturbed the search");
	mu_check(extents_search_idle());
	/*
	 * The results tree cannot see the skip at all: a worker handed the
	 * empty file would find no extent rows for it and return without
	 * touching the tree, so `num_dupes == 1` holds either way. What the
	 * branch uniquely does is count the file as processed itself, so that
	 * is what is asserted - three files, all accounted for. Deleting the
	 * count gives two; deleting the `continue` gives four, because the
	 * worker counts it as well.
	 */
	mu_assert(pstate.search_processed == 3,
		  "an empty file was not counted as processed exactly once");

	/*
	 * A file with bytes but no duplicate block in this window - a whole-file
	 * or extent group member, say - is skipped the same way (it would cost a
	 * get_nondupe_extents query to find nothing), and must be counted the
	 * same way, or the search bar never reaches its total.
	 */
	search_reset(&s, db);
	search_file(&s, db, "/tree/e", 5, 45, blocks, ARRAY_SIZE(blocks));
	search_file(&s, db, "/tree/f", 6, 46, blocks, ARRAY_SIZE(blocks));
	if (!filerec_new("/tree/noblocks", 98, FD_BLOCK))
		abort();

	mu_check(find_additional_dedupe(&s.fd.res) == 0);
	mu_assert(s.fd.res.num_dupes == 1, "a blockless file disturbed the search");
	mu_check(extents_search_idle());
	mu_assert(pstate.search_processed == 3,
		  "a file with no duplicate block was not counted as processed");

	/*
	 * Two halves of one file are not matched against each other unless
	 * asked for. oans will deduplicate a file against itself on request and
	 * must not by default - the win is usually nil and the surprise is not.
	 */
	search_reset(&s, db);
	{
		static const unsigned int twice[] = { 61, 62, 61, 62 };

		search_file(&s, db, "/tree/self", 5, 45, twice, ARRAY_SIZE(twice));
		mu_check(find_additional_dedupe(&s.fd.res) == 0);
		mu_assert(s.fd.res.num_dupes == 0,
			  "a file was matched against itself by default");

		/* ...and does when it is asked. */
		search.params.same_file = true;
		mu_check(find_additional_dedupe(&s.fd.res) == 0);
		mu_assert(s.fd.res.num_dupes == 1,
			  "dedupe_same_file did not enable a self match");
		/* And it is the right group: blocks 0-1 matched against 2-3.
		 * Checking only that *a* group exists would survive a mutant
		 * that recorded the wrong range - which is the bug this file
		 * was written around. */
		d = only_group(&s.fd.res);
		mu_check(d->de_num_dupes == 2);
		mu_check(d->de_len == FD_BLOCK * 2);
	}
}
