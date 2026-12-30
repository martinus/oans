/*
 * The producer of the dedupe phase (dedupe_stream.c). The phase itself is
 * test_run_dedupe.c's, on the fake filesystem; stream_duplicates() hands the
 * phase the real system calls (dedupe_io_sys), so the suite cannot drive it
 * without a filesystem that dedupes, and these tests begin a phase of their own
 * and run one pass.
 *
 * Compiled as part of tu_dedupe_stream.c, which #includes the source and
 * dupes_list.c: the passes and the report's are static.
 */

#include "progress_int.h"

/* The file f<n>, alone with its digest, with one extent and, if `block`, one
 * block, whose digests these are. */
static int64_t dd_extent_file(struct dbhandle *db, const char *dir,
			      unsigned int n, unsigned int ext,
			      unsigned int block, unsigned int seq)
{
	g_autofree char *name = g_strdup_printf("f%u", n);
	struct extent_csum e = { .loff = 0, .len = 8192, .poff = 1048576 * n };
	struct block_csum b = { .loff = 0 };
	int64_t id = dd_dupe(db, dir, name, 100 + n, seq, 1);

	digest_of(e.digest, ext);
	digest_of(b.digest, block);
	if (dbfile_store_extent_hashes(db, id, 1, &e) ||
	    (block && dbfile_store_block_hashes(db, id, 1, &b)))
		abort();
	return id;
}

/*
 * A pass gets only what is above its own start: with its table broken, a load
 * it need not do is one that does not fail.
 */
MU_TEST(test_dedupe_driver_a_window_is_cut_to_what_a_pass_has_left) {
	static const char *const tables[] = { "files", "extents", "blocks" };
	static const struct pass_starts done = { 1, 1, 1, {0} };

	for (unsigned int i = 0; i < ARRAY_SIZE(tables); i++) {
		_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
		g_autofree char *sql = g_strdup_printf(
			"alter table %s rename to kept;"
			"create table %s (x integer)", tables[i], tables[i]);
		struct dedupe_driver dd = { .start = done, .write_db = db };
		struct dedupe_sink_hashfile hs;
		struct dedupe_sink_ops sink = dedupe_sink_hashfile(&hs, db);
		struct dedupe_phase phase = {0};
		const struct stream s = {
			.dd = &dd, .ph = &phase, .db = db, .max = 1,
			.files_per_pass = 1024,
		};
		char *out, *err;
		struct capture c;
		int ret;

		dd.sink = &hs;
		exec(db, sql);
		capture_start(&c);
		ret = report_whole_files(db, &done, 1, 1024) ||
		      report_window(db, 0, 1, &done);
		dedupe_phase_begin(&phase, dedupe_advance_seq, &dd,
				   &dedupe_io_sys, &sink, 1);
		stream_whole_files(&s);
		stream_extent_groups(&s, (struct dedupe_mark){ 0 }, 0, 1);
		dedupe_phase_end(&phase);
		capture_stop(&c, &out, &err);
		dedupe_sink_hashfile_end(&hs);
		mu_assert_int_eq(0, ret);
		mu_check(!dd.load_failed_any);
		g_free(out);
		g_free(err);
	}
}

/*
 * DUPEREMOVE_SCAN_STATS' dedupe line counts the write lock's takes between
 * the phase's begin and end only, times their holds in between and no longer,
 * and prints the sink's groups and commits. Off, it reads nothing.
 */
MU_TEST(test_dedupe_driver_scan_stats_count_the_phases_own_lock_takes) {
	struct dedupe_stats st = {0}, off = {0};
	struct dedupe_sink_hashfile hs = {
		.groups = 7, .commits = 3, .commit_ns = 2500000000ULL,
		.aged = 2,
	};
	struct dbfile_lock_holds h0, h1;
	struct capture c;
	char *out, *err;

	dbfile_lock();			/* before the phase: not its own */
	dbfile_unlock();
	dedupe_stats_begin(&st, true);
	for (int i = 0; i < 4; i++) {
		dbfile_lock();
		dbfile_unlock();
	}
	dedupe_stats_end(&st, &hs, true);
	dbfile_get_lock_holds(&h0);
	dbfile_lock();			/* after: no longer timed */
	dbfile_unlock();
	dbfile_get_lock_holds(&h1);

	dedupe_stats_begin(&off, false);
	dbfile_lock();
	dbfile_unlock();
	dedupe_stats_end(&off, &hs, false);

	capture_start(&c);
	dedupe_stats_print(&st);
	capture_stop(&c, &out, &err);

	mu_check(st.acquisitions == 4);
	mu_check(st.contended == 0 && st.wait_ns == 0);
	mu_check(st.holds.count == 4);
	mu_check(h1.count == h0.count);
	mu_check(off.acquisitions == 0 && off.holds.count == 0 &&
		 off.groups == 0);
	mu_assert_string_eq("", out);
	mu_check(g_str_has_prefix(err, "scan-stats: dedupe wall="));
	mu_check(strstr(err, "s groups=7 commits=3 (2.500s, 2 by age); "
			"write-lock acquisitions=4 contended=0 lock-wait=0.000s "
			"holds=4 held=") != NULL);
	g_free(out);
	g_free(err);
}

/*
 * A search worker that cannot open the hashfile leaves its file unsearched, so
 * the window counts as one whose load failed: the run exits 1 and the
 * watermark stays before it. Without -d the groups found are still printed, and
 * that the list is incomplete.
 */
MU_TEST(test_dedupe_driver_a_failed_search_is_a_failed_window) {
	char dir[PATH_MAX], *path, *out, *err, *rep_out, *rep_err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .do_block_hash = true };
	const struct pass_starts at = pass_starts(&new_config, &cfg);
	const struct search_params sp = {
		.nthreads = 1,
		.hashfile = "/nonexistent/h.db",
	};
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops sink;
	struct dedupe_phase phase = {0};
	bool searched;
	struct block_csum block = { .loff = 0 };
	struct extent_csum ext = { .loff = 0, .len = 8192 };
	int saved_q = quiet, reported;
	struct capture c;
	unsigned int stored;
	int64_t ids[2];

	digest_of(block.digest, 9);
	for (unsigned int i = 1; i <= 2; i++) {
		g_autofree char *name = g_strdup_printf("%s/f%u", dir, i);
		int64_t id = put_row(db, name, i, 0, 8192, 1);
		unsigned char d[DIGEST_LEN];

		ids[i - 1] = id;
		digest_of(d, i);
		if (dbfile_update_scanned_file(db, id, d, 0, 1) ||
		    dbfile_store_block_hashes(db, id, 1, &block))
			abort();
	}

	dd.write_db = db;
	dd.config.dedupe_seq = 1;	/* the whole-file pass is through */
	dbfile_sync_config(db, &dd.config);
	sink = dedupe_sink_hashfile(&hs, db);
	dd.sink = &hs;
	extents_search_init(&sp);
	capture_start(&c);
	dedupe_phase_begin(&phase, dedupe_advance_seq, &dd, &dedupe_io_sys,
			   &sink, 1);
	searched = stream_search_blocks(&(struct stream){
		.dd = &dd, .ph = &phase, .db = db }, 0, 1);
	dedupe_phase_end(&phase);
	capture_stop(&c, &out, &err);

	/* The report, now with an extent the two files share. */
	digest_of(ext.digest, 10);
	for (unsigned int i = 0; i < 2; i++) {
		ext.poff = 1048576 * i;
		if (dbfile_store_extent_hashes(db, ids[i], 1, &ext))
			abort();
	}
	free_all_filerecs();
	quiet = 0;
	capture_start(&c);
	reported = report_window(db, 0, 1, &at);
	capture_stop(&c, &rep_out, &rep_err);
	quiet = saved_q;
	extents_search_free();
	dedupe_sink_hashfile_end(&hs);
	free_all_filerecs();
	stored = dd_stored(db).extent_seq;
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	mu_check(searched && dd.load_failed_any);
	mu_assert_int_eq(0, (int)dd.load_failed_at);
	mu_assert_int_eq(0, (int)stored);
	mu_check(strstr(err, "Error searching the blocks of generations (0, 1]"));
	mu_assert_int_eq(-1, reported);
	mu_check(strstr(rep_err, "Couldn't open db file"));
	mu_check(strstr(rep_err, "(0, 1]; the list is incomplete"));
	mu_check(strstr(rep_out, "Showing 2 identical extents"));
	g_free(out);
	g_free(err);
	g_free(rep_out);
	g_free(rep_err);
}

/* The kernel's FIDEDUPERANGE on files with equal data, on a filesystem without
 * it too: a refused member would hold the watermark back. */
static int dd_ioctl(int fd, unsigned long request, void *arg)
{
	struct file_dedupe_range *r = arg;

	if (request != FIDEDUPERANGE)
		return ioctl(fd, request, arg);
	for (unsigned int i = 0; i < r->dest_count; i++) {
		r->info[i].status = FILE_DEDUPE_RANGE_SAME;
		r->info[i].bytes_deduped = r->src_length;
	}
	return 0;
}

/*
 * A phase on the in-memory hashfile, with a sink whose timer never commits and
 * a search pool that opens handles of its own: in memory an open behind another
 * connection's transaction fails at once (SQLITE_LOCKED), where a hashfile
 * waits out the busy timeout. Files 0 to 3 are for the caller's groups, 4 and 5
 * have a block in common for the search. All exist: a worker commits no group
 * whose members are gone.
 */
struct dd_partial {
	char			dir[PATH_MAX];
	struct dbhandle		*db;
	struct dedupe_driver	dd;
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops	sink;
	struct dedupe_io_ops	io;
	struct dedupe_phase	phase;
	struct stream		s;
	int64_t			id[6];
};

static void dd_partial_begin(struct dd_partial *p, char *search_hashfile)
{
	const struct search_params sp = {
		.nthreads = 2, .hashfile = search_hashfile,
	};

	*p = (struct dd_partial){0};
	scratch_make(p->dir, "partial");
	p->db = memdb();
	/* An extent of its own for each, which the search may move. */
	for (unsigned int i = 0; i < 6; i++)
		p->id[i] = dd_extent_file(p->db, p->dir, i, 30 + i,
					  i < 4 ? 0 : 9, 1);
	if (dedupe_driver_load_config(&p->dd, p->db))
		abort();
	/* The whole-file pass is through, and no window is ahead of it. */
	p->dd.config.dedupe_seq = 1;
	dbfile_sync_config(p->db, &p->dd.config);
	p->dd.write_db = p->db;
	p->sink = dedupe_sink_hashfile(&p->hs, p->db);
	p->hs.max_age_ns = UINT64_MAX;
	p->dd.sink = &p->hs;
	p->s = (struct stream){ .dd = &p->dd, .ph = &p->phase, .db = p->db };
	p->io = dedupe_io_sys;
	p->io.ioctl = dd_ioctl;
	extents_search_init(&sp);
	dedupe_phase_begin(&p->phase, dedupe_advance_seq, &p->dd, &p->io,
			   &p->sink, 1);
}

/* The phase's end; the windows' watermark it stored. */
static unsigned int dd_partial_end(struct dd_partial *p)
{
	unsigned int stored;

	dedupe_phase_end(&p->phase);
	dedupe_sink_hashfile_end(&p->hs);
	extents_search_free();
	free_all_filerecs();
	stored = dd_stored(p->db).extent_seq;
	dbfile_close_handle(p->db);
	scratch_remove(p->dir);
	return stored;
}

/*
 * The search threads open their handles with no transaction open: the drain
 * before the search waits for every group, and its reap commits their rows.
 * Two groups and one worker, held back per group: the search is asked for with
 * the first one's rows uncommitted and the second one still to come.
 */
MU_TEST(test_dedupe_driver_the_search_opens_its_handles_behind_no_transaction) {
	const struct dedupe_mark none = { .done = DEDUPE_DONE_WINDOWS };
	struct dd_partial p;
	struct dedupe_batch *batch;
	struct capture c;
	char *out, *err;
	uint64_t before = 0;
	bool open_before = false, searched, open_after;
	unsigned int stored;
	uint64_t extents;

	dd_partial_begin(&p, NULL);
	p.phase.queue.dedupe_delay_us = 100 * 1000;
	capture_start(&c);
	batch = dedupe_begin_batch(&p.phase, false);
	for (unsigned int i = 0; i < 4; i++) {
		g_autofree char *name = g_strdup_printf("%s/f%u", p.dir, i);
		struct filerec *f = filerec_new(name, p.id[i], 8192);
		unsigned char d[DIGEST_LEN];

		digest_of(d, 20 + i / 2);
		if (!f || insert_one_result(&batch->res, d, f, 0, 8192, 0))
			abort();
	}
	dedupe_push(&p.phase, batch);
	dedupe_seal_batch(&p.phase, batch, none);
	for (unsigned int i = 0; i < 5000 && !before; i++) {
		g_usleep(1000);
		dbfile_lock();
		before = p.hs.groups;
		open_before = dbfile_group_open(p.db);
		dbfile_unlock();
	}
	searched = stream_search_blocks(&p.s, 0, 1);
	dedupe_drain(&p.phase);
	open_after = dbfile_group_open(p.db);
	extents = rows(p.db, "extents");
	stored = dd_partial_end(&p);
	capture_stop(&c, &out, &err);

	mu_check(before == 1 && open_before);
	mu_check(searched && !p.dd.load_failed_any && !p.hs.failed);
	/* The two groups in one transaction, the search's in one of its own. */
	mu_check(p.hs.groups == 3 && p.hs.commits == 2 && !open_after);
	mu_assert_int_eq(1, (int)stored);
	/* None is a group of whole files, which loses such rows. */
	mu_assert_int_eq(6, (int)extents);
	mu_check(!strstr(err, "locked") && !strstr(err, "Couldn't open"));
	g_free(out);
	g_free(err);
}

/*
 * A COMMIT that failed can leave the transaction open (here for a deferred
 * foreign key, SQLITE_BUSY in a run). The blocks are not searched then: each
 * search thread would wait for the write lock with dbfile_lock() held, which
 * the timer's next try needs. The window counts as failed.
 */
MU_TEST(test_dedupe_driver_no_search_behind_a_transaction_left_open) {
	struct dd_partial p;
	struct capture c;
	char *out, *err;
	bool searched, was_open;
	unsigned int stored;

	dd_partial_begin(&p, "/nonexistent/h.db");
	exec(p.db, "create temp table dd_parent(id integer primary key);"
		   "create temp table dd_child(p integer references"
		   " dd_parent(id) deferrable initially deferred);"
		   "begin; insert into dd_child values (7)");
	capture_start(&c);
	dedupe_seal_batch(&p.phase, dedupe_begin_batch(&p.phase, false),
			  (struct dedupe_mark){ .done = DEDUPE_DONE_WINDOWS });
	was_open = dbfile_group_open(p.db);
	searched = stream_search_blocks(&p.s, 0, 1);
	exec(p.db, "delete from dd_child");
	stored = dd_partial_end(&p);
	capture_stop(&c, &out, &err);

	mu_check(was_open && p.hs.failed);
	mu_check(searched && p.dd.load_failed_any && p.dd.load_failed_at == 0);
	mu_check(strstr(err, "not searching the blocks of generations (0, 1]"));
	mu_check(!strstr(err, "Couldn't open db file"));
	mu_assert_int_eq(0, (int)stored);
	g_free(out);
	g_free(err);
}

/*
 * A phase whose marks are logged instead of stored, on the in-memory hashfile:
 * the test begins it, puts files in dir and hashfile, runs one of the passes
 * and looks at the rest once it ended.
 */
struct dd_run {
	char			dir[PATH_MAX];
	struct dbhandle		*db;
	struct dedupe_driver	dd;
	struct dedupe_sink_hashfile hs;
	struct dedupe_phase	phase;
	struct stream		s;
	char			*err;		/* what it printed */
	unsigned int		whole;		/* of hs.groups, whole files */
	unsigned int		waiting;	/* most batches behind a mark */
	unsigned int		n;		/* its marks, in order */
	struct dedupe_mark	mark[8];
};

static void dd_log_mark(void *ctx, const struct dedupe_mark *mark)
{
	struct dd_run *t = ctx;

	if (t->n == ARRAY_SIZE(t->mark))
		abort();
	t->mark[t->n++] = *mark;
	t->waiting = MAX(t->waiting, t->phase.queue.inflight_count);
}

/* The sink's commit_group(), and the run of the phase that counts its calls. */
static struct dd_run *dd_counting;
static void (*dd_commit)(void *arg, const struct dedupe_sink_group *g);

static void dd_count_group(void *arg, const struct dedupe_sink_group *g)
{
	dd_counting->whole += g->whole_file;	/* one worker */
	dd_commit(arg, g);
}

static void dd_run_begin(struct dd_run *t, struct pass_starts start,
			 unsigned int max)
{
	*t = (struct dd_run){ .dd.start = start };
	scratch_make(t->dir, "run");
	t->db = memdb();
	t->dd.write_db = t->db;
	t->dd.sink = &t->hs;
	t->s = (struct stream){
		.dd = &t->dd, .ph = &t->phase, .db = t->db, .max = max,
		.files_per_pass = 1, .stride = 2,
	};
}

/* Each group takes a while, so that the loads are ahead of the worker. */
static void dd_run_pass(struct dd_run *t, void (*pass)(const struct stream *))
{
	struct dedupe_sink_ops sink = dedupe_sink_hashfile(&t->hs, t->db);
	struct dedupe_io_ops io = dedupe_io_sys;
	struct capture c;
	char *out;

	io.ioctl = dd_ioctl;
	dd_counting = t;
	dd_commit = sink.commit_group;
	sink.commit_group = dd_count_group;
	capture_start(&c);
	dedupe_phase_begin(&t->phase, dd_log_mark, t, &io, &sink, 1);
	t->phase.queue.dedupe_delay_us = 10 * 1000;
	pass(&t->s);
	dedupe_phase_end(&t->phase);
	dedupe_sink_hashfile_end(&t->hs);
	capture_stop(&c, &out, &t->err);
	g_free(out);
}

static void dd_run_end(struct dd_run *t)
{
	sqlite3_set_authorizer(t->db->db, NULL, NULL);
	free_all_filerecs();
	dbfile_close_handle(t->db);
	scratch_remove(t->dir);
}

/*
 * A group has its members in any generation, so the whole-file pass is done
 * with all of them at its end only: its batches before the last name the groups
 * they are done with. A load that fails is no last one, and holds the windows
 * where the pass started, as no pass may be ahead of the whole files; so does a
 * pass that cannot begin.
 */
MU_TEST(test_dedupe_driver_the_last_batch_of_the_files_moves_the_mark) {
	const struct pass_starts start = { 4, 4, 4, {0} };
	struct dd_run t[3];

	for (int fails = 0; fails < 3; fails++) {
		dd_run_begin(&t[fails], start, 11);
		for (unsigned int i = 0; i < 8; i++) {
			g_autofree char *name = g_strdup_printf("f%u", i);

			dd_dupe(t[fails].db, t[fails].dir, name, i / 2, 5 + i % 7,
				1);
		}
		/* No chunk can begin its transaction in another. */
		if (fails == 1) {
			t[fails].db->inmem = false;
			exec(t[fails].db, "begin");
		}
		/* No target can be elected. */
		if (fails == 2)
			sqlite3_set_authorizer(t[fails].db->db, deny_function,
					       "coalesce");
		dd_run_pass(&t[fails], stream_whole_files);
		if (fails == 1 && dbfile_group_open(t[fails].db))
			exec(t[fails].db, "rollback");
		t[fails].db->inmem = true;
		dd_run_end(&t[fails]);
	}

	/* A group each, and one that finds no more. */
	mu_check(!t[0].dd.load_failed_any);
	mu_assert_int_eq(4, (int)t[0].hs.groups);
	mu_assert_int_eq(4, (int)t[0].whole);
	mu_assert_int_eq(5, (int)t[0].n);
	mu_check(t[0].waiting < DEDUPE_MAX_INFLIGHT);
	for (unsigned int i = 0; i < 5; i++) {
		mu_check(t[0].mark[i].done == (i < 4 ? DEDUPE_DONE_GROUPS :
						       DEDUPE_DONE_FILES));
		mu_check(t[0].mark[i].any_group);
		mu_assert_int_eq(11, (int)t[0].mark[i].seq_hi);
	}
	mu_check(!file_group_key_eq(&t[0].mark[0].group, &t[0].mark[1].group));

	for (int i = 1; i < 3; i++) {
		mu_check(t[i].dd.load_failed_any);
		mu_assert_int_eq(4, (int)t[i].dd.load_failed_at);
		mu_check(strstr(t[i].err, "Error loading whole-file duplicates"));
	}
	mu_assert_int_eq(1, (int)t[1].n);
	mu_check(t[1].mark[0].done == DEDUPE_DONE_GROUPS);
	mu_assert_int_eq(0, (int)t[2].n);
	for (int i = 0; i < 3; i++)
		g_free(t[i].err);
}

/* Deny the function only once: *once is false from then on. */
static int dd_deny_once(void *once, int action, const char *a, const char *name,
			const char *db, const char *trigger)
{
	int ret = *(bool *)once ?
		deny_function("coalesce", action, a, name, db, trigger) :
		SQLITE_OK;

	if (ret != SQLITE_OK)
		*(bool *)once = false;
	return ret;
}

/*
 * A run that finds a stopped pass has two: what is left of that one, and all
 * groups for the files scanned since. Its own loads count from where each
 * begins. A failed one is the last: the next would be done with its own
 * generations and say so for those before.
 */
MU_TEST(test_dedupe_driver_the_rest_of_a_stopped_pass_then_a_new_one) {
	struct pass_starts start = {
		.files = 4, .extents = 4, .blocks = 4,
		.unfinished = { .hi = 6, .last.size = 8192 },
	};
	struct dd_run t[2];
	int report[2];
	char *listed[2];

	digest_of(start.unfinished.last.digest, 1);
	for (int fails = 0; fails < 2; fails++) {
		char *err;
		struct capture c;
		int saved_q = quiet;
		bool once = fails;

		dd_run_begin(&t[fails], start, 7);
		/* Groups 0 to 3 of two files; group 1 is the last one done.
		 * Groups 0 and 3 have a third since. */
		for (unsigned int i = 0; i < 10; i++) {
			g_autofree char *name = g_strdup_printf("g%u", i);

			dd_dupe(t[fails].db, t[fails].dir, name,
				i < 8 ? i / 2 : (i - 8) * 3,
				i < 8 ? 5 + i % 2 : 7, 1);
		}
		sqlite3_set_authorizer(t[fails].db->db, dd_deny_once, &once);
		capture_start(&c);
		quiet = 0;
		report[fails] = report_whole_files(t[fails].db, &start, 7, 1);
		quiet = saved_q;
		capture_stop(&c, &listed[fails], &err);
		g_free(err);
		free_all_filerecs();
		once = fails;
		dd_run_pass(&t[fails], stream_whole_files);
		dd_run_end(&t[fails]);
		g_free(t[fails].err);
	}

	for (unsigned int i = 0; i < 10; i++) {
		g_autofree char *name = g_strdup_printf("/g%u\"", i);

		/* Of group 0 its target and the file that is new. */
		mu_check((strstr(listed[0], name) != NULL) ==
			 (i < 1 || i > 3));
		/* The second pass's groups are still printed. */
		mu_check((strstr(listed[1], name) != NULL) ==
			 (i == 0 || i == 6 || i > 7));
	}
	g_free(listed[0]);
	g_free(listed[1]);
	mu_assert_int_eq(0, report[0]);
	mu_assert_int_eq(-1, report[1]);
	/* Groups 2, 3 and the end; 0, 3 and the end. */
	mu_check(!t[0].dd.load_failed_any);
	mu_assert_int_eq(6, (int)t[0].n);
	for (unsigned int i = 0; i < 6; i++) {
		mu_check(t[0].mark[i].done == (i % 3 < 2 ? DEDUPE_DONE_GROUPS :
							   DEDUPE_DONE_FILES));
		mu_assert_int_eq(i < 3 ? 6 : 7, (int)t[0].mark[i].seq_hi);
	}
	mu_check(t[1].dd.load_failed_any);
	mu_assert_int_eq(4, (int)t[1].dd.load_failed_at);
	mu_assert_int_eq(0, (int)t[1].n);
}

/* Four pairs with an extent each, in the generations 3 and 4, 7, 9 and 11: none
 * in (4, 6], the second window of a run that starts at 2. */
static void dd_put_windows(struct dd_run *t)
{
	static const unsigned int seq[] = { 3, 4, 7, 7, 9, 9, 11, 11 };

	for (unsigned int i = 0; i < ARRAY_SIZE(seq); i++)
		dd_extent_file(t->db, t->dir, i, 1 + i / 2, 200 + i, seq[i]);
}

/*
 * The windows of a run whose extents are due from generation 2 on, its blocks
 * from 4: (2, 4], (6, 8], (8, 10] and (10, 11]. Each is done with its last
 * batch, which is the search's where that has work. With extents that cannot be
 * loaded they are passed over, and count as failed from where the first began.
 */
MU_TEST(test_dedupe_driver_each_window_is_done_with_its_last_batch) {
	static const unsigned int want[3][7] = {
		{ 4, 8, 10, 11 }, { 4, 6, 8, 8, 10, 10, 11 }, { 4, 8, 10, 11 },
	};
	static const unsigned int marks[3] = { 4, 7, 4 };
	enum { EXTENTS, PARTIAL, BROKEN };
	const struct search_params sp = { .nthreads = 1 };
	unsigned int batch[3];
	int saved_q = quiet;
	struct dd_run t[3];

	for (int i = 0; i < 3; i++) {
		dd_run_begin(&t[i], (struct pass_starts){
			.files = 11, .extents = 2,
			.blocks = i == PARTIAL ? 4 : PASS_LEFT_OUT }, 11);
		dd_put_windows(&t[i]);
		if (i == BROKEN)
			exec(t[i].db, "alter table extents rename to kept;"
				      "create table extents (x integer)");
		extents_search_init(&sp);
		quiet = 1;	/* no printer thread */
		pdedupe_begin(4, 1);
		dd_run_pass(&t[i], stream_windows);
		quiet = saved_q;
		batch[i] = pstate.dd.batch;
		extents_search_free();
		dd_run_end(&t[i]);
		g_free(t[i].err);
	}
	for (int i = 0; i < 3; i++) {
		mu_check(t[i].dd.load_failed_any == (i == BROKEN));
		mu_assert_int_eq(i == BROKEN ? 2 : 0,
				 (int)t[i].dd.load_failed_at);
		mu_assert_int_eq(i == BROKEN ? 0 : 4, (int)t[i].hs.groups);
		mu_assert_int_eq(0, (int)t[i].whole);
		mu_check(t[i].waiting < DEDUPE_MAX_INFLIGHT);
		mu_assert_int_eq(5, (int)batch[i]);
		mu_assert_int_eq((int)marks[i], (int)t[i].n);
		for (unsigned int k = 0; k < t[i].n; k++) {
			mu_check(t[i].mark[k].done == DEDUPE_DONE_WINDOWS);
			mu_assert_int_eq((int)want[i][k],
					 (int)t[i].mark[k].seq_hi);
		}
	}
}

/*
 * Ctrl+C: no batch is loaded after it, whichever pass it comes in, and nothing
 * is done that was not loaded. The workers skip what is queued, but a pass that
 * went on would still read all of the hashfile.
 */
MU_TEST(test_dedupe_driver_an_interrupt_ends_the_loads) {
	static const struct {
		void		(*pass)(const struct stream *);
		unsigned int	blocks;
		int		ask;		/* is told of it this time */
		unsigned int	marks;		/* batches loaded before */
	} at[] = {
		{ stream_whole_files, 4, 1, 0 },	/* before the pass */
		{ stream_whole_files, 4, 2, 0 },	/* and its batches */
		{ stream_whole_files, 4, 4, 2 },
		{ stream_windows, PASS_LEFT_OUT, 1, 0 },
		{ stream_windows, PASS_LEFT_OUT, 3, 2 },
		/* The third window's extents, not its search. */
		{ stream_windows, 4, 5, 4 },
	};
	const struct search_params sp = { .nthreads = 1 };
	int saved_q = quiet;
	struct dd_run t[ARRAY_SIZE(at)];

	for (unsigned int i = 0; i < ARRAY_SIZE(at); i++) {
		bool whole = at[i].pass == stream_whole_files;

		dd_run_begin(&t[i], (struct pass_starts){
			.files = whole ? 2 : 11, .extents = 2,
			.blocks = at[i].blocks }, 11);
		dd_put_windows(&t[i]);
		if (whole)
			for (int k = 0; k < 6; k++) {
				g_autofree char *name =
					g_strdup_printf("w%d", k);

				dd_dupe(t[i].db, t[i].dir, name, k / 2, 5, 1);
			}
		extents_search_init(&sp);
		quiet = 1;	/* no printer thread */
		pdedupe_begin(4, 1);
		dd_interrupt_in = at[i].ask;
		dd_run_pass(&t[i], at[i].pass);
		dd_interrupt_in = 0;
		quiet = saved_q;
		extents_search_free();
		dd_run_end(&t[i]);
		g_free(t[i].err);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(at); i++) {
		mu_assert_int_eq((int)at[i].marks, (int)t[i].n);
		mu_check(!t[i].dd.load_failed_any);
		for (unsigned int k = 0; k < t[i].n; k++)
			mu_check(t[i].mark[k].done != DEDUPE_DONE_FILES);
	}
}
