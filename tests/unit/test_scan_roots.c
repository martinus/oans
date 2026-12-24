/*
 * What a scan's roots and options say about a stored row (scan_roots.c): the
 * prune's reject oracle, and which entries the walk leaves to another root.
 *
 * Compiled as part of tu_prune.c, which #includes scan_roots.c for its statics:
 * the tests record roots without a filesystem to lock.
 */

struct sr_fixture {
	struct scan_rootset	r;
	struct fs_lock		lock;
	struct subvol_cache	subvols;
	char			dir[PATH_MAX];	/* "" until sr_mkdir() */
};

static void sr_init(struct sr_fixture *f)
{
	memset(f, 0, sizeof(*f));
	g_mutex_init(&f->subvols.ro_lock);
	f->r.lock = &f->lock;
	f->r.subvols = &f->subvols;
	f->r.recurse = true;
	scan_roots_begin(&f->r);
	exclude_free();
}

static void sr_free(struct sr_fixture *f)
{
	if (f->dir[0])
		scratch_remove(f->dir);
	scan_roots_free(&f->r);
	subvol_cache_free(&f->subvols);
	ro_subvol_cache_free(&f->subvols);
	g_mutex_clear(&f->subvols.ro_lock);
	exclude_free();
}

/* A directory of its own, as a root of the scan. */
static void sr_mkdir(struct sr_fixture *f)
{
	scratch_make(f->dir, "roots");
	root_record(&f->r, f->dir, ROOT_DIR);
}

static struct stat sr_stat(const char *path)
{
	struct stat st;

	if (lstat(path, &st))
		abort();
	return st;
}

/*
 * A path is left out by an exclude on it or on a directory between it and its
 * root, or by a root that was itself left out. A path outside the roots is not
 * this run's, however it is named.
 */
MU_TEST(test_scan_roots_a_path_is_left_out_by_where_it_lies)
{
	_cleanup_(sr_free) struct sr_fixture f;

	sr_init(&f);
	if (add_exclude_pattern("*.skip") || add_exclude_pattern("build/"))
		abort();
	exclude_compile();
	root_record(&f.r, "/r", ROOT_DIR);
	root_record(&f.r, "/r/out", ROOT_REJECTED);
	root_record(&f.r, "/r/build/in", ROOT_DIR);
	root_record(&f.r, "/taken.skip", ROOT_FILE);

	mu_check(!scan_roots_reject_path(&f.r, "/r/a"));
	mu_check(!scan_roots_reject_path(&f.r, "/r/d/e/a"));
	mu_check(scan_roots_reject_path(&f.r, "/r/a.skip"));
	mu_check(scan_roots_reject_path(&f.r, "/r/build/a"));
	mu_check(scan_roots_reject_path(&f.r, "/r/d/build/e/a"));
	mu_check(scan_roots_reject_path(&f.r, "/r/d/e/build/a"));
	/* "build/" is for directories. */
	mu_check(!scan_roots_reject_path(&f.r, "/r/build"));

	/* Below a root that was left out, and that root itself. */
	mu_check(scan_roots_reject_path(&f.r, "/r/out/a"));
	mu_check(scan_roots_reject_path(&f.r, "/r/out"));
	/* A root the run took, inside an excluded directory or matching one. */
	mu_check(!scan_roots_reject_path(&f.r, "/r/build/in/a"));
	mu_check(!scan_roots_reject_path(&f.r, "/taken.skip"));

	/* Outside: "/rr" only starts like "/r". */
	mu_check(!scan_roots_reject_path(&f.r, "/rr/a.skip"));
	mu_check(!scan_roots_reject_path(&f.r, "/elsewhere/build/a"));
}

/* Without -r the walk stops at the root's own files, and so does its say. */
MU_TEST(test_scan_roots_without_recurse_a_deeper_path_is_not_judged)
{
	_cleanup_(sr_free) struct sr_fixture f;

	sr_init(&f);
	if (add_exclude_pattern("*.skip"))
		abort();
	exclude_compile();
	f.r.recurse = false;
	root_record(&f.r, "/r", ROOT_DIR);
	root_record(&f.r, "/out", ROOT_REJECTED);

	mu_check(scan_roots_reject_path(&f.r, "/r/a.skip"));
	mu_check(!scan_roots_reject_path(&f.r, "/r/d/a.skip"));
	mu_check(scan_roots_reject_path(&f.r, "/out/a"));
	mu_check(!scan_roots_reject_path(&f.r, "/out/d/a"));
}

MU_TEST(test_scan_roots_the_root_directory_covers_everything)
{
	_cleanup_(sr_free) struct sr_fixture f;

	sr_init(&f);
	if (add_exclude_pattern("*.skip") || add_exclude_pattern("build/"))
		abort();
	exclude_compile();
	root_record(&f.r, "/", ROOT_DIR);

	mu_check(!scan_roots_reject_path(&f.r, "/a"));
	mu_check(!scan_roots_reject_path(&f.r, "/d/a"));
	mu_check(scan_roots_reject_path(&f.r, "/a.skip"));
	mu_check(scan_roots_reject_path(&f.r, "/build/a"));
}

/*
 * A root below another one is left to its own walk, whatever became of it: two
 * walks over one directory count each file in it twice.
 */
MU_TEST(test_scan_roots_the_walk_leaves_a_root_to_itself)
{
	const struct statx st = { .stx_mode = S_IFREG | 0600, .stx_size = 1 };
	_cleanup_(sr_free) struct sr_fixture f;

	sr_init(&f);
	exclude_compile();
	root_record(&f.r, "/r", ROOT_DIR);
	mu_check(scan_roots_admit(&f.r, "/r/a", &st));
	root_record(&f.r, "/r/a", ROOT_FILE);
	root_record(&f.r, "/r/out", ROOT_REJECTED);
	mu_check(!scan_roots_admit(&f.r, "/r/a", &st));
	mu_check(!scan_roots_admit(&f.r, "/r/out", &st));
	mu_check(scan_roots_admit(&f.r, "/r/b", &st));
}

/*
 * The walk does not follow a symlink, so a row below a directory that is one by
 * now names a file outside the tree. The root was resolved, and a directory
 * that is gone is for the prune's own rule.
 */
MU_TEST(test_scan_roots_a_row_below_a_symlink_goes)
{
	_cleanup_(sr_free) struct sr_fixture f;
	g_autofree char *sub = NULL, *link = NULL, *via = NULL, *plain = NULL,
			*gone = NULL;
	char file[PATH_MAX];
	struct stat st;

	sr_init(&f);
	exclude_compile();
	sr_mkdir(&f);
	sub = g_build_filename(f.dir, "sub", NULL);
	link = g_build_filename(f.dir, "link", NULL);
	via = g_build_filename(link, "f", NULL);
	gone = g_build_filename(f.dir, "gone", "f", NULL);
	plain = g_build_filename(sub, "f", "f", NULL);
	if (mkdir(sub, 0700) || symlink(sub, link))
		abort();
	scratch_file(sub, "f", 100, 'x', file);
	st = sr_stat(file);

	mu_check(!scan_roots_reject_row(&f.r, file, st.st_ino, 0));
	mu_check(scan_roots_reject_row(&f.r, via, st.st_ino, 0));
	mu_check(scan_roots_reject_path(&f.r, via));
	mu_check(!scan_roots_reject_path(&f.r, gone));
	/* A file where a directory was. */
	mu_check(scan_roots_reject_path(&f.r, plain));
}

/*
 * What is at a stored path now: a row stands for a regular file of its own
 * inode within the size limits, and for nothing else. One that cannot be
 * stat'ed is left alone: the prune has its own rule for a file that is gone.
 */
MU_TEST(test_scan_roots_a_row_goes_by_what_is_at_its_path)
{
	_cleanup_(sr_free) struct sr_fixture f;
	g_autofree char *link = NULL, *fifo = NULL, *sub = NULL, *gone = NULL;
	char file[PATH_MAX], small[PATH_MAX], big[PATH_MAX];
	struct stat st;

	sr_init(&f);
	exclude_compile();
	sr_mkdir(&f);
	f.r.min_filesize = 10;
	f.r.max_filesize = 100;
	scratch_file(f.dir, "f", 100, 'x', file);
	scratch_file(f.dir, "small", 9, 'x', small);
	scratch_file(f.dir, "big", 101, 'x', big);
	link = g_build_filename(f.dir, "link", NULL);
	fifo = g_build_filename(f.dir, "fifo", NULL);
	sub = g_build_filename(f.dir, "sub", NULL);
	gone = g_build_filename(f.dir, "gone", NULL);
	if (symlink(file, link) || mkfifo(fifo, 0600) || mkdir(sub, 0700))
		abort();

	st = sr_stat(file);
	mu_check(!scan_roots_reject_row(&f.r, file, st.st_ino, 0));
	/* Another file took the name. */
	mu_check(scan_roots_reject_row(&f.r, file, st.st_ino + 1, 0));
	st = sr_stat(small);
	mu_check(scan_roots_reject_row(&f.r, small, st.st_ino, 0));
	st = sr_stat(big);
	mu_check(scan_roots_reject_row(&f.r, big, st.st_ino, 0));
	f.r.min_filesize = 0;
	f.r.max_filesize = 0;
	mu_check(!scan_roots_reject_row(&f.r, big, st.st_ino, 0));

	st = sr_stat(link);
	mu_check(scan_roots_reject_row(&f.r, link, st.st_ino, 0));
	st = sr_stat(fifo);
	mu_check(scan_roots_reject_row(&f.r, fifo, st.st_ino, 0));
	st = sr_stat(sub);
	mu_check(scan_roots_reject_row(&f.r, sub, st.st_ino, 0));
	mu_check(!scan_roots_reject_row(&f.r, gone, 1, 0));

	/* Not below a root: not this run's to judge. */
	scan_roots_begin(&f.r);
	root_record(&f.r, "/elsewhere", ROOT_DIR);
	mu_check(!scan_roots_reject_row(&f.r, fifo, 1, 0));
}

/*
 * The same inode number in another subvolume is another file; a subvolume the
 * scan learnt no id for says nothing. Off btrfs a row's subvolume means
 * nothing.
 */
MU_TEST(test_scan_roots_a_row_of_another_subvolume_goes)
{
	_cleanup_(sr_free) struct sr_fixture f;
	char file[PATH_MAX];
	struct stat st;

	sr_init(&f);
	exclude_compile();
	sr_mkdir(&f);
	scratch_file(f.dir, "f", 100, 'x', file);
	st = sr_stat(file);
	f.lock.fs.is_btrfs = true;

	mu_check(!scan_roots_reject_row(&f.r, file, st.st_ino, 256));
	subvol_cache_put(&f.subvols, st.st_dev, 257);
	mu_check(scan_roots_reject_row(&f.r, file, st.st_ino, 256));
	mu_check(!scan_roots_reject_row(&f.r, file, st.st_ino, 257));
	f.lock.fs.is_btrfs = false;
	mu_check(!scan_roots_reject_row(&f.r, file, st.st_ino, 256));
}

/*
 * Under --skip-readonly-subvols a row in a read-only subvolume goes, for a
 * file named as a root too, whose directories are not asked about.
 */
MU_TEST(test_scan_roots_a_row_in_a_skipped_subvolume_goes)
{
	_cleanup_(sr_free) struct sr_fixture f;
	g_autofree char *sub = NULL;
	char file[PATH_MAX], deep[PATH_MAX];
	struct stat st;

	sr_init(&f);
	exclude_compile();
	sr_mkdir(&f);
	scratch_file(f.dir, "f", 100, 'x', file);
	sub = g_build_filename(f.dir, "sub", NULL);
	if (mkdir(sub, 0700))
		abort();
	scratch_file(sub, "f", 100, 'x', deep);
	st = sr_stat(file);
	/* The answer for the device, as the walk would have cached it. */
	f.subvols.ro = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_hash_table_insert(f.subvols.ro, GSIZE_TO_POINTER((gsize)st.st_dev),
			    GINT_TO_POINTER(true));

	f.lock.fs.is_btrfs = true;
	mu_check(!scan_roots_reject_row(&f.r, file, st.st_ino, 0));
	mu_check(!scan_roots_reject_path(&f.r, deep));
	f.r.skip_readonly_subvols = true;
	mu_check(scan_roots_reject_row(&f.r, file, st.st_ino, 0));
	/* By its directory: a writable subvolume in there is not walked. */
	mu_check(scan_roots_reject_path(&f.r, deep));
	mu_check(!scan_roots_reject_path(&f.r, file));
	f.lock.fs.is_btrfs = false;
	mu_check(!scan_roots_reject_row(&f.r, file, st.st_ino, 0));
}

/*
 * An unreadable file still tells which subvolume it is in, through its
 * directory: the device gets its answer, so --skip-readonly-subvols skips the
 * file instead of reporting it as unreadable. A directory on another device
 * says nothing about this one.
 */
MU_TEST(test_subvol_cache_asks_the_directory_of_an_unreadable_file)
{
	_cleanup_(sr_free) struct sr_fixture f;
	char file[PATH_MAX];
	struct stat st;

	sr_init(&f);
	if (geteuid() == 0) {
		printf("[skipped: root can read every file]\n");
		return;
	}
	sr_mkdir(&f);
	scratch_file(f.dir, "f", 100, 'x', file);
	if (chmod(file, 0))
		abort();
	st = sr_stat(file);

	mu_check(!dev_is_readonly_subvol(&f.subvols, st.st_dev + 1, file, NULL));
	mu_check(!f.subvols.ro);
	/* No read-only subvolume, but asked and cached. */
	mu_check(!dev_is_readonly_subvol(&f.subvols, st.st_dev, file, NULL));
	mu_check(f.subvols.ro &&
		 g_hash_table_contains(f.subvols.ro,
				       GSIZE_TO_POINTER((gsize)st.st_dev)));
}
