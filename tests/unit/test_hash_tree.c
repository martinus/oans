/*
 * The in-memory block tree and results tree.
 *
 * Compiled as part of tu_dbfile.c, which is where the sources these tests reach
 * into are #included.
 */
#define PROP_DIGESTS	5

/* The block at exactly @loff, or NULL. */
static struct file_block *block_at(struct filerec *file, uint64_t loff)
{
	struct file_block *b = first_filerec_block_from(file, loff);

	return b && b->b_loff == loff ? b : NULL;
}

MU_TEST(test_prop_the_hash_tree_counts_what_it_holds) {
	FILERECS_FREED_ON_RETURN;
	declare_prop(p, 120);
	struct filerec *files[PROP_FILES];
	unsigned char digests[PROP_DIGESTS][DIGEST_LEN];

	/* Loop-invariant: the tree is torn down each iteration, and that walks
	 * every block out of the filerecs' own trees, so these come back
	 * clean. */
	free_all_filerecs();
	for (unsigned int i = 0; i < PROP_FILES; i++)
		files[i] = mkfilerec((int64_t)i + 1);
	for (unsigned int i = 0; i < PROP_DIGESTS; i++)
		digest_of(digests[i], i);

	while (prop_next(&p)) {
		_cleanup_(free_hash_tree) struct hash_tree tree = {0};
		unsigned int per_digest[PROP_DIGESTS] = {0};
		unsigned int nb = (unsigned int)prop_range(&p, 1, PROP_BLOCKS);
		unsigned int distinct = 0;
		uint64_t next_loff[PROP_FILES] = {0};

		init_hash_tree(&tree);

		for (unsigned int i = 0; i < nb; i++) {
			unsigned int f = (unsigned int)prop_below(&p, PROP_FILES);
			unsigned int d = (unsigned int)prop_below(&p, PROP_DIGESTS);

			/* Distinct offsets per file: the filerec block tree is
			 * keyed on the offset, and two blocks of one file at one
			 * offset is not a shape the scan produces. */
			if (insert_hashed_block(&tree, digests[d], files[f],
						next_loff[f]))
				abort();
			next_loff[f] += PROP_LEN;
			if (per_digest[d]++ == 0)
				distinct++;
		}

		prop_check(&p, tree.num_blocks == nb);
		prop_check(&p, tree.num_hashes == distinct);

		for (unsigned int d = 0; d < PROP_DIGESTS; d++) {
			struct dupe_blocks_list *dl =
				find_block_list(&tree, digests[d]);

			if (!per_digest[d]) {
				/* Never inserted: not answered with a
				 * neighbouring digest's list. */
				prop_check(&p, dl == NULL);
				continue;
			}
			prop_check(&p, dl != NULL);
			prop_check(&p, dl->dl_num_elem == per_digest[d]);
			prop_check(&p, !memcmp(dl->dl_hash, digests[d], DIGEST_LEN));
		}

		for (unsigned int f = 0; f < PROP_FILES; f++) {
			for (uint64_t off = 0; off < next_loff[f]; off += PROP_LEN) {
				struct file_block *b =
					block_at(files[f], off);

				prop_check(&p, b != NULL);
				prop_check(&p, b->b_loff == off);
				prop_check(&p, b->b_file == files[f]);
			}
			prop_check(&p, block_at(files[f],
							  next_loff[f]) == NULL);
		}

	}
}

/*
 * Taking blocks back out, in an order unrelated to the one they went in.
 *
 * Two things here that a simpler shape cannot see. remove_hashed_block answers
 * 1 exactly when it removed the *last* block carrying that digest and freed
 * the list - find_dupes uses that to know the group is gone, so an answer
 * right about the tree and wrong about the verdict leaves a caller holding a
 * freed list. And a list holds every file's blocks under its digest, so with
 * a single file "that file's share drained" would always coincide with the
 * list itself being freed; several files make the two instants different, and
 * the surviving list must then hold exactly the other files' blocks.
 *
 * The removal order is generated, which is also the only thing in these tests
 * that makes the vendored rbtree rebalance on erase rather than unlink a
 * spine.
 */
MU_TEST(test_prop_removing_every_block_empties_the_hash_tree) {
	FILERECS_FREED_ON_RETURN;
	declare_prop(p, 120);
	struct filerec *files[PROP_FILES];
	unsigned char digests[PROP_DIGESTS][DIGEST_LEN];

	free_all_filerecs();
	for (unsigned int i = 0; i < PROP_FILES; i++)
		files[i] = mkfilerec((int64_t)i + 1);
	for (unsigned int i = 0; i < PROP_DIGESTS; i++)
		digest_of(digests[i], i);

	while (prop_next(&p)) {
		_cleanup_(free_hash_tree) struct hash_tree tree = {0};
		unsigned int per_digest[PROP_DIGESTS] = {0};
		unsigned int per_pair[PROP_DIGESTS][PROP_FILES] = {{0}};
		unsigned int wd[PROP_BLOCKS], wf[PROP_BLOCKS];
		uint64_t order[PROP_BLOCKS];
		unsigned int nb = (unsigned int)prop_range(&p, 1, PROP_BLOCKS);
		unsigned int distinct = 0;
		uint64_t next_loff[PROP_FILES] = {0};
		uint64_t loffs[PROP_BLOCKS];

		init_hash_tree(&tree);

		for (unsigned int i = 0; i < nb; i++) {
			unsigned int f = (unsigned int)prop_below(&p, PROP_FILES);
			unsigned int d = (unsigned int)prop_below(&p, PROP_DIGESTS);

			wd[i] = d;
			wf[i] = f;
			loffs[i] = next_loff[f];
			order[i] = i;
			if (insert_hashed_block(&tree, digests[d], files[f],
						next_loff[f]))
				abort();
			next_loff[f] += PROP_LEN;
			per_pair[d][f]++;
			if (per_digest[d]++ == 0)
				distinct++;
		}

		prop_shuffle_u64(&p, order, nb);

		for (unsigned int k = 0; k < nb; k++) {
			unsigned int i = (unsigned int)order[k];
			unsigned int d = wd[i], f = wf[i];
			struct dupe_blocks_list *dl =
				find_block_list(&tree, digests[d]);
			struct file_block *b =
				block_at(files[f], loffs[i]);
			bool last_of_digest = per_digest[d] == 1;
			bool last_of_pair = per_pair[d][f] == 1;
			int ret;

			prop_check(&p, dl != NULL);
			prop_check(&p, b != NULL);

			per_digest[d]--;
			per_pair[d][f]--;
			ret = remove_hashed_block(&tree, b);
			prop_check(&p, ret == (last_of_digest ? 1 : 0));

			/* The list lives on for the other files, holding exactly
			 * what is left of each file's share. */
			if (!last_of_digest) {
				unsigned int left = 0;
				struct file_block *o;

				list_for_each_entry(o, &dl->dl_list, b_list)
					if (o->b_file == files[f])
						left++;
				prop_check(&p, (left == 0) == last_of_pair);
				prop_check(&p, left == per_pair[d][f]);
			}

			if (last_of_digest)
				distinct--;
			prop_check(&p, tree.num_hashes == distinct);
			prop_check(&p, tree.num_blocks == nb - k - 1);
			prop_check(&p, block_at(files[f],
							  loffs[i]) == NULL);
		}

		prop_check(&p, tree.num_blocks == 0 && tree.num_hashes == 0);
		prop_check(&p, RB_EMPTY_ROOT(&tree.root));
	}
}

/*
 * A tree lists the files that have a block in it, in the order in which their
 * first ones came. The order of the filerecs, which others create too, is
 * another one.
 */
MU_TEST(test_the_hash_tree_lists_its_files_in_block_order) {
	struct hash_tree tree;
	struct filerec *f[3], *first, *last;
	unsigned char digest[DIGEST_LEN];

	free_all_filerecs();
	for (unsigned int i = 0; i < ARRAY_SIZE(f); i++) {
		g_autofree char *name = g_strdup_printf("/f%u", i);

		f[i] = filerec_new(name, i + 1, 8192);
		if (!f[i])
			abort();
	}
	init_hash_tree(&tree);
	digest_of(digest, 1);
	/* f[1] has no block; the second one of f[2] is no second entry. */
	if (insert_hashed_block(&tree, digest, f[2], 0) ||
	    insert_hashed_block(&tree, digest, f[0], 0) ||
	    insert_hashed_block(&tree, digest, f[2], 4096))
		abort();
	mu_assert_int_eq(2, (int)tree.num_files);
	first = list_entry(tree.files.next, struct filerec, block_files);
	last = list_entry(tree.files.prev, struct filerec, block_files);
	mu_check(first == f[2] && last == f[0]);

	/* It leaves the list with its last block. */
	remove_hashed_block(&tree, first_filerec_block_from(f[2], 0));
	mu_assert_int_eq(2, (int)tree.num_files);
	remove_hashed_block(&tree, first_filerec_block_from(f[2], 0));
	mu_assert_int_eq(1, (int)tree.num_files);
	first = list_entry(tree.files.next, struct filerec, block_files);
	mu_check(first == f[0]);

	free_hash_tree(&tree);
	mu_assert_int_eq(0, (int)tree.num_files);
	mu_check(list_empty(&tree.files));
	free_all_filerecs();
}

/*
 * find_dupes walks a file's blocks in increasing offset order, stepping with
 * rb_next() through filerec->block_tree (next_block() and its callers), and
 * reads a block's digest from b_parent. The blocks reach the tree in whatever
 * order GET_DUPLICATE_BLOCKS yields them, which is rowid and not offset, so a
 * fixture that inserts in order cannot tell an ordered tree from an
 * append-only list. Hence a shuffled insertion order.
 *
 * Two digests, so that a block filed under the wrong list is visible.
 */
MU_TEST(test_prop_a_files_blocks_walk_in_offset_order) {
	FILERECS_FREED_ON_RETURN;
	declare_prop(p, 120);
	struct filerec *files[PROP_FILES];
	unsigned char digests[2][DIGEST_LEN];

	free_all_filerecs();
	for (unsigned int i = 0; i < PROP_FILES; i++)
		files[i] = mkfilerec((int64_t)i + 1);
	digest_of(digests[0], 0);
	digest_of(digests[1], 1);

	while (prop_next(&p)) {
		_cleanup_(free_hash_tree) struct hash_tree tree = {0};
		uint64_t offs[PROP_BLOCKS];
		unsigned int dig[PROP_BLOCKS];
		unsigned int per_file[PROP_FILES] = {0};
		unsigned int nb = (unsigned int)prop_range(&p, 2, PROP_BLOCKS);

		init_hash_tree(&tree);
		for (unsigned int i = 0; i < nb; i++)
			offs[i] = PROP_LEN * i;
		prop_shuffle_u64(&p, offs, nb);

		for (unsigned int i = 0; i < nb; i++) {
			unsigned int f = (unsigned int)prop_below(&p, PROP_FILES);
			unsigned int d = (unsigned int)prop_below(&p, 2);

			/* offs[] is a permutation of 0..nb-1 blocks, so the
			 * offset names the block. */
			dig[offs[i] / PROP_LEN] = d;
			per_file[f]++;
			if (insert_hashed_block(&tree, digests[d], files[f],
						offs[i]))
				abort();
		}

		for (unsigned int f = 0; f < PROP_FILES; f++) {
			struct rb_node *n;
			uint64_t prev = 0;
			unsigned int seen = 0;

			for (n = rb_first(&files[f]->block_tree); n;
			     n = rb_next(n)) {
				struct file_block *b =
					rb_entry(n, struct file_block, b_file_next);

				prop_check(&p, b->b_file == files[f]);
				prop_check(&p, seen == 0 || b->b_loff > prev);
				prop_check(&p, b->b_parent == find_block_list(
					&tree, digests[dig[b->b_loff / PROP_LEN]]));
				prev = b->b_loff;
				seen++;
			}
			prop_check(&p, seen == per_file[f]);

			/* From any offset, on a block or between two, the
			 * first one there; NULL past the last. */
			for (uint64_t off = 0; off <= PROP_LEN * nb;
			     off += PROP_LEN / 2) {
				struct file_block *want = NULL;

				for (n = rb_last(&files[f]->block_tree); n;
				     n = rb_prev(n)) {
					struct file_block *b = rb_entry(n,
						struct file_block, b_file_next);

					if (b->b_loff < off)
						break;
					want = b;
				}
				prop_check(&p, first_filerec_block_from(
						files[f], off) == want);
			}
		}

	}
}

/*
 * A results tree's groups and their members stay consistent with what was
 * inserted, across several digests *and* several lengths.
 *
 * A group is keyed on (digest, length) together, so drawing both is what makes
 * the keying observable at all - with one digest at one length every case
 * builds a one-node tree, num_dupes is never in question, and the comparator's
 * second level never runs.
 *
 * dext_work() is the single definition of a group's work and four consumers
 * depend on them agreeing: the largest-first sort key, the per-thread status
 * total, the byte-progress settlement target and the upfront SQL total. It is
 * restated here as arithmetic rather than called, so a change to the formula
 * makes the two sides disagree instead of moving together.
 */
MU_TEST(test_prop_a_dup_group_counts_its_own_members) {
	FILERECS_FREED_ON_RETURN;
	declare_prop(p, 150);
#define PROP_LENS	3
	struct filerec *files[PROP_FILES];
	unsigned char digests[PROP_DIGESTS][DIGEST_LEN];
	static const uint64_t lens[PROP_LENS] = {
		PROP_LEN, PROP_LEN * 2, PROP_LEN * 3
	};

	free_all_filerecs();
	for (unsigned int i = 0; i < PROP_FILES; i++)
		files[i] = mkfilerec((int64_t)i + 1);
	for (unsigned int i = 0; i < PROP_DIGESTS; i++)
		digest_of(digests[i], i);

	while (prop_next(&p)) {
		_cleanup_(free_results_tree) struct results_tree res = {0};
		unsigned int n = (unsigned int)prop_range(&p, 1, 16);
		unsigned int unique = 0, groups = 0;
		/* Shadow model: which (digest, len) groups exist, and which
		 * (digest, len, file, slot) extents are in them. */
		bool has_group[PROP_DIGESTS][PROP_LENS] = {{false}};
		bool seen[PROP_DIGESTS][PROP_LENS][PROP_FILES][4];
		unsigned int members[PROP_DIGESTS][PROP_LENS] = {{0}};
		struct rb_node *node;

		init_results_tree(&res);
		memset(seen, 0, sizeof(seen));

		for (unsigned int i = 0; i < n; i++) {
			unsigned int d = (unsigned int)prop_below(&p, PROP_DIGESTS);
			unsigned int l = (unsigned int)prop_below(&p, PROP_LENS);
			unsigned int f = (unsigned int)prop_below(&p, PROP_FILES);
			unsigned int slot = (unsigned int)prop_below(&p, 4);

			/*
			 * Repeats on purpose: the same (file, offset) twice is
			 * one extent, not two, and the second insert must free
			 * its own allocation rather than counting it.
			 */
			if (insert_one_result(&res, digests[d], files[f],
					      slot * PROP_LEN * 4, lens[l], 0))
				abort();
			if (!has_group[d][l]) {
				has_group[d][l] = true;
				groups++;
			}
			if (!seen[d][l][f][slot]) {
				seen[d][l][f][slot] = true;
				members[d][l]++;
				unique++;
			}
		}

		prop_check(&p, res.num_extents == unique);
		prop_check(&p, res.num_dupes == groups);

		/* Each group is findable under its own key, and holds exactly
		 * the members the model says. */
		for (unsigned int d = 0; d < PROP_DIGESTS; d++) {
			for (unsigned int l = 0; l < PROP_LENS; l++) {
				struct dupe_extents *g =
					find_dupe_extents(&res, digests[d], lens[l]);

				if (!has_group[d][l]) {
					prop_check(&p, g == NULL);
					continue;
				}
				prop_check(&p, g != NULL);
				prop_check(&p, g->de_num_dupes == members[d][l]);
				prop_check(&p, g->de_len == lens[l]);
			}
		}

		/* The list, the rbtree and the counter are three views of one
		 * membership and must never disagree. */
		for (node = rb_first(&res.root); node; node = rb_next(node)) {
			struct dupe_extents *d =
				rb_entry(node, struct dupe_extents, de_node);
			struct extent *e;
			unsigned int listed = 0, in_tree = 0;
			struct rb_node *m;

			list_for_each_entry(e, &d->de_extents, e_list) {
				prop_check(&p, e->e_parent == d);
				listed++;
			}
			for (m = rb_first(&d->de_extents_root); m; m = rb_next(m))
				in_tree++;

			prop_check(&p, listed == d->de_num_dupes);
			prop_check(&p, in_tree == d->de_num_dupes);
			prop_check(&p, dext_work(d) ==
				   d->de_len * (d->de_num_dupes - 1));
		}

	}
}

/*
 * results_tree_remove_extent()'s cascade, which is the part a fixture gets
 * wrong.
 *
 * A group of one is meaningless - there is nothing left to dedupe against - so
 * dropping to one member removes that member too and frees the group. Removing
 * from a pair therefore takes *both* extents and answers 0, where a straight
 * decrement would say 1. A test written against a three-member group alone
 * never reaches the cascade.
 */
MU_TEST(test_removing_an_extent_collapses_a_group_of_one) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(free_results_tree) struct results_tree res = {0};
	unsigned char digest[DIGEST_LEN];
	struct dupe_extents *d;
	struct extent *e;

	free_all_filerecs();
	init_results_tree(&res);
	digest_of(digest, 1);

	for (unsigned int i = 0; i < 3; i++)
		mu_check(insert_one_result(&res, digest, mkfilerec(i + 1), 0,
					   PROP_LEN, 0) == 0);
	mu_check(res.num_extents == 3 && res.num_dupes == 1);

	/* Three members: one comes out, two remain, and it says so. */
	d = find_dupe_extents(&res, digest, PROP_LEN);
	mu_check(d && d->de_num_dupes == 3);
	e = list_first_entry(&d->de_extents, struct extent, e_list);
	mu_check(results_tree_remove_extent(&res, e) == 2);
	mu_check(res.num_extents == 2);
	mu_check(res.num_dupes == 1);		/* the group survives */

	/* Two members: removing one leaves a group of one, which goes too. */
	d = find_dupe_extents(&res, digest, PROP_LEN);
	mu_check(d != NULL);
	e = list_first_entry(&d->de_extents, struct extent, e_list);
	mu_check(results_tree_remove_extent(&res, e) == 0);
	mu_check(res.num_extents == 0);
	mu_check(res.num_dupes == 0);
	mu_check(RB_EMPTY_ROOT(&res.root));
	mu_check(find_dupe_extents(&res, digest, PROP_LEN) == NULL);
}

/*
 * Groups are keyed on (digest, length) together, not on digest alone: two runs
 * of identical bytes at different lengths are not duplicates of each other,
 * and insert_one_result abort_on()s a length disagreeing with the group it
 * landed in.
 */
MU_TEST(test_a_group_is_keyed_on_digest_and_length_together) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(free_results_tree) struct results_tree res = {0};
	unsigned char digest[DIGEST_LEN], other[DIGEST_LEN];
	struct filerec *a, *b;

	free_all_filerecs();
	init_results_tree(&res);
	a = mkfilerec(1);
	b = mkfilerec(2);
	digest_of(digest, 1);
	digest_of(other, 2);

	mu_check(insert_one_result(&res, digest, a, 0, PROP_LEN, 0) == 0);
	mu_check(insert_one_result(&res, digest, b, 0, PROP_LEN, 0) == 0);
	mu_check(res.num_dupes == 1);

	/* Same digest, different length: a second group, not an abort. */
	mu_check(insert_one_result(&res, digest, a, PROP_LEN * 2, PROP_LEN * 2,
				   0) == 0);
	mu_check(res.num_dupes == 2);

	/* Different digest, same length: a third. */
	mu_check(insert_one_result(&res, other, a, PROP_LEN * 8, PROP_LEN,
				   0) == 0);
	mu_check(res.num_dupes == 3);
	mu_check(res.num_extents == 4);

	/* Each is findable under its own key and not under the other's. */
	mu_check(find_dupe_extents(&res, digest, PROP_LEN) != NULL);
	mu_check(find_dupe_extents(&res, digest, PROP_LEN * 2) != NULL);
	mu_check(find_dupe_extents(&res, other, PROP_LEN) != NULL);
	mu_check(find_dupe_extents(&res, other, PROP_LEN * 2) == NULL);
}

/*
 * insert_result() is the pair-wise entry point find_dupes actually calls;
 * insert_one_result() above is the single-extent variant. Testing the helper
 * and not this one left 36 of results-tree.c's mutants untouched.
 *
 * Two things here that only this signature has. The group's length comes from
 * `endoff[0] - startoff[0] + 1` - **inclusive**, and taken from the *first*
 * pair alone - so an off-by-one silently files the pair under a neighbouring
 * key, where it can never meet the extents it duplicates. And both extents go
 * into one group, so a pair that is really the same extent twice must count
 * once.
 */
MU_TEST(test_insert_result_files_a_pair_under_one_length) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(free_results_tree) struct results_tree res = {0};
	unsigned char digest[DIGEST_LEN];
	struct filerec *recs[2];
	uint64_t startoff[2], endoff[2];
	struct dupe_extents *d;

	free_all_filerecs();
	init_results_tree(&res);
	digest_of(digest, 1);
	recs[0] = mkfilerec(1);
	recs[1] = mkfilerec(2);

	/* An inclusive range of exactly PROP_LEN bytes. */
	startoff[0] = 0;
	endoff[0] = PROP_LEN - 1;
	startoff[1] = PROP_LEN * 4;
	endoff[1] = PROP_LEN * 5 - 1;
	mu_check(insert_result(&res, digest, recs, startoff, endoff) == 0);

	mu_check(res.num_dupes == 1);
	mu_check(res.num_extents == 2);
	d = find_dupe_extents(&res, digest, PROP_LEN);
	mu_check(d != NULL);			/* not PROP_LEN - 1, nor + 1 */
	mu_check(d && d->de_num_dupes == 2);
	mu_check(find_dupe_extents(&res, digest, PROP_LEN - 1) == NULL);
	mu_check(find_dupe_extents(&res, digest, PROP_LEN + 1) == NULL);

	/* The second file's offset is its own, not a copy of the first's. */
	{
		struct extent *e;
		bool at_0 = false, at_4 = false;

		list_for_each_entry(e, &d->de_extents, e_list) {
			if (e->e_file == recs[0] && e->e_loff == 0)
				at_0 = true;
			if (e->e_file == recs[1] && e->e_loff == PROP_LEN * 4)
				at_4 = true;
		}
		mu_check(at_0 && at_4);
	}

	/* The same extent named twice is one member, not two. */
	recs[1] = recs[0];
	startoff[1] = startoff[0];
	endoff[1] = endoff[0];
	mu_check(insert_result(&res, digest, recs, startoff, endoff) == 0);
	mu_check(res.num_extents == 2);		/* unchanged */
	mu_check(d->de_num_dupes == 2);
}

/* A real file to open. Any filesystem will do - this is fd bookkeeping, not
 * dedupe - so it does not need the reflink scratch dir. */
