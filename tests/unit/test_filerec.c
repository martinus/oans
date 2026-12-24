/*
 * The filerec registry and its descriptor refcount.
 *
 * Compiled as part of tu_filerec.c, which #includes filerec.c: the tests at
 * the end trip its ownership checks and plant its registry_owner.
 */

MU_TEST(test_filerec_the_registry_finds_what_was_put_in_it) {
	FILERECS_FREED_ON_RETURN;
	struct filerec *a, *b;

	/* One global registry serves every test, so each starts it over. */
	free_all_filerecs();
	a = mkfilerec(1);
	b = mkfilerec(2);

	mu_check(filerec_find(1) == a);
	mu_check(filerec_find(2) == b);
	mu_check(filerec_find(99) == NULL);	/* never inserted */

	mu_check(!strcmp(a->filename, "/tree/f1"));
	mu_check(a->size == PROP_LEN);
	mu_check(a->fd == -1);			/* not opened yet */

	free_all_filerecs();
	mu_check(filerec_find(1) == NULL);	/* and teardown really clears */
}

/*
 * The reference count balances, and the free that ends it takes the filerec
 * out of the lookup tree - so a later filerec_find() cannot hand back a
 * pointer to freed memory.
 *
 * Deliberately *not* claiming this pins the cross-batch lifetime rule from
 * .claude/rules/dedupe-pipeline.md. That rule is about run_dedupe.c holding
 * a ref per batch, and it is not even true of this module in isolation:
 * free_all_filerecs() frees every filerec whatever its refs, which is what
 * the teardown on the last line of this test does. What is testable here is
 * the smaller claim above.
 */
MU_TEST(test_filerec_is_unfindable_once_its_last_reference_goes) {
	FILERECS_FREED_ON_RETURN;
	struct filerec *f;

	free_all_filerecs();
	f = mkfilerec(1);
	mu_check(f->refs == 0);		/* created unreferenced */

	filerec_get(f);
	filerec_get(f);
	mu_check(f->refs == 2);

	filerec_put(f);
	mu_check(f->refs == 1);
	mu_check(filerec_find(1) == f);	/* one holder left: still live */

	filerec_put(f);
	mu_check(filerec_find(1) == NULL);
}

/*
 * Every filerec is findable by its own id and by no other, for any insertion
 * order. The registry is an rbtree keyed on fileid, so this is what makes
 * cmp_filerecs' answer observable: a comparator that inverts, or that reads
 * the wrong field, still builds *a* tree - just one that cannot find things
 * again.
 */
MU_TEST(test_prop_every_filerec_is_findable_by_its_own_id) {
	FILERECS_FREED_ON_RETURN;
	declare_prop(p, 200);

	while (prop_next(&p)) {
		uint64_t ids[PROP_BLOCKS];
		struct filerec *made[PROP_BLOCKS];
		unsigned int n = (unsigned int)prop_range(&p, 1, ARRAY_SIZE(ids));
		uint64_t id = 0;

		free_all_filerecs();

		/* Ascending with gaps makes them distinct by construction; the
		 * shuffle is what makes the insertion order arbitrary. The gaps
		 * double as ids to look up and miss on. */
		for (unsigned int i = 0; i < n; i++) {
			id += prop_range(&p, 1, 8);
			ids[i] = id;
		}
		prop_shuffle_u64(&p, ids, n);

		for (unsigned int i = 0; i < n; i++)
			made[i] = mkfilerec((int64_t)ids[i]);

		for (unsigned int i = 0; i < n; i++) {
			prop_check(&p, filerec_find((int64_t)ids[i]) == made[i]);
			prop_check(&p, made[i]->fileid == (int64_t)ids[i]);
		}

		/* Past every id inserted: not answered with a neighbour. */
		for (uint64_t probe = id + 1; probe <= id + 4; probe++)
			prop_check(&p, filerec_find((int64_t)probe) == NULL);
	}
}

/*
 * Everything the hash tree counts stays consistent with what is in it, for any
 * mix of files, digests and offsets.
 *
 * Three counters must agree with three different things: tree->num_blocks with
 * the blocks inserted, tree->num_hashes with the *distinct* digests, and each
 * dl_num_elem with that digest's share. Nothing downstream validates them;
 * find_dupes reads them to decide what to compare, so a count that drifts
 * makes oans quietly compare the wrong set.
 *
 * The shadow model (per_digest, next_loff) is kept independently of the tree
 * rather than read back out of it, which is what stops this being a
 * restatement of the code under test.
 */
static struct filerec *mkrealfile(char *path, size_t sz)
{
	int fd;

	snprintf(path, sz, "/tmp/oans-filerec-XXXXXX");
	fd = mkstemp(path);
	if (fd < 0 || write(fd, "hello", 5) != 5)
		abort();
	close(fd);
	return filerec_new(path, 1, 5);
}

/*
 * The file descriptor is reference counted, and that is the whole point: the
 * dedupe phase opens the same file from several groups at once, so a nested
 * open must hand back the descriptor already open rather than a second one.
 * Opening twice and closing twice looks correct either way from the outside -
 * what separates a real refcount from open-and-close-every-time is that the
 * descriptor stays *usable* across the inner close, which is why this reads a
 * byte through it rather than only inspecting the counter.
 */
MU_TEST(test_filerec_holds_one_descriptor_however_often_it_is_opened) {
	FILERECS_FREED_ON_RETURN;
	char path[64];
	struct filerec *f;
	char buf[1];
	int first_fd;

	free_all_filerecs();
	f = mkrealfile(path, sizeof(path));
	mu_check(f->fd == -1 && f->fd_refs == 0);

	mu_check(filerec_open(f, false, &dedupe_io_sys) == 0);
	mu_check(f->fd != -1 && f->fd_refs == 1);
	first_fd = f->fd;

	/* Nested open: the same descriptor, not a second one. */
	mu_check(filerec_open(f, false, &dedupe_io_sys) == 0);
	mu_check(f->fd == first_fd);
	mu_check(f->fd_refs == 2);

	filerec_close(f, &dedupe_io_sys);
	mu_check(f->fd_refs == 1);
	mu_check(f->fd == first_fd);
	/* Still open, which a close-every-time implementation would fail. */
	mu_check(pread(f->fd, buf, 1, 0) == 1 && buf[0] == 'h');

	filerec_close(f, &dedupe_io_sys);
	mu_check(f->fd_refs == 0 && f->fd == -1);

	/* A file that is not there reports the errno and leaves the filerec
	 * closed rather than counting a descriptor it never got. */
	unlink(path);
	mu_check(filerec_open(f, true, &dedupe_io_sys) == ENOENT);
	mu_check(f->fd == -1 && f->fd_refs == 0);
}

/*
 * The real system calls, watched and made to fail: the flags of every open,
 * EPERM for O_NOATIME as for a file of another user, another error for every
 * open, an fstat that fails.
 */
static struct {
	int		flags[4];
	unsigned int	opens, live;
	bool		noatime_eperm;
	int		open_errno, fstat_errno;
} fo;

static int fo_open(const char *path, int flags)
{
	int fd;

	if (fo.opens < ARRAY_SIZE(fo.flags))
		fo.flags[fo.opens] = flags;
	fo.opens++;
	if (fo.open_errno || (fo.noatime_eperm && (flags & O_NOATIME))) {
		errno = fo.open_errno ? fo.open_errno : EPERM;
		return -1;
	}
	fd = dedupe_io_sys.longpath_open(path, flags);
	fo.live += fd != -1;
	return fd;
}

static int fo_close(int fd)
{
	fo.live--;
	return dedupe_io_sys.close(fd);
}

static int fo_fstat(int fd, struct stat *st)
{
	if (fo.fstat_errno) {
		errno = fo.fstat_errno;
		return -1;
	}
	return dedupe_io_sys.fstat(fd, st);
}

static const struct dedupe_io_ops fo_io = {
	.longpath_open	= fo_open,
	.close		= fo_close,
	.fstat		= fo_fstat,
};

/* What a quiet or loud filerec_open() of `path` answers, scanned as inode
 * `ino`, and whether it printed. Closes what it opened. */
static int fo_try(const char *path, uint64_t ino, bool be_quiet, bool *printed)
{
	struct filerec *f = filerec_new(path, 1, 5);
	struct capture c;
	char *out, *err;
	int ret;

	f->ino = ino;
	capture_start(&c);
	ret = filerec_open(f, be_quiet, &fo_io);
	capture_stop(&c, &out, &err);
	if (printed)
		*printed = *out || *err;
	g_free(out);
	g_free(err);
	if (!ret)
		filerec_close(f, &fo_io);
	free_all_filerecs();
	return ret;
}

/*
 * The dedupe phase opens a name long after the scan read it, and takes only
 * the file that was scanned: not another regular file, a directory, a symlink
 * (which would bring in a file outside the tree) or a FIFO (whose open would
 * wait for a writer). Each is FILEREC_REPLACED, says nothing when quiet, and
 * leaves no descriptor open. With no inode recorded, any regular file does.
 */
MU_TEST(test_filerec_open_takes_only_the_file_that_was_scanned) {
	FILERECS_FREED_ON_RETURN;
	char dir[PATH_MAX], file[PATH_MAX + 8], link[PATH_MAX + 8];
	char fifo[PATH_MAX + 8];
	int good, any, other, as_link, as_dir, as_fifo, fd;
	bool made, good_print, quiet_print, loud_print, fifo_print;
	unsigned int live;
	struct stat st;

	free_all_filerecs();
	memset(&fo, 0, sizeof(fo));
	scratch_make(dir, "filerec-open");
	snprintf(file, sizeof(file), "%s/file", dir);
	snprintf(link, sizeof(link), "%s/link", dir);
	snprintf(fifo, sizeof(fifo), "%s/fifo", dir);
	fd = open(file, O_CREAT | O_WRONLY, 0644);
	made = fd >= 0 && fstat(fd, &st) == 0 && symlink("file", link) == 0 &&
	       mkfifo(fifo, 0644) == 0;
	close(fd);

	hang_guard(__func__);
	good = fo_try(file, st.st_ino, false, &good_print);
	any = fo_try(file, 0, true, NULL);
	other = fo_try(file, st.st_ino + 1, true, &quiet_print);
	fo_try(file, st.st_ino + 1, false, &loud_print);
	/* The inode is right each time, so only the other checks can tell. */
	as_link = fo_try(link, st.st_ino, true, NULL);
	stat(dir, &st);
	as_dir = fo_try(dir, st.st_ino, true, NULL);
	stat(fifo, &st);
	as_fifo = fo_try(fifo, st.st_ino, true, &fifo_print);
	hang_unguard();
	live = fo.live;
	scratch_remove(dir);

	mu_check(made);
	mu_assert_int_eq(0, good);
	mu_check(!good_print);
	mu_assert_int_eq(0, any);
	mu_assert_int_eq(FILEREC_REPLACED, other);
	mu_check(!quiet_print && loud_print);
	mu_assert_int_eq(FILEREC_REPLACED, as_link);
	mu_assert_int_eq(FILEREC_REPLACED, as_dir);
	mu_assert_int_eq(FILEREC_REPLACED, as_fifo);
	mu_check(!fifo_print);
	mu_assert_int_eq(0, live);
}

/*
 * The open leaves the access time alone where it may: O_NOATIME is the owner's
 * only, so an EPERM is asked again without it, and with everything else. Any
 * other error is not, and is printed even when quiet. A failing fstat leaves
 * nothing open. A socket's ENXIO is a name that holds no file.
 */
MU_TEST(test_filerec_open_asks_for_noatime_and_falls_back) {
	FILERECS_FREED_ON_RETURN;
	const int need = O_NOFOLLOW | O_NONBLOCK;
	char path[64];
	int plain, denied, eacces, enxio, efstat;
	unsigned int eacces_opens;
	bool printed;

	free_all_filerecs();
	mkrealfile(path, sizeof(path));
	free_all_filerecs();

	memset(&fo, 0, sizeof(fo));
	plain = fo_try(path, 0, true, NULL);
	mu_assert_int_eq(0, plain);
	mu_assert_int_eq(1, fo.opens);
	mu_assert_int_eq(need | O_NOATIME, fo.flags[0] & (need | O_NOATIME));

	memset(&fo, 0, sizeof(fo));
	fo.noatime_eperm = true;
	denied = fo_try(path, 0, true, NULL);
	mu_assert_int_eq(0, denied);
	mu_assert_int_eq(2, fo.opens);
	mu_assert_int_eq(need, fo.flags[1] & (need | O_NOATIME));

	memset(&fo, 0, sizeof(fo));
	fo.open_errno = EACCES;
	eacces = fo_try(path, 0, true, &printed);
	eacces_opens = fo.opens;
	fo.open_errno = ENXIO;
	enxio = fo_try(path, 0, true, NULL);
	mu_assert_int_eq(EACCES, eacces);
	mu_assert_int_eq(1, eacces_opens);
	mu_check(printed);
	mu_assert_int_eq(FILEREC_REPLACED, enxio);

	memset(&fo, 0, sizeof(fo));
	fo.fstat_errno = EIO;
	efstat = fo_try(path, 0, true, NULL);
	unlink(path);
	mu_assert_int_eq(EIO, efstat);
	mu_assert_int_eq(0, fo.live);
}

/*
 * filerec_open_once() is what the dedupe phase uses to open every member of a
 * group without opening any of them twice. It remembers what it has opened in
 * a token tree keyed on the filerec, so asking again is a no-op - and the test
 * of that is the *refcount*, since a second real open would leave a
 * descriptor no close in the batch will ever release.
 */
MU_TEST(test_filerec_open_once_opens_each_file_exactly_once) {
	FILERECS_FREED_ON_RETURN;
	char path[64];
	struct filerec *f;
	_cleanup_(filerec_close_open_list) OPEN_ONCE(open_files, &dedupe_io_sys);

	free_all_filerecs();
	f = mkrealfile(path, sizeof(path));

	mu_check(filerec_open_once(f, &open_files) == 0);
	mu_check(f->fd_refs == 1);

	/* Asked twice, opened once. */
	mu_check(filerec_open_once(f, &open_files) == 0);
	mu_check(f->fd_refs == 1);
	mu_check(filerec_open_once(f, &open_files) == 0);
	mu_check(f->fd_refs == 1);

	filerec_close_open_list(&open_files);
	mu_check(f->fd_refs == 0 && f->fd == -1);
	mu_check(RB_EMPTY_ROOT(&open_files.root));

	/* A missing file is reported, and leaves no token behind claiming it
	 * was opened - otherwise a later pass would skip opening it. */
	unlink(path);
	mu_check(filerec_open_once(f, &open_files) == ENOENT);
	mu_check(RB_EMPTY_ROOT(&open_files.root));
	mu_check(f->fd_refs == 0);
}

/*
 * The token tree is keyed on the filerec *pointer*, which is what makes the
 * lookup above cheap. Worth its own case because pointer ordering is the one
 * comparator here whose operands a test cannot choose: the property below
 * inserts whatever addresses the allocator hands out, so it fails only if the
 * comparator disagrees with itself.
 */
MU_TEST(test_prop_a_filerec_token_is_found_by_its_filerec) {
	FILERECS_FREED_ON_RETURN;
	declare_prop(p, 120);
	struct filerec *files[PROP_FILES];

	free_all_filerecs();
	for (unsigned int i = 0; i < PROP_FILES; i++)
		files[i] = mkfilerec((int64_t)i + 1);

	while (prop_next(&p)) {
		struct rb_root root = RB_ROOT;
		bool inserted[PROP_FILES] = {false};
		uint64_t order[PROP_FILES];
		unsigned int n = (unsigned int)prop_range(&p, 1, PROP_FILES);

		for (unsigned int i = 0; i < PROP_FILES; i++)
			order[i] = i;
		prop_shuffle_u64(&p, order, PROP_FILES);

		for (unsigned int i = 0; i < n; i++) {
			struct filerec *f = files[order[i]];
			struct filerec_token *t = filerec_token_new(f);

			if (!t)
				abort();
			insert_filerec_token_rb(&root, t);
			inserted[order[i]] = true;
		}

		for (unsigned int i = 0; i < PROP_FILES; i++) {
			struct filerec_token *t =
				find_filerec_token_rb(&root, files[i]);

			if (!inserted[i]) {
				prop_check(&p, t == NULL);
				continue;
			}
			prop_check(&p, t != NULL);
			prop_check(&p, t->t_file == files[i]);
		}

		while (!RB_EMPTY_ROOT(&root)) {
			struct filerec_token *t =
				rb_entry(rb_first(&root), struct filerec_token,
					 t_node);

			rb_erase(&t->t_node, &root);
			filerec_token_free(t);
		}
	}
}

/*
 * ---------------------------------------------------------------------------
 * The ownership checks (src/ownership.h), which every test TU compiles in.
 *
 * Each test runs the broken call in a child (in_child(), fixtures.h) and
 * expects an abort naming the rule, then the same body with the call made
 * legal, which must exit: the abort is that check's and no other.
 * ---------------------------------------------------------------------------
 */

static void *own_record_self(void *out)
{
	*(pthread_t *)out = pthread_self();
	return NULL;
}

/*
 * The id of a thread that is not this one. Started and joined in the parent:
 * a child must start no thread (in_child()).
 */
static pthread_t own_another_thread(void)
{
	pthread_t t, id;

	if (pthread_create(&t, NULL, own_record_self, &id) ||
	    pthread_join(t, NULL))
		abort();
	return id;
}

enum own_call { OWN_NEW, OWN_FIND, OWN_GET, OWN_PUT, OWN_FREE };

struct own_registry_case {
	enum own_call	call;
	bool		elsewhere;	/* the registry belongs to `other` */
	pthread_t	other;
};

/* One registry call, made by a thread that owns the registry or not. */
static void own_registry_call(void *arg)
{
	struct own_registry_case *c = arg;
	struct filerec *f;

	free_all_filerecs();
	f = mkfilerec(1);
	filerec_get(f);
	/*
	 * A put that drops the last ref frees, and filerec_free() has the same
	 * check with the same text: hold a second ref so the put's own check is
	 * the one that can fire.
	 */
	if (c->call == OWN_PUT)
		filerec_get(f);
	if (c->elsewhere) {
		registry_owner.thread = c->other;
		registry_owner.claimed = true;
	}
	switch (c->call) {
	case OWN_NEW:
		mkfilerec(2);
		break;
	case OWN_FIND:
		filerec_find(1);
		break;
	case OWN_GET:
		filerec_get(f);
		break;
	case OWN_PUT:
		filerec_put(f);
		break;
	case OWN_FREE:
		free_all_filerecs();
		break;
	}
}

static enum child_end own_registry(enum own_call call, bool elsewhere)
{
	struct own_registry_case c = {
		.call = call, .elsewhere = elsewhere,
		.other = own_another_thread(),
	};

	return in_child(own_registry_call, &c, "L6: only the producer thread");
}

/*
 * L6: the registry has no lock, because one thread - the producer - uses it.
 * A worker creating, finding, refing or freeing a filerec would race the
 * producer on the tree, the list and the counts, silently.
 */
MU_TEST(test_ownership_the_registry_aborts_on_another_thread) {
	static const char *const name[] = {
		[OWN_NEW] = "filerec_new()", [OWN_FIND] = "filerec_find()",
		[OWN_GET] = "filerec_get()", [OWN_PUT] = "filerec_put()",
		[OWN_FREE] = "free_all_filerecs()",
	};
	char msg[96];

	for (enum own_call c = OWN_NEW; c < ARRAY_SIZE(name); c++) {
		snprintf(msg, sizeof(msg), "%s on another thread did not abort",
			 name[c]);
		mu_assert(own_registry(c, true) == CHILD_ABORTED, msg);
		snprintf(msg, sizeof(msg),
			 "%s on the owning thread did not exit cleanly", name[c]);
		mu_assert(own_registry(c, false) == CHILD_EXITED, msg);
	}
}

/* Free a filerec whose block is in a hash tree, before or after the tree. */
static void own_free_linked(void *arg)
{
	bool tree_first = *(bool *)arg;
	unsigned char digest[DIGEST_LEN] = { 0x4c };
	struct hash_tree tree;
	struct filerec *f;

	free_all_filerecs();
	init_hash_tree(&tree);
	f = mkfilerec(1);
	if (insert_hashed_block(&tree, digest, f, 0))
		abort();
	if (tree_first)
		free_hash_tree(&tree);
	free_all_filerecs();
	if (!tree_first)
		free_hash_tree(&tree);
}

/*
 * L4: the hash tree owns the file_blocks, which are linked into their
 * filerec's block_tree too. A filerec freed first leaves the tree pointing
 * into it, and free_hash_tree() then erases nodes from a freed rbtree.
 */
MU_TEST(test_ownership_a_filerec_still_in_a_hash_tree_is_not_freed) {
	bool tree_first = false;

	mu_assert_int_eq(CHILD_ABORTED,
			 in_child(own_free_linked, &tree_first,
				  "L4: free the hash tree before its filerecs"));
	tree_first = true;
	mu_assert_int_eq(CHILD_EXITED,
			 in_child(own_free_linked, &tree_first, NULL));
}

/* Whether this build can read freed memory without reporting it. */
static bool own_may_read_freed_memory(void)
{
#if defined(__SANITIZE_ADDRESS__) || __has_feature(address_sanitizer) || \
	defined(__SANITIZE_THREAD__) || __has_feature(thread_sanitizer)
	return false;	/* ASAN and TSAN both report the read */
#endif
	/* Valgrind's memcheck reports it too, and exits 42 (the CI leg). */
	return !under_valgrind();
}

/* Read a freed object's bytes at `off` through a pointer the compiler cannot
 * follow back to the free. */
static uint64_t own_read_freed(const void *p, size_t off)
{
	uint64_t v;

	__asm__ volatile("" : "+r"(p));
	memcpy(&v, (const char *)p + off, sizeof(v));
	return v;
}

#define	OWN_POISON	0xdbdbdbdbdbdbdbdbULL

/*
 * Poison on free: a filerec, a group or an extent read after its free holds
 * 0xdb, not its old fields, so a stale reader in a build without a sanitizer
 * computes nonsense (a pushed group's work read after its worker freed it is
 * ~2^63) instead of plausible numbers. Read past the first 16 bytes, which the
 * allocator reuses for its free lists. Skipped where the read itself is
 * reported: ASAN quarantines the object and poisons its shadow, TSAN
 * reports a heap-use-after-free, valgrind flags the read.
 */
MU_TEST(test_ownership_freed_model_objects_read_as_poison) {
	FILERECS_FREED_ON_RETURN;
	unsigned char digest[DIGEST_LEN] = { 0x50 };
	_cleanup_(free_results_tree) struct results_tree res = {0};
	struct dupe_extents *dext;
	struct extent *e;
	struct filerec *a, *b;

	if (!own_may_read_freed_memory()) {
		printf("\n[skipped: freed memory is not readable here]\n");
		return;
	}
	free_all_filerecs();
	a = mkfilerec(1);
	b = mkfilerec(2);
	init_results_tree(&res);
	mu_check(insert_one_result(&res, digest, a, 0, 4096, 1 << 20) == 0);
	mu_check(insert_one_result(&res, digest, b, 0, 4096, 2 << 20) == 0);
	dext = only_group(&res);
	e = list_first_entry(&dext->de_extents, struct extent, e_list);

	free_results_tree(&res);
	free_all_filerecs();

	_Static_assert(offsetof(struct filerec, size) >= 16, "");
	_Static_assert(offsetof(struct extent, e_poff) >= 16, "");
	_Static_assert(offsetof(struct dupe_extents, de_hash) >= 16, "");
	mu_check(own_read_freed(a, offsetof(struct filerec, size)) ==
		 OWN_POISON);
	mu_check(own_read_freed(e, offsetof(struct extent, e_poff)) ==
		 OWN_POISON);
	mu_check(own_read_freed(dext, offsetof(struct dupe_extents, de_hash)) ==
		 OWN_POISON);
}
