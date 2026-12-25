/*
 * Opening a handle: what the file is before anything writes to it
 * (dbfile_identify(), #275), the connection's pragmas, the tables and indexes,
 * the brand and version check that rebuilds a file this binary cannot read,
 * and the statements every handle prepares (open_handle()).
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sqlite3.h>
#include <glib.h>

#include "csum.h"
#include "debug.h"
#include "dbfile.h"
#include "dbfile_int.h"

/*
 * Explain why a hashfile could not be opened. SQLite collapses most failures
 * into a generic "unable to open database file"; the usual real cause is that
 * the parent directory does not exist (SQLite creates the file, not the dir),
 * so check for that and give an actionable hint.
 */
static void report_db_open_error(const char *filename, sqlite3 *db)
{
	char dir[PATH_MAX + 1];
	const char *slash = strrchr(filename, '/');
	struct stat st;

	if (slash == filename)
		snprintf(dir, sizeof(dir), "/");
	else if (slash)
		snprintf(dir, sizeof(dir), "%.*s", (int)(slash - filename), filename);
	else
		snprintf(dir, sizeof(dir), ".");

	/* longpath-ok: the hashfile directory, named by the user, never scanned. */
	if (stat(dir, &st) != 0 && errno == ENOENT) {
		/* escape-ok: the hashfile is oans's own --hashfile argument,
		 * not a name found in a scanned tree. */
		eprintf("Error: cannot open hashfile \"%s\": directory \"%s\" "
			"does not exist.\n", filename, dir);
		if (filename[0] == '~')
			eprintf("       A leading '~' after --hashfile= is not "
				"expanded by the shell; use $HOME or a full path.\n");
		else
			eprintf("       Create it first, e.g.: mkdir -p \"%s\"\n",
				dir);
		return;
	}
	/* longpath-ok: the hashfile directory. */
	if (stat(dir, &st) == 0 && !S_ISDIR(st.st_mode)) {
		/* escape-ok: the hashfile is oans's own --hashfile argument,
		 * not a name found in a scanned tree. */
		eprintf("Error: cannot open hashfile \"%s\": \"%s\" is not a "
			"directory.\n", filename, dir);
		return;
	}
	/*
	 * The file exists but we can't open it: almost always permissions -
	 * e.g. a hashfile written by a root run (owned root:root, mode 0600)
	 * being read by a normal user. oans opens hashfiles read/write.
	 */
	/* longpath-ok: the hashfile itself. */
	if (stat(filename, &st) == 0 && access(filename, R_OK | W_OK) != 0) {
		struct passwd *pw = getpwuid(st.st_uid);

		/* escape-ok: the hashfile is oans's own --hashfile argument,
		 * not a name found in a scanned tree. */
		eprintf("Error: cannot open hashfile \"%s\": permission denied.\n"
			"       It is owned by %s; run oans as that user "
			"(e.g. with sudo).\n", filename,
			pw ? pw->pw_name : "another user");
		return;
	}
	/* escape-ok: the hashfile is oans's own --hashfile argument,
	 * not a name found in a scanned tree. */
	eprintf("Error opening hashfile \"%s\": %s\n", filename,
		sqlite3_errmsg(db));
}

static int dbfile_stamp_application_id(sqlite3 *db)
{
	char sql[64];

	snprintf(sql, sizeof(sql), "PRAGMA application_id = %d;", OANS_APP_ID);
	return dbfile_exec(db, sql);
}

enum hashfile_kind {
	HASHFILE_NEW,		/* empty: no schema, no brand */
	HASHFILE_OURS,		/* carries the oans brand */
	HASHFILE_OLD,		/* an unbranded duperemove or pre-brand oans one,
				 * or what is left of a first run that died */
	HASHFILE_FOREIGN,	/* anything else: not ours to touch */
};

/*
 * Whether an unbranded database is what a first run of oans 1.16.1 or older
 * left when it died while creating the hashfile: it committed each table by
 * itself, then the brand, then the config rows, so a kill or a full disk in
 * between left tables that every later run took for another program's.
 *
 * Told apart from one by three things together: `config`, which came first, is
 * word for word the one those versions made; everything else is a table or an
 * index of a name they used; and no table has a row, so rebuilding it loses
 * nothing. Text and names are theirs, not this version's: 1.16.1 was the last
 * to leave such a file, so a new table does not belong here.
 */
static int is_stranded(sqlite3 *db, int64_t *stranded)
{
	char **probes;
	int64_t v = 0;
	int n, ret;

	*stranded = 0;
	ret = dbfile_query_i64(db, "select count(*) from sqlite_master where "
		"not ((type = 'table' and name = 'config' and sql = "
		"'CREATE TABLE config(keyname TEXT PRIMARY KEY NOT NULL, "
		"keyval BLOB, UNIQUE(keyname))') or "
		"(type = 'table' and name in ('files', 'extents', 'blocks', "
		"'scan_roots', 'scan_excludes', 'scan_checkpoints', "
		"'run_history')) or "
		"(type = 'index' and (name = 'idx_files_dedupeseq' or "
		"name like 'sqlite_autoindex_%')));", &v);
	if (ret || v)
		return ret;

	ret = load_string_rows(db, "select printf('select exists(select 1 from "
			       "\"%w\");', name) from sqlite_master "
			       "where type = 'table';", &probes, &n);
	if (ret)
		return ret;
	for (int i = 0; i < n; i++) {
		if (!ret && !v)
			ret = dbfile_query_i64(db, probes[i], &v);
		free(probes[i]);
	}
	free(probes);
	*stranded = !ret && !v;
	return ret;
}

/*
 * What `db` is, asked before anything writes to it (#275). A mistyped
 * --hashfile can name another program's database, and every step of opening
 * one writes: the journal mode, the tables, the brand, and on a failed check
 * the rebuild that drops every table. So only a file that is empty, or that is
 * provably a hashfile, may reach them. An unbranded hashfile is recognised by
 * the config row every duperemove and oans version wrote, or by holding nothing
 * but empty tables oans created (is_stranded()).
 *
 * Returns an SQLite error for a file that could not be asked - locked past the
 * busy timeout, say - so that it is never mistaken for a foreign one. A file
 * that is not a database at all is foreign.
 */
static int dbfile_identify(sqlite3 *db, int64_t *app_id,
			   enum hashfile_kind *kind)
{
	int64_t v;
	int ret;

	*kind = HASHFILE_FOREIGN;
	ret = dbfile_query_i64(db, "PRAGMA application_id;", app_id);
	if (ret)
		return ret == SQLITE_NOTADB ? 0 : ret;
	if (*app_id == OANS_APP_ID) {
		*kind = HASHFILE_OURS;
		return 0;
	}
	if (*app_id != 0)
		return 0;

	ret = dbfile_query_i64(db, "select count(*) from sqlite_master;", &v);
	if (ret || v == 0) {
		if (!ret)
			*kind = HASHFILE_NEW;
		return ret;
	}

	ret = dbfile_query_i64(db, "select count(*) from sqlite_master where "
			"type = 'table' and name = 'config';", &v);
	if (ret || v == 0)
		return ret;
	ret = dbfile_query_i64(db, "select count(*) from config where "
			"keyname = 'version_major';", &v);
	if (!ret && !v)
		ret = is_stranded(db, &v);
	if (!ret && v)
		*kind = HASHFILE_OLD;
	return ret;
}

/*
 * A report does not run create_tables(), so a hashfile from before run_history
 * or one of its columns existed lacks it, and --history and --json failed on it
 * until a scan upgraded the file (#275). A TEMP view of the same name shadows
 * the table for this connection alone, with 0 for what is missing. The temp
 * schema is not the file: nothing is written to it.
 */
static int shadow_run_history(sqlite3 *db)
{
	static const char * const cols[] = {
		"ts", "duration_ms", "files_scanned", "reclaimed", "groups",
		"kernel_bytes", "deduped", "skip_permission", "skip_unreadable",
		"skip_path_too_long", "skip_unsupported_fs", "readonly_subvols",
	};
	GString *sql;
	int64_t table, have;
	unsigned int missing = 0;
	int ret;

	ret = dbfile_query_i64(db, "select count(*) from sqlite_master where "
			"type = 'table' and name = 'run_history';", &table);
	if (ret)
		return ret;

	/* The reports order by rowid (#288), which a view does not have. */
	sql = g_string_new("create temp view run_history as select ");
	g_string_append(sql, table ? "rowid as rowid, " : "0 as rowid, ");
	for (unsigned int i = 0; i < ARRAY_SIZE(cols); i++) {
		char *q = sqlite3_mprintf("select count(*) from "
			"pragma_table_info('run_history') where name = %Q;",
			cols[i]);

		ret = q ? dbfile_query_i64(db, q, &have) : SQLITE_NOMEM;
		sqlite3_free(q);
		if (ret)
			goto out;
		if (!have)
			missing++;
		g_string_append_printf(sql, "%s%s%s", i ? ", " : "",
				       have ? "" : "0 as ", cols[i]);
	}
	if (!missing)
		goto out;

	g_string_append(sql, table ? " from main.run_history;"
				   : " where 0;");
	ret = sqlite3_exec(db, sql->str, NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "reading an older run history");
out:
	g_string_free(sql, TRUE);
	return ret;
}

/* Whether this binary reads the format of one of our hashfiles; says why not. */
static bool dbfile_check(const char *filename, const struct dbfile_config *cfg)
{
	/* A lower minor is read and written as what it is (DB_FILE_MINOR). */
	if (cfg->major != DB_FILE_MAJOR || cfg->minor < 0 ||
	    cfg->minor > DB_FILE_MINOR) {
		eprintf("Hash db version mismatch (mine: %d.%d, file: %d.%d)\n",
			DB_FILE_MAJOR, DB_FILE_MINOR, cfg->major, cfg->minor);
		return false;
	}

	if (strncasecmp(cfg->hash_type, HASH_TYPE, 8)) {
		/* escape-ok: the hashfile is oans's own --hashfile argument,
		 * not a name found in a scanned tree. */
		eprintf("Error: Hashfile %s uses \"%.*s\" for checksums "
			"but we are using %.*s.\nYou are probably "
			"using a hashfile generated from an old version, "
			"which cannot be read anymore.\n", filename, 8,
			cfg->hash_type, 8, HASH_TYPE);
		return false;
	}

	return true;
}

static bool blocksize_sound(unsigned int bs)
{
	return bs >= MIN_BLOCKSIZE && bs <= MAX_BLOCKSIZE;
}

/*
 * What in the hashfile no oans wrote and a scan could not work with, or NULL,
 * into *damage. Each of these once ran on: a block size of 0 divides by zero,
 * and a generation past what an int holds is walked to window by window, wraps
 * around, or comes back negative, below every watermark and so never deduped.
 * The block size need not be one -b accepts today: older versions took any
 * number in the range. Returns an SQLite error when the file could not be
 * asked, which is no answer.
 */
static int hashfile_damage(sqlite3 *db, const struct dbfile_config *cfg,
			   const char **damage)
{
	char sql[160];
	int64_t bad;
	int ret;

	*damage = NULL;
	if (!blocksize_sound(cfg->blocksize)) {
		*damage = "its block size is out of range";
		return 0;
	}
	if (cfg->dedupe_seq > DEDUPE_SEQ_MAX) {
		*damage = "its dedupe sequence is out of range";
		return 0;
	}

	/* Two probes of idx_files_dedupeseq, not one scan. */
	snprintf(sql, sizeof(sql), "select exists(select 1 from files where "
		 "dedupe_seq > %d) or exists(select 1 from files where "
		 "dedupe_seq < 0);", DEDUPE_SEQ_MAX);
	ret = dbfile_query_i64(db, sql, &bad);
	if (!ret && bad)
		*damage = "a file's dedupe sequence is out of range";
	return ret;
}

/*
 * Add a column, or find it there: "duplicate column name" is an SQLITE_ERROR,
 * which a full disk or a lock is not.
 */
static int add_column(sqlite3 *db, const char *sql)
{
	int ret = sqlite3_exec(db, sql, NULL, NULL, NULL);

	return ret == SQLITE_ERROR ? 0 : ret;
}

static int create_tables(sqlite3 *db)
{
	int ret;

#define CREATE_TABLE_CONFIG						\
"CREATE TABLE IF NOT EXISTS config(keyname TEXT PRIMARY KEY NOT NULL, "	\
"keyval BLOB, UNIQUE(keyname));"
	ret = sqlite3_exec(db, CREATE_TABLE_CONFIG, NULL, NULL, NULL);
	if (ret)
		goto out;

/*
 * path_hash is csum_path_clustered(filename), or csum_path(filename) in a 5.0
 * hashfile (DB_FILE_MINOR): a compact 64-bit stand-in for the full path in the
 * uniqueness index. The path text is still stored (files must be opened by name
 * to dedupe), but UNIQUE is enforced on the hash so its automatic index costs 8
 * bytes/row instead of a second copy of every path.
 */
#define	CREATE_TABLE_FILES						\
"CREATE TABLE IF NOT EXISTS files(id INTEGER PRIMARY KEY NOT NULL, "	\
"filename TEXT NOT NULL, path_hash INTEGER NOT NULL, "			\
"ino INTEGER, subvol INTEGER, size INTEGER, "				\
"mtime INTEGER, dedupe_seq INTEGER, digest BLOB, "			\
"flags INTEGER, UNIQUE(ino, subvol), UNIQUE(path_hash));"
	ret = sqlite3_exec(db, CREATE_TABLE_FILES, NULL, NULL, NULL);
	if (ret)
		goto out;

#define	CREATE_TABLE_EXTENTS						\
"CREATE TABLE IF NOT EXISTS extents(digest BLOB KEY NOT NULL, "		\
"fileid INTEGER, loff INTEGER, poff INTEGER, len INTEGER, "		\
"UNIQUE(fileid, loff, len) "						\
"FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);"
	ret = sqlite3_exec(db, CREATE_TABLE_EXTENTS, NULL, NULL, NULL);
	if (ret)
		goto out;

#define	CREATE_TABLE_BLOCKS						\
"CREATE TABLE IF NOT EXISTS blocks(digest BLOB KEY NOT NULL, "		\
"fileid INTEGER, loff INTEGER, "					\
"UNIQUE(fileid, loff) "							\
"FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);"
	ret = sqlite3_exec(db, CREATE_TABLE_BLOCKS, NULL, NULL, NULL);
	if (ret)
		goto out;

	/*
	 * Self-describing hashfile: the roots and exclude patterns of the last
	 * run (see dbfile_store_scan_config). One column, ordered by insertion
	 * rowid so replay preserves argument order.
	 */
#define CREATE_TABLE_SCAN_ROOTS						\
"CREATE TABLE IF NOT EXISTS scan_roots(path TEXT NOT NULL);"
	ret = sqlite3_exec(db, CREATE_TABLE_SCAN_ROOTS, NULL, NULL, NULL);
	if (ret)
		goto out;

#define CREATE_TABLE_SCAN_EXCLUDES					\
"CREATE TABLE IF NOT EXISTS scan_excludes(pattern TEXT NOT NULL);"
	ret = sqlite3_exec(db, CREATE_TABLE_SCAN_EXCLUDES, NULL, NULL, NULL);
	if (ret)
		goto out;

	/*
	 * Where hashing of one very large file got to, so an interrupted run can
	 * pick it up instead of starting the file over (#159). At most one row
	 * per file, and only while that file is partially hashed: the row is
	 * dropped the moment the digest lands.
	 *
	 * size and mtime are the file's as of the checkpoint, re-checked before
	 * the state is used - the same staleness test the scan applies to
	 * everything else. The two states are opaque running-checksum snapshots;
	 * only csum.c interprets them, and it refuses any it cannot vouch for.
	 *
	 * ext_state is the digest of the extent being hashed when the checkpoint
	 * was taken, NULL if the offset happened to fall on an extent boundary.
	 * Carrying it is what lets a checkpoint land anywhere: btrfs reports a
	 * contiguously allocated file as a single fiemap extent however large it
	 * is, so waiting for a boundary would mean never checkpointing exactly
	 * the files this is for. ext_loff/ext_len identify that extent, and a
	 * resume that does not find it where it was left treats the whole
	 * checkpoint as stale - which is also the one cheap check on the layout
	 * having been rewritten underneath.
	 */
#define CREATE_TABLE_SCAN_CHECKPOINTS					\
"CREATE TABLE IF NOT EXISTS scan_checkpoints("				\
"fileid INTEGER PRIMARY KEY NOT NULL, loff INTEGER NOT NULL, "		\
"size INTEGER NOT NULL, mtime INTEGER NOT NULL, state BLOB NOT NULL, "	\
"ext_loff INTEGER NOT NULL, ext_len INTEGER NOT NULL, ext_state BLOB, "	\
"FOREIGN KEY(fileid) REFERENCES files(id) ON DELETE CASCADE);"
	ret = sqlite3_exec(db, CREATE_TABLE_SCAN_CHECKPOINTS, NULL, NULL, NULL);
	if (ret)
		goto out;

	/*
	 * One row per oans run (see dbfile_record_run): a timeline of what each
	 * run reclaimed, for `--history` and the `--json` metrics export.
	 */
#define CREATE_TABLE_RUN_HISTORY					\
"CREATE TABLE IF NOT EXISTS run_history("				\
"ts INTEGER NOT NULL, duration_ms INTEGER NOT NULL, "			\
"files_scanned INTEGER NOT NULL, reclaimed INTEGER NOT NULL, "		\
"groups INTEGER NOT NULL, kernel_bytes INTEGER NOT NULL, "		\
"deduped INTEGER NOT NULL, "						\
"skip_permission INTEGER NOT NULL DEFAULT 0, "				\
"skip_unreadable INTEGER NOT NULL DEFAULT 0, "				\
"skip_path_too_long INTEGER NOT NULL DEFAULT 0, "			\
"skip_unsupported_fs INTEGER NOT NULL DEFAULT 0, "			\
"readonly_subvols INTEGER NOT NULL DEFAULT 0);"
	ret = sqlite3_exec(db, CREATE_TABLE_RUN_HISTORY, NULL, NULL, NULL);
	if (ret)
		goto out;

	/*
	 * Bring a run_history created before the skip columns existed (#145) up
	 * to date. Purely additive, so per .claude/rules/hashfile-schema.md
	 * this must NOT bump DB_FILE_MINOR: a bump would discard every
	 * existing hashfile and force a full re-scan for what is only a
	 * reporting change, and an older
	 * binary simply never selects these columns.
	 *
	 * "duplicate column name" is the expected steady state - every open
	 * after the first hits it - so add_column() takes it for success
	 * rather than probe with a PRAGMA table_info round-trip.
	 */
	/*
	 * Extent count as of the scan that recorded the file. The dedupe phase
	 * ranks a group's members on it to choose a target, and that ranking has
	 * to give the same answer in every generation window - a live fiemap
	 * does not, which is #197. Additive, so per
	 * .claude/rules/hashfile-schema.md no DB_FILE_MINOR bump: an old
	 * hashfile gets the column with 0 everywhere, which ranks purely by
	 * id, and an older binary never selects it.
	 */
	ret = add_column(db, "ALTER TABLE files ADD COLUMN nr_extents INTEGER NOT NULL DEFAULT 0");
	if (ret)
		goto out;

	static const char * const run_history_adds[] = {
		"ALTER TABLE run_history ADD COLUMN skip_permission INTEGER NOT NULL DEFAULT 0",
		"ALTER TABLE run_history ADD COLUMN skip_unreadable INTEGER NOT NULL DEFAULT 0",
		"ALTER TABLE run_history ADD COLUMN skip_path_too_long INTEGER NOT NULL DEFAULT 0",
		"ALTER TABLE run_history ADD COLUMN skip_unsupported_fs INTEGER NOT NULL DEFAULT 0",
		"ALTER TABLE run_history ADD COLUMN readonly_subvols INTEGER NOT NULL DEFAULT 0",
	};
	for (unsigned int i = 0; !ret && i < ARRAY_SIZE(run_history_adds); i++)
		ret = add_column(db, run_history_adds[i]);

out:
	if (ret)
		perror_sqlite(ret, "creating database tables");

	return ret;
}

static int create_indexes(sqlite3 *db)
{
	int ret;

	/*
	 * Drop indexes that only duplicate the leftmost prefix of a UNIQUE
	 * constraint's automatic index, so sqlite never picks them: ino_subvol
	 * duplicates UNIQUE(ino, subvol); extents/blocks fileid duplicate
	 * UNIQUE(fileid, loff[, len]). They cost space in the hashfile and an
	 * extra index update on every insert for no query benefit. Drop them so
	 * hashfiles written by older versions shed them too (space is reclaimed
	 * on the next vacuum).
	 */
#define DROP_REDUNDANT_INDEXES						\
"drop index if exists idx_files_ino_subvol;"				\
"drop index if exists idx_extents_fileid;"				\
"drop index if exists idx_blocks_fileid;"
	ret = sqlite3_exec(db, DROP_REDUNDANT_INDEXES, NULL, NULL, NULL);
	if (ret)
		goto out;

	/*
	 * dedupe_seq is low-cardinality and consulted before/around scanning, so
	 * keep it maintained from the start. The digest indexes, by contrast, are
	 * only used by the find-dupes phase - they are built after the scan, see
	 * dbfile_create_search_indexes().
	 */
#define CREATE_FILES_DEDUPESEQ_INDEX					\
"create index if not exists idx_files_dedupeseq on files(dedupe_seq);"
	ret = sqlite3_exec(db, CREATE_FILES_DEDUPESEQ_INDEX, NULL, NULL, NULL);
	if (ret)
		goto out;

out:
	if (ret)
		perror_sqlite(ret, "creating database index");
	return ret;
}

static int dbfile_set_modes(sqlite3 *db, bool readonly)
{
	int ret;

	ret = sqlite3_exec(db, "PRAGMA synchronous = OFF", NULL, NULL, NULL);
	if (ret) {
		perror_sqlite(ret, "configuring database (sync pragma)");
		return ret;
	}

	/*
	 * The one pragma here that is stored in the file. A report opens
	 * read-only and must write nothing (#275); SQLite reads a WAL file as one
	 * without being told.
	 */
	ret = readonly ? 0 : sqlite3_exec(db, "PRAGMA journal_mode = WAL",
					  NULL, NULL, NULL);
	if (ret) {
		perror_sqlite(ret, "configuring database (journal mode)");
		return ret;
	}

	/*
	 * Distributions build SQLite with secure_delete on: every page a DELETE
	 * or DROP frees is then overwritten with zeros, through the WAL. A
	 * rebuild wrote the whole old file that way before its first new row.
	 */
	ret = sqlite3_exec(db, "PRAGMA secure_delete = OFF", NULL, NULL, NULL);
	if (ret) {
		perror_sqlite(ret, "configuring database (secure delete)");
		return ret;
	}

	char cache_pragma[48];
	snprintf(cache_pragma, sizeof(cache_pragma),
		 "PRAGMA cache_size = -%d", DB_CACHE_KB_DEFAULT);
	ret = sqlite3_exec(db, cache_pragma, NULL, NULL, NULL);
	if (ret) {
		perror_sqlite(ret, "configuring database (cache size)");
		return ret;
	}

	ret = sqlite3_exec(db, "PRAGMA foreign_keys = ON", NULL, NULL, NULL);
	if (ret) {
		perror_sqlite(ret, "enabling foreign keys");
		return ret;
	}

	/*
	 * Wait out transient lock contention instead of failing immediately.
	 * The hashfile is touched by several connections (the listing reader,
	 * the batched writer, the csum and dedupe workers); without a timeout a
	 * brief overlap - e.g. a WAL checkpoint racing a write - surfaces as
	 * "database is locked" (SQLITE_BUSY). 30s comfortably covers the ~10s
	 * batched write transaction.
	 */
	ret = sqlite3_exec(db, "PRAGMA busy_timeout = 30000", NULL, NULL, NULL);
	if (ret) {
		perror_sqlite(ret, "setting busy timeout");
		return ret;
	}

	/*
	 * The default (no --hashfile) database is an in-memory shared-cache db
	 * (see MEMDB_FILENAME) shared by the listing reader, the batched writer
	 * and the csum workers - all separate connections. Shared-cache does
	 * table-level locking between connections, so the reader's lock on the
	 * files table makes the writer's INSERT fail with SQLITE_LOCKED ("table
	 * is locked"). read_uncommitted lets readers proceed without that lock;
	 * it only affects shared-cache mode and is a no-op for WAL file dbs.
	 */
	ret = sqlite3_exec(db, "PRAGMA read_uncommitted = 1", NULL, NULL, NULL);
	if (ret) {
		perror_sqlite(ret, "enabling read-uncommitted");
		return ret;
	}

	return ret;
}

/*
 * Drop every table and view, and the indexes with them. `files` goes last: once
 * no table references it, SQLite drops it without deleting its rows one by one.
 */
static int drop_schema(sqlite3 *db)
{
	char **drops;
	int n, ret;

	ret = load_string_rows(db, "select printf('drop %s \"%w\";', type, name) "
			       "from sqlite_master where type in ('table', "
			       "'view') and name not like 'sqlite\\_%' escape "
			       "'\\' order by type = 'table', name = 'files';",
			       &drops, &n);
	if (ret)
		return ret;
	for (int i = 0; i < n; i++) {
		if (!ret)
			ret = dbfile_exec(db, drops[i]);
		free(drops[i]);
	}
	free(drops);
	return ret;
}

/* What an open may do to the file. */
enum open_mode {
	OPEN_REPORT,	/* read it, and write nothing */
	OPEN_WRITE,	/* create or upgrade it */
	OPEN_SCAN,	/* and start it over, if a scan cannot use what is in it */
};

struct open_spec {
	enum open_mode	mode;
	bool		blocksize_given;	/* -b: a rebuild takes it */
	int		lookaside;	/* slots of LOOKASIDE_SLOT_SIZE bytes
					 * for the connection's lookaside
					 * allocator (dbfile_open_scan_writer());
					 * 0 keeps SQLite's */
};

/* Whether an open can use a file of this kind; when not, says why. */
static bool kind_usable(const char *filename, enum hashfile_kind kind,
			int64_t app_id, enum open_mode mode)
{
	switch (kind) {
	case HASHFILE_OURS:
		return true;
	case HASHFILE_NEW:
		if (mode != OPEN_REPORT)
			return true;
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Hashfile %s is empty\n", filename);
		return false;
	case HASHFILE_OLD:
		if (mode == OPEN_SCAN)
			return true;
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Hashfile %s was written by duperemove or an older "
			"oans; a scan rebuilds it\n", filename);
		return false;
	case HASHFILE_FOREIGN:
		break;
	}
	if (app_id)
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: %s belongs to another program (application_id "
			"0x%08x); refusing to touch it. Check the --hashfile "
			"path.\n", filename, (unsigned)app_id);
	else
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: %s is not an oans hashfile; refusing to touch "
			"it. Check the --hashfile path.\n", filename);
	return false;
}

/*
 * Whether a scan has to start one of our hashfiles over, into *rebuild; says
 * why. Returns as dbfile_prepare() does: any other open refuses such a file.
 */
static int needs_rebuild(sqlite3 *db, const char *filename, enum open_mode mode,
			 const struct dbfile_config *cfg, bool *rebuild)
{
	const char *damage = NULL;
	int ret;

	*rebuild = !dbfile_check(filename, cfg);
	if (*rebuild && mode != OPEN_SCAN) {
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Error: hashfile %s is left as it is; a scan rebuilds "
			"it\n", filename);
		return -1;
	}
	/* Only the scan's first open asks: the others work on what it let
	 * through, or, for -R, on rows that are sound. */
	if (*rebuild || mode != OPEN_SCAN)
		return 0;
	ret = hashfile_damage(db, cfg, &damage);
	if (!ret && damage) {
		eprintf("The hashfile is damaged: %s. Every file is hashed "
			"again.\n", damage);
		*rebuild = true;
	}
	return ret;
}

/*
 * dbfile_prepare()'s work, in its transaction and with its return values.
 *
 * A rebuild keeps what a scheduled job replays: the scan configuration - one
 * that cannot be read stops it - and the block size, unless this run was given
 * one. It does not keep the format's minor: the new file has the newest.
 */
static int prepare_in_trans(sqlite3 *db, const char *filename,
			    const struct open_spec *spec,
			    enum hashfile_kind kind, int *minor)
{
	bool fresh = kind == HASHFILE_NEW, rebuild = kind == HASHFILE_OLD;
	struct dbfile_config cfg;
	struct scan_config sc = {0};
	int have = 0, ret;

	dbfile_config_defaults(&cfg);
	if (kind != HASHFILE_NEW) {
		ret = read_config(db, &cfg);
		if (!ret && kind == HASHFILE_OURS)
			ret = needs_rebuild(db, filename, spec->mode, &cfg,
					    &rebuild);
		if (ret)
			return ret;
	}

	if (rebuild) {
		unsigned int old_bs = cfg.blocksize;

		eprintf("Recreating hashfile ..\n");
		have = read_scan_config(db, &sc);
		if (have < 0) {
			/* escape-ok: oans's own --hashfile argument. */
			eprintf("Error: hashfile %s must be rebuilt, but the "
				"scan configuration stored in it cannot be "
				"read; leaving it as it is. To start over, "
				"delete it and give the paths and options "
				"again.\n", filename);
			return -1;
		}
		fresh = true;
		dbfile_config_defaults(&cfg);
		if (!spec->blocksize_given && blocksize_sound(old_bs))
			cfg.blocksize = old_bs;
	}

	ret = rebuild ? drop_schema(db) : 0;
	if (!ret)
		ret = create_tables(db);
	if (!ret)
		ret = create_indexes(db);
	if (!ret && fresh)
		ret = dbfile_stamp_application_id(db);
	if (!ret && have > 0)
		ret = write_scan_config(db, &sc);
	scan_config_free(&sc);
	if (ret)
		return ret;

	if (cfg.blocksize != blocksize) {
		vprintf("Using blocksize %uK from hashfile (%uK "
			"blocksize requested).\n", cfg.blocksize/1024,
			blocksize/1024);
		blocksize = cfg.blocksize;
	}

	*minor = cfg.minor;

	/* May store the default config, if fields were missing
	 * or if the database did not exist
	 */
	ret = dbfile_store_format(db, &cfg);
	return ret ? ret : __dbfile_sync_config(db, &cfg);
}

/*
 * Bring the hashfile to the current format: create it, upgrade it, or, for a
 * scan that cannot use what is in it, start it over.
 *
 * All in one transaction. A run that dies or fails to write anywhere in here
 * leaves the file as it was: still empty, still the old format, or still
 * holding every row and the stored scan config of a file to be rebuilt. The
 * rebuild drops the tables rather than the file for the same reason.
 *
 * What the file is, is asked in that transaction, whatever the caller found
 * before it: another oans may have created or rebuilt it while this one waited
 * for the lock, and rebuilding it again would drop that run's rows.
 *
 * Returns 0 and the format's minor version in *minor, an SQLite error, or -1
 * when it has said why.
 */
static int dbfile_prepare(sqlite3 *db, const char *filename,
			  const struct open_spec *spec, int *minor)
{
	enum hashfile_kind kind;
	int64_t app_id;
	int ret;

	/*
	 * Read-only open (report modes: --stats/--history/--json/-L): verify the
	 * file is an oans hashfile but issue no writes at all - no table/index
	 * DDL, no config sync, no recreate-on-mismatch. This is what makes those
	 * commands safe to run while another oans is deduping: they never contend
	 * for the WAL write lock (and never clobber a foreign file).
	 */
	if (spec->mode == OPEN_REPORT) {
		struct dbfile_config cfg;

		if (read_config(db, &cfg) || !dbfile_check(filename, &cfg))
			return -1;
		*minor = cfg.minor;
		return 0;
	}

	/* The write lock at once: taken after a read, it could not be waited
	 * for once another process had written in between. */
	ret = dbfile_exec(db, "begin immediate");
	if (ret)
		return ret;
	ret = dbfile_identify(db, &app_id, &kind);
	if (!ret && !kind_usable(filename, kind, app_id, spec->mode))
		ret = -1;
	if (!ret)
		ret = prepare_in_trans(db, filename, spec, kind, minor);
	if (!ret)
		ret = dbfile_commit_trans(db);
	/* SQLite may have rolled back by itself, on a full disk say. */
	if (ret && !sqlite3_get_autocommit(db))
		dbfile_abort_trans(db);
	return ret;
}

#define MEMDB_FILENAME		"file::memory:?cache=shared"
#define OPEN_FLAGS		(SQLITE_OPEN_READWRITE|SQLITE_OPEN_NOMUTEX|SQLITE_OPEN_URI)
#define OPEN_FLAGS_CREATE	(OPEN_FLAGS|SQLITE_OPEN_CREATE)

/*
 * Create a missing hashfile as 0600 before SQLite opens it. The hashfile
 * lists every scanned path, and SQLite creates the -wal and -shm sidecars
 * with the database file's mode: a chmod after the open left them at the
 * umask's mode (0644 under 022) for the whole first scan, and for good if
 * that run crashed. Only a file this run creates or finds empty is chmod'ed -
 * the mode of a hashfile with data in it is the admin's - and a failure there
 * is a warning.
 */
static void precreate_hashfile(const char *filename)
{
	int fd;

	/* A URI names its file in a form open(2) does not read. */
	if (!strncmp(filename, "file:", 5))
		return;

	/* longpath-ok: the hashfile itself. */
	fd = open(filename, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
		  S_IRUSR | S_IWUSR);
	if (fd < 0)
		return;	/* there already, or SQLite reports why it is not */
	/* A umask can only take bits away; this puts back exactly 0600. */
	if (fchmod(fd, S_IRUSR | S_IWUSR))
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Warning: cannot set the mode of hashfile %s: %s\n",
			filename, strerror(errno));
	close(fd);
}

/*
 * An empty file this run initialises - one an admin created with touch, or a
 * `file:` URI that precreate_hashfile() cannot read - gets the same 0600,
 * before the WAL pragma creates the sidecars. sqlite3_db_filename() is the
 * path SQLite opened, whichever form the name was given in.
 */
static void make_new_hashfile_private(sqlite3 *db)
{
	const char *path = sqlite3_db_filename(db, "main");

	if (!path || !*path)
		return;
	/* longpath-ok: the hashfile itself. */
	if (chmod(path, S_IRUSR | S_IWUSR))
		/* escape-ok: oans's own --hashfile argument. */
		eprintf("Warning: cannot set the mode of hashfile %s: %s\n",
			path, strerror(errno));
}

/*
 * A scan unit's SAVEPOINT keeps the original of each page it changes in a
 * sub-journal, in memory up to SQLITE_CONFIG_STMTJRNL_SPILL bytes (64 KiB by
 * default). One unit past that makes it a temp file for the rest of the
 * transaction, and every later unit then writes through the file system under
 * the write lock (.claude/rules/hashfile-sqlite.md): the slow-hold runs, 5 of
 * 20 cold scans of 250k small files on the NAS at 64 KiB, 0 of 20 at 120 KiB.
 * It stays below 128 KiB: the unix VFS writes at most 0x1ffff bytes
 * per call (seekAndWriteFd()), and a sub-journal spilling a larger chunk
 * failed with SQLITE_FULL.
 *
 * sqlite3_config() works only before SQLite initialises, which the first open
 * does; called later it fails with SQLITE_MISUSE and the default stays
 * (slower, not wrong), so its result is not checked.
 */
#define STMTJRNL_SPILL_BYTES	(120 * 1024)

void dbfile_sqlite_config(void)
{
	sqlite3_config(SQLITE_CONFIG_STMTJRNL_SPILL, STMTJRNL_SPILL_BYTES);
}

static sqlite3 *__dbfile_open_handle(char *filename, bool force_create,
				     const struct open_spec *spec, int *minor)
{
	bool readonly = spec->mode == OPEN_REPORT;
	int ret;
	sqlite3 *db;

	bool memdb = !filename;

	if (memdb) {
		filename = MEMDB_FILENAME;
		force_create = true;
	}

	if (force_create && !memdb)
		precreate_hashfile(filename);

	if (force_create)
		ret = sqlite3_open_v2(filename, &db, OPEN_FLAGS_CREATE, NULL);
	else
		ret = sqlite3_open_v2(filename, &db, OPEN_FLAGS, NULL);

	/* A read-only report must not conjure a hashfile that isn't there. */
	if (ret == SQLITE_CANTOPEN && !force_create && !readonly) {
		vprintf("Cannot open an existing hashfile, retrying in create mode\n");
		sqlite3_close(db);
		return __dbfile_open_handle(filename, true, spec, minor);
	}

	if (ret) {
		report_db_open_error(filename, db);
		sqlite3_close(db);
		return NULL;
	}

	/* Before anything takes lookaside memory, or SQLite refuses (busy). */
	if (spec->lookaside &&
	    sqlite3_db_config(db, SQLITE_DBCONFIG_LOOKASIDE, NULL,
			      LOOKASIDE_SLOT_SIZE, spec->lookaside)) {
		eprintf("Error: cannot set up a hashfile connection's memory\n");
		sqlite3_close(db);
		return NULL;
	}

	/*
	 * Before anything asks the file a question: a report may run while
	 * another oans writes, and a lock must be waited out, not read as an
	 * answer. dbfile_set_modes() sets the same timeout again.
	 */
	sqlite3_busy_timeout(db, 30000);

	if (!memdb) {
		int64_t app_id;
		enum hashfile_kind kind;

		ret = dbfile_identify(db, &app_id, &kind);
		if (ret) {
			/* escape-ok: oans's own --hashfile argument. */
			eprintf("Error: cannot read hashfile %s: %s\n",
				filename, sqlite3_errstr(ret));
			sqlite3_close(db);
			return NULL;
		}

		/* Asked again under the write lock (dbfile_prepare()); here
		 * because the journal mode below is a write already. */
		if (!kind_usable(filename, kind, app_id, spec->mode) ||
		    (readonly && shadow_run_history(db))) {
			sqlite3_close(db);
			return NULL;
		}
		if (kind == HASHFILE_NEW)
			make_new_hashfile_private(db);
	}

	ret = dbfile_set_modes(db, readonly);
	if (!ret)
		ret = dbfile_prepare(db, filename, spec, minor);
	if (ret) {
		if (!readonly && ret > 0)
			/* escape-ok: oans's own --hashfile argument. */
			eprintf("Error: cannot write hashfile %s: %s\n",
				filename, sqlite3_errstr(ret));
		sqlite3_close(db);
		return NULL;
	}

	return db;
}

#define dbfile_prepare_stmt(member, query) do {							\
	int ret = sqlite3_prepare_v2(result->db, query, -1, &(result->stmts.member), NULL);	\
	if (ret) {										\
		perror_sqlite(ret, "preparing stmt");						\
		goto err;									\
	}											\
} while (0)

static struct dbhandle *open_handle(char *filename, const struct open_spec *spec)
{
	struct dbhandle *result = calloc(1, sizeof(struct dbhandle));
	int minor = 0;

	result->inmem = !filename;
	result->db = __dbfile_open_handle(filename, false, spec, &minor);

	if (!result->db)
		goto err;
	result->clustered_paths = minor >= 1;

#define COUNT_B_HASHES "select COUNT(*) from blocks;"
	dbfile_prepare_stmt(count_b_hashes, COUNT_B_HASHES);

#define COUNT_E_HASHES "select COUNT(*) from extents;"
	dbfile_prepare_stmt(count_e_hashes, COUNT_E_HASHES);

#define COUNT_FILES "select COUNT(*) from files;"
	dbfile_prepare_stmt(count_files, COUNT_FILES);

	/*
	 * A report reads through these three and its own queries, nothing
	 * else. The rest name columns and tables that create_tables() adds to an
	 * older hashfile - which a read-only open does not run - so preparing
	 * them failed every report on a hashfile no scan had upgraded yet (#275).
	 */
	if (spec->mode == OPEN_REPORT)
		return result;

#define	INSERT_BLOCK							\
"INSERT INTO blocks (fileid, loff, digest) VALUES (?1, ?2, ?3);"
	dbfile_prepare_stmt(insert_block, INSERT_BLOCK);

#define	INSERT_EXTENTS							\
"INSERT INTO extents (fileid, loff, poff, len, digest) "		\
"VALUES (?1, ?2, ?3, ?4, ?5);"
	dbfile_prepare_stmt(insert_extent, INSERT_EXTENTS);

#define UPDATE_SCANNED_FILE						\
"UPDATE files SET digest = ?1, flags = ?2, nr_extents = ?4 where id = ?3;"
	dbfile_prepare_stmt(update_scanned_file, UPDATE_SCANNED_FILE);

#define	UPDATE_EXTENT_POFF						\
"update extents set poff = ?1 "						\
"where fileid = ?2 and loff = ?3 and len = ?4;"
	dbfile_prepare_stmt(update_extent_poff, UPDATE_EXTENT_POFF);

	/*
	 * The rows of file ?1 that [?2, ?2 + ?3) overlaps. A file's rows do not
	 * overlap each other, so none starts before the last one at or before
	 * ?2: with that bound UNIQUE(fileid, loff, len) leads to these rows
	 * only, however many extents the file has.
	 */
#define	FORGET_EXTENT_POFF						\
"update extents set poff = 0 "						\
"where fileid = ?1 and loff < ?2 + ?3 and loff + len > ?2 "		\
"and loff >= coalesce((select max(loff) from extents "			\
"where fileid = ?1 and loff <= ?2), 0);"
	dbfile_prepare_stmt(forget_extent_poff, FORGET_EXTENT_POFF);

#define	WRITE_FILE							\
"insert or replace into files (ino, subvol, filename, path_hash, size, "\
"mtime, dedupe_seq) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7);"
	dbfile_prepare_stmt(write_file, WRITE_FILE);

	/*
	 * Drop a file's hashes from `?2` onwards. Removing all of them is the
	 * same statement with ?2 = 0, so there is one pair rather than two:
	 * UNIQUE(fileid, loff...) makes both forms the same index range scan,
	 * and struct stmts is per-connection - the listing handle, the batched
	 * writer and every walker each prepare the whole set.
	 */
#define REMOVE_BLOCK_HASHES						\
"delete from blocks where fileid = ?1 and loff >= ?2;"
	dbfile_prepare_stmt(remove_block_hashes, REMOVE_BLOCK_HASHES);

#define REMOVE_EXTENT_HASHES						\
"delete from extents where fileid = ?1 and loff >= ?2;"
	dbfile_prepare_stmt(remove_extent_hashes, REMOVE_EXTENT_HASHES);

#define LOAD_FILEREC							\
"select filename, size, ino, flags from files where id = ?1;"
	dbfile_prepare_stmt(load_filerec, LOAD_FILEREC);

/*
 * One generation window's duplicate blocks: every block of a file new this
 * pass whose digest has another copy up to ?2, plus one older copy (the
 * "anchor") for each digest that has one.
 *
 * The window is read once, in g0, and never again by digest (#260, #265). g0
 * groups the window's rows through the sorter - never an IN (...) list of them,
 * which is a temp B-tree filled in random digest order that rewrites a page per
 * row. For each digest, g0 also finds the anchor: the lowest rowid among copies
 * from earlier passes (dedupe_seq <= ?1), one index probe per digest. No
 * earlier pass exists when ?1 = 0, so the probe is skipped there.
 *
 * A digest qualifies with two copies in the window, or one plus an anchor -
 * the same as "more than one copy up to ?2". Both branches below read grp, so
 * SQLite 3.35 and later computes g0 once and scans the result twice. Older
 * versions compute it twice, and are still faster than before (3.31: 0.17 s
 * against 0.44 s per pass). Do not add "as materialized" to force it: that
 * keyword needs 3.35, and nothing else here needs more than 3.25.
 *
 * The cross join keeps the window's files as the outer loop
 * (idx_files_dedupeseq) and reads their blocks by fileid; the planner would
 * otherwise probe every copy of each digest in grp, old ones included.
 *
 * The rows come out in the order the loaders need: every anchor first, then
 * the window's rows by file and then by rowid. So within one digest the older
 * copy leads, and the new copies follow in file order. Measurements are in
 * .claude/rules/hashfile-sqlite.md.
 */
#define GET_DUPLICATE_BLOCKS						\
"with g0(digest, cnt, anchor) as ( "					\
"	select w.digest, count(*), case when ?1 > 0 then ( "		\
"		select o.rowid from blocks o "				\
"		join files wo on o.fileid = wo.id "			\
"		where o.digest = w.digest and wo.dedupe_seq <= ?1 "	\
"		order by o.rowid limit 1) end "				\
"	from blocks w join files wf on w.fileid = wf.id "		\
"	where wf.dedupe_seq > ?1 and wf.dedupe_seq <= ?2 "		\
"	group by w.digest), "						\
"grp as ( "							\
"	select digest, anchor from g0 "					\
"	where cnt > 1 or anchor is not null) "				\
"select digest, fileid, loff from ( "					\
"	select b.digest, b.fileid, b.loff, 1 as n, b.rowid as r "	\
"	from files f cross join blocks b on b.fileid = f.id "		\
"	where f.dedupe_seq > ?1 and f.dedupe_seq <= ?2 "		\
"	and b.digest in (select digest from grp) "			\
"	union all "							\
"	select b.digest, b.fileid, b.loff, 0, b.rowid "			\
"	from grp join blocks b on b.rowid = grp.anchor) "		\
"order by n, fileid, r;"
	dbfile_prepare_stmt(get_duplicate_blocks, GET_DUPLICATE_BLOCKS);

/*
 * We need to select on both digest and len, otherwise we
 * could run into a situation where a single extent with a
 * colliding hash but different length gets placed into the
 * results tree, which will get very angry when it has a
 * result of only one extent.
 */
/*
 * Same generation-pass reduction as GET_DUPLICATE_FILES, and the same query
 * shape as GET_DUPLICATE_BLOCKS, keyed on (digest, len): the extents new this
 * pass plus one already-deduped copy per group (the anchor), rather than every
 * member. Extent dedupe takes the first list entry as target, so ordering the
 * anchor first keeps a stable target across passes without a per-group flag.
 *
 * Stable only if every window picks the same member (#279), as #199 made every
 * window do for whole files: up to two batches are in flight, and a window
 * whose target an earlier window is still moving strands its copies on storage
 * nothing frees. The first window used to take the lowest file id and every
 * later one the older copy with the lowest rowid; rowids follow hashing order,
 * and a large file listed first is hashed last. Both now take the smallest
 * (generation, file id, rowid). The earliest generation's member is in the
 * first window that has the group, and in every later window it is an older
 * copy; a copy that arrives later, in this run or the next, never outranks it.
 *
 * Extents whose file is a whole-file dup-group member (EXTENTS_LEFT_OUT) are
 * excluded *statically*, everywhere `extents` is read. The whole-file pass
 * deletes the rows of the members it moved, but some keep theirs for good
 * (FILE_EXTENTS_KEPT), and the extent load must not depend on that pass having
 * finished: that is what lets the two passes pipeline.
 */
#define GET_DUPLICATE_EXTENTS						\
"with g0(digest, len, cnt, anchor) as ( "				\
"	select w.digest, w.len, count(*), case when ?1 > 0 then ( "	\
"		select o.rowid " EXTENTS_OLDER_COPY("w")			\
"		order by wo.dedupe_seq, wo.id, o.rowid limit 1) end "	\
"	from extents w join files wf on w.fileid = wf.id "		\
"	where wf.dedupe_seq > ?1 and wf.dedupe_seq <= ?2 "		\
"	and not " EXTENTS_LEFT_OUT("wf")					\
"	group by w.digest, w.len), "					\
"grp as ( "							\
"	select digest, len, anchor from g0 "				\
"	where cnt > 1 or anchor is not null) "				\
"select digest, fileid, loff, len, poff from ( "			\
"	select e.digest, e.fileid, e.loff, e.len, e.poff, "		\
"	       1 as n, f.dedupe_seq as s, e.rowid as r "		\
"	from files f cross join extents e on e.fileid = f.id "		\
"	where f.dedupe_seq > ?1 and f.dedupe_seq <= ?2 "		\
"	and not " EXTENTS_LEFT_OUT("f")					\
"	and (e.digest, e.len) in (select digest, len from grp) "	\
"	union all "							\
"	select e.digest, e.fileid, e.loff, e.len, e.poff, 0, 0, e.rowid " \
"	from grp join extents e on e.rowid = grp.anchor) "		\
"order by n, s, fileid, r;"
	dbfile_prepare_stmt(get_duplicate_extents, GET_DUPLICATE_EXTENTS);

/*
 * Select duplicates, excluding future files.
 * Then, only keep duplicates if at least one entry is related to the
 * current pass: the (?1, ?2] range of dedupe generations. Loading many
 * generations per pass keeps the dedupe thread pool full instead of
 * draining it at every 1024-file scan batch.
 */
/*
 * A group whose copies span many scan generations was reprocessed once per
 * pass, dragging every already-deduped copy along each time (loaded and
 * re-fiemap-checked, only to be skipped). A pass only needs the copies new in
 * its generation range (?1, ?2] plus ONE already-deduped copy to act as the
 * dedupe target; the new copies converge on it, and the old copies - already
 * mutually shared from their own pass - never need reloading. A group qualifies
 * with a member in range and more than one member overall.
 */
/*
 * A generation window's whole-file duplicates: the members new this pass, plus
 * the group's *target*.
 *
 * The target is computed here rather than chosen by the worker, from columns
 * fixed at scan time, over every member of the group - not just this window's.
 * That is what makes it the same file in every window (#197). It was previously
 * min(id) among earlier members, with the first window free to elect someone
 * else by live fiemap; the two disagreed, so a window could dedupe into a file
 * that an overlapping earlier window was still relocating, stranding a cluster.
 *
 * The ranking is FILES_TARGET_ORDER. Every window sees the same rows, so every
 * window reaches the same answer, and since the target is never a destination it
 * never moves underneath anyone.
 *
 * A group counts every member too, not only those up to ?2. The target can sit
 * in a later window, and a member alone in an earlier one used to see a group
 * of one there; the target's window did not load it either, so it was never
 * deduped - 27% of the duplicate bytes of a first scan of a synthetic 600k-file
 * hashfile.
 *
 * Every window of *one run*, that is. A copy that arrives in a later run can
 * outrank every older one, and the older copies were deduped onto the previous
 * target in an earlier run (#272). So the window holding a target that is new
 * this run (its generation in (?1, ?2], and so above ?3, where this run's
 * whole-file pass started) also loads every member at or below ?3, and they move onto it.
 * Members of earlier windows of this run are not reloaded: every window of the
 * run elected the same target, so they are on it already.
 *
 * So a window can hold the target and no copy to move onto it: the target is
 * this window's only member and the rest sit in later windows, or in earlier
 * windows of this run. On a first scan that is every group whose target is
 * alone in its generation: 69,395 of them on bench-queries.py's `manyfiles`,
 * each printed as a skipped group. `tgt` keeps a group whose target is in the
 * window only if another member would load with it (in the window, or at or
 * below ?3); when the target is outside the window, any other member will do.
 * A group of one can do nothing (dext_work() is 0, and COUNT_FILES_WORK never
 * counted it), and the election still ranks every member, so no other group or
 * row changes.
 *
 * A window must not read all members of its groups, or a group is read again in
 * every window that holds one of its members: on 15M files, 1.8M groups of up
 * to 1,034, that was most of a report's 10 minutes. A group's target is the
 * first row of its idx_files_first or, if that has none, of its
 * idx_files_groups (FILES_ELECTED()), and the rest is read from the window's
 * files. Two things keep SQLite to that: `limit -1`, which stops it from merging
 * `e` and `tgt` into the outer query and electing once per member and use, and
 * the cross joins, which keep it from looking a window's files up by group. The
 * three parts of `r`: the window's members, the target among them if it is one;
 * a target outside the window; the older copies that a target new this run takes
 * with it (#272).
 */
#define GET_DUPLICATE_FILES							\
"with win(digest, size) as ( "						\
"	select distinct digest, size from files "			\
"	where dedupe_seq > ?1 and dedupe_seq <= ?2 "			\
"	and digest is not null and not (flags & 1)), "			\
"e(digest, size, fileid, seq) as ( "					\
"	select w.digest, w.size, " FILES_ELECTED("id", "w") ", "	\
	FILES_ELECTED("dedupe_seq", "w") " from win w limit -1), "	\
"tgt(digest, size, fileid, seq) as ( "					\
"	select digest, size, fileid, seq from e where exists ( "	\
"		select 1 from files m "					\
"		where m.digest = e.digest and m.size = e.size "		\
"		and m.id <> e.fileid and not (m.flags & 1) "		\
"		and (e.seq <= ?1 or e.seq > ?2 or m.dedupe_seq <= ?3 "	\
"		or (m.dedupe_seq > ?1 and m.dedupe_seq <= ?2))) "	\
"	limit -1) "							\
"select f.id, f.size, f.digest, f.filename, f.dedupe_seq, "		\
"       r.is_target, f.ino, f.flags from ( "				\
"	select w.id as id, w.id = t.fileid as is_target "		\
"	from files w cross join tgt t "					\
"	on t.digest = w.digest and t.size = w.size "			\
"	where w.dedupe_seq > ?1 and w.dedupe_seq <= ?2 "		\
"	and not (w.flags & 1) "						\
"	union all "							\
"	select fileid, 1 from tgt where seq <= ?1 or seq > ?2 "	\
"	union all "							\
"	select o.id, 0 from tgt t cross join files o "			\
"	on o.digest = t.digest and o.size = t.size "			\
"	where t.seq > ?1 and t.seq <= ?2 "				\
"	and o.dedupe_seq <= ?3 and not (o.flags & 1) "			\
"	and (o.dedupe_seq <= ?1 or o.dedupe_seq > ?2)) r "		\
"cross join files f on f.id = r.id "					\
"order by r.is_target desc, f.id;"
	dbfile_prepare_stmt(get_duplicate_files, GET_DUPLICATE_FILES);

/*
 * The extents of file ?1, if it is newer than generation ?2, in no extent
 * group: what the partial-mode block search may move (find_dupes.c), in the
 * order of their offsets. Whole-file group members are left out on both
 * sides, as GET_DUPLICATE_EXTENTS leaves them out: the whole-file dedupe sees to
 * them, and drops the extent rows of those it moved when it commits. The answer
 * must not depend on whether it has (#357), nor on which members keep theirs
 * (FILE_EXTENTS_KEPT). So a member itself never moves.
 */
#define GET_NONDUPE_EXTENTS						\
"select extents.loff, len, poff "					\
"FROM extents join files on files.id = extents.fileid "			\
"where files.id = ?1 and files.dedupe_seq > ?2 "			\
"and not " EXTENTS_LEFT_OUT("files")					\
"and not exists "							\
"(SELECT 1 FROM extents as e join files as ef on ef.id = e.fileid "	\
"where e.digest = extents.digest and e.rowid <> extents.rowid "	\
"and not " EXTENTS_LEFT_OUT("ef") ") order by extents.loff;"
	dbfile_prepare_stmt(get_nondupe_extents, GET_NONDUPE_EXTENTS);

#define DELETE_FILE \
"delete from files where path_hash = ?1 and filename = ?2;"
	dbfile_prepare_stmt(delete_file, DELETE_FILE);

#define DELETE_FILE_BY_ID \
"delete from files where id = ?1;"
	dbfile_prepare_stmt(delete_file_by_id, DELETE_FILE_BY_ID);

	/*
	 * Whether `digest` is null distinguishes a fully hashed file from one left
	 * partway through by an interrupted run (#159). Without it, matching
	 * mtime and size would read as "up to date" for a file that has no
	 * digest at all - the row is written before hashing starts, not after.
	 */
#define SELECT_FILE_CHANGES						\
"select mtime, size, filename, id, digest, flags from files "		\
"where ino = ?1 and subvol = ?2;"
	dbfile_prepare_stmt(select_file_changes, SELECT_FILE_CHANGES);

#define GET_MAX_DEDUPE_SEQ "select max(dedupe_seq) from files;"
	dbfile_prepare_stmt(get_max_dedupe_seq, GET_MAX_DEDUPE_SEQ);

	/*
	 * A row with no digest is the wreckage of an interrupted run - except
	 * where that run left a checkpoint to resume from, which is the whole
	 * point of keeping it (#159). Those rows are dropped by the scan itself
	 * once it decides the checkpoint is unusable.
	 */
#define DELETE_UNSCANNED_FILES						\
"delete from files where digest is NULL and "				\
"id not in (select fileid from scan_checkpoints);"
	dbfile_prepare_stmt(delete_unscanned_files, DELETE_UNSCANNED_FILES);

#define WRITE_CHECKPOINT						\
"INSERT OR REPLACE INTO scan_checkpoints "				\
"(fileid, loff, size, mtime, state, ext_loff, ext_len, ext_state) "	\
"VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8);"
	dbfile_prepare_stmt(write_checkpoint, WRITE_CHECKPOINT);

#define SELECT_CHECKPOINT						\
"select loff, size, mtime, state, ext_loff, ext_len, ext_state "	\
"from scan_checkpoints where fileid = ?1;"
	dbfile_prepare_stmt(select_checkpoint, SELECT_CHECKPOINT);

#define DELETE_CHECKPOINT "delete from scan_checkpoints where fileid = ?1;"
	dbfile_prepare_stmt(delete_checkpoint, DELETE_CHECKPOINT);


	/*
	 * Move a resumed file into this run's generation (#159). An update, not
	 * the usual upsert: replacing the row would cascade away the very
	 * checkpoint and hashes the resume is built on.
	 */
#define UPDATE_DEDUPE_SEQ "update files set dedupe_seq = ?2 where id = ?1;"
	dbfile_prepare_stmt(update_dedupe_seq, UPDATE_DEDUPE_SEQ);

	/* A file the dedupe failed on, from at or below the watermark ?3 to
	 * generation ?2 above it. */
#define REQUEUE_FILE							\
"update files set dedupe_seq = ?2 where id = ?1 and dedupe_seq <= ?3;"
	dbfile_prepare_stmt(requeue_file, REQUEUE_FILE);

#define SET_FILE_FLAGS "update files set flags = ?2 where id = ?1;"
	dbfile_prepare_stmt(set_file_flags, SET_FILE_FLAGS);

	/*
	 * FILEDUP_MEMBER for one row at a time, or a row of the same size that
	 * waits to be hashed. Without the index no dedupe phase ran, and the
	 * probes would read the whole table.
	 */
#define MAY_HAVE_COPY						\
"select case when exists (select 1 from sqlite_master "			\
"		where name in (" FILES_GROUP_INDEXES ")) "		\
"	then " FILEDUP_MEMBER("f") "or exists (select 1 from files u "	\
"		where u.digest is null and u.size = f.size) else 0 end "	\
"from files f where f.id = ?1 and f.digest is not null;"
	dbfile_prepare_stmt(may_have_copy, MAY_HAVE_COPY);

	/* An older binary deletes the rows and leaves the bit. */
#define COPY_KEEPS_EXTENTS						\
"select exists (select 1 from files f join files c "			\
"	on c.digest = f.digest and c.size = f.size "			\
"	where f.id = ?1 and c.id not in (?1, ?2) "			\
"	and c.flags & 2048 and not (c.flags & 1) "			\
"	and exists (select 1 from extents where fileid = c.id));"
	dbfile_prepare_stmt(copy_keeps_extents, COPY_KEEPS_EXTENTS);

	/* (extents, blocks) for dbfile_stored_hash_kinds(). */
#define STORED_HASH_KINDS						\
"select f.flags & 1 "							\
"or exists (select 1 from extents where fileid = f.id), "		\
"f.flags & 1 or exists (select 1 from blocks where fileid = f.id) "	\
"from files f where f.id = ?1;"
	dbfile_prepare_stmt(stored_hash_kinds, STORED_HASH_KINDS);

	/* Set ?2 and clear ?3 (row_change()), writing no row that has it so. */
#define CHANGE_FILE_FLAGS						\
"update files set flags = (flags | ?2) & ~?3 "				\
"where id = ?1 and (flags & ?2 <> ?2 or flags & ?3);"
	dbfile_prepare_stmt(change_file_flags, CHANGE_FILE_FLAGS);

	/* Snapshot-aware scan (#206). The donor's stored extent rows are the
	 * record array its fiemap reported, so they double as the exact
	 * re-check behind the layout key's hash. */
#define SELECT_LAYOUT							\
"select loff, poff, len from extents where fileid = ?1 order by loff;"
	dbfile_prepare_stmt(select_layout, SELECT_LAYOUT);

#define COPY_EXTENT_HASHES						\
"insert into extents (fileid, loff, poff, len, digest) "		\
"select ?1, loff, poff, len, digest from extents where fileid = ?2;"
	dbfile_prepare_stmt(copy_extent_hashes, COPY_EXTENT_HASHES);

#define COPY_BLOCK_HASHES						\
"insert into blocks (fileid, loff, digest) "				\
"select ?1, loff, digest from blocks where fileid = ?2;"
	dbfile_prepare_stmt(copy_block_hashes, COPY_BLOCK_HASHES);

	/* nr_extents comes from the donor because the two layouts were just
	 * proved identical; flags do not, since FILE_RO_SUBVOL describes where
	 * *this* file lives, not what it contains. */
#define COPY_SCANNED_FILE						\
"update files set digest = (select digest from files where id = ?2), "	\
"nr_extents = (select nr_extents from files where id = ?2), "		\
"flags = ?3 where id = ?1;"
	dbfile_prepare_stmt(copy_scanned_file, COPY_SCANNED_FILE);
	return result;

err:
	dbfile_close_handle(result);
	return NULL;
}

struct dbhandle *dbfile_open_handle(char *filename)
{
	const struct open_spec spec = {
		.mode = OPEN_WRITE, .lookaside = HANDLE_LOOKASIDE_SLOTS,
	};

	return open_handle(filename, &spec);
}

struct dbhandle *dbfile_open_scan_handle(char *filename, bool blocksize_given)
{
	const struct open_spec spec = {
		.mode = OPEN_SCAN, .blocksize_given = blocksize_given,
		.lookaside = HANDLE_LOOKASIDE_SLOTS,
	};

	return open_handle(filename, &spec);
}

struct dbhandle *dbfile_open_scan_writer(char *filename)
{
	const struct open_spec spec = {
		.mode = OPEN_WRITE, .lookaside = SCAN_WRITER_LOOKASIDE_SLOTS,
	};

	return open_handle(filename, &spec);
}

/*
 * Open a hashfile for a read-only report. Issues no writes, so it is safe to
 * run concurrently with a deduping oans (no WAL write-lock contention) and
 * never modifies or recreates the file. Returns NULL if the file is missing or
 * is not an oans hashfile.
 *
 * Everything read through the handle is one snapshot: a report's figures come
 * from several statements, and a scan committing between two of them made --json
 * report more files hashed than tracked. The transaction ends with the handle.
 */
struct dbhandle *dbfile_open_handle_ro(char *filename)
{
	const struct open_spec spec = { .mode = OPEN_REPORT };
	struct dbhandle *db = open_handle(filename, &spec);

	if (db && dbfile_snapshot_begin(db)) {
		dbfile_close_handle(db);
		return NULL;
	}
	return db;
}

int dbfile_has_scan_config(char *filename)
{
	enum hashfile_kind kind;
	struct scan_config sc;
	int64_t app_id;
	sqlite3 *db;
	int have = 1;

	if (!sqlite3_open_v2(filename, &db, OPEN_FLAGS, NULL)) {
		sqlite3_busy_timeout(db, 30000);
		if (!dbfile_identify(db, &app_id, &kind)) {
			if (kind == HASHFILE_NEW) {
				have = 0;
			} else if (kind != HASHFILE_FOREIGN) {
				have = read_scan_config(db, &sc);
				scan_config_free(&sc);
			}
		}
	}
	sqlite3_close(db);
	return have;
}

/*
 * dbfile_close_handle takes struct dbhandle*.
 * we need a function that takes void* so we
 * can pass it to register_cleanup without
 * causing UB.
 */
static void cleanup_dbhandle(void *db)
{
	dbfile_close_handle(db);
}

struct dbhandle *dbfile_open_handle_thread(struct threads_pool *pool,
					   char *filename)
{
	struct dbhandle *db;
	dbfile_lock();
	db = dbfile_open_handle(filename);
	dbfile_unlock();

	if (db)
		register_cleanup(pool, (void*)&cleanup_dbhandle, db);
	return db;
}
