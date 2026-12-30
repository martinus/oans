/*
 * How far the dedupe is (dedupe_marks.c): the watermarks, the place of a stopped
 * whole-file pass, the windows of generations, and what the files to try again
 * do to them.
 */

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
