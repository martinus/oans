/*
 * The hashfile: storage, change detection, and the dedupe-phase loaders.
 *
 * Compiled as part of tu_dbfile.c, which is where the sources these tests reach
 * into are #included.
 */
static struct dbfile_stats stats_of(struct dbhandle *db)
{
	struct dbfile_stats st = {0};

	if (dbfile_get_stats(db, &st))
		abort();
	return st;
}

/*
 * A checkpoint carries a real running-checksum state: `file_state` is bound as
 * a blob of running_checksum_state_size() bytes, so a NULL there is a
 * constraint failure rather than an empty column. The caller owns the buffers,
 * which is also how dbfile_load_checkpoint() reads one back - one convention,
 * not two.
 *
 * `ext_state` is the half that matters most (#159): a checkpoint at an extent
 * boundary needs none, but btrfs reports a contiguously allocated file as a
 * single fiemap extent however large it is, so the boundary-only first cut
 * never fired. Pass NULL for the boundary case and a buffer for the in-flight
 * one.
 */
static struct scan_checkpoint mkcheckpoint(void *file_state, void *ext_state,
					   uint64_t loff)
{
	size_t len = running_checksum_state_size();
	struct running_checksum *c = start_running_checksum();
	struct scan_checkpoint cp = {
		.loff = loff, .size = loff * 2, .mtime = 1000,
		.ext_loff = 0, .ext_len = 4096,
		.file_state = file_state,
		.ext_state = ext_state,
		.has_ext_state = ext_state != NULL,
	};

	add_to_running_checksum(c, (unsigned char *)"some bytes", 10);
	if (running_checksum_save(c, file_state, len))
		abort();
	finish_running_checksum(c, NULL);
	if (ext_state)
		memcpy(ext_state, file_state, len);
	return cp;
}

/* Store one file row; returns its id. */
/*
 * A row for a file that has been *seen* but not finished - which is what
 * `dbfile_store_file_info` alone produces, because it deliberately writes no
 * digest. The digest is precisely what tells a scanned file from one an
 * interrupted run left partway, so this is the shape the startup prune is
 * about, and the two helpers are split so a test can ask for either.
 */
/* A digest that differs in every byte for each n, so a comparator reading the
 * wrong end of it still sees a difference. */
/*
 * What a --hashfile is, decided before anything writes to it (#275). A private
 * :memory: database per case, not memdb(): identification is about one file,
 * and the shared one already holds oans's tables.
 */
static enum hashfile_kind identify(const char *sql, int64_t *app_id)
{
	sqlite3 *db = NULL;
	enum hashfile_kind kind;

	if (sqlite3_open(":memory:", &db) ||
	    sqlite3_exec(db, sql, NULL, NULL, NULL))
		abort();		/* the fixture is broken, not the code */
	if (dbfile_identify(db, app_id, &kind))
		abort();
	sqlite3_close(db);
	return kind;
}

/*
 * #288: a config value shorter than the field it is read into - only a foreign
 * or damaged hashfile has one - was copied at the field's full length, past the
 * end of the value. It comes back zero-padded now, and a NULL as all zeros.
 */
MU_TEST(test_dbfile_a_short_config_value_is_not_overread) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct dbfile_config cfg;
	static const char want[8] = { 'a', 'b' };
	static const char none[8] = { 0 };

	exec(db, "create temp table saved as select * from config "
		 "where keyname = 'hash_type'");
	exec(db, "update config set keyval = 'ab' where keyname = 'hash_type'");
	mu_check(dbfile_get_config(db->db, &cfg) == 0);
	mu_check(memcmp(cfg.hash_type, want, 8) == 0);

	exec(db, "update config set keyval = NULL where keyname = 'hash_type'");
	mu_check(dbfile_get_config(db->db, &cfg) == 0);
	mu_check(memcmp(cfg.hash_type, none, 8) == 0);

	exec(db, "update config set keyval = (select keyval from saved) "
		 "where keyname = 'hash_type'");
	exec(db, "drop table saved");
}

MU_TEST(test_dbfile_identify_touches_only_what_is_ours) {
	int64_t id;

	mu_check(identify("select 1", &id) == HASHFILE_NEW);
	mu_check(id == 0);
	mu_check(identify("pragma application_id = 1868656243; "
			  "create table x(a)", &id) == HASHFILE_OURS);

	/* Unbranded, with the row every duperemove and oans version wrote. */
	mu_check(identify("create table config(keyname, keyval); insert into "
			  "config values ('version_major', 4)", &id) ==
		 HASHFILE_OLD);

	/* Another program's, branded or not - even with an empty schema. */
	mu_check(identify("pragma application_id = 305419896", &id) ==
		 HASHFILE_FOREIGN);
	mu_check(id == 305419896);
	mu_check(identify("create table notes(x)", &id) == HASHFILE_FOREIGN);
	mu_check(identify("create table config(keyname, keyval); insert into "
			  "config values ('owner', 'me')", &id) ==
		 HASHFILE_FOREIGN);
	mu_check(identify("create table config(keyname, keyval)", &id) ==
		 HASHFILE_FOREIGN);
}

MU_TEST(test_dbfile_files_are_unique_on_the_inode_pair) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();

	put_file(db, "/tree/a", 42, 1);
	mu_check(stats_of(db).num_files == 1);

	/* A different inode in the same subvolume is a different file... */
	put_file(db, "/tree/c", 43, 1);
	mu_check(stats_of(db).num_files == 2);

	/* ...and so is the same inode number in a different subvolume. */
	put_file(db, "/other/a", 42, 2);
	mu_check(stats_of(db).num_files == 3);

}

/*
 * A file's hashes belong to it: dropping the row takes them with it, via the
 * ON DELETE CASCADE. If that FK is ever lost, pruning a deleted file leaves
 * orphan hashes that match nothing and are never collected.
 *
 * Driven through dbfile_prune_missing_files() rather than dbfile_remove_file(),
 * so it exercises the caller the comment is about. That needs no filesystem:
 * the rule is stat-based, and "/tree/a" genuinely does not exist, which is
 * exactly the ENOENT the prune looks for. It is stat-based rather than
 * "delete what this run did not walk" precisely so that scanning a subdirectory
 * cannot wipe rows that are merely out of scope.
 */
MU_TEST(test_dbfile_pruning_a_deleted_file_takes_its_hashes) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	int64_t id = put_file(db, "/tree/a", 1, 1);
	struct block_csum blocks[2] = { { .loff = 0 }, { .loff = 4096 } };
	struct extent_csum extents[1] = { { .loff = 0, .poff = 8192, .len = 8192 } };

	mu_check(dbfile_store_block_hashes(db, id, 2, blocks) == 0);
	mu_check(dbfile_store_extent_hashes(db, id, 1, extents) == 0);
	mu_check(stats_of(db).num_b_hashes == 2);
	mu_check(stats_of(db).num_e_hashes == 1);

	mu_check(dbfile_prune_missing_files(db, NULL) == 1);
	mu_check(stats_of(db).num_files == 0);
	mu_check(stats_of(db).num_b_hashes == 0);	/* cascaded */
	mu_check(stats_of(db).num_e_hashes == 0);

}

/*
 * #159's resume path. A file interrupted partway keeps its row, its stored
 * hashes and its checkpoint; the run that picks it up moves it into the current
 * dedupe generation with a *targeted* UPDATE. Re-running the ordinary upsert
 * instead would INSERT OR REPLACE the row and cascade the checkpoint and every
 * stored hash away - the file would silently restart from byte zero, which on
 * the 1 TiB file this feature exists for is hours.
 */
MU_TEST(test_dbfile_advancing_the_generation_keeps_hashes_and_checkpoint) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	int64_t id = put_file(db, "/tree/big", 1, 1);
	struct block_csum blocks[1] = { { .loff = 0 } };
	size_t len = running_checksum_state_size();
	_cleanup_(freep) void *file_state = malloc(len);
	_cleanup_(freep) void *ext_state = malloc(len);
	/* Interrupted mid-extent, which is the case that fires in practice:
	 * btrfs reports a contiguously allocated file as one fiemap extent
	 * however large it is, so a boundary-only checkpoint never happens. */
	struct scan_checkpoint cp = mkcheckpoint(file_state, ext_state, 1u << 30);
	/* load_checkpoint copies into buffers the caller owns; a zeroed struct
	 * would be a write through NULL. */
	_cleanup_(freep) void *got_file = malloc(len);
	_cleanup_(freep) void *got_ext = malloc(len);
	struct scan_checkpoint got = { .file_state = got_file, .ext_state = got_ext };

	mu_check(dbfile_store_block_hashes(db, id, 1, blocks) == 0);
	mu_check(dbfile_store_checkpoint(db, id, &cp) == 0);
	mu_check(rows(db, "blocks") == 1);
	mu_check(rows(db, "scan_checkpoints") == 1);

	mu_check(dbfile_update_dedupe_seq(db, id, 7) == 0);

	/* The generation moved... */
	mu_check(dbfile_query_u64(db->db,
		 "select dedupe_seq from files") == 7);
	/* ...and nothing else did. */
	mu_check(rows(db, "files") == 1);
	mu_check(rows(db, "blocks") == 1);
	mu_check(dbfile_load_checkpoint(db, id, &got));
	mu_check(got.loff == cp.loff && got.ext_len == cp.ext_len);
	mu_check(!memcmp(got.file_state, file_state, len));
	/* The in-flight extent digest rides along, or a resume that lands inside
	 * an extent has to discard the checkpoint and start the file over. */
	mu_check(got.has_ext_state);
	mu_check(!memcmp(got.ext_state, ext_state, len));

}

/*
 * The startup prune drops rows that were never hashed - a digest is what says
 * a file was finished - but it has to spare rows an interrupted run left a
 * checkpoint for. Before #159 it deleted every digest-less row, which is
 * exactly what kept a resumable file from surviving to be resumed.
 */
MU_TEST(test_dbfile_pruning_unscanned_files_spares_checkpointed_ones) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) void *state = malloc(running_checksum_state_size());
	/* No ext_state: a checkpoint that happened to land on an extent
	 * boundary, which is the other half of what dbfile_load_checkpoint
	 * validates. */
	struct scan_checkpoint cp = mkcheckpoint(state, NULL, 4096);

	/* A finished file: has a digest. */
	put_file(db, "/tree/done", 1, 1);

	/* One interrupted with a checkpoint, one simply never hashed. Neither
	 * has a digest, which is the only thing the prune looks at. */
	int64_t pid = put_unscanned_file(db, "/tree/partway", 2, 1);

	put_unscanned_file(db, "/tree/abandoned", 3, 1);

	mu_check(dbfile_store_checkpoint(db, pid, &cp) == 0);
	mu_check(stats_of(db).num_files == 3);

	mu_check(dbfile_prune_unscanned_files(db) == 0);

	/* The finished one and the checkpointed one survive; the third goes. */
	mu_check(stats_of(db).num_files == 2);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from files where filename = '/tree/partway'") == 1);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from files where filename = '/tree/abandoned'") == 0);

}

/*
 * The self-describing hashfile (#182): a 1.7.x file stores
 * opt_skip_readonly_subvols = -1, the old tri-state "auto". That means "the
 * user never asked", so a replay must adopt today's default rather than
 * inheriting a dead one - only an explicit 1 survives. Getting this backwards
 * silently skips every snapshot on a scheduled run.
 */
MU_TEST(test_dbfile_scan_config_round_trips_and_coerces_the_old_auto) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	char *roots[] = { (char *)"/data", (char *)"/srv" };
	char *excludes[] = { (char *)"*.iso" };
	struct scan_config out = {
		.run_dedupe = 1, .recurse = 1, .skip_zeroes = 1,
		.skip_readonly_subvols = 1, .only_whole_files = 1,
		.do_block_hash = 1, .dedupe_same_file = 1,
		.min_filesize = 1024, .max_filesize = 1u << 20,
		.roots = roots, .nroots = 2,
		.excludes = excludes, .nexcludes = 1,
	};
	struct scan_config in = {0};

	/* 0 means "nothing stored", which is what a fresh hashfile answers and
	 * what tells a replay from a first run. */
	mu_check(dbfile_load_scan_config(db, &in) == 0);
	mu_check(in.nroots == 0);

	mu_check(dbfile_store_scan_config(db, &out) == 0);
	mu_check(dbfile_load_scan_config(db, &in) == 1);

	/*
	 * Every option, not a representative few: a replay adopts whatever this
	 * does not read, so an option the loader drops silently reverts to its
	 * default on a scheduled run and the hashfile stops describing what
	 * produced it. All 1 here, so a dropped key reads as 0.
	 */
	mu_check(in.run_dedupe == 1 && in.recurse == 1 && in.do_block_hash == 1);
	mu_check(in.skip_zeroes == 1 && in.only_whole_files == 1);
	mu_check(in.dedupe_same_file == 1);
	mu_check(in.min_filesize == 1024 && in.max_filesize == (1u << 20));
	mu_check(in.skip_readonly_subvols == 1);	/* an explicit 1 survives */
	mu_check(in.nroots == 2 && in.nexcludes == 1);
	mu_check(!strcmp(in.roots[0], "/data") && !strcmp(in.roots[1], "/srv"));
	mu_check(!strcmp(in.excludes[0], "*.iso"));
	scan_config_free(&in);

	/* What a 1.7.x hashfile holds. */
	exec(db, "update config set keyval = -1 "
		 "where keyname = 'opt_skip_readonly_subvols'");
	memset(&in, 0, sizeof(in));
	mu_check(dbfile_load_scan_config(db, &in) == 1);
	mu_check(in.skip_readonly_subvols == 0);	/* coerced to the new default */
	scan_config_free(&in);

	/* ...and the mirror image, so that all-1 above cannot be a constant. */
	memset(&out, 0, sizeof(out));
	out.roots = roots;
	out.nroots = 2;
	out.min_filesize = 4096;
	mu_check(dbfile_store_scan_config(db, &out) == 0);
	memset(&in, 0, sizeof(in));
	mu_check(dbfile_load_scan_config(db, &in) == 1);
	mu_check(!in.run_dedupe && !in.recurse && !in.do_block_hash);
	mu_check(!in.skip_zeroes && !in.only_whole_files && !in.dedupe_same_file);
	scan_config_free(&in);

	/*
	 * A key that is simply not there. Sizes are the two that a hashfile
	 * written by an older oans can lack, and the default has to be "no
	 * limit" rather than whatever the caller's struct happened to hold -
	 * a stale non-zero max_filesize skips every large file for good.
	 */
	exec(db, "delete from config where keyname in "
		 "('opt_min_filesize', 'opt_max_filesize')");
	memset(&in, 0x5a, sizeof(in));
	mu_check(dbfile_load_scan_config(db, &in) == 1);
	mu_check(in.min_filesize == 0 && in.max_filesize == 0);
	mu_check(in.run_dedupe == 0 && in.nroots == 2);
	scan_config_free(&in);

	/*
	 * Only the additive one missing, which is what a hashfile written
	 * before --max-filesize existed actually looks like. The two limits
	 * are read through one scratch variable, so a reset dropped between
	 * them silently gives max_filesize the value of min - and every file
	 * above the lower limit stops being scanned, on a run that otherwise
	 * looks identical.
	 */
	mu_check(dbfile_store_scan_config(db, &out) == 0);
	exec(db, "delete from config where keyname = 'opt_max_filesize'");
	memset(&in, 0x5a, sizeof(in));
	mu_check(dbfile_load_scan_config(db, &in) == 1);
	mu_check(in.min_filesize == 4096);
	mu_check(in.max_filesize == 0);
	scan_config_free(&in);
}

/*
 * A load that fails answers < 0, never a SQLite code. Callers read > 0 as
 * "a configuration was loaded", so a failed read of scan_excludes used to come
 * back as SQLITE_ERROR (1): a replay then ran the stored roots with no
 * excludes, scanning and deduplicating what the job was set up to skip.
 */
MU_TEST(test_dbfile_a_failed_scan_config_load_is_an_error_not_a_config) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	char *roots[] = { (char *)"/data" };
	char *excludes[] = { (char *)"*.iso" };
	struct scan_config out = {
		.run_dedupe = 1, .roots = roots, .nroots = 1,
		.excludes = excludes, .nexcludes = 1,
	};
	struct scan_config in;
	const char *tables[] = { "scan_excludes", "scan_roots" };

	mu_check(dbfile_store_scan_config(db, &out) == 0);

	for (size_t t = 0; t < ARRAY_SIZE(tables); t++) {
		char sql[256];
		int ret;

		/* A view whose column does not exist fails to prepare. */
		snprintf(sql, sizeof(sql), "alter table %s rename to saved_%s; "
			 "create view %s as select nosuch from config",
			 tables[t], tables[t], tables[t]);
		exec(db, sql);
		memset(&in, 0x5a, sizeof(in));
		ret = dbfile_load_scan_config(db, &in);
		snprintf(sql, sizeof(sql), "drop view %s; "
			 "alter table saved_%s rename to %s",
			 tables[t], tables[t], tables[t]);
		exec(db, sql);

		mu_check(ret < 0);
		/* Nothing half-loaded is handed back: roots read before the
		 * excludes failed are freed, and the struct reads as empty. */
		mu_check(in.roots == NULL && in.nroots == 0);
		mu_check(in.excludes == NULL && in.nexcludes == 0);
	}

	/* And the tables are back: the next load succeeds. */
	memset(&in, 0, sizeof(in));
	mu_check(dbfile_load_scan_config(db, &in) == 1);
	mu_check(in.nroots == 1 && in.nexcludes == 1);
	scan_config_free(&in);
}

/*
 * Run history, which `--history` and `--json` are read straight out of. The
 * lifetime totals accumulate across runs while the error buckets report only
 * the *last* one - a monitoring consumer alarms on the second and trends on
 * the first, so conflating them either hides a fault or re-raises a fixed one
 * forever.
 */
MU_TEST(test_dbfile_run_history_totals_accumulate_but_skips_are_the_last_run) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct run_record first = {
		.ts = 1000, .duration_ms = 500, .files_scanned = 10,
		.reclaimed = 4096, .groups = 2, .deduped = 1,
		.skip_permission = 3, .skip_unreadable = 1,
	};
	/* Five adjacent columns read back by index, so five distinct values:
	 * two buckets that share one cannot tell a swapped pair apart, and
	 * a bucket left at 0 cannot tell a dropped read from a real zero. */
	struct run_record second = {
		.ts = 2000, .duration_ms = 700, .files_scanned = 5,
		.reclaimed = 8192, .groups = 1, .deduped = 1,
		.skip_permission = 11, .skip_unreadable = 22,
		.skip_path_too_long = 33, .skip_unsupported_fs = 44,
		.readonly_subvols = 55,
	};
	struct run_record third = {
		.ts = 3000, .duration_ms = 100, .files_scanned = 1,
	};
	/* Deliberately not zeroed: the summary clears what it does not fill,
	 * so a caller's stack garbage cannot be read back as a lifetime total. */
	struct run_summary s;

	memset(&s, 0x5a, sizeof(s));

	/*
	 * A hashfile nobody has run against yet. Every field must be zero,
	 * which is what says the summary clears the caller's struct rather
	 * than filling in only what its two queries return - with no rows,
	 * they return nothing at all. (It has to be asked here: memdb()
	 * handles all share one in-memory database, so there is no such thing
	 * as a second, empty one within a test.)
	 */
	mu_check(dbfile_get_run_summary(db, &s) == 0);
	mu_check(s.runs == 0 && s.total_reclaimed == 0 && s.total_files == 0);
	mu_check(s.first_ts == 0 && s.last_ts == 0 && s.total_skip_errors == 0);
	mu_check(s.last_skip_permission == 0 && s.last_skip_unreadable == 0);
	mu_check(s.last_skip_path_too_long == 0);
	mu_check(s.last_skip_unsupported_fs == 0 && s.last_readonly_subvols == 0);

	memset(&s, 0x5a, sizeof(s));
	mu_check(dbfile_record_run(db, &first) == 0);
	mu_check(dbfile_record_run(db, &second) == 0);
	mu_check(dbfile_get_run_summary(db, &s) == 0);

	mu_check(s.runs == 2);
	mu_check(s.total_reclaimed == 4096 + 8192);	/* lifetime */
	mu_check(s.total_files == 15);
	mu_check(s.first_ts == 1000 && s.last_ts == 2000);

	/* Each bucket, from the most recent run only. */
	mu_check(s.last_skip_permission == 11);
	mu_check(s.last_skip_unreadable == 22);
	mu_check(s.last_skip_path_too_long == 33);
	mu_check(s.last_skip_unsupported_fs == 44);
	mu_check(s.last_readonly_subvols == 55);
	/* ...while the lifetime figure sums both runs. readonly_subvols is not
	 * an error, so it is not in the total. */
	mu_check(s.total_skip_errors == 3 + 1 + 11 + 22 + 33 + 44);

	/*
	 * A later clean run clears the alarm. A lifetime total only ever
	 * grows, so it cannot tell "last night lost a subtree" from "one run
	 * did, months ago" - which is the whole reason these are read
	 * separately from the sums above.
	 */
	mu_check(dbfile_record_run(db, &third) == 0);
	mu_check(dbfile_get_run_summary(db, &s) == 0);
	mu_check(s.last_skip_permission == 0 && s.last_skip_unreadable == 0);
	mu_check(s.last_skip_path_too_long == 0);
	mu_check(s.last_skip_unsupported_fs == 0 && s.last_readonly_subvols == 0);
	mu_check(s.total_skip_errors == 3 + 1 + 11 + 22 + 33 + 44);

	/*
	 * The last run is the one recorded last (#288). `ts` has one-second
	 * resolution and a clock can step back, so ordering by it picked an
	 * older run's buckets.
	 */
	{
		struct run_record stepped_back = {
			.ts = 2500, .duration_ms = 100, .files_scanned = 1,
			.skip_permission = 7,
		};

		mu_check(dbfile_record_run(db, &stepped_back) == 0);
		mu_check(dbfile_get_run_summary(db, &s) == 0);
		mu_check(s.last_skip_permission == 7);
	}
}

/*
 * #206's second bar. A layout key is a 128-bit digest, so it cannot be the
 * whole test: before copying a donor's hashes the scan re-checks the donor's
 * stored (loff, poff, len) triples one at a time. A miss costs one redundant
 * hash; a false hit stores a digest of bytes the file never had, and nothing
 * downstream could tell that from a file with no duplicate.
 */
MU_TEST(test_dbfile_layout_matches_compares_every_record) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	int64_t donor = put_file(db, "/snap/a", 1, 1);
	struct extent_csum stored[2] = {
		{ .loff = 0,    .poff = 4096,  .len = 8192 },
		{ .loff = 8192, .poff = 65536, .len = 4096 },
	};
	struct fm_rec same[]  = { {0, 4096, 8192, 0}, {8192, 65536, 4096, 0} };
	struct fm_rec moved[] = { {0, 4096, 8192, 0}, {8192, 69632, 4096, 0} };
	struct fm_rec shortr[] = { {0, 4096, 8192, 0} };
	struct fm_rec longer[] = { {0, 4096, 8192, 0}, {8192, 65536, 4096, 0},
				   {12288, 73728, 4096, 0} };

	mu_check(dbfile_store_extent_hashes(db, donor, 2, stored) == 0);

	mu_check(layout_matches(db, donor, same, ARRAY_SIZE(same)) == 1);
	/* One address moved: not the same storage. */
	mu_check(layout_matches(db, donor, moved, ARRAY_SIZE(moved)) == 0);
	/* The candidate has fewer records than the donor, and more. Both
	 * directions, because a prefix match is still a miss. */
	mu_check(layout_matches(db, donor, shortr, ARRAY_SIZE(shortr)) == 0);
	mu_check(layout_matches(db, donor, longer, ARRAY_SIZE(longer)) == 0);

	/*
	 * A donor whose rows are gone - an aborted batch, a hardlink cascade -
	 * verifies as a miss by construction rather than needing a guard, which
	 * is why the in-memory map can hold only a key and a file id.
	 */
	int64_t empty = put_file(db, "/snap/b", 2, 1);

	mu_check(layout_matches(db, empty, same, ARRAY_SIZE(same)) == 0);

	/*
	 * And the case that needs saying separately: *both* sides empty. The
	 * record counts then agree at zero, so a check that only compared them
	 * would call two files with no extents a match and copy one's digest
	 * onto the other. "No records" is not evidence of identical storage,
	 * it is the absence of evidence.
	 */
	mu_check(layout_matches(db, empty, same, 0) == 0);

}

/*
 * The copy itself (#206): the destination ends up with the donor's extent rows,
 * block rows and digest. Everything downstream reads those, so a copy that
 * dropped one of the three would leave a file that looks scanned and dedupes
 * against nothing.
 */
MU_TEST(test_dbfile_copying_a_donor_brings_all_three) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	int64_t donor = put_file(db, "/snap/a", 1, 1);
	int64_t dst;
	struct block_csum blocks[2] = { { .loff = 0 }, { .loff = 4096 } };
	struct extent_csum extents[1] = { { .loff = 0, .poff = 4096, .len = 8192 } };

	mu_check(dbfile_store_block_hashes(db, donor, 2, blocks) == 0);
	mu_check(dbfile_store_extent_hashes(db, donor, 1, extents) == 0);

	/* The destination starts with no digest, the way a file does before it
	 * has been hashed. */
	dst = put_unscanned_file(db, "/snap/b", 2, 1);

	mu_check(dbfile_copy_scanned_file(db, dst, donor, 0) == 0);

	mu_check(stats_of(db).num_b_hashes == 4);	/* two each */
	mu_check(stats_of(db).num_e_hashes == 2);
	/* And the destination now has a digest, so it reads as scanned. */
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from files where digest is not null") == 2);

}

/*
 * Every field a stored row carries, read back through the change-detection
 * path the scan itself uses. The original test asserted only that a row
 * appeared, which leaves each `sqlite3_bind_*` free to write the right value
 * into the wrong column - a sweep found the bind indices in
 * dbfile_store_file_info() entirely unguarded. Distinct values throughout, so
 * a swapped pair cannot look correct.
 */
MU_TEST(test_dbfile_a_stored_file_round_trips_every_field) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(file_cleanup) struct file f = {0};
	_cleanup_(file_cleanup) struct file got = {0};
	unsigned char digest[DIGEST_LEN];
	int64_t id;

	if (file_set_filename(&f, "/tree/distinctive-name"))
		abort();
	f.ino = 111; f.subvol = 222; f.size = 333; f.mtime = 444;
	f.dedupe_seq = 5;
	id = dbfile_store_file_info(db, &f);
	mu_check(id > 0);

	/*
	 * Before the digest lands the row exists but is not a finished file -
	 * which is the whole distinction an interrupted run turns on, and the
	 * only thing that tells the two apart.
	 */
	mu_check(dbfile_describe_file(db, 111, 222, &got) == 0);
	mu_check(got.id == id && !got.digest_valid);
	file_cleanup(&got);
	memset(&got, 0, sizeof(got));

	memset(digest, 0xab, DIGEST_LEN);
	mu_check(dbfile_update_scanned_file(db, id, digest, 6, 7) == 0);

	/* Looked up by (ino, subvol), which is how the scan finds it again. */
	mu_check(dbfile_describe_file(db, 111, 222, &got) == 0);
	mu_check(got.id == id);
	mu_check(got.size == 333);
	mu_check(got.mtime == 444);
	mu_check(got.filename && !strcmp(got.filename, "/tree/distinctive-name"));
	mu_check(got.digest_valid);	/* it has been hashed all the way through */

	/* The columns describe_file does not return, and the ones only
	 * update_scanned_file writes. */
	mu_check(dbfile_query_u64(db->db, "select ino from files") == 111);
	mu_check(dbfile_query_u64(db->db, "select subvol from files") == 222);
	mu_check(dbfile_query_u64(db->db, "select dedupe_seq from files") == 5);
	mu_check(dbfile_query_u64(db->db, "select flags from files") == 6);
	mu_check(dbfile_query_u64(db->db, "select nr_extents from files") == 7);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from files "
		 "where hex(digest) = 'ABABABABABABABABABABABABABABABAB'") == 1);

	/* A file nothing knows about leaves the caller's struct alone rather
	 * than reporting someone else's row. */
	_cleanup_(file_cleanup) struct file absent = {0};

	mu_check(dbfile_describe_file(db, 999, 999, &absent) == 0);
	mu_check(absent.id == 0 && absent.size == 0 && absent.filename == NULL);
}

/*
 * Hashes carry the offsets that say where they came from, and the loaders join
 * on them. Asserting only the row *count* - which is what the first cut did -
 * leaves every bind index free: a block hash stored at the wrong loff still
 * counts as one row, and dedupe then compares the wrong parts of two files.
 */
MU_TEST(test_dbfile_hashes_round_trip_their_offsets) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	int64_t id = put_unscanned_file(db, "/tree/a", 1, 1);
	struct block_csum blocks[2] = { { .loff = 4096 }, { .loff = 8192 } };
	struct extent_csum extents[2] = {
		{ .loff = 0,    .poff = 65536, .len = 4096 },
		{ .loff = 4096, .poff = 69632, .len = 8192 },
	};

	memset(blocks[0].digest, 0x11, DIGEST_LEN);
	memset(blocks[1].digest, 0x22, DIGEST_LEN);
	memset(extents[0].digest, 0x33, DIGEST_LEN);
	memset(extents[1].digest, 0x44, DIGEST_LEN);

	mu_check(dbfile_store_block_hashes(db, id, 2, blocks) == 0);
	mu_check(dbfile_store_extent_hashes(db, id, 2, extents) == 0);

	mu_check(dbfile_query_u64(db->db,
		 "select loff from blocks order by loff limit 1") == 4096);
	mu_check(dbfile_query_u64(db->db,
		 "select loff from blocks order by loff desc limit 1") == 8192);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from blocks where fileid = (select id from files)") == 2);
	/* Paired with its offset, so a digest bound into the wrong slot shows. */
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from blocks where loff = 4096 and "
		 "hex(digest) = '11111111111111111111111111111111'") == 1);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from blocks where loff = 8192 and "
		 "hex(digest) = '22222222222222222222222222222222'") == 1);

	/* Each extent's three numbers, together: a swapped poff/len pair keeps
	 * both the row count and either column's set of values intact. */
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where loff = 0 and poff = 65536 "
		 "and len = 4096") == 1);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where loff = 4096 and poff = 69632 "
		 "and len = 8192") == 1);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where loff = 0 and "
		 "hex(digest) = '33333333333333333333333333333333'") == 1);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where loff = 4096 and "
		 "hex(digest) = '44444444444444444444444444444444'") == 1);

	/*
	 * A zero-length extent is skipped rather than stored: it names no
	 * bytes, so a later join against it would match a range that does not
	 * exist.
	 */
	struct extent_csum empty[2] = {
		{ .loff = 65536, .poff = 1, .len = 0 },
		{ .loff = 69632, .poff = 2, .len = 1 },
	};

	mu_check(dbfile_store_extent_hashes(db, id, 2, empty) == 0);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where len = 0") == 0);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where len = 1") == 1);
}

/*
 * The checkpoint reader declines everything it cannot vouch for. Reporting
 * success for a checkpoint that is absent or the wrong size hands the scan a
 * resume position built from an uninitialised buffer, and the digest that comes
 * out describes bytes no file ever held.
 */
MU_TEST(test_dbfile_load_checkpoint_declines_what_it_cannot_vouch_for) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	int64_t id = put_unscanned_file(db, "/tree/big", 1, 1);
	size_t len = running_checksum_state_size();
	_cleanup_(freep) void *state = malloc(len);
	_cleanup_(freep) void *got_file = malloc(len);
	_cleanup_(freep) void *got_ext = malloc(len);
	struct scan_checkpoint cp = mkcheckpoint(state, NULL, 4096);
	struct scan_checkpoint got = { .file_state = got_file, .ext_state = got_ext };

	/* Distinct throughout: these are five adjacent columns read by index,
	 * so two that share a value cannot tell a swapped pair apart. */
	cp.size = 123456;
	cp.mtime = 777;
	cp.ext_loff = 2048;
	cp.ext_len = 999;

	/* Nothing stored yet: not an error, but not a checkpoint either. */
	mu_check(!dbfile_load_checkpoint(db, id, &got));

	mu_check(dbfile_store_checkpoint(db, id, &cp) == 0);
	mu_check(dbfile_load_checkpoint(db, id, &got));
	mu_check(got.loff == 4096 && got.size == 123456 && got.mtime == 777);
	mu_check(got.ext_loff == 2048 && got.ext_len == 999);
	mu_check(!got.has_ext_state);	/* none was stored, so none comes back */
	/* The saved hash state itself, which is the point of the whole row. */
	mu_check(!memcmp(got_file, state, len));

	/* A file that has one tells nothing about a file that does not. */
	int64_t other = put_unscanned_file(db, "/tree/other", 2, 1);

	mu_check(!dbfile_load_checkpoint(db, other, &got));

	/* A state blob of the wrong length is refused rather than copied out
	 * of - the length is the only thing standing between a truncated row
	 * and a memcpy past the caller's buffer. */
	exec(db, "update scan_checkpoints set state = x'0011'");
	mu_check(!dbfile_load_checkpoint(db, id, &got));

	/* And once removed it is gone, so a finished file cannot resume. */
	mu_check(dbfile_store_checkpoint(db, id, &cp) == 0);
	mu_check(dbfile_load_checkpoint(db, id, &got));
	mu_check(dbfile_remove_checkpoint(db, id) == 0);
	mu_check(!dbfile_load_checkpoint(db, id, &got));
}

/* Which id the seen-oracle below claims the walk confirmed on disk. */
static int64_t seen_oracle_id;

static bool claims_seen(int64_t id)
{
	return id == seen_oracle_id;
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
 * The prune's actual contract, which the first cut only tested from one side:
 * it removes rows whose path is *gone* and keeps everything else. Testing only
 * the removal half leaves "delete what this run did not walk" passing, and that
 * is the mistake the rule exists to prevent - it would wipe a shared hashfile
 * the moment anyone scanned a subdirectory.
 *
 * Needs a real file, but any filesystem will do: the rule is a stat(), not a
 * dedupe.
 */
MU_TEST(test_dbfile_pruning_keeps_what_still_exists) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	char present[] = "/tmp/oans-prune-XXXXXX";

	mkpresent(present);
	put_file(db, present, 1, 1);
	put_file(db, "/tmp/oans-prune-definitely-not-here", 2, 1);
	mu_check(stats_of(db).num_files == 2);

	/* One gone, one still there. */
	mu_check(dbfile_prune_missing_files(db, NULL) == 1);
	mu_check(stats_of(db).num_files == 1);
	mu_check(dbfile_query_u64(db->db, "select ino from files") == 1);

	/*
	 * The seen-oracle is the scan's "I confirmed this one on disk" answer,
	 * and it must short-circuit the stat entirely - that is the whole point
	 * of it, since the common case is that nothing was deleted. Claim the
	 * missing file was seen and it survives.
	 */
	int64_t ghost = put_file(db, "/tmp/oans-prune-also-not-here", 3, 1);

	seen_oracle_id = ghost;
	mu_check(dbfile_prune_missing_files(db, claims_seen) == 0);
	mu_check(stats_of(db).num_files == 2);

	/* Withdraw the claim and it goes. */
	seen_oracle_id = 0;
	mu_check(dbfile_prune_missing_files(db, claims_seen) == 1);
	mu_check(stats_of(db).num_files == 1);

	/*
	 * ENOTDIR, the other way a path stops naming a file: a component of it
	 * is now a regular file rather than a directory. It is a separate
	 * errno from ENOENT and the check names both, so a test that only
	 * deletes files leaves half of that condition free.
	 */
	char under[sizeof(present) + 8];

	snprintf(under, sizeof(under), "%s/child", present);
	put_file(db, under, 4, 1);
	mu_check(stats_of(db).num_files == 2);
	mu_check(dbfile_prune_missing_files(db, NULL) == 1);
	mu_check(dbfile_query_u64(db->db, "select ino from files") == 1);

	/*
	 * A stat that failed for any *other* reason is not "gone", and the row
	 * has to survive: EACCES on a directory whose permissions changed, or
	 * EIO on a disk going bad, would otherwise delete the hashes for files
	 * that are still there - so the run that was meant to notice the disk
	 * is failing rebuilds the cache instead. A symlink loop stands in for
	 * that class, because it is the only one of them a test can produce
	 * without being root or breaking hardware.
	 */
	char loop[] = "/tmp/oans-prune-loop-XXXXXX";

	if (!mkdtemp(loop))
		abort();
	rmdir(loop);
	if (symlink(loop, loop))
		abort();
	put_file(db, loop, 5, 1);
	mu_check(stats_of(db).num_files == 2);
	mu_check(dbfile_prune_missing_files(db, NULL) == 0);
	mu_check(stats_of(db).num_files == 2);
	unlink(loop);

	unlink(present);
}

/*
 * More missing files than the collector's initial capacity, so the array has to
 * grow. 512 is where it starts; a growth that loses or duplicates ids deletes
 * the wrong rows, and at 8 files nothing would ever notice.
 */
MU_TEST(test_dbfile_pruning_grows_past_its_initial_capacity) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	const unsigned int n = 600;
	char name[64];

	mu_check(dbfile_begin_trans(db->db) == 0);
	for (unsigned int i = 0; i < n; i++) {
		snprintf(name, sizeof(name), "/tmp/oans-absent-%u", i);
		put_file(db, name, 1000 + i, 1);
	}
	mu_check(dbfile_commit_trans(db->db) == 0);
	mu_check(stats_of(db).num_files == n);

	mu_check(dbfile_prune_missing_files(db, NULL) == (int64_t)n);
	mu_check(stats_of(db).num_files == 0);
}

/*
 * Two of three files gone: past PRUNE_REBUILD_PCT, so the prune copies the
 * survivor out and back instead of deleting the rest row by row. The survivor
 * must come back whole - hashes, checkpoint, and its extent rows in their old
 * order, which the loaders read as the election (#279) - while nothing of the
 * gone files does, and the run must go on with the cascade back on.
 *
 * The survivor's extents are stored 8192 first, so their rowid order is not
 * the (fileid, loff, len) order an index walk would give back.
 */
MU_TEST(test_dbfile_pruning_most_files_keeps_the_survivor_whole) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) void *state = malloc(running_checksum_state_size());
	struct scan_checkpoint cp = mkcheckpoint(state, NULL, 4096);
	char present[] = "/tmp/oans-prune-XXXXXX";
	struct block_csum blocks[2] = { { .loff = 0 }, { .loff = 4096 } };
	struct extent_csum head = { .loff = 0, .poff = 8192, .len = 8192 };
	struct extent_csum tail = { .loff = 8192, .poff = 65536, .len = 8192 };

	mkpresent(present);
	int64_t g1 = put_file(db, "/tmp/oans-prune-absent-1", 1, 1);
	int64_t keep = put_file(db, present, 2, 1);
	int64_t g2 = put_file(db, "/tmp/oans-prune-absent-2", 3, 1);

	/* Interleaved, so the survivor's rows sit between gone ones. */
	mu_check(dbfile_store_extent_hashes(db, g1, 1, &head) == 0);
	mu_check(dbfile_store_extent_hashes(db, keep, 1, &tail) == 0);
	mu_check(dbfile_store_extent_hashes(db, g2, 1, &head) == 0);
	mu_check(dbfile_store_extent_hashes(db, keep, 1, &head) == 0);
	mu_check(dbfile_store_block_hashes(db, g1, 2, blocks) == 0);
	mu_check(dbfile_store_block_hashes(db, keep, 2, blocks) == 0);
	mu_check(dbfile_store_checkpoint(db, g2, &cp) == 0);
	mu_check(dbfile_store_checkpoint(db, keep, &cp) == 0);

	mu_check(dbfile_prune_missing_files(db, NULL) == 2);

	mu_check(stats_of(db).num_files == 1);
	mu_check(dbfile_query_u64(db->db, "select ino from files") == 2);
	mu_check(dbfile_query_u64(db->db, "select id from files") ==
		 (uint64_t)keep);
	mu_check(stats_of(db).num_e_hashes == 2);
	mu_check(stats_of(db).num_b_hashes == 2);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where fileid <> (select id from files)") == 0);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from blocks where fileid <> (select id from files)") == 0);
	mu_check(dbfile_query_u64(db->db,
		 "select fileid from scan_checkpoints") == (uint64_t)keep);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from scan_checkpoints") == 1);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents a, extents b "
		 "where a.loff = 8192 and b.loff = 0 and a.rowid < b.rowid") == 1);

	mu_check(dbfile_query_u64(db->db, "pragma foreign_keys") == 1);

	unlink(present);
}

/*
 * One of three files gone: below PRUNE_REBUILD_PCT, so the rows go one by one
 * and the cascade has to take the gone file's hashes with them while the
 * others keep theirs.
 */
MU_TEST(test_dbfile_pruning_a_few_files_deletes_them_with_their_hashes) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	char a[] = "/tmp/oans-prune-XXXXXX", b[] = "/tmp/oans-prune-XXXXXX";
	struct extent_csum ext = { .loff = 0, .poff = 8192, .len = 8192 };

	mkpresent(a);
	mkpresent(b);
	int64_t ka = put_file(db, a, 1, 1);
	int64_t gone = put_file(db, "/tmp/oans-prune-absent-1", 2, 1);
	int64_t kb = put_file(db, b, 3, 1);

	mu_check(dbfile_store_extent_hashes(db, ka, 1, &ext) == 0);
	mu_check(dbfile_store_extent_hashes(db, gone, 1, &ext) == 0);
	mu_check(dbfile_store_extent_hashes(db, kb, 1, &ext) == 0);

	mu_check(dbfile_prune_missing_files(db, NULL) == 1);
	mu_check(stats_of(db).num_files == 2);
	mu_check(stats_of(db).num_e_hashes == 2);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where fileid not in (select id from files)") == 0);

	unlink(a);
	unlink(b);
}

/*
 * Once a directory is known to be gone, the rest of its tree is gone without
 * a stat() each. The shortcut must not reach a directory that only looks
 * alike: here the live one's name starts with the gone one's, and it comes
 * right after, holding one file that exists and one that does not.
 */
MU_TEST(test_dbfile_pruning_a_gone_directory_takes_only_its_own_files) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	char gone[] = "/tmp/oans-prune-gone-XXXXXX";
	char here[sizeof(gone) + 8], name[sizeof(here) + 16];
	char present[sizeof(here) + 16];
	struct prune_report pr = {0};

	if (!mkdtemp(gone))
		abort();
	snprintf(here, sizeof(here), "%s-here", gone);
	if (mkdir(here, 0700) || rmdir(gone))
		abort();
	snprintf(name, sizeof(name), "%s/a", gone);
	put_file(db, name, 1, 1);
	snprintf(name, sizeof(name), "%s/sub/b", gone);
	put_file(db, name, 2, 1);
	snprintf(present, sizeof(present), "%s/cXXXXXX", here);
	mkpresent(present);
	put_file(db, present, 3, 1);
	snprintf(name, sizeof(name), "%s/d", here);
	put_file(db, name, 4, 1);

	mu_check(dbfile_prune_missing_files_report(db, NULL, &pr) == 3);
	mu_check(dbfile_query_u64(db->db, "select ino from files") == 3);
	mu_check(pr.in_gone_dirs == 2);
	mu_check(pr.gone_dir && strcmp(pr.gone_dir, gone) == 0);
	free(pr.gone_dir);

	unlink(present);
	rmdir(here);
}

/*
 * prune_by_rebuild() empties every table in prune_tables with foreign keys
 * off, so a table that references files and is missing from the list keeps
 * the gone files' rows forever. The schema is the one definition; hold the
 * list to it.
 */
MU_TEST(test_dbfile_prune_tables_are_every_child_of_files) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	uint64_t children = dbfile_query_u64(db->db,
		"select count(*) from sqlite_master m, "
		"pragma_foreign_key_list(m.name) k "
		"where m.type = 'table' and k.\"table\" = 'files'");

	mu_check(children >= 3);
	mu_check(children + 1 == ARRAY_SIZE(prune_tables));
	for (size_t t = 0; t + 1 < ARRAY_SIZE(prune_tables); t++) {
		g_autofree char *sql = g_strdup_printf(
			"select count(*) from pragma_foreign_key_list('%s') "
			"where \"table\" = 'files' and \"from\" = '%s'",
			prune_tables[t].table, prune_tables[t].fileid);

		mu_check(dbfile_query_u64(db->db, sql) == 1);
	}
	mu_check(strcmp(prune_tables[ARRAY_SIZE(prune_tables) - 1].table,
			"files") == 0);
}

/*
 * ---------------------------------------------------------------------------
 * Property-based tests. See src/proptest.h for the harness and for why the
 * seed is fixed; `OANS_PROPTEST_SEED=random ./test` goes looking for more.
 *
 * Everything below states a relationship that has to hold for *every* input,
 * rather than an input and its answer. The tests above are not redundant with
 * these and are not replaced by them: a table of cases says what a function is
 * for and reads as documentation, while a property says what must never
 * happen and reaches inputs nobody sits down and writes.
 * ---------------------------------------------------------------------------
 */

/*
 * A name as hostile as anything a scanned tree can contain: mostly ordinary
 * bytes, with C0 controls, DEL and the two-byte UTF-8 C1 encodings salted in
 * at a rate no uniform draw would reach. The 0xc2 lead byte is emitted on its
 * own often enough to land immediately before the terminator, which is the
 * case ctrl_seq_len() has to read one byte past to decide.
 */
MU_TEST(test_prop_stored_extents_come_back_where_they_were_put) {
	declare_prop(p, 300);
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();

	while (prop_next(&p)) {
		struct extent_csum ext[6];
		unsigned int n = (unsigned int)prop_range(&p, 0, ARRAY_SIZE(ext));
		uint64_t loff = 0, expect = 0;
		int64_t id = prop_donor(db, &p);
		char sql[256];

		for (unsigned int i = 0; i < n; i++) {
			ext[i].loff = loff;
			ext[i].poff = PROP_BLOCK * prop_range(&p, 100, 108);
			/* Empty about one record in five, so the skip is
			 * reached first, last and alone across the run. */
			ext[i].len = prop_chance(&p, 5)
				   ? 0 : PROP_BLOCK * prop_range(&p, 1, 3);
			memset(ext[i].digest, (int)prop_u64(&p), DIGEST_LEN);
			loff += PROP_BLOCK * prop_range(&p, 1, 4);
			if (ext[i].len)
				expect++;
		}

		if (dbfile_store_extent_hashes(db, id, n, ext))
			abort();

		for (unsigned int i = 0; i < n; i++) {
			if (!ext[i].len)
				continue;
			snprintf(sql, sizeof(sql),
				 "select count(*) from extents where "
				 "fileid = %lld and loff = %llu and "
				 "poff = %llu and len = %llu",
				 (long long)id, (unsigned long long)ext[i].loff,
				 (unsigned long long)ext[i].poff,
				 (unsigned long long)ext[i].len);
			prop_check(&p, dbfile_query_u64(db->db, sql) == 1);
		}

		snprintf(sql, sizeof(sql),
			 "select count(*) from extents where fileid = %lld",
			 (long long)id);
		prop_check(&p, dbfile_query_u64(db->db, sql) == expect);
	}
}

/*
 * ---------------------------------------------------------------------------
 * The in-memory dedupe model: filerecs, the hash tree, the results tree
 *
 * All three are pure memory - no filesystem, no btrfs, no scan - and all three
 * were at a 0% mutation kill rate before this: 502 mutants, nothing caught.
 * They are also the only callers of the vendored kernel rbtree, so generated
 * insert and *erase* orders here are what exercise that copy's rebalancing;
 * inserting and removing in one ascending sweep would only ever walk a spine.
 * ---------------------------------------------------------------------------
 */

static const char *target_of(struct dupe_extents *d)
{
	if (list_empty(&d->de_extents))
		abort();
	return list_first_entry(&d->de_extents, struct extent, e_list)
		->e_file->filename;
}

/*
 * A whole-file duplicate group loads every member of the window at poff 0.
 *
 * That zero is not incidental. GET_DUPLICATE_FILES has no fiemap to draw on,
 * so whole-file members carry no physical offset - which is exactly why they
 * skip clean_deduped() and why `--dedupe-options=only_whole_files` converged
 * while the extent path did not (#186). A loader that invented a poff here
 * would put them back on the path that failed to converge.
 */
MU_TEST(test_whole_file_dupes_load_at_poff_zero) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct results_tree res;
	struct dupe_extents *d;
	struct extent *e;
	unsigned int n = 0;

	free_all_filerecs();
	init_results_tree(&res);

	/* Three copies of one 8 KiB file, all scanned in this window. The
	 * tidiest is deliberately not the first inserted, so "target first" is
	 * a claim about the election rather than about insertion order. */
	put_dupe(db, "/tree/a", 1, 7, 8192, 1, 0, 4);
	put_dupe(db, "/tree/b", 2, 7, 8192, 1, 0, 1);
	put_dupe(db, "/tree/c", 3, 7, 8192, 1, 0, 6);
	/* A file of the same size but a different digest is not a duplicate. */
	put_dupe(db, "/tree/d", 4, 8, 8192, 1, 0, 1);
	/* ...and neither is one of the same digest at a different size. */
	put_dupe(db, "/tree/e", 5, 7, 4096, 1, 0, 1);

	mu_check(dbfile_load_same_files(db, &res, 0, 1, 0) == 0);

	mu_check(res.num_dupes == 1);
	d = only_group(&res);
	mu_check(d->de_num_dupes == 3);
	mu_check(d->de_len == 8192);
	mu_assert_string_eq("/tree/b", target_of(d));	/* ordered first */

	list_for_each_entry(e, &d->de_extents, e_list) {
		mu_check(e->e_loff == 0);
		mu_check(e->e_poff == 0);	/* no fiemap here, and #186 */
		n++;
	}
	mu_check(n == 3);

	free_results_tree(&res);
	free_all_filerecs();
}

/* Load one window over three same-size copies with the given per-file
 * (flags, nr_extents), and report which one the query elected. Names are
 * assigned in the order given, so a caller can put a low id anywhere. */
static const char *elected_target(const char *const names[3],
				  const unsigned int flags[3],
				  const unsigned int nr_extents[3])
{
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	static char winner[64];
	struct results_tree res;

	free_all_filerecs();
	init_results_tree(&res);
	for (unsigned int i = 0; i < 3; i++)
		put_dupe(db, names[i], i + 1, 7, 8192, 1, flags[i],
			 nr_extents[i]);
	if (dbfile_load_same_files(db, &res, 0, 1, 0))
		abort();
	snprintf(winner, sizeof(winner), "%s", target_of(only_group(&res)));
	free_results_tree(&res);
	free_all_filerecs();
	return winner;
}

/*
 * Which member becomes the target, one ranking level per case.
 *
 * A read-only member wins outright: the kernel will not write into one, so it
 * has to be the source rather than a destination (#172). Below that the
 * least-fragmented member wins, because every copy inherits the target's
 * fragmentation. Both are read from columns fixed at scan time rather than
 * probed live, so every generation window reaches the same answer (#197).
 */
MU_TEST(test_the_whole_file_target_prefers_readonly_then_fewest_extents) {
	static const char *const abc[3] = { "/tree/a", "/tree/b", "/tree/c" };
	/* Ids ascend with position, so putting z first gives it the lowest. */
	static const char *const zyx[3] = { "/tree/z", "/tree/y", "/tree/x" };
	static const unsigned int none[3] = { 0, 0, 0 };

	/* Fewest extents wins, and the winner is neither first nor lowest id. */
	{
		static const unsigned int nr[3] = { 9, 2, 5 };

		mu_assert_string_eq("/tree/b", elected_target(abc, none, nr));
	}

	/* A read-only member wins even when it is both later and worse. */
	{
		static const unsigned int ro[3] = { 0, 0, FILE_RO_SUBVOL };
		static const unsigned int nr[3] = { 1, 3, 9 };

		mu_assert_string_eq("/tree/c", elected_target(abc, ro, nr));
	}

	/*
	 * Everything else equal, the lowest id breaks the tie - and the names
	 * descend while the ids ascend, so an ordering that fell back to the
	 * filename, or to no tie-break at all, would answer differently.
	 */
	{
		static const unsigned int nr[3] = { 4, 4, 4 };

		mu_assert_string_eq("/tree/z", elected_target(zyx, none, nr));
	}
}

/*
 * #197 itself: two overlapping generation windows must elect the *same*
 * target, and the election ranges over every member of the group rather than
 * the window's.
 *
 * The fixture is built so that weaker elections give different answers. The
 * winner (`old2`) is neither the lowest id nor a member of either window, so
 * an election reduced to min(id) - roughly the pre-#197 behaviour - answers
 * `old1`, and a window-local one answers a member of the window. A fixture
 * whose winner happened to be lowest-id *and* tidiest *and* oldest would pass
 * against all three, which is what the first draft of this test did.
 */
MU_TEST(test_every_window_elects_the_same_whole_file_target) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct results_tree first, second;
	const char *t1, *t2;

	free_all_filerecs();

	/* id 1 is old and ragged; id 2 is old and tidiest - the winner. */
	put_dupe(db, "/tree/old1", 1, 7, 8192, 1, 0, 6);
	put_dupe(db, "/tree/old2", 2, 7, 8192, 1, 0, 1);
	put_dupe(db, "/tree/mid", 3, 7, 8192, 2, 0, 5);
	put_dupe(db, "/tree/new", 4, 7, 8192, 3, 0, 4);

	init_results_tree(&first);
	mu_check(dbfile_load_same_files(db, &first, 1, 2, 1) == 0);
	t1 = target_of(only_group(&first));

	init_results_tree(&second);
	mu_check(dbfile_load_same_files(db, &second, 2, 3, 1) == 0);
	t2 = target_of(only_group(&second));

	/*
	 * These two are the #197 guard in full: target_of() is
	 * list_first_entry(), so naming the same file from both windows says
	 * the query ranked the whole group and the loader preserved that order.
	 * There is no separate flag to check - there was one, and it had no
	 * reader (#237).
	 */
	mu_assert_string_eq("/tree/old2", t1);
	mu_assert_string_eq("/tree/old2", t2);

	/* Each window loads its own new member plus that target, and nothing
	 * else: two members, not four. */
	mu_check(only_group(&first)->de_num_dupes == 2);
	mu_check(only_group(&second)->de_num_dupes == 2);

	free_results_tree(&first);
	free_results_tree(&second);
	free_all_filerecs();
}

/*
 * An inlined file is not a group member, not a target, and never becomes a
 * filerec at all. oans stores no extents for one and the kernel will not
 * deduplicate it, so a group formed around one is work that can only fail.
 */
MU_TEST(test_an_inlined_file_is_never_loaded_as_a_duplicate) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct results_tree res;
	struct dupe_extents *d;
	struct extent *e;
	unsigned char solo[DIGEST_LEN];
	int64_t inlined;

	free_all_filerecs();
	init_results_tree(&res);
	digest_of(solo, 9);

	/* Two real copies and one inlined, all the same digest and size. */
	put_dupe(db, "/tree/a", 1, 7, 8192, 1, 0, 1);
	put_dupe(db, "/tree/b", 2, 7, 8192, 1, 0, 1);
	inlined = put_dupe(db, "/tree/inline", 3, 7, 8192, 1, FILE_INLINED, 0);

	/*
	 * And a pair that is a pair *only* because of the inlined file. The
	 * group must not exist at all: excluding the inlined file from the
	 * membership but not from the count leaves a group of one real copy,
	 * which has nothing to be deduplicated against and whose work figure
	 * is zero. A fixture with two real copies cannot see that, because the
	 * group qualifies on them alone.
	 */
	put_dupe(db, "/tree/solo", 4, 9, 4096, 1, 0, 1);
	put_dupe(db, "/tree/solo-inl", 5, 9, 4096, 1, FILE_INLINED, 0);

	mu_check(dbfile_load_same_files(db, &res, 0, 1, 0) == 0);

	mu_check(res.num_dupes == 1);		/* the digest-7 group, only */
	mu_check(find_dupe_extents(&res, solo, 4096) == NULL);

	d = only_group(&res);
	mu_check(d->de_num_dupes == 2);
	list_for_each_entry(e, &d->de_extents, e_list)
		mu_check(strcmp(e->e_file->filename, "/tree/inline") != 0);

	/* Not merely absent from the group - never constructed. The loader
	 * creates a filerec per row it accepts, so this is an assertion about
	 * code that ran rather than about rows the query withheld. */
	mu_check(filerec_find(inlined) == NULL);

	free_results_tree(&res);
	free_all_filerecs();
}

/*
 * dbfile_load_one_filerec() answers "no such file" with success and a NULL
 * out-parameter, not an error. The dedupe phase calls it for ids it read from
 * rows that may since have been pruned, so a missing file is ordinary; a
 * loader returning an error there would abort a whole batch over a file
 * somebody deleted mid-run.
 */
MU_TEST(test_loading_one_filerec_treats_a_missing_id_as_success) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct filerec *f = NULL;
	int64_t id;

	free_all_filerecs();
	id = put_dupe(db, "/tree/only", 1, 7, 12288, 1, 0, 1);

	mu_check(dbfile_load_one_filerec(db, id, &f) == 0);
	mu_check(f != NULL);
	mu_assert_string_eq("/tree/only", f->filename);
	mu_check(f->fileid == id);
	mu_check(f->size == 12288);		/* the row's size, not a default */

	/* Absent: success, and the caller's pointer cleared rather than left
	 * holding whatever it had. */
	f = (struct filerec *)(uintptr_t)0x1;
	mu_check(dbfile_load_one_filerec(db, id + 999, &f) == 0);
	mu_check(f == NULL);

	free_all_filerecs();
}

/*
 * Block hashes load into a hash tree, and each file's blocks walk out of it
 * in offset order.
 *
 * find_dupes steps through a file's blocks with rb_next() on its block_tree
 * expecting increasing offsets. GET_DUPLICATE_BLOCKS orders a file's rows by
 * rowid, which is the order they were stored in, not by offset - so rows
 * genuinely arrive jumbled, and the offset-keyed tree is what orders them.
 */
MU_TEST(test_block_hashes_load_into_the_tree_in_offset_order) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct hash_tree tree;
	unsigned char dg[DIGEST_LEN];
	struct block_csum blocks[3];
	struct dupe_blocks_list *dl;
	struct file_block *blk;
	struct filerec *seen[2] = {NULL, NULL};
	unsigned int nfiles = 0;
	int64_t a, b;

	free_all_filerecs();
	init_hash_tree(&tree);
	digest_of(dg, 3);

	a = put_dupe(db, "/tree/a", 1, 7, 12288, 1, 0, 1);
	b = put_dupe(db, "/tree/b", 2, 8, 12288, 1, 0, 1);

	/* Deliberately not ascending. */
	blocks[0].loff = 8192;
	blocks[1].loff = 0;
	blocks[2].loff = 4096;
	for (unsigned int i = 0; i < 3; i++)
		memcpy(blocks[i].digest, dg, DIGEST_LEN);
	mu_check(dbfile_store_block_hashes(db, a, 3, blocks) == 0);
	mu_check(dbfile_store_block_hashes(db, b, 3, blocks) == 0);

	mu_check(dbfile_load_block_hashes(db, &tree, 0, 1) == 0);

	mu_check(tree.num_blocks == 6);
	mu_check(tree.num_hashes == 1);
	dl = find_block_list(&tree, dg);
	mu_check(dl != NULL);
	mu_check(dl->dl_num_elem == 6);

	list_for_each_entry(blk, &dl->dl_list, b_list) {
		if (blk->b_file == seen[0] || blk->b_file == seen[1])
			continue;
		mu_check(nfiles < 2);
		seen[nfiles++] = blk->b_file;
	}
	mu_check(nfiles == 2);

	/* Both files present, each holding exactly 0, 4096, 8192 in order. */
	for (unsigned int f = 0; f < 2; f++) {
		struct rb_node *n;
		unsigned int i = 0;

		for (n = rb_first(&seen[f]->block_tree); n; n = rb_next(n)) {
			blk = rb_entry(n, struct file_block, b_file_next);
			mu_check(blk->b_loff == i * 4096);
			mu_check(blk->b_parent == dl);
			i++;
		}
		mu_check(i == 3);
	}

	free_hash_tree(&tree);
	free_all_filerecs();
}

/*
 * Extent hashes load as a group per (digest, length), carrying the physical
 * offset the scan recorded - which is what the extent path needs and the
 * whole-file path deliberately lacks.
 *
 * A group needs two members: one extent with a digest nothing else shares is
 * not a duplicate of anything, and loading it would put a group into the tree
 * that the worker can only throw away.
 */
MU_TEST(test_extent_hashes_load_as_groups_carrying_their_offsets) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct results_tree res;
	struct dupe_extents *d;
	struct extent *e;
	unsigned char shared[DIGEST_LEN], lonely[DIGEST_LEN];
	struct extent_csum ea[2], eb[1];
	int64_t a, b;
	unsigned int seen = 0;

	free_all_filerecs();
	init_results_tree(&res);
	digest_of(shared, 4);
	digest_of(lonely, 5);

	a = put_dupe(db, "/tree/a", 1, 7, 65536, 1, 0, 2);
	b = put_dupe(db, "/tree/b", 2, 8, 65536, 1, 0, 2);

	/* One extent shared between the files, one only file a has. */
	ea[0].loff = 0;
	ea[0].poff = 4096;
	ea[0].len = 4096;
	memcpy(ea[0].digest, shared, DIGEST_LEN);
	ea[1].loff = 4096;
	ea[1].poff = 8192;
	ea[1].len = 4096;
	memcpy(ea[1].digest, lonely, DIGEST_LEN);
	eb[0].loff = 16384;
	eb[0].poff = 65536;
	eb[0].len = 4096;
	memcpy(eb[0].digest, shared, DIGEST_LEN);

	mu_check(dbfile_store_extent_hashes(db, a, 2, ea) == 0);
	mu_check(dbfile_store_extent_hashes(db, b, 1, eb) == 0);

	mu_check(dbfile_load_extent_hashes(db, &res, 0, 1) == 0);

	/* Only the shared digest makes a group. */
	mu_check(res.num_extents == 2);
	d = only_group(&res);
	mu_check(d->de_len == 4096);
	mu_check(!memcmp(d->de_hash, shared, DIGEST_LEN));

	/* Each member keeps the physical offset its row recorded - the extent
	 * path reads it to decide what is already shared. */
	list_for_each_entry(e, &d->de_extents, e_list) {
		if (e->e_loff == 0)
			mu_check(e->e_poff == 4096);
		else if (e->e_loff == 16384)
			mu_check(e->e_poff == 65536);
		else
			mu_fail("an extent at an offset nobody stored");
		seen++;
	}
	mu_check(seen == 2);

	free_results_tree(&res);
	free_all_filerecs();
}

/*
 * A pass loads a group when it has two members in the pass, or one member in
 * the pass and one from an earlier pass (#260). The loaders look for the older
 * member in a separate probe, so the second case is a branch of its own.
 *
 * The fixture spans three generations and loads the window (1, 2]:
 *   - `span`: an older member (generation 1) and a new one (generation 2).
 *     It must load, as the new member plus the older one as its target.
 *   - `later`: one new member (generation 2) and one from generation 3, after
 *     the window. It must not load: a member the pass has not reached yet is
 *     not a member, and counting it would load a group of one.
 *
 * The new member is stored before the older one, so it has the lower id. A
 * resumed file (#159) is like that: it keeps its row and gets this run's
 * generation. So only the loader's own ordering, not the id order, can put
 * the older member first.
 *
 * Rows use their own inodes and digests and are deleted at the end: every
 * memdb() handle is the same database, so they would otherwise be seen by the
 * tests that run after this one.
 */
static void span_fixture(struct dbhandle *db, int64_t id[3])
{
	id[1] = put_dupe(db, "/span/new", 62, 62, 65536, 2, 0, 2);
	id[0] = put_dupe(db, "/span/old", 61, 61, 65536, 1, 0, 2);
	id[2] = put_dupe(db, "/span/later", 63, 63, 65536, 3, 0, 1);
}

static void span_cleanup(struct dbhandle *db)
{
	exec(db, "delete from files where filename like '/span/%'"); /* hashes cascade */
}

MU_TEST(test_block_groups_spanning_passes_load_with_their_older_member) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct hash_tree tree;
	unsigned char span[DIGEST_LEN], later[DIGEST_LEN];
	struct block_csum blk;
	struct dupe_blocks_list *dl;
	struct file_block *blk_in;
	bool saw_old = false, saw_new = false;
	int64_t id[3];

	free_all_filerecs();
	init_hash_tree(&tree);
	digest_of(span, 64);
	digest_of(later, 65);
	span_fixture(db, id);

	blk.loff = 0;
	memcpy(blk.digest, span, DIGEST_LEN);
	mu_check(dbfile_store_block_hashes(db, id[0], 1, &blk) == 0);
	mu_check(dbfile_store_block_hashes(db, id[1], 1, &blk) == 0);
	blk.loff = 4096;
	memcpy(blk.digest, later, DIGEST_LEN);
	mu_check(dbfile_store_block_hashes(db, id[1], 1, &blk) == 0);
	mu_check(dbfile_store_block_hashes(db, id[2], 1, &blk) == 0);

	mu_check(dbfile_load_block_hashes(db, &tree, 1, 2) == 0);

	dl = find_block_list(&tree, span);
	mu_check(dl != NULL);
	mu_check(dl->dl_num_elem == 2);
	list_for_each_entry(blk_in, &dl->dl_list, b_list) {
		saw_old |= strcmp(blk_in->b_file->filename, "/span/old") == 0;
		saw_new |= strcmp(blk_in->b_file->filename, "/span/new") == 0;
	}
	mu_check(saw_old && saw_new);
	mu_check(find_block_list(&tree, later) == NULL);

	free_hash_tree(&tree);
	free_all_filerecs();
	span_cleanup(db);
}

/*
 * #272: a copy that arrives in a later run and outranks every older one - fewer
 * extents, or read-only - wins the election, which ranges over every member
 * (#197). The older copies were deduped onto the *previous* target in an
 * earlier run, so the window holding the new target has to load them too, or
 * nothing ever moves them: they were loaded as nothing but the new target, a
 * group of one, and the next run had nothing new to load at all.
 *
 * Each case is one group with its own generations; the dedupe phase starts at
 * `phase`, so members at or below it are from an earlier run.
 */
struct t272 { const char *name; unsigned int seq, flags, nr; };

static void t272_put(struct dbhandle *db, const struct t272 *f, unsigned int n)
{
	free_all_filerecs();
	for (unsigned int i = 0; i < n; i++)
		put_dupe(db, f[i].name, 720 + i, 272, 8192, f[i].seq,
			 f[i].flags, f[i].nr);
}

/* The window's group, as "target:member,member,..." in load order. */
static const char *t272_load(struct dbhandle *db, unsigned int lo,
			     unsigned int hi, unsigned int phase)
{
	static char out[256];
	struct results_tree res;
	struct extent *e;
	size_t len = 0;

	init_results_tree(&res);
	if (dbfile_load_same_files(db, &res, lo, hi, phase))
		abort();
	out[0] = 0;
	if (res.num_dupes) {
		list_for_each_entry(e, &only_group(&res)->de_extents, e_list)
			len += snprintf(out + len, sizeof(out) - len, "%s%s",
					len ? "," : "", e->e_file->filename + 6);
	}
	free_results_tree(&res);
	free_all_filerecs();
	return out;
}

static uint64_t t272_work(struct dbhandle *db, unsigned int phase)
{
	uint64_t groups, bytes;

	dbfile_count_dupe_work(db, phase, true, &groups, &bytes);
	return bytes / 8192;			/* in copies */
}

MU_TEST(test_a_new_whole_file_target_takes_the_older_copies_with_it) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();

	/* Fewer extents: c arrives in one piece, a and b were fragmented. */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 610, 0, 3 }, { "/t272/b", 610, 0, 3 },
			{ "/t272/c", 611, 0, 1 },
		};

		t272_put(db, f, 3);
		mu_assert_string_eq("c,a,b", t272_load(db, 610, 611, 610));
		mu_check(t272_work(db, 610) == 2);
		/* The next run has nothing new, and nothing is left behind. */
		mu_assert_string_eq("", t272_load(db, 611, 612, 611));
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/* Read-only: a new snapshot outranks writable older copies (#172). */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 620, 0, 1 }, { "/t272/b", 620, 0, 1 },
			{ "/t272/c", 621, FILE_RO_SUBVOL, 4 },
		};

		t272_put(db, f, 3);
		mu_assert_string_eq("c,a,b", t272_load(db, 620, 621, 620));
		mu_check(t272_work(db, 620) == 2);
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/* The control: an older copy stays the target, and only c moves. */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 630, 0, 1 }, { "/t272/b", 630, 0, 1 },
			{ "/t272/c", 631, 0, 3 },
		};

		t272_put(db, f, 3);
		mu_assert_string_eq("a,c", t272_load(db, 630, 631, 630));
		mu_check(t272_work(db, 630) == 1);
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/*
	 * Two windows in one run, the target in the second. The first window
	 * already moves d onto c - every window elects c - so the second loads
	 * the older copies and not d, and the work adds up across the windows:
	 * one copy, then two.
	 */
	{
		static const struct t272 f[] = {
			{ "/t272/a", 640, 0, 3 }, { "/t272/b", 640, 0, 3 },
			{ "/t272/d", 641, 0, 5 }, { "/t272/c", 642, 0, 1 },
		};

		t272_put(db, f, 4);
		mu_assert_string_eq("c,d", t272_load(db, 640, 641, 640));
		mu_assert_string_eq("c,a,b", t272_load(db, 641, 642, 640));
		mu_check(t272_work(db, 640) == 3);
		exec(db, "delete from files where filename like '/t272/%'");
	}

	/*
	 * The same inside one run, even a first one: d is alone in its window
	 * and the target comes later. The group used to count only members up
	 * to the window's end, so d's window saw a group of one and skipped it,
	 * and c's window did not load d either - d was never deduped. On a
	 * synthetic 600k-file hashfile that was 27% of the duplicate bytes of
	 * a first scan.
	 */
	{
		static const struct t272 f[] = {
			{ "/t272/d", 651, 0, 5 }, { "/t272/c", 652, 0, 1 },
		};

		t272_put(db, f, 2);
		mu_assert_string_eq("c,d", t272_load(db, 650, 651, 650));
		/*
		 * d moved already, so c's window has nothing to move onto it
		 * and loads nothing: it used to load c alone, a group of one
		 * that push_results() skipped with a line on every run.
		 */
		mu_assert_string_eq("", t272_load(db, 651, 652, 650));
		mu_check(t272_work(db, 650) == 1);
		exec(db, "delete from files where filename like '/t272/%'");
	}
}

/*
 * #279: every window must take the same member of an extent group first, as
 * #199 made every window do for whole files. The first window took the lowest
 * file id and every later one the older copy with the lowest rowid, and rowids
 * follow hashing order, not listing order. With two batches in flight, a later
 * window could then dedupe onto a copy the earlier one was still moving.
 *
 * The key both use now is (generation, file id, rowid): the first window's
 * target is the earliest generation's, and a later window finds it among the
 * older copies. Each case stores rows in an order that makes the weaker keys
 * disagree.
 */
static const char *extent_target(struct dbhandle *db, unsigned int lo,
				 unsigned int hi, unsigned char *digest)
{
	static char out[64];
	struct results_tree res;
	struct dupe_extents *d;

	free_all_filerecs();
	init_results_tree(&res);
	if (dbfile_load_extent_hashes(db, &res, lo, hi))
		abort();
	d = find_dupe_extents(&res, digest, 4096);
	snprintf(out, sizeof(out), "%s", d ? target_of(d) + 6 : "");
	free_results_tree(&res);
	free_all_filerecs();
	return out;
}

static int64_t t279_put(struct dbhandle *db, const char *name, unsigned int n,
			unsigned int seq)
{
	/* A whole-file digest of its own, so no file is a whole-file dup. */
	return put_dupe(db, name, 790 + n, 790 + n, 65536, seq, 0, 1);
}

static void t279_extent(struct dbhandle *db, int64_t id,
			const unsigned char *digest)
{
	struct extent_csum e = { .loff = 0, .poff = 4096 * (uint64_t)id,
				 .len = 4096 };

	memcpy(e.digest, digest, DIGEST_LEN);
	if (dbfile_store_extent_hashes(db, id, 1, &e))
		abort();
}

MU_TEST(test_every_window_takes_the_same_extent_target) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	unsigned char dg[DIGEST_LEN];
	int64_t x, y, z;

	digest_of(dg, 279);

	/*
	 * x and y share the first window; x has the lower id, y was hashed
	 * first and so has the lower rowid. The issue's reproduction.
	 */
	x = t279_put(db, "/t279/x", 0, 650);
	y = t279_put(db, "/t279/y", 1, 650);
	z = t279_put(db, "/t279/z", 2, 651);
	t279_extent(db, y, dg);
	t279_extent(db, x, dg);
	t279_extent(db, z, dg);
	mu_assert_string_eq("x", extent_target(db, 649, 650, dg));
	mu_assert_string_eq("x", extent_target(db, 650, 651, dg));
	exec(db, "delete from files where filename like '/t279/%'");

	/*
	 * m arrives a generation after t but has the lower id, as a resumed
	 * file does (#159), and the lower rowid. The window after m's must
	 * still take t: m was being moved onto it.
	 */
	y = t279_put(db, "/t279/m", 3, 661);
	x = t279_put(db, "/t279/t", 4, 660);
	z = t279_put(db, "/t279/n", 5, 662);
	t279_extent(db, y, dg);
	t279_extent(db, x, dg);
	t279_extent(db, z, dg);
	mu_assert_string_eq("t", extent_target(db, 660, 661, dg));
	mu_assert_string_eq("t", extent_target(db, 661, 662, dg));

	/* One window over both generations takes t first as well. */
	mu_assert_string_eq("t", extent_target(db, 659, 662, dg));
	exec(db, "delete from files where filename like '/t279/%'");
}

/*
 * The extent loader also has to skip whole-file duplicates when it looks for
 * the older member: the whole-file pass deletes their extent rows, and may be
 * doing so while this load runs. So the fixture adds an older whole-file pair
 * whose extents carry both digests and are stored first, with the lowest
 * rowids. Taken as the older member, it would become the target of `span` and
 * would make `later` a group of two.
 */
MU_TEST(test_extent_groups_spanning_passes_load_with_their_older_member) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct results_tree res;
	unsigned char span[DIGEST_LEN], later[DIGEST_LEN];
	struct extent_csum ext, whole[2];
	struct dupe_extents *d;
	int64_t id[3];

	free_all_filerecs();
	init_results_tree(&res);
	digest_of(span, 66);
	digest_of(later, 67);

	whole[0] = (struct extent_csum){ .loff = 0, .poff = 20480, .len = 4096 };
	memcpy(whole[0].digest, span, DIGEST_LEN);
	whole[1] = (struct extent_csum){ .loff = 4096, .poff = 24576, .len = 4096 };
	memcpy(whole[1].digest, later, DIGEST_LEN);
	for (unsigned int i = 0; i < 2; i++) {
		int64_t w = put_dupe(db, i ? "/span/whole2" : "/span/whole1",
				     68 + i, 68, 65536, 1, 0, 2);

		mu_check(dbfile_store_extent_hashes(db, w, 2, whole) == 0);
	}
	span_fixture(db, id);

	ext.loff = 0;
	ext.poff = 4096;
	ext.len = 4096;
	memcpy(ext.digest, span, DIGEST_LEN);
	mu_check(dbfile_store_extent_hashes(db, id[0], 1, &ext) == 0);
	ext.poff = 8192;
	mu_check(dbfile_store_extent_hashes(db, id[1], 1, &ext) == 0);
	ext.loff = 4096;
	ext.poff = 12288;
	memcpy(ext.digest, later, DIGEST_LEN);
	mu_check(dbfile_store_extent_hashes(db, id[1], 1, &ext) == 0);
	ext.loff = 0;
	ext.poff = 16384;
	mu_check(dbfile_store_extent_hashes(db, id[2], 1, &ext) == 0);

	mu_check(dbfile_load_extent_hashes(db, &res, 1, 2) == 0);

	mu_check(find_dupe_extents(&res, later, 4096) == NULL);
	d = find_dupe_extents(&res, span, 4096);
	mu_check(d != NULL);
	mu_check(d->de_num_dupes == 2);
	/* The older member is loaded first, so it is the target. */
	mu_assert_string_eq("/span/old", target_of(d));

	free_results_tree(&res);
	free_all_filerecs();
	span_cleanup(db);
}

/*
 * The progress pre-analysis (dbfile_count_dupe_work) counts the groups this run
 * touches and the bytes it will compare, the way the dedupe does them: with an
 * older member, every new member is deduped against it; without, one new
 * member becomes the target and the rest are deduped.
 *
 * Every group in the fixture has its own size or length, so the byte total says
 * which groups were counted and how. Generation 90 is old, 91 is new; other
 * tests' rows sit in lower generations, so with seq_lo = 90 only this fixture
 * can be counted.
 *
 *   whole files                                         counted as
 *   W1  one old, one new                     1000 B     1 copy
 *   W2  two new, plus an inlined new one    20000 B     1 copy
 *   W3  two old                            300000 B     -
 *   W4  one old, two new                  4000000 B     2 copies
 *   W5  one new, alone                   50000000 B     -
 *   W6  an inlined old one, one new     600000000 B     -
 *
 *   extents (the files below are not whole-file duplicates, except where said)
 *   E1  one old, one new                     4096 B     1 copy
 *   E2  two new                              8192 B     1 copy
 *   E3  old one in W3, one new              16384 B     - (W3 is a whole-file group)
 *   E4  one old, new one in W2              32768 B     - (W2 is a whole-file group)
 *   E5  one old, two new                   131072 B     2 copies
 *
 * W4 and E5 are what separate "has an older member" from "does not": the same
 * group without the older member would count one copy fewer. W6 and E3/E4 are
 * the members that must not count as members at all.
 */
struct work_file {
	const char *name;
	unsigned int dg, seq, flags;
	uint64_t size;
	unsigned int ext_dg;	/* 0: no extent row */
	uint64_t ext_len;
};

static const struct work_file work_fixture[] = {
	{ "/work/w1a", 301, 90, 0, 1000,      0, 0 },
	{ "/work/w1b", 301, 91, 0, 1000,      0, 0 },
	{ "/work/w2a", 302, 91, 0, 20000,     0, 0 },
	{ "/work/w2b", 302, 91, 0, 20000,     314, 32768 },	/* E4, new side */
	{ "/work/w2c", 302, 91, FILE_INLINED, 20000, 0, 0 },
	{ "/work/w3a", 303, 90, 0, 300000,    313, 16384 },	/* E3, old side */
	{ "/work/w3b", 303, 90, 0, 300000,    0, 0 },
	{ "/work/w4a", 304, 90, 0, 4000000,   0, 0 },
	{ "/work/w4b", 304, 91, 0, 4000000,   0, 0 },
	{ "/work/w4c", 304, 91, 0, 4000000,   0, 0 },
	{ "/work/w5",  305, 91, 0, 50000000,  0, 0 },
	{ "/work/w6a", 306, 90, FILE_INLINED, 600000000, 0, 0 },
	{ "/work/w6b", 306, 91, 0, 600000000, 0, 0 },
	/* Extent-only files, each with a whole-file digest of its own. */
	{ "/work/e1a", 321, 90, 0, 65536, 311, 4096 },
	{ "/work/e1b", 322, 91, 0, 65536, 311, 4096 },
	{ "/work/e2a", 323, 91, 0, 65536, 312, 8192 },
	{ "/work/e2b", 324, 91, 0, 65536, 312, 8192 },
	{ "/work/e3",  325, 91, 0, 65536, 313, 16384 },
	{ "/work/e4",  326, 90, 0, 65536, 314, 32768 },
	{ "/work/e5a", 327, 90, 0, 65536, 315, 131072 },
	{ "/work/e5b", 328, 91, 0, 65536, 315, 131072 },
	{ "/work/e5c", 329, 91, 0, 65536, 315, 131072 },
};

static void work_put(struct dbhandle *db)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(work_fixture); i++) {
		const struct work_file *w = &work_fixture[i];
		int64_t id = put_dupe(db, w->name, 300 + i, w->dg, w->size,
				      w->seq, w->flags, 1);
		struct extent_csum ext = { .loff = 0, .poff = 4096 * (i + 1),
					   .len = w->ext_len };

		if (!w->ext_dg)
			continue;
		digest_of(ext.digest, w->ext_dg);
		if (dbfile_store_extent_hashes(db, id, 1, &ext))
			abort();
	}
}

static void work_cleanup(struct dbhandle *db)
{
	exec(db, "delete from files where filename like '/work/%'"); /* hashes cascade */
}

MU_TEST(test_the_work_estimate_counts_only_groups_with_a_new_member) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	uint64_t groups, bytes;

	work_put(db);

	dbfile_count_dupe_work(db, 90, true, &groups, &bytes);
	mu_check(groups == 3);				/* W1, W2, W4 */
	mu_check(bytes == 1000 + 20000 + 2 * 4000000);

	dbfile_count_dupe_work(db, 90, false, &groups, &bytes);
	mu_check(groups == 3);				/* the larger of 3 and 3 */
	mu_check(bytes == 1000 + 20000 + 2 * 4000000	/* whole files */
			  + 4096 + 8192 + 2 * 131072);	/* E1, E2, E5 */

	work_cleanup(db);
}

/*
 * The first scan (seq_lo = 0) counts every group, with its own form of the
 * query (#270): no window, no older member to ask for. Everything is new, so a
 * group of n members is n - 1 copies.
 *
 * Other tests' rows count here too, so this measures what the fixture adds:
 * its digests are its own, so it forms no group with them.
 */
MU_TEST(test_the_first_scan_work_estimate_counts_every_group) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	uint64_t fg0, fb0, g0, b0, fg1, fb1, g1, b1;

	dbfile_count_dupe_work(db, 0, true, &fg0, &fb0);
	dbfile_count_dupe_work(db, 0, false, &g0, &b0);
	work_put(db);
	dbfile_count_dupe_work(db, 0, true, &fg1, &fb1);
	dbfile_count_dupe_work(db, 0, false, &g1, &b1);
	work_cleanup(db);

	/* W1, W2, W3 and W4 (W5 is alone, W6 has one member that counts). */
	mu_check(fg1 - fg0 == 4);
	mu_check(fb1 - fb0 == 1000 + 20000 + 300000 + 2 * 4000000);
	/* E1, E2 and E5; E3 and E4 each lose their whole-file member. */
	mu_check((b1 - fb1) - (b0 - fb0) == 4096 + 8192 + 2 * 131072);
}

/*
 * The extents of one file that nothing else in the hashfile shares.
 *
 * `--dedupe-options=partial` asks this for each file, then searches those
 * extents block by block for matches the extent-level pass could not see. So
 * an extent wrongly included is work the search can only waste, and one
 * wrongly excluded is a duplicate nobody ever finds - and neither shows up
 * anywhere, since both produce a run that exits 0 having deduplicated slightly
 * less than it could.
 *
 * The uniqueness test is over the *whole* extents table, not the file: an
 * extent shared with any other file, including one outside this run's windows,
 * is not a candidate.
 */
MU_TEST(test_nondupe_extents_are_the_ones_nothing_else_shares) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) struct file_extent *got = NULL;
	struct filerec *f;
	unsigned char uniq[DIGEST_LEN], shared[DIGEST_LEN];
	struct extent_csum mine[3], theirs[1];
	unsigned int n = 99;
	int64_t a, b;

	free_all_filerecs();
	a = put_dupe(db, "/tree/a", 1, 7, 65536, 1, 0, 3);
	b = put_dupe(db, "/tree/b", 2, 8, 65536, 1, 0, 1);
	f = filerec_new("/tree/a", a, 65536);
	if (!f)
		abort();
	digest_of(uniq, 11);
	digest_of(shared, 12);

	/* Two of a's extents are unique; the middle one is also in b. */
	mine[0].loff = 0;      mine[0].poff = 4096;  mine[0].len = 4096;
	memcpy(mine[0].digest, uniq, DIGEST_LEN);
	mine[1].loff = 4096;   mine[1].poff = 8192;  mine[1].len = 4096;
	memcpy(mine[1].digest, shared, DIGEST_LEN);
	mine[2].loff = 8192;   mine[2].poff = 16384; mine[2].len = 8192;
	digest_of(mine[2].digest, 13);
	theirs[0].loff = 0;    theirs[0].poff = 32768; theirs[0].len = 4096;
	memcpy(theirs[0].digest, shared, DIGEST_LEN);

	mu_check(dbfile_store_extent_hashes(db, a, 3, mine) == 0);
	mu_check(dbfile_store_extent_hashes(db, b, 1, theirs) == 0);

	mu_check(dbfile_load_nondupe_file_extents(db, f, &got, &n) == 0);
	mu_check(n == 2);		/* the shared one is not a candidate */
	mu_check(got != NULL);

	/* All three columns, paired - a loader reading len where poff is
	 * returns the right number of extents describing the wrong bytes. */
	mu_check(got[0].loff == 0 && got[0].poff == 4096 && got[0].len == 4096);
	mu_check(got[1].loff == 8192 && got[1].poff == 16384 && got[1].len == 8192);

	free_all_filerecs();
}

/*
 * More extents than the array starts with, so the geometric growth runs.
 *
 * It begins at 16 and doubles, and the count is the only thing that says how
 * much of the buffer is live - so a growth that loses the tail, or an index
 * that runs past it, is invisible below 17 extents. Deliberately just over two
 * doublings.
 */
MU_TEST(test_nondupe_extents_grow_past_the_initial_capacity) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) struct file_extent *got = NULL;
	struct filerec *f;
	struct extent_csum ext[40];
	unsigned int n = 0;
	int64_t a;

	free_all_filerecs();
	a = put_dupe(db, "/tree/a", 1, 7, 1u << 20, 1, 0, 40);
	f = filerec_new("/tree/a", a, 1u << 20);
	if (!f)
		abort();

	for (unsigned int i = 0; i < ARRAY_SIZE(ext); i++) {
		ext[i].loff = i * 4096;
		ext[i].poff = (i + 100) * 4096;
		ext[i].len = 4096;
		digest_of(ext[i].digest, 100 + i);	/* all distinct */
	}
	mu_check(dbfile_store_extent_hashes(db, a, ARRAY_SIZE(ext), ext) == 0);

	mu_check(dbfile_load_nondupe_file_extents(db, f, &got, &n) == 0);
	mu_check(n == ARRAY_SIZE(ext));

	/* Every one of them, at its own offsets: a lost tail would still leave
	 * a plausible array of a plausible length. */
	for (unsigned int i = 0; i < n; i++) {
		mu_check(got[i].loff == i * 4096);
		mu_check(got[i].poff == (i + 100) * 4096);
		mu_check(got[i].len == 4096);
	}

	free_all_filerecs();
}

/*
 * A step that fails partway publishes nothing - not a freed pointer, and not
 * the count of what it had read so far (#238).
 *
 * The only caller checks the return value before it looks at either
 * out-parameter, so nothing misbehaves today; what is wrong is a contract that
 * invites the opposite. An out-parameter that was written is ordinarily the
 * caller's to read and to free, and here both would be a use-after-free. This
 * repository has already paid for that shape once, in the dbfile_prepare
 * recreate path.
 *
 * `ops` was chosen by measurement, not by taste: the assertions below are only
 * about anything if the interrupt lands *after* some rows were read, and at
 * 4000 it does. Reverting the fix fails both of them; at 100 it fails neither,
 * because the statement dies before returning a single row and the buggy code
 * publishes the same NULL and zero the fixed one does.
 */
MU_TEST(test_an_interrupted_load_publishes_nothing) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	struct file_extent *got = (struct file_extent *)0x1;
	struct filerec *f;
	struct extent_csum ext[64];
	unsigned int n = 12345;
	int64_t a;

	free_all_filerecs();
	a = put_dupe(db, "/tree/interrupted", 1, 71, 1u << 20, 1, 0, 64);
	f = filerec_new("/tree/interrupted", a, 1u << 20);
	if (!f)
		abort();

	for (unsigned int i = 0; i < ARRAY_SIZE(ext); i++) {
		ext[i].loff = i * 4096;
		ext[i].poff = (i + 700) * 4096;
		ext[i].len = 4096;
		digest_of(ext[i].digest, 700 + i);	/* all distinct */
	}
	mu_check(dbfile_store_extent_hashes(db, a, ARRAY_SIZE(ext), ext) == 0);

	db_abort_queries_after(db, 4000);
	mu_check(dbfile_load_nondupe_file_extents(db, f, &got, &n) != 0);
	db_allow_queries(db);

	/* Both, because clearing one and not the other is its own footgun: a
	 * partial count beside a NULL pointer reads as an array to walk. */
	mu_check(got == NULL);
	mu_check(n == 0);

	free_all_filerecs();
}

/*
 * A file whose every extent is shared has no candidates, and says so with a
 * count of zero rather than by leaving the caller's count untouched -
 * find_dupes tests `!num_extents` before it looks at the array.
 */
MU_TEST(test_a_file_with_nothing_unique_yields_no_nondupe_extents) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) struct file_extent *got = NULL;
	struct filerec *f;
	unsigned char dg[DIGEST_LEN];
	struct extent_csum mine[1], theirs[1];
	unsigned int n = 99;			/* must be overwritten */
	int64_t a, b;

	free_all_filerecs();
	a = put_dupe(db, "/tree/a", 1, 7, 4096, 1, 0, 1);
	b = put_dupe(db, "/tree/b", 2, 8, 4096, 1, 0, 1);
	f = filerec_new("/tree/a", a, 4096);
	if (!f)
		abort();
	digest_of(dg, 21);

	mine[0].loff = 0;   mine[0].poff = 4096;  mine[0].len = 4096;
	memcpy(mine[0].digest, dg, DIGEST_LEN);
	theirs[0].loff = 0; theirs[0].poff = 8192; theirs[0].len = 4096;
	memcpy(theirs[0].digest, dg, DIGEST_LEN);
	mu_check(dbfile_store_extent_hashes(db, a, 1, mine) == 0);
	mu_check(dbfile_store_extent_hashes(db, b, 1, theirs) == 0);

	mu_check(dbfile_load_nondupe_file_extents(db, f, &got, &n) == 0);
	mu_check(n == 0);
	mu_check(got == NULL);		/* nothing allocated, nothing to free */

	free_all_filerecs();
}

/*
 * ---------------------------------------------------------------------------
 * The extent search (find_dupes.c)
 *
 * What `--dedupe-options=partial` runs: for a file extent nothing else shares,
 * walk two files' block trees in lockstep looking for runs of blocks that
 * carry the same digest *and* sit contiguously in both files. It was 237 of
 * 247 mutants surviving - 4% killed - and the whole of it is reachable from
 * here, because compare_extents() and record_match() are static in a file
 * tests.c #includes, so they can be called directly rather than through the
 * thread pool and the database that normally drive them.
 *
 * A run found too long is a dedupe request the kernel byte-verify rejects;
 * one found too short is a duplicate nobody ever finds. Neither says anything
 * at the time.
 * ---------------------------------------------------------------------------
 */

/*
 * What every `perror_sqlite` + `goto out` pair is for.
 *
 * dbfile.c has 82 of them and until now no unit test reached one: they guard a
 * bind or a step failing, which a healthy in-memory database never does. The
 * residue was triaged as needing a fault-injection seam - and the seam is
 * sqlite's own `query_only`, which needs no change to the product.
 *
 * The invariant is the one that matters for a cache nothing downstream
 * validates. A hashfile is not checked by anything that reads it, so a write
 * that failed and *said so* costs one re-hash, while a write that failed and
 * returned success produces a run that exits 0, looks correct, and has a hole
 * in it. Every one of these asserts the first and would fail on the second.
 */
MU_TEST(test_a_refused_write_is_reported_rather_than_swallowed) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	int64_t fileid;
	struct file f;
	unsigned char digest[DIGEST_LEN];
	struct block_csum block;
	struct scan_checkpoint cp;
	struct run_record run;

	/* A real row first, on a healthy connection, so the ids below are not
	 * themselves the reason a write fails. */
	fileid = put_file(db, "/refused", 4001, 1);
	mu_check(fileid > 0);

	db_refuse_writes(db);

	/* Each of these binds and steps a write. Under query_only the step
	 * answers SQLITE_READONLY, which is precisely the branch the pairs
	 * guard - and the answer must not be "fine". */
	memset(&f, 0, sizeof(f));
	f.filename = "/also-refused";
	f.ino = 4002;
	f.subvol = 1;
	f.size = 4096;
	f.mtime = 222;
	mu_assert(dbfile_store_file_info(db, &f) <= 0,
		  "a refused insert reported a rowid");

	memset(digest, 0xcd, sizeof(digest));
	mu_assert(dbfile_update_scanned_file(db, fileid, digest, 0, 1) != 0,
		  "a refused digest update reported success");

	memset(&block, 0, sizeof(block));
	block.loff = 0;
	memcpy(block.digest, digest, DIGEST_LEN);
	mu_assert(dbfile_store_block_hashes(db, fileid, 1, &block) != 0,
		  "a refused block-hash write reported success");

	memset(&cp, 0, sizeof(cp));
	cp.loff = 4096;
	cp.mtime = 222;
	cp.size = 4096;
	mu_assert(dbfile_store_checkpoint(db, fileid, &cp) != 0,
		  "a refused checkpoint reported success - the one write whose\n"
		  "  whole purpose is that a later run can trust it");

	memset(&run, 0, sizeof(run));
	run.files_scanned = 1;
	mu_assert(dbfile_record_run(db, &run) != 0,
		  "a refused run-history append reported success");
}

/*
 * The read side still works while writes are refused.
 *
 * Without this the test above is satisfied by a connection that is simply
 * broken - every call failing for any reason would pass it. This is what makes
 * "the write was refused" a different statement from "nothing works".
 */
MU_TEST(test_reads_still_answer_while_writes_are_refused) {
	_cleanup_(sqlite3_close_cleanup) struct dbhandle *db = memdb();
	int64_t fileid = put_file(db, "/still-readable", 4010, 1);
	struct file out;

	mu_check(fileid > 0);
	db_refuse_writes(db);

	memset(&out, 0, sizeof(out));
	mu_check(dbfile_describe_file(db, 4010, 1, &out) == 0);
	mu_assert(out.id == fileid,
		  "the read path stopped answering, so the test above proves nothing");
	/* describe_file strdup()s the name into `out`; dbfile.h says free it
	 * through file_cleanup(). LeakSanitizer caught this missing. */
	file_cleanup(&out);
}


/*
 * The hashfile format, pinned against a checked-in golden file
 * (tests/unit/golden/hashfile-schema.txt), so that moving code around in
 * dbfile.c cannot change what an older or a newer binary finds on disk. The
 * integration suite (test_hashfile_compat.py) checks that an upgraded old
 * hashfile ends up with this same schema.
 *
 * The dump is of a real file, opened the way a run opens --hashfile, not of
 * memdb(): the in-memory database skips identification and the journal mode.
 * A private file also leaves the shared memdb() alone, so this test does not
 * depend on where it sits in the MU_RUN order.
 *
 * OANS_UPDATE_GOLDEN=1 rewrites the golden file instead of comparing. Before
 * committing a changed one, read .claude/rules/hashfile-schema.md: a change an
 * older binary could misread needs a DB_FILE_MINOR bump.
 */

/*
 * Found at run time, so a copied tree reads and writes its own: the directory
 * in $OANS_UNIT_DIR (`make test` sets it), else tests/unit beside the test
 * binary - which is where a mutation lane runs it from, too.
 */
static char *golden_path(void)
{
	const char *dir = getenv("OANS_UNIT_DIR");
	char *base, *path;

	if (dir && *dir)
		return g_build_filename(dir, "golden", "hashfile-schema.txt", NULL);
	base = g_path_get_dirname(exec_path ? exec_path : "./test");
	path = g_build_filename(base, "tests", "unit", "golden",
				"hashfile-schema.txt", NULL);
	g_free(base);
	return path;
}

/*
 * Every row of `sql`, tab-separated, one line each. False, with the reason in
 * *err, when SQLite refuses the statement.
 */
static bool golden_rows(sqlite3 *db, GString *out, const char *sql, char **err)
{
	sqlite3_stmt *stmt = NULL;
	int ret = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);

	if (ret == SQLITE_OK) {
		while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
			for (int i = 0; i < sqlite3_column_count(stmt); i++) {
				const unsigned char *v = sqlite3_column_text(stmt, i);

				g_string_append_printf(out, "%s%s", i ? "\t" : "",
						       v ? (const char *)v : "NULL");
			}
			g_string_append_c(out, '\n');
		}
		if (ret == SQLITE_DONE)
			ret = SQLITE_OK;
	}
	if (ret != SQLITE_OK)
		*err = g_strdup_printf("%s: %s", sql, sqlite3_errmsg(db));
	sqlite3_finalize(stmt);
	return ret == SQLITE_OK;
}

static bool golden_exec(sqlite3 *db, const char *sql, char **err)
{
	if (sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK)
		return true;
	*err = g_strdup_printf("%s: %s", sql, sqlite3_errmsg(db));
	return false;
}

/*
 * Each section holds only what the step in its title added. fs_uuid is the
 * one config value that differs between hashfiles; only its name is pinned.
 */
#define GOLDEN_SCHEMA_SQL(WHERE)					\
	"select type, name, tbl_name, sql from main.sqlite_master " WHERE \
	" order by type, name"
#define GOLDEN_CONFIG_SQL(WHERE)					\
	"select keyname, case when keyname = 'fs_uuid' then '*' "	\
	"else quote(keyval) end from main.config " WHERE " order by keyname"
#define GOLDEN_NEW_OBJECTS "where name not in (select name from golden_seen)"
#define GOLDEN_NEW_KEYS "where keyname not in (select keyname from golden_keys)"

/* The dump of a fresh hashfile at `path`, or NULL with the reason in *err. */
static char *golden_dump(const char *path, char **err)
{
	struct dbhandle *db;
	unsigned int saved_blocksize = blocksize;
	char root[] = "/golden/root", pattern[] = "*.tmp";
	char *roots[] = { root }, *excludes[] = { pattern };
	struct scan_config sc = {
		.run_dedupe = 1, .recurse = 1, .min_filesize = 4096,
		.roots = roots, .nroots = 1,
		.excludes = excludes, .nexcludes = 1,
	};
	GString *out = g_string_new(
		"# The hashfile format: what a fresh oans hashfile holds.\n"
		"# Written by test_dbfile_the_format_matches_the_golden_file "
		"(tests/unit/test_dbfile.c).\n"
		"# Regenerate: OANS_UPDATE_GOLDEN=1 make test. A changed line "
		"may need a\n"
		"# DB_FILE_MINOR bump: read .claude/rules/hashfile-schema.md "
		"first.\n");
	bool ok;

	/* Other tests move the global, and the stored block_size reads it. */
	blocksize = DEFAULT_BLOCKSIZE;
	db = dbfile_open_handle((char *)path);
	if (!db) {
		*err = g_strdup_printf("dbfile_open_handle(%s) failed; its own "
				       "error is printed above", path);
		ok = false;
		goto out;
	}

	g_string_append(out, "\n[pragmas]\n");
	ok = golden_rows(db->db, out,
			 "select 'application_id', application_id "
			 "from pragma_application_id union all "
			 "select 'journal_mode', journal_mode "
			 "from pragma_journal_mode union all "
			 "select 'user_version', user_version "
			 "from pragma_user_version", err);

	g_string_append(out, "\n[schema: dbfile_open_handle()]\n");
	ok = ok && golden_rows(db->db, out, GOLDEN_SCHEMA_SQL(""), err);
	g_string_append(out, "\n[config: dbfile_open_handle()]\n");
	ok = ok && golden_rows(db->db, out, GOLDEN_CONFIG_SQL(""), err);

	/* TEMP tables live in the temp schema, not in the file. */
	ok = ok && golden_exec(db->db, "create temp table golden_seen as "
			       "select name from main.sqlite_master", err);
	ok = ok && golden_exec(db->db, "create temp table golden_keys as "
			       "select keyname from main.config", err);

	/* What every scanned hashfile carries as well. */
	if (ok && dbfile_create_search_indexes(db)) {
		*err = g_strdup_printf("dbfile_create_search_indexes(): %s",
				       sqlite3_errmsg(db->db));
		ok = false;
	}
	if (ok && dbfile_store_scan_config(db, &sc)) {
		*err = g_strdup_printf("dbfile_store_scan_config(): %s",
				       sqlite3_errmsg(db->db));
		ok = false;
	}

	g_string_append(out,
			"\n[schema: added by dbfile_create_search_indexes()]\n");
	ok = ok && golden_rows(db->db, out,
			       GOLDEN_SCHEMA_SQL(GOLDEN_NEW_OBJECTS), err);
	g_string_append(out,
			"\n[config: added by dbfile_store_scan_config()]\n");
	ok = ok && golden_rows(db->db, out,
			       GOLDEN_CONFIG_SQL(GOLDEN_NEW_KEYS), err);

out:
	dbfile_close_handle(db);
	blocksize = saved_blocksize;
	return g_string_free(out, !ok);
}

/*
 * A unified-style diff of two small texts: a longest-common-subsequence walk,
 * printed with three lines of context around each change. A hunk header names
 * the line it starts at in each file.
 */
static void golden_print_diff(const char *path, const char *want,
			      const char *got)
{
	gchar **a = g_strsplit(want, "\n", -1), **b = g_strsplit(got, "\n", -1);
	int n = g_strv_length(a), m = g_strv_length(b), k = 0, shown = -1;
	int *lcs = g_new0(int, (n + 1) * (m + 1));
	char *op = g_new(char, n + m);
	const char **line = g_new(const char *, n + m);
	/* The line of each file an edit stands at, 1-based. */
	int *at_a = g_new(int, n + m), *at_b = g_new(int, n + m);

#define LCS(i, j) lcs[(i) * (m + 1) + (j)]
	for (int i = n - 1; i >= 0; i--)
		for (int j = m - 1; j >= 0; j--)
			LCS(i, j) = strcmp(a[i], b[j]) ?
				MAX(LCS(i + 1, j), LCS(i, j + 1)) :
				LCS(i + 1, j + 1) + 1;
	for (int i = 0, j = 0; i < n || j < m; k++) {
		at_a[k] = i + 1;
		at_b[k] = j + 1;
		if (i < n && j < m && !strcmp(a[i], b[j])) {
			op[k] = ' ';
			line[k] = a[i++];
			j++;
		} else if (i < n && (j == m || LCS(i + 1, j) >= LCS(i, j + 1))) {
			op[k] = '-';
			line[k] = a[i++];
		} else {
			op[k] = '+';
			line[k] = b[j++];
		}
	}
#undef LCS

	printf("\n--- %s\n+++ the format this build writes\n", path);
	for (int x = 0; x < k; x++) {
		bool near = false;

		for (int y = MAX(0, x - 3); y <= MIN(k - 1, x + 3); y++)
			near |= op[y] != ' ';
		if (!near)
			continue;
		if (shown != x - 1)
			printf("@@ -%d +%d @@\n", at_a[x], at_b[x]);
		printf("%c%s\n", op[x], line[x]);
		shown = x;
	}
	printf("\nIf the change is intended, read .claude/rules/hashfile-schema.md"
	       " (does it need a\nDB_FILE_MINOR bump?), then regenerate with "
	       "OANS_UPDATE_GOLDEN=1 make test\nand commit the golden file.\n");
	g_free(at_b);
	g_free(at_a);
	g_free(line);
	g_free(op);
	g_free(lcs);
	g_strfreev(a);
	g_strfreev(b);
}

MU_TEST(test_dbfile_the_format_matches_the_golden_file) {
	static const char * const sidecars[] = { "", "-wal", "-shm" };
	char dir[] = "/tmp/oans-golden-XXXXXX";
	const char *update = getenv("OANS_UPDATE_GOLDEN");
	char *golden = golden_path(), *err = NULL, *got = NULL, *want = NULL;
	char msg[MINUNIT_MESSAGE_LEN / 2] = "";

	if (!mkdtemp(dir)) {
		snprintf(msg, sizeof(msg), "mkdtemp(%s): %s", dir, strerror(errno));
	} else {
		char *path = g_build_filename(dir, "hashfile", NULL);

		got = golden_dump(path, &err);
		for (size_t i = 0; i < ARRAY_SIZE(sidecars); i++) {
			char *p = g_strconcat(path, sidecars[i], NULL);

			unlink(p);
			g_free(p);
		}
		rmdir(dir);
		g_free(path);
	}

	/* Every outcome is decided and everything freed before the one assert:
	 * minunit's macros return. */
	if (*msg) {
		/* mkdtemp() failed */
	} else if (!got) {
		snprintf(msg, sizeof(msg), "dumping a fresh hashfile: %s", err);
	} else if (update && *update && strcmp(update, "0")) {
		if (g_file_set_contents(golden, got, -1, NULL))
			printf("\nwrote %s\n", golden);
		else
			snprintf(msg, sizeof(msg), "cannot write %s", golden);
	} else if (!g_file_get_contents(golden, &want, NULL, NULL)) {
		snprintf(msg, sizeof(msg), "cannot read %s; OANS_UPDATE_GOLDEN=1 "
			 "make test writes it", golden);
	} else if (strcmp(want, got)) {
		golden_print_diff(golden, want, got);
		snprintf(msg, sizeof(msg),
			 "the hashfile format differs from %s", golden);
	}
	g_free(want);
	g_free(got);
	g_free(err);
	g_free(golden);
	mu_assert(!*msg, msg);
}
