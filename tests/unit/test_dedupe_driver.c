/*
 * The run's phases (dedupe_driver.c): the dedupe watermark and the report
 * path. The streaming dedupe phase itself is test_run_dedupe.c's, on the fake
 * filesystem; stream_duplicates() hands the phase the real system calls
 * (dedupe_io_sys), so the suite cannot drive it without a filesystem that
 * dedupes, and scan_files() starts the walk, which test_scan_walk.c covers.
 *
 * Compiled as part of tu_dedupe_driver.c, which #includes the source: the
 * watermark's callback and load_failed() are static.
 */

#include "progress_int.h"

static const struct dbfile_config new_config = {0};

/* A hashfile in a fresh scratch directory, its config read as main() does. */
static struct dbhandle *dd_hashfile(struct dedupe_driver *dd, char *dir,
				    char **path)
{
	struct dbhandle *db;

	scratch_make(dir, "driver");
	*path = g_strdup_printf("%s/h.db", dir);
	db = dbfile_open_handle(*path);
	if (!db || dedupe_driver_load_config(dd, db))
		abort();
	return db;
}

static struct dbfile_config dd_stored(struct dbhandle *db)
{
	struct dbfile_config cfg;

	if (dbfile_get_config(db, &cfg))
		abort();
	return cfg;
}

/* A file of 8 KiB, all with the same bytes, and its row. A worker commits no
 * group whose members are gone. */
static int64_t dd_dupe(struct dbhandle *db, const char *dir, const char *name,
		       unsigned int dig, unsigned int seq,
		       unsigned int nr_extents)
{
	char f[PATH_MAX];
	struct stat st;

	scratch_file(dir, name, 8192, 1, f);
	if (stat(f, &st))
		abort();
	return put_dupe(db, f, st.st_ino, dig, 8192, seq, 0, nr_extents);
}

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

/* A batch of the whole-file pass, or of a window, is done up to seq_hi. */
static void dd_mark(struct dedupe_driver *dd, enum dedupe_done done,
		    unsigned int seq_hi)
{
	const struct dedupe_mark mark = { .done = done, .seq_hi = seq_hi };

	dedupe_advance_seq(dd, &mark);
}

/* Both passes are, in the order of a run. */
static void dd_done(struct dedupe_driver *dd, unsigned int seq_hi)
{
	dd_mark(dd, DEDUPE_DONE_FILES, seq_hi);
	dd_mark(dd, DEDUPE_DONE_WINDOWS, seq_hi);
}

/*
 * The watermark moves forward with each reaped batch and is stored, but never
 * past the lower bound of a window whose load failed (#288): those groups
 * were not all loaded, and a watermark past them leaves them unloaded until
 * their files change. On a first scan that bound is generation 0, which is
 * why the failure is a flag plus a value: a bound of 0 must still hold.
 *
 * The whole-file pass is over by then, and its watermark moves by its own
 * marks: one of its last batches can be reaped after a window failed.
 */
MU_TEST(test_dedupe_driver_the_watermark_stops_at_a_failed_window) {
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	unsigned int seq[5], stored[5], files;
	unsigned int saved_bs = blocksize, stored_bs;
	struct dedupe_sink_hashfile hs;
	struct dbfile_config cfg;

	dd.write_db = db;
	dedupe_sink_hashfile(&hs, db);
	dd.sink = &hs;
	dd.config.dedupe_seq = 0;		/* a first scan */
	blocksize = 8192;

	dd_done(&dd, 5);
	seq[0] = dd.config.extent_seq;
	stored[0] = dd_stored(db).extent_seq;
	if (dbfile_get_config(db, &cfg))
		abort();
	stored_bs = cfg.blocksize;

	load_failed(&dd, 7);
	dd_done(&dd, 9);
	seq[1] = dd.config.extent_seq;
	stored[1] = dd_stored(db).extent_seq;

	load_failed(&dd, 8);		/* a later failure moves no bound */
	dd_done(&dd, 12);
	seq[2] = dd.config.extent_seq;
	stored[2] = dd_stored(db).extent_seq;

	dd_done(&dd, 3);	/* and nothing moves it back */
	seq[3] = dd.config.extent_seq;

	files = dd.config.dedupe_seq;
	/* A first scan whose first window failed. */
	dd.load_failed_any = false;
	dd.load_failed_at = 0;
	dd.config.extent_seq = 0;
	load_failed(&dd, 0);
	dd_done(&dd, 4);
	seq[4] = dd.config.extent_seq;
	stored[4] = dd_stored(db).extent_seq;

	blocksize = saved_bs;
	dedupe_sink_hashfile_end(&hs);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	mu_assert_int_eq(5, (int)seq[0]);
	mu_assert_int_eq(5, (int)stored[0]);
	mu_assert_int_eq(8192, (int)stored_bs);
	mu_assert_int_eq(7, (int)seq[1]);
	mu_assert_int_eq(7, (int)stored[1]);
	mu_assert_int_eq(7, (int)seq[2]);
	mu_assert_int_eq(7, (int)stored[2]);
	mu_assert_int_eq(7, (int)seq[3]);
	mu_assert_int_eq(0, (int)seq[4]);
	mu_assert_int_eq(7, (int)stored[4]);	/* untouched since */
	mu_assert_int_eq(12, (int)files);
}

/*
 * Each pass has a watermark of its own: a run moves those of the passes it does,
 * and its windows start above the lower one of extents and blocks. With one for
 * all, a run without the extent pass went past files whose extents were stored
 * but never compared. A pass left out starts above every generation, so no
 * window has any of it.
 */
MU_TEST(test_dedupe_driver_a_pass_left_out_keeps_its_watermark) {
	static const struct {
		bool whole, blocks;	/* the run's options */
		unsigned int at[3];	/* where its passes start */
		unsigned int first;	/* and its windows */
		unsigned int max;	/* what the whole-file pass does */
		unsigned int hi;	/* and how far the windows get */
		unsigned int seq[3];	/* whole-file, extent, block after it */
	} run[] = {
		{ true, false, { 0, PASS_LEFT_OUT, PASS_LEFT_OUT },
		  PASS_LEFT_OUT, 5, 0, { 5, 0, 0 } },
		/* cut short */
		{ false, false, { 5, 0, PASS_LEFT_OUT }, 0, 5, 3, { 5, 3, 0 } },
		{ false, false, { 5, 3, PASS_LEFT_OUT }, 3, 6, 6, { 6, 6, 0 } },
		{ true, false, { 6, PASS_LEFT_OUT, PASS_LEFT_OUT },
		  PASS_LEFT_OUT, 8, 0, { 8, 6, 0 } },
		{ false, true, { 8, 6, 0 }, 0, 8, 8, { 8, 8, 8 } },
		{ false, true, { 8, 8, 8 }, 8, 9, 9, { 9, 9, 9 } },
		/* no run has these two together (cli_parse()) */
		{ true, true, { 9, PASS_LEFT_OUT, 9 }, 9, 10, 10,
		  { 10, 9, 10 } },
		/* cut short in the whole-file pass: its batches before the
		 * last name where it started */
		{ false, true, { 10, 9, 10 }, 9, 10, 9, { 10, 9, 10 } },
	};
	struct pass_starts at[ARRAY_SIZE(run)];
	struct dbfile_config mem[ARRAY_SIZE(run)], stored[ARRAY_SIZE(run)], old,
			     failed;
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct dedupe_sink_hashfile hs;

	dd.write_db = db;
	dedupe_sink_hashfile(&hs, db);
	dd.sink = &hs;
	for (size_t i = 0; i < ARRAY_SIZE(run); i++) {
		struct options o = { .only_whole_files = run[i].whole,
				     .do_block_hash = run[i].blocks };

		dd.start = at[i] = pass_starts(&dd.config, &o);
		dd_mark(&dd, DEDUPE_DONE_FILES, run[i].max);
		if (first_window(&at[i]) != PASS_LEFT_OUT)
			dd_mark(&dd, DEDUPE_DONE_WINDOWS, run[i].hi);
		mem[i] = dd.config;
		if (dbfile_get_config(db, &stored[i]))
			abort();
	}
	/* A pass that catches up and fails takes no other pass back. */
	dd.config.extent_seq = 2;
	dd.start.blocks = PASS_LEFT_OUT;
	load_failed(&dd, 5);
	dd_mark(&dd, DEDUPE_DONE_WINDOWS, 10);
	failed = dd.config;
	/* An older oans has moved its one watermark, and wrote no other. */
	exec(db, "delete from config where keyname in ('extent_sequence', "
		 "'block_sequence')");
	if (dbfile_get_config(db, &old))
		abort();
	dedupe_sink_hashfile_end(&hs);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	for (size_t i = 0; i < ARRAY_SIZE(run); i++) {
		mu_assert_int_eq((int)run[i].at[0], (int)at[i].files);
		mu_assert_int_eq((int)run[i].at[1], (int)at[i].extents);
		mu_assert_int_eq((int)run[i].at[2], (int)at[i].blocks);
		mu_assert_int_eq((int)run[i].first, (int)first_window(&at[i]));
		mu_assert_int_eq((int)run[i].seq[0], (int)mem[i].dedupe_seq);
		mu_assert_int_eq((int)run[i].seq[1], (int)mem[i].extent_seq);
		mu_assert_int_eq((int)run[i].seq[2], (int)mem[i].block_seq);
		mu_assert_int_eq((int)run[i].seq[0], (int)stored[i].dedupe_seq);
		mu_assert_int_eq((int)run[i].seq[1], (int)stored[i].extent_seq);
		mu_assert_int_eq((int)run[i].seq[2], (int)stored[i].block_seq);
	}
	mu_assert_int_eq(10, (int)failed.dedupe_seq);
	mu_assert_int_eq(5, (int)failed.extent_seq);
	mu_assert_int_eq(10, (int)failed.block_seq);
	mu_assert_int_eq(10, (int)old.extent_seq);
	mu_assert_int_eq(10, (int)old.block_seq);
}

static unsigned int dd_file_seq(struct dbhandle *db, int64_t id)
{
	char sql[80];

	snprintf(sql, sizeof(sql), "select dedupe_seq from files where id = %lld",
		 (long long)id);
	return (unsigned int)dbfile_query_u64(db->db, sql);
}

/* A pass up to generation hi is done with the groups up to `digest` (0: with
 * none). */
static void dd_mark_groups(struct dedupe_driver *dd, unsigned int hi,
			   int digest)
{
	const struct dedupe_mark mark = {
		.done = DEDUPE_DONE_GROUPS, .seq_hi = hi,
		.any_group = digest != 0,
		.group = place_of(0, digest, 4096).last,
	};

	dedupe_advance_seq(dd, &mark);
}

/*
 * A batch before the last of a whole-file pass moves no watermark, but the place
 * the next run goes on from, in the file at once: a killed run has it too. One
 * that finished no group leaves it, the last one takes it away. It stays where
 * it is after a failed write, and from the first file to try again on it moves
 * in memory only, until the phase's end stores both: such a file gets a
 * generation above the pass's last one, or the next run would count it as done
 * if its group is before the place.
 */
MU_TEST(test_dedupe_driver_each_batch_of_the_files_moves_the_place) {
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops ops = dedupe_sink_hashfile(&hs, db);
	const unsigned char digest[DIGEST_LEN] = { 1 };
	struct dbfile_config stored[8], mem[8];
	int64_t id[2] = { put_row(db, "/dd/old", 1, 0, 4096, 6),
			  put_row(db, "/dd/new", 2, 0, 4096, 10) };
	unsigned int seq[2];
	int ret;

	dd.write_db = db;
	dd.sink = &hs;
	dd.config.dedupe_seq = dd.config.extent_seq = 5;
	for (unsigned int i = 0; i < ARRAY_SIZE(stored); i++) {
		switch (i) {
		case 0:
			dd_mark_groups(&dd, 9, 0);
			break;
		case 1:
			dd_mark_groups(&dd, 9, 1);
			break;
		case 2:
			dd_mark_groups(&dd, 9, 2);
			dd_mark_groups(&dd, 9, 0);
			break;
		case 3:			/* the end, and then the next pass */
			dd_mark(&dd, DEDUPE_DONE_FILES, 9);
			break;
		case 4:
			dd_mark_groups(&dd, 12, 3);
			break;
		case 5:
			hs.failed = true;
			dd_mark_groups(&dd, 12, 4);
			hs.failed = false;
			break;
		case 6:
			ops.retry_files(ops.arg, digest,
					(struct dedupe_sink_retry[]) {
						{ .fileid = id[0] },
						{ .fileid = id[1] } }, 2);
			dd_mark_groups(&dd, 12, 5);
			break;
		case 7:
			ret = dedupe_sink_hashfile_requeue(&hs, 1024, &dd.config);
			break;
		}
		mem[i] = dd.config;
		if (dbfile_get_config(db, &stored[i]))
			abort();
	}
	seq[0] = dd_file_seq(db, id[0]);
	seq[1] = dd_file_seq(db, id[1]);
	dedupe_sink_hashfile_end(&hs);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	mu_assert_int_eq(0, (int)mem[0].unfinished.hi);
	mu_assert_int_eq(0, (int)stored[0].unfinished.hi);
	for (unsigned int i = 1; i < ARRAY_SIZE(stored); i++) {
		static const struct { unsigned int seq, hi, dig, stored; } w[] = {
			{ 5, 9, 1, 1 }, { 5, 9, 2, 2 }, { 9, 0, 0, 0 },
			{ 9, 12, 3, 3 }, { 9, 12, 3, 3 }, { 9, 12, 5, 3 },
			{ 9, 12, 5, 5 },
		};
		struct dbfile_unfinished want;

		mu_assert_int_eq((int)w[i - 1].seq, (int)mem[i].dedupe_seq);
		mu_assert_int_eq((int)w[i - 1].seq, (int)stored[i].dedupe_seq);
		mu_assert_int_eq((int)w[i - 1].hi, (int)mem[i].unfinished.hi);
		if (!w[i - 1].hi) {
			mu_assert_int_eq(0, (int)stored[i].unfinished.hi);
			continue;
		}
		want = place_of(w[i - 1].hi, (int)w[i - 1].dig, 4096);
		mu_check(same_place(&want, &mem[i].unfinished));
		want = place_of(w[i - 1].hi, (int)w[i - 1].stored, 4096);
		mu_check(same_place(&want, &stored[i].unfinished));
	}
	mu_assert_int_eq(0, ret);
	mu_assert_int_eq(13, (int)seq[0]);
	mu_assert_int_eq(13, (int)seq[1]);
}

/* A pass that was stopped is finished first, for its own generations, whatever
 * was scanned or is gone since. */
MU_TEST(test_dedupe_driver_a_stopped_pass_comes_before_the_next) {
	static const struct {
		unsigned int files, hi, max;	/* watermark, place, scanned */
		unsigned int n, lo[2], to[2];
	} t[] = {
		{ 3, 0, 3, 0, {0}, {0} },
		{ 3, 0, 5, 1, { 3 }, { 5 } },
		{ 3, 6, 6, 1, { 3 }, { 6 } },
		{ 3, 6, 4, 1, { 3 }, { 6 } },
		{ 3, 6, 8, 2, { 3, 6 }, { 6, 8 } },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(t); i++) {
		const struct pass_starts at = {
			.files = t[i].files,
			.unfinished = place_of(t[i].hi, 9, 4096),
		};
		struct file_pass p[2];

		mu_assert_int_eq((int)t[i].n, (int)file_passes(&at, t[i].max, p));
		for (unsigned int k = 0; k < t[i].n; k++) {
			const struct file_group_key none = {0};

			mu_assert_int_eq((int)t[i].lo[k], (int)p[k].lo);
			mu_assert_int_eq((int)t[i].to[k], (int)p[k].hi);
			mu_check(file_group_key_eq(k == 0 && t[i].hi ?
						   &at.unfinished.last : &none,
						   &p[k].after));
		}
	}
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

/* One above the whole-file watermark, which no oans writes, counts as it. */
MU_TEST(test_dedupe_driver_no_pass_is_ahead_of_the_whole_file_one) {
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct dbfile_config cfg;

	exec(db, "update config set keyval = case keyname "
		 "when 'dedupe_sequence' then 4 else 2000000000 end "
		 "where keyname like '%_sequence'");
	if (dbfile_get_config(db, &cfg))
		abort();
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	mu_assert_int_eq(4, (int)cfg.dedupe_seq);
	mu_assert_int_eq(4, (int)cfg.extent_seq);
	mu_assert_int_eq(4, (int)cfg.block_seq);
}

/*
 * After a failed write the watermark stays where it was, in memory and in the
 * file, for the rest of the phase: which generations lost rows is not known.
 * Its own write failing is such a failure too, and leaves the value it had.
 */
MU_TEST(test_dedupe_driver_the_watermark_stops_at_a_failed_write) {
	char dir[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct dedupe_sink_hashfile hs;
	unsigned int seq[4], stored[4];
	bool failed[4];
	struct capture c;

	dd.write_db = db;
	dedupe_sink_hashfile(&hs, db);
	dd.sink = &hs;
	capture_start(&c);
	for (unsigned int i = 0; i < 4; i++) {
		if (i == 1)
			exec(db, "create trigger t before insert on config "
				 "begin select raise(abort, 'full'); end");
		if (i == 2)		/* the disk has room again */
			exec(db, "drop trigger t");
		if (i == 3)
			hs.failed = false;
		dd_done(&dd, 5 + i);
		seq[i] = dd.config.dedupe_seq;
		stored[i] = dd_stored(db).dedupe_seq;
		failed[i] = hs.failed;
	}
	dedupe_sink_hashfile_end(&hs);
	capture_stop(&c, &out, &err);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);
	g_free(out);
	g_free(err);

	mu_assert_int_eq(5, (int)seq[0]);
	mu_assert_int_eq(5, (int)stored[0]);
	mu_check(!failed[0]);
	mu_assert_int_eq(5, (int)seq[1]);	/* its own write failed */
	mu_assert_int_eq(5, (int)stored[1]);
	mu_check(failed[1]);
	mu_assert_int_eq(5, (int)seq[2]);
	mu_assert_int_eq(5, (int)stored[2]);
	mu_assert_int_eq(8, (int)seq[3]);
	mu_assert_int_eq(8, (int)stored[3]);
}

/*
 * The windows keep their grid from the first on, and those without a file are
 * skipped: a hashfile whose highest generation is 2^31 - 1 has two million of
 * them at the default stride.
 */
MU_TEST(test_dedupe_driver_the_next_window_is_one_with_a_file) {
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	unsigned int max = 2000000000;
	/* From `from` on: the next window with a file, or none. */
	static const struct { unsigned int from; int ret; unsigned int lo, hi; }
		want[] = {
		{ 0, 1, 0, 10 },
		{ 10, 1, 20, 30 },
		{ 30, 1, 1999999990, 2000000000 },
		{ 2000000000, 0, 2000000000, 2000000000 },
		{ 2000000010, 0, 2000000010, 2000000010 },
		{ 3, 1, 3, 13 },		/* the grid is `from`'s */
		{ 13, 1, 23, 33 },
		{ 33, 1, 1999999993, 2000000000 },	/* cut off at max */
	};
	unsigned int lo[ARRAY_SIZE(want) + 1], hi[ARRAY_SIZE(want) + 1] = {0};
	int ret[ARRAY_SIZE(want) + 1];

	put_row(db, "/w/a", 1, 1, 4096, 10);
	put_row(db, "/w/b", 2, 1, 4096, 24);
	put_row(db, "/w/c", 3, 1, 4096, max);
	for (size_t i = 0; i < ARRAY_SIZE(want); i++) {
		hi[i] = want[i].from;
		ret[i] = next_window(db, max, 10, &lo[i], &hi[i]);
	}
	exec(db, "delete from files");
	ret[ARRAY_SIZE(want)] = next_window(db, max, 10, &lo[ARRAY_SIZE(want)],
					    &hi[ARRAY_SIZE(want)]);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	for (size_t i = 0; i < ARRAY_SIZE(want); i++) {
		mu_assert_int_eq(want[i].ret, ret[i]);
		mu_assert_int_eq((int)want[i].lo, (int)lo[i]);
		mu_assert_int_eq((int)want[i].hi, (int)hi[i]);
	}
	mu_assert_int_eq(0, ret[ARRAY_SIZE(want)]);	/* no file at all */
}

static int dd_connect_deny_min(sqlite3 *db, char **err, const void *api)
{
	(void)err, (void)api;
	return sqlite3_set_authorizer(db, deny_function, "min");
}

/*
 * A hashfile that cannot say where the next window is ends the phase as a
 * failed load does: the run fails, and the watermark stays before the files it
 * did not get to. It read as "no more files", and the run exited 0.
 */
MU_TEST(test_dedupe_driver_a_lost_window_fails_the_run) {
	int ret[2];
	bool said[2], failed[2];
	unsigned int failed_at[2], stored[2];

	for (int dedupe = 0; dedupe < 2; dedupe++) {
		char dir[PATH_MAX], f[PATH_MAX], *path, *out, *err;
		struct dedupe_driver dd;
		struct dbhandle *db = dd_hashfile(&dd, dir, &path);
		struct options cfg = { .batch_size = 1024, .hashfile = path,
				       .run_dedupe = dedupe,
				       .dedupe_threads = 1 };
		struct dedupe_report report = {0};
		struct filescan fs = {0};
		int saved_q = quiet;
		struct capture c;

		scratch_file(dir, "f", 8192, 'a', f);
		put_row(db, f, 1, 0, 8192, 9);
		dd.config.dedupe_seq = dd.config.extent_seq = 4;
		if (dbfile_sync_config(db, &dd.config))
			abort();
		quiet = 0;
		capture_start(&c);
		/* The dedupe phase reads through a handle of its own. */
		sqlite3_set_authorizer(db->db, deny_function, "min");
		sqlite3_auto_extension((void (*)(void))dd_connect_deny_min);
		ret[dedupe] = process_duplicates(&dd, &fs, &cfg, db, &report);
		sqlite3_cancel_auto_extension(
			(void (*)(void))dd_connect_deny_min);
		sqlite3_set_authorizer(db->db, NULL, NULL);
		capture_stop(&c, &out, &err);
		quiet = saved_q;
		said[dedupe] = strstr(err, "Error: cannot tell which files are "
				      "left to check") != NULL;
		failed[dedupe] = dd.load_failed_any;
		failed_at[dedupe] = dd.load_failed_at;
		stored[dedupe] = dd_stored(db).extent_seq;
		free_all_filerecs();
		dbfile_close_handle(db);
		scratch_remove(dir);
		g_free(path);
		g_free(out);
		g_free(err);
	}
	for (int i = 0; i < 2; i++) {
		mu_check(ret[i] != 0);
		mu_check(said[i]);
		mu_assert_int_eq(4, (int)stored[i]);
	}
	mu_check(failed[1]);
	mu_assert_int_eq(4, (int)failed_at[1]);
}

/*
 * A hashfile that cannot say which generation is the highest: the run fails
 * before the progress block begins, the watermark stays, and the next run
 * dedupes the files. It read as "no file at all", and the run exited 0 with
 * nothing deduped (#470).
 */
MU_TEST(test_dedupe_driver_an_unknown_highest_generation_fails_the_run) {
	char dir[PATH_MAX], f[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024, .hashfile = path,
			       .run_dedupe = true, .dedupe_threads = 1 };
	struct dedupe_report report = {0};
	struct filescan fs = {0};
	unsigned int stored, known;
	bool said;
	struct capture c;
	int ret;

	scratch_file(dir, "f", 8192, 'a', f);
	put_row(db, f, 1, 0, 8192, 9);
	dd.config.dedupe_seq = 4;
	if (dbfile_sync_config(db, &dd.config))
		abort();
	capture_start(&c);
	sqlite3_set_authorizer(db->db, deny_function, "max");
	ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	sqlite3_set_authorizer(db->db, NULL, NULL);
	capture_stop(&c, &out, &err);
	said = strstr(err, "which files are new since the last dedupe") != NULL;
	stored = dd_stored(db).dedupe_seq;
	known = dd.config.dedupe_seq;
	free_all_filerecs();
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);
	g_free(out);
	g_free(err);

	mu_check(ret != 0);
	mu_check(said);
	mu_assert_int_eq(4, (int)stored);
	mu_assert_int_eq(4, (int)known);
}

/*
 * The files to try again that cannot be stored are a failed write of the
 * phase: the run fails, and the watermark in the file stays below them. A group
 * whose target was replaced is one to try again.
 */
MU_TEST(test_dedupe_driver_retries_that_cannot_be_stored_fail_the_run) {
	char dir[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024, .hashfile = path,
			       .run_dedupe = true, .dedupe_threads = 1 };
	struct dedupe_report report = {0};
	struct filescan fs = {0};
	struct capture c;
	unsigned int stored;
	bool said;
	int ret;

	for (int i = 0; i < 3; i++) {
		char name[2] = { (char)('a' + i), 0 };

		dd_dupe(db, dir, name, 1, 9, i ? 2 : 1);
	}
	/* The target, which has the fewest extents, was replaced. */
	exec(db, "update files set ino = ino + 1000 where nr_extents = 1");
	dd.config.dedupe_seq = 4;
	if (dbfile_sync_config(db, &dd.config))
		abort();
	exec(db, "create trigger t before update of dedupe_seq on files "
		 "begin select raise(abort, 'full'); end");
	capture_start(&c);
	ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &out, &err);
	said = strstr(err, "a write to the hashfile failed while") != NULL;
	stored = dd_stored(db).dedupe_seq;
	free_all_filerecs();
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);
	g_free(out);
	g_free(err);

	mu_check(ret != 0);
	mu_check(said);
	mu_assert_int_eq(4, (int)stored);
}

/*
 * A scan whose writer cannot open the hashfile - the disk filled up since the
 * run opened it - fails the run, before it starts a thread. It aborted.
 */
MU_TEST(test_dedupe_driver_a_scan_without_a_writer_fails) {
	char dir[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024 };
	struct filescan fs = {0};
	uint64_t scanned = 0, skips[SCAN_SKIP__COUNT] = {0};
	char *roots[] = { dir };
	struct capture c;
	int ret;

	cfg.hashfile = g_strdup_printf("%s/gone/h.db", dir);
	/* Its files would be above what a stopped pass is done with. */
	dd.config.dedupe_seq = 5;
	dd.config.unfinished.hi = 9;
	capture_start(&c);
	ret = scan_files(&dd, &fs, &cfg, false, roots, 1, db, &scanned, skips);
	capture_stop(&c, &out, &err);
	dbfile_close_handle(db);
	scratch_remove(dir);

	bool said = strstr(err, "Error: cannot open hashfile") != NULL;

	g_free(cfg.hashfile);
	g_free(path);
	g_free(out);
	g_free(err);
	mu_assert_int_eq(1, ret);
	mu_check(said);
	mu_assert_int_eq(9, (int)fs.top_seq);
}

static void dd_locked(void *ctx [[maybe_unused]])
{
}

static int dd_count_commit(void *n)
{
	++*(int *)n;
	return 0;
}

/*
 * Files an error kept from being deduped get, at the phase's end, a generation
 * just above the final watermark, so the next run loads them as new. Until then
 * the watermark moves in memory only (dedupe_advance_seq()). The end commits
 * what the sink still holds, then writes both in one transaction. A file already
 * above the watermark (Ctrl+C left its window undone) keeps its generation, a
 * pruned one is no error, and a phase with nothing to try again stores the
 * watermark as it moves.
 */
MU_TEST(test_dedupe_driver_files_to_retry_move_above_the_watermark) {
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops ops;
	struct dedupe_sink_group group = { .locked = dd_locked };
	const unsigned char digest[DIGEST_LEN] = { 1 };
	int64_t failed, ok, above;
	unsigned int stored[3], in_memory, seq[3];
	bool none, some;
	int ret, commits = 0;

	failed = put_row(db, "/dd/failed", 1, 0, 8192, 2);
	ok = put_row(db, "/dd/ok", 2, 0, 8192, 2);
	above = put_row(db, "/dd/above", 3, 0, 8192, 9);

	dd.write_db = db;
	dd.config.dedupe_seq = 0;
	ops = dedupe_sink_hashfile(&hs, db);
	dd.sink = &hs;
	dd_done(&dd, 1);
	stored[0] = dd_stored(db).dedupe_seq;
	none = dedupe_sink_hashfile_retries(&hs);

	/* The second one is not to be read; an id may come twice. */
	ops.retry_files(ops.arg, digest, (struct dedupe_sink_retry[]) {
				{ .fileid = failed }, { .fileid = ok } }, 1);
	some = dedupe_sink_hashfile_retries(&hs);
	ops.retry_files(ops.arg, digest, (struct dedupe_sink_retry[]) {
				{ .fileid = above }, { .fileid = above + 1000 },
				{ .fileid = failed } }, 3);
	dd_done(&dd, 5);
	in_memory = dd.config.dedupe_seq;
	stored[1] = dd_stored(db).dedupe_seq;

	hs.max_age_ns = UINT64_MAX;	/* not the timer's to commit */
	ops.commit_group(ops.arg, &group);
	sqlite3_commit_hook(db->db, dd_count_commit, &commits);
	ret = dedupe_sink_hashfile_requeue(&hs, 1024, &dd.config);
	sqlite3_commit_hook(db->db, NULL, NULL);
	stored[2] = dd_stored(db).dedupe_seq;
	seq[0] = dd_file_seq(db, failed);
	seq[1] = dd_file_seq(db, ok);
	seq[2] = dd_file_seq(db, above);

	dedupe_sink_hashfile_end(&hs);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	mu_check(!none && some);
	mu_assert_int_eq(1, (int)stored[0]);
	mu_assert_int_eq(5, (int)in_memory);
	mu_assert_int_eq(1, (int)stored[1]);
	mu_assert_int_eq(0, ret);
	mu_assert_int_eq(1, commits);	/* the group's wrote nothing */
	mu_assert_int_eq(5, (int)stored[2]);
	mu_assert_int_eq(6, (int)seq[0]);
	mu_assert_int_eq(2, (int)seq[1]);
	mu_assert_int_eq(9, (int)seq[2]);
}

/*
 * All failed files in one generation were one window of the next run, however
 * many: millions of them loaded at once, and Ctrl+C lost all that work. They
 * fill generations of about as many files as asked for, and a group is never
 * split, though its windows report it in pieces and other groups in between: a
 * target that fails again would leave each part on its own copy. A file that is
 * in two groups goes with the first and is counted once, and the kernel's
 * refusal is recorded whichever group it came from.
 */
#define FLAGGED	"select group_concat(id) from files where flags & 32"
MU_TEST(test_dedupe_driver_files_to_retry_fill_several_generations) {
	enum { A = 0, B = 3, C = 4, D = 5, E = 7, N = 9 };
	const unsigned int want[N] = { 6, 6, 6, 6, 7, 7, 7, 8, 8 };
	char dir[PATH_MAX], *path;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops ops;
	/* B sorts before A before C ... on every byte order. */
	unsigned char dig[5][DIGEST_LEN] = {{0}};
	struct dedupe_sink_retry f[N] = {{0}};
	struct dedupe_sink_row rows[2] = {{0}};
	struct dedupe_sink_group group = {
		.n = 2, .rows = rows, .locked = dd_locked,
	};
	unsigned int seq[N], flagged, still[2], accepted;
	int ret, written[2];

	for (int g = 0; g < 5; g++)
		memset(dig[g], g + 1, DIGEST_LEN);
	for (int i = 0; i < N; i++) {
		char name[16];

		snprintf(name, sizeof(name), "/dd/%d", i);
		f[i].fileid = put_dupe(db, name, 1 + i, i, 8192, 2, 4, 1);
	}

	dd.write_db = db;
	dd.config.dedupe_seq = 5;
	ops = dedupe_sink_hashfile(&hs, db);
	ops.retry_files(ops.arg, dig[4], f + E, 2);
	ops.retry_files(ops.arg, dig[3], f + D, 2);
	ops.retry_files(ops.arg, dig[1], f + A, 2);
	ops.retry_files(ops.arg, dig[0], f + B, 1);
	ops.retry_files(ops.arg, dig[2], (struct dedupe_sink_retry[]) {
				f[C], { .fileid = f[A].fileid, .refused = true },
				f[A + 1] }, 3);
	ops.retry_files(ops.arg, dig[1], f + A + 1, 2);
	ret = dedupe_sink_hashfile_requeue(&hs, 2, &dd.config);
	for (int i = 0; i < N; i++)
		seq[i] = dd_file_seq(db, f[i].fileid);
	flagged = (unsigned int)dbfile_query_u64(db->db, FLAGGED);
	/* The kernel takes A again, in a whole-file and in an extent group. A
	 * row without the bit is not written. */
	for (int i = 0; i < 2; i++)
		rows[i].fileid = f[A + i].fileid;
	hs.max_age_ns = UINT64_MAX;
	for (int whole = 0; whole < 2; whole++) {
		group.whole_file = whole;
		group.len = 4096;
		rows[A].accepted = rows[A + 1].accepted = false;
		ops.commit_group(ops.arg, &group);
		ops.flush(ops.arg);
		still[whole] = (unsigned int)dbfile_query_u64(db->db, FLAGGED);
		rows[A].accepted = rows[A + 1].accepted = true;
		written[whole] = sqlite3_total_changes(db->db);
		ops.commit_group(ops.arg, &group);
		ops.flush(ops.arg);
		written[whole] = sqlite3_total_changes(db->db) - written[whole];
		if (!whole)
			dbfile_add_file_flags(db, f[A].fileid,
					      FILE_DEDUPE_REFUSED);
	}
	accepted = (unsigned int)dbfile_query_u64(db->db,
		"select count(*) from files where flags & 32 "
		"or not flags & 4");

	dedupe_sink_hashfile_end(&hs);
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);

	mu_assert_int_eq(0, ret);
	for (int i = 0; i < N; i++)
		mu_assert_int_eq((int)want[i], (int)seq[i]);
	mu_assert_int_eq((int)f[A].fileid, (int)flagged);
	for (int i = 0; i < 2; i++) {
		mu_assert_int_eq((int)f[A].fileid, (int)still[i]);
		mu_assert_int_eq(1, written[i]);
	}
	mu_assert_int_eq(0, (int)accepted);
}

/*
 * A write that fails rolls the whole thing back and says so: the files keep
 * their generations under a watermark that stays below them.
 */
MU_TEST(test_dedupe_driver_a_failed_requeue_moves_nothing) {
	char dir[PATH_MAX], *path, *out, *err;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct dbfile_requeue files[2] = {0};
	int64_t ids[2];
	unsigned int seq, stored, one[2];
	struct capture c;
	bool in_trans;
	int ret, ret_one;

	ids[0] = put_row(db, "/dd/a", 1, 0, 8192, 2);
	ids[1] = put_row(db, "/dd/b", 2, 0, 8192, 2);
	dd.config.dedupe_seq = 1;
	dbfile_sync_config(db, &dd.config);
	exec(db, "create temp trigger no_b before update on files "
		 "when old.filename = '/dd/b' "
		 "begin select raise(abort, 'planted'); end");
	dd.config.dedupe_seq = 5;

	capture_start(&c);
	files[0].fileid = ids[0];
	files[1].fileid = ids[1];
	ret = dbfile_requeue_files(db, files, 2, 1024, &dd.config);
	capture_stop(&c, &out, &err);
	in_trans = !sqlite3_get_autocommit(db->db);
	seq = dd_file_seq(db, ids[0]);
	stored = dd_stored(db).dedupe_seq;

	/* Asked for the first only, it does not touch the second. */
	exec(db, "drop trigger no_b");
	ret_one = dbfile_requeue_files(db, files, 1, 1024, &dd.config);
	one[0] = dd_file_seq(db, ids[0]);
	one[1] = dd_file_seq(db, ids[1]);

	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(path);
	g_free(out);
	g_free(err);

	mu_check(ret != 0);
	mu_check(!in_trans);
	mu_assert_int_eq(2, (int)seq);
	mu_assert_int_eq(1, (int)stored);
	mu_assert_int_eq(0, ret_one);
	mu_assert_int_eq(6, (int)one[0]);
	mu_assert_int_eq(2, (int)one[1]);
}

/* A hashed file row of `size` bytes with whole-file digest `dig`'s. */
static void dd_file(struct dbhandle *db, const char *name, uint64_t ino,
		    uint64_t size, unsigned int dig)
{
	int64_t id = put_row(db, name, ino, 0, size, 1);
	unsigned char d[DIGEST_LEN];

	digest_of(d, dig);
	if (dbfile_update_scanned_file(db, id, d, 0, 1))
		abort();
}

/*
 * What process_duplicates() does with a root a replay found away: its rows
 * stay, one line says how many and why, and other deleted files go as ever. A
 * root with no row is not mentioned.
 */
MU_TEST(test_dedupe_driver_the_rows_of_a_root_that_is_away_stay) {
	char dir[PATH_MAX], *path, *want;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .hashfile = path, .batch_size = 1024 };
	struct dedupe_report report = {0};
	struct filescan fs = {0};
	int saved_q = quiet, ret;
	struct capture c;
	uint64_t left, left_other;
	char *out, *err;

	dd_file(db, "/oans-away/m\x1b/a", 1, 4096, 1);
	dd_file(db, "/oans-away/m\x1b/b", 2, 4096, 1);
	dd_file(db, "/oans-gone/c", 3, 4096, 1);
	dd_file(db, "/oans-gone2/d", 4, 4096, 1);
	prune_keep_add(&dd.away, "/oans-away/m\x1b", false);
	prune_keep_add(&dd.away, "/oans-gone", true);
	prune_keep_add(&dd.away, "/oans-unknown", true);
	quiet = 1;
	capture_start(&c);
	ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &out, &err);
	quiet = saved_q;
	left = dbfile_query_u64(db->db, "select count(*) from files");
	left_other = dbfile_query_u64(db->db, "select count(*) from files "
				      "where filename = '/oans-gone2/d'");
	prune_keep_free(&dd.away);
	dbfile_close_handle(db);
	scratch_remove(dir);

	want = g_strdup("Warning: stored path \"/oans-away/m\\x1b\" is empty, "
			"but the hashfile holds 2 files of it. It is probably "
			"not mounted, so this run removes nothing of it; one "
			"that names the paths still there does.\n"
			"Warning: stored path \"/oans-gone\" is missing, "
			"but the hashfile holds 1 file of it. It is probably "
			"not mounted, so this run removes nothing of it; one "
			"that names the paths still there does.\n");
	mu_assert_int_eq(0, ret);
	mu_check(left == 3);
	mu_check(left_other == 0);
	mu_check(g_str_has_suffix(err, want));
	mu_check(!strstr(err, "oans-unknown"));
	g_free(want);
	g_free(path);
	g_free(out);
	g_free(err);
}

/*
 * Without -d, process_duplicates() prunes the rows of files gone from disk
 * and prints the groups it would dedupe: two files with one digest are a
 * group, the deleted third copy is pruned before the load so it is not in
 * it, and a file with a digest of its own is in none. Nothing is deduped, so
 * the report, which only the dedupe phase fills, keeps what the caller put
 * there.
 */
MU_TEST(test_dedupe_driver_report_mode_prints_the_groups) {
	char dir[PATH_MAX], f1[PATH_MAX], f2[PATH_MAX], f3[PATH_MAX];
	char *path, *deleted, *want, *line1, *line2;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024, .dedupe_same_file = true };
	struct dedupe_report report = { .groups = 77, .reclaimed = 88 };
	struct filescan fs = {0};	/* no scan ran: the prune stat()s every row */
	int saved_q = quiet, saved_v = verbose, ret;
	struct capture c;
	char *out, *err;

	scratch_file(dir, "f1", 8192, 'a', f1);
	scratch_file(dir, "f2", 8192, 'a', f2);
	scratch_file(dir, "f3", 8192, 'b', f3);
	deleted = g_strdup_printf("%s/deleted", dir);
	cfg.hashfile = path;
	dd_file(db, f1, 1, 8192, 1);
	dd_file(db, f2, 2, 8192, 1);
	dd_file(db, deleted, 3, 8192, 1);
	dd_file(db, f3, 4, 8192, 4);
	quiet = 0;
	verbose = 0;

	capture_start(&c);
	ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &out, &err);

	free_all_filerecs();
	quiet = saved_q;
	verbose = saved_v;
	dbfile_close_handle(db);
	scratch_remove(dir);

	want = g_strdup_printf(
		 "Hashfile \"%s\" written\n"
		 "Pruned 1 deleted file from the hashfile\n"
		 "Simple read and compare of file data found 1 instances of "
		 "files that might benefit from deduplication.\n"
		 "Showing 2 identical files of length ", path);
	line1 = g_strdup_printf("\t\"%s\"\n", f1);
	line2 = g_strdup_printf("\t\"%s\"\n", f2);
	mu_assert_int_eq(0, ret);
	mu_check(!strncmp(out, want, strlen(want)));
	mu_check(strstr(out, "Start\t\tFilename\n"));
	mu_check(strstr(out, line1));
	mu_check(strstr(out, line2));
	mu_check(!strstr(out, f3));
	mu_check(!strstr(out, deleted));
	mu_assert_string_eq("", err);
	mu_check(report.groups == 77 && report.reclaimed == 88);
	g_free(want);
	g_free(line1);
	g_free(line2);
	g_free(deleted);
	g_free(path);
	g_free(out);
	g_free(err);
}

/* What a run without -d left behind, and what it printed. */
struct dd_quiet_run {
	int		ret;
	char		*out, *err;
	unsigned long long filerecs;	/* most loaded at once */
	uint64_t	rows;		/* the files table after the prune */
	uint64_t	indexes;	/* search indexes in the hashfile */
};

/*
 * process_duplicates() without -d on two copies of one file plus the row of a
 * deleted third, under the given -q and -v.
 */
static void dd_quiet_run(int q, int v, struct dd_quiet_run *r)
{
	char dir[PATH_MAX], f1[PATH_MAX], f2[PATH_MAX], *path, *deleted;
	struct dedupe_driver dd;
	struct dbhandle *db = dd_hashfile(&dd, dir, &path);
	struct options cfg = { .batch_size = 1024, .dedupe_same_file = true };
	struct dedupe_report report = {0};
	struct filescan fs = {0};
	int saved_q = quiet, saved_v = verbose;
	struct capture c;

	scratch_file(dir, "f1", 8192, 'a', f1);
	scratch_file(dir, "f2", 8192, 'a', f2);
	deleted = g_strdup_printf("%s/deleted", dir);
	cfg.hashfile = path;
	dd_file(db, f1, 1, 8192, 1);
	dd_file(db, f2, 2, 8192, 1);
	dd_file(db, deleted, 3, 8192, 1);
	quiet = q;
	verbose = v;

	allocs_filerec.max = 0;
	capture_start(&c);
	r->ret = process_duplicates(&dd, &fs, &cfg, db, &report);
	capture_stop(&c, &r->out, &r->err);

	quiet = saved_q;
	verbose = saved_v;
	r->filerecs = allocs_filerec.max;
	free_all_filerecs();
	r->rows = dbfile_query_u64(db->db, "select count(*) from files");
	r->indexes = dbfile_query_u64(db->db,
		"select count(*) from sqlite_master where type = 'index' "
		"and name in ('idx_blocks_digest', 'idx_extents_digest_len', "
		"'idx_files_groups')");
	dbfile_close_handle(db);
	scratch_remove(dir);
	g_free(deleted);
	g_free(path);
}

/*
 * -q without -d prints nothing of the report, so the run stops after the
 * prune: it loads no group (which would make filerecs)
 * and builds no search index, which only the loads use. The prune is the
 * hashfile's upkeep and still runs.
 */
MU_TEST(test_dedupe_driver_quiet_report_mode_loads_nothing) {
	struct dd_quiet_run r;

	dd_quiet_run(1, 0, &r);

	mu_assert_int_eq(0, r.ret);
	mu_assert_string_eq("", r.out);
	mu_assert_string_eq("", r.err);
	mu_check(r.rows == 2);		/* the deleted file's row is gone */
	mu_check(r.filerecs == 0);
	mu_check(r.indexes == 0);
	g_free(r.out);
	g_free(r.err);
}

/*
 * -q -v still prints the loads' -v lines, so it loads as a run without -q
 * does, and builds the indexes for it.
 */
MU_TEST(test_dedupe_driver_quiet_verbose_report_mode_still_loads) {
	struct dd_quiet_run r;

	dd_quiet_run(1, 1, &r);

	mu_assert_int_eq(0, r.ret);
	mu_check(strstr(r.out, "Loading identical files...\n") != NULL);
	mu_check(strstr(r.out, "Found 0 identical extents\n") != NULL);
	mu_check(!strstr(r.out, "Showing "));	/* -q: no table */
	mu_assert_string_eq("", r.err);
	mu_check(r.rows == 2);
	mu_check(r.filerecs == 2);		/* the group's two members */
	mu_check(r.indexes == 3);
	g_free(r.out);
	g_free(r.err);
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

/*
 * What the progress block shows of the work: the number of windows, and the
 * groups of whichever pass has some. With nothing left for any it does not even
 * ask.
 */
MU_TEST(test_dedupe_driver_the_work_is_counted_for_each_pass) {
	static const struct {
		unsigned int	files, extents;		/* the watermarks */
		bool		whole;			/* only_whole_files */
		unsigned int	windows, groups;
		unsigned int	hi;			/* a stopped pass */
		int		last;			/* up to this digest */
	} run[] = {
		{ 4, 4, false, 3, 1, 0, 0 },
		{ 4, 4, true, 0, 1, 0, 0 },
		{ 9, 4, false, 3, 0, 0, 0 },
		{ 9, 8, false, 1, 0, 0, 0 },
		{ 9, 5, false, 2, 0, 0, 0 },
		{ 9, 9, false, 0, 0, 0, 0 },
		{ 4, 9, false, 0, 1, 9, 0 },
		{ 4, 9, false, 0, 0, 9, 255 },
		{ 4, 9, false, 0, 1, 6, 255 },
	};
	unsigned int windows[ARRAY_SIZE(run)], groups[ARRAY_SIZE(run)];
	unsigned int last[ARRAY_SIZE(run)];

	for (unsigned int i = 0; i < ARRAY_SIZE(run); i++) {
		char dir[PATH_MAX], *path, *out, *err;
		struct dedupe_driver dd;
		struct dbhandle *db = dd_hashfile(&dd, dir, &path);
		struct options cfg = { .batch_size = 32 * 1024,
				       .hashfile = path,
				       .run_dedupe = true,
				       .only_whole_files = run[i].whole,
				       .dedupe_threads = 1 };
		struct dedupe_report report = {0};
		struct filescan fs = {0};
		struct capture c;

		dd_dupe(db, dir, "a", 1, 9, 1);
		dd_dupe(db, dir, "b", 1, 6, 1);
		dd.config.dedupe_seq = run[i].files;
		dd.config.extent_seq = run[i].extents;
		dd.config.unfinished = place_of(run[i].hi, run[i].last, 0);
		capture_start(&c);
		process_duplicates(&dd, &fs, &cfg, db, &report);
		capture_stop(&c, &out, &err);
		windows[i] = pstate.dd.batches;
		last[i] = pstate.dd.batch;
		groups[i] = (unsigned int)pstate.dd.estimate;
		free_all_filerecs();
		dbfile_close_handle(db);
		scratch_remove(dir);
		g_free(path);
		g_free(out);
		g_free(err);
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(run); i++) {
		mu_assert_int_eq((int)run[i].windows, (int)windows[i]);
		/* Each time from 0: the whole-file pass counts none. */
		mu_assert_int_eq((int)run[i].windows, (int)last[i]);
		mu_assert_int_eq((int)run[i].groups, (int)groups[i]);
	}
}

/*
 * Without -d each load that fails makes the report say that it is incomplete,
 * and fail. The loads after it still run.
 */
MU_TEST(test_dedupe_driver_a_report_with_a_failed_load_fails) {
	static const struct {
		const char	*table;
		bool		only_whole_files;
	} cases[] = {
		{ "files", true },
		{ "extents", false },
		{ "blocks", false },
		{ NULL, false },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
		struct options cfg = {
			.do_block_hash = cases[i].table &&
					 !strcmp(cases[i].table, "blocks"),
			.only_whole_files = cases[i].only_whole_files,
		};
		const struct pass_starts at = pass_starts(&new_config, &cfg);
		char *out, *err;
		struct capture c;
		int ret;

		if (cases[i].table) {
			g_autofree char *sql = g_strdup_printf(
				"alter table %s rename to kept;"
				"create table %s (x integer)",
				cases[i].table, cases[i].table);

			exec(db, sql);
		}
		capture_start(&c);
		ret = report_whole_files(db, &at, 1, 1024);
		if (!cases[i].only_whole_files)
			ret |= report_window(db, 0, 1, &at);
		capture_stop(&c, &out, &err);
		mu_assert_int_eq(cases[i].table ? -1 : 0, ret);
		mu_check(!strstr(err, "the list is incomplete") ==
			 !cases[i].table);
		g_free(out);
		g_free(err);
	}
}

/*
 * The done event's file count: what was queued, or for a scan cut short the
 * files that got their hashes. It said all of them were scanned.
 */
MU_TEST(test_dedupe_driver_a_scan_cut_short_counts_the_files_it_hashed) {
	const struct scan_totals scan = { .files = 50, .hashed_files = 7 };
	const struct layout_copy_stats copied = { .files = 3, .bytes = 11 };

	mu_check(files_done(40, &scan, &copied, false) == 40);
	mu_check(files_done(40, &scan, &copied, true) == 10);
}
