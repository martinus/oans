/*
 * The dedupe-phase loaders: the hashfile's GET_DUPLICATE_* rows built into
 * filerecs, the hash tree and the results tree (dedupe_load.c).
 *
 * The SQL is the hashfile layer's and the trees are the model's; these tests assert on
 * both at once, through find_dupe_extents() (static in results-tree.c), so
 * they are compiled as part of tu_dbfile.c with the sources they reach into.
 * The row order alone, without a tree, is pinned in test_dbfile.c.
 */
static const char *target_of(struct dupe_extents *d)
{
	if (list_empty(&d->de_extents))
		abort();
	return list_first_entry(&d->de_extents, struct extent, e_list)
		->e_file->filename;
}

/*
 * A whole-file duplicate group loads every member of the window at poff 0.
 *
 * That zero is not incidental. GET_DUPLICATE_FILES has no fiemap to draw on,
 * so whole-file members carry no physical offset - which is exactly why they
 * skip the poff cull (plan_cull_by_poff()) and why `--dedupe-options=only_whole_files` converged
 * while the extent path did not (#186). A loader that invented a poff here
 * would put them back on the path that failed to converge.
 */
MU_TEST(test_whole_file_dupes_load_at_poff_zero) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(free_results_tree) struct results_tree res = {0};
	struct dupe_extents *d;
	struct extent *e;
	unsigned int n = 0;

	free_all_filerecs();
	init_results_tree(&res);

	/* Three copies of one 8 KiB file, all scanned in this window. The
	 * tidiest is deliberately not the first inserted, so "target first" is
	 * a claim about the election rather than about insertion order. */
	put_dupe(db, "/tree/a", 1, 7, 8192, 1, 0, 4);
	put_dupe(db, "/tree/b", 2, 7, 8192, 1, FILE_HAS_HOLE, 1);
	put_dupe(db, "/tree/c", 3, 7, 8192, 1, FILE_DEDUPE_REFUSED, 6);
	/* A file of the same size but a different digest is not a duplicate. */
	put_dupe(db, "/tree/d", 4, 8, 8192, 1, 0, 1);
	/* ...and neither is one of the same digest at a different size. */
	put_dupe(db, "/tree/e", 5, 7, 4096, 1, 0, 1);

	mu_check(dedupe_load_same_files(db, &res, 0, 1, 0) == 0);

	mu_check(res.num_dupes == 1);
	d = only_group(&res);
	mu_check(d->de_num_dupes == 3);
	mu_check(d->de_len == 8192);
	mu_assert_string_eq("/tree/b", target_of(d));	/* ordered first */

	list_for_each_entry(e, &d->de_extents, e_list) {
		mu_check(e->e_loff == 0);
		mu_check(e->e_poff == 0);	/* no fiemap here, and #186 */
		/* /tree/a, b and c are inodes 1, 2 and 3: the open compares. */
		mu_check(e->e_file->ino ==
			 (uint64_t)(e->e_file->filename[6] - 'a') + 1);
		mu_check(e->e_file->refused ==
			 (e->e_file->filename[6] == 'c'));
		mu_check(e->e_file->has_hole ==
			 (e->e_file->filename[6] == 'b'));
		n++;
	}
	mu_check(n == 3);
}

/* Load one window over three same-size copies with the given per-file
 * (flags, nr_extents), and report which one the query elected. Names are
 * assigned in the order given, so a caller can put a low id anywhere. */
static const char *elected_target(const char *const names[3],
				  const unsigned int flags[3],
				  const unsigned int nr_extents[3])
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	static char winner[64];
	struct results_tree res;

	free_all_filerecs();
	init_results_tree(&res);
	for (unsigned int i = 0; i < 3; i++)
		put_dupe(db, names[i], i + 1, 7, 8192, 1, flags[i],
			 nr_extents[i]);
	if (dedupe_load_same_files(db, &res, 0, 1, 0))
		abort();
	snprintf(winner, sizeof(winner), "%s", target_of(only_group(&res)));
	free_results_tree(&res);
	free_all_filerecs();
	return winner;
}

/*
 * Which member becomes the target, one ranking level per case.
 *
 * A read-only member wins outright: the kernel will not write into one, so it
 * has to be the source rather than a destination (#172). Then one with a hole,
 * which its copies store as zeroes. Below that the
 * least-fragmented member wins, because every copy inherits the target's
 * fragmentation. Both are read from columns fixed at scan time rather than
 * probed live, so every generation window reaches the same answer (#197).
 */
MU_TEST(test_the_whole_file_target_prefers_readonly_then_fewest_extents) {
	static const char *const abc[3] = { "/tree/a", "/tree/b", "/tree/c" };
	/* Ids ascend with position, so putting z first gives it the lowest. */
	static const char *const zyx[3] = { "/tree/z", "/tree/y", "/tree/x" };
	static const unsigned int none[3] = { 0, 0, 0 };

	/* Fewest extents wins, and the winner is neither first nor lowest id. */
	{
		static const unsigned int nr[3] = { 9, 2, 5 };

		mu_assert_string_eq("/tree/b", elected_target(abc, none, nr));
	}

	/* One with a hole wins over tidier ones: its copies give the zeroes
	 * they store back only when they are deduped against it. */
	{
		static const unsigned int hole[3] = { 0, 0, FILE_HAS_HOLE };
		static const unsigned int nr[3] = { 1, 3, 9 };

		mu_assert_string_eq("/tree/c", elected_target(abc, hole, nr));
	}

	/* ... the tidiest of two, but never over a read-only one. */
	{
		static const unsigned int two[3] = { 0, FILE_HAS_HOLE,
						     FILE_HAS_HOLE };
		static const unsigned int ro[3] = { FILE_HAS_HOLE, 0,
						    FILE_RO_SUBVOL };
		static const unsigned int nr[3] = { 1, 5, 4 };

		mu_assert_string_eq("/tree/c", elected_target(abc, two, nr));
		mu_assert_string_eq("/tree/c", elected_target(abc, ro, nr));
	}

	/* A read-only member wins even when it is both later and worse. */
	{
		static const unsigned int ro[3] = { 0, 0, FILE_RO_SUBVOL };
		static const unsigned int nr[3] = { 1, 3, 9 };

		mu_assert_string_eq("/tree/c", elected_target(abc, ro, nr));
	}

	/*
	 * Everything else equal, the lowest id breaks the tie - and the names
	 * descend while the ids ascend, so an ordering that fell back to the
	 * filename, or to no tie-break at all, would answer differently.
	 */
	{
		static const unsigned int nr[3] = { 4, 4, 4 };

		mu_assert_string_eq("/tree/z", elected_target(zyx, none, nr));
	}
}

/*
 * #197 itself: two overlapping generation windows must elect the *same*
 * target, and the election ranges over every member of the group rather than
 * the window's.
 *
 * The fixture is built so that weaker elections give different answers. The
 * winner (`old2`) is neither the lowest id nor a member of either window, so
 * an election reduced to min(id) - roughly the pre-#197 behaviour - answers
 * `old1`, and a window-local one answers a member of the window. A fixture
 * whose winner happened to be lowest-id *and* tidiest *and* oldest would pass
 * against all three, which is what the first draft of this test did.
 */
MU_TEST(test_every_window_elects_the_same_whole_file_target) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(free_results_tree) struct results_tree first = {0},
						      second = {0};
	const char *t1, *t2;

	free_all_filerecs();

	/* id 1 is old and ragged; id 2 is old and tidiest - the winner. */
	put_dupe(db, "/tree/old1", 1, 7, 8192, 1, 0, 6);
	put_dupe(db, "/tree/old2", 2, 7, 8192, 1, 0, 1);
	put_dupe(db, "/tree/mid", 3, 7, 8192, 2, 0, 5);
	put_dupe(db, "/tree/new", 4, 7, 8192, 3, 0, 4);

	init_results_tree(&first);
	mu_check(dedupe_load_same_files(db, &first, 1, 2, 1) == 0);
	t1 = target_of(only_group(&first));

	init_results_tree(&second);
	mu_check(dedupe_load_same_files(db, &second, 2, 3, 1) == 0);
	t2 = target_of(only_group(&second));

	/*
	 * These two are the #197 guard in full: target_of() is
	 * list_first_entry(), so naming the same file from both windows says
	 * the query ranked the whole group and the loader preserved that order.
	 * There is no separate flag to check - there was one, and it had no
	 * reader (#237).
	 */
	mu_assert_string_eq("/tree/old2", t1);
	mu_assert_string_eq("/tree/old2", t2);

	/* Each window loads its own new member plus that target, and nothing
	 * else: two members, not four. */
	mu_check(only_group(&first)->de_num_dupes == 2);
	mu_check(only_group(&second)->de_num_dupes == 2);
}

/*
 * An inlined file is not a group member, not a target, and never becomes a
 * filerec at all. oans stores no extents for one and the kernel will not
 * deduplicate it, so a group formed around one is work that can only fail.
 */
MU_TEST(test_an_inlined_file_is_never_loaded_as_a_duplicate) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(free_results_tree) struct results_tree res = {0};
	struct dupe_extents *d;
	struct extent *e;
	unsigned char solo[DIGEST_LEN];
	int64_t inlined;

	free_all_filerecs();
	init_results_tree(&res);
	digest_of(solo, 9);

	/* Two real copies and one inlined, all the same digest and size. */
	put_dupe(db, "/tree/a", 1, 7, 8192, 1, 0, 1);
	put_dupe(db, "/tree/b", 2, 7, 8192, 1, 0, 1);
	inlined = put_dupe(db, "/tree/inline", 3, 7, 8192, 1, FILE_INLINED, 0);

	/*
	 * And a pair that is a pair *only* because of the inlined file. The
	 * group must not exist at all: excluding the inlined file from the
	 * membership but not from the count leaves a group of one real copy,
	 * which has nothing to be deduplicated against and whose work figure
	 * is zero. A fixture with two real copies cannot see that, because the
	 * group qualifies on them alone.
	 */
	put_dupe(db, "/tree/solo", 4, 9, 4096, 1, 0, 1);
	put_dupe(db, "/tree/solo-inl", 5, 9, 4096, 1, FILE_INLINED, 0);
	/* One that would be the target for its hole. */
	put_dupe(db, "/tree/solo-hole", 6, 9, 4096, 1,
		 FILE_INLINED | FILE_HAS_HOLE, 0);

	mu_check(dedupe_load_same_files(db, &res, 0, 1, 0) == 0);

	mu_check(res.num_dupes == 1);		/* the digest-7 group, only */
	mu_check(find_dupe_extents(&res, solo, 4096) == NULL);

	d = only_group(&res);
	mu_check(d->de_num_dupes == 2);
	list_for_each_entry(e, &d->de_extents, e_list)
		mu_check(strcmp(e->e_file->filename, "/tree/inline") != 0);

	/* Not merely absent from the group - never constructed. The loader
	 * creates a filerec per row it accepts, so this is an assertion about
	 * code that ran rather than about rows the query withheld. */
	mu_check(filerec_find(inlined) == NULL);
}

/*
 * Whose extent hashes are worth keeping: a snapshot's are not, as it goes before
 * the live file does, and a member that lost them has none to keep.
 */
MU_TEST(test_a_loaded_file_says_whether_its_hashes_are_worth_keeping) {
	const struct { unsigned int flags; bool keep; } t[] = {
		{ FILE_HASH_KINDS_KNOWN | FILE_EXTENT_HASHES, true },
		{ FILE_HASH_KINDS_KNOWN | FILE_EXTENT_HASHES |
		  FILE_RO_SUBVOL, false },
		{ FILE_HASH_KINDS_KNOWN | FILE_BLOCK_HASHES, false },
		{ 0, true },
		{ FILE_RO_SUBVOL, false },
	};
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

	free_all_filerecs();
	for (unsigned int i = 0; i < ARRAY_SIZE(t); i++) {
		struct filerec *f = NULL;
		char name[32];
		int64_t id;

		snprintf(name, sizeof(name), "/tree/keep%u", i);
		id = put_dupe(db, name, 40 + i, 7, 12288, 1, t[i].flags, 1);
		mu_check(!dedupe_load_one_filerec(db, id, &f) && f);
		mu_check(f->may_keep == t[i].keep);
	}
}

/*
 * dedupe_load_one_filerec() answers "no such file" with success and a NULL
 * out-parameter, not an error. The dedupe phase calls it for ids it read from
 * rows that may since have been pruned, so a missing file is ordinary; a
 * loader returning an error there would abort a whole batch over a file
 * somebody deleted mid-run.
 */
MU_TEST(test_loading_one_filerec_treats_a_missing_id_as_success) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct filerec *f = NULL;
	int64_t id;

	free_all_filerecs();
	id = put_dupe(db, "/tree/only", 31, 7, 12288, 1, FILE_DEDUPE_REFUSED,
		      1);

	mu_check(dedupe_load_one_filerec(db, id, &f) == 0);
	mu_check(f != NULL);
	mu_assert_string_eq("/tree/only", f->filename);
	mu_check(f->fileid == id);
	mu_check(f->size == 12288);		/* the row's size, not a default */
	mu_check(f->ino == 31);			/* and its inode */
	mu_check(f->refused);

	mu_check(f->may_keep);		/* a row that does not say what it has */

	/* Absent: success, and the caller's pointer cleared rather than left
	 * holding whatever it had. */
	f = (struct filerec *)(uintptr_t)0x1;
	mu_check(dedupe_load_one_filerec(db, id + 999, &f) == 0);
	mu_check(f == NULL);
}

/*
 * Block hashes load into a hash tree, and each file's blocks walk out of it
 * in offset order.
 *
 * find_dupes steps through a file's blocks with rb_next() on its block_tree
 * expecting increasing offsets. GET_DUPLICATE_BLOCKS orders a file's rows by
 * rowid, which is the order they were stored in, not by offset - so rows
 * genuinely arrive jumbled, and the offset-keyed tree is what orders them.
 */
MU_TEST(test_block_hashes_load_into_the_tree_in_offset_order) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(free_hash_tree) struct hash_tree tree = {0};
	unsigned char dg[DIGEST_LEN];
	struct block_csum blocks[3];
	struct dupe_blocks_list *dl;
	struct file_block *blk;
	struct filerec *seen[2] = {NULL, NULL};
	unsigned int nfiles = 0;
	int64_t a, b;

	free_all_filerecs();
	init_hash_tree(&tree);
	digest_of(dg, 3);

	a = put_dupe(db, "/tree/a", 1, 7, 12288, 1, 0, 1);
	b = put_dupe(db, "/tree/b", 2, 8, 12288, 1, 0, 1);

	/* Deliberately not ascending. */
	blocks[0].loff = 8192;
	blocks[1].loff = 0;
	blocks[2].loff = 4096;
	for (unsigned int i = 0; i < 3; i++)
		memcpy(blocks[i].digest, dg, DIGEST_LEN);
	mu_check(dbfile_store_block_hashes(db, a, 3, blocks) == 0);
	mu_check(dbfile_store_block_hashes(db, b, 3, blocks) == 0);

	mu_check(dedupe_load_block_hashes(db, &tree, 0, 1) == 0);

	mu_check(tree.num_blocks == 6);
	mu_check(tree.num_hashes == 1);
	dl = find_block_list(&tree, dg);
	mu_check(dl != NULL);
	mu_check(dl->dl_num_elem == 6);

	list_for_each_entry(blk, &dl->dl_list, b_list) {
		if (blk->b_file == seen[0] || blk->b_file == seen[1])
			continue;
		mu_check(nfiles < 2);
		seen[nfiles++] = blk->b_file;
	}
	mu_check(nfiles == 2);

	/* Both files present, each holding exactly 0, 4096, 8192 in order. */
	for (unsigned int f = 0; f < 2; f++) {
		struct rb_node *n;
		unsigned int i = 0;

		for (n = rb_first(&seen[f]->block_tree); n; n = rb_next(n)) {
			blk = rb_entry(n, struct file_block, b_file_next);
			mu_check(blk->b_loff == i * 4096);
			mu_check(blk->b_parent == dl);
			i++;
		}
		mu_check(i == 3);
	}
}

/*
 * Extent hashes load as a group per (digest, length), carrying the physical
 * offset the scan recorded - which is what the extent path needs and the
 * whole-file path deliberately lacks.
 *
 * A group needs two members: one extent with a digest nothing else shares is
 * not a duplicate of anything, and loading it would put a group into the tree
 * that the worker can only throw away.
 */
MU_TEST(test_extent_hashes_load_as_groups_carrying_their_offsets) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(free_results_tree) struct results_tree res = {0};
	struct dupe_extents *d;
	struct extent *e;
	unsigned char shared[DIGEST_LEN], lonely[DIGEST_LEN];
	struct extent_csum ea[2], eb[1];
	int64_t a, b;
	unsigned int seen = 0;

	free_all_filerecs();
	init_results_tree(&res);
	digest_of(shared, 4);
	digest_of(lonely, 5);

	a = put_dupe(db, "/tree/a", 1, 7, 65536, 1, 0, 2);
	b = put_dupe(db, "/tree/b", 2, 8, 65536, 1, 0, 2);

	/* One extent shared between the files, one only file a has. */
	ea[0].loff = 0;
	ea[0].poff = 4096;
	ea[0].len = 4096;
	memcpy(ea[0].digest, shared, DIGEST_LEN);
	ea[1].loff = 4096;
	ea[1].poff = 8192;
	ea[1].len = 4096;
	memcpy(ea[1].digest, lonely, DIGEST_LEN);
	eb[0].loff = 16384;
	eb[0].poff = 65536;
	eb[0].len = 4096;
	memcpy(eb[0].digest, shared, DIGEST_LEN);

	mu_check(dbfile_store_extent_hashes(db, a, 2, ea) == 0);
	mu_check(dbfile_store_extent_hashes(db, b, 1, eb) == 0);

	mu_check(dedupe_load_extent_hashes(db, &res, 0, 1) == 0);

	/* Only the shared digest makes a group. */
	mu_check(res.num_extents == 2);
	d = only_group(&res);
	mu_check(d->de_len == 4096);
	mu_check(!memcmp(d->de_hash, shared, DIGEST_LEN));

	/* Each member keeps the physical offset its row recorded - the extent
	 * path reads it to decide what is already shared. */
	list_for_each_entry(e, &d->de_extents, e_list) {
		if (e->e_loff == 0)
			mu_check(e->e_poff == 4096);
		else if (e->e_loff == 16384)
			mu_check(e->e_poff == 65536);
		else
			mu_fail("an extent at an offset nobody stored");
		seen++;
	}
	mu_check(seen == 2);
}

/*
 * A pass loads a group when it has two members in the pass, or one member in
 * the pass and one from an earlier pass (#260). The loaders look for the older
 * member in a separate probe, so the second case is a branch of its own.
 *
 * The fixture spans three generations and loads the window (1, 2]:
 *   - `span`: an older member (generation 1) and a new one (generation 2).
 *     It must load, as the new member plus the older one as its target.
 *   - `later`: one new member (generation 2) and one from generation 3, after
 *     the window. It must not load: a member the pass has not reached yet is
 *     not a member, and counting it would load a group of one.
 *
 * The new member is stored before the older one, so it has the lower id. A
 * resumed file (#159) is like that: it keeps its row and gets this run's
 * generation. So only the loader's own ordering, not the id order, can put
 * the older member first.
 *
 * Rows use their own inodes and digests and are deleted at the end: every
 * memdb() handle is the same database, so they would otherwise be seen by the
 * tests that run after this one.
 */
static void span_fixture(struct dbhandle *db, int64_t id[3])
{
	id[1] = put_dupe(db, "/span/new", 62, 62, 65536, 2, 0, 2);
	id[0] = put_dupe(db, "/span/old", 61, 61, 65536, 1, 0, 2);
	id[2] = put_dupe(db, "/span/later", 63, 63, 65536, 3, 0, 1);
}

static void span_cleanup(struct dbhandle *db)
{
	exec(db, "delete from files where filename like '/span/%'"); /* hashes cascade */
}

MU_TEST(test_block_groups_spanning_passes_load_with_their_older_member) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(free_hash_tree) struct hash_tree tree = {0};
	unsigned char span[DIGEST_LEN], later[DIGEST_LEN];
	struct block_csum blk;
	struct dupe_blocks_list *dl;
	struct file_block *blk_in;
	bool saw_old = false, saw_new = false;
	int64_t id[3];

	free_all_filerecs();
	init_hash_tree(&tree);
	digest_of(span, 64);
	digest_of(later, 65);
	span_fixture(db, id);

	blk.loff = 0;
	memcpy(blk.digest, span, DIGEST_LEN);
	mu_check(dbfile_store_block_hashes(db, id[0], 1, &blk) == 0);
	mu_check(dbfile_store_block_hashes(db, id[1], 1, &blk) == 0);
	blk.loff = 4096;
	memcpy(blk.digest, later, DIGEST_LEN);
	mu_check(dbfile_store_block_hashes(db, id[1], 1, &blk) == 0);
	mu_check(dbfile_store_block_hashes(db, id[2], 1, &blk) == 0);

	mu_check(dedupe_load_block_hashes(db, &tree, 1, 2) == 0);

	dl = find_block_list(&tree, span);
	mu_check(dl != NULL);
	mu_check(dl->dl_num_elem == 2);
	list_for_each_entry(blk_in, &dl->dl_list, b_list) {
		saw_old |= strcmp(blk_in->b_file->filename, "/span/old") == 0;
		saw_new |= strcmp(blk_in->b_file->filename, "/span/new") == 0;
	}
	mu_check(saw_old && saw_new);
	mu_check(find_block_list(&tree, later) == NULL);

	span_cleanup(db);
}

/*
 * #272: a copy that arrives in a later run and outranks every older one - fewer
 * extents, or read-only - wins the election, which ranges over every member
 * (#197). The older copies were deduped onto the *previous* target in an
 * earlier run, so the window holding the new target has to load them too, or
 * nothing ever moves them: they were loaded as nothing but the new target, a
 * group of one, and the next run had nothing new to load at all.
 *
 * Each case is one group with its own generations; the dedupe phase starts at
 * `phase`, so members at or below it are from an earlier run.
 */
struct t272 { const char *name; unsigned int seq, flags, nr; };

static void t272_put(struct dbhandle *db, const struct t272 *f, unsigned int n)
{
	free_all_filerecs();
	for (unsigned int i = 0; i < n; i++)
		put_dupe(db, f[i].name, 720 + i, 272, 8192, f[i].seq,
			 f[i].flags, f[i].nr);
}

/* The window's group, as "target:member,member,..." in load order. */
static const char *t272_load(struct dbhandle *db, unsigned int lo,
			     unsigned int hi, unsigned int phase)
{
	static char out[256];
	struct results_tree res;
	struct extent *e;
	size_t len = 0;

	init_results_tree(&res);
	if (dedupe_load_same_files(db, &res, lo, hi, phase))
		abort();
	out[0] = 0;
	if (res.num_dupes) {
		list_for_each_entry(e, &only_group(&res)->de_extents, e_list)
			len += snprintf(out + len, sizeof(out) - len, "%s%s",
					len ? "," : "", e->e_file->filename + 6);
	}
	free_results_tree(&res);
	free_all_filerecs();
	return out;
}

static uint64_t t272_work(struct dbhandle *db, unsigned int phase)
{
	uint64_t groups, bytes;

	dbfile_count_dupe_work(db, phase, phase, true, &groups, &bytes);
	return bytes / 8192;			/* in copies */
}

MU_TEST(test_a_new_whole_file_target_takes_the_older_copies_with_it) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

	/* Fewer extents: c arrives in one piece, a and b were fragmented. */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 610, 0, 3 }, { "/t272/b", 610, 0, 3 },
			{ "/t272/c", 611, 0, 1 },
		};

		t272_put(db, f, 3);
		mu_assert_string_eq("c,a,b", t272_load(db, 610, 611, 610));
		mu_check(t272_work(db, 610) == 2);
		/* The next run has nothing new, and nothing is left behind. */
		mu_assert_string_eq("", t272_load(db, 611, 612, 611));
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/* Read-only: a new snapshot outranks writable older copies (#172). */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 620, 0, 1 }, { "/t272/b", 620, 0, 1 },
			{ "/t272/c", 621, FILE_RO_SUBVOL, 4 },
		};

		t272_put(db, f, 3);
		mu_assert_string_eq("c,a,b", t272_load(db, 620, 621, 620));
		mu_check(t272_work(db, 620) == 2);
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/* With a hole: the sparse original of two tidier dense copies. */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 660, 0, 1 }, { "/t272/b", 660, 0, 1 },
			{ "/t272/c", 661, FILE_HAS_HOLE, 4 },
		};

		t272_put(db, f, 3);
		mu_assert_string_eq("c,a,b", t272_load(db, 660, 661, 660));
		mu_check(t272_work(db, 660) == 2);
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/* The control: an older copy stays the target, and only c moves. */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 630, 0, 1 }, { "/t272/b", 630, 0, 1 },
			{ "/t272/c", 631, 0, 3 },
		};

		t272_put(db, f, 3);
		mu_assert_string_eq("a,c", t272_load(db, 630, 631, 630));
		mu_check(t272_work(db, 630) == 1);
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/*
	 * Two windows in one run, the target in the second. The first window
	 * already moves d onto c - every window elects c - so the second loads
	 * the older copies and not d, and the work adds up across the windows:
	 * one copy, then two.
	 */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 640, 0, 3 }, { "/t272/b", 640, 0, 3 },
			{ "/t272/d", 641, 0, 5 }, { "/t272/c", 642, 0, 1 },
		};

		t272_put(db, f, 4);
		mu_assert_string_eq("c,d", t272_load(db, 640, 641, 640));
		mu_assert_string_eq("c,a,b", t272_load(db, 641, 642, 640));
		mu_check(t272_work(db, 640) == 3);
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/*
	 * The same inside one run, even a first one: d is alone in its window
	 * and the target comes later. The group used to count only members up
	 * to the window's end, so d's window saw a group of one and skipped it,
	 * and c's window did not load d either - d was never deduped. On a
	 * synthetic 600k-file hashfile that was 27% of the duplicate bytes of
	 * a first scan.
	 */
	{
		static const struct t272 f[] = {
			{ "/t272/d", 651, 0, 5 }, { "/t272/c", 652, 0, 1 },
		};

		t272_put(db, f, 2);
		mu_assert_string_eq("c,d", t272_load(db, 650, 651, 650));
		/*
		 * d moved already, so c's window has nothing to move onto it
		 * and loads nothing: it used to load c alone, a group of one
		 * that push_results() skipped with a line on every run.
		 */
		mu_assert_string_eq("", t272_load(db, 651, 652, 650));
		mu_check(t272_work(db, 650) == 1);
		exec(db, "delete from files where filename like '/t272/%'");
	}
}

/*
 * #279: every window must take the same member of an extent group first, as
 * #199 made every window do for whole files. The first window took the lowest
 * file id and every later one the older copy with the lowest rowid, and rowids
 * follow hashing order, not listing order. With two batches in flight, a later
 * window could then dedupe onto a copy the earlier one was still moving.
 *
 * The key both use now is (generation, file id, rowid): the first window's
 * target is the earliest generation's, and a later window finds it among the
 * older copies. Each case stores rows in an order that makes the weaker keys
 * disagree.
 */
static const char *extent_target(struct dbhandle *db, unsigned int lo,
				 unsigned int hi, unsigned char *digest)
{
	static char out[64];
	struct results_tree res;
	struct dupe_extents *d;

	free_all_filerecs();
	init_results_tree(&res);
	if (dedupe_load_extent_hashes(db, &res, lo, hi))
		abort();
	d = find_dupe_extents(&res, digest, 4096);
	snprintf(out, sizeof(out), "%s", d ? target_of(d) + 6 : "");
	free_results_tree(&res);
	free_all_filerecs();
	return out;
}

static int64_t t279_put(struct dbhandle *db, const char *name, unsigned int n,
			unsigned int seq)
{
	/* A whole-file digest of its own, so no file is a whole-file dup. */
	return put_dupe(db, name, 790 + n, 790 + n, 65536, seq, 0, 1);
}

static void t279_extent(struct dbhandle *db, int64_t id,
			const unsigned char *digest)
{
	struct extent_csum e = { .loff = 0, .poff = 4096 * (uint64_t)id,
				 .len = 4096 };

	memcpy(e.digest, digest, DIGEST_LEN);
	if (dbfile_store_extent_hashes(db, id, 1, &e))
		abort();
}

MU_TEST(test_every_window_takes_the_same_extent_target) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	unsigned char dg[DIGEST_LEN];
	int64_t x, y, z;

	digest_of(dg, 279);

	/*
	 * x and y share the first window; x has the lower id, y was hashed
	 * first and so has the lower rowid. The issue's reproduction.
	 */
	x = t279_put(db, "/t279/x", 0, 650);
	y = t279_put(db, "/t279/y", 1, 650);
	z = t279_put(db, "/t279/z", 2, 651);
	t279_extent(db, y, dg);
	t279_extent(db, x, dg);
	t279_extent(db, z, dg);
	mu_assert_string_eq("x", extent_target(db, 649, 650, dg));
	mu_assert_string_eq("x", extent_target(db, 650, 651, dg));
	exec(db, "delete from files where filename like '/t279/%'");

	/*
	 * m arrives a generation after t but has the lower id, as a resumed
	 * file does (#159), and the lower rowid. The window after m's must
	 * still take t: m was being moved onto it.
	 */
	y = t279_put(db, "/t279/m", 3, 661);
	x = t279_put(db, "/t279/t", 4, 660);
	z = t279_put(db, "/t279/n", 5, 662);
	t279_extent(db, y, dg);
	t279_extent(db, x, dg);
	t279_extent(db, z, dg);
	mu_assert_string_eq("t", extent_target(db, 660, 661, dg));
	mu_assert_string_eq("t", extent_target(db, 661, 662, dg));

	/* One window over both generations takes t first as well. */
	mu_assert_string_eq("t", extent_target(db, 659, 662, dg));
	exec(db, "delete from files where filename like '/t279/%'");
}

/*
 * A file that kept its extent rows as a member of a whole-file group, and whose
 * last copy the prune has just forgotten, is in no extent group until the scan
 * has given it a new generation (rehash_lone_files()). As the older member k
 * would have n deduped onto it, and be moved to o by the next run. Neither the
 * loader, nor the work estimate, nor the search for extents in no group may see
 * it, whether it is new or old.
 */
MU_TEST(test_a_file_with_kept_extents_is_in_no_extent_group) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	const char *keep = "update files set flags = 2048 "
			   "where filename = '/t279/k'";
	const char *settle = "update files set flags = 0, dedupe_seq = 672 "
			     "where filename = '/t279/k'";
	uint64_t groups, bytes;
	_cleanup_(freep) struct file_extent *got = NULL;
	unsigned char dg[DIGEST_LEN];
	unsigned int n;
	int64_t k, o, w;

	digest_of(dg, 280);
	k = t279_put(db, "/t279/k", 0, 670);
	t279_extent(db, k, dg);
	exec(db, keep);
	free_all_filerecs();
	mu_check(!dbfile_load_nondupe_file_extents(db, k, 0, &got, &n));
	mu_assert_int_eq(0, n);
	o = t279_put(db, "/t279/o", 1, 671);
	t279_extent(db, o, dg);
	mu_assert_string_eq("", extent_target(db, 669, 671, dg));
	mu_assert_string_eq("", extent_target(db, 670, 671, dg));
	for (unsigned int lo = 669; lo <= 670; lo++) {
		dbfile_count_dupe_work(db, lo, lo, false, &groups, &bytes);
		mu_assert_int_eq(0, groups);
	}
	mu_check(!dbfile_load_nondupe_file_extents(db, o, 0, &got, &n));
	mu_assert_int_eq(1, n);

	w = t279_put(db, "/t279/n", 2, 672);
	t279_extent(db, w, dg);
	mu_assert_string_eq("o", extent_target(db, 671, 672, dg));
	/* One window over all three: it does not join their group either. */
	mu_assert_string_eq("o", extent_target(db, 669, 672, dg));
	exec(db, settle);
	mu_assert_string_eq("o", extent_target(db, 671, 672, dg));
	dbfile_count_dupe_work(db, 671, 671, false, &groups, &bytes);
	mu_assert_int_eq(1, groups);
	mu_assert_int_eq(2 * 4096, bytes);
	exec(db, "delete from files where filename like '/t279/%'");
}

/*
 * The extent loader also has to skip whole-file duplicates when it looks for
 * the older member: the whole-file pass deletes their extent rows, and may be
 * doing so while this load runs. So the fixture adds an older whole-file pair
 * whose extents carry both digests and are stored first, with the lowest
 * rowids. Taken as the older member, it would become the target of `span` and
 * would make `later` a group of two.
 */
MU_TEST(test_extent_groups_spanning_passes_load_with_their_older_member) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(free_results_tree) struct results_tree res = {0};
	unsigned char span[DIGEST_LEN], later[DIGEST_LEN];
	struct extent_csum ext, whole[2];
	struct dupe_extents *d;
	int64_t id[3];

	free_all_filerecs();
	init_results_tree(&res);
	digest_of(span, 66);
	digest_of(later, 67);

	whole[0] = (struct extent_csum){ .loff = 0, .poff = 20480, .len = 4096 };
	memcpy(whole[0].digest, span, DIGEST_LEN);
	whole[1] = (struct extent_csum){ .loff = 4096, .poff = 24576, .len = 4096 };
	memcpy(whole[1].digest, later, DIGEST_LEN);
	for (unsigned int i = 0; i < 2; i++) {
		int64_t w = put_dupe(db, i ? "/span/whole2" : "/span/whole1",
				     68 + i, 68, 65536, 1, 0, 2);

		mu_check(dbfile_store_extent_hashes(db, w, 2, whole) == 0);
	}
	span_fixture(db, id);

	ext.loff = 0;
	ext.poff = 4096;
	ext.len = 4096;
	memcpy(ext.digest, span, DIGEST_LEN);
	mu_check(dbfile_store_extent_hashes(db, id[0], 1, &ext) == 0);
	ext.poff = 8192;
	mu_check(dbfile_store_extent_hashes(db, id[1], 1, &ext) == 0);
	ext.loff = 4096;
	ext.poff = 12288;
	memcpy(ext.digest, later, DIGEST_LEN);
	mu_check(dbfile_store_extent_hashes(db, id[1], 1, &ext) == 0);
	ext.loff = 0;
	ext.poff = 16384;
	mu_check(dbfile_store_extent_hashes(db, id[2], 1, &ext) == 0);

	mu_check(dedupe_load_extent_hashes(db, &res, 1, 2) == 0);

	mu_check(find_dupe_extents(&res, later, 4096) == NULL);
	d = find_dupe_extents(&res, span, 4096);
	mu_check(d != NULL);
	mu_check(d->de_num_dupes == 2);
	/* The older member is loaded first, so it is the target. */
	mu_assert_string_eq("/span/old", target_of(d));

	span_cleanup(db);
}

/*
 * The hashfile sink (dedupe_sink_hashfile): what the dedupe workers report,
 * written to the run's handle. A group's rows go into a transaction under the
 * write lock, whose holder hears of it (g->locked) before the first write; the
 * transaction is shared with later groups and committed every max_groups
 * groups, by the sink's timer once it is max_age_ns old, or at flush(). A
 * whole-file group's members wait in memory for the flush instead. The tests
 * that count commits open the sink with no age limit (sink_start()), so a slow
 * run (valgrind) does not see the timer's commits.
 */
static _Atomic unsigned int sink_commits;	/* the timer's thread too */

static int sink_count_commit(void *arg [[maybe_unused]])
{
	sink_commits++;
	return 0;	/* let it commit */
}

struct sink_locked_probe {
	struct dbhandle	*db;
	uint64_t	locks_before;
	unsigned int	calls;
	bool		lock_taken;	/* one more dbfile_lock() by then */
	bool		no_trans;	/* and no transaction open yet */
};

static void sink_locked(void *ctx)
{
	struct sink_locked_probe *p = ctx;
	uint64_t total, contended, wait_ns;

	dbfile_get_lock_stats(&total, &contended, &wait_ns);
	p->calls++;
	p->lock_taken = total == p->locks_before + 1;
	p->no_trans = sqlite3_get_autocommit(p->db->db) != 0;
}

static uint64_t sink_poff(struct dbhandle *db, int64_t fileid, uint64_t loff)
{
	char sql[128];

	snprintf(sql, sizeof(sql), "select poff from extents where fileid = "
		 "%" PRId64 " and loff = %" PRIu64, fileid, loff);
	return dbfile_query_u64(db->db, sql);
}

static uint64_t sink_extents_of(struct dbhandle *db, int64_t fileid)
{
	char sql[96];

	snprintf(sql, sizeof(sql), "select count(*) from extents where "
		 "fileid = %" PRId64, fileid);
	return dbfile_query_u64(db->db, sql);
}

/*
 * Whether the write lock is free, asked from another thread: a sink call that
 * returned with it held hangs the next writer. trylock from the holder's own
 * thread is undefined for a GMutex, so a second thread asks.
 */
static gpointer sink_trylock_thread(gpointer unused [[maybe_unused]])
{
	if (!g_mutex_trylock(&io_mutex))
		return GINT_TO_POINTER(0);
	g_mutex_unlock(&io_mutex);
	return GINT_TO_POINTER(1);
}

static bool sink_lock_is_free(void)
{
	return GPOINTER_TO_INT(g_thread_join(g_thread_new("trylock",
						sink_trylock_thread, NULL)));
}

/*
 * The same after a call on this thread, releasing a lock the call kept: the
 * test then fails instead of hanging every later test that writes (the
 * dbfile tests run after these).
 */
static bool sink_lock_released(void)
{
	if (sink_lock_is_free())
		return true;
	dbfile_unlock();
	return false;
}

/* One group through `sink`, its g->locked answered by `probe`. */
static void sink_commit(const struct dedupe_sink_ops *sink,
			struct dbhandle *db, bool whole_file,
			const struct dedupe_sink_row *rows, unsigned int n,
			struct sink_locked_probe *probe)
{
	uint64_t contended, wait_ns;

	*probe = (struct sink_locked_probe){ .db = db };
	dbfile_get_lock_stats(&probe->locks_before, &contended, &wait_ns);
	sink->commit_group(sink->arg,
		&(struct dedupe_sink_group){ .whole_file = whole_file,
					     .len = 8192,
					     .n = n, .rows = rows,
					     .locked = sink_locked,
					     .ctx = probe });
}

/* Three files with two extents each, digests 42 and 43, at 40960/49152. */
static void sink_fixture(struct dbhandle *db, int64_t id[3])
{
	struct extent_csum ext[2] = {
		{ .loff = 0,    .poff = 40960, .len = 8192 },
		{ .loff = 8192, .poff = 49152, .len = 8192 },
	};

	id[0] = put_dupe(db, "/sink/a", 4101, 41, 16384, 1, 0, 2);
	id[1] = put_dupe(db, "/sink/b", 4102, 41, 16384, 1, 0, 2);
	id[2] = put_dupe(db, "/sink/c", 4103, 41, 16384, 1, 0, 2);
	digest_of(ext[0].digest, 42);
	digest_of(ext[1].digest, 43);
	for (int i = 0; i < 3; i++)
		if (dbfile_store_extent_hashes(db, id[i], 2, ext))
			abort();
	sink_commits = 0;
	sqlite3_commit_hook(db->db, sink_count_commit, NULL);
}

/*
 * The sink the tests use, with a commit-age limit (UINT64_MAX: none, so only
 * the count and flush() commit; 0: the default). Static, so its timer never
 * reads a returned test's stack; sink_fixture_end() stops it.
 */
static struct dedupe_sink_hashfile sink_hs;
static bool sink_hs_live;

static void sink_stop(void)
{
	if (sink_hs_live)
		dedupe_sink_hashfile_end(&sink_hs);
	sink_hs_live = false;
}

static struct dedupe_sink_ops sink_start(struct dbhandle *db,
					 uint64_t max_age_ns)
{
	struct dedupe_sink_ops ops;

	sink_stop();
	ops = dedupe_sink_hashfile(&sink_hs, db);
	if (max_age_ns)
		sink_hs.max_age_ns = max_age_ns;
	sink_hs_live = true;
	return ops;
}

/*
 * The cleanup handler every sink test declares its handle with,
 * `_cleanup_(sink_fixture_end) struct dbhandle *db = memdb()`: stops the sink,
 * then takes the rows away and closes the handle. A failed check returns from
 * the test, and a sink left running kept its transaction open in the shared
 * in-memory database: the next test to write it aborted the run on "database
 * table is locked".
 */
static void sink_fixture_end(struct dbhandle **db)
{
	sink_stop();
	sqlite3_commit_hook((*db)->db, NULL, NULL);
	exec(*db, "delete from files where filename like '/sink/%'");
	dbfile_close_handle(*db);
}

MU_TEST(test_dedupe_sink_hashfile_writes_the_rows_and_commits_them_at_flush) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_hashfile *hs = &sink_hs;
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	int64_t id[3], a, b, c;
	unsigned int commits_open;

	sink_fixture(db, id);
	a = id[0], b = id[1], c = id[2];

	/* Extent group: the rows' poffs, nothing else, in a transaction the
	 * flush commits once. The array holds a third, real row past n, which
	 * must not apply. */
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = a, .loff = 8192, .poff = 999424 },
			{ .fileid = b, .loff = 0,    .poff = 777216 },
			{ .fileid = c, .loff = 0,    .poff = 333824 },
		    }, 2, &probe);
	mu_check(sink_lock_is_free());
	commits_open = sink_commits;
	sink.flush(sink.arg);
	mu_check(sink_lock_is_free());
	mu_assert_int_eq(0, commits_open);
	mu_assert_int_eq(1, sink_commits);
	mu_assert_int_eq(1, probe.calls);
	mu_check(probe.lock_taken);
	mu_check(probe.no_trans);
	mu_check(sink_poff(db, a, 0) == 40960);
	mu_check(sink_poff(db, a, 8192) == 999424);
	mu_check(sink_poff(db, b, 0) == 777216);
	mu_check(sink_poff(db, b, 8192) == 49152);
	mu_check(sink_poff(db, c, 0) == 40960);
	mu_check(sink_poff(db, c, 8192) == 49152);
	mu_check(sink_extents_of(db, a) == 2 && sink_extents_of(db, b) == 2);

	/* Whole-file group: the rows' files lose their extent rows at the
	 * flush, in one commit, and nothing is written or locked before it; the
	 * files rows stay, and so does the third file, past n. */
	sink_commits = 0;
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			{ .fileid = a }, { .fileid = b }, { .fileid = c },
		    }, 2, &probe);
	mu_check(!dbfile_group_open(db) && sink_extents_of(db, a) == 2);
	commits_open = sink_commits;
	sink.flush(sink.arg);
	mu_check(sink_lock_released());
	mu_assert_int_eq(0, commits_open);
	mu_assert_int_eq(1, sink_commits);
	mu_assert_int_eq(1, probe.calls);
	mu_check(!probe.lock_taken);
	mu_check(probe.no_trans);
	mu_check(sink_extents_of(db, a) == 0);
	mu_check(sink_extents_of(db, b) == 0);
	mu_check(sink_extents_of(db, c) == 2);
	mu_check(dbfile_query_u64(db->db, "select count(*) from files where "
				  "filename like '/sink/%'") == 3);
	mu_check(hs->groups == 2 && hs->commits == 2);

	/* A member gone, no transaction open: its files row goes, and its
	 * extents with it, committed by itself. */
	sink_commits = 0;
	sink.remove_file(sink.arg, "/sink/c");
	mu_check(sink_lock_released());
	mu_assert_int_eq(1, sink_commits);
	mu_check(dbfile_query_u64(db->db, "select count(*) from files where "
				  "filename like '/sink/%'") == 2);
	mu_check(dbfile_query_u64(db->db, "select count(*) from files where "
				  "filename = '/sink/c'") == 0);
	mu_check(sink_extents_of(db, c) == 0);

	/* With a group's transaction open, the removal joins it. (a has no
	 * extent rows left to update: the group's statement changes nothing.) */
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = a, .loff = 0, .poff = 1048576 },
		    }, 1, &probe);
	sink.remove_file(sink.arg, "/sink/b");
	mu_check(sink_lock_released());
	commits_open = sink_commits;
	sink.flush(sink.arg);
	mu_assert_int_eq(1, commits_open);
	mu_assert_int_eq(2, sink_commits);
	mu_check(dbfile_query_u64(db->db, "select count(*) from files where "
				  "filename = '/sink/b'") == 0);

}

/*
 * A member that does not open because its root is away (prune.h) is not
 * deleted: the prune kept its row, and so does the phase. Any other gone
 * member's row still goes.
 */
MU_TEST(test_dedupe_sink_hashfile_keeps_a_gone_member_of_a_root_that_is_away) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	static struct prune_keep_root root = { .path = "/sink/a" };
	static const struct prune_keep keep = { .roots = &root, .n = 1 };
	int64_t id[3];

	sink_fixture(db, id);
	sink_hs.keep = &keep;
	mu_check(!sink.remove_file(sink.arg, "/sink/a"));
	mu_check(sink.remove_file(sink.arg, "/sink/b"));
	mu_check(sink_lock_released());
	mu_check(dbfile_query_u64(db->db, "select count(*) from files where "
				  "filename = '/sink/a'") == 1);
	mu_check(dbfile_query_u64(db->db, "select count(*) from files where "
				  "filename = '/sink/b'") == 0);
}

/*
 * Groups share a transaction: it is committed by the group that fills it to
 * max_groups and by flush(); a flush with nothing open commits nothing. (A
 * gone member's removal, which joins it, is the test above's.)
 */
MU_TEST(test_dedupe_sink_hashfile_commits_every_max_groups_and_at_flush) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_hashfile *hs = &sink_hs;
	struct dedupe_sink_ops sink = sink_start(db, 0);
	struct sink_locked_probe probe;
	unsigned int after[7], at_flush, after_flush;
	int64_t id[3];

	mu_assert_int_eq(DEDUPE_COMMIT_GROUPS, hs->max_groups);
	mu_check(hs->max_age_ns == DEDUPE_COMMIT_AGE_NS);
	sink_fixture(db, id);
	hs->max_groups = 3;
	hs->max_age_ns = UINT64_MAX;
	for (unsigned int i = 0; i < 7; i++) {
		sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
				{ .fileid = id[i % 3], .loff = 0,
				  .poff = 1048576 + 4096 * i },
			    }, 1, &probe);
		after[i] = sink_commits;
	}
	at_flush = sink_commits;
	sink.flush(sink.arg);
	after_flush = sink_commits;
	sink.flush(sink.arg);			/* nothing open */
	mu_check(sink_lock_is_free());

	mu_assert_int_eq(0, after[0]);
	mu_assert_int_eq(0, after[1]);
	mu_assert_int_eq(1, after[2]);
	mu_assert_int_eq(1, after[4]);
	mu_assert_int_eq(2, after[5]);
	mu_assert_int_eq(2, at_flush);
	mu_assert_int_eq(3, after_flush);
	mu_assert_int_eq(3, sink_commits);
	mu_check(hs->groups == 7 && hs->commits == 3 && hs->pending == 0);
	mu_check(sink_poff(db, id[0], 0) == 1048576 + 4096 * 6);
	mu_check(sink_poff(db, id[1], 0) == 1048576 + 4096 * 4);
	mu_check(sink_poff(db, id[2], 0) == 1048576 + 4096 * 5);

}

/*
 * A transaction SQLite rolled back by itself (SQLITE_FULL, SQLITE_IOERR) takes
 * the rows of the groups in it, and only those: the next group opens a new
 * transaction rather than committing each row alone, and the flush commits it.
 */
MU_TEST(test_dedupe_sink_hashfile_begins_again_after_a_rolled_back_transaction) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	unsigned int before_flush;
	int64_t id[3];

	sink_fixture(db, id);
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = id[0], .loff = 0, .poff = 1048576 },
		    }, 1, &probe);
	exec(db, "rollback");		/* as SQLite does on SQLITE_FULL */
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = id[1], .loff = 0,    .poff = 2097152 },
			{ .fileid = id[1], .loff = 8192, .poff = 2105344 },
		    }, 2, &probe);
	before_flush = sink_commits;
	sink.flush(sink.arg);

	mu_check(probe.no_trans);
	mu_assert_int_eq(0, before_flush);
	mu_assert_int_eq(1, sink_commits);
	mu_check(sink_poff(db, id[0], 0) == 40960);	/* lost */
	mu_check(sink_poff(db, id[1], 0) == 2097152);
	mu_check(sink_poff(db, id[1], 8192) == 2105344);
}

static unsigned int sink_flags_of(struct dbhandle *db, int64_t fileid)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;

	if (sqlite3_prepare_v2(db->db, "select flags from files where id = ?1",
			       -1, &stmt, NULL) ||
	    sqlite3_bind_int64(stmt, 1, fileid) ||
	    sqlite3_step(stmt) != SQLITE_ROW)
		abort();
	return sqlite3_column_int(stmt, 0);
}

/* A row says it has extent hashes exactly if it has. */
static bool sink_row_is_true(struct dbhandle *db, int64_t fileid)
{
	return (sink_extents_of(db, fileid) != 0) ==
	       !!(sink_flags_of(db, fileid) & FILE_EXTENT_HASHES);
}

/*
 * The members of the whole-file groups since the last flush are written in the
 * order of their ids, max_files to a transaction; an extent group's open one is
 * committed first.
 */
MU_TEST(test_dedupe_sink_hashfile_writes_the_members_sorted_and_in_parts) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, 3600ULL * 1000000000);
	struct sink_locked_probe probe;
	unsigned int commits[4];
	unsigned int none = 0;
	int64_t id[3];
	bool joined;

	mu_assert_int_eq(DEDUPE_COMMIT_FILES, sink_hs.max_files);
	sink_fixture(db, id);
	sink_hs.max_files = 2;
	exec(db, "update files set flags = 64 where filename like '/sink/%';"
		 "create temp table sink_order (n integer primary key, id);"
		 "create temp trigger sink_t after update on main.files begin "
		 "insert into sink_order (id) values (old.id); end");
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = id[0], .loff = 0, .poff = 1048576 },
		    }, 1, &probe);
	sink_commits = 0;
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			{ .fileid = id[2] }, { .fileid = id[0] },
		    }, 2, &probe);
	sink_commit(&sink, db, true, &(struct dedupe_sink_row){
			.fileid = id[1] }, 1, &probe);
	commits[0] = sink_commits;
	sink.flush(sink.arg);
	commits[1] = sink_commits;
	sink.flush(sink.arg);
	commits[2] = sink_commits;
	/* Between two parts another worker can have begun one: committed. */
	exec(db, "begin");
	joined = sink_commit_members(&sink_hs, NULL, &none);
	/* What the end finds waiting is written too. */
	sink_commit(&sink, db, true, &(struct dedupe_sink_row){
			.fileid = id[1] }, 1, &probe);
	sink_stop();
	commits[3] = sink_commits;
	mu_check(dbfile_query_u64(db->db, "select group_concat(id, '') = (select "
		"group_concat(id, '') from (select id from files where filename "
		"like '/sink/%' order by id)) from (select id from sink_order "
		"order by n)") == 1);
	exec(db, "drop trigger sink_t; drop table sink_order");
	mu_assert_int_eq(0, commits[0]);
	mu_assert_int_eq(3, commits[1]);	/* the extent group's, and two */
	mu_assert_int_eq(3, commits[2]);
	/* The hook hears of no empty one. */
	mu_assert_int_eq(4, commits[3]);
	mu_check(joined && sink_hs.groups == 4 && sink_hs.commits == 6 &&
		 !sink_hs.failed);
	for (int i = 0; i < 3; i++)
		mu_check(!sink_extents_of(db, id[i]) &&
			 sink_row_is_true(db, id[i]));
}

/*
 * A part also ends when it is max_age_ns old: a member has any number of extent
 * rows. One member at least, or it would never end; and none is left out.
 */
MU_TEST(test_dedupe_sink_hashfile_ends_a_part_by_its_age) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	int64_t id[3];

	sink_fixture(db, id);
	sink_hs.max_age_ns = 0;
	exec(db, "update files set flags = 64 where filename like '/sink/%'");
	sink_commits = 0;
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			{ .fileid = id[0] }, { .fileid = id[1] },
			{ .fileid = id[2] } }, 3, &probe);
	sink.flush(sink.arg);
	mu_assert_int_eq(3, sink_commits);
	mu_check(!sink_hs.failed);
	for (int i = 0; i < 3; i++)
		mu_check(!sink_extents_of(db, id[i]) &&
			 sink_row_is_true(db, id[i]));
}

/*
 * A member's rows and its bit go in one transaction: when a write fails nothing
 * of the part is left, the parts after it are not tried, and the failure is on
 * record, so the next run loads the groups again.
 */
MU_TEST(test_dedupe_sink_hashfile_undoes_a_part_that_fails) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	unsigned int commits;
	bool open, freed;
	int64_t id[3];
	struct capture c;
	char *out, *err;

	sink_fixture(db, id);
	sink_hs.max_files = 2;
	exec(db, "update files set flags = 64 where filename like '/sink/%';"
		 "create temp trigger sink_t before update on main.files when "
		 "old.filename = '/sink/b' begin select raise(fail, 'full'); "
		 "end");
	sink_commits = 0;
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			{ .fileid = id[0] }, { .fileid = id[1] },
			{ .fileid = id[2] } }, 3, &probe);
	capture_start(&c);
	sink.flush(sink.arg);
	capture_stop(&c, &out, &err);
	g_free(out);
	g_free(err);
	commits = sink_commits;
	open = dbfile_group_open(db);
	freed = sink_lock_released();
	if (open)
		exec(db, "rollback");
	exec(db, "drop trigger sink_t");
	mu_check(sink_hs.failed);
	mu_check(!open && freed);
	mu_assert_int_eq(0, (int)commits);
	for (int i = 0; i < 3; i++)
		mu_check(sink_extents_of(db, id[i]) == 2 &&
			 sink_row_is_true(db, id[i]));
}

/* The digest of the layout sink_fixture() stores, the last extent `more` long. */
static void sink_layout(unsigned char *digest, uint64_t more)
{
	struct running_checksum c;

	running_checksum_init(&c);
	layout_digest_add(&c, 0, 8192);
	layout_digest_add(&c, 8192, 8192 + more);
	running_checksum_digest(&c, digest);
}

/* A row whose hashes may stay as `hashes` says; `stale`: they
 * are of other extents than the file has. */
static struct dedupe_sink_row sink_row(int64_t fileid,
				       enum dedupe_sink_hashes hashes,
				       bool stale)
{
	struct dedupe_sink_row r = { .fileid = fileid, .hashes = hashes };

	sink_layout(r.layout, stale ? 4096 : 0);
	return r;
}

/* The file has its rows, and says it kept them; or has none and says so. */
static bool sink_kept(struct dbhandle *db, int64_t fileid)
{
	const unsigned int bits = FILE_EXTENT_HASHES | FILE_EXTENTS_KEPT;

	return sink_extents_of(db, fileid) == 2 &&
	       (sink_flags_of(db, fileid) & bits) == bits;
}

static bool sink_dropped(struct dbhandle *db, int64_t fileid)
{
	const unsigned int bits = FILE_EXTENT_HASHES | FILE_EXTENTS_KEPT;

	return !sink_extents_of(db, fileid) &&
	       !(sink_flags_of(db, fileid) & bits);
}

/*
 * A group keeps at most two sets of extent rows, its target's and one other
 * member's. That holds over the runs: once a member has kept its rows, another
 * that could does not, unless the first one loses them in the same go.
 */
MU_TEST(test_dedupe_sink_hashfile_keeps_two_sets_of_rows_per_group) {
	const enum dedupe_sink_hashes drop = SINK_HASHES_DROP,
				      keep = SINK_HASHES_KEEP,
				      one = SINK_HASHES_KEEP_ONE;
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	int64_t id[3];

	sink_fixture(db, id);
	exec(db, "update files set flags = 64 where filename like '/sink/%'");
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			sink_row(id[0], keep, false),
			sink_row(id[1], one, false) }, 2, &probe);
	sink.flush(sink.arg);
	mu_check(sink_kept(db, id[0]) && sink_kept(db, id[1]));

	/* The target's own do not count, b's do. */
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			sink_row(id[0], keep, false),
			sink_row(id[2], one, false) }, 2, &probe);
	sink.flush(sink.arg);
	mu_check(sink_kept(db, id[0]) && sink_kept(db, id[1]));
	mu_check(sink_dropped(db, id[2]));

	/* b is the target now, and moved both others. */
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			sink_row(id[1], keep, false),
			sink_row(id[0], drop, false),
			sink_row(id[2], drop, false) }, 3, &probe);
	sink.flush(sink.arg);
	mu_check(sink_kept(db, id[1]));
	mu_check(sink_dropped(db, id[0]) && sink_dropped(db, id[2]));
	mu_check(!sink_hs.failed);
}

/* An older binary deletes a file's rows and leaves the bit: no set of rows. */
MU_TEST(test_dedupe_sink_hashfile_counts_no_set_without_rows) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	int64_t id[3];

	sink_fixture(db, id);
	exec(db, "update files set flags = 64 | 2048 where filename = '/sink/b';"
		 "delete from extents where fileid = "
		 "(select id from files where filename = '/sink/b')");
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			sink_row(id[0], SINK_HASHES_KEEP, false),
			sink_row(id[2], SINK_HASHES_KEEP_ONE, false) }, 2,
		    &probe);
	sink.flush(sink.arg);
	mu_check(sink_kept(db, id[0]) && sink_kept(db, id[2]));
}

/* The rows a member loses are gone before another's turn, whatever the ids. */
MU_TEST(test_dedupe_sink_hashfile_drops_before_it_keeps_one) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	int64_t id[3];

	/* Reported in either order. */
	for (int i = 0; i < 2; i++) {
		struct dedupe_sink_row rows[3];

		exec(db, "delete from files where filename like '/sink/%'");
		sink_fixture(db, id);
		exec(db, "update files set flags = 64 | 2048 "
			 "where filename = '/sink/b'");
		rows[0] = sink_row(id[2], SINK_HASHES_KEEP, false);
		rows[1 + i] = sink_row(id[0], SINK_HASHES_KEEP_ONE, false);
		rows[2 - i] = sink_row(id[1], SINK_HASHES_DROP, false);
		sink_commit(&sink, db, true, rows, 3, &probe);
		sink.flush(sink.arg);
		mu_check(sink_kept(db, id[0]) && sink_kept(db, id[2]));
		mu_check(sink_dropped(db, id[1]));
	}
}

/*
 * Rows of other extents than the dedupe found are stale (a killed run gave the
 * file its target's, or another program did): they go, whoever they belong to. So
 * do those of a file one report wants dropped, whichever comes first.
 */
MU_TEST(test_dedupe_sink_hashfile_keeps_no_stale_rows) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	int64_t id[3];

	sink_fixture(db, id);
	exec(db, "update files set flags = 64 where filename like '/sink/%'");
	sink_commit(&sink, db, true, (struct dedupe_sink_row[]){
			sink_row(id[0], SINK_HASHES_KEEP, true),
			sink_row(id[1], SINK_HASHES_KEEP_ONE, true) }, 2,
		    &probe);
	sink_commit(&sink, db, true, &(struct dedupe_sink_row){
			.fileid = id[2] }, 1, &probe);
	sink_commit(&sink, db, true, &(struct dedupe_sink_row[]){
			sink_row(id[2], SINK_HASHES_KEEP, false) }[0], 1,
		    &probe);
	sink.flush(sink.arg);
	for (int i = 0; i < 3; i++)
		mu_check(sink_dropped(db, id[i]));
	/* None at all match nothing either. */
	sink_commit(&sink, db, true, &(struct dedupe_sink_row[]){
			sink_row(id[2], SINK_HASHES_KEEP, false) }[0], 1,
		    &probe);
	sink.flush(sink.arg);
	mu_check(sink_dropped(db, id[2]));
	mu_check(!sink_hs.failed);
}

/* The sink's counters, read under the lock its timer writes them under. */
static void sink_counts(const struct dedupe_sink_hashfile *hs,
			uint64_t *commits, uint64_t *aged, bool *open)
{
	dbfile_lock();
	*commits = hs->commits;
	*aged = hs->aged;
	*open = dbfile_group_open(hs->db);
	dbfile_unlock();
}

/* Wait up to `ms` for the timer to commit the open transaction. */
static void sink_await_commit(const struct dedupe_sink_hashfile *hs,
			      unsigned int ms, uint64_t *commits,
			      uint64_t *aged, bool *open)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	do {
		g_usleep(5 * 1000);
		sink_counts(hs, commits, aged, open);
	} while (*open && g_get_monotonic_time() < deadline);
}

/* How often the write lock is taken in the next `ms` ms: a loop takes it
 * thousands of times. */
static uint64_t sink_lock_takes_during(unsigned int ms)
{
	uint64_t takes0, takes1, contended, wait_ns;

	dbfile_get_lock_stats(&takes0, &contended, &wait_ns);
	g_usleep(ms * 1000);
	dbfile_get_lock_stats(&takes1, &contended, &wait_ns);
	return takes1 - takes0;
}

/*
 * A transaction no group comes to commit - every worker in a long
 * FIDEDUPERANGE - is committed by the sink's timer once it is max_age_ns old:
 * open, it holds the hashfile's write lock against every other process, whose
 * open writes the config table. Not before: a younger one stays open for the
 * groups after it. Every transaction, not only the first: the timer must hear
 * of the next one (a lost wakeup left all but the first unbounded). Nor does
 * a COMMIT that failed and left the transaction open (a deferred foreign key
 * here, SQLITE_BUSY in a run) end the timer's watch. And it sleeps while none
 * is open, rather than looping on the lock.
 */
MU_TEST(test_dedupe_sink_hashfile_commits_a_transaction_no_group_comes_to) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_hashfile *hs = &sink_hs;
	struct dedupe_sink_ops sink;
	struct sink_locked_probe probe;
	uint64_t commits, aged, young_commits, young_aged;
	uint64_t again_aged, failed_aged, idle_takes, rolled_takes;
	bool open, young_open, again_open, failed_open, failed_kept_open;
	bool timer_joined;
	int64_t id[3];

	sink_fixture(db, id);

	/* Young: a minute's limit, and 50 ms later it is still open. */
	sink = sink_start(db, 60ULL * 1000 * 1000 * 1000);
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = id[0], .loff = 0, .poff = 1048576 },
		    }, 1, &probe);
	g_usleep(50 * 1000);
	sink_counts(hs, &young_commits, &young_aged, &young_open);
	sink_stop();

	/* Old: 20 ms, and no group after it. */
	sink = sink_start(db, 20ULL * 1000 * 1000);
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = id[1], .loff = 0, .poff = 2097152 },
		    }, 1, &probe);
	sink_await_commit(hs, 5000, &commits, &aged, &open);
	/* Then nothing open: the timer sleeps. */
	idle_takes = sink_lock_takes_during(100);
	/* Again, on the same sink: the timer hears of the second one too. */
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = id[1], .loff = 8192, .poff = 2105344 },
		    }, 1, &probe);
	sink_await_commit(hs, 2000, &commits, &again_aged, &again_open);
	sink_stop();
	timer_joined = !sink_hs.timer;

	/* Rolled back by SQLite before it aged: the timer lets it go. */
	sink = sink_start(db, 20ULL * 1000 * 1000);
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = id[2], .loff = 0, .poff = 3145728 },
		    }, 1, &probe);
	/* As SQLite does on SQLITE_FULL; unless the timer was first (a slow
	 * run), which leaves nothing to roll back. */
	dbfile_lock();
	sqlite3_exec(db->db, "rollback", NULL, NULL, NULL);
	dbfile_unlock();
	g_usleep(50 * 1000);	/* past the limit: the timer wakes once */
	rolled_takes = sink_lock_takes_during(100);
	sink_stop();

	/* A COMMIT that fails and leaves it open: the timer tries again. */
	exec(db, "create temp table sink_fk_parent(id integer primary key);"
		 "create temp table sink_fk_child(p integer references"
		 " sink_fk_parent(id) deferrable initially deferred)");
	sink = sink_start(db, 20ULL * 1000 * 1000);
	sink_commit(&sink, db, false, (struct dedupe_sink_row[]){
			{ .fileid = id[0], .loff = 8192, .poff = 1056768 },
		    }, 1, &probe);
	dbfile_lock();
	exec(db, "insert into sink_fk_child values (7)");
	dbfile_unlock();
	sink.flush(sink.arg);	/* fails: the child has no parent */
	dbfile_lock();
	failed_kept_open = dbfile_group_open(db);
	exec(db, "delete from sink_fk_child");
	dbfile_unlock();
	sink_await_commit(hs, 2000, &commits, &failed_aged, &failed_open);
	sink_stop();
	exec(db, "drop table sink_fk_child; drop table sink_fk_parent");

	mu_check(young_commits == 0 && young_aged == 0 && young_open);
	mu_check(aged == 1);
	mu_check(idle_takes < 20);	/* not a loop on the lock */
	mu_check(!again_open && again_aged == 2);
	mu_check(timer_joined);
	mu_check(rolled_takes < 20);
	mu_check(failed_kept_open);
	mu_check(!failed_open && failed_aged >= 1);
	mu_check(sink_poff(db, id[1], 0) == 2097152);
	mu_check(sink_poff(db, id[1], 8192) == 2105344);
	mu_check(sink_poff(db, id[0], 8192) == 1056768);
}

/* A group of `id`'s two rows through a sink of its own; whether it failed. */
static bool sink_fails(struct dbhandle *db, int64_t id, bool whole_file)
{
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;

	sink_commit(&sink, db, whole_file, (struct dedupe_sink_row[]){
			{ .fileid = id, .loff = 0, .poff = 1048576 },
			{ .fileid = id, .loff = 8192, .poff = 1056768 },
		    }, 2, &probe);
	sink.flush(sink.arg);
	sink_stop();
	return sink_hs.failed;
}

/*
 * #475: the holes files got or lost are written when the phase is over, not
 * before: every window elects its targets by them. In one transaction, the last
 * report of a file winning, and nothing else of a row changes.
 */
MU_TEST(test_dedupe_sink_hashfile_writes_the_holes_at_the_end) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	struct sink_locked_probe probe;
	unsigned int before[3], commits_flushed;
	int64_t id[3];

	sink_fixture(db, id);
	mu_check(!dbfile_set_file_flags(db, id[0], FILE_SCAN_CHECKED));
	mu_check(!dbfile_set_file_flags(db, id[1],
					FILE_SCAN_CHECKED | FILE_HAS_HOLE));
	mu_check(!dbfile_set_file_flags(db, id[2], FILE_RO_SUBVOL));
	sink_commits = 0;
	sink.set_has_hole(sink.arg, id[0], true);
	sink.set_has_hole(sink.arg, id[1], false);
	sink.set_has_hole(sink.arg, id[2], false);
	sink.set_has_hole(sink.arg, id[2], true);
	sink_commit(&sink, db, true, &(struct dedupe_sink_row){
			.fileid = id[0] }, 1, &probe);
	sink.flush(sink.arg);
	for (int i = 0; i < 3; i++)
		before[i] = sink_flags_of(db, id[i]);
	commits_flushed = sink_commits;
	sink_stop();
	mu_check(sink_lock_is_free());
	mu_check(before[0] == FILE_SCAN_CHECKED);
	mu_check(before[1] == (FILE_SCAN_CHECKED | FILE_HAS_HOLE));
	mu_check(before[2] == FILE_RO_SUBVOL);
	mu_assert_int_eq(1, commits_flushed);
	mu_assert_int_eq(2, sink_commits);
	mu_check(sink_flags_of(db, id[0]) ==
		 (FILE_SCAN_CHECKED | FILE_HAS_HOLE));
	mu_check(sink_flags_of(db, id[1]) == FILE_SCAN_CHECKED);
	mu_check(sink_flags_of(db, id[2]) == (FILE_RO_SUBVOL | FILE_HAS_HOLE));
	mu_check(!sink_hs.failed && !sink_hs.holes_failed);
}

/*
 * A failure there is one of the run's, and leaves no transaction open. Not one
 * of the groups': their generations are done, and no run checks them again.
 */
MU_TEST(test_dedupe_sink_hashfile_records_holes_it_could_not_write) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	struct dedupe_sink_ops sink = sink_start(db, UINT64_MAX);
	bool open, freed;
	int64_t id[3];
	struct capture c;
	char *out, *err;

	sink_fixture(db, id);
	exec(db, "create temp trigger sink_t before update on main.files when "
		 "old.filename = '/sink/b' begin select raise(fail, 'full'); "
		 "end");
	for (int i = 0; i < 3; i++)
		sink.set_has_hole(sink.arg, id[i], true);
	capture_start(&c);
	sink_stop();
	capture_stop(&c, &out, &err);
	g_free(out);
	g_free(err);
	open = dbfile_group_open(db);
	freed = sink_lock_released();
	if (open)
		exec(db, "rollback");
	exec(db, "drop trigger sink_t");
	mu_check(sink_hs.holes_failed && !sink_hs.failed);
	mu_check(!open && freed);
	mu_check(!(sink_flags_of(db, id[0]) & FILE_HAS_HOLE));
}

static int sink_refuse_commit(void *arg [[maybe_unused]])
{
	return 1;
}

static int sink_deny_begin(void *arg, int action, const char *a, const char *b,
			   const char *c, const char *d)
{
	(void)arg, (void)b, (void)c, (void)d;
	return action == SQLITE_TRANSACTION && !strcmp(a, "BEGIN") ?
		SQLITE_DENY : SQLITE_OK;
}

/*
 * Every write of a worker's report that fails - its BEGIN, a row, the COMMIT,
 * a gone member's removal - is on record in `failed`, which stops the
 * watermark and fails the run. They were dropped: a full disk during the
 * dedupe phase exited 0 with the watermark past rows that never landed. A
 * sink whose writes worked says so.
 */
MU_TEST(test_dedupe_sink_hashfile_records_every_failed_write) {
	_cleanup_(sink_fixture_end) struct dbhandle *db = memdb();
	bool good, good_whole, row, whole, commit, begin, removal, removed;
	bool released;
	struct dedupe_sink_ops sink;
	struct sink_locked_probe probe;
	int64_t id[3];
	struct capture c;
	char *out, *err;

	sink_fixture(db, id);
	capture_start(&c);
	good = sink_fails(db, id[0], false);
	good_whole = sink_fails(db, id[2], true);

	/* The first of two rows: the second one's success must not hide it. */
	exec(db, "create temp trigger sink_t before update on main.extents "
		 "when old.loff = 0 begin select raise(abort, 'full'); end");
	row = sink_fails(db, id[0], false);
	exec(db, "drop trigger sink_t; create temp trigger sink_t before "
		 "delete on main.extents begin select raise(abort, 'full'); end");
	whole = sink_fails(db, id[0], true);
	exec(db, "drop trigger sink_t");

	sqlite3_commit_hook(db->db, sink_refuse_commit, NULL);
	commit = sink_fails(db, id[0], false);
	sqlite3_commit_hook(db->db, NULL, NULL);

	/* BEGIN alone: refused by the authorizer, as SQLITE_BUSY would. */
	sqlite3_set_authorizer(db->db, sink_deny_begin, NULL);
	sink = sink_start(db, UINT64_MAX);
	sink_commit(&sink, db, false, NULL, 0, &probe);
	sqlite3_set_authorizer(db->db, NULL, NULL);
	sink_stop();
	begin = sink_hs.failed;

	sink = sink_start(db, UINT64_MAX);
	sink.remove_file(sink.arg, "/sink/b");
	released = sink_lock_released();
	removed = !sink_hs.failed;
	exec(db, "create temp trigger sink_t before delete on main.files begin "
		 "select raise(abort, 'full'); end");
	sink.remove_file(sink.arg, "/sink/a");
	released &= sink_lock_released();
	exec(db, "drop trigger sink_t");
	sink_stop();
	removal = sink_hs.failed;
	capture_stop(&c, &out, &err);
	g_free(out);
	g_free(err);

	mu_check(released);
	mu_check(!good && !good_whole && removed);
	mu_check(row);
	mu_check(whole);
	mu_check(commit);
	mu_check(begin);
	mu_check(removal);
}
