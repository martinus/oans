/*
 * The hashfile: storage, change detection, and the dedupe-phase loaders.
 *
 * Compiled as part of tu_dbfile.c, which is where the sources these tests reach
 * into are #included.
 */

/* The three counts oans itself reports. */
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
/* An SQLite database that no oans opened, after `sql`. */
static sqlite3 *raw_db(const char *path, const char *sql)
{
	sqlite3 *db = NULL;

	/* No fsync: on a busy disk one takes a second. */
	if (sqlite3_open(path, &db) ||
	    sqlite3_exec(db, "PRAGMA synchronous = OFF", NULL, NULL, NULL) ||
	    sqlite3_exec(db, sql, NULL, NULL, NULL))
		abort();		/* the fixture is broken, not the code */
	return db;
}

/*
 * What a --hashfile is, decided before anything writes to it (#275). A private
 * :memory: database per case, not memdb(): identification is about one file,
 * and the shared one already holds oans's tables.
 */
static enum hashfile_kind identify(const char *sql, int64_t *app_id)
{
	sqlite3 *db = raw_db(":memory:", sql);
	enum hashfile_kind kind;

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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct dbfile_config cfg;
	static const char want[8] = { 'a', 'b' };
	static const char none[8] = { 0 };

	exec(db, "create temp table saved as select * from config "
		 "where keyname = 'hash_type'");
	exec(db, "update config set keyval = 'ab' where keyname = 'hash_type'");
	mu_check(dbfile_get_config(db, &cfg) == 0);
	mu_check(memcmp(cfg.hash_type, want, 8) == 0);

	exec(db, "update config set keyval = NULL where keyname = 'hash_type'");
	mu_check(dbfile_get_config(db, &cfg) == 0);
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

/*
 * What a first run that died left behind, up to 1.16.1: oans's tables, some or
 * all, no brand and no row. It is a hashfile to rebuild, whichever version
 * created it. One row, one object of a name oans never used, or a `config` made
 * otherwise, and it may be somebody's data.
 */
MU_TEST(test_dbfile_identify_knows_what_a_killed_first_run_left) {
#define STRANDED_ALL							\
	CREATE_TABLE_CONFIG CREATE_TABLE_FILES CREATE_TABLE_EXTENTS	\
	CREATE_TABLE_BLOCKS CREATE_TABLE_SCAN_ROOTS			\
	CREATE_TABLE_SCAN_EXCLUDES CREATE_TABLE_SCAN_CHECKPOINTS	\
	CREATE_TABLE_RUN_HISTORY
	int64_t id;

	mu_check(identify(CREATE_TABLE_CONFIG, &id) == HASHFILE_OLD);
	mu_check(identify(CREATE_TABLE_CONFIG CREATE_TABLE_FILES, &id) ==
		 HASHFILE_OLD);
	mu_check(identify(STRANDED_ALL "alter table files add column "
			  "nr_extents integer not null default 0;"
			  CREATE_FILES_DEDUPESEQ_INDEX, &id) == HASHFILE_OLD);
	/* The other tables go by name: each version made them differently. */
	mu_check(identify(CREATE_TABLE_CONFIG "create table files(a);", &id) ==
		 HASHFILE_OLD);

	mu_check(identify(STRANDED_ALL "insert into scan_roots values('/a');",
			  &id) == HASHFILE_FOREIGN);
	mu_check(identify(STRANDED_ALL "insert into config values('a', 1);",
			  &id) == HASHFILE_FOREIGN);
	mu_check(identify(STRANDED_ALL "create table notes(x);", &id) ==
		 HASHFILE_FOREIGN);
	mu_check(identify(STRANDED_ALL "create view v as select 1;", &id) ==
		 HASHFILE_FOREIGN);
	mu_check(identify(STRANDED_ALL "create trigger t after insert on files "
			  "begin select 1; end;", &id) == HASHFILE_FOREIGN);
	mu_check(identify(STRANDED_ALL "create index i on files(size);", &id) ==
		 HASHFILE_FOREIGN);
	mu_check(identify("create table config(keyname text, keyval);"
			  CREATE_TABLE_FILES, &id) == HASHFILE_FOREIGN);
#undef STRANDED_ALL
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

/* Everything in `db` a rebuild or a creation touches, as text. */
static char *db_text(sqlite3 *db)
{
	static const char *const queries[] = {
		"PRAGMA application_id",
		"select type, name, sql from sqlite_master order by name",
		"select keyname, quote(keyval) from config order by keyname",
		"select id, filename, path_hash, dedupe_seq from files order by id",
		"select path from scan_roots order by rowid",
		"select pattern from scan_excludes order by rowid",
	};
	GString *s = g_string_new(NULL);

	for (size_t i = 0; i < ARRAY_SIZE(queries); i++) {
		char *err = NULL;

		if (!golden_rows(db, s, queries[i], &err))
			g_string_append_printf(s, "[%s]\n", err);
		g_free(err);
	}
	return g_string_free(s, FALSE);
}

/*
 * Fails the `at`th thing dbfile_prepare() does to the database, as a full disk
 * can fail any of them: SQLite asks this callback before each. Calls to SQL
 * functions are left out: refused, one reads as a plain SQL error, which
 * add_column() takes for "the column is there".
 */
struct deny_nth {
	unsigned int	at, seen;
};

static int deny_nth(void *arg, int action, const char *a, const char *b,
		    const char *c, const char *d)
{
	struct deny_nth *n = arg;

	(void)a, (void)b, (void)c, (void)d;
	if (action == SQLITE_FUNCTION)
		return SQLITE_OK;
	return ++n->seen == n->at ? SQLITE_DENY : SQLITE_OK;
}

static int prepare_for_a_scan(sqlite3 *db)
{
	const struct open_spec spec = { .mode = OPEN_SCAN };
	bool clustered;

	return dbfile_prepare(db, "h.db", &spec, &clustered);
}

/* What stepping a failure through dbfile_prepare() found. */
struct deny_result {
	unsigned int	failed;		/* steps whose failure failed it */
	unsigned int	changed;	/* of which it had changed the file */
	unsigned int	open_trans;	/* of which left a transaction open */
	unsigned int	stuck;		/* the next, undisturbed one failed */
	unsigned int	differs;	/* or a success gave another result */
	bool		ended;		/* a run came through undisturbed */
	char		*done;		/* the database after that one */
};

/* Fail each step of a dbfile_prepare() of `sql`'s database in turn. */
static struct deny_result deny_each_step(const char *sql)
{
	struct deny_result r = {0};
	sqlite3 *db = raw_db(":memory:", sql);
	unsigned int saved_bs = blocksize;
	struct capture c;
	char *out, *err;

	capture_start(&c);
	if (prepare_for_a_scan(db))
		abort();
	r.done = db_text(db);
	sqlite3_close(db);

	for (unsigned int at = 1; !r.ended && at < 5000; at++) {
		struct deny_nth n = { .at = at };
		char *before, *after;
		int ret;

		blocksize = saved_bs;
		db = raw_db(":memory:", sql);
		before = db_text(db);
		sqlite3_set_authorizer(db, deny_nth, &n);
		ret = prepare_for_a_scan(db);
		sqlite3_set_authorizer(db, NULL, NULL);
		r.ended = n.seen < at;
		if (ret) {
			r.failed++;
			r.open_trans += !sqlite3_get_autocommit(db);
			after = db_text(db);
			r.changed += strcmp(before, after) != 0;
			g_free(after);
			r.stuck += prepare_for_a_scan(db) != 0;
		}
		after = db_text(db);
		r.differs += strcmp(r.done, after) != 0;
		g_free(after);
		g_free(before);
		sqlite3_close(db);
	}
	capture_stop(&c, &out, &err);
	g_free(out);
	g_free(err);
	blocksize = saved_bs;
	return r;
}

/* Every step was reached, more than `min_failed` of them fail the open, and
 * none of those left a trace. */
#define CHECK_DENY(r, min_failed) do {					\
	mu_check((r).ended);						\
	mu_check((r).failed > (min_failed));				\
	mu_assert_int_eq(0, (int)(r).changed);				\
	mu_assert_int_eq(0, (int)(r).open_trans);			\
	mu_assert_int_eq(0, (int)(r).stuck);				\
	mu_assert_int_eq(0, (int)(r).differs);				\
} while (0)

/*
 * A run that dies or fails to write while it creates its hashfile leaves an
 * empty one, which the next run creates again. Each table, the brand and the
 * config rows were committed one by one, so what was left had tables and no
 * brand, and every later run refused it as another program's.
 */
MU_TEST(test_dbfile_a_creation_that_fails_anywhere_leaves_an_empty_file) {
	struct deny_result r = deny_each_step("select 1");
	bool branded = g_str_has_prefix(r.done, "1868656243\n");

	g_free(r.done);
	mu_check(branded);
	CHECK_DENY(r, 30);	/* tables, brand and rows, each */
}

/* An unbranded hashfile with a file in it and a stored scan configuration. */
#define REBUILD_FIXTURE							\
	CREATE_TABLE_CONFIG CREATE_TABLE_FILES				\
	CREATE_TABLE_SCAN_ROOTS CREATE_TABLE_SCAN_EXCLUDES		\
	"insert into config values('version_major', 4), "		\
	"('block_size', 8192), ('scan_config', 1), "			\
	"('opt_run_dedupe', 1), ('opt_recurse', 1), "			\
	"('opt_min_filesize', 4242);"					\
	"insert into files(filename, path_hash, dedupe_seq) "		\
	"values('/tree/a', 1, 1);"					\
	"insert into scan_roots values('/tree');"			\
	"insert into scan_excludes values('*.o');"			\
	"create view v as select filename from files;"

/*
 * Nor does a rebuild that fails lose anything: it dropped the old file first,
 * and a full disk then left neither the old rows nor the scan configuration a
 * scheduled job replays. One that works keeps the configuration, the block size
 * with it, and nothing else.
 */
MU_TEST(test_dbfile_a_rebuild_that_fails_anywhere_leaves_the_old_file) {
	struct deny_result r = deny_each_step(REBUILD_FIXTURE);
	bool branded = g_str_has_prefix(r.done, "1868656243\n");
	bool view = strstr(r.done, "view\t") != NULL;
	bool file = strstr(r.done, "/tree/a") != NULL;
	bool root = strstr(r.done, "\n/tree\n") != NULL;
	bool exclude = strstr(r.done, "\n*.o\n") != NULL;
	bool option = strstr(r.done, "opt_min_filesize\t4242\n") != NULL;
	bool bs = strstr(r.done, "block_size\t8192\n") != NULL;

	g_free(r.done);
	mu_check(branded);
	mu_check(!view && !file);
	mu_check(root && exclude && option && bs);
	CHECK_DENY(r, 60);
}

/*
 * A look for damage that fails is no "no damage": the open fails, and the next
 * one finds what this one could not ask about.
 */
MU_TEST(test_dbfile_a_damage_check_that_fails_fails_the_open) {
	struct deny_result r = deny_each_step(
		"PRAGMA application_id = 1868656243;"
		CREATE_TABLE_CONFIG CREATE_TABLE_FILES
		"insert into config values('version_major', 5), "
		"('version_minor', 0), ('hash_type', '" HASH_TYPE "'), "
		"('block_size', 131072), ('dedupe_sequence', 1);"
		"insert into files(filename, path_hash, dedupe_seq) "
		"values('/tree/a', 1, -1);");
	bool file = strstr(r.done, "/tree/a") != NULL;

	g_free(r.done);
	mu_check(!file);		/* damaged, so rebuilt */
	CHECK_DENY(r, 60);
}

/*
 * A hashfile path in a directory of its own, and what the last open of it
 * printed. of_end() puts back the globals an open changes. Declare a handle
 * after the fixture, so that it is closed first.
 */
struct open_fixture {
	char		dir[PATH_MAX];
	char		*path, *out, *err;
	unsigned int	saved_blocksize;
};

static void of_begin(struct open_fixture *f)
{
	scratch_make(f->dir, "open");
	f->path = g_strdup_printf("%s/h.db", f->dir);
	f->out = f->err = NULL;
	f->saved_blocksize = blocksize;
}

static void of_end(struct open_fixture *f)
{
	blocksize = f->saved_blocksize;
	scratch_remove(f->dir);
	g_free(f->path);
	g_free(f->out);
	g_free(f->err);
}

static struct dbhandle *of_open(struct open_fixture *f, enum open_mode mode,
				bool blocksize_given)
{
	struct dbhandle *db;
	struct capture c;

	g_free(f->out);
	g_free(f->err);
	capture_start(&c);
	db = mode == OPEN_REPORT ? dbfile_open_handle_ro(f->path) :
	     mode == OPEN_WRITE ? dbfile_open_handle(f->path) :
	     dbfile_open_scan_handle(f->path, blocksize_given);
	capture_stop(&c, &f->out, &f->err);
	return db;
}

/* db_text() of the file, opened without oans. */
static char *of_text(struct open_fixture *f)
{
	sqlite3 *db = raw_db(f->path, "");
	char *text = db_text(db);

	sqlite3_close(db);
	return text;
}

/* duperemove stored no scan configuration: there is none to keep, and none
 * appears. */
MU_TEST(test_dbfile_a_rebuild_without_a_scan_config_stores_none) {
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	struct scan_config sc;
	int have;

	of_begin(&f);
	sqlite3_close(raw_db(f.path, CREATE_TABLE_CONFIG "insert into config "
				     "values('version_major', 4);"));
	db = of_open(&f, OPEN_SCAN, false);
	mu_check(db != NULL);
	have = read_scan_config(db->db, &sc);
	scan_config_free(&sc);
	mu_assert_int_eq(0, have);
	mu_check(strstr(f.err, "Recreating hashfile ..\n") != NULL);
}

static uint64_t config_u64(struct dbhandle *db, const char *key)
{
	_cleanup_(freep) char *sql = g_strdup_printf(
		"select keyval from config where keyname = '%s'", key);

	return dbfile_query_u64(db->db, sql);
}

/* A hashfile on disk with one file, generation 3, and a scan configuration. */
static void damage_make(const char *path, const char *sql)
{
	char *roots[] = { "/tree" };
	struct scan_config sc = { .recurse = 1, .min_filesize = 777,
				  .roots = roots, .nroots = 1 };
	struct dbhandle *db = dbfile_open_handle((char *)path);

	if (!db || dbfile_store_scan_config(db, &sc))
		abort();
	put_row(db, "/tree/a", 1, 1, 4096, 3);
	exec(db, sql);
	dbfile_close_handle(db);
}

/*
 * A block size or a generation no oans wrote - a flipped bit, a truncated
 * copy - makes a scan start the file over, saying what is wrong with it: it
 * divided by zero, or walked to the generation window by window for hours.
 * The scan configuration stays. The largest and smallest legal values are no
 * damage, nor is a block size only an older oans accepted. The largest legal
 * generation leaves a run half of what an int holds for its own.
 */
MU_TEST(test_dbfile_a_scan_rebuilds_a_damaged_hashfile) {
#define SET_CONFIG(k, v) "update config set keyval = " v " where keyname = '" k "'"
#define SET_NOTE(v) "insert into config values ('path_hash_type', " v ")"
#define NOTE_WHY "has path hashes of a kind this oans does not know\n"
	static const char blk[] = "its block size is out of range";
	static const char seq[] = "its dedupe sequence is out of range";
	static const char fseq[] = "a file's dedupe sequence is out of range";
	static const struct { const char *sql, *why; } cases[] = {
		{ SET_CONFIG("block_size", "0"), blk },
		{ SET_CONFIG("block_size", "4095"), blk },
		{ SET_CONFIG("block_size", "1048577"), blk },
		{ SET_CONFIG("block_size", "-1"), blk },
		{ SET_CONFIG("block_size", "4294971392"), blk },
		{ SET_CONFIG("dedupe_sequence", "1073741824"), seq },
		{ SET_CONFIG("dedupe_sequence", "2147483647"), seq },
		{ SET_CONFIG("dedupe_sequence", "4294967297"), seq },
		{ SET_CONFIG("dedupe_sequence", "-1"), seq },
		{ "update files set dedupe_seq = 1073741824", fseq },
		{ "update files set dedupe_seq = 2147483648", fseq },
		{ "update files set dedupe_seq = -1", fseq },
		/* Not damage, but rebuilt the same way. */
		{ SET_CONFIG("version_minor", "2"),
		  "Hash db version mismatch (mine: 5.1, file: 5.2)" },
		{ SET_CONFIG("version_minor", "-1"),
		  "Hash db version mismatch (mine: 5.1, file: 5.-1)" },
		{ SET_NOTE("'other'"), NOTE_WHY },
		{ SET_NOTE("'plainer'"), NOTE_WHY },
		{ SET_NOTE("null"), NOTE_WHY },
		{ SET_NOTE("'plain'"), NULL },
		{ SET_CONFIG("version_minor", "0"), NULL },
		{ SET_CONFIG("block_size", "4096"), NULL },
		{ SET_CONFIG("block_size", "5000"), NULL },
		{ SET_CONFIG("block_size", "1048576"), NULL },
		{ SET_CONFIG("dedupe_sequence", "1073741823"), NULL },
		{ "update files set dedupe_seq = 1073741823", NULL },
		{ "update files set dedupe_seq = 0", NULL },
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		const char *sql = cases[i].sql, *why = cases[i].why;
		_cleanup_(of_end) struct open_fixture f;
		_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;

		of_begin(&f);
		damage_make(f.path, sql);
		db = of_open(&f, OPEN_SCAN, false);
		mu_assert(db != NULL, sql);
		mu_assert(rows(db, "files") == !why, sql);
		mu_assert(why ? strstr(f.err, why) != NULL : !*f.err, sql);
		mu_assert(config_u64(db, "opt_min_filesize") == 777, sql);
		mu_assert(rows(db, "scan_roots where path = '/tree'") == 1, sql);
		/* What the run hashes with is the hashfile's. */
		mu_assert(config_u64(db, "block_size") == blocksize, sql);
	}
}

/*
 * Only a scan's first open starts a file over. -R, --prune-block-hashes and the
 * run's later handles use dbfile_open_handle(): with a damaged value they work
 * on the rows as they are, and a file only a rebuild makes usable is refused
 * with every row in it. -R used to empty both. A report answers the same.
 */
MU_TEST(test_dbfile_only_a_scans_open_rebuilds) {
	static const struct { const char *sql, *why; } cases[] = {
		{ SET_CONFIG("block_size", "0"), NULL },
		{ SET_CONFIG("dedupe_sequence", "2147483648"), NULL },
		{ "update files set dedupe_seq = -1", NULL },
		{ "update files set dedupe_seq = 2147483648", NULL },
		{ SET_CONFIG("version_minor", "0"), NULL },
		{ SET_NOTE("'plain'"), NULL },
		{ SET_CONFIG("version_minor", "2"),
		  "is left as it is; a scan rebuilds it\n" },
		{ SET_NOTE("'other'"), "is left as it is; a scan rebuilds it\n" },
		{ "PRAGMA application_id = 0",
		  "was written by duperemove or an older oans; a scan "
		  "rebuilds it\n" },
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		const char *sql = cases[i].sql, *why = cases[i].why;
		_cleanup_(of_end) struct open_fixture f;
		_cleanup_(freep) char *before = NULL, *after = NULL;
		struct dbhandle *db;
		bool opened, reported;

		of_begin(&f);
		damage_make(f.path, sql);
		before = of_text(&f);
		db = of_open(&f, OPEN_WRITE, false);
		opened = db != NULL;
		dbfile_close_handle(db);
		mu_assert(why ? g_str_has_suffix(f.err, why) &&
				strstr(f.err, f.path) : !*f.err, sql);
		db = of_open(&f, OPEN_REPORT, false);
		reported = db != NULL;
		dbfile_close_handle(db);
		after = of_text(&f);
		mu_assert(opened == !why, sql);
		mu_assert(reported == !why, sql);
		mu_assert(!strcmp(before, after), sql);
	}
}

/*
 * A rebuild goes on with the block size the file had, as the job that made it
 * asked for with a -b it does not repeat; -b wins, and a damaged one is no
 * choice of anybody's. Nor does it touch the file's mode, which is its owner's.
 */
MU_TEST(test_dbfile_a_rebuild_keeps_the_block_size_and_the_mode) {
	static const struct {
		const char *sql;
		bool given;
		unsigned int want;
	} cases[] = {
		{ SET_CONFIG("version_minor", "2"), false, 8192 },
		{ SET_CONFIG("version_minor", "2"), true, 65536 },
		{ "PRAGMA application_id = 0", false, 8192 },
		{ "update files set dedupe_seq = -1", false, 8192 },
		{ "update files set dedupe_seq = -1", true, 65536 },
		{ SET_CONFIG("block_size", "0"), false, 65536 },
		{ SET_CONFIG("block_size", "1048577"), false, 65536 },
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		_cleanup_(of_end) struct open_fixture f;
		_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
		struct stat st;

		of_begin(&f);
		blocksize = 8192;
		damage_make(f.path, cases[i].sql);
		if (chmod(f.path, 0640))
			abort();
		blocksize = 65536;	/* the default, or what -b said */
		db = of_open(&f, OPEN_SCAN, cases[i].given);
		mu_check(db != NULL);
		mu_check(rows(db, "files") == 0);	/* rebuilt */
		mu_assert_int_eq((int)cases[i].want, (int)blocksize);
		mu_assert_int_eq((int)cases[i].want,
				 (int)config_u64(db, "block_size"));
		mu_assert_int_eq(0, stat(f.path, &st));
		mu_assert_int_eq(0640, (int)(st.st_mode & 0777));
	}
}

/*
 * Another process at the hashfile between this one's first look at it and its
 * write lock: SQLite asks the authorizer when it prepares the BEGIN.
 */
static struct {
	const char	*path;
	const char	*sql;	/* what the other one does; NULL: a scan */
} meanwhile;

static int meanwhile_authorizer(void *arg, int action, const char *a,
				const char *b, const char *c, const char *d)
{
	const char *path = meanwhile.path;

	(void)arg, (void)b, (void)c, (void)d;
	if (!path || action != SQLITE_TRANSACTION || strcmp(a, "BEGIN"))
		return SQLITE_OK;
	meanwhile.path = NULL;
	if (meanwhile.sql) {
		sqlite3_close(raw_db(path, meanwhile.sql));
	} else {
		struct dbhandle *other = dbfile_open_scan_handle((char *)path,
								 false);

		if (!other)
			abort();
		put_row(other, "/other/b", 2, 1, 4096, 1);
		dbfile_close_handle(other);
	}
	return SQLITE_OK;
}

static int meanwhile_connect(sqlite3 *db, char **err, const void *api)
{
	(void)err, (void)api;
	return sqlite3_set_authorizer(db, meanwhile_authorizer, NULL);
}

/*
 * What the hashfile is, is asked again under the write lock. Two runs that both
 * found an old file each rebuilt it, the second one dropping the first one's
 * rows; and an empty file can have become another program's database.
 */
MU_TEST(test_dbfile_a_file_another_run_rebuilt_meanwhile_stays) {
	static const struct {
		const char *before;	/* done to a hashfile, or an empty file */
		const char *meanwhile;
		const char *err;	/* the end of what is printed */
	} cases[] = {
		{ "PRAGMA application_id = 0", NULL,
		  "Recreating hashfile ..\n" },
		{ NULL, NULL, "" },
		{ NULL, "create table notes(x)", "Check the --hashfile path.\n" },
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		_cleanup_(of_end) struct open_fixture f;
		_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;

		of_begin(&f);
		if (cases[i].before)
			damage_make(f.path, cases[i].before);
		meanwhile.path = f.path;
		meanwhile.sql = cases[i].meanwhile;
		sqlite3_auto_extension((void (*)(void))meanwhile_connect);
		db = of_open(&f, OPEN_SCAN, false);
		sqlite3_cancel_auto_extension(
			(void (*)(void))meanwhile_connect);
		if (meanwhile.path)
			abort();	/* the other one never came */
		mu_check((db != NULL) == !cases[i].meanwhile);
		mu_check(!db || rows(db, "files") == 1);
		/* The other one rebuilt it, and nobody after it. */
		mu_check(cases[i].before ? !strcmp(f.err, cases[i].err)
					 : g_str_has_suffix(f.err, cases[i].err));
		mu_check(!strstr(f.err, "cannot write"));
	}
#undef SET_CONFIG
#undef SET_NOTE
#undef NOTE_WHY
}

/*
 * A rebuild that cannot carry the stored scan configuration over says so,
 * instead of "unknown error", and leaves the file.
 */
MU_TEST(test_dbfile_a_rebuild_names_an_unreadable_scan_config) {
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	_cleanup_(freep) char *before = NULL, *after = NULL, *want = NULL;

	of_begin(&f);
	damage_make(f.path, "drop table scan_roots; PRAGMA application_id = 0");
	before = of_text(&f);
	db = of_open(&f, OPEN_SCAN, false);
	after = of_text(&f);
	want = g_strdup_printf("Error: hashfile %s must be rebuilt, but the "
			       "scan configuration stored in it cannot be read; "
			       "leaving it as it is.", f.path);
	mu_check(!db);
	mu_check(strstr(f.err, want) != NULL);
	mu_check(!strstr(f.err, "unknown error"));
	mu_check(!strstr(f.err, "cannot write"));
	mu_check(!strcmp(before, after));
}

/* A row that is not written answers with SQLite's reason: -1 was printed as
 * "unknown error". */
MU_TEST(test_dbfile_a_failed_row_says_why) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	char *roots[] = { "/tree" }, *excludes[] = { "*.o" };
	struct scan_config with_root = { .roots = roots, .nroots = 1 };
	struct scan_config with_exclude = { .excludes = excludes,
					    .nexcludes = 1 };
	struct run_record run = { .ts = 1 };
	struct capture c;
	char *out, *err;
	int ret[3];

	exec(db, "create temp trigger r before insert on main.scan_roots begin "
		 "select raise(abort, 'full'); end;"
		 "create temp trigger x before insert on main.scan_excludes "
		 "begin select raise(abort, 'full'); end;"
		 "create temp trigger h before insert on main.run_history "
		 "begin select raise(abort, 'full'); end;");
	capture_start(&c);
	ret[0] = dbfile_store_scan_config(db, &with_root);
	ret[1] = dbfile_store_scan_config(db, &with_exclude);
	ret[2] = dbfile_record_run(db, &run);
	capture_stop(&c, &out, &err);
	exec(db, "drop trigger r; drop trigger x; drop trigger h");

	bool unknown = strstr(err, "unknown error") != NULL;

	g_free(out);
	g_free(err);
	mu_assert_int_eq(SQLITE_CONSTRAINT, ret[0]);
	mu_assert_int_eq(SQLITE_CONSTRAINT, ret[1]);
	mu_assert_int_eq(SQLITE_CONSTRAINT, ret[2]);
	mu_check(!unknown);
}

/*
 * A hashfile that cannot be written ends the open with one error that names
 * it, everything in it still there. The open took any failure for a file to
 * recreate: it unlinked it and called itself, until the stack ran out.
 */
MU_TEST(test_dbfile_an_open_that_cannot_write_says_so_once) {
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	_cleanup_(freep) char *before = NULL, *after = NULL, *want = NULL;

	of_begin(&f);
	damage_make(f.path, "create trigger full before insert on config begin "
			    "select raise(abort, 'disk full'); end");
	before = of_text(&f);
	db = of_open(&f, OPEN_SCAN, false);
	after = of_text(&f);
	want = g_strdup_printf("Error: cannot write hashfile %s: "
			       "constraint failed\n", f.path);
	mu_check(!db);
	mu_check(g_str_has_suffix(f.err, want));
	mu_check(!strstr(f.err, "Recreating"));
	mu_check(!strcmp(before, after));
}

/*
 * What a bare replay asks before the open that may rebuild the file. A file
 * that open refuses answers 1: the open says why better than "nothing to
 * replay" would.
 */
MU_TEST(test_dbfile_has_scan_config_asks_without_writing) {
	static const char ours[] = "PRAGMA application_id = 1868656243;";
	static const char stored[] = "insert into config values"
				     "('version_major', 5), ('scan_config', 1);";
	static const char tables[] = CREATE_TABLE_CONFIG CREATE_TABLE_SCAN_ROOTS
				     CREATE_TABLE_SCAN_EXCLUDES;
	const struct { const char *a, *b, *c; int want; } cases[] = {
		{ "PRAGMA user_version = 0;", "", "", 0 },
		{ ours, tables, stored, 1 },
		{ ours, tables, "", 0 },
		{ "", tables, stored, 1 },		/* pre-brand */
		{ "", CREATE_TABLE_CONFIG,		/* duperemove */
		  "insert into config values('version_major', 4);", 0 },
		{ "", CREATE_TABLE_CONFIG, "", 0 },	/* a killed first run */
		{ "", "create table notes(x);", "", 1 },	/* foreign */
		{ ours, CREATE_TABLE_CONFIG, stored, -1 },	/* no roots */
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		_cleanup_(of_end) struct open_fixture f;
		_cleanup_(freep) char *before = NULL, *after = NULL, *sql = NULL;
		size_t len0 = 0, len1 = 0;
		struct capture c;
		int got;

		of_begin(&f);
		sql = g_strconcat(cases[i].a, cases[i].b, cases[i].c, NULL);
		sqlite3_close(raw_db(f.path, sql));
		g_file_get_contents(f.path, &before, &len0, NULL);
		capture_start(&c);
		got = dbfile_has_scan_config(f.path);
		capture_stop(&c, &f.out, &f.err);
		g_file_get_contents(f.path, &after, &len1, NULL);
		mu_assert_int_eq(cases[i].want, got);
		mu_check(before && after && len0 == len1 &&
			 !memcmp(before, after, len0));
	}
}

/* An SQLite as those build it, whatever this one's default. */
static int connect_secure_delete(sqlite3 *db, char **err, const void *api)
{
	(void)err, (void)api;
	return sqlite3_exec(db, "PRAGMA secure_delete = ON", NULL, NULL, NULL);
}

/*
 * Distributions build SQLite with secure_delete on, which writes every page a
 * delete frees once more, as zeros: a rebuild wrote the whole old file.
 */
MU_TEST(test_dbfile_freed_pages_are_not_overwritten) {
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;

	of_begin(&f);
	sqlite3_auto_extension((void (*)(void))connect_secure_delete);
	db = of_open(&f, OPEN_SCAN, false);
	sqlite3_cancel_auto_extension((void (*)(void))connect_secure_delete);
	mu_check(db != NULL);
	mu_assert_int_eq(0, (int)dbfile_query_u64(db->db,
						  "PRAGMA secure_delete"));
}

static uint64_t stored_path_hash(struct dbhandle *db, const char *path)
{
	_cleanup_(freep) char *sql = g_strdup_printf(
		"select path_hash from files where filename = '%s'", path);

	return dbfile_query_u64(db->db, sql);
}

#define PLAIN_NOTE "path_hash_type\t'plain'\n"

/*
 * A 5.0 hashfile holds csum_path() of every path, a new one the clustered hash.
 * A scan makes a 5.0 one 5.1 and notes in it that the hash is the plain one.
 * Whatever writes or looks up a path hash, before the scan's open or after it,
 * uses the file's own: with the other one, a path that gets a new inode keeps
 * its old row beside the new one, and -R finds nothing. The first row is there
 * before the open, as an earlier run left it.
 */
MU_TEST(test_dbfile_a_hashfile_keeps_its_path_hash) {
	static const char old[] = "/tree/d/old", new[] = "/tree/d/new";
	static const struct {
		const char *sql;	/* what makes it one of that minor */
		int minor;
		bool plain;
	} cases[] = {
		{ "update config set keyval = 0 where keyname = "
		  "'version_minor'", 0, true },
		/* A creation that died half-way, before 5.1. */
		{ "delete from config where keyname = 'version_minor'",
		  0, true },
		/* 1.16.1 had it open while a scan upgraded it, and wrote its
		 * version back at the end. */
		{ "update config set keyval = 0 where keyname = "
		  "'version_minor'; insert into config values "
		  "('path_hash_type', 'plain')", 0, true },
		{ "insert into config values ('path_hash_type', 'plain')",
		  1, true },
		{ "select 1", 1, false },
	};

	mu_check(csum_path(old) != csum_path_clustered(old));
	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		uint64_t (*hash)(const char *path) =
			cases[i].plain ? csum_path : csum_path_clustered;
		_cleanup_(of_end) struct open_fixture f;
		_cleanup_(dbfile_close_cleanup) struct dbhandle *admin = NULL;
		_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
		_cleanup_(dbfile_close_cleanup) struct dbhandle *writer = NULL;
		_cleanup_(dbfile_close_cleanup) struct dbhandle *later = NULL;
		_cleanup_(freep) char *row = NULL, *text = NULL;
		struct dbfile_config cfg;

		of_begin(&f);
		dbfile_close_handle(of_open(&f, OPEN_SCAN, false));
		row = g_strdup_printf("%s; insert into files(ino, subvol, "
			"filename, path_hash, dedupe_seq) values "
			"(1, 1, '%s', %" PRId64 ", 1);", cases[i].sql, old,
			(int64_t)hash(old));
		sqlite3_close(raw_db(f.path, row));

		later = of_open(&f, OPEN_REPORT, false);
		mu_check(later != NULL);
		mu_check(later->clustered_paths == !cases[i].plain);
		mu_check(dbfile_get_config(later, &cfg) == 0);
		mu_assert_int_eq(cases[i].minor, cfg.minor);
		dbfile_close_handle(later);
		later = NULL;

		/* -R, which is still at work when a scan upgrades the file. */
		admin = of_open(&f, OPEN_WRITE, false);
		mu_check(admin != NULL);
		mu_check(!*f.err);
		mu_assert_int_eq(cases[i].minor,
				 (int)config_u64(admin, "version_minor"));

		db = of_open(&f, OPEN_SCAN, false);
		mu_check(db != NULL);
		mu_check(!*f.err);
		mu_check(dbfile_get_config(db, &cfg) == 0);
		mu_assert_int_eq(DB_FILE_MAJOR, cfg.major);
		mu_assert_int_eq(DB_FILE_MINOR, cfg.minor);
		mu_assert_int_eq(DB_FILE_MINOR,
				 (int)config_u64(db, "version_minor"));
		text = of_text(&f);
		mu_check(!!strstr(text, PLAIN_NOTE) == cases[i].plain);
		mu_check(!!strstr(text, "path_hash_type") == cases[i].plain);
		mu_check(rows(db, "files where ino = 1") == 1);
		mu_check(stored_path_hash(db, old) == hash(old));

		put_row(db, new, 2, 1, 4096, 1);
		mu_check(stored_path_hash(db, new) == hash(new));
		/* Another inode at the old row's path, by the scan's writer. */
		writer = dbfile_open_scan_writer(f.path);
		mu_check(writer != NULL);
		put_row(writer, old, 3, 1, 4096, 1);
		mu_check(rows(db, "files") == 2);
		mu_check(rows(db, "files where ino = 1") == 0);
		mu_check(stored_path_hash(db, old) == hash(old));

		/* The dedupe phase's own handle, the search pool's, a report. */
		later = of_open(&f, OPEN_WRITE, false);
		mu_check(later != NULL);
		mu_check(later->clustered_paths == !cases[i].plain);
		dbfile_close_handle(later);
		later = of_open(&f, OPEN_REPORT, false);
		mu_check(later != NULL);
		mu_check(later->clustered_paths == !cases[i].plain);

		mu_check(dbfile_remove_file(admin, old) == 0);
		mu_check(rows(db, "files") == 1);
		put_row(admin, old, 4, 1, 4096, 1);
		mu_check(dbfile_remove_file(db, old) == 0);
		mu_check(rows(db, "files") == 1);
		mu_check(rows(db, "files where ino = 2") == 1);

		/*
		 * The end of a run writes the config back, but not what it
		 * read of the version: the file may be another one's by then.
		 */
		g_free(text);
		text = of_text(&f);
		cfg.minor = 0;
		cfg.path_hash = cases[i].plain ? PATH_HASH_CLUSTERED :
						 PATH_HASH_PLAIN;
		cfg.major = DB_FILE_MAJOR + 1;
		memset(cfg.hash_type, 'x', sizeof(cfg.hash_type));
		mu_check(dbfile_sync_config(db, &cfg) == 0);
		g_free(row);
		row = of_text(&f);
		mu_check(!strcmp(text, row));
		cfg.dedupe_seq = 9;
		mu_check(dbfile_sync_config(db, &cfg) == 0);
		mu_check(config_u64(db, "dedupe_sequence") == 9);
	}
}

/*
 * The upgrade of a 5.0 hashfile that dies or fails to write anywhere leaves the
 * 5.0 file. Above all not a 5.1 one without the note that its path hashes are
 * the plain ones: the next run would look for the others.
 */
MU_TEST(test_dbfile_an_upgrade_that_fails_anywhere_leaves_the_5_0_file) {
	_cleanup_(freep) char *sql = g_strdup_printf(
		"PRAGMA application_id = 1868656243;"
		CREATE_TABLE_CONFIG CREATE_TABLE_FILES
		"insert into config values('version_major', 5), "
		"('version_minor', 0), ('hash_type', '" HASH_TYPE "'), "
		"('block_size', 131072), ('dedupe_sequence', 1);"
		"insert into files(filename, path_hash, dedupe_seq) "
		"values('/tree/a', %" PRId64 ", 1);",
		(int64_t)csum_path("/tree/a"));
	struct deny_result r = deny_each_step(sql);
	_cleanup_(freep) char *row = g_strdup_printf("1\t/tree/a\t%" PRId64
		"\t1\n", (int64_t)csum_path("/tree/a"));
	bool kept = strstr(r.done, row) != NULL;
	bool minor = strstr(r.done, "version_minor\t1\n") != NULL;
	bool note = strstr(r.done, PLAIN_NOTE) != NULL;

	g_free(r.done);
	mu_check(kept);
	mu_check(minor);
	mu_check(note);
	CHECK_DENY(r, 40);
}

/*
 * Rebuilt, a hashfile is a new one: its version and its hashes are, also when
 * the old one was a 5.0 file, or had been. The note of that must not stay.
 */
MU_TEST(test_dbfile_a_rebuilt_hashfile_has_the_newest_format) {
	static const char *const cases[] = {
		"update config set keyval = 0 where keyname in "
		"('version_minor', 'block_size')",
		"insert into config values ('path_hash_type', 'plain'); "
		"update config set keyval = 0 where keyname = 'block_size'",
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		_cleanup_(of_end) struct open_fixture f;
		_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;

		of_begin(&f);
		damage_make(f.path, cases[i]);
		db = of_open(&f, OPEN_SCAN, false);
		mu_check(db != NULL);
		mu_check(rows(db, "files") == 0);
		mu_assert_int_eq(DB_FILE_MINOR,
				 (int)config_u64(db, "version_minor"));
		mu_check(rows(db, "config where keyname = 'path_hash_type'")
			 == 0);
		put_row(db, "/tree/d/a", 1, 1, 4096, 1);
		mu_check(stored_path_hash(db, "/tree/d/a") ==
			 csum_path_clustered("/tree/d/a"));
	}
}

/* A VACUUM moves the schema version, which nothing else here does. */
static uint64_t schema_version(struct dbhandle *db)
{
	return dbfile_query_u64(db->db, "PRAGMA schema_version");
}

/*
 * The end of a run compacts the hashfile once a quarter of it is free, and not
 * before: not the file a first run wrote, which it did up to 1.16.1. Each row
 * of `filler` has a page of its own.
 */
MU_TEST(test_dbfile_a_vacuum_needs_a_quarter_of_the_file_free) {
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	_cleanup_(freep) char *want = NULL;
	uint64_t total, at_first, version, freed;
	int saved_verbose = verbose;
	struct capture c;

	of_begin(&f);
	db = of_open(&f, OPEN_SCAN, false);
	mu_check(db != NULL);
	exec(db, "create table filler(x)");
	do {
		exec(db, "insert into filler values(zeroblob(4000))");
		total = dbfile_query_u64(db->db, "PRAGMA page_count");
	} while (total < 512 || total % 4);	/* 1% is a few pages */
	at_first = dbfile_query_u64(db->db, "PRAGMA freelist_count");
	version = schema_version(db);
	mu_assert_int_eq(0, (int)at_first);

	for (freed = 0; freed < total / 4; ) {
		dbfile_maybe_vacuum(db);
		mu_check(schema_version(db) == version);
		exec(db, "delete from filler where rowid = "
			 "(select max(rowid) from filler)");
		freed = dbfile_query_u64(db->db, "PRAGMA freelist_count");
	}
	mu_check(freed * 4 == total);

	g_free(f.out);
	g_free(f.err);
	capture_start(&c);
	verbose = 1;
	exec(db, "begin");		/* SQLite refuses it in a transaction */
	dbfile_maybe_vacuum(db);
	exec(db, "commit");
	dbfile_maybe_vacuum(db);
	verbose = saved_verbose;
	capture_stop(&c, &f.out, &f.err);
	want = g_strdup_printf("Vacuuming hashfile: %1$" PRIu64 " of %2$" PRIu64
			       " pages free ... \n"
			       "Vacuuming hashfile: %1$" PRIu64 " of %2$" PRIu64
			       " pages free ... done\n", freed, total);
	mu_assert_string_eq(want, f.out);
	mu_check(strstr(f.err, "vacuuming hashfile") != NULL);
	mu_check(schema_version(db) != version);
	mu_assert_int_eq(0, (int)dbfile_query_u64(db->db,
						  "PRAGMA freelist_count"));
	mu_check(dbfile_query_u64(db->db, "PRAGMA page_count") < total);
}

/* A number past what the key's type holds is not read as its low 32 bits. */
MU_TEST(test_dbfile_a_version_past_32_bits_is_another_version) {
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;

	of_begin(&f);
	damage_make(f.path, "update config set keyval = 4294967301 where "
			    "keyname = 'version_major'");
	db = of_open(&f, OPEN_REPORT, false);
	mu_check(!db);
	mu_check(strstr(f.err, "Hash db version mismatch (mine: 5.1, file: "
			       "2147483647.1)\n") != NULL);
}

/* The highest generation, 0 without a file, and an error when the query fails,
 * not 0. */
MU_TEST(test_dbfile_max_dedupe_seq_tells_an_error_from_no_file) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	unsigned int none = 7, max = 7, denied = 7;
	struct capture c;
	char *out, *err;
	bool failed;
	int ret;

	exec(db, "begin; delete from files");
	failed = dbfile_max_dedupe_seq(db, &none);
	put_row(db, "/max/a", 77011, 1, 4096, 2000000000);
	put_row(db, "/max/b", 77012, 1, 4096, 5);
	failed |= dbfile_max_dedupe_seq(db, &max);
	capture_start(&c);
	sqlite3_set_authorizer(db->db, deny_function, "max");
	ret = dbfile_max_dedupe_seq(db, &denied);
	sqlite3_set_authorizer(db->db, NULL, NULL);
	capture_stop(&c, &out, &err);
	exec(db, "rollback");

	bool said = strstr(err, "highest dedupe generation") != NULL;

	g_free(out);
	g_free(err);
	mu_check(!failed);
	mu_assert_int_eq(0, (int)none);
	mu_assert_int_eq(2000000000, (int)max);
	mu_check(ret != 0);
	mu_assert_int_eq(0, (int)denied);
	mu_check(said);
}

/* The next generation with a file in it, strictly above the one asked for. A
 * query that fails is not "none". */
MU_TEST(test_dbfile_next_dedupe_seq_skips_empty_generations) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	unsigned int got[5], none = 7;
	bool failed = false;
	struct capture c;
	char *out, *err;
	int ret;

	exec(db, "create temp table old_seqs as select id, dedupe_seq from "
		 "files; update files set dedupe_seq = 0");
	put_row(db, "/next/a", 77001, 1, 4096, 5);
	put_row(db, "/next/b", 77002, 1, 4096, 2000000000);
	failed |= dbfile_next_dedupe_seq(db, 0, &got[0]);
	failed |= dbfile_next_dedupe_seq(db, 4, &got[1]);
	failed |= dbfile_next_dedupe_seq(db, 5, &got[2]);
	failed |= dbfile_next_dedupe_seq(db, 1999999999, &got[3]);
	failed |= dbfile_next_dedupe_seq(db, 2000000000, &got[4]);
	capture_start(&c);
	sqlite3_set_authorizer(db->db, deny_function, "min");
	ret = dbfile_next_dedupe_seq(db, 0, &none);
	sqlite3_set_authorizer(db->db, NULL, NULL);
	capture_stop(&c, &out, &err);
	exec(db, "delete from files where filename like '/next/%';"
		 "update files set dedupe_seq = (select dedupe_seq from "
		 "old_seqs o where o.id = files.id); drop table old_seqs");

	bool said = strstr(err, "next dedupe generation") != NULL;

	g_free(out);
	g_free(err);
	mu_check(ret != 0);
	mu_check(said);
	mu_check(!failed);
	mu_assert_int_eq(5, (int)got[0]);
	mu_assert_int_eq(5, (int)got[1]);
	mu_assert_int_eq(2000000000, (int)got[2]);
	mu_assert_int_eq(2000000000, (int)got[3]);
	mu_assert_int_eq(0, (int)got[4]);
}

MU_TEST(test_dbfile_files_are_unique_on_the_inode_pair) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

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
 * A file's hashes belong to it: dropping the row takes them with it. If they
 * stayed, pruning a deleted file would leave orphan hashes that match nothing
 * and are never collected.
 *
 * Driven through dbfile_remove_file_ids() rather than dbfile_remove_file(),
 * so it exercises what the prune after a scan (prune.c) calls. One of one is
 * past PRUNE_REBUILD_PCT, so this is the rebuild (prune_tables); the ON
 * DELETE CASCADE of the row-by-row delete is
 * test_dbfile_removing_a_few_files_deletes_them_with_their_hashes.
 */
MU_TEST(test_dbfile_removing_a_file_takes_its_hashes) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	int64_t id = put_file(db, "/tree/a", 1, 1);
	struct block_csum blocks[2] = { { .loff = 0 }, { .loff = 4096 } };
	struct extent_csum extents[1] = { { .loff = 0, .poff = 8192, .len = 8192 } };

	mu_check(dbfile_store_block_hashes(db, id, 2, blocks) == 0);
	mu_check(dbfile_store_extent_hashes(db, id, 1, extents) == 0);
	mu_check(stats_of(db).num_b_hashes == 2);
	mu_check(stats_of(db).num_e_hashes == 1);

	mu_check(dbfile_remove_file_ids(db, &id, 1) == 1);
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
 * A stored poff is the address of its row's whole extent, or 0. The block
 * search dedupes ranges within extents: a row matched by its offset alone got
 * the address of such a range, and the next run culled the file as if all of
 * the extent were there. Rows that only touch the range keep theirs, and so do
 * other files'.
 */
MU_TEST(test_dbfile_update_extent_poff_is_for_the_whole_row) {
	const uint64_t k = 1024, at = 1 << 20;
	const struct {
		uint64_t loff, len;
		uint64_t want[4];	/* poff per row / at; 9: the new one */
	} cases[] = {
		{   0,  64, { 9, 2, 3, 4 } },	/* a row */
		{ 256,  64, { 1, 2, 3, 9 } },
		{   0,  32, { 0, 2, 3, 4 } },	/* the start of one */
		{  64,   4, { 1, 0, 3, 4 } },
		{ 100,   4, { 1, 0, 3, 4 } },	/* inside, at the end */
		{ 124,   4, { 1, 0, 3, 4 } },
		{  96,  64, { 1, 0, 0, 4 } },	/* two, neither whole */
		{  32, 288, { 0, 0, 0, 0 } },	/* all */
		{ 192,  64, { 1, 2, 3, 4 } },	/* the hole before the last */
		{ 192,  68, { 1, 2, 3, 0 } },
		{ 320,  64, { 1, 2, 3, 4 } },	/* behind them */
	};
	struct extent_csum rows[4] = {
		{ .loff = 0,       .poff = at,     .len = 64 * k },
		{ .loff = 64 * k,  .poff = 2 * at, .len = 64 * k },
		{ .loff = 128 * k, .poff = 3 * at, .len = 64 * k },
		{ .loff = 256 * k, .poff = 4 * at, .len = 64 * k },
	};
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	int64_t other = put_file(db, "/poff/other", 1, 1);

	mu_check(dbfile_store_extent_hashes(db, other, 4, rows) == 0);
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		int64_t id = put_file(db, "/poff/f", 2, 1);
		char sql[128];

		mu_check(dbfile_remove_extent_hashes(db, id) == 0);
		mu_check(dbfile_store_extent_hashes(db, id, 4, rows) == 0);
		mu_check(dbfile_update_extent_poff(db, id, cases[i].loff * k,
						   cases[i].len * k,
						   9 * at) == 0);
		for (unsigned int r = 0; r < 4; r++) {
			snprintf(sql, sizeof(sql), "select poff from extents "
				 "where fileid = %" PRId64 " and loff = %"
				 PRIu64, id, rows[r].loff);
			mu_assert_int_eq((int)(100 * i + cases[i].want[r]),
					 (int)(100 * i +
					       dbfile_query_u64(db->db, sql) / at));
		}
		snprintf(sql, sizeof(sql), "select sum(poff) from extents "
			 "where fileid = %" PRId64, other);
		mu_check(dbfile_query_u64(db->db, sql) == 10 * at);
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	int64_t donor = put_file(db, "/snap/a", 1, 1);
	int64_t dst;
	struct block_csum blocks[2] = { { .loff = 0 }, { .loff = 4096 } };
	struct extent_csum extents[1] = { { .loff = 0, .poff = 4096, .len = 8192 } };

	mu_check(dbfile_store_block_hashes(db, donor, 2, blocks) == 0);
	mu_check(dbfile_store_extent_hashes(db, donor, 1, extents) == 0);

	/* The destination starts with no digest, the way a file does before it
	 * has been hashed. */
	dst = put_unscanned_file(db, "/snap/b", 2, 1);

	mu_check(dbfile_copy_scanned_file(db, dst, donor,
					  FILE_BLOCK_HASHES) == 0);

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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	mu_check(!memcmp(got.digest, digest, DIGEST_LEN));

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
 * Which hashes a row an older binary wrote has: its extent and block rows, plus
 * the two cases that have none to show. No run stores rows for an inlined file,
 * and whole-file dedupe deletes the extent rows of a group's members, which it
 * does only once the search indexes exist.
 */
MU_TEST(test_dbfile_stored_hash_kinds_go_by_the_rows) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct extent_csum ext = { .loff = 0, .poff = 4096, .len = 4096 };
	struct block_csum blk = { .loff = 0 };
	unsigned char digest[DIGEST_LEN];
	int64_t none = put_file(db, "/k/none", 1, 1);
	int64_t both = put_file(db, "/k/both", 2, 1);
	int64_t blocks = put_file(db, "/k/blocks", 3, 1);
	int64_t inlined = put_file(db, "/k/inlined", 4, 1);
	int64_t m1 = put_file(db, "/k/m1", 5, 1);
	int64_t m2 = put_file(db, "/k/m2", 6, 1);
	const unsigned int e = FILE_EXTENT_HASHES, b = FILE_BLOCK_HASHES;

	mu_check(!dbfile_store_extent_hashes(db, both, 1, &ext));
	mu_check(!dbfile_store_block_hashes(db, both, 1, &blk));
	mu_check(!dbfile_store_block_hashes(db, blocks, 1, &blk));
	mu_check(!dbfile_set_file_flags(db, inlined, FILE_INLINED));
	digest_of(digest, 5);
	mu_check(!dbfile_update_scanned_file(db, m2, digest, 0, 1));

	mu_check(dbfile_stored_hash_kinds(db, none) == 0);
	mu_check(dbfile_stored_hash_kinds(db, both) == (e | b));
	mu_check(dbfile_stored_hash_kinds(db, blocks) == b);
	mu_check(dbfile_stored_hash_kinds(db, inlined) == (e | b));
	mu_check(dbfile_stored_hash_kinds(db, m1) == 0);
	mu_check(dbfile_stored_hash_kinds(db, 999) == 0);

	/* m1 and m2 are a group whose extent rows a dedupe deleted. */
	mu_check(!dbfile_create_search_indexes(db));
	mu_check(dbfile_may_have_copy(db, m1));
	mu_check(dbfile_stored_hash_kinds(db, m1) == 0);
	mu_check(dbfile_stored_hash_kinds(db, m2) == 0);
}

/* Whether the hashfile knows a whole-file copy of the file, or a file of its size
 * that waits to be hashed: an inlined one is none, and without the search index
 * the answer is no. */
MU_TEST(test_dbfile_may_have_copy_asks_for_a_copy) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	int64_t a = put_dupe(db, "/g/a", 1, 81, 4096, 1, 0, 1);
	int64_t b = put_dupe(db, "/g/b", 2, 81, 4096, 1, 0, 1);
	int64_t lone = put_dupe(db, "/g/lone", 3, 82, 4096, 1, 0, 1);
	int64_t in = put_dupe(db, "/g/in", 4, 82, 4096, 1, FILE_INLINED, 1);
	int64_t pending;

	mu_check(!dbfile_may_have_copy(db, a));
	mu_check(!dbfile_create_search_indexes(db));
	mu_check(dbfile_may_have_copy(db, a));
	mu_check(dbfile_may_have_copy(db, b));
	mu_check(!dbfile_may_have_copy(db, lone));
	mu_check(!dbfile_may_have_copy(db, in));
	mu_check(!dbfile_may_have_copy(db, 999));

	pending = put_unscanned_file(db, "/g/pending", 5, 1);
	exec(db, "update files set size = 8192 where filename = '/g/pending'");
	mu_check(!dbfile_may_have_copy(db, lone));
	exec(db, "update files set size = 4096 where filename = '/g/pending'");
	mu_check(dbfile_may_have_copy(db, lone));
	mu_check(!dbfile_may_have_copy(db, pending));
}

/* A row without extent rows does not claim them (#469), nor lose anything
 * else; another file's keeps both. */
MU_TEST(test_dbfile_removing_extent_hashes_clears_their_flag) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct extent_csum ext = { .loff = 0, .poff = 4096, .len = 4096 };
	const unsigned int rest = FILE_SCAN_CHECKED | FILE_BLOCK_HASHES |
				  FILE_HAS_HOLE | FILE_HASH_KINDS_KNOWN;
	int64_t a = put_dupe(db, "/x/a", 1, 1, 4096, 1,
			     rest | FILE_EXTENT_HASHES, 1);
	int64_t b = put_dupe(db, "/x/b", 2, 1, 4096, 1,
			     rest | FILE_EXTENT_HASHES, 1);
	_cleanup_(file_cleanup) struct file got = {0}, other = {0};

	mu_check(!dbfile_store_extent_hashes(db, a, 1, &ext));
	mu_check(!dbfile_store_extent_hashes(db, b, 1, &ext));
	mu_check(!dbfile_remove_extent_hashes(db, a));
	mu_check(stats_of(db).num_e_hashes == 1);
	mu_check(!dbfile_describe_file(db, 1, 1, &got));
	mu_check(!dbfile_describe_file(db, 2, 1, &other));
	mu_check(got.flags == rest);
	mu_check(other.flags == (rest | FILE_EXTENT_HASHES));
}

/* One update per event, each bit alone, among all others, and missing. */
MU_TEST(test_dbfile_a_row_event_changes_the_row_as_the_rules_say) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	int64_t id = put_file(db, "/ev/a", 1, 1);
	int64_t other = put_file(db, "/ev/b", 2, 1);
	const unsigned int all = 2 * FILE_EXTENTS_KEPT - 1;
	unsigned int bad = 0;

	mu_check(!dbfile_set_file_flags(db, other, FILE_BLOCK_HASHES));
	for (unsigned int ev = 0; ev < ROW_EVENTS; ev++) {
		struct row_change c = row_change(ev);

		for (unsigned int bit = 1; bit <= all + 1; bit <<= 1) {
			const unsigned int flags[] = { bit & all, all & ~bit };

			for (unsigned int i = 0; i < 2; i++) {
				unsigned int want = (flags[i] | c.set) & ~c.clear;
				int before;
				uint64_t got;

				bad += !!dbfile_set_file_flags(db, id, flags[i]);
				before = sqlite3_total_changes(db->db);
				bad += !!dbfile_row_event(db, id, ev);
				/* A row that is so already is not written. */
				bad += sqlite3_total_changes(db->db) - before !=
				       (want != flags[i]);
				got = dbfile_query_u64(db->db, "select flags "
					"from files where filename = '/ev/a'");
				bad += got != want;
			}
		}
	}
	mu_check(bad == 0);
	mu_check(dbfile_query_u64(db->db, "select flags from files "
		 "where filename = '/ev/b'") == FILE_BLOCK_HASHES);
}

/*
 * The queries spell the flags as numbers. A file with no copy, whatever its
 * flags: the extent pass leaves out exactly those with kept rows, and of two
 * files the target is the one in a read-only subvolume, then the one with a hole.
 */
MU_TEST(test_dbfile_the_sql_reads_the_flags_as_the_rules_do) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	char sql[1024];

#define ALL_FLAGS							\
"with recursive f(flags, id, digest, size, nr_extents) as "		\
"(select 0, 1, null, 4096, 1 union all "				\
" select flags + 1, id + 1, null, 4096, 1 from f where flags < 4095) "
	mu_check(dbfile_query_u64(db->db, ALL_FLAGS "select count(*) from f") ==
		 2 * FILE_EXTENTS_KEPT);
	snprintf(sql, sizeof(sql), ALL_FLAGS "select count(*) from f "
		 "where (" EXTENTS_LEFT_OUT("f") ") <> (flags & %u <> 0)",
		 FILE_EXTENTS_KEPT);
	mu_check(dbfile_query_u64(db->db, sql) == 0);
	mu_check(dbfile_query_u64(db->db, ALL_FLAGS "select flags from f order by "
		 FILES_TARGET_ORDER("") " limit 1") ==
		 (FILE_RO_SUBVOL | FILE_HAS_HOLE));
	snprintf(sql, sizeof(sql), ALL_FLAGS "select flags from f where "
		 "not flags & %u order by " FILES_TARGET_ORDER("") " limit 1",
		 FILE_HAS_HOLE);
	mu_check(dbfile_query_u64(db->db, sql) == FILE_RO_SUBVOL);
#undef ALL_FLAGS
}

/* Dropping the block hashes leaves no row claiming them, and only that. */
MU_TEST(test_dbfile_dropping_block_hashes_clears_their_flag) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct block_csum blk = { .loff = 0 };
	int64_t a = put_file(db, "/d/a", 1, 1), z = put_file(db, "/d/z", 2, 1);
	const unsigned int rest = FILE_RO_SUBVOL | FILE_SCAN_CHECKED |
				  FILE_EXTENT_HASHES | FILE_HASH_KINDS_KNOWN;
	_cleanup_(file_cleanup) struct file got = {0};

	mu_check(!dbfile_store_block_hashes(db, a, 1, &blk));
	mu_check(!dbfile_set_file_flags(db, a, rest | FILE_BLOCK_HASHES));
	mu_check(!dbfile_set_file_flags(db, z, FILE_HASH_KINDS_KNOWN));
	/* Not inside a caller's transaction, which it would commit. */
	mu_check(!dbfile_group_begin(db));
	mu_check(dbfile_drop_block_hashes(db) == -1);
	mu_check(!dbfile_group_commit(db));
	mu_check(dbfile_drop_block_hashes(db) == 1);
	mu_check(stats_of(db).num_b_hashes == 0);
	mu_check(!dbfile_describe_file(db, 1, 1, &got));
	mu_check(got.flags == rest);
	mu_check(dbfile_query_u64(db->db, "select sum(flags) from files") ==
		 rest + FILE_HASH_KINDS_KNOWN);
	/* Nothing left open. */
	mu_check(!dbfile_group_open(db));

	/* Block hashes dropped by a binary that did not know the flag. */
	mu_check(!dbfile_set_file_flags(db, a, rest | FILE_BLOCK_HASHES));
	mu_check(dbfile_drop_block_hashes(db) == 0);
	mu_check(dbfile_query_u64(db->db, "select sum(flags) from files") ==
		 rest + FILE_HASH_KINDS_KNOWN);
}

/*
 * The run's handle answers the scan's lookups from its lookaside, not
 * malloc(): SQLite's default lookaside is all taken by the handle's prepared
 * statements, so each dbfile_describe_file() malloc'd two cursors and two
 * registers, 4 of a rerun's 6 allocations per file (HANDLE_LOOKASIDE_SLOTS).
 */
MU_TEST(test_dbfile_a_lookup_runs_in_the_handles_lookaside)
{
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(file_cleanup) struct file f = {0};
	int cur = 0, hit = 0, full = -1, used_peak = 0;

	if (file_set_filename(&f, "/tree/lookaside"))
		abort();
	f.ino = 4510; f.subvol = 4511; f.size = 1; f.mtime = 2;
	mu_check(dbfile_store_file_info(db, &f) > 0);

	/*
	 * Ubuntu 22.04's SQLite (3.37.2) never hands out lookaside memory, not
	 * even with its defaults: no slot was ever used after preparing and
	 * running the store, so there is nothing to check (the PPA's jammy
	 * build failed here). Elsewhere the store alone uses slots, with or
	 * without the handle's own lookaside.
	 */
	sqlite3_db_status(db->db, SQLITE_DBSTATUS_LOOKASIDE_USED, &cur,
			  &used_peak, 0);
	if (used_peak == 0) {
		printf("\n[skipped: SQLite %s hands out no lookaside memory]\n",
		       sqlite3_libversion());
		return;
	}

	sqlite3_db_status(db->db, SQLITE_DBSTATUS_LOOKASIDE_MISS_FULL, &cur,
			  &full, 1);
	sqlite3_db_status(db->db, SQLITE_DBSTATUS_LOOKASIDE_HIT, &cur, &hit, 1);
	for (unsigned int i = 0; i < 4; i++) {
		_cleanup_(file_cleanup) struct file got = {0};

		mu_check(dbfile_describe_file(db, 4510, 4511, &got) == 0);
		mu_check(got.size == 1);
	}
	sqlite3_db_status(db->db, SQLITE_DBSTATUS_LOOKASIDE_MISS_FULL, &cur,
			  &full, 0);
	sqlite3_db_status(db->db, SQLITE_DBSTATUS_LOOKASIDE_HIT, &cur, &hit, 0);
	mu_assert_int_eq(0, full);
	mu_check(hit > 0);
}

/*
 * Hashes carry the offsets that say where they came from, and the loaders join
 * on them. Asserting only the row *count* - which is what the first cut did -
 * leaves every bind index free: a block hash stored at the wrong loff still
 * counts as one row, and dedupe then compares the wrong parts of two files.
 */
MU_TEST(test_dbfile_hashes_round_trip_their_offsets) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
/* The rows dbfile_each_file_path() hands over, as "id:name;" pairs. */
static int log_path_row(const struct dbfile_path_row *row, void *priv)
{
	GString *log = priv;

	g_string_append_printf(log, "%lld:%s;", (long long)row->fileid,
			       row->filename);
	return 0;
}

/* skip() with its context: the modulus whose multiples it lets through. */
static bool skip_odd_ids(int64_t id, void *ctx)
{
	const int *mod = ctx;

	return mod && id % *mod;
}

static int stop_at_second_row(const struct dbfile_path_row *row, void *priv)
{
	int *calls = priv;

	(void)row;
	return ++*calls == 2 ? 7 : 0;
}

/*
 * The prune (prune.c) reads the files table through dbfile_each_file_path():
 * every row it does not skip, with its own id and name, in table order - the
 * order its gone-directory shortcut counts on to find a deleted tree's rows
 * adjacent.
 * Ids and names do not rise together, so a name-ordered walk shows.
 */
MU_TEST(test_dbfile_each_file_path_hands_every_row_in_table_order) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	g_autoptr(GString) log = g_string_new("");
	int calls = 0, two = 2;
	int64_t z = put_file(db, "/tree/z", 1, 1);
	int64_t a = put_file(db, "/tree/a", 2, 1);
	int64_t m = put_file(db, "/tree/m", 3, 1);
	g_autofree char *want = g_strdup_printf("%lld:/tree/z;%lld:/tree/a;"
						"%lld:/tree/m;", (long long)z,
						(long long)a, (long long)m);

	mu_check(dbfile_each_file_path(db, NULL, NULL, log_path_row, log) == 0);
	mu_assert_string_eq(want, log->str);

	/* A row skip() accepts is not handed over: the prune's seen-oracle. */
	g_free(want);
	want = g_strdup_printf("%lld:/tree/a;", (long long)a);
	mu_check(z % 2 == 1 && a % 2 == 0 && m % 2 == 1);
	g_string_truncate(log, 0);
	mu_check(dbfile_each_file_path(db, skip_odd_ids, &two, log_path_row,
				       log) == 0);
	mu_assert_string_eq(want, log->str);

	/* A nonzero return stops the walk and comes back as is. */
	mu_check(dbfile_each_file_path(db, NULL, NULL, stop_at_second_row,
				       &calls) == 7);
	mu_check(calls == 2);
}

/*
 * Two of three files gone: past PRUNE_REBUILD_PCT, so the removal copies the
 * survivor out and back instead of deleting the rest row by row. The survivor
 * must come back whole - hashes, checkpoint, and its extent rows in their old
 * order, which the loaders read as the election (#279) - while nothing of the
 * gone files does, and the run must go on with the cascade back on and the
 * search indexes the rebuild dropped put back.
 *
 * The survivor's extents are stored 8192 first, so their rowid order is not
 * the (fileid, loff, len) order an index walk would give back.
 */
MU_TEST(test_dbfile_removing_most_files_keeps_the_survivor_whole) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) void *state = malloc(running_checksum_state_size());
	struct scan_checkpoint cp = mkcheckpoint(state, NULL, 4096);
	struct block_csum blocks[2] = { { .loff = 0 }, { .loff = 4096 } };
	struct extent_csum head = { .loff = 0, .poff = 8192, .len = 8192 };
	struct extent_csum tail = { .loff = 8192, .poff = 65536, .len = 8192 };

	int64_t g1 = put_file(db, "/tree/absent-1", 1, 1);
	int64_t keep = put_file(db, "/tree/present", 2, 1);
	int64_t g2 = put_file(db, "/tree/absent-2", 3, 1);
	int64_t gone[] = { g1, g2 };

	/* Interleaved, so the survivor's rows sit between gone ones. */
	mu_check(dbfile_store_extent_hashes(db, g1, 1, &head) == 0);
	mu_check(dbfile_store_extent_hashes(db, keep, 1, &tail) == 0);
	mu_check(dbfile_store_extent_hashes(db, g2, 1, &head) == 0);
	mu_check(dbfile_store_extent_hashes(db, keep, 1, &head) == 0);
	mu_check(dbfile_store_block_hashes(db, g1, 2, blocks) == 0);
	mu_check(dbfile_store_block_hashes(db, keep, 2, blocks) == 0);
	mu_check(dbfile_store_checkpoint(db, g2, &cp) == 0);
	mu_check(dbfile_store_checkpoint(db, keep, &cp) == 0);
	mu_check(dbfile_create_search_indexes(db) == 0);

	mu_check(dbfile_remove_file_ids(db, gone, 2) == 2);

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
	/* Copied back, not deleted around: the survivor's extents are the
	 * table's first rows now (a row-by-row delete leaves rowid 2 and 4). */
	mu_check(dbfile_query_u64(db->db, "select max(rowid) from extents") == 2);

	mu_check(dbfile_query_u64(db->db, "pragma foreign_keys") == 1);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from sqlite_master where type = 'index' and "
		 "name in ('idx_blocks_digest', 'idx_extents_digest_len', "
		 "'idx_files_groups')") == 3);
}

/*
 * The rebuild puts back only search indexes that were there: a hashfile that
 * only runs looking for no duplicates scanned (-q without -d) has none, and a
 * prune of half its files must not build them for loads that never run.
 */
MU_TEST(test_dbfile_a_rebuild_builds_no_index_the_hashfile_lacked) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct extent_csum ext = { .loff = 0, .poff = 8192, .len = 8192 };
	int64_t gone[2], keep;

	mu_check(dbfile_exec(db->db, DROP_SEARCH_INDEXES) == 0);
	gone[0] = put_file(db, "/tree/absent-1", 1, 1);
	keep = put_file(db, "/tree/present", 2, 1);
	gone[1] = put_file(db, "/tree/absent-2", 3, 1);
	mu_check(dbfile_store_extent_hashes(db, gone[0], 1, &ext) == 0);
	mu_check(dbfile_store_extent_hashes(db, keep, 1, &ext) == 0);

	mu_check(dbfile_remove_file_ids(db, gone, 2) == 2);

	mu_check(stats_of(db).num_files == 1);
	/* Copied back, not deleted around (rowid 2): this was the rebuild. */
	mu_check(dbfile_query_u64(db->db, "select max(rowid) from extents") == 1);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from sqlite_master where type = 'index' and "
		 "name in ('idx_blocks_digest', 'idx_extents_digest_len', "
		 "'idx_files_groups')") == 0);
}

/*
 * PRUNE_REBUILD_PCT is inclusive: exactly half the files goes by rebuild, which
 * compacts rowids, and fewer goes row by row, which leaves the gaps. One
 * extent per file, so the extents' max(rowid) tells the two apart.
 */
static int64_t prune_half_put(struct dbhandle *db, const char *name,
			      uint64_t ino)
{
	struct extent_csum e = { .loff = 0, .poff = 4096 * ino, .len = 4096 };
	int64_t id = put_file(db, name, ino, 1);

	if (dbfile_store_extent_hashes(db, id, 1, &e))
		abort();
	return id;
}

MU_TEST(test_dbfile_removing_exactly_half_rebuilds) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	int64_t a = prune_half_put(db, "/half/a", 11);
	int64_t c;
	int64_t gone[2];

	(void)prune_half_put(db, "/half/b", 12);
	c = prune_half_put(db, "/half/c", 13);
	(void)prune_half_put(db, "/half/d", 14);
	gone[0] = a;
	gone[1] = c;
	mu_check(dbfile_remove_file_ids(db, gone, 2) == 2);
	mu_check(stats_of(db).num_files == 2);
	mu_check(dbfile_query_u64(db->db, "select max(rowid) from extents") == 2);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from files where filename = '/half/b'") == 1);
}

MU_TEST(test_dbfile_removing_under_half_deletes_row_by_row) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	int64_t a = prune_half_put(db, "/half/a", 21);
	int64_t c;
	int64_t gone[2];

	(void)prune_half_put(db, "/half/b", 22);
	c = prune_half_put(db, "/half/c", 23);
	(void)prune_half_put(db, "/half/d", 24);
	(void)prune_half_put(db, "/half/e", 25);
	gone[0] = a;
	gone[1] = c;
	mu_check(dbfile_remove_file_ids(db, gone, 2) == 2);
	mu_check(stats_of(db).num_files == 3);
	/* 2 of 5: deleted in place, so the last extent keeps rowid 5. */
	mu_check(dbfile_query_u64(db->db, "select max(rowid) from extents") == 5);
}

/*
 * One of three files gone: below PRUNE_REBUILD_PCT, so the rows go one by one
 * and the cascade has to take the gone file's hashes with them while the
 * others keep theirs - and the others' rows stay where they were.
 */
MU_TEST(test_dbfile_removing_a_few_files_deletes_them_with_their_hashes) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct extent_csum ext = { .loff = 0, .poff = 8192, .len = 8192 };

	int64_t ka = put_file(db, "/tree/a", 1, 1);
	int64_t gone = put_file(db, "/tree/absent-1", 2, 1);
	int64_t kb = put_file(db, "/tree/b", 3, 1);

	mu_check(dbfile_store_extent_hashes(db, ka, 1, &ext) == 0);
	mu_check(dbfile_store_extent_hashes(db, gone, 1, &ext) == 0);
	mu_check(dbfile_store_extent_hashes(db, kb, 1, &ext) == 0);

	mu_check(dbfile_remove_file_ids(db, &gone, 1) == 1);
	mu_check(stats_of(db).num_files == 2);
	mu_check(stats_of(db).num_e_hashes == 2);
	mu_check(dbfile_query_u64(db->db,
		 "select count(*) from extents where fileid not in (select id from files)") == 0);
	/* Deleted in place: kb's extent keeps rowid 3 (a rebuild makes it 2). */
	mu_check(dbfile_query_u64(db->db, "select max(rowid) from extents") == 3);

	/* Nothing to remove is no work and no error. */
	mu_check(dbfile_remove_file_ids(db, NULL, 0) == 0);
	mu_check(stats_of(db).num_files == 2);
}

/*
 * prune_by_rebuild() empties every table in prune_tables with foreign keys
 * off, so a table that references files and is missing from the list keeps
 * the gone files' rows forever. The schema is the one definition; hold the
 * list to it.
 */
MU_TEST(test_dbfile_prune_tables_are_every_child_of_files) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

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
 * The dedupe-phase row walks (dbfile_each_dupe_*, dbfile_file_pass_next()), with
 * no model at all: the rows in the order they are handed over. That order is the
 * target election (#197, #265, #279) - dedupe_load.c appends, and the dedupe
 * takes a group's first member as its target - so a walk that sorted, or a query
 * that lost a key, would hand the dedupe a different target with every row still
 * there.
 *
 * Each fixture is built so that every weaker order answers differently: ids,
 * generations, rowids and offsets disagree with one another. Rows use their own
 * generations, inodes and digests and are deleted at the end.
 */
struct row_log {
	char	buf[512];
	size_t	len;
	unsigned int n, stop_at;
	int	stop_ret;
};

static void row_logf(struct row_log *l, int64_t fileid, uint64_t off)
{
	l->len += snprintf(l->buf + l->len, sizeof(l->buf) - l->len, "%s%lld:%llu",
			   l->len ? " " : "", (long long)fileid,
			   (unsigned long long)off);
}

static int log_row_stop(struct row_log *l)
{
	return ++l->n == l->stop_at ? l->stop_ret : 0;
}

static int log_block_row(const struct dbfile_block_row *row, void *priv)
{
	row_logf(priv, row->fileid, row->loff);
	return log_row_stop(priv);
}

static int log_extent_row(const struct dbfile_extent_row *row, void *priv)
{
	row_logf(priv, row->fileid, row->loff);
	return log_row_stop(priv);
}

/* The whole-file pass (dbfile_groups.c), its groups from the new files or from
 * the walk, whatever it would choose itself. */
static struct dbfile_file_pass *groups_open(struct dbhandle *db,
					    const struct file_pass *fp,
					    unsigned int max, bool few)
{
	struct dbfile_file_pass *p = new_pass(db, fp, max);

	if (open_pass(p, few))
		abort();
	return p;
}

static void groups_end(struct dbfile_file_pass **p)
{
	dbfile_file_pass_end(*p);
}

/* id:size=name, then `+` when the row has a digest and `-` when not. */
static int log_file_row(const struct dbfile_file_row *row, void *priv)
{
	struct row_log *l = priv;

	row_logf(l, row->fileid, row->size);
	l->len += snprintf(l->buf + l->len, sizeof(l->buf) - l->len, "=%s%c",
			   row->filename, row->digest ? '+' : '-');
	return log_row_stop(l);
}

static void put_rows_extent(struct dbhandle *db, int64_t id, uint64_t loff,
			    const unsigned char *digest)
{
	struct extent_csum e = { .loff = loff, .poff = 4096 * (uint64_t)id + loff,
				 .len = 4096 };

	memcpy(e.digest, digest, DIGEST_LEN);
	if (dbfile_store_extent_hashes(db, id, 1, &e))
		abort();
}

static void put_rows_block(struct dbhandle *db, int64_t id, uint64_t loff,
			   const unsigned char *digest)
{
	struct block_csum b = { .loff = loff };

	memcpy(b.digest, digest, DIGEST_LEN);
	if (dbfile_store_block_hashes(db, id, 1, &b))
		abort();
}

/*
 * Extents, window (3100, 3102]: the anchor, then the window's rows by
 * generation, file id and rowid.
 *
 *   p      generation 3102, lowest id, rows at 8192 then 0 (rowid order)
 *   q      generation 3101, rows at 4096
 *   old_a  generation 3100, its extent stored first (lowest older rowid)
 *   old_b  generation 3099, highest id: the anchor, on generation alone
 *
 * So: old_b, q, p:8192, p:0. Ordering the window by file id puts p before q;
 * anchoring on the lowest rowid or file id picks old_a; anchoring nothing puts
 * the old copy last or nowhere; ordering by offset swaps p's rows.
 */
MU_TEST(test_dbfile_extent_rows_come_anchor_first_in_the_elected_order) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct row_log log = {0};
	unsigned char dg[DIGEST_LEN];
	char want[256];
	int64_t p, q, old_a, old_b;

	digest_of(dg, 3100);
	p = put_dupe(db, "/rows/p", 3101, 3101, 65536, 3102, 0, 2);
	q = put_dupe(db, "/rows/q", 3102, 3102, 65536, 3101, 0, 1);
	old_a = put_dupe(db, "/rows/old_a", 3103, 3103, 65536, 3100, 0, 1);
	old_b = put_dupe(db, "/rows/old_b", 3104, 3104, 65536, 3099, 0, 1);
	put_rows_extent(db, old_a, 0, dg);
	put_rows_extent(db, p, 8192, dg);
	put_rows_extent(db, old_b, 0, dg);
	put_rows_extent(db, q, 4096, dg);
	put_rows_extent(db, p, 0, dg);

	mu_check(dbfile_each_dupe_extent(db, 3100, 3102, log_extent_row,
					 &log) == 0);
	snprintf(want, sizeof(want), "%lld:0 %lld:4096 %lld:8192 %lld:0",
		 (long long)old_b, (long long)q, (long long)p, (long long)p);
	mu_assert_string_eq(want, log.buf);
	mu_check(log.n == 4);

	/* A callback that says stop is obeyed, and its answer comes back. */
	memset(&log, 0, sizeof(log));
	log.stop_at = 2;
	log.stop_ret = 77;
	mu_check(dbfile_each_dupe_extent(db, 3100, 3102, log_extent_row,
					 &log) == 77);
	mu_check(log.n == 2);

	exec(db, "delete from files where filename like '/rows/%'");
}

/*
 * Blocks, window (3200, 3202]: the anchor (lowest older rowid), then the
 * window's rows by file id and rowid - no generation key, unlike extents.
 *
 *   p    generation 3202, lowest id, rows at 8192 then 0
 *   q    generation 3201, rows at 4096
 *   old  generation 3200, highest id
 *
 * So: old, p:8192, p:0, q. Without the anchor key old comes last; by
 * generation q comes first; by offset p's rows swap.
 */
MU_TEST(test_dbfile_block_rows_come_anchor_first_then_by_file) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct row_log log = {0};
	unsigned char dg[DIGEST_LEN];
	char want[256];
	int64_t p, q, old;

	digest_of(dg, 3200);
	p = put_dupe(db, "/rows/p", 3201, 3201, 65536, 3202, 0, 2);
	q = put_dupe(db, "/rows/q", 3202, 3202, 65536, 3201, 0, 1);
	old = put_dupe(db, "/rows/old", 3203, 3203, 65536, 3200, 0, 1);
	put_rows_block(db, p, 8192, dg);
	put_rows_block(db, q, 4096, dg);
	put_rows_block(db, old, 0, dg);
	put_rows_block(db, p, 0, dg);

	mu_check(dbfile_each_dupe_block(db, 3200, 3202, log_block_row,
					&log) == 0);
	snprintf(want, sizeof(want), "%lld:0 %lld:8192 %lld:0 %lld:4096",
		 (long long)old, (long long)p, (long long)p, (long long)q);
	mu_assert_string_eq(want, log.buf);

	memset(&log, 0, sizeof(log));
	log.stop_at = 3;
	log.stop_ret = 78;
	mu_check(dbfile_each_dupe_block(db, 3200, 3202, log_block_row,
					&log) == 78);
	mu_check(log.n == 3);

	exec(db, "delete from files where filename like '/rows/%'");
}

/*
 * Whole files of generation 3301: the elected target, then the rest by id.
 * c is stored last (highest id) but has the fewest extents, so it leads; a
 * and b follow in id order, not by extent count (b has fewer than a).
 * The row carries the file's name, size and digest, and a lookup by id reads
 * the same row without a digest.
 */
MU_TEST(test_dbfile_file_rows_come_target_first_then_by_id) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	const struct file_pass fp = { .lo = 3300, .hi = 3301 };
	struct row_log log = {0};
	char want[256];
	int64_t a, b, c;

	a = put_dupe(db, "/rows/a", 3301, 3300, 12288, 3301, 0, 5);
	b = put_dupe(db, "/rows/b", 3302, 3300, 12288, 3301, 0, 3);
	c = put_dupe(db, "/rows/c", 3303, 3300, 12288, 3301, 0, 1);

	for (int few = 0; few < 2; few++) {
		_cleanup_(groups_end) struct dbfile_file_pass *p =
			groups_open(db, &fp, 1024, few);
		bool more = true;

		memset(&log, 0, sizeof(log));
		mu_check(dbfile_file_pass_next(p, log_file_row, &log,
					       &more) == 0);
		mu_check(!more);
		snprintf(want, sizeof(want), "%lld:12288=/rows/c+ "
			 "%lld:12288=/rows/a+ %lld:12288=/rows/b+",
			 (long long)c, (long long)a, (long long)b);
		mu_assert_string_eq(want, log.buf);
	}
	{
		_cleanup_(groups_end) struct dbfile_file_pass *p =
			groups_open(db, &fp, 1024, false);
		struct file_group_key done;
		bool more = true;

		memset(&log, 0, sizeof(log));
		log.stop_at = 1;
		log.stop_ret = 79;
		mu_check(dbfile_file_pass_next(p, log_file_row, &log,
					       &more) == 79);
		mu_check(log.n == 1 && !more);
		mu_check(!dbfile_file_pass_done(p, &done));
	}
	log.stop_at = 2;
	log.stop_ret = 80;
	mu_check(dbfile_get_file_row(db, a, log_file_row, &log) == 80);
	mu_check(log.n == 2);

	/* By id: one row; an id with no row calls nothing. */
	memset(&log, 0, sizeof(log));
	mu_check(dbfile_get_file_row(db, b, log_file_row, &log) == 0);
	mu_check(dbfile_get_file_row(db, c + 999, log_file_row, &log) == 0);
	snprintf(want, sizeof(want), "%lld:12288=/rows/b-", (long long)b);
	mu_assert_string_eq(want, log.buf);
	mu_check(log.n == 1);

	exec(db, "delete from files where filename like '/rows/%'");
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

/* The estimate with one whole-file pass, over all that is newer than files_lo. */
static void count_work(struct dbhandle *db, unsigned int files_lo,
		       unsigned int extents_lo, bool whole_file_only,
		       uint64_t *groups, uint64_t *bytes)
{
	const struct file_pass pass = { .lo = files_lo, .hi = UINT_MAX };

	dbfile_count_dupe_work(db, &pass, 1, extents_lo, whole_file_only,
			       groups, bytes);
}

MU_TEST(test_the_work_estimate_counts_only_groups_with_a_new_member) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	uint64_t groups, bytes, both;

	work_put(db);

	count_work(db, 90, 90, true, &groups, &bytes);
	mu_check(groups == 3);				/* W1, W2, W4 */
	mu_check(bytes == 1000 + 20000 + 2 * 4000000);

	count_work(db, 90, 90, false, &groups, &bytes);
	mu_check(groups == 3);				/* the larger of 3 and 3 */
	mu_check(bytes == 1000 + 20000 + 2 * 4000000	/* whole files */
			  + 4096 + 8192 + 2 * 131072);	/* E1, E2, E5 */

	/* Each kind from its own mark: nothing is newer than 91. */
	count_work(db, 90, 91, false, &groups, &bytes);
	mu_check(bytes == 1000 + 20000 + 2 * 4000000);
	count_work(db, 91, 90, false, &groups, &bytes);
	mu_check(bytes == 4096 + 8192 + 2 * 131072);
	count_work(db, 0, 91, true, &groups, &bytes);
	count_work(db, 0, 91, false, &groups, &both);
	mu_check(bytes > 0 && both == bytes);

	work_cleanup(db);
}

/*
 * Three sparse files of 4 EiB, and four of 1 PiB: a group's work is cut at
 * PDEDUPE_GROUP_WORK_MAX as dext_work() cuts it, and the sum does not overflow
 * SQLite's integers, which fails the query and leaves no total at all.
 */
MU_TEST(test_the_work_estimate_cuts_a_groups_work) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	const uint64_t pib = 1ULL << 50;
	uint64_t groups, bytes;
	char name[32];

	for (unsigned int i = 0; i < 9; i++) {
		snprintf(name, sizeof(name), "/work/huge%u", i);
		put_dupe(db, name, 340 + i, i < 3 ? 341 : i < 7 ? 342 : 343,
			 i < 3 ? 1ULL << 62 : i < 7 ? pib : 5000, 91, 0, 1);
	}
	count_work(db, 90, 90, true, &groups, &bytes);
	mu_check(groups == 3);
	mu_check(bytes == 2 * pib + 5000);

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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	uint64_t fg0, fb0, g0, b0, fg1, fb1, g1, b1;

	count_work(db, 0, 0, true, &fg0, &fb0);
	count_work(db, 0, 0, false, &g0, &b0);
	work_put(db);
	count_work(db, 0, 0, true, &fg1, &fb1);
	count_work(db, 0, 0, false, &g1, &b1);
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
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) struct file_extent *got = NULL;
	unsigned char uniq[DIGEST_LEN], shared[DIGEST_LEN];
	struct extent_csum mine[3], theirs[1];
	unsigned int n = 99;
	int64_t a, b;

	free_all_filerecs();
	a = put_dupe(db, "/tree/a", 1, 7, 65536, 1, 0, 3);
	b = put_dupe(db, "/tree/b", 2, 8, 65536, 1, 0, 1);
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

	mu_check(dbfile_load_nondupe_file_extents(db, a, 0, &got, &n) == 0);
	mu_check(n == 2);		/* the shared one is not a candidate */
	mu_check(got != NULL);

	/* All three columns, paired - a loader reading len where poff is
	 * returns the right number of extents describing the wrong bytes. */
	mu_check(got[0].loff == 0 && got[0].poff == 4096 && got[0].len == 4096);
	mu_check(got[1].loff == 8192 && got[1].poff == 16384 && got[1].len == 8192);

	/* In the order of the offsets, whatever that of the rows. */
	freep(&got);
	exec(db, "update extents set loff = 12288 where loff = 0 and poff = 4096");
	mu_check(dbfile_load_nondupe_file_extents(db, a, 0, &got, &n) == 0);
	mu_check(n == 2 && got[0].loff == 8192 && got[1].loff == 12288);

	/* None once the file's generation is behind the window. */
	freep(&got);
	mu_check(dbfile_load_nondupe_file_extents(db, a, 1, &got, &n) == 0);
	mu_check(n == 0);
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
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) struct file_extent *got = NULL;
	struct extent_csum ext[40];
	unsigned int n = 0;
	int64_t a;

	free_all_filerecs();
	a = put_dupe(db, "/tree/a", 1, 7, 1u << 20, 1, 0, 40);

	for (unsigned int i = 0; i < ARRAY_SIZE(ext); i++) {
		ext[i].loff = i * 4096;
		ext[i].poff = (i + 100) * 4096;
		ext[i].len = 4096;
		digest_of(ext[i].digest, 100 + i);	/* all distinct */
	}
	mu_check(dbfile_store_extent_hashes(db, a, ARRAY_SIZE(ext), ext) == 0);

	mu_check(dbfile_load_nondupe_file_extents(db, a, 0, &got, &n) == 0);
	mu_check(n == ARRAY_SIZE(ext));

	/* Every one of them, at its own offsets: a lost tail would still leave
	 * a plausible array of a plausible length. */
	for (unsigned int i = 0; i < n; i++) {
		mu_check(got[i].loff == i * 4096);
		mu_check(got[i].poff == (i + 100) * 4096);
		mu_check(got[i].len == 4096);
	}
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
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct file_extent *got = (struct file_extent *)0x1;
	struct extent_csum ext[64];
	unsigned int n = 12345;
	int64_t a;

	free_all_filerecs();
	a = put_dupe(db, "/tree/interrupted", 1, 71, 1u << 20, 1, 0, 64);

	for (unsigned int i = 0; i < ARRAY_SIZE(ext); i++) {
		ext[i].loff = i * 4096;
		ext[i].poff = (i + 700) * 4096;
		ext[i].len = 4096;
		digest_of(ext[i].digest, 700 + i);	/* all distinct */
	}
	mu_check(dbfile_store_extent_hashes(db, a, ARRAY_SIZE(ext), ext) == 0);

	db_abort_queries_after(db, 4000);
	mu_check(dbfile_load_nondupe_file_extents(db, a, 0, &got, &n) != 0);
	db_allow_queries(db);

	/* Both, because clearing one and not the other is its own footgun: a
	 * partial count beside a NULL pointer reads as an array to walk. */
	mu_check(got == NULL);
	mu_check(n == 0);
}

/*
 * A file whose every extent is shared has no candidates, and says so with a
 * count of zero rather than by leaving the caller's count untouched -
 * find_dupes tests `!num_extents` before it looks at the array.
 */
MU_TEST(test_a_file_with_nothing_unique_yields_no_nondupe_extents) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) struct file_extent *got = NULL;
	unsigned char dg[DIGEST_LEN];
	struct extent_csum mine[1], theirs[1];
	unsigned int n = 99;			/* must be overwritten */
	int64_t a, b;

	free_all_filerecs();
	a = put_dupe(db, "/tree/a", 1, 7, 4096, 1, 0, 1);
	b = put_dupe(db, "/tree/b", 2, 8, 4096, 1, 0, 1);
	digest_of(dg, 21);

	mine[0].loff = 0;   mine[0].poff = 4096;  mine[0].len = 4096;
	memcpy(mine[0].digest, dg, DIGEST_LEN);
	theirs[0].loff = 0; theirs[0].poff = 8192; theirs[0].len = 4096;
	memcpy(theirs[0].digest, dg, DIGEST_LEN);
	mu_check(dbfile_store_extent_hashes(db, a, 1, mine) == 0);
	mu_check(dbfile_store_extent_hashes(db, b, 1, theirs) == 0);

	mu_check(dbfile_load_nondupe_file_extents(db, a, 0, &got, &n) == 0);
	mu_check(n == 0);
	mu_check(got == NULL);		/* nothing allocated, nothing to free */
}

/*
 * #357: whole-file group members count as having no extent rows, on both
 * sides, whether or not the whole-file dedupe has dropped them yet.
 *
 * The extent loader leaves members out too (FILEDUP_MEMBER). Reading their rows
 * made the answer depend on whether that dedupe had committed. Here the rows are
 * all still there, as in a run without -d, so each answer must already be the
 * one the dropped rows give.
 *
 * a's middle extent is also w1's, and w1 is in a whole-file group: it is a
 * start. a's last extent is also c's, and c is in no group: still not one.
 * w2, the other member, has an extent no one else has, and still yields
 * nothing - once committed it has no rows at all.
 */
MU_TEST(test_nondupe_extents_ignore_whole_file_members) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(freep) struct file_extent *got = NULL;
	_cleanup_(freep) struct file_extent *gw = NULL;
	struct extent_csum mine[3], w1x[1], w2x[1], cx[1];
	unsigned int n = 99, nw = 99;
	int64_t a, w1, w2, c;

	free_all_filerecs();
	a = put_dupe(db, "/tree/a", 1, 41, 65536, 1, 0, 3);
	w1 = put_dupe(db, "/tree/w1", 2, 42, 8192, 1, 0, 1);
	w2 = put_dupe(db, "/tree/w2", 3, 42, 8192, 1, 0, 1);
	c = put_dupe(db, "/tree/c", 4, 43, 16384, 1, 0, 1);

	mine[0].loff = 0;      mine[0].poff = 4096;  mine[0].len = 4096;
	digest_of(mine[0].digest, 51);			/* a's alone */
	mine[1].loff = 4096;   mine[1].poff = 12288; mine[1].len = 8192;
	digest_of(mine[1].digest, 52);			/* also w1's */
	mine[2].loff = 12288;  mine[2].poff = 40960; mine[2].len = 4096;
	digest_of(mine[2].digest, 53);			/* also c's */
	w1x[0].loff = 0;  w1x[0].poff = 81920;  w1x[0].len = 8192;
	digest_of(w1x[0].digest, 52);
	w2x[0].loff = 0;  w2x[0].poff = 90112;  w2x[0].len = 8192;
	digest_of(w2x[0].digest, 54);			/* w2's alone */
	cx[0].loff = 8192; cx[0].poff = 98304;  cx[0].len = 4096;
	digest_of(cx[0].digest, 53);

	mu_check(dbfile_store_extent_hashes(db, a, 3, mine) == 0);
	mu_check(dbfile_store_extent_hashes(db, w1, 1, w1x) == 0);
	mu_check(dbfile_store_extent_hashes(db, w2, 1, w2x) == 0);
	mu_check(dbfile_store_extent_hashes(db, c, 1, cx) == 0);

	mu_check(dbfile_load_nondupe_file_extents(db, a, 0, &got, &n) == 0);
	mu_check(n == 2);
	mu_check(got != NULL);
	mu_check(got[0].loff == 0 && got[0].poff == 4096 && got[0].len == 4096);
	mu_check(got[1].loff == 4096 && got[1].poff == 12288 &&
		 got[1].len == 8192);

	mu_check(dbfile_load_nondupe_file_extents(db, w2, 0, &gw, &nw) == 0);
	mu_check(nw == 0);
}

/*
 * What every `perror_sqlite` + `goto out` pair is for.
 *
 * src/dbfile_*.c have 82 of them and until now no unit test reached one: they
 * guard a bind or a step failing, which a healthy in-memory database never
 * does. The residue was triaged as needing a fault-injection seam - and the seam is
 * sqlite's own `query_only`, which needs no change to the product.
 *
 * The invariant is the one that matters for a cache nothing downstream
 * validates. A hashfile is not checked by anything that reads it, so a write
 * that failed and *said so* costs one re-hash, while a write that failed and
 * returned success produces a run that exits 0, looks correct, and has a hole
 * in it. Every one of these asserts the first and would fail on the second.
 */
MU_TEST(test_a_refused_write_is_reported_rather_than_swallowed) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
	memset(&block, 0, sizeof(block));
	mu_check(dbfile_store_block_hashes(db, fileid, 1, &block) == 0);

	db_refuse_writes(db);

	mu_assert(dbfile_drop_block_hashes(db) == -1,
		  "a refused prune of the block hashes reported a count");
	mu_assert(!dbfile_group_open(db),
		  "a refused prune left its transaction open");
	mu_assert(dbfile_set_file_flags(db, fileid, 1) != 0,
		  "a refused flags update reported success");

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
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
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
 * Where a whole-file pass was stopped goes into the config and comes back, and
 * is gone once the pass is done. Whatever is not all of a possible place reads
 * as none, which only makes the pass start over: a place that is taken for one
 * has files counted as deduped that nobody looked at.
 */
MU_TEST(test_dbfile_the_place_of_an_unfinished_pass) {
#define SET(KEY, VAL) "update config set keyval = " VAL " where keyname = '" KEY "'"
	static const char *const no_place[] = {
		SET("file_pass_sequence", "3"),		/* the watermark */
		SET("file_pass_sequence", "-7"),
		SET("file_pass_sequence", "1073741824"),
		SET("file_pass_sequence", "4294967303"),
		SET("file_pass_sequence", "'7'"),
		SET("file_pass_sequence", "null"),
		SET("file_pass_size", "-1"),
		SET("file_pass_size", "'big'"),
		SET("file_pass_digest", "x'0102'"),
		SET("file_pass_digest", "zeroblob(17)"),
		SET("file_pass_digest", "null"),
		"delete from config where keyname = 'file_pass_sequence'",
		"delete from config where keyname = 'file_pass_size'",
		"delete from config where keyname = 'file_pass_digest'",
		SET("version_minor", "0"),
		"delete from config where keyname = 'version_minor'",
	};
	static const char *const a_place[] = {
		SET("file_pass_sequence", "4"),
		SET("file_pass_sequence", "1073741823"),
		SET("file_pass_size", "0"),
	};
#undef SET
	const struct dbfile_unfinished want = place_of(7, 0xa5, 1ULL << 40);
	const struct dbfile_unfinished none = {0};
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	struct dbfile_config cfg, got;

	of_begin(&f);
	db = dbfile_open_handle(f.path);
	mu_check(db != NULL);
	mu_check(dbfile_get_config(db, &cfg) == 0);
	mu_check(same_place(&none, &cfg.unfinished));
	mu_assert_int_eq(0, (int)dbfile_config_top_seq(&cfg));
	cfg.dedupe_seq = 3;
	mu_assert_int_eq(3, (int)dbfile_config_top_seq(&cfg));
	cfg.unfinished = want;
	mu_assert_int_eq(7, (int)dbfile_config_top_seq(&cfg));
	mu_check(dbfile_sync_config(db, &cfg) == 0);
	mu_check(dbfile_get_config(db, &got) == 0);
	mu_check(same_place(&want, &got.unfinished));
	mu_assert_int_eq(3, (int)got.dedupe_seq);

	for (size_t i = 0; i < ARRAY_SIZE(no_place) + ARRAY_SIZE(a_place); i++) {
		bool sound = i >= ARRAY_SIZE(no_place);

		exec(db, "savepoint t");
		exec(db, sound ? a_place[i - ARRAY_SIZE(no_place)] : no_place[i]);
		got.unfinished = want;
		mu_check(dbfile_get_config(db, &got) == 0);
		mu_assert_int_eq(3, (int)got.dedupe_seq);
		if (!sound && !same_place(&none, &got.unfinished))
			printf("a place after: %s\n", no_place[i]);
		mu_check(same_place(&none, &got.unfinished) == !sound);
		exec(db, "rollback to t; release t");
	}

	cfg.unfinished = none;
	mu_check(dbfile_sync_config(db, &cfg) == 0);
	mu_check(rows(db, "config where keyname like 'file_pass%'") == 0);
}

/*
 * A 1.16.1 run that was at work during the upgrade leaves a 5.0 file with a place
 * in it. The scan that upgrades it again must remove it: later opens find a 5.1
 * file, and the files 1.16.1 numbered since are below the place's generation.
 */
MU_TEST(test_dbfile_an_upgrade_removes_the_place_of_a_pass) {
	const struct dbfile_unfinished none = {0};
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	struct dbfile_config cfg;

	of_begin(&f);
	db = of_open(&f, OPEN_SCAN, false);
	mu_check(db != NULL);
	mu_check(dbfile_get_config(db, &cfg) == 0);
	cfg.dedupe_seq = 3;
	cfg.unfinished = place_of(7, 0xa5, 4096);
	mu_check(dbfile_sync_config(db, &cfg) == 0);
	mu_check(rows(db, "config where keyname like 'file_pass%'") == 3);
	exec(db, "update config set keyval = 0 where keyname = 'version_minor'");
	dbfile_close_handle(db);

	db = of_open(&f, OPEN_SCAN, false);
	mu_check(db != NULL);
	mu_assert_int_eq(DB_FILE_MINOR, (int)config_u64(db, "version_minor"));
	mu_check(rows(db, "config where keyname like 'file_pass%'") == 0);
	mu_check(dbfile_get_config(db, &cfg) == 0);
	mu_check(same_place(&none, &cfg.unfinished));
	mu_assert_int_eq(3, (int)cfg.dedupe_seq);
}

/*
 * A config of which one key could not be read is an error, not a config
 * without that key: the file would get the other path hash, or its unfinished
 * pass would start over.
 */
MU_TEST(test_dbfile_a_config_that_cannot_be_read_is_an_error) {
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	struct dbfile_config want, got;
	int at = 0, left;
	unsigned int failed = 0, wrong = 0;
	struct capture c;
	char *out, *err;

	of_begin(&f);
	db = dbfile_open_handle(f.path);
	mu_check(db != NULL);
	mu_check(dbfile_get_config(db, &want) == 0);
	want.dedupe_seq = 5;
	want.extent_seq = 4;
	want.block_seq = 3;
	want.unfinished = place_of(7, 0xa5, 4096);
	memset(want.fs_uuid, 7, sizeof(want.fs_uuid));
	mu_check(dbfile_sync_config(db, &want) == 0);
	mu_check(want.path_hash == PATH_HASH_CLUSTERED);

	capture_start(&c);
	do {
		left = ++at;
		db_abort_nth_step(db, &left);
		if (dbfile_get_config(db, &got))
			failed++;
		else if (got.path_hash != want.path_hash ||
			 got.dedupe_seq != 5 || got.extent_seq != 4 ||
			 got.block_seq != 3 ||
			 !same_place(&got.unfinished, &want.unfinished) ||
			 memcmp(got.fs_uuid, want.fs_uuid, sizeof(want.fs_uuid)))
			wrong++;
	} while (!left && at < 5000);
	db_allow_queries(db);
	capture_stop(&c, &out, &err);
	g_free(out);
	g_free(err);
	mu_check(at < 5000);
	mu_check(failed > 30);
	mu_assert_int_eq(0, (int)wrong);
}

static int count_commit(void *n)
{
	++*(int *)n;
	return 0;
}

/*
 * The config goes into the file at once: with the watermark written and not the
 * place, or half of that, a killed run would leave what never was. In the open
 * transaction, if there is one, which a failure does not end.
 */
MU_TEST(test_dbfile_the_config_is_stored_all_or_nothing) {
	_cleanup_(of_end) struct open_fixture f;
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = NULL;
	struct dbfile_config cfg, got;
	int commits = 0;

	of_begin(&f);
	db = dbfile_open_handle(f.path);
	mu_check(db != NULL);
	mu_check(dbfile_get_config(db, &cfg) == 0);
	cfg.dedupe_seq = cfg.extent_seq = 3;
	cfg.unfinished = place_of(7, 1, 4096);
	sqlite3_commit_hook(db->db, count_commit, &commits);
	mu_check(dbfile_sync_config(db, &cfg) == 0);
	mu_assert_int_eq(1, commits);

	exec(db, "create temp trigger t before insert on config when "
		 "new.keyname = 'file_pass_digest' "
		 "begin select raise(abort, 'planted'); end");
	cfg.dedupe_seq = 4;
	cfg.unfinished = place_of(8, 2, 8192);
	for (int in_trans = 0; in_trans < 2; in_trans++) {
		char *out, *err;
		struct capture c;
		int ret;

		if (in_trans)
			exec(db, "begin");
		capture_start(&c);
		ret = dbfile_sync_config(db, &cfg);
		capture_stop(&c, &out, &err);
		g_free(out);
		g_free(err);
		mu_check(ret != 0);
		mu_check(sqlite3_get_autocommit(db->db) == !in_trans);
		if (in_trans)
			exec(db, "commit");
		mu_check(dbfile_get_config(db, &got) == 0);
		mu_assert_int_eq(3, (int)got.dedupe_seq);
		mu_assert_int_eq(7, (int)got.unfinished.hi);
		mu_check(got.unfinished.last.size == 4096);
	}
	sqlite3_commit_hook(db->db, NULL, NULL);

	/* And with the transaction, without a word, when it works. */
	exec(db, "drop trigger t; begin");
	{
		char *out, *err;
		struct capture c;
		bool silent;
		int ret;

		capture_start(&c);
		ret = dbfile_sync_config(db, &cfg);
		capture_stop(&c, &out, &err);
		silent = !*out && !*err;
		g_free(out);
		g_free(err);
		mu_check(ret == 0 && silent);
	}
	mu_check(!sqlite3_get_autocommit(db->db));
	exec(db, "commit");
	mu_check(dbfile_get_config(db, &got) == 0);
	mu_assert_int_eq(8, (int)got.unfinished.hi);
}

/*
 * The hashfile format, pinned against a checked-in golden file
 * (tests/unit/golden/hashfile-schema.txt), so that moving code around in
 * src/dbfile_*.c cannot change what an older or a newer binary finds on disk. The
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
#define GOLDEN_IS_NEW_KEY "keyname not in (select keyname from golden_keys)"
#define GOLDEN_NEW_KEYS "where " GOLDEN_IS_NEW_KEY

/* The dump of a fresh hashfile at `path`, or NULL with the reason in *err. */
static char *golden_dump(const char *path, char **err)
{
	struct dbhandle *db;
	struct dbfile_config cfg;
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

	/* And one whose whole-file pass was stopped. */
	ok = ok && golden_exec(db->db, "insert into golden_keys select keyname "
			       "from main.config where " GOLDEN_IS_NEW_KEY, err);
	if (ok && (dbfile_get_config(db, &cfg) ||
		   (cfg.unfinished = place_of(9, 0xa5, 12288), 0) ||
		   dbfile_sync_config(db, &cfg))) {
		*err = g_strdup_printf("dbfile_sync_config(): %s",
				       sqlite3_errmsg(db->db));
		ok = false;
	}
	g_string_append(out,
			"\n[config: added by an unfinished whole-file pass]\n");
	ok = ok && golden_rows(db->db, out,
			       GOLDEN_CONFIG_SQL(GOLDEN_NEW_KEYS), err);

	/* And one that was a 5.0 file. */
	ok = ok && golden_exec(db->db, "insert into golden_keys select keyname "
			       "from main.config where " GOLDEN_IS_NEW_KEY, err);
	ok = ok && golden_exec(db->db, "update config set keyval = 0 where "
			       "keyname = 'version_minor'", err);
	if (ok) {
		struct dbhandle *scan = dbfile_open_scan_handle((char *)path,
								false);

		if (!scan) {
			*err = g_strdup("dbfile_open_scan_handle() failed");
			ok = false;
		}
		dbfile_close_handle(scan);
	}
	g_string_append(out, "\n[config: added by a scan of a 5.0 file]\n");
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

/*
 * A handle says whether it is the in-memory database, set at open from the
 * filename: the in-memory one has no WAL, so dbfile_describe_file() takes the
 * write lock itself there and only there. It used to ask the global options
 * whether a --hashfile was given, which is the same answer only as long as
 * every handle is opened on that one name.
 */
MU_TEST(test_dbfile_a_handle_knows_whether_it_is_in_memory) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *mem = memdb();
	_cleanup_(dbfile_close_cleanup) struct dbhandle *file = NULL;
	_cleanup_(file_cleanup) struct file f = {0};
	char dir[PATH_MAX], path[PATH_MAX + 16];
	uint64_t before, after, contended, wait_ns;

	mu_check(mem->inmem);
	dbfile_get_lock_stats(&before, &contended, &wait_ns);
	mu_check(dbfile_describe_file(mem, 4242, 4243, &f) == 0);
	dbfile_get_lock_stats(&after, &contended, &wait_ns);
	mu_check(after == before + 1);

	snprintf(dir, sizeof(dir), "%s/oans-inmem-XXXXXX", test_scratch_dir());
	if (!mkdtemp(dir))
		abort();
	snprintf(path, sizeof(path), "%s/hashfile", dir);
	file = dbfile_open_handle(path);
	if (!file)
		abort();
	{
		static const char *const sidecars[] = { "", "-wal", "-shm" };
		bool inmem = file->inmem;
		int ret;

		dbfile_get_lock_stats(&before, &contended, &wait_ns);
		ret = dbfile_describe_file(file, 4242, 4243, &f);
		dbfile_get_lock_stats(&after, &contended, &wait_ns);
		dbfile_close_handle(file);
		file = NULL;
		for (size_t i = 0; i < ARRAY_SIZE(sidecars); i++) {
			char p[PATH_MAX + 32];

			snprintf(p, sizeof(p), "%s%s", path, sidecars[i]);
			unlink(p);
		}
		rmdir(dir);
		mu_check(!inmem);
		mu_check(ret == 0);
		mu_check(after == before);
	}
}

/*
 * A thread holding the write lock until the main thread is about to take it,
 * then a little longer, so that acquisition is contended. It records its own
 * per-thread counters, which the main thread cannot read.
 */
struct lock_holder {
	_Atomic int			held;	/* 1 once it has the lock */
	uint64_t			total0;	/* the totals before either */
	struct dbfile_lock_stats	mine;
};

static gpointer hold_write_lock(gpointer arg)
{
	struct lock_holder *h = arg;
	uint64_t total, contended, wait;

	dbfile_lock();
	atomic_store(&h->held, 1);
	/* The main thread counts its acquisition just before its trylock:
	 * once the total shows it, that trylock is moments away. */
	do {
		g_thread_yield();
		dbfile_get_lock_stats(&total, &contended, &wait);
	} while (total < h->total0 + 2);
	g_usleep(20 * 1000);
	dbfile_unlock();
	dbfile_get_thread_lock_stats(&h->mine);
	return NULL;
}

/*
 * DUPEREMOVE_SCAN_STATS splits the write lock between the scan's consumer and
 * the csum workers by per-thread counters: another thread's acquisitions and
 * waits move the process totals but not this thread's, and a wait this thread
 * sat through is its own.
 */
MU_TEST(test_dbfile_thread_lock_stats_count_the_calling_thread) {
	struct dbfile_lock_stats before, after, sum = {0};
	struct lock_holder h = {0};
	uint64_t total0, contended0, wait0, total1, contended1, wait1;
	gint64 t0, t1;
	GThread *t;

	dbfile_get_thread_lock_stats(&before);
	dbfile_get_lock_stats(&total0, &contended0, &wait0);
	h.total0 = total0;
	t = g_thread_new("lock-holder", hold_write_lock, &h);
	while (!atomic_load(&h.held))
		g_thread_yield();
	t0 = g_get_monotonic_time();
	dbfile_lock();			/* blocks until the holder lets go */
	t1 = g_get_monotonic_time();
	dbfile_unlock();
	g_thread_join(t);
	dbfile_get_thread_lock_stats(&after);
	dbfile_get_lock_stats(&total1, &contended1, &wait1);

	/* The holder's one uncontended acquisition is its own. */
	mu_assert_int_eq(1, h.mine.total);
	mu_assert_int_eq(0, h.mine.contended);
	mu_assert_int_eq(0, h.mine.wait_ns);

	dbfile_lock_stats_add_since(&sum, &before, &after);
	mu_assert_int_eq(1, sum.total);
	mu_assert_int_eq(1, sum.contended);
	/* The wait it counted lies within the call that sat through it. */
	mu_check(sum.wait_ns > 0);
	mu_check(sum.wait_ns <= (uint64_t)(t1 - t0 + 1) * 1000);

	/* Both moved the totals. */
	mu_assert_int_eq(2, total1 - total0);
	mu_assert_int_eq(1, contended1 - contended0);
	mu_check(wait1 - wait0 == sum.wait_ns);
}

/*
 * The consumer's share is what its counters moved by across the loop, added
 * to what it had: from a nonzero start, so only a difference passes.
 */
MU_TEST(test_dbfile_lock_stats_add_since_adds_the_difference) {
	struct dbfile_lock_stats acc = { .total = 1, .contended = 2,
					 .wait_ns = 3, .held_ns = 4 };
	const struct dbfile_lock_stats before = { .total = 10, .contended = 20,
						  .wait_ns = 300,
						  .held_ns = 4000 };
	const struct dbfile_lock_stats now = { .total = 15, .contended = 27,
					       .wait_ns = 1000,
					       .held_ns = 9000 };

	dbfile_lock_stats_add_since(&acc, &before, &now);
	mu_assert_int_eq(6, acc.total);
	mu_assert_int_eq(9, acc.contended);
	mu_assert_int_eq(703, acc.wait_ns);
	mu_assert_int_eq(5004, acc.held_ns);
}

/* DUPEREMOVE_SCAN_STATS' hold histogram: each bucket ends at a decade. */
MU_TEST(test_dbfile_lock_hold_bucket_splits_at_each_decade) {
	mu_assert_int_eq(0, lock_hold_bucket(0));
	mu_assert_int_eq(0, lock_hold_bucket(999999));
	mu_assert_int_eq(1, lock_hold_bucket(1000000));
	mu_assert_int_eq(1, lock_hold_bucket(9999999));
	mu_assert_int_eq(2, lock_hold_bucket(10000000));
	mu_assert_int_eq(2, lock_hold_bucket(99999999));
	mu_assert_int_eq(3, lock_hold_bucket(100000000));
	mu_assert_int_eq(3, lock_hold_bucket(UINT64_MAX));
}

/*
 * With timing on, a hold counts once, in the totals and in its thread's
 * held_ns, for as long as it lasted; off, a hold counts nowhere.
 */
MU_TEST(test_dbfile_lock_timing_times_each_hold_while_on) {
	struct dbfile_lock_holds h0, h1, h2;
	struct dbfile_lock_stats m0, m1, m2;
	uint64_t buckets = 0;
	gint64 t0, t1;

	dbfile_get_lock_holds(&h0);
	dbfile_get_thread_lock_stats(&m0);
	dbfile_lock_timing(true);
	t0 = g_get_monotonic_time();
	dbfile_lock();
	g_usleep(2000);
	dbfile_unlock();
	t1 = g_get_monotonic_time();
	dbfile_lock_timing(false);
	dbfile_get_lock_holds(&h1);
	dbfile_get_thread_lock_stats(&m1);

	mu_assert_int_eq(1, h1.count - h0.count);
	mu_check(h1.total_ns - h0.total_ns >= 2000 * 1000);
	/* t0 and t1 are whole microseconds, each rounded down. */
	mu_check(h1.total_ns - h0.total_ns <= (uint64_t)(t1 - t0 + 1) * 1000);
	mu_assert_int_eq(h1.total_ns - h0.total_ns, m1.held_ns - m0.held_ns);
	mu_check(h1.max_ns >= 2000 * 1000);
	for (unsigned int i = 0; i < DBFILE_HOLD_BUCKETS; i++)
		buckets += h1.hist[i] - h0.hist[i];
	mu_assert_int_eq(1, buckets);
	mu_assert_int_eq(0, h1.hist[0] - h0.hist[0]);	/* 2 ms is not < 1 ms */

	dbfile_lock();
	dbfile_unlock();
	dbfile_get_lock_holds(&h2);
	dbfile_get_thread_lock_stats(&m2);
	mu_assert_int_eq(h1.count, h2.count);
	mu_assert_int_eq(m1.held_ns, m2.held_ns);
}

static int ckpt_exec(sqlite3 *db, const char *sql)
{
	return sqlite3_exec(db, sql, NULL, NULL, NULL);
}

/*
 * A checkpoint says how many frames the WAL holds, which the next writer
 * restarts from the beginning once all of them were copied: one page
 * changed is one frame. A database with no WAL says none.
 */
MU_TEST(test_dbfile_checkpoint_says_how_many_frames_the_wal_holds) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *mem = memdb();
	char dir[PATH_MAX], *path;
	sqlite3 *db;

	mu_assert_int_eq(0, dbfile_checkpoint(mem->db));

	scratch_make(dir, "ckpt");
	path = g_strdup_printf("%s/c.db", dir);
	mu_assert_int_eq(SQLITE_OK, sqlite3_open(path, &db));
	mu_assert_int_eq(SQLITE_OK, ckpt_exec(db, "pragma journal_mode = wal;"
					      " create table t(x);"));
	mu_check(dbfile_checkpoint(db) >= 2);
	mu_assert_int_eq(SQLITE_OK, ckpt_exec(db, "insert into t values (1)"));
	mu_assert_int_eq(1, dbfile_checkpoint(db));
	mu_assert_int_eq(1, dbfile_checkpoint(db));	/* nothing new */
	sqlite3_close(db);
	g_free(path);
	scratch_remove(dir);
}
