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
 * here too. fd_settle() sets the search's `same_file` and restores it.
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
	g_autofree uint64_t *offs = g_new(uint64_t, n);

	for (unsigned int i = 0; i < n; i++)
		offs[i] = FD_BLOCK * i;
	return fd_file_at(f, id, digests, offs, n, tail);
}

/* Let the search move the blocks of `len` bytes of `file` from `loff`. */
static void fd_mark(struct filerec *file, uint64_t loff, uint64_t len)
{
	const struct file_extent ext = { .loff = loff, .len = len };

	mark_blocks(file, &ext, 1);
}

/* Settle all marked blocks, with or without matches within a file. */
static void fd_settle(struct fd_fixture *f, bool same_file)
{
	bool saved = search.params.same_file;

	search.params.same_file = same_file;
	settle_blocks(&f->res);
	search.params.same_file = saved;
}

/* The group that has a member of `file` at `loff`, or NULL. */
static struct dupe_extents *fd_group_of(struct fd_fixture *f,
					struct filerec *file, uint64_t loff)
{
	for (struct rb_node *n = rb_first(&f->res.root); n; n = rb_next(n)) {
		struct dupe_extents *d = rb_entry(n, struct dupe_extents, de_node);
		struct extent *e;

		list_for_each_entry(e, &d->de_extents, e_list)
			if (e->e_file == file && e->e_loff == loff)
				return d;
	}
	return NULL;
}

/* Whether `d` moves other members onto `file` at `loff`, for `len` bytes. */
static bool fd_source_is(struct dupe_extents *d, struct filerec *file,
			 uint64_t loff, uint64_t len)
{
	struct extent *e;

	if (!d || d->de_len != len)
		return false;
	e = list_first_entry(&d->de_extents, struct extent, e_list);
	return e->e_file == file && e->e_loff == loff;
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
	struct filerec *b;
	struct rb_node *n;
	unsigned int groups = 0, seen = 0;

	fd_begin(&f);
	fd_file(&f, 1, left, ARRAY_SIZE(left), 0);
	b = fd_file(&f, 2, right, ARRAY_SIZE(right), 0);

	fd_mark(b, 0, FD_BLOCK * ARRAY_SIZE(right));
	fd_settle(&f, true);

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

	fd_mark(a, 0, FD_BLOCK * 8);
	fd_settle(&f, true);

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
	struct filerec *b;
	struct dupe_extents *d;
	struct extent *e;

	fd_begin(&f);
	fd_file_at(&f, 1, dg, gapless, ARRAY_SIZE(dg), 0);
	b = fd_file_at(&f, 2, dg, holed, ARRAY_SIZE(dg), 0);

	/* The third block is found by itself, not as a part of the run. */
	fd_mark(b, 0, FD_BLOCK * 3);
	fd_settle(&f, true);

	/*
	 * Exactly one group of exactly two blocks, starting at zero: a longer
	 * one would span b's hole, i.e. bytes that were never compared.
	 * Asserting only "not three blocks" would accept every found-too-short
	 * answer as well, which is half of what this is about.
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
 * What the groups do to the disk, against a model of it.
 *
 * Each block is a source or moves, at most once and onto equal content, so the
 * groups can be deduped in any order. A block of an extent the search was not
 * given (some other group's, or an older file's) never moves. And unless a
 * file repeats itself, every content is left once, or as often as such blocks
 * have it.
 */
#define FD_FILES	5
#define FD_SLOTS	10
struct fd_model {
	struct filerec	*file[FD_FILES];
	unsigned int	dg[FD_FILES][FD_SLOTS];	/* 0: no block here */
	bool		fixed[FD_FILES][FD_SLOTS];
	bool		moved[FD_FILES][FD_SLOTS];
	bool		source[FD_FILES][FD_SLOTS];
};

/* Mark `n` slots of a member; false if they break a rule above. */
static bool fd_model_member(struct fd_model *m, const struct extent *src,
			    const struct extent *e, unsigned int n)
{
	unsigned int f = 0, sf = 0;

	while (m->file[f] != e->e_file)
		f++;
	while (m->file[sf] != src->e_file)
		sf++;
	for (unsigned int k = 0; k < n; k++) {
		unsigned int s = e->e_loff / FD_BLOCK + k;
		unsigned int ss = src->e_loff / FD_BLOCK + k;

		if (s >= FD_SLOTS || ss >= FD_SLOTS || !m->dg[f][s] ||
		    m->dg[f][s] != m->dg[sf][ss])
			return false;
		if (e == src) {
			m->source[f][s] = true;
			continue;
		}
		if (m->fixed[f][s] || m->moved[f][s])
			return false;
		m->moved[f][s] = true;
	}
	return true;
}

MU_TEST(test_prop_a_block_moves_once_and_onto_one_that_stays) {
	declare_prop(p, 3000);

	while (prop_next(&p)) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct fd_model m = {0};
		const unsigned int files = prop_range(&p, 1, FD_FILES);
		const bool repeats = prop_below(&p, 2);
		const bool same_file = !repeats || prop_below(&p, 2);
		unsigned int stay[FD_SLOTS * 3 + 1] = {0};
		unsigned int fixed[FD_SLOTS * 3 + 1] = {0};
		unsigned int seen[FD_SLOTS * 3 + 1] = {0};

		fd_begin(&f);
		for (unsigned int i = 0; i < files; i++) {
			unsigned int packed[FD_SLOTS], k = 0;
			uint64_t offs[FD_SLOTS];
			const unsigned int shift = prop_below(&p, 3);
			const unsigned int from = prop_below(&p, FD_SLOTS + 1);
			const unsigned int to = prop_range(&p, from, FD_SLOTS);

			for (unsigned int s = 0; s < FD_SLOTS; s++) {
				unsigned int v = prop_below(&p, 4);

				/* Without repeats: one of a slot's three
				 * contents, the slots shifted per file. */
				if (v && !repeats)
					v += (s + shift) % FD_SLOTS * 3;
				m.dg[i][s] = v;
				m.fixed[i][s] = s < from || s >= to;
				if (!v)
					continue;
				packed[k] = v;
				offs[k++] = s * FD_BLOCK;
			}
			if (!k) {
				m.dg[i][0] = packed[0] = 1;
				offs[k++] = 0;
			}
			m.file[i] = fd_file_at(&f, i + 1, packed, offs, k, 0);
			fd_mark(m.file[i], from * FD_BLOCK, (to - from) * FD_BLOCK);
		}
		fd_settle(&f, same_file);

		for (struct rb_node *n = rb_first(&f.res.root); n; n = rb_next(n)) {
			struct dupe_extents *d = rb_entry(n, struct dupe_extents,
							  de_node);
			struct extent *src = list_first_entry(&d->de_extents,
							      struct extent, e_list);
			struct extent *e;

			prop_check(&p, d->de_num_dupes >= 2);
			prop_check(&p, d->de_len % FD_BLOCK == 0);
			list_for_each_entry(e, &d->de_extents, e_list) {
				prop_check(&p, fd_model_member(&m, src, e,
							d->de_len / FD_BLOCK));
				prop_check(&p, same_file || e == src ||
					   e->e_file != src->e_file);
			}
		}
		for (unsigned int i = 0; i < files; i++) {
			for (unsigned int s = 0; s < FD_SLOTS; s++) {
				const unsigned int v = m.dg[i][s];

				prop_check(&p, !(m.moved[i][s] && m.source[i][s]));
				seen[v]++;
				stay[v] += !m.moved[i][s];
				fixed[v] += m.fixed[i][s];
			}
		}
		for (unsigned int v = 1; !repeats && v < ARRAY_SIZE(stay); v++)
			prop_check(&p, !seen[v] ||
				   stay[v] == (fixed[v] ? fixed[v] : 1));
	}
}

/*
 * What the search may move: the blocks that lie whole in an extent it was
 * given, or across two that follow each other. The last one may be short, and
 * its extent end past the file.
 *
 *   extents  [2K, 10K)   [16K, 22K) [22K, 32K)
 */
MU_TEST(test_the_search_moves_only_blocks_inside_its_extents) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int dg[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	static const struct file_extent ext[] = {
		{ .loff = 2048, .len = 8192 },
		{ .loff = FD_BLOCK * 4, .len = 6144 },
		{ .loff = FD_BLOCK * 4 + 6144, .len = 10240 },
	};
	struct file_block *b;
	struct filerec *a;
	unsigned int todo = 0;

	fd_begin(&f);
	a = fd_file(&f, 1, dg, ARRAY_SIZE(dg), 100);
	mark_blocks(a, ext, ARRAY_SIZE(ext));
	for (b = first_filerec_block_from(a, 0); b; b = next_block(b))
		if (b->b_state == BLOCK_TODO)
			todo |= 1u << (b->b_loff / FD_BLOCK);
	mu_check(todo == 0xf2);
}

/*
 * A run that would reach into itself, which the kernel refuses whole, is moved
 * one period at a time: one block of an area of zeroes. Not at all when a
 * file's own blocks do not count.
 */
MU_TEST(test_a_run_never_overlaps_its_source) {
	static const unsigned int zeroes[] = { 1, 1, 1, 1, 1, 1, 1 };
	static const unsigned int period[] = { 1, 2, 3, 1, 2, 3, 1, 2 };

	for (unsigned int same = 0; same < 2; same++) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct filerec *a;

		fd_begin(&f);
		a = fd_file(&f, 1, zeroes, ARRAY_SIZE(zeroes), 0);
		fd_mark(a, 0, a->size);
		fd_settle(&f, same);
		mu_check(f.res.num_dupes == same);
		if (!same)
			continue;
		mu_check(fd_source_is(only_group(&f.res), a, 0, FD_BLOCK));
		mu_check(only_group(&f.res)->de_num_dupes == ARRAY_SIZE(zeroes));
	}
	{
		_cleanup_(fd_end) struct fd_fixture f;
		struct filerec *a;

		fd_begin(&f);
		a = fd_file(&f, 1, period, ARRAY_SIZE(period), 0);
		fd_mark(a, 0, a->size);
		fd_settle(&f, true);
		mu_check(f.res.num_dupes == 2);
		mu_check(fd_source_is(fd_group_of(&f, a, FD_BLOCK * 3), a, 0,
				      FD_BLOCK * 3));
		mu_check(fd_source_is(fd_group_of(&f, a, FD_BLOCK * 6), a, 0,
				      FD_BLOCK * 2));
	}
}

/*
 * One block is the source of at most SEARCH_MAX_USES blocks of an area of equal
 * ones. What is left of the area moves onto itself, or stays if a file's own
 * blocks do not count. The next area starts from zero.
 */
MU_TEST(test_a_source_is_used_a_limited_number_of_times_per_area) {
	static unsigned int zeroes[SEARCH_MAX_USES * 2];
	static const unsigned int one[] = { 1 }, three[] = { 1, 1, 1 };
	const uint64_t left = FD_BLOCK * SEARCH_MAX_USES;

	for (unsigned int i = 0; i < ARRAY_SIZE(zeroes); i++)
		zeroes[i] = 1;
	for (unsigned int same = 0; same < 2; same++) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct filerec *a, *b, *c;

		fd_begin(&f);
		a = fd_file(&f, 1, one, 1, 0);
		b = fd_file(&f, 2, zeroes, ARRAY_SIZE(zeroes), 0);
		c = fd_file(&f, 3, three, 3, 0);
		fd_mark(b, 0, b->size);
		fd_mark(c, 0, c->size);
		fd_settle(&f, same);

		mu_check(f.res.num_dupes == 2);
		for (uint64_t loff = 0; loff < left; loff += FD_BLOCK)
			mu_check(fd_source_is(fd_group_of(&f, b, loff), a, 0,
					      FD_BLOCK));
		if (!same) {	/* 16 blocks of b's stayed */
			mu_check(fd_source_is(fd_group_of(&f, c, 0), b, left,
					      c->size));
			continue;
		}
		mu_check(fd_source_is(fd_group_of(&f, b, left * 2 - FD_BLOCK),
				      b, left, FD_BLOCK));
		for (uint64_t loff = 0; loff < c->size; loff += FD_BLOCK)
			mu_check(fd_source_is(fd_group_of(&f, c, loff), a, 0,
					      FD_BLOCK));
	}
}

/*
 * The same for the first copies in the list, which may be another file's, too
 * many to find one's own among them. Of the 100 blocks left, 6 stay: enough to
 * be the source of the others in SEARCH_MAX_USES steps.
 */
MU_TEST(test_a_large_area_moves_onto_its_start) {
	_cleanup_(fd_end) struct fd_fixture f;
	enum { FULL = SEARCH_MAX_COPIES * SEARCH_MAX_USES, AREA = FULL + 100 };
	static unsigned int zeroes[AREA];
	static uint64_t offs[SEARCH_MAX_COPIES];
	struct filerec *b;

	for (unsigned int i = 0; i < AREA; i++)
		zeroes[i] = 1;
	for (unsigned int i = 0; i < ARRAY_SIZE(offs); i++)
		offs[i] = FD_BLOCK * 2 * i;	/* no two adjacent */
	fd_begin(&f);
	fd_file_at(&f, 1, zeroes, offs, ARRAY_SIZE(offs), 0);
	b = fd_file(&f, 2, zeroes, AREA, 0);
	fd_mark(b, 0, b->size);
	fd_settle(&f, true);
	mu_check(f.res.num_dupes == SEARCH_MAX_COPIES + 2);
	for (unsigned int i = FULL + 6; i < AREA; i += 6)
		mu_check(fd_source_is(fd_group_of(&f, b, FD_BLOCK * i), b,
				      FD_BLOCK * FULL,
				      FD_BLOCK * (AREA - i < 6 ? AREA - i : 6)));
	mu_check(!fd_group_of(&f, b, FD_BLOCK * (FULL + 5)));
}

/* As much stays as SEARCH_MAX_USES steps need, no block more. */
MU_TEST(test_how_much_of_an_area_stays) {
	static const struct {
		unsigned int blocks, stay;
	} cases[] = { { 2, 1 }, { 17, 1 }, { 18, 2 }, { 34, 2 }, { 35, 3 } };
	static const unsigned int zeroes[35] = { 0 };

	for (unsigned int c = 0; c < ARRAY_SIZE(cases); c++) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct filerec *a;
		unsigned int stay = 0;

		fd_begin(&f);
		a = fd_file(&f, 1, zeroes, cases[c].blocks, 0);
		fd_mark(a, 0, a->size);
		fd_settle(&f, true);
		for (struct file_block *b = first_filerec_block_from(a, 0); b;
		     b = next_block(b))
			stay += b->b_state == BLOCK_KEPT;
		mu_assert_int_eq((int)cases[c].stay, (int)stay);
	}
}

/* What stays of a large area is the source of the next file's, too. */
MU_TEST(test_the_start_of_a_large_area_is_a_source) {
	_cleanup_(fd_end) struct fd_fixture f;
	static unsigned int zeroes[100];
	struct filerec *a, *b;

	for (unsigned int i = 0; i < ARRAY_SIZE(zeroes); i++)
		zeroes[i] = 1;
	fd_begin(&f);
	a = fd_file(&f, 1, zeroes, ARRAY_SIZE(zeroes), 0);
	b = fd_file(&f, 2, zeroes, 6, 0);
	fd_mark(a, 0, a->size);
	fd_mark(b, 0, b->size);
	fd_settle(&f, true);
	mu_check(fd_source_is(fd_group_of(&f, b, 0), a, 0, FD_BLOCK * 6));
}

/* Equal blocks that are no neighbours are areas of their own. */
MU_TEST(test_single_blocks_all_move_onto_the_first) {
	_cleanup_(fd_end) struct fd_fixture f;
	static unsigned int many[SEARCH_MAX_USES * SEARCH_MAX_COPIES];
	static uint64_t offs[ARRAY_SIZE(many)];
	struct filerec *a;

	for (unsigned int i = 0; i < ARRAY_SIZE(many); i++) {
		many[i] = 1;
		offs[i] = FD_BLOCK * 2 * i;
	}
	fd_begin(&f);
	a = fd_file_at(&f, 1, many, offs, ARRAY_SIZE(many), 0);
	fd_mark(a, 0, a->size);
	fd_settle(&f, true);
	mu_check(fd_source_is(only_group(&f.res), a, 0, FD_BLOCK));
	mu_check(only_group(&f.res)->de_num_dupes == ARRAY_SIZE(many));
}

/*
 * Only the first SEARCH_MAX_COPIES copies of a block are looked at. The files
 * are settled in the order of that list, so its first entry is one that stays
 * and any number of versions of a file end up on it.
 */
MU_TEST(test_the_first_of_many_versions_is_the_source) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int dg[] = { 1, 2 };
	struct filerec *first = NULL;

	fd_begin(&f);
	for (unsigned int i = 0; i < SEARCH_MAX_COPIES * 2; i++) {
		struct filerec *file = fd_file(&f, i + 1, dg, 2, 0);

		fd_mark(file, 0, file->size);
		if (!first)
			first = file;
	}
	fd_settle(&f, true);
	mu_check(fd_source_is(only_group(&f.res), first, 0, FD_BLOCK * 2));
	mu_check(only_group(&f.res)->de_num_dupes == SEARCH_MAX_COPIES * 2);
}

/* ... and a longer run past that many copies is not found. */
MU_TEST(test_the_copies_looked_at_are_limited) {
	static const unsigned int dg[] = { 1, 2 };

	for (unsigned int over = 0; over < 2; over++) {
		_cleanup_(fd_end) struct fd_fixture f;
		struct filerec *a;

		fd_begin(&f);
		for (unsigned int i = 0; i < SEARCH_MAX_COPIES - 1 + over; i++)
			fd_file(&f, i + 1, dg, 1, 0);
		fd_file(&f, 1000, dg, 2, 0);
		a = fd_file(&f, 1001, dg, 2, 0);
		fd_mark(a, 0, a->size);
		fd_settle(&f, true);
		mu_check(fd_group_of(&f, a, 0)->de_len ==
			 FD_BLOCK * (over ? 1 : 2));
	}
}

/*
 * Two sources of equal content get a group each: in one, the second would move
 * onto the first and leave behind what was moved onto it before.
 *
 *   a  1 2 - 1 2    the first pair stays, the second may move
 *   b  1 2          stays
 *   c  1 2          may move
 */
MU_TEST(test_equal_runs_with_two_sources_are_two_groups) {
	_cleanup_(fd_end) struct fd_fixture f;
	static const unsigned int twice[] = { 1, 2, 1, 2 };
	static const uint64_t offs[] = { 0, FD_BLOCK, FD_BLOCK * 3, FD_BLOCK * 4 };
	struct filerec *a, *b, *c;

	fd_begin(&f);
	a = fd_file_at(&f, 1, twice, offs, ARRAY_SIZE(twice), 0);
	b = fd_file(&f, 2, twice, 2, 0);
	c = fd_file(&f, 3, twice, 2, 0);
	fd_mark(a, FD_BLOCK * 3, FD_BLOCK * 2);
	fd_mark(c, 0, c->size);
	fd_settle(&f, false);

	mu_check(f.res.num_dupes == 2);
	mu_check(fd_source_is(fd_group_of(&f, a, FD_BLOCK * 3), b, 0, FD_BLOCK * 2));
	mu_check(fd_source_is(fd_group_of(&f, c, 0), a, 0, FD_BLOCK * 2));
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

	/* An extent's length is rounded up past the end of the file. */
	fd_mark(b, 0, FD_BLOCK * 2);
	fd_settle(&f, true);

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
	 * dbfile_open_handle() runs dbfile_prepare(), which takes the hashfile's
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
	ret = find_additional_dedupe(&s->fd.res, 0);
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

	/* Both are of generation 1: none moves in a window that starts there. */
	mu_check(find_additional_dedupe(&s.fd.res, 1) == 0);
	mu_check(s.fd.res.num_dupes == 0);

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
	mu_check(find_additional_dedupe(&s.fd.res, 0) == 0);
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

	mu_check(find_additional_dedupe(&s.fd.res, 0) == 0);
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

	mu_check(find_additional_dedupe(&s.fd.res, 0) == 0);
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
		mu_check(find_additional_dedupe(&s.fd.res, 0) == 0);
		mu_assert(s.fd.res.num_dupes == 0,
			  "a file was matched against itself by default");

		/* ...and does when it is asked. */
		search.params.same_file = true;
		mu_check(find_additional_dedupe(&s.fd.res, 0) == 0);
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
