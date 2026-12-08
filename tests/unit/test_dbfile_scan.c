/*
 * The scan's batched writer (src/dbfile_scan.c): units, the batch under them,
 * and what a failure at each step does to the batch (#274). Compiled as part
 * of tu_dbfile.c, against the shared in-memory database.
 *
 * Each test opens a reader before its writer and reads through it only once
 * the writer is closed: the in-memory database lives as long as one handle
 * does, and while the batch is open its tables are locked to every other
 * connection (shared cache), so a read then fails rather than answering 0.
 * Closing the reader last leaves the file empty for the next test.
 */
/* Rows the units write: a name and an inode no other test uses. */
struct scanw_row {
	const char *name;
	uint64_t ino;
	int ret;		/* what the work returns after writing */
	bool ran;		/* out */
	struct scan_writer *w;	/* for scanw_fault_point() */
};

static int scanw_put_work(struct dbhandle *wdb, void *arg)
{
	struct scanw_row *r = arg;

	r->ran = true;
	put_row(wdb, r->name, r->ino, 0, 4096, 1);
	return r->ret;
}

static const struct scanw_ops scanw_put = { .work = scanw_put_work };
static const struct scanw_ops scanw_put_commit = { .work = scanw_put_work,
						   .commit = true };

static uint64_t scanw_has(struct dbhandle *db, const char *name)
{
	char sql[128];

	snprintf(sql, sizeof(sql),
		 "select count(*) from files where filename = '%s'", name);
	return dbfile_query_u64(db->db, sql);
}

static struct scan_writer *scanw_memdb(void)
{
	struct scan_writer *w = scanw_open(NULL);

	if (!w)
		abort();
	return w;
}

/*
 * Close the writer where the test reads, and leave nothing open when a check
 * returns early: a writer left with its batch open locks the shared database
 * against every later test, so one failure would read as many.
 */
static bool scanw_close_now(struct scan_writer **w)
{
	bool lost = scanw_close(*w);

	*w = NULL;
	return lost;
}

static void scanw_cleanup(struct scan_writer **w)
{
	if (*w)
		scanw_close(*w);
}

/*
 * The write lock is not recursive, so a unit opened inside another would hang
 * the scan for good. It aborts instead; in a child (in_child()), so the
 * abort is the child's, and its alarm turns a hang (the guard gone) into a
 * different signal.
 */
static int scanw_nested_work(struct dbhandle *wdb, void *arg)
{
	struct scanw_row inner = { .name = "/scanw/inner", .ino = 900002 };

	scanw_unit(arg, &scanw_put, &inner);
	return 0;
}

static void scanw_nest(void *unused [[maybe_unused]])
{
	static const struct scanw_ops outer = { .work = scanw_nested_work };
	/* Not scanw_memdb(): its abort() on a failed open would pass this
	 * test without reaching the guard. */
	struct scan_writer *w = scanw_open(NULL);

	if (w)
		scanw_unit(w, &outer, w);
}

MU_TEST(test_scanw_a_unit_inside_a_unit_aborts)
{
	mu_assert_int_eq(CHILD_ABORTED, in_child(scanw_nest, NULL, NULL));
}

/*
 * A failed unit rolls back only itself. The rows written before it in the
 * batch already have ids that are queued for hashing, so they must survive.
 */
MU_TEST(test_scanw_a_failed_unit_keeps_the_batch)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row a = { .name = "/scanw/a", .ino = 900010 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900011, .ret = -5 };
	struct scanw_row c = { .name = "/scanw/c", .ino = 900012 };

	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &a));
	mu_assert_int_eq(-5, scanw_unit(w, &scanw_put, &b));
	mu_check(b.ran);
	mu_check(!scanw_batch_lost(w));
	/* The batch is still open and usable after the failed unit. */
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &c));
	mu_check(!scanw_close_now(&w));

	mu_assert_int_eq(1, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/c"));
}

/*
 * SQLite rolled the whole transaction back by itself (SQLITE_FULL,
 * SQLITE_IOERR): the batch is gone, the writer says so, and it writes nothing
 * more.
 */
static int scanw_rollback_work(struct dbhandle *wdb, void *arg)
{
	put_row(wdb, "/scanw/lost", 900021, 0, 4096, 1);
	sqlite3_exec(wdb->db, "rollback", NULL, NULL, NULL);
	return SQLITE_FULL;
}

MU_TEST(test_scanw_autocommit_after_an_error_loses_the_batch)
{
	static const struct scanw_ops rollback = {
		.work = scanw_rollback_work };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row a = { .name = "/scanw/a", .ino = 900020 };
	struct scanw_row c = { .name = "/scanw/c", .ino = 900022 };

	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &a));
	mu_assert_int_eq(SQLITE_FULL, scanw_unit(w, &rollback, NULL));
	mu_check(scanw_batch_lost(w));
	/* Nothing more is written: its row would take an id that is gone. */
	mu_assert_int_eq(-1, scanw_unit(w, &scanw_put, &c));
	mu_check(!c.ran);
	mu_check(scanw_close_now(&w));

	mu_assert_int_eq(0, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/lost"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/c"));
}

/* The same through the seam: what DUPEREMOVE_WRITE_FAIL_* drives. */
static int scanw_fault_work(struct dbhandle *wdb, void *arg)
{
	struct scanw_row *r = arg;
	int ret;

	put_row(wdb, r->name, r->ino, 0, 4096, 1);
	ret = scanw_fault_point(r->w);
	r->ran = true;
	return ret;
}

MU_TEST(test_scanw_the_fault_point_fails_the_nth_write)
{
	static const struct scanw_ops faulty = { .work = scanw_fault_work };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row a = { .name = "/scanw/a", .ino = 900030, .w = w };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900031, .w = w };
	struct scanw_row c = { .name = "/scanw/c", .ino = 900032, .w = w };

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_WRITE,
						  .nth = 2 });
	mu_assert_int_eq(0, scanw_unit(w, &faulty, &a));
	mu_assert_int_eq(SQLITE_FULL, scanw_unit(w, &faulty, &b));
	mu_check(!scanw_batch_lost(w));

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_WRITE,
						  .nth = 1,
						  .loses_batch = true });
	mu_assert_int_eq(SQLITE_FULL, scanw_unit(w, &faulty, &c));
	mu_check(scanw_batch_lost(w));
	mu_check(scanw_close_now(&w));

	/* a was in the batch the third write lost. */
	mu_assert_int_eq(0, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/c"));
}

/*
 * A unit that asks to commit is durable when scanw_unit() returns: another
 * connection reads it. A failed COMMIT loses the batch.
 */
MU_TEST(test_scanw_a_commit_unit_commits_and_a_failed_commit_loses_the_batch)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row a = { .name = "/scanw/a", .ino = 900040 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900041 };
	struct scanw_row c = { .name = "/scanw/c", .ino = 900042 };

	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_commit, &a));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/a"));

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_COMMIT,
						  .nth = 1 });
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &b));
	mu_check(!scanw_batch_lost(w));
	mu_assert_int_eq(SQLITE_FULL, scanw_unit(w, &scanw_put_commit, &c));
	mu_check(scanw_batch_lost(w));
	mu_check(scanw_close_now(&w));

	mu_assert_int_eq(1, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/c"));
}

/*
 * A unit that could not open runs no work and costs nothing else: a failed
 * BEGIN leaves no batch behind, a failed SAVEPOINT keeps the open one.
 */
MU_TEST(test_scanw_a_unit_that_cannot_open_runs_nothing)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row a = { .name = "/scanw/a", .ino = 900050 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900051 };
	struct scanw_row c = { .name = "/scanw/c", .ino = 900052 };
	struct scanw_row d = { .name = "/scanw/d", .ino = 900053 };

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_BEGIN,
						  .nth = 1 });
	mu_assert_int_eq(SQLITE_FULL, scanw_unit(w, &scanw_put, &a));
	mu_check(!a.ran);
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &b));

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_SAVEPOINT,
						  .nth = 1 });
	mu_assert_int_eq(SQLITE_FULL, scanw_unit(w, &scanw_put, &c));
	mu_check(!c.ran);
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_commit, &d));
	mu_check(!scanw_batch_lost(w));
	mu_check(!scanw_close_now(&w));

	mu_assert_int_eq(1, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/d"));
}

/* A failed RELEASE means the unit's fate is unknown: the batch goes. */
MU_TEST(test_scanw_a_failed_release_loses_the_batch)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row a = { .name = "/scanw/a", .ino = 900060 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900061 };

	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &a));
	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_RELEASE,
						  .nth = 1 });
	mu_assert_int_eq(SQLITE_FULL, scanw_unit(w, &scanw_put, &b));
	mu_check(scanw_batch_lost(w));
	mu_check(scanw_close_now(&w));

	mu_assert_int_eq(0, scanw_has(db, "/scanw/a"));
}

/* ops->locked runs first and can decline: no unit, no work, its value back. */
static int scanw_decline(struct dbhandle *wdb, void *arg)
{
	return 7;
}

MU_TEST(test_scanw_locked_can_decline_the_unit)
{
	static const struct scanw_ops declined = { .locked = scanw_decline,
						   .work = scanw_put_work,
						   .commit = true };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row a = { .name = "/scanw/a", .ino = 900070 };

	mu_assert_int_eq(7, scanw_unit(w, &declined, &a));
	mu_check(!a.ran);
	mu_check(!scanw_close_now(&w));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/a"));
}

/*
 * scanw_units(): the consumer's batched file rows. One take of the write lock
 * for the lot, yet each row its own unit: the failed one rolls back alone, and
 * the rows around it stay (a whole-batch rollback reused ids, #274).
 */
MU_TEST(test_scanw_units_take_the_lock_once_and_keep_each_unit_alone)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row rows[3] = {
		{ .name = "/scanw/a", .ino = 900080 },
		{ .name = "/scanw/b", .ino = 900081, .ret = -5 },
		{ .name = "/scanw/c", .ino = 900082 },
	};
	struct dbfile_lock_stats before, after;

	dbfile_get_thread_lock_stats(&before);
	mu_assert_int_eq(-5, scanw_units(w, &scanw_put, rows, sizeof(rows[0]),
					 3));
	dbfile_get_thread_lock_stats(&after);
	mu_assert_int_eq(1, after.total - before.total);
	for (unsigned int i = 0; i < 3; i++)
		mu_check(rows[i].ran);
	mu_check(!scanw_batch_lost(w));
	mu_check(!scanw_close_now(&w));

	mu_assert_int_eq(1, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/c"));
}

/*
 * A row that loses the batch takes the rows before it along, and no row after
 * it is written: its id would come from a transaction that is gone.
 */
MU_TEST(test_scanw_units_write_nothing_once_the_batch_is_lost)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row rows[3] = {
		{ .name = "/scanw/a", .ino = 900090 },
		{ .name = "/scanw/b", .ino = 900091 },
		{ .name = "/scanw/c", .ino = 900092 },
	};

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_RELEASE,
						  .nth = 2 });
	mu_assert_int_eq(SQLITE_FULL, scanw_units(w, &scanw_put, rows,
						  sizeof(rows[0]), 3));
	mu_check(scanw_batch_lost(w));
	mu_check(rows[1].ran);
	mu_check(!rows[2].ran);
	mu_check(scanw_close_now(&w));

	mu_assert_int_eq(0, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/c"));
}

MU_TEST(test_scanw_timing_add_counts_sums_and_keeps_the_max)
{
	struct scanw_timing t = {0};

	scanw_timing_add(&t, 30);
	scanw_timing_add(&t, 50);
	scanw_timing_add(&t, 20);
	mu_assert_int_eq(3, t.count);
	mu_assert_int_eq(100, t.total_ns);
	mu_assert_int_eq(50, t.max_ns);
}

/* A writer on a hashfile of its own in a fresh scratch directory. */
static struct scan_writer *scanw_filedb(char *dir, char **path)
{
	struct scan_writer *w;

	scratch_make(dir, "scanw");
	*path = g_strdup_printf("%s/h.db", dir);
	w = scanw_open(*path);
	if (!w)
		abort();
	return w;
}

/*
 * DUPEREMOVE_SCAN_STATS times every COMMIT of the batch (a commit unit's, and
 * the close's) and every checkpoint the listing asks for.
 */
MU_TEST(test_scanw_stats_time_commits_and_checkpoints)
{
	char dir[PATH_MAX], *path;
	struct scan_writer *w = scanw_filedb(dir, &path);
	struct scanw_stats st = {0};
	struct scanw_row a = { .name = "/scanw/a", .ino = 900100 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900101 };

	scanw_set_stats(w, &st);
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_commit, &a));
	mu_assert_int_eq(1, st.commits.count);
	mu_check(st.commits.total_ns > 0);
	mu_assert_int_eq(st.commits.total_ns, st.commits.max_ns);

	scanw_checkpoint(w);		/* nothing open: no commit */
	mu_assert_int_eq(1, st.commits.count);
	mu_assert_int_eq(1, st.checkpoints.count);
	mu_check(st.ckpt_frames > 0);	/* the commit's frames */

	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &b));
	mu_assert_int_eq(1, st.commits.count);
	mu_check(!scanw_close(w));
	mu_assert_int_eq(2, st.commits.count);
	mu_check(st.cache_writes > 0);
	mu_assert_int_eq(0, st.slow_holds);
	g_free(path);
	scratch_remove(dir);
}

/*
 * Counting SQLite's own checkpoints replaces its WAL hook: the replacement
 * still checkpoints only once a commit leaves wal_autocheckpoint frames, as
 * the default does. One that checkpointed after every commit would change
 * what DUPEREMOVE_SCAN_STATS measures.
 */
MU_TEST(test_scanw_stats_autocheckpoint_only_past_the_threshold)
{
	char dir[PATH_MAX], *path;
	struct scan_writer *w = scanw_filedb(dir, &path);
	struct scanw_stats st = {0};
	struct scanw_row a = { .name = "/scanw/a", .ino = 900110 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900111 };

	scanw_set_stats(w, &st);	/* the default: 1000 frames */
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_commit, &a));
	mu_assert_int_eq(0, st.autocheckpoints.count);
	mu_check(!scanw_close(w));

	w = scanw_open(path);
	if (!w)
		abort();
	mu_assert_int_eq(0, dbfile_exec(w->db->db,
					"PRAGMA wal_autocheckpoint = 2"));
	st = (struct scanw_stats){0};
	scanw_set_stats(w, &st);
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_commit, &b));
	mu_assert_int_eq(1, st.commits.count);
	mu_assert_int_eq(1, st.autocheckpoints.count);
	mu_check(st.ckpt_frames >= 2);
	mu_check(st.autocheckpoints.total_ns <= st.commits.total_ns);
	mu_check(!scanw_close(w));
	g_free(path);
	scratch_remove(dir);
}

static GString *scanw_err;

static void scanw_sink(FILE *stream, const char *fmt, va_list args)
{
	if (stream == stderr)
		g_string_append_vprintf(scanw_err, fmt, args);
}

static int scanw_slow_work(struct dbhandle *wdb, void *arg)
{
	g_usleep(SCANW_SLOW_HOLD_NS / 1000 + 10000);
	return scanw_put_work(wdb, arg);
}

/*
 * A hold of the write lock over SCANW_SLOW_HOLD_NS prints a line naming the
 * units that held it and what the time went on; a quick one prints nothing.
 */
MU_TEST(test_scanw_stats_a_slow_hold_says_what_held_the_lock)
{
	static const struct scanw_ops slow = { .work = scanw_slow_work,
					       .name = "slowpoke" };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_stats st = {0};
	struct scanw_row a = { .name = "/scanw/a", .ino = 900120 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900121 };
	char *err;

	scanw_set_stats(w, &st);
	scanw_err = g_string_new(NULL);
	log_set_sink(scanw_sink);
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &a));
	mu_assert_int_eq(0, st.slow_holds);
	mu_assert_int_eq(0, scanw_unit(w, &slow, &b));
	log_set_sink(NULL);
	err = g_string_free(scanw_err, FALSE);
	mu_assert_int_eq(1, st.slow_holds);
	mu_check(strstr(err, "scan-stats: write lock held ") == err);
	mu_check(strstr(err, "ms by 1 slowpoke: commit 0.0ms"));
	mu_check(!strchr(err, '\n')[1]);	/* one line */
	g_free(err);
	mu_check(!scanw_close_now(&w));
}
