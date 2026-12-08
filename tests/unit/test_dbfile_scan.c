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
	unsigned int runs;	/* out: how often the work ran */
	struct scan_writer *w;	/* for scanw_fault_point() */
};

static int scanw_put_work(struct dbhandle *wdb, void *arg)
{
	struct scanw_row *r = arg;

	r->ran = true;
	r->runs++;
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
	static const struct scanw_ops faulty = { .work = scanw_fault_work };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row rows[3] = {
		{ .name = "/scanw/a", .ino = 900090, .w = w },
		{ .name = "/scanw/b", .ino = 900091, .w = w },
		{ .name = "/scanw/c", .ino = 900092, .w = w },
	};

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_WRITE,
						  .nth = 2,
						  .loses_batch = true });
	mu_assert_int_eq(SQLITE_FULL, scanw_units(w, &faulty, rows,
						  sizeof(rows[0]), 3));
	mu_check(scanw_batch_lost(w));
	mu_check(rows[1].ran);
	mu_check(!rows[2].ran);
	mu_check(scanw_close_now(&w));

	mu_assert_int_eq(0, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/c"));
}
/*
 * A batch of units that all keep their writes shares one SAVEPOINT: the
 * second SAVEPOINT the seam would fail never runs. (Each unit's own
 * SAVEPOINT, RELEASE and sub-journal were ~1 us per new file under the
 * write lock.) This also needs dbfile_init() to have kept the sub-journal in
 * memory, as the suite's main() does.
 */
MU_TEST(test_scanw_units_share_one_savepoint_while_none_fails)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row rows[3] = {
		{ .name = "/scanw/a", .ino = 900310 },
		{ .name = "/scanw/b", .ino = 900311 },
		{ .name = "/scanw/c", .ino = 900312 },
	};

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_SAVEPOINT,
						  .nth = 2 });
	mu_assert_int_eq(0, scanw_units(w, &scanw_put, rows, sizeof(rows[0]),
					3));
	for (unsigned int i = 0; i < 3; i++)
		mu_assert_int_eq(1, rows[i].runs);
	mu_check(!scanw_close_now(&w));

	mu_assert_int_eq(1, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/c"));
}

/*
 * A unit that fails in a shared SAVEPOINT takes the units before it along, so
 * every unit runs again alone: the failed one is dropped, the others written
 * once each. The fault seam counts from where the batch began, so the same
 * write fails again (DUPEREMOVE_WRITE_FAIL_AT names a file, not a try).
 */
MU_TEST(test_scanw_units_run_again_alone_after_a_failure)
{
	static const struct scanw_ops faulty = { .work = scanw_fault_work };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row rows[3] = {
		{ .name = "/scanw/a", .ino = 900320 },
		{ .name = "/scanw/b", .ino = 900321, .ret = -5 },
		{ .name = "/scanw/c", .ino = 900322 },
	};
	struct scanw_row faults[3] = {
		{ .name = "/scanw/fa", .ino = 900323, .w = w },
		{ .name = "/scanw/fb", .ino = 900324, .w = w },
		{ .name = "/scanw/fc", .ino = 900325, .w = w },
	};

	mu_assert_int_eq(-5, scanw_units(w, &scanw_put, rows, sizeof(rows[0]),
					 3));
	mu_assert_int_eq(2, rows[0].runs);
	mu_assert_int_eq(2, rows[1].runs);
	mu_assert_int_eq(1, rows[2].runs);

	scanw_set_fault(w, &(struct scanw_fault){ .step = SCANW_WRITE,
						  .nth = 2 });
	mu_assert_int_eq(SQLITE_FULL, scanw_units(w, &faulty, faults,
						  sizeof(faults[0]), 3));
	mu_check(!scanw_batch_lost(w));
	mu_check(!scanw_close_now(&w));

	mu_assert_int_eq(1, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/c"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/fa"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/fb"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/fc"));
}

/* ops->locked declines a unit of a shared SAVEPOINT: that unit only. */
static int scanw_decline_b(struct dbhandle *wdb, void *arg)
{
	struct scanw_row *r = arg;

	return strcmp(r->name, "/scanw/b") ? 0 : 7;
}

MU_TEST(test_scanw_units_skip_a_declined_unit_and_keep_the_rest)
{
	static const struct scanw_ops declining = {
		.locked = scanw_decline_b, .work = scanw_put_work };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_row rows[3] = {
		{ .name = "/scanw/a", .ino = 900330 },
		{ .name = "/scanw/b", .ino = 900331 },
		{ .name = "/scanw/c", .ino = 900332 },
	};

	mu_assert_int_eq(7, scanw_units(w, &declining, rows, sizeof(rows[0]),
					3));
	mu_assert_int_eq(1, rows[0].runs);
	mu_assert_int_eq(0, rows[1].runs);
	mu_assert_int_eq(1, rows[2].runs);
	mu_check(!scanw_close_now(&w));

	mu_assert_int_eq(1, scanw_has(db, "/scanw/a"));
	mu_assert_int_eq(0, scanw_has(db, "/scanw/b"));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/c"));
}

/*
 * The writer's cursors and registers come from its lookaside, not malloc():
 * SQLite's default lookaside is all taken by the prepared statements, so every
 * statement of every unit went to malloc() under the global memory mutex
 * (dbfile_open_scan_writer()). A batch of rows misses it not once.
 */
MU_TEST(test_scanw_units_run_in_the_writers_lookaside)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	static const char *const names[] = {
		"/scanw/la0", "/scanw/la1", "/scanw/la2", "/scanw/la3",
	};
	struct scanw_row rows[4];
	int cur = 0, full = -1;

	for (unsigned int i = 0; i < 4; i++)
		rows[i] = (struct scanw_row){ .name = names[i],
					      .ino = 900300 + i };
	mu_assert_int_eq(0, scanw_units(w, &scanw_put, rows, sizeof(rows[0]),
					4));
	sqlite3_db_status(w->db->db, SQLITE_DBSTATUS_LOOKASIDE_MISS_FULL, &cur,
			  &full, 0);
	mu_assert_int_eq(0, full);
	mu_check(!scanw_close_now(&w));
	mu_assert_int_eq(1, scanw_has(db, "/scanw/la3"));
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

static off_t scanw_file_size(const char *path)
{
	struct stat st;

	return stat(path, &st) ? -1 : st.st_size;
}

static int scanw_sql_work(struct dbhandle *wdb, void *arg)
{
	return sqlite3_exec(wdb->db, arg, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

static const struct scanw_ops scanw_sql = { .work = scanw_sql_work };
static const struct scanw_ops scanw_sql_commit = { .work = scanw_sql_work,
						   .commit = true };

/*
 * A unit whose sub-journal outgrows SUBJOURNAL_IN_MEMORY_BYTES (1 MiB) copies
 * it to a file in chunks of that size, which SQLite's unix VFS writes only up
 * to 128 KiB at a time: unsplit, the unit failed with SQLITE_FULL and lost the
 * batch (a resumed 256 MiB file at -b 4096). 400 pages written before the
 * unit and rewritten in it journal 1.6 MiB.
 */
MU_TEST(test_scanw_a_unit_whose_subjournal_spills_still_writes)
{
	char dir[PATH_MAX], *path;
	struct scan_writer *w = scanw_filedb(dir, &path);

	mu_check(dbfile_subjournal_in_memory());
	mu_assert_int_eq(0, scanw_unit(w, &scanw_sql_commit,
		"create table spill(x blob);"
		"with recursive n(i) as (select 1 union all select i + 1"
		" from n where i < 400)"
		" insert into spill select zeroblob(4000) from n"));
	mu_assert_int_eq(0, scanw_unit(w, &scanw_sql,
		"update spill set x = randomblob(4000)"));
	mu_check(!scanw_close(w));
	scratch_remove(dir);
	g_free(path);
}

/*
 * DUPEREMOVE_SCAN_STATS times every COMMIT of the batch (a commit unit's, and
 * the close's) and every checkpoint the listing asks for, each within the
 * call that ran it. A checkpoint reports the WAL it found, and a second one
 * with no write in between finds the same WAL: the frames SQLite says are
 * checkpointed include those an earlier call copied, so they are no sum.
 */
MU_TEST(test_scanw_stats_time_commits_and_checkpoints)
{
	char dir[PATH_MAX], *path;
	struct scan_writer *w = scanw_filedb(dir, &path);
	struct scanw_stats st = {0};
	struct scanw_row a = { .name = "/scanw/a", .ino = 900100 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900101 };
	int log = -1, ckpt = -1;
	uint64_t t0, t1;
	off_t size0;

	scanw_set_stats(w, &st);
	t0 = mono_ns();
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_commit, &a));
	t1 = mono_ns();
	mu_assert_int_eq(1, st.commits.count);
	mu_check(st.commits.total_ns > 0);
	mu_check(st.commits.total_ns <= t1 - t0);
	mu_assert_int_eq(st.commits.total_ns, st.commits.max_ns);
	mu_assert_int_eq(0, st.checkpoints.count);
	mu_assert_int_eq(0, st.wal_frames_max);

	size0 = scanw_file_size(path);
	t0 = mono_ns();
	scanw_checkpoint(w);		/* nothing open: no commit */
	t1 = mono_ns();
	mu_assert_int_eq(1, st.commits.count);
	mu_assert_int_eq(1, st.checkpoints.count);
	mu_check(st.checkpoints.total_ns > 0);
	mu_check(st.checkpoints.total_ns <= t1 - t0);
	/* It ran: the database file took the WAL's pages. */
	mu_check(scanw_file_size(path) > size0);

	mu_assert_int_eq(SQLITE_OK, sqlite3_wal_checkpoint_v2(w->db->db, "main",
		SQLITE_CHECKPOINT_PASSIVE, &log, &ckpt));
	mu_check(log > 0);
	mu_assert_int_eq(log, ckpt);
	mu_assert_int_eq(log, st.wal_frames_max);

	scanw_checkpoint(w);		/* no write in between */
	mu_assert_int_eq(2, st.checkpoints.count);
	mu_assert_int_eq(log, st.wal_frames_max);
	mu_check(st.checkpoints.max_ns <= st.checkpoints.total_ns);

	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &b));
	mu_assert_int_eq(1, st.commits.count);
	t0 = st.commits.total_ns;
	mu_check(!scanw_close(w));
	mu_assert_int_eq(2, st.commits.count);
	mu_check(st.commits.total_ns > t0);
	mu_check(st.cache_writes > 0);
	mu_assert_int_eq(0, st.slow_holds);
	g_free(path);
	scratch_remove(dir);
}

/* One `write lock held` line, parsed. */
struct scanw_held {
	double held, commit, autockpt, ckpt, units;	/* ms */
	unsigned int n;
	char what[64];
	int writes, spills;
};

static GString *scanw_err;

static void scanw_sink(FILE *stream, const char *fmt, va_list args)
{
	if (stream == stderr)
		g_string_append_vprintf(scanw_err, fmt, args);
}

static void scanw_capture(void)
{
	scanw_err = g_string_new(NULL);
	log_set_sink(scanw_sink);
}

/*
 * End the capture: the one line it holds, parsed into @l. False if there was
 * not exactly one well-formed line.
 */
static bool scanw_captured(struct scanw_held *l)
{
	char *err, *nl;
	bool ok;

	log_set_sink(NULL);
	err = g_string_free(scanw_err, FALSE);
	nl = strchr(err, '\n');
	ok = nl && !nl[1] &&
	     sscanf(err, "scan-stats: write lock held %lfms by %u %63[^:]:"
		    " commit %lfms (autocheckpoint %lfms), checkpoint %lfms,"
		    " units %lfms; cache pages written %d (spilled %d)",
		    &l->held, &l->n, l->what, &l->commit, &l->autockpt,
		    &l->ckpt, &l->units, &l->writes, &l->spills) == 9;
	if (!ok)
		printf("\nnot one hold line: \"%s\"\n", err);
	g_free(err);
	return ok;
}

/* The line's shares add up to the hold, each printed to a microsecond. */
static bool scanw_held_adds_up(const struct scanw_held *l, uint64_t wall_ns)
{
	return fabs(l->commit + l->ckpt + l->units - l->held) <= 0.0015 &&
	       l->held <= wall_ns / 1e6 + 0.0005 && l->autockpt <= l->commit;
}

static const struct scanw_ops scanw_put_row = { .work = scanw_put_work,
						.name = "row" };
static const struct scanw_ops scanw_put_row_commit = {
	.work = scanw_put_work, .commit = true, .name = "row" };

/*
 * With the threshold at 0 every hold prints its line: the units it ran, by
 * name and count, the commit's and the checkpoint's shares with the units'
 * work as the rest, and the cache pages the connection wrote and spilled
 * during the hold, as SQLite counts them.
 */
MU_TEST(test_scanw_stats_each_hold_line_says_what_its_time_went_on)
{
	char dir[PATH_MAX], *path;
	struct scan_writer *w = scanw_filedb(dir, &path);
	struct scanw_stats st = {0};
	struct scanw_row rows[3] = {
		{ .name = "/scanw/a", .ino = 900130 },
		{ .name = "/scanw/b", .ino = 900131 },
		{ .name = "/scanw/c", .ino = 900132 },
	};
	static struct scanw_row many[200];
	static char names[200][1024];
	struct scanw_held l;
	int writes0, spills0;
	uint64_t t0, t1;

	scanw_set_stats(w, &st);
	w->slow_hold_ns = 0;

	/* Three units, no commit: all of it the units'. */
	scanw_capture();
	t0 = mono_ns();
	mu_assert_int_eq(0, scanw_units(w, &scanw_put_row, rows,
					sizeof(rows[0]), 3));
	t1 = mono_ns();
	mu_check(scanw_captured(&l));
	mu_assert_int_eq(3, l.n);
	mu_check(!strcmp(l.what, "row"));
	mu_check(l.held > 0);
	mu_check(l.commit == 0 && l.ckpt == 0 && l.autockpt == 0);
	mu_check(scanw_held_adds_up(&l, t1 - t0));
	mu_assert_int_eq(1, st.slow_holds);

	/*
	 * A cache of a few pages spills mid-transaction: rows written past
	 * it go out to the WAL before any commit. Long names, so 100 rows
	 * fill far more pages than SQLite keeps at least (10). Twice, so
	 * the second hold starts from spills already counted.
	 */
	mu_assert_int_eq(0, dbfile_exec(w->db->db, "PRAGMA cache_size = 2"));
	for (unsigned int i = 0; i < ARRAY_SIZE(many); i++) {
		snprintf(names[i], sizeof(names[i]), "/scanw/many/%u/%0900u",
			 i, i);
		many[i] = (struct scanw_row){ .name = names[i],
					      .ino = 900200 + i };
	}
	for (unsigned int half = 0; half < 2; half++) {
		writes0 = cache_status(w, SQLITE_DBSTATUS_CACHE_WRITE);
		spills0 = cache_status(w, SQLITE_DBSTATUS_CACHE_SPILL);
		scanw_capture();
		t0 = mono_ns();
		mu_assert_int_eq(0, scanw_units(w, &scanw_put_row,
						many + half * 100,
						sizeof(many[0]), 100));
		t1 = mono_ns();
		mu_check(scanw_captured(&l));
		mu_assert_int_eq(100, l.n);
		mu_check(l.spills > 0);
		mu_assert_int_eq(cache_status(w, SQLITE_DBSTATUS_CACHE_SPILL) -
				 spills0, l.spills);
		mu_assert_int_eq(cache_status(w, SQLITE_DBSTATUS_CACHE_WRITE) -
				 writes0, l.writes);
		mu_check(scanw_held_adds_up(&l, t1 - t0));
	}

	/* A commit: its share, and the pages it wrote. */
	writes0 = cache_status(w, SQLITE_DBSTATUS_CACHE_WRITE);
	scanw_capture();
	t0 = mono_ns();
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_row_commit,
				       &(struct scanw_row){ .name = "/scanw/d",
							    .ino = 900133 }));
	t1 = mono_ns();
	mu_check(scanw_captured(&l));
	mu_assert_int_eq(1, l.n);
	mu_check(l.commit > 0 && l.ckpt == 0 && l.autockpt == 0);
	mu_check(l.writes > 0);
	mu_assert_int_eq(cache_status(w, SQLITE_DBSTATUS_CACHE_WRITE) - writes0,
			 l.writes);
	mu_check(scanw_held_adds_up(&l, t1 - t0));

	/* The listing's checkpoint: its share, with the WAL to copy. */
	scanw_capture();
	t0 = mono_ns();
	scanw_checkpoint(w);
	t1 = mono_ns();
	mu_check(scanw_captured(&l));
	mu_assert_int_eq(1, l.n);
	mu_check(!strcmp(l.what, "wal-checkpoint"));
	mu_check(l.ckpt > 0 && l.commit == 0);
	mu_check(scanw_held_adds_up(&l, t1 - t0));

	/* The close's commit, of a batch with a row in it. */
	scanw_capture();
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_row,
				       &(struct scanw_row){ .name = "/scanw/e",
							    .ino = 900134 }));
	mu_check(scanw_captured(&l));
	mu_check(l.commit == 0);
	scanw_capture();
	t0 = mono_ns();
	mu_check(!scanw_close(w));
	t1 = mono_ns();
	mu_check(scanw_captured(&l));
	mu_check(!strcmp(l.what, "final commit"));
	mu_assert_int_eq(1, l.n);
	mu_check(l.commit > 0);
	mu_check(scanw_held_adds_up(&l, t1 - t0));
	mu_assert_int_eq(7, st.slow_holds);
	g_free(path);
	scratch_remove(dir);
}

/*
 * Counting SQLite's own checkpoints replaces its WAL hook: the replacement
 * still checkpoints only once a commit leaves wal_autocheckpoint frames, as
 * the default does. One that checkpointed after every commit would change
 * what DUPEREMOVE_SCAN_STATS measures. Its time is inside the commit's.
 */
MU_TEST(test_scanw_stats_autocheckpoint_is_timed_inside_the_commit)
{
	char dir[PATH_MAX], *path;
	struct scan_writer *w = scanw_filedb(dir, &path);
	struct scanw_stats st = {0};
	struct scanw_row a = { .name = "/scanw/a", .ino = 900110 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900111 };
	struct scanw_held l;
	int log = -1, ckpt = -1;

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
	w->slow_hold_ns = 0;
	scanw_capture();
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put_row_commit, &b));
	mu_check(scanw_captured(&l));
	mu_assert_int_eq(1, st.commits.count);
	mu_assert_int_eq(1, st.autocheckpoints.count);
	mu_check(st.autocheckpoints.total_ns > 0);
	mu_check(st.autocheckpoints.total_ns <= st.commits.total_ns);
	mu_check(l.autockpt > 0 && l.autockpt <= l.commit);

	/* The WAL the hook was handed, which it copied whole. */
	mu_assert_int_eq(SQLITE_OK, sqlite3_wal_checkpoint_v2(w->db->db, "main",
		SQLITE_CHECKPOINT_PASSIVE, &log, &ckpt));
	mu_check(log >= 2);
	mu_assert_int_eq(log, st.wal_frames_max);
	scanw_capture();
	mu_check(!scanw_close(w));
	mu_check(scanw_captured(&l));
	g_free(path);
	scratch_remove(dir);
}

/*
 * The replacement hook checkpoints from wal_autocheckpoint frames on, as the
 * default does, not past them. It goes in only where SQLite would run its
 * own: wal_autocheckpoint 0 turns those off, and 1 checkpoints after every
 * commit.
 */
MU_TEST(test_scanw_stats_autocheckpoint_from_the_threshold_on)
{
	char dir[PATH_MAX], *path;
	struct scan_writer *w = scanw_filedb(dir, &path);
	struct scanw_stats st = {0};
	struct scanw_row a = { .name = "/scanw/a", .ino = 900140 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900141 };

	scanw_set_stats(w, &st);
	mu_assert_int_eq(1000, w->autockpt_pages);
	mu_assert_int_eq(SQLITE_OK, wal_hook(w, w->db->db, "main", 999));
	mu_assert_int_eq(0, st.autocheckpoints.count);
	mu_assert_int_eq(SQLITE_OK, wal_hook(w, w->db->db, "main", 1000));
	mu_assert_int_eq(1, st.autocheckpoints.count);
	mu_assert_int_eq(1000, st.wal_frames_max);
	mu_check(!scanw_close(w));

	for (int pages = 0; pages <= 1; pages++) {
		char sql[64];

		w = scanw_open(path);
		if (!w)
			abort();
		snprintf(sql, sizeof(sql), "PRAGMA wal_autocheckpoint = %d",
			 pages);
		mu_assert_int_eq(0, dbfile_exec(w->db->db, sql));
		st = (struct scanw_stats){0};
		scanw_set_stats(w, &st);
		mu_assert_int_eq(0, scanw_unit(w, &scanw_put_commit,
					       pages ? &b : &a));
		mu_assert_int_eq(1, st.commits.count);
		mu_assert_int_eq(pages, st.autocheckpoints.count);
		mu_check(!scanw_close(w));
	}
	g_free(path);
	scratch_remove(dir);
}

static int scanw_slow_work(struct dbhandle *wdb, void *arg)
{
	g_usleep(SCANW_SLOW_HOLD_NS / 1000 + 10000);
	return scanw_put_work(wdb, arg);
}

/*
 * At the real threshold a quick hold prints nothing, and one over
 * SCANW_SLOW_HOLD_NS prints its line, with the commit's share.
 */
MU_TEST(test_scanw_stats_a_slow_hold_says_what_held_the_lock)
{
	static const struct scanw_ops slow = { .work = scanw_slow_work,
					       .commit = true,
					       .name = "slowpoke" };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(scanw_cleanup) struct scan_writer *w = scanw_memdb();
	struct scanw_stats st = {0};
	struct scanw_row a = { .name = "/scanw/a", .ino = 900120 };
	struct scanw_row b = { .name = "/scanw/b", .ino = 900121 };
	struct scanw_held l;
	char *err;

	scanw_set_stats(w, &st);
	scanw_err = g_string_new(NULL);
	log_set_sink(scanw_sink);
	mu_assert_int_eq(0, scanw_unit(w, &scanw_put, &a));
	log_set_sink(NULL);
	err = g_string_free(scanw_err, FALSE);
	mu_assert_int_eq(0, st.slow_holds);
	mu_check(!*err);
	g_free(err);

	scanw_capture();
	mu_assert_int_eq(0, scanw_unit(w, &slow, &b));
	mu_check(scanw_captured(&l));
	mu_assert_int_eq(1, st.slow_holds);
	mu_assert_int_eq(1, l.n);
	mu_check(!strcmp(l.what, "slowpoke"));
	mu_check(l.held >= SCANW_SLOW_HOLD_NS / 1e6);
	mu_check(l.commit > 0);
	mu_check(l.units >= SCANW_SLOW_HOLD_NS / 1e6);
	mu_check(!scanw_close_now(&w));
}
