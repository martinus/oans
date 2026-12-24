/*
 * The report modes' queries (src/dbfile_report.c): what --stats, --history,
 * --json and -R print, minus the printing. Compiled as part of tu_dbfile.c,
 * against the shared in-memory database; each test closes its handle, so the
 * next one starts from an empty file.
 */

/* A hashed row of `size` bytes whose digest is `key`'s: equal keys and sizes
 * make a whole-file duplicate group. */
static int64_t put_hashed(struct dbhandle *db, const char *name, uint64_t ino,
			  uint64_t size, unsigned int key, unsigned int flags)
{
	int64_t id = put_row(db, name, ino, 1, size, 1);
	unsigned char digest[DIGEST_LEN];

	digest_of(digest, key);
	if (dbfile_update_scanned_file(db, id, digest, flags, 1))
		abort();
	return id;
}

/*
 * Two groups survive: three copies of 100 bytes and two of 50. The rest is
 * what must stay out: a digest-less row of the same size, a unique file, an
 * inlined copy that would make the second group three (inlined files are
 * never deduped), and a pair that is a group only through an inlined member.
 * The shortest name of the first group is not its lexically smallest, so the
 * example path shows the length ordering.
 */
static void put_dup_fixture(struct dbhandle *db)
{
	put_hashed(db, "/t/aa", 1, 100, 1, 0);
	put_hashed(db, "/t/b", 2, 100, 1, 0);
	put_hashed(db, "/t/cccc", 3, 100, 1, 0);
	put_hashed(db, "/t/dd", 4, 50, 2, 0);
	put_hashed(db, "/t/ee", 5, 50, 2, 0);
	put_hashed(db, "/t/f", 6, 50, 2, FILE_INLINED);
	put_hashed(db, "/t/g", 7, 70, 3, 0);
	put_hashed(db, "/t/h", 8, 70, 3, FILE_INLINED);
	put_hashed(db, "/t/unique", 9, 100, 4, 0);
	put_row(db, "/t/x", 10, 1, 100, 1);
}

MU_TEST(test_dbfile_report_dup_summary_counts_what_the_dedupe_would_load) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct dbfile_dup_group top[4];
	uint64_t groups = 7, dupfiles = 7, reclaim = 7;
	int ntop = 7;

	put_dup_fixture(db);

	mu_check(!dbfile_dup_summary(db, &groups, &dupfiles, &reclaim, NULL, 0, NULL));
	mu_check(groups == 2);
	mu_check(dupfiles == 5);
	mu_check(reclaim == 2 * 100 + 50);

	mu_check(!dbfile_dup_summary(db, &groups, &dupfiles, &reclaim, top, 4, &ntop));
	mu_check(groups == 2 && dupfiles == 5 && reclaim == 250);
	mu_check(ntop == 2);
	/* Most reclaimable first. */
	mu_check(top[0].size == 100 && top[0].count == 3 && top[0].waste == 200);
	mu_assert_string_eq("/t/b", top[0].path);
	mu_check(top[1].size == 50 && top[1].count == 2 && top[1].waste == 50);
	/* /t/dd and /t/ee tie on length; the shorter /t/f is inlined, so it is
	 * not a member and never the example. */
	mu_check(top[1].path != NULL);
	mu_check(!strcmp(top[1].path, "/t/dd") || !strcmp(top[1].path, "/t/ee"));
	free(top[0].path);
	free(top[1].path);

	/* A short table still counts every group. */
	mu_check(!dbfile_dup_summary(db, &groups, &dupfiles, &reclaim, top, 1, &ntop));
	mu_check(groups == 2 && dupfiles == 5 && reclaim == 250);
	mu_check(ntop == 1 && top[0].waste == 200);
	free(top[0].path);
}

/* Five rows, so the in-memory median (n / 2) and the SQL fallback's
 * ((n - 1) / 2) name the same one. */
MU_TEST(test_dbfile_report_size_summary_reads_every_size) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct dbfile_size_summary sz;
	uint64_t logical = 7, hashed = 7;

	put_hashed(db, "/t/a", 1, 40, 1, 0);
	put_hashed(db, "/t/b", 2, 1000, 2, 0);
	put_hashed(db, "/t/c", 3, 10, 3, 0);
	put_row(db, "/t/d", 4, 1, 30, 1);		/* not hashed */
	put_hashed(db, "/t/e", 5, 20, 4, 0);

	memset(&sz, 0x5a, sizeof(sz));
	mu_check(!dbfile_get_size_summary(db, 5, &sz));
	mu_check(sz.hashed == 4);
	mu_check(sz.logical == 1100);
	mu_check(sz.largest == 1000);
	mu_check(sz.median == 30);

	/* No buffer (what an allocation failure leaves): one query per figure. */
	memset(&sz, 0x5a, sizeof(sz));
	mu_check(!dbfile_get_size_summary(db, 0, &sz));
	mu_check(sz.hashed == 4);
	mu_check(sz.logical == 1100);
	mu_check(sz.largest == 1000);
	mu_check(sz.median == 30);

	mu_check(!dbfile_get_file_totals(db, &logical, &hashed));
	mu_check(logical == 1100);
	mu_check(hashed == 4);
}

/* Sizes are the user's to choose, up to 8 EiB each: two sparse files pass 2^63,
 * where sum() is an error, and --json failed on such a hashfile. */
MU_TEST(test_dbfile_report_file_totals_past_an_int64) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	uint64_t logical = 7, hashed = 7;

	put_hashed(db, "/t/a", 1, 7ULL << 60, 1, 0);
	put_hashed(db, "/t/b", 2, 7ULL << 60, 2, 0);
	mu_check(!dbfile_get_file_totals(db, &logical, &hashed));
	mu_check(logical == INT64_MAX);
	mu_check(hashed == 2);
}

/*
 * --stats counts the files first and reads the sizes after, and may run while
 * another oans writes the hashfile: the count can be stale either way. The
 * buffer holds `files` sizes, so a grown table is read only that far, and a
 * shrunk one leaves nothing to take a median of. Equal sizes make the answer
 * the same whichever rows the scan meets first.
 */
MU_TEST(test_dbfile_report_size_summary_reads_no_more_than_it_counted) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct dbfile_size_summary sz;
	int i;

	memset(&sz, 0x5a, sizeof(sz));
	mu_check(!dbfile_get_size_summary(db, 5, &sz));	/* all five gone since */
	mu_check(sz.hashed == 0 && sz.logical == 0 && sz.largest == 0);
	mu_check(sz.median == 0);

	for (i = 1; i <= 5; i++) {
		char name[16];

		snprintf(name, sizeof(name), "/t/%d", i);
		put_hashed(db, name, i, 10, i, 0);
	}
	memset(&sz, 0x5a, sizeof(sz));
	mu_check(!dbfile_get_size_summary(db, 3, &sz));	/* two more since */
	mu_check(sz.logical == 30);
	mu_check(sz.hashed == 3);
	mu_check(sz.largest == 10 && sz.median == 10);
}

MU_TEST(test_dbfile_report_identity_reads_the_header) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct dbfile_identity id;

	memset(&id, 0x5a, sizeof(id));
	mu_check(!dbfile_get_identity(db, &id));
	mu_check(id.app_id == OANS_APP_ID);
	/* A power of two SQLite accepts, and more of them than pages. */
	mu_check(id.page_size >= 512 && id.page_size <= 65536);
	mu_check((id.page_size & (id.page_size - 1)) == 0);
	mu_check(id.page_count > 0 && id.page_count < id.page_size);
	mu_check(id.freelist <= id.page_count);
}

/*
 * Every column distinct, so a swapped read shows; the skip buckets differ too,
 * so the sum is not a multiple of one of them.
 */
MU_TEST(test_dbfile_report_recent_runs_lists_the_last_ones_newest_first) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct dbfile_run_row rows[25];
	int i, n = -1;

	mu_assert_int_eq(0, dbfile_get_recent_runs(db, rows, 20, &n));
	mu_assert_int_eq(0, n);
	for (i = 1; i <= 22; i++) {
		struct run_record r = {
			.ts = 1000 + i, .duration_ms = 2000 + i,
			.files_scanned = 3000 + i, .reclaimed = 4000 + i,
			.groups = 5000 + i, .deduped = i % 2,
			.skip_permission = 1, .skip_unreadable = 10,
			.skip_path_too_long = 100, .skip_unsupported_fs = 1000 * i,
			.readonly_subvols = 7,
		};

		mu_check(dbfile_record_run(db, &r) == 0);
	}

	mu_assert_int_eq(0, dbfile_get_recent_runs(db, rows, 20, &n));
	mu_assert_int_eq(20, n);
	for (i = 0; i < 20; i++) {
		const struct dbfile_run_row *row = &rows[i];
		int run = 22 - i;

		mu_check(row->ts == 1000 + run);
		mu_check(row->duration_ms == 2000 + run);
		mu_check(row->files_scanned == (uint64_t)(3000 + run));
		mu_check(row->reclaimed == (uint64_t)(4000 + run));
		mu_check(row->deduped == (run % 2 == 1));
		mu_check(row->skipped == 111 + 1000 * run);
	}
}

/* -R says whether anything went: a path not in the hashfile is not "removed". */
MU_TEST(test_dbfile_report_remove_file_checked_tells_none_from_one) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

	put_file(db, "/t/keep", 1, 1);
	put_file(db, "/t/gone", 2, 1);

	mu_check(dbfile_remove_file_checked(db, "/t/gone") == 1);
	mu_check(stats_of(db).num_files == 1);
	mu_check(dbfile_remove_file_checked(db, "/t/gone") == 0);
	mu_check(dbfile_remove_file_checked(db, "/t/never") == 0);
	mu_check(stats_of(db).num_files == 1);

	db_refuse_writes(db);
	mu_check(dbfile_remove_file_checked(db, "/t/keep") == -1);
}
