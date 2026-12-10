/*
 * The walkers' hashfile lookups and the gate on their read snapshots
 * (src/scan_lookup.c), on a hashfile on disk: the in-memory one has no WAL,
 * and no walker looks anything up in it.
 *
 * Compiled as part of tu_scan.c, which #includes scan_lookup.c.
 */

/* A hashfile with rows, and the scan's lookup state on it. */
struct sl_fixture {
	char dir[PATH_MAX];
	char path[PATH_MAX + 16];
	struct dbhandle *db;		/* writes the rows */
	struct scan_lookups l;
};

static void sl_init(struct sl_fixture *f)
{
	scratch_make(f->dir, "lookup");
	snprintf(f->path, sizeof(f->path), "%s/hashfile", f->dir);
	f->db = dbfile_open_handle(f->path);
	if (!f->db)
		abort();
	scan_lookups_init(&f->l, false);
	f->l.hashfile = dbfile_path(f->db);
	f->l.wait_us = 2000;	/* a late walker costs the suite 2 ms */
}

static void sl_free(struct sl_fixture *f)
{
	scan_lookups_free(&f->l);
	dbfile_close_handle(f->db);
	scratch_remove(f->dir);
}

/* Describe the file of inode `ino` at `path`. */
static bool sl_describe(struct sl_fixture *f, struct walk_lookup *wl,
			const char *path, uint64_t ino, struct walk_note *n)
{
	struct statx st = { .stx_mode = S_IFREG | 0644, .stx_ino = ino };

	memset(n, 0xa5, sizeof(*n));
	return scan_lookup_describe(&f->l, wl, path, &st, n);
}

/*
 * A walker reads a file's row on its own connection and hands over what the
 * consumer decides on: the row's id, mtime, size, flags, whether it has a
 * digest, and whether the stored path names a file that is gone (renamed).
 * A file without a row is described too, with id 0. An in-memory hashfile
 * has no path another connection could open, so the walkers get none and
 * describe nothing: the consumer looks those files up itself.
 */
MU_TEST(test_a_walker_reads_the_row_on_its_own_connection) {
	struct sl_fixture f;
	struct scan_lookups mem;
	struct walk_lookup *wl, *mem_wl;
	struct walk_note n, absent, moved, none;
	char gone[PATH_MAX + 32];
	int64_t id, unhashed;
	bool ok_n, ok_absent, ok_moved, ok_none;
	struct dbhandle *in_memory = memdb();

	sl_init(&f);
	snprintf(gone, sizeof(gone), "%s/gone", f.dir);
	id = put_file(f.db, "/sl/a", 920001, 0);
	unhashed = put_unscanned_file(f.db, gone, 920002, 0);
	wl = scan_lookup_begin(&f.l, false);
	ok_n = sl_describe(&f, wl, "/sl/a", 920001, &n);
	ok_absent = sl_describe(&f, wl, "/sl/b", 920099, &absent);
	ok_moved = sl_describe(&f, wl, "/sl/new", 920002, &moved);
	scan_lookup_end(&f.l, wl);

	scan_lookups_init(&mem, false);
	mem.hashfile = dbfile_path(in_memory);
	mem_wl = scan_lookup_begin(&mem, false);
	ok_none = sl_describe(&f, mem_wl, "/sl/a", 920001, &none);
	scan_lookup_end(&mem, mem_wl);
	scan_lookups_free(&mem);
	dbfile_close_handle(in_memory);
	sl_free(&f);

	mu_check(ok_n && ok_absent && ok_moved);
	mu_check(n.id == id && n.subvol == 0);
	mu_check(n.size == 4096 && n.mtime == 1000);
	mu_check(n.digest_valid && !n.renamed);
	mu_check(n.flags == 0);
	mu_check(absent.id == 0 && !absent.digest_valid && !absent.renamed);
	mu_check(moved.id == unhashed && !moved.digest_valid && moved.renamed);
	mu_check(f.l.hashfile && mem.hashfile == NULL);
	mu_check(!ok_none);
	mu_check(atomic_load(&f.l.stats.lookups) == 3);
	mu_check(atomic_load(&f.l.stats.rows) == 2);
}

/*
 * A walker keeps one snapshot across its lookups, and lets it go when it
 * waits for work: then no snapshot is held, and the consumer's close needs no
 * wait. One still held when the wait runs out makes the close late.
 */
MU_TEST(test_a_walker_lets_its_snapshot_go_when_it_idles) {
	struct sl_fixture f;
	struct walk_lookup *wl;
	struct walk_note n;
	bool held_after_two, held_after_idle, late, on_time;
	uint64_t snaps;

	sl_init(&f);
	put_file(f.db, "/sl/i", 920101, 0);
	wl = scan_lookup_begin(&f.l, false);
	sl_describe(&f, wl, "/sl/i", 920101, &n);
	sl_describe(&f, wl, "/sl/i", 920101, &n);
	held_after_two = scan_lookups_held(&f.l);
	snaps = wl->snapshots;
	late = !scan_lookups_close(&f.l);
	scan_lookups_open(&f.l);
	scan_lookup_idle(&f.l, wl);
	held_after_idle = scan_lookups_held(&f.l);
	on_time = scan_lookups_close(&f.l);
	scan_lookups_open(&f.l);
	scan_lookup_end(&f.l, wl);
	sl_free(&f);

	mu_check(held_after_two);
	mu_assert_int_eq(1, snaps);
	mu_check(late);
	mu_check(!held_after_idle);
	mu_check(on_time);
	mu_assert_int_eq(2, f.l.stats.closes);
	mu_assert_int_eq(1, f.l.stats.closes_late);
}

/*
 * A walker lets its snapshot go between its entries, without a lookup, when
 * the gate is closed or the snapshot is COMMIT_INTERVAL_SEC old: one listing a
 * cold run of subdirectories or of files it does not take would otherwise
 * hold it until its next file (#261). An open gate and a young snapshot keep
 * it.
 */
MU_TEST(test_a_walker_lets_its_snapshot_go_between_entries) {
	struct sl_fixture f;
	struct walk_lookup *wl;
	struct walk_note n;
	bool kept_young, gone_closed, gone_old;

	sl_init(&f);
	put_file(f.db, "/sl/d", 920151, 0);
	wl = scan_lookup_begin(&f.l, false);
	sl_describe(&f, wl, "/sl/d", 920151, &n);
	scan_lookup_tick(&f.l, wl);
	kept_young = scan_lookups_held(&f.l);
	scan_lookups_close(&f.l);
	scan_lookup_tick(&f.l, wl);
	gone_closed = !scan_lookups_held(&f.l);
	scan_lookups_open(&f.l);
	sl_describe(&f, wl, "/sl/d", 920151, &n);
	wl->snap_start -= COMMIT_INTERVAL_SEC;
	scan_lookup_tick(&f.l, wl);
	gone_old = !scan_lookups_held(&f.l);
	scan_lookup_tick(&f.l, NULL);	/* a walker without lookups */
	scan_lookup_end(&f.l, wl);
	sl_free(&f);

	mu_check(kept_young);
	mu_check(gone_closed);
	mu_check(gone_old);
}

/*
 * Behind a closed gate a walker takes no snapshot (one taken there would pin
 * the commit the consumer is about to checkpoint) but still describes the
 * file; once the gate opens it takes one again, and lets it go when it
 * ends.
 */
MU_TEST(test_a_closed_gate_takes_no_snapshot) {
	struct sl_fixture f;
	struct walk_lookup *wl;
	struct walk_note n;
	bool ok, held_closed, held_open, held_ended;

	sl_init(&f);
	put_file(f.db, "/sl/c", 920201, 0);
	wl = scan_lookup_begin(&f.l, false);
	scan_lookups_close(&f.l);
	ok = sl_describe(&f, wl, "/sl/c", 920201, &n);
	held_closed = scan_lookups_held(&f.l);
	scan_lookups_open(&f.l);
	sl_describe(&f, wl, "/sl/c", 920201, &n);
	held_open = scan_lookups_held(&f.l);
	scan_lookup_end(&f.l, wl);
	held_ended = scan_lookups_held(&f.l);
	sl_free(&f);

	mu_check(ok && n.id != 0);
	mu_check(!held_closed);
	mu_check(held_open);
	mu_check(!held_ended);
	mu_check(atomic_load(&f.l.stats.snapshots) == 1);
}

/*
 * A snapshot COMMIT_INTERVAL_SEC old is renewed at the next lookup, should
 * the consumer be held up elsewhere: the row committed meanwhile is then
 * seen.
 */
MU_TEST(test_an_old_snapshot_is_renewed) {
	struct sl_fixture f;
	struct walk_lookup *wl;
	struct walk_note before, stale, after;

	sl_init(&f);
	wl = scan_lookup_begin(&f.l, false);
	sl_describe(&f, wl, "/sl/o", 920301, &before);
	put_file(f.db, "/sl/o", 920301, 0);
	sl_describe(&f, wl, "/sl/o", 920301, &stale);
	wl->snap_start -= COMMIT_INTERVAL_SEC;
	sl_describe(&f, wl, "/sl/o", 920301, &after);
	scan_lookup_end(&f.l, wl);
	sl_free(&f);

	mu_check(before.id == 0);
	mu_check(stale.id == 0);	/* the snapshot predates the row */
	mu_check(after.id != 0);
}

/* A walker on its own thread, describing until told to stop. */
struct sl_walker {
	struct sl_fixture *f;
	_Atomic bool stop;
	_Atomic unsigned int rounds;
};

static gpointer sl_walker_run(gpointer arg)
{
	struct sl_walker *w = arg;
	struct walk_lookup *wl = scan_lookup_begin(&w->f->l, false);
	struct walk_note n;

	while (!atomic_load(&w->stop)) {
		sl_describe(w->f, wl, "/sl/w", 920401, &n);
		atomic_fetch_add(&w->rounds, 1);
		sched_yield();
	}
	scan_lookup_end(&w->f->l, wl);
	return NULL;
}

/*
 * The point of the gate (#261): a walker's snapshot taken before a commit
 * keeps a checkpoint from copying that commit's frames, and the WAL restarts
 * only after a checkpoint copied all of it. Closing the gate makes the
 * walker let go at its next lookup, so the checkpoint after the close copies
 * every frame, while the walker keeps looking up. The walker that lets go
 * wakes the consumer: the close does not wait out its 2 s.
 */
MU_TEST(test_a_closed_gate_lets_a_checkpoint_copy_the_whole_wal) {
	struct sl_fixture f;
	struct sl_walker w = { .f = &f };
	GThread *t;
	int log = -1, copied = -2, rc;
	gint64 t0, waited;
	bool all;
	unsigned int r;

	sl_init(&f);
	f.l.wait_us = 2 * G_USEC_PER_SEC;
	put_file(f.db, "/sl/w", 920401, 0);
	dbfile_checkpoint(f.db->db);
	t = g_thread_new("sl-walker", sl_walker_run, &w);
	while (!scan_lookups_held(&f.l))
		sched_yield();
	put_file(f.db, "/sl/w2", 920402, 0);	/* after the snapshot */

	t0 = g_get_monotonic_time();
	all = scan_lookups_close(&f.l);
	waited = g_get_monotonic_time() - t0;
	rc = sqlite3_wal_checkpoint_v2(f.db->db, "main",
				       SQLITE_CHECKPOINT_PASSIVE, &log, &copied);
	scan_lookups_open(&f.l);
	r = atomic_load(&w.rounds);
	while (atomic_load(&w.rounds) < r + 2)	/* still at work after */
		sched_yield();
	atomic_store(&w.stop, true);
	g_thread_join(t);
	sl_free(&f);

	mu_check(all);
	mu_check(waited < G_USEC_PER_SEC);
	mu_assert_int_eq(SQLITE_OK, rc);
	mu_check(log > 0);
	mu_assert_int_eq(log, copied);
}
