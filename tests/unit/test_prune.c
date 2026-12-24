/*
 * The prune after a scan (prune.c): which rows name files that are gone.
 *
 * Compiled as part of tu_prune.c, which #includes prune.c for prune_missing():
 * the same walk with a stand-in for stat(), so ENOENT, EACCES and "exists"
 * need no filesystem, and the test sees every path the prune asks about.
 */

/*
 * The stand-in filesystem: a path in `fake_fs` fails with its errno (0:
 * exists); a path under "/absent/" is ENOENT; anything else exists. Every
 * call is logged, space-separated, so a test can pin which paths the prune
 * stat()s and in what order.
 */
struct fake_path {
	const char *path;
	int err;
};
static const struct fake_path *fake_fs;
static size_t fake_fs_n;
static GString *stat_log;
static unsigned int stat_calls;

static int fake_stat(const char *path, struct stat *st)
{
	int err = 0;

	stat_calls++;
	if (stat_log)
		g_string_append_printf(stat_log, "%s ", path);
	if (strncmp(path, "/absent/", 8) == 0)
		err = ENOENT;
	for (size_t i = 0; i < fake_fs_n; i++) {
		if (strcmp(fake_fs[i].path, path) == 0)
			err = fake_fs[i].err;
	}
	if (err) {
		errno = err;
		return -1;
	}
	memset(st, 0, sizeof(*st));
	return 0;
}

#define USE_FAKE_FS(table)						\
	do {								\
		fake_fs = (table);					\
		fake_fs_n = ARRAY_SIZE(table);				\
		stat_calls = 0;						\
	} while (0)

static void prune_report_free(struct prune_report *pr)
{
	free(pr->gone_dir);
}

/* No scan ran before this prune. */
static const struct prune_oracles ask_nothing;

static bool has_file(struct dbhandle *db, const char *name)
{
	g_autofree char *sql = g_strdup_printf(
		"select count(*) from files where filename = '%s'", name);

	return dbfile_query_u64(db->db, sql) == 1;
}

/*
 * Only a path that resolves to ENOENT or ENOTDIR is gone. Any other failure
 * keeps the row: EACCES on a directory whose permissions changed, or EIO on
 * a disk going bad, would otherwise delete the hashes of files that are
 * still there - so the run that was meant to notice the disk is failing
 * rebuilds the cache instead.
 */
MU_TEST(test_prune_only_enoent_and_enotdir_mean_gone) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	static const struct fake_path fs[] = {
		{ "/t/noent", ENOENT }, { "/t/notdir", ENOTDIR },
		{ "/t/acces", EACCES }, { "/t/io", EIO }, { "/t/loop", ELOOP },
	};

	USE_FAKE_FS(fs);
	put_file(db, "/t/ok", 1, 1);
	put_file(db, "/t/noent", 2, 1);
	put_file(db, "/t/acces", 3, 1);
	put_file(db, "/t/notdir", 4, 1);
	put_file(db, "/t/io", 5, 1);
	put_file(db, "/t/loop", 6, 1);

	mu_check(prune_missing(db, &ask_nothing, fake_stat, &(struct prune_report){0}) == 2);
	mu_check(rows(db, "files") == 4);
	mu_check(!has_file(db, "/t/noent"));
	mu_check(!has_file(db, "/t/notdir"));
	mu_check(has_file(db, "/t/ok"));
	mu_check(has_file(db, "/t/acces"));
	mu_check(has_file(db, "/t/io"));
	mu_check(has_file(db, "/t/loop"));
}

static bool saw_only_the_first(int64_t id, void *ctx)
{
	(void)ctx;
	return id == 1;
}

static bool saw_everything(int64_t id, void *ctx)
{
	(void)id;
	(void)ctx;
	return true;
}

/*
 * The seen-oracle is the scan's "I confirmed this one on disk", and it must
 * short-circuit the stat entirely: the common case is that nothing was
 * deleted, and then the prune must cost no stat() at all. A row it accepts
 * stays even though the stand-in says it is gone.
 */
MU_TEST(test_prune_asks_no_stat_for_what_the_walk_saw) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	g_autoptr(GString) log = g_string_new("");
	_cleanup_(prune_report_free) struct prune_report pr = {0};
	static const struct fake_path fs[] = {
		{ "/t/a", ENOENT }, { "/t/b", ENOENT },
	};

	USE_FAKE_FS(fs);
	mu_check(put_file(db, "/t/a", 1, 1) == 1);
	put_file(db, "/t/b", 2, 1);

	mu_check(prune_missing(db, &(struct prune_oracles){
				.seen = saw_everything }, fake_stat, &pr) == 0);
	mu_check(stat_calls == 0);
	mu_check(rows(db, "files") == 2);

	/* b's own stat, then its parent's: is the whole of /t gone? */
	stat_log = log;
	mu_check(prune_missing(db, &(struct prune_oracles){
				.seen = saw_only_the_first }, fake_stat, &pr) == 1);
	stat_log = NULL;
	mu_assert_string_eq("/t/b /t ", log->str);
	mu_check(has_file(db, "/t/a"));
	mu_check(!has_file(db, "/t/b"));
}

/*
 * Once a directory is known to be gone, the rest of its tree is gone without
 * a stat() each, and the climb to it costs one stat() per level, once. The
 * shortcut must not reach a directory that only looks alike: /g-here starts
 * with /g and comes right after it, holding one file that exists and one
 * that does not. The report names the first gone directory and counts the
 * files found in gone directories.
 */
MU_TEST(test_prune_a_gone_tree_costs_a_stat_per_level_not_per_file) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	g_autoptr(GString) log = g_string_new("");
	struct prune_report pr = {0};
	static const struct fake_path fs[] = {
		{ "/g", ENOENT }, { "/g/a", ENOENT },
		{ "/g-here/d", ENOENT },
		{ "/top/x", ENOENT }, { "/top/x/y", ENOENT },
		{ "/top/x/y/z", ENOENT }, { "/top/x/y/z/f", ENOENT },
	};

	USE_FAKE_FS(fs);
	put_file(db, "/g/a", 1, 1);
	put_file(db, "/g/sub/b", 2, 1);		/* below /g: no stat */
	put_file(db, "/g-here/c", 3, 1);		/* exists */
	put_file(db, "/g-here/d", 4, 1);		/* gone, /g-here is not */
	put_file(db, "/top/x/y/z/f", 5, 1);	/* climbs to /top/x */
	put_file(db, "/top/x/q", 6, 1);		/* below /top/x: no stat */
	put_file(db, "/top/keep", 7, 1);		/* exists */

	stat_log = log;
	mu_check(prune_missing(db, &ask_nothing, fake_stat, &pr) == 5);
	stat_log = NULL;
	mu_assert_string_eq("/g/a /g /g-here/c /g-here/d /g-here "
			    "/top/x/y/z/f /top/x/y/z /top/x/y /top/x /top "
			    "/top/keep ", log->str);
	mu_check(has_file(db, "/g-here/c"));
	mu_check(has_file(db, "/top/keep"));
	mu_check(rows(db, "files") == 2);
	mu_check(pr.in_gone_dirs == 4);
	mu_assert_string_eq("/g", pr.gone_dir);
	free(pr.gone_dir);
}

/*
 * More missing files than the collector's initial capacity, so the array has
 * to grow. 512 is where it starts; a growth that loses or duplicates ids
 * deletes the wrong rows, and at 8 files nothing would ever notice.
 */
MU_TEST(test_prune_grows_past_its_initial_capacity) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	static const struct fake_path fs[] = {
		{ "/keep", 0 },
	};
	const unsigned int n = 600;
	char name[64];

	USE_FAKE_FS(fs);
	mu_check(dbfile_begin_trans(db->db) == 0);
	for (unsigned int i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "/absent/%u", i);
		put_file(db, name, 1000 + i, 1);
	}
	put_file(db, "/keep", 1, 1);
	mu_check(dbfile_commit_trans(db->db) == 0);
	mu_check(rows(db, "files") == n + 1);

	mu_check(prune_missing(db, &ask_nothing, fake_stat, &(struct prune_report){0}) == (int64_t)n);
	mu_check(rows(db, "files") == 1);
	mu_check(has_file(db, "/keep"));
}

/* The id the walk claims it confirmed on disk, handed over as the context. */
static bool claims_seen(int64_t id, void *ctx)
{
	const int64_t *seen_id = ctx;

	return seen_id && id == *seen_id;
}

/* Rejects every row of subvolume 7 but inode 3, logging what it is asked. */
static bool rejects_subvol_7(const struct dbfile_path_row *row, void *ctx)
{
	GString *log = ctx;

	g_string_append_printf(log, "%s:%llu:%llu ", row->filename,
			       (unsigned long long)row->ino,
			       (unsigned long long)row->subvol);
	return row->subvol == 7 && row->ino != 3;
}

/*
 * The scan's say about a row it did not confirm: one it leaves out goes though
 * its file exists or cannot be stat'ed, and is counted apart from the deleted
 * ones. It is asked about no row it saw, which the common run is all of, and
 * none that is gone.
 */
MU_TEST(test_prune_drops_what_the_scan_rejects) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(prune_report_free) struct prune_report pr = {0};
	g_autoptr(GString) log = g_string_new("");
	static const struct fake_path fs[] = {
		{ "/r/gone", ENOENT }, { "/r/acces", EACCES },
	};
	const struct prune_oracles ask = { .seen = saw_only_the_first,
					   .reject = rejects_subvol_7,
					   .ctx = log };

	USE_FAKE_FS(fs);
	mu_check(put_row(db, "/r/seen", 1, 7, 10, 1) == 1);
	put_row(db, "/r/out", 2, 7, 10, 1);
	put_row(db, "/r/in", 3, 7, 10, 1);
	put_row(db, "/r/gone", 4, 7, 10, 1);
	put_row(db, "/r/acces", 5, 7, 10, 1);

	mu_check(prune_missing(db, &ask, fake_stat, &pr) == 3);
	mu_assert_string_eq("/r/out:2:7 /r/in:3:7 /r/acces:5:7 ", log->str);
	mu_check(pr.rejected == 2);
	mu_check(pr.in_gone_dirs == 0);
	mu_check(has_file(db, "/r/seen"));
	mu_check(has_file(db, "/r/in"));
	mu_check(rows(db, "files") == 2);
}

/* A file that exists for the length of a test; the prune keeps its row. */
static void mkpresent(char *tmpl)
{
	int fd = mkstemp(tmpl);

	if (fd < 0)
		abort();
	close(fd);
}

/*
 * The prune's actual contract against the real stat() (longpath_stat()),
 * which the first cut only tested from one side: it removes rows whose path
 * is *gone* and keeps everything else. Testing only the removal half leaves
 * "delete what this run did not walk" passing, and that is the mistake the
 * rule exists to prevent - it would wipe a shared hashfile the moment anyone
 * scanned a subdirectory.
 *
 * Needs a real file, but any filesystem will do: the rule is a stat(), not a
 * dedupe.
 */
MU_TEST(test_prune_keeps_what_still_exists) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	char present[] = "/tmp/oans-prune-XXXXXX";
	_cleanup_(prune_report_free) struct prune_report pr = {0};

	mkpresent(present);
	put_file(db, present, 1, 1);
	put_file(db, "/tmp/oans-prune-definitely-not-here", 2, 1);
	mu_check(rows(db, "files") == 2);

	/* One gone, one still there. */
	mu_check(prune_missing_files(db, &ask_nothing, &pr) == 1);
	mu_check(rows(db, "files") == 1);
	mu_check(dbfile_query_u64(db->db, "select ino from files") == 1);

	/* A missing file the walk claims to have seen survives... */
	int64_t ghost = put_file(db, "/tmp/oans-prune-also-not-here", 3, 1);

	mu_check(prune_missing_files(db, &(struct prune_oracles){
				.seen = claims_seen, .ctx = &ghost }, &pr) == 0);
	mu_check(rows(db, "files") == 2);

	/* ...and goes once the claim is withdrawn. */
	int64_t none = 0;

	mu_check(prune_missing_files(db, &(struct prune_oracles){
				.seen = claims_seen, .ctx = &none }, &pr) == 1);
	mu_check(rows(db, "files") == 1);

	/*
	 * ENOTDIR, the other way a path stops naming a file: a component of it
	 * is now a regular file rather than a directory.
	 */
	char under[sizeof(present) + 8];

	snprintf(under, sizeof(under), "%s/child", present);
	put_file(db, under, 4, 1);
	mu_check(rows(db, "files") == 2);
	mu_check(prune_missing_files(db, &ask_nothing, &pr) == 1);
	mu_check(dbfile_query_u64(db->db, "select ino from files") == 1);

	/*
	 * Any other failure is not "gone". A symlink loop (ELOOP) stands in for
	 * EACCES and EIO, because it is the only one of them a test can produce
	 * without being root or breaking hardware.
	 */
	char loop[] = "/tmp/oans-prune-loop-XXXXXX";

	if (!mkdtemp(loop))
		abort();
	rmdir(loop);
	if (symlink(loop, loop))
		abort();
	put_file(db, loop, 5, 1);
	mu_check(rows(db, "files") == 2);
	mu_check(prune_missing_files(db, &ask_nothing, &pr) == 0);
	mu_check(rows(db, "files") == 2);
	unlink(loop);

	unlink(present);
}

/*
 * A stored root a replay found missing or empty is probably not mounted: the
 * rows of it and below it stay, uncounted among the gone and without a stat(),
 * and each root counts its own. A name that only starts like the root is no
 * part of it, and a root the hashfile has no row of kept nothing.
 */
MU_TEST(test_prune_keeps_the_rows_of_a_root_that_is_away) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(prune_keep_free) struct prune_keep keep = {0}, none = {0};
	struct prune_report pr = { .keep = &keep }, pr_none = { .keep = &none };
	g_autoptr(GString) log = g_string_new("");
	static const struct fake_path fs[] = {
		{ "/mnt/x-other", ENOENT },
	};

	USE_FAKE_FS(fs);
	put_file(db, "/absent/a/f", 1, 1);
	put_file(db, "/absent/a/sub/g", 2, 1);
	put_file(db, "/absent/d/b", 3, 1);		/* the root is a file */
	put_file(db, "/absent/c/f", 4, 1);	/* no root: gone */
	put_file(db, "/absent/a2/f", 5, 1);	/* not below /absent/a */
	put_file(db, "/mnt/x-other", 6, 1);

	prune_keep_add(&keep, "/mnt/x", false);
	mu_check(!prune_keep_any(&keep));
	prune_keep_add(&keep, "/absent/a", true);
	prune_keep_add(&keep, "/absent/d/b", false);
	stat_log = log;
	mu_check(prune_missing(db, &ask_nothing, fake_stat, &pr) == 3);
	stat_log = NULL;
	mu_check(!strstr(log->str, "/absent/a/") &&
		 !strstr(log->str, "/absent/d/b"));
	mu_check(has_file(db, "/absent/a/f") && has_file(db, "/absent/a/sub/g"));
	mu_check(has_file(db, "/absent/d/b"));
	mu_check(rows(db, "files") == 3);
	mu_check(keep.roots[0].rows == 0);
	mu_check(keep.roots[1].rows == 2 && keep.roots[1].missing);
	mu_check(keep.roots[2].rows == 1 && !keep.roots[2].missing);
	mu_check(prune_keep_any(&keep));
	mu_check(pr.in_gone_dirs == 2);
	free(pr.gone_dir);

	/* With no such root, an explicit run, they go. */
	mu_check(prune_missing(db, &ask_nothing, fake_stat, &pr_none) == 3);
	mu_check(rows(db, "files") == 0);
	free(pr_none.gone_dir);
}

/*
 * The scan has no say about a row of a root that is away either: what is at the
 * path now is the bare mount point. Nor is it asked, or counted for the row. A
 * root that was a single file and has another kind of thing at its path is the
 * exception a deleted one is, and there the scan decides.
 */
MU_TEST(test_prune_a_root_that_is_away_keeps_what_the_scan_rejects) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(prune_keep_free) struct prune_keep keep = {0};
	_cleanup_(prune_report_free) struct prune_report pr = { .keep = &keep };
	g_autoptr(GString) log = g_string_new("");
	const struct prune_oracles ask = { .reject = rejects_subvol_7,
					   .ctx = log };

	fake_fs_n = 0;
	put_row(db, "/mnt/away/out", 1, 7, 10, 1);
	put_row(db, "/absent/away/out", 2, 7, 10, 1);
	put_row(db, "/mnt/here/out", 4, 7, 10, 1);
	put_row(db, "/mnt/file", 5, 7, 10, 1);
	prune_keep_add(&keep, "/mnt/away", false);
	prune_keep_add(&keep, "/absent/away", true);
	prune_keep_add(&keep, "/mnt/file", false);

	mu_check(prune_missing(db, &ask, fake_stat, &pr) == 2);
	mu_assert_string_eq("/mnt/here/out:4:7 /mnt/file:5:7 ", log->str);
	mu_check(pr.rejected == 2);
	mu_check(pr.in_gone_dirs == 0);
	mu_check(has_file(db, "/mnt/away/out"));
	mu_check(has_file(db, "/absent/away/out"));
	mu_check(rows(db, "files") == 2);
	mu_check(keep.roots[0].rows == 1 && keep.roots[1].rows == 1);
	mu_check(keep.roots[2].rows == 0);
}

/*
 * A root that was a single file, missing with its directory still there, was
 * deleted, not unmounted: its row goes like any deleted file's, or it stayed
 * for good. One whose directory went with it is kept, and a file that shares
 * only the root's directory is not the root.
 */
MU_TEST(test_prune_removes_a_deleted_root_that_was_a_file) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(prune_keep_free) struct prune_keep keep = {0};
	struct prune_report pr = { .keep = &keep };
	static const struct fake_path fs[] = {
		{ "/mnt/root", ENOENT },
		{ "/mnt/dir", ENOENT }, { "/mnt/dir/f", ENOENT },
	};

	USE_FAKE_FS(fs);
	put_file(db, "/mnt/root", 1, 1);
	put_file(db, "/absent/d/root", 2, 1);
	put_file(db, "/mnt/dir/f", 3, 1);
	prune_keep_add(&keep, "/mnt/root", true);
	prune_keep_add(&keep, "/absent/d/root", true);
	prune_keep_add(&keep, "/mnt/dir", true);
	mu_check(prune_missing(db, &ask_nothing, fake_stat, &pr) == 1);
	mu_check(!has_file(db, "/mnt/root"));
	mu_check(has_file(db, "/absent/d/root") && has_file(db, "/mnt/dir/f"));
	mu_check(keep.roots[0].rows == 0);
	mu_check(keep.roots[1].rows == 1 && keep.roots[2].rows == 1);
	free(pr.gone_dir);
}
