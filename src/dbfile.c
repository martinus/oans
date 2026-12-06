#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sqlite3.h>
#include <errno.h>
#include <unistd.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <time.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <pwd.h>

#include "csum.h"
#include "filerec.h"
#include "hash-tree.h"
#include "results-tree.h"
#include "file_scan.h"
#include "debug.h"
#include "term.h"

#include "dbfile.h"
#include "dbfile_int.h"
#include "opt.h"
#include "longpath.h"

static struct dbhandle *gdb = NULL;

static sqlite3 *__dbfile_open_handle(char *filename, bool force_create,
				     bool readonly);
static int read_config(sqlite3 *db, struct dbfile_config *cfg);

int file_set_filename(struct file *f, const char *name)
{
	char *dup = NULL;

	if (name) {
		dup = strdup(name);
		if (!dup)
			return -1;
	}
	free(f->filename);
	f->filename = dup;
	return 0;
}

void file_cleanup(struct file *f)
{
	free(f->filename);
	f->filename = NULL;
}

static GMutex io_mutex; /* Locks db writes */

/*
 * Diagnostic counters for the write lock (DUPEREMOVE_SCAN_STATS). total counts
 * every dbfile_lock(); contended counts the acquisitions that could not be
 * taken uncontended (a worker/producer had to block behind another writer);
 * wait_ns sums the nanoseconds those contended acquisitions spent blocked. The
 * contended:total ratio says how *often* threads collide, but only wait_ns says
 * whether it *costs* anything: divided by contended it gives the average stall
 * (nanoseconds are harmless, tens of microseconds are not), and as a sum it is
 * the total thread-time lost to the lock across the scan.
 */
static _Atomic uint64_t iolock_total, iolock_contended, iolock_wait_ns;

#if (SQLITE_VERSION_NUMBER < 3007015)
#define	perror_sqlite(_err, _why)					\
	eprintf("%s(): Database error %d while %s: %s\n",	\
		__FUNCTION__, _err, _why, "[sqlite3_errstr() unavailable]")
#else
#define	perror_sqlite(_err, _why)					\
	eprintf("%s()/%ld: Database error %d while %s: %s\n",	\
		__FUNCTION__, syscall(SYS_gettid), _err, _why, sqlite3_errstr(_err))
#endif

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

struct dbhandle *dbfile_get_handle(void)
{
	return gdb;
}

void dbfile_lock(void)
{
	atomic_fetch_add_explicit(&iolock_total, 1, memory_order_relaxed);
	/*
	 * trylock first so we can tell contended acquisitions apart from
	 * uncontended ones: if it fails the lock was held, so this caller
	 * blocks (and we count it, timing the wait) before taking it for real.
	 * The clock reads are only on the already-slow contended path, so they
	 * do not weigh on the uncontended hot path.
	 */
	if (!g_mutex_trylock(&io_mutex)) {
		uint64_t t0 = mono_ns();

		g_mutex_lock(&io_mutex);
		atomic_fetch_add_explicit(&iolock_contended, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&iolock_wait_ns, mono_ns() - t0,
					  memory_order_relaxed);
	}
}

void dbfile_get_lock_stats(uint64_t *total, uint64_t *contended,
			   uint64_t *wait_ns)
{
	*total = atomic_load_explicit(&iolock_total, memory_order_relaxed);
	*contended = atomic_load_explicit(&iolock_contended, memory_order_relaxed);
	*wait_ns = atomic_load_explicit(&iolock_wait_ns, memory_order_relaxed);
}

void dbfile_unlock(void)
{
	g_mutex_unlock(&io_mutex);
}

static void dbfile_config_defaults(struct dbfile_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->blocksize = blocksize;
	memcpy(cfg->hash_type, HASH_TYPE, 8);

	cfg->major = DB_FILE_MAJOR;
	cfg->minor = DB_FILE_MINOR;
}

static int dbfile_get_dbpath(sqlite3 *db, char *path)
{
	int ret;
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	const char *buf;

#define GET_DBPATH "select file from pragma_database_list where name = 'main' limit 1;"
	ret = sqlite3_prepare_v2(db, GET_DBPATH, -1, &stmt, NULL);
	if (ret) {
		perror_sqlite(ret, "preparing statement");
		return ret;
	}

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "fetching database's backend path");
		return ret;
	}

	buf = (char *)sqlite3_column_text(stmt, 0);
	if (strnlen(buf, PATH_MAX) != 0) {
		strncpy(path, buf, PATH_MAX);
	} else {
		strcpy(path, "(null)");
	}

	return 0;
}

/*
 * Run a query returning one integer (a count, a PRAGMA, ...) and return its
 * value; 0 on error or no row.
 */
uint64_t dbfile_query_u64(sqlite3 *db, const char *sql)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	uint64_t v = 0;

	if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_ROW)
		v = sqlite3_column_int64(stmt, 0);
	return v;
}

/* Best-effort: a read-only handle can't write the header, which is fine. */
static void dbfile_stamp_application_id(sqlite3 *db)
{
	char sql[64];

	snprintf(sql, sizeof(sql), "PRAGMA application_id = %d;", OANS_APP_ID);
	sqlite3_exec(db, sql, NULL, NULL, NULL);
}

/*
 * One integer from `sql`, or 0 when it returns no row. Unlike
 * dbfile_query_u64(), a failure is an error rather than a 0: "no such table"
 * and "file is not a database" must not read as "empty".
 */
static int query_i64(sqlite3 *db, const char *sql, int64_t *out)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);

	*out = 0;
	if (ret)
		return ret;
	ret = sqlite3_step(stmt);
	if (ret == SQLITE_ROW) {
		*out = sqlite3_column_int64(stmt, 0);
		return 0;
	}
	return ret == SQLITE_DONE ? 0 : ret;
}

enum hashfile_kind {
	HASHFILE_NEW,		/* empty: no schema, no brand */
	HASHFILE_OURS,		/* carries the oans brand */
	HASHFILE_OLD,		/* an unbranded duperemove or pre-brand oans one */
	HASHFILE_FOREIGN,	/* anything else: not ours to touch */
};

/*
 * What `db` is, asked before anything writes to it (#275). A mistyped
 * --hashfile can name another program's database, and every step of opening
 * one writes: the journal mode, the tables, the brand, and on a failed check
 * the unlink that recreates it. So only a file that is empty, or that is
 * provably a hashfile, may reach them. An unbranded hashfile is recognised by
 * the config row every duperemove and oans version wrote.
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
	ret = query_i64(db, "PRAGMA application_id;", app_id);
	if (ret)
		return ret == SQLITE_NOTADB ? 0 : ret;
	if (*app_id == OANS_APP_ID) {
		*kind = HASHFILE_OURS;
		return 0;
	}
	if (*app_id != 0)
		return 0;

	ret = query_i64(db, "select count(*) from sqlite_master;", &v);
	if (ret || v == 0) {
		if (!ret)
			*kind = HASHFILE_NEW;
		return ret;
	}

	ret = query_i64(db, "select count(*) from sqlite_master where "
			"type = 'table' and name = 'config';", &v);
	if (ret || v == 0)
		return ret;
	ret = query_i64(db, "select count(*) from config where "
			"keyname = 'version_major';", &v);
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

	ret = query_i64(db, "select count(*) from sqlite_master where "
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

		ret = q ? query_i64(db, q, &have) : SQLITE_NOMEM;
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

static int dbfile_check(sqlite3 *db, struct dbfile_config *cfg)
{
	char path[PATH_MAX + 1];
	int app_id = 0;

	/* An error message below prints it (#288: it was left uninitialised). */
	if (dbfile_get_dbpath(db, path))
		snprintf(path, sizeof(path), "(unknown path)");

	/*
	 * oans requires its brand. A brand-new file was stamped before this
	 * check (see dbfile_prepare); anything reaching here without the brand
	 * is a foreign or pre-brand (e.g. duperemove) hashfile - refuse it, and
	 * the caller recreates it as an oans file.
	 */
	app_id = (int)dbfile_query_u64(db, "PRAGMA application_id;");
	if (app_id != OANS_APP_ID) {
		/* escape-ok: the hashfile is oans's own --hashfile argument,
		 * not a name found in a scanned tree. */
		eprintf("Hashfile %s is not an oans hashfile "
			"(application_id 0x%08x); refusing to use it\n", path,
			(unsigned)app_id);
		return EIO;
	}

	if (cfg->major != DB_FILE_MAJOR || cfg->minor != DB_FILE_MINOR) {
		eprintf("Hash db version mismatch (mine: %d.%d, file: %d.%d)\n",
			DB_FILE_MAJOR, DB_FILE_MINOR, cfg->major, cfg->minor);
		return EIO;
	}


	if (strncasecmp(cfg->hash_type, HASH_TYPE, 8)) {
		/* escape-ok: the hashfile is oans's own --hashfile argument,
		 * not a name found in a scanned tree. */
		eprintf("Error: Hashfile %s uses \"%.*s\" for checksums "
			"but we are using %.*s.\nYou are probably "
			"using a hashfile generated from an old version, "
			"which cannot be read anymore.\n", path, 8,
			cfg->hash_type, 8, HASH_TYPE);
		return EINVAL;
	}

	if (cfg->blocksize != blocksize) {
		vprintf("Using blocksize %uK from hashfile (%uK "
			"blocksize requested).\n", cfg->blocksize/1024,
			blocksize/1024);
		blocksize = cfg->blocksize;
	}

	return 0;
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
 * path_hash is csum_path(filename): a compact 64-bit stand-in for the full
 * path in the uniqueness index. The path text is still stored (files must be
 * opened by name to dedupe), but UNIQUE is enforced on the hash so its
 * automatic index costs 8 bytes/row instead of a second copy of every path.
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
	 * after the first hits it - so the error is discarded rather than
	 * probed for with a PRAGMA table_info round-trip.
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
	sqlite3_exec(db, "ALTER TABLE files ADD COLUMN nr_extents INTEGER NOT NULL DEFAULT 0",
		     NULL, NULL, NULL);

	static const char * const run_history_adds[] = {
		"ALTER TABLE run_history ADD COLUMN skip_permission INTEGER NOT NULL DEFAULT 0",
		"ALTER TABLE run_history ADD COLUMN skip_unreadable INTEGER NOT NULL DEFAULT 0",
		"ALTER TABLE run_history ADD COLUMN skip_path_too_long INTEGER NOT NULL DEFAULT 0",
		"ALTER TABLE run_history ADD COLUMN skip_unsupported_fs INTEGER NOT NULL DEFAULT 0",
		"ALTER TABLE run_history ADD COLUMN readonly_subvols INTEGER NOT NULL DEFAULT 0",
	};
	for (unsigned int i = 0; i < ARRAY_SIZE(run_history_adds); i++)
		sqlite3_exec(db, run_history_adds[i], NULL, NULL, NULL);
	ret = SQLITE_OK;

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

/*
 * Indexes used only by the find-dupes phase, not while scanning. They are
 * created after the scan's bulk insert rather than at open, so the first scan
 * of a fresh hashfile does not pay to maintain them on every insert - random
 * digest keys are the worst case for incremental B-tree maintenance, and a
 * one-shot build sorts once instead. Once built they persist in the hashfile,
 * so later incremental scans keep them up to date cheaply and the "if not
 * exists" below is a no-op.
 */
int dbfile_create_search_indexes(struct dbhandle *db)
{
	int ret;

#define CREATE_SEARCH_INDEXES						\
"create index if not exists idx_blocks_digest on blocks(digest);"	\
"create index if not exists idx_extents_digest_len on extents(digest, len);" \
"create index if not exists idx_files_digest_size on files(digest, size);"
/* Their names once more, for a bulk change that would rather re-sort. */
#define DROP_SEARCH_INDEXES						\
"drop index if exists idx_blocks_digest;"				\
"drop index if exists idx_extents_digest_len;"				\
"drop index if exists idx_files_digest_size;"
	ret = sqlite3_exec(db->db, CREATE_SEARCH_INDEXES, NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "creating search indexes");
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
 * Set when this run built the hashfile from scratch - a brand-new file or one
 * recreated after a failed check. Such a file is written at insert density with
 * no freelist, so dbfile_maybe_vacuum() forces a one-off compaction for it.
 */
static bool hashfile_rebuilt;

static int dbfile_prepare(sqlite3 **db_p, bool readonly)
{
	sqlite3 *db = *db_p;
	struct dbfile_config cfg;
	int ret;
	char dbpath[PATH_MAX + 1];

	/*
	 * Read-only open (report modes: --stats/--history/--json/-L): verify the
	 * file is an oans hashfile but issue no writes at all - no table/index
	 * DDL, no config sync, no recreate-on-mismatch. This is what makes those
	 * commands safe to run while another oans is deduping: they never contend
	 * for the WAL write lock (and never clobber a foreign file).
	 */
	if (readonly) {
		if (read_config(db, &cfg))
			return -1;
		return dbfile_check(db, &cfg);
	}

	ret = create_tables(db);
	if (ret) {
		perror_sqlite(ret, "creating tables");
		return ret;
	}

	ret = create_indexes(db);
	if (ret) {
		perror_sqlite(ret, "creating indexes");
		return ret;
	}

	ret = dbfile_get_dbpath(db, dbpath);
	if (ret)
		return ret;

	/*
	 * dbfile_identify() let only an empty file through unbranded, so one
	 * without the brand here is new and ours: brand it before the strict
	 * check below. (The in-memory database is new on its first handle.)
	 */
	if (dbfile_query_u64(db, "PRAGMA application_id;") == 0) {
		dbfile_stamp_application_id(db);
		hashfile_rebuilt = true;
	}

	ret = read_config(db, &cfg);
	if (ret) {
		perror_sqlite(ret, "reading initial db config");
		return ret;
	}

	ret = dbfile_check(db, &cfg);
	if (ret && strcmp("(null)", dbpath) != 0) {
		eprintf("Recreating hashfile ..\n");
		sqlite3_close(db);
		/* longpath-ok: the hashfile itself. */
	ret = unlink(dbpath);
		if ( ret && errno != ENOENT) {
			ret = errno;
			eprintf("Error %d while unlinking old "
				"db file \"%s\" : %s\n", ret, dbpath,
				strerror(ret));
			return ret;
		}

		/*
		 * Hand the freshly-opened handle back to the caller: dbfile_prepare
		 * took *db_p by reference precisely so this replacement propagates.
		 * The old handle was just closed above; returning it (as the by-value
		 * version did) left the caller using freed memory and leaking this new
		 * one.
		 */
		db = __dbfile_open_handle(dbpath, false, false);
		*db_p = db;
		if (!db)
			return -1;
		return dbfile_prepare(db_p, false);
	}

	/* May store the default config, if fields were missing
	 * or if the database did not exist
	 */
	ret = __dbfile_sync_config(db, &cfg);
	if (ret) {
		perror_sqlite(ret, "sync db config");
		return ret;
	}

	return 0;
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

static sqlite3 *__dbfile_open_handle(char *filename, bool force_create,
				     bool readonly)
{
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
		return __dbfile_open_handle(filename, true, false);
	}

	if (ret) {
		report_db_open_error(filename, db);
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

		switch (kind) {
		case HASHFILE_OURS:
			if (readonly && shadow_run_history(db)) {
				sqlite3_close(db);
				return NULL;
			}
			break;
		case HASHFILE_NEW:
			if (!readonly) {
				make_new_hashfile_private(db);
				break;
			}
			/* escape-ok: oans's own --hashfile argument. */
			eprintf("Hashfile %s is empty\n", filename);
			sqlite3_close(db);
			return NULL;
		case HASHFILE_OLD:
			if (readonly) {
				/* escape-ok: oans's own --hashfile argument. */
				eprintf("Hashfile %s was written by duperemove "
					"or an older oans; a scan rebuilds it\n",
					filename);
				sqlite3_close(db);
				return NULL;
			}
			eprintf("Recreating hashfile ..\n");
			sqlite3_close(db);
			/* longpath-ok: the hashfile itself. */
			if (unlink(filename) && errno != ENOENT) {
				ret = errno;
				/* escape-ok: oans's own --hashfile argument. */
				eprintf("Error %d while unlinking old db file "
					"\"%s\" : %s\n", ret, filename,
					strerror(ret));
				return NULL;
			}
			return __dbfile_open_handle(filename, true, false);
		case HASHFILE_FOREIGN:
			/* escape-ok: oans's own --hashfile argument. */
			if (app_id)
				eprintf("Error: %s belongs to another program "
					"(application_id 0x%08x); refusing to "
					"touch it. Check the --hashfile path.\n",
					filename, (unsigned)app_id);
			else	/* escape-ok: oans's own --hashfile argument. */
				eprintf("Error: %s is not an oans hashfile; "
					"refusing to touch it. Check the "
					"--hashfile path.\n", filename);
			sqlite3_close(db);
			return NULL;
		}
	}

	ret = dbfile_set_modes(db, readonly);
	if (ret) {
		sqlite3_close(db);
		return NULL;
	}

	ret = dbfile_prepare(&db, readonly);
	if (ret) {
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

/*
 * True when file F is a member of a whole-file dup group (scanned, same
 * digest+size, >1 member) - the same membership GET_DUPLICATE_FILES tests.
 * Whole-file dedupe remaps/removes their extents, so both the extent loader
 * (GET_DUPLICATE_EXTENTS) and the pending-work byte count
 * (dbfile_count_dupe_work) must exclude them. Defined once so the loader and
 * the progress total can't silently drift.
 *
 * Deliberately a correlated exists probe (via idx_files_digest_size), NOT a
 * materialized membership set: a "select ... group by digest, size" CTE is a
 * full-table group-by that a 3.5M-file hashfile pays ~6 s to materialize on
 * EVERY per-batch extent load, serializing the streaming producer while the
 * dedupe pool sits idle (measured: 21.7 s -> 0.2 s per batch load). The probe
 * only touches the rows the enclosing query already examines.
 *
 * F is the SQL alias of the `files` row being tested, as a string literal.
 */
#define FILEDUP_MEMBER(F)						\
"(" F ".digest is not null and not (" F ".flags & 1) "			\
"and exists (select 1 from files fdup "					\
"	where fdup.digest = " F ".digest and fdup.size = " F ".size "	\
"	and fdup.id <> " F ".id and not (fdup.flags & 1))) "

/*
 * The extent rows that can be the older member of the group of extent W: same
 * (digest, len), from a generation at or below ?1, and not in a whole-file
 * group. For the loader (GET_DUPLICATE_EXTENTS) ?1 is the start of the pass,
 * and it takes the first such row as the group's anchor. For the work estimate
 * (dbfile_count_dupe_work) ?1 is the start of the whole dedupe phase, and it
 * asks only whether one exists. Across the passes of one phase the two agree:
 * a group's first new member is the older member of every later pass. Defined
 * once for the same reason as FILEDUP_MEMBER: if the rule differs, the
 * progress total is wrong.
 */
#define EXTENTS_OLDER_COPY(W)						\
"from extents o join files wo on o.fileid = wo.id "			\
"where o.digest = " W ".digest and o.len = " W ".len "			\
"and wo.dedupe_seq <= ?1 and not " FILEDUP_MEMBER("wo")

static struct dbhandle *open_handle(char *filename, bool readonly)
{
	struct dbhandle *result = calloc(1, sizeof(struct dbhandle));
	result->db = __dbfile_open_handle(filename, false, readonly);

	if (!result->db)
		goto err;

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
	if (readonly)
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
"where fileid = ?2 and loff = ?3;"
	dbfile_prepare_stmt(update_extent_poff, UPDATE_EXTENT_POFF);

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
"select filename, size from files where id = ?1;"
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
 * Extents whose file is a whole-file dup-group member (FILEDUP_MEMBER) are
 * excluded *statically*, everywhere `extents` is read. The whole-file pass
 * deletes exactly those rows (dbfile_remove_extent_hashes) for every member it
 * processes, so the end state is identical to relying on that deletion having
 * happened first - but the static exclusion means the extent load no longer
 * depends on the whole-file pass finishing, which is what lets the two passes
 * pipeline.
 */
#define GET_DUPLICATE_EXTENTS						\
"with g0(digest, len, cnt, anchor) as ( "				\
"	select w.digest, w.len, count(*), case when ?1 > 0 then ( "	\
"		select o.rowid " EXTENTS_OLDER_COPY("w")			\
"		order by wo.dedupe_seq, wo.id, o.rowid limit 1) end "	\
"	from extents w join files wf on w.fileid = wf.id "		\
"	where wf.dedupe_seq > ?1 and wf.dedupe_seq <= ?2 "		\
"	and not " FILEDUP_MEMBER("wf")					\
"	group by w.digest, w.len), "					\
"grp as ( "							\
"	select digest, len, anchor from g0 "				\
"	where cnt > 1 or anchor is not null) "				\
"select digest, fileid, loff, len, poff from ( "			\
"	select e.digest, e.fileid, e.loff, e.len, e.poff, "		\
"	       1 as n, f.dedupe_seq as s, e.rowid as r "		\
"	from files f cross join extents e on e.fileid = f.id "		\
"	where f.dedupe_seq > ?1 and f.dedupe_seq <= ?2 "		\
"	and not " FILEDUP_MEMBER("f")					\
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
 * mutually shared from their own pass - never need reloading. `grp` is the set
 * of qualifying groups (a member in range, and >1 member overall).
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
 * Ranking: a read-only member first (the kernel will not write one, so it is
 * the copy that must be the source), then fewest extents as of its scan, then
 * lowest id to break ties. Every window sees the same rows, so every window
 * reaches the same answer, and since the target is never a destination it never
 * moves underneath anyone.
 *
 * `grp` counts every member too, not only those up to ?2. The target can sit
 * in a later window, and a member alone in an earlier one used to see a group
 * of one there; the target's window did not load it either, so it was never
 * deduped - 27% of the duplicate bytes of a first scan of a synthetic 600k-file
 * hashfile.
 *
 * Every window of *one run*, that is. A copy that arrives in a later run can
 * outrank every older one (fewer extents, or read-only), and the older copies
 * were deduped onto the previous target in an earlier run (#272). So the
 * window holding a target that is new this run (its generation in (?1, ?2],
 * and so above ?3, where this dedupe phase started) also loads every member at
 * or below ?3, and they move onto it. Members of earlier windows of this run
 * are not reloaded: every window of the run elected the same target, so they
 * are on it already.
 *
 * So a window can hold the target and no copy to move onto it: the target is
 * this window's only member and the rest sit in later windows, or in earlier
 * windows of this run. On a first scan that is every group whose target is
 * alone in its generation: 69,395 of them on bench-queries.py's `manyfiles`,
 * each printed as a skipped group. `tgt` keeps a group whose target is in the
 * window only if another member would load with it (in the window, or at or
 * below ?3), one index probe per such group; when the target is outside the
 * window, grp's member in the window is not the target. A group of one can do
 * nothing (dext_work() is 0, and COUNT_FILES_WORK never counted it), and the
 * election still ranks every member, so no other group or row changes.
 */
#define GET_DUPLICATE_FILES							\
"with grp(digest, size) as ( "							\
"	select digest, size from files "				\
"	where not (flags & 1) and (digest, size) in ( "			\
"		select digest, size from files "				\
"		where dedupe_seq > ?1 and dedupe_seq <= ?2 "			\
"		and not (flags & 1)) "						\
"	group by digest, size having count(*) > 1), "			\
"tgt(digest, size, fileid, seq) as ( "				\
"	select digest, size, id, dedupe_seq from ( "			\
"		select digest, size, id, dedupe_seq, row_number() over ( "	\
"			partition by digest, size "			\
"			order by (flags & 2) desc, nr_extents, id) rn "	\
"		from files where not (flags & 1) "			\
"		and (digest, size) in (select digest, size from grp)) t "	\
"	where rn = 1 and (t.dedupe_seq <= ?1 or t.dedupe_seq > ?2 "	\
"	or exists ( "						\
"		select 1 from files m "					\
"		where m.digest = t.digest and m.size = t.size "		\
"		and m.id <> t.id and not (m.flags & 1) "		\
"		and (m.dedupe_seq <= ?3 "				\
"		or (m.dedupe_seq > ?1 and m.dedupe_seq <= ?2))))) "	\
"select f.id, f.size, f.digest, f.filename, f.dedupe_seq, "		\
"       (f.id = t.fileid) as is_target "					\
"from files f join tgt t on t.digest = f.digest and t.size = f.size "	\
"where not (f.flags & 1) and ( "					\
"	(f.dedupe_seq > ?1 and f.dedupe_seq <= ?2) or f.id = t.fileid "	\
"	or (t.seq > ?1 and t.seq <= ?2 and f.dedupe_seq <= ?3)) "	\
"order by is_target desc, f.id;"
	dbfile_prepare_stmt(get_duplicate_files, GET_DUPLICATE_FILES);

#define GET_NONDUPE_EXTENTS						\
"select extents.loff, len, poff "					\
"FROM extents join files on files.id = extents.fileid "			\
"where files.id = ?1 and not exists "					\
"(SELECT 1 FROM extents as e where e.digest = extents.digest "		\
"and e.rowid <> extents.rowid);"
	dbfile_prepare_stmt(get_nondupe_extents, GET_NONDUPE_EXTENTS);

#define DELETE_FILE \
"delete from files where path_hash = ?1 and filename = ?2;"
	dbfile_prepare_stmt(delete_file, DELETE_FILE);

#define DELETE_FILE_BY_ID \
"delete from files where id = ?1;"
	dbfile_prepare_stmt(delete_file_by_id, DELETE_FILE_BY_ID);

	/*
	 * `digest is not null` distinguishes a fully hashed file from one left
	 * partway through by an interrupted run (#159). Without it, matching
	 * mtime and size would read as "up to date" for a file that has no
	 * digest at all - the row is written before hashing starts, not after.
	 */
#define SELECT_FILE_CHANGES						\
"select mtime, size, filename, id, digest is not null, flags from files " \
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

	/* Mark an up-to-date row as rechecked (#273). */
#define ADD_FILE_FLAGS "update files set flags = flags | ?2 where id = ?1;"
	dbfile_prepare_stmt(add_file_flags, ADD_FILE_FLAGS);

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

#define RENAME_FILE							\
"update or replace files set filename = ?1, path_hash = ?2 where id = ?3;"
	dbfile_prepare_stmt(rename_file, RENAME_FILE);
	return result;

err:
	dbfile_close_handle(result);
	return NULL;
}

struct dbhandle *dbfile_open_handle(char *filename)
{
	return open_handle(filename, false);
}

/*
 * Shrink (or grow) a handle's SQLite page-cache budget from the default. Used to
 * cap peak RSS: the walker and search-pool connections don't run the heavy
 * dedupe joins, so they don't need the full DB_CACHE_KB_DEFAULT each.
 */
void dbfile_set_cache_kb(struct dbhandle *db, unsigned int kb)
{
	char pragma[48];
	int ret;

	if (!db)
		return;
	snprintf(pragma, sizeof(pragma), "PRAGMA cache_size = -%u", kb);
	ret = sqlite3_exec(db->db, pragma, NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "adjusting cache size");
}

/*
 * Open a hashfile for a read-only report. Issues no writes, so it is safe to
 * run concurrently with a deduping oans (no WAL write-lock contention) and
 * never modifies or recreates the file. Returns NULL if the file is missing or
 * is not an oans hashfile.
 */
struct dbhandle *dbfile_open_handle_ro(char *filename)
{
	return open_handle(filename, true);
}

void dbfile_close_handle(struct dbhandle *db)
{
	if(db) {
		/* struct stmts is a named array of sqlite3_stmt*
		 * let's iterate over all unnamed elements and
		 * finalize each of them
		 */
		sqlite3_stmt **stmts = (sqlite3_stmt**)&(db->stmts);

		int len = sizeof(struct stmts) / sizeof(sqlite3_stmt*);
		for (int i = 0; i < len; i++) {
			sqlite3_finalize(stmts[i]);
		}

		sqlite3_close(db->db);
		free(db);
	}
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

struct dbhandle *dbfile_open_handle_thread(struct threads_pool *pool)
{
	struct dbhandle *db;
	dbfile_lock();
	db = dbfile_open_handle(options.hashfile);
	dbfile_unlock();

	if (db)
		register_cleanup(pool, (void*)&cleanup_dbhandle, db);
	return db;
}

int dbfile_begin_trans(sqlite3 *db)
{
	int ret;

	ret = sqlite3_exec(db, "begin transaction", NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "starting transaction");
	return ret;
}

int dbfile_update_extent_poff(struct dbhandle *db, int64_t fileid,
				uint64_t loff, uint64_t poff)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.update_extent_poff;

	ret = sqlite3_bind_int64(stmt, 1, poff);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 2, fileid);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 3, loff);
	if (ret)
		goto bind_error;

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing statement");
		return ret;
	}

	ret = 0;
bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");

	return ret;
}

/* Run one statement that returns no rows; print why it failed. */
int dbfile_exec(sqlite3 *db, const char *sql)
{
	int ret = sqlite3_exec(db, sql, NULL, NULL, NULL);

	if (ret)
		perror_sqlite(ret, sql);
	return ret;
}

int dbfile_commit_trans(sqlite3 *db)
{
	int ret;

	ret = sqlite3_exec(db, "commit transaction", NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "committing transaction");
	return ret;
}

/*
 * Copy what the WAL holds into the database, as far as open readers allow.
 * Once all of it is copied, the next write transaction restarts the WAL from
 * its start instead of growing it (#261). A no-op without WAL.
 */
void dbfile_checkpoint(sqlite3 *db)
{
	int ret = sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE,
					    NULL, NULL);

	if (ret && ret != SQLITE_BUSY)	/* busy: another checkpoint runs */
		perror_sqlite(ret, "checkpointing the WAL");
}

int dbfile_abort_trans(sqlite3 *db)
{
	int ret;

	ret = sqlite3_exec(db, "rollback transaction", NULL, NULL, NULL);
	if (ret)
		perror_sqlite(ret, "aborting transaction");
	return ret;
}

int dbfile_group_begin(struct dbhandle *db)
{
	return dbfile_begin_trans(db->db);
}

int dbfile_group_commit(struct dbhandle *db)
{
	return dbfile_commit_trans(db->db);
}

int dbfile_snapshot_begin(struct dbhandle *db)
{
	return dbfile_begin_trans(db->db);
}

int dbfile_snapshot_end(struct dbhandle *db)
{
	return dbfile_commit_trans(db->db);
}

void dbfile_memory_usage(uint64_t *used, uint64_t *highwater)
{
	*highwater = sqlite3_memory_highwater(0);
	*used = sqlite3_memory_used();
}

static int sync_config_text(sqlite3_stmt *stmt, const char *key, char *val,
			    int len)
{
	int ret;

	ret = sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
	if (ret)
		goto out;
	ret = sqlite3_bind_text(stmt, 2, val, len, SQLITE_TRANSIENT);
	if (ret)
		goto out;
	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE)
		goto out;
	sqlite3_reset(stmt);

	ret = 0;
out:
	return ret;
}

static int sync_config_int(sqlite3_stmt *stmt, const char *key, int64_t val)
{
	int ret;

	ret = sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);
	if (ret)
		goto out;
	ret = sqlite3_bind_int64(stmt, 2, val);
	if (ret)
		goto out;
	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE)
		goto out;
	sqlite3_reset(stmt);

	ret = 0;
out:
	return ret;
}

int __dbfile_sync_config(sqlite3 *db, struct dbfile_config *cfg)
{
	int ret = 0;
	char uuid[37]; /* 36-bytes uuid + \0 */
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;

	ret = sqlite3_prepare_v2(db,
				 "insert or replace into config VALUES (?1, ?2)", -1,
				 &stmt, NULL);
	if (ret) {
		perror_sqlite(ret, "preparing statement");
		return ret;
	}

	ret = sync_config_text(stmt, "hash_type", cfg->hash_type, 8);
	if (ret)
		goto out;

	ret = sync_config_int(stmt, "block_size", cfg->blocksize);
	if (ret)
		goto out;

	ret = sync_config_int(stmt, "dedupe_sequence", cfg->dedupe_seq);
	if (ret)
		goto out;

	ret = sync_config_int(stmt, "version_minor", cfg->minor);
	if (ret)
		goto out;

	uuid_unparse(cfg->fs_uuid, uuid);
	ret = sync_config_text(stmt, "fs_uuid", uuid, 36);
	if (ret)
		goto out;

	/*
	 * Always write version_major last so we have an easy check
	 * whether the config table was fully written.
	 */
	ret = sync_config_int(stmt, "version_major", cfg->major);
	if (ret)
		goto out;

out:
	if (ret) {
		perror_sqlite(ret, "binding");
	}

	return ret;
}

int dbfile_sync_config(struct dbhandle *db, struct dbfile_config *cfg)
{
	return __dbfile_sync_config(db->db, cfg);
}

static int get_config_int(sqlite3_stmt *stmt, const char *name, int *val);
static int get_config_int64(sqlite3_stmt *stmt, const char *name, int64_t *val);
static int sync_config_int(sqlite3_stmt *stmt, const char *key, int64_t val);

/* Delete every row of `table`, then insert each of `n` strings in order. */
static int replace_string_rows(sqlite3 *db, const char *insert_sql,
			       const char *delete_sql, char **vals, int n)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret, i;

	ret = sqlite3_exec(db, delete_sql, NULL, NULL, NULL);
	if (ret)
		return ret;

	ret = sqlite3_prepare_v2(db, insert_sql, -1, &stmt, NULL);
	if (ret)
		return ret;

	for (i = 0; i < n; i++) {
		sqlite3_reset(stmt);
		ret = sqlite3_bind_text(stmt, 1, vals[i], -1, SQLITE_STATIC);
		if (!ret && sqlite3_step(stmt) != SQLITE_DONE)
			ret = -1;
		if (ret)
			return ret;
	}
	return 0;
}

int dbfile_store_scan_config(struct dbhandle *dbh, const struct scan_config *sc)
{
	sqlite3 *db = dbh->db;
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret;

	ret = sqlite3_exec(db, "begin transaction", NULL, NULL, NULL);
	if (ret)
		return ret;

	ret = sqlite3_prepare_v2(db,
		"insert or replace into config values (?1, ?2)", -1, &stmt, NULL);
	if (ret)
		goto err;

	/* A marker row lets load distinguish "stored" from "never stored". */
	if ((ret = sync_config_int(stmt, "scan_config", 1)) ||
	    (ret = sync_config_int(stmt, "opt_run_dedupe", sc->run_dedupe)) ||
	    (ret = sync_config_int(stmt, "opt_recurse", sc->recurse)) ||
	    (ret = sync_config_int(stmt, "opt_skip_zeroes", sc->skip_zeroes)) ||
	    (ret = sync_config_int(stmt, "opt_skip_readonly_subvols",
				   sc->skip_readonly_subvols)) ||
	    (ret = sync_config_int(stmt, "opt_only_whole_files", sc->only_whole_files)) ||
	    (ret = sync_config_int(stmt, "opt_do_block_hash", sc->do_block_hash)) ||
	    (ret = sync_config_int(stmt, "opt_dedupe_same_file", sc->dedupe_same_file)) ||
	    (ret = sync_config_int(stmt, "opt_min_filesize", (int64_t)sc->min_filesize)) ||
	    (ret = sync_config_int(stmt, "opt_max_filesize", (int64_t)sc->max_filesize)))
		goto err;

	ret = replace_string_rows(db,
		"insert into scan_roots(path) values (?1)",
		"delete from scan_roots", sc->roots, sc->nroots);
	if (ret)
		goto err;

	ret = replace_string_rows(db,
		"insert into scan_excludes(pattern) values (?1)",
		"delete from scan_excludes", sc->excludes, sc->nexcludes);
	if (ret)
		goto err;

	ret = sqlite3_exec(db, "commit transaction", NULL, NULL, NULL);
	if (ret)
		goto err;
	return 0;

err:
	perror_sqlite(ret, "storing scan config");
	sqlite3_exec(db, "rollback transaction", NULL, NULL, NULL);
	return ret ? ret : -1;
}

/* Read all rows of a single-TEXT-column table into a malloc'd char* array. */
static int load_string_rows(sqlite3 *db, const char *sql,
			    char ***out, int *nout)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	char **arr = NULL;
	int n = 0, cap = 0, ret;

	*out = NULL;
	*nout = 0;

	ret = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
	if (ret)
		return ret;

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		const unsigned char *txt = sqlite3_column_text(stmt, 0);

		if (n == cap) {
			cap = cap ? cap * 2 : 8;
			arr = realloc(arr, cap * sizeof(*arr));
			abort_on(!arr);
		}
		arr[n++] = strdup(txt ? (const char *)txt : "");
	}
	if (ret != SQLITE_DONE) {
		for (int i = 0; i < n; i++)
			free(arr[i]);
		free(arr);
		return ret;
	}

	*out = arr;
	*nout = n;
	return 0;
}

int dbfile_load_scan_config(struct dbhandle *dbh, struct scan_config *sc)
{
	sqlite3 *db = dbh->db;
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int present = 0, ret;
	int64_t mfs = 0;
	const char *what;

	memset(sc, 0, sizeof(*sc));

	/*
	 * Every failure answers < 0, never a SQLite code: callers read > 0 as
	 * "a configuration was loaded", and a replay that took a failed read
	 * of scan_excludes for a stored config with no excludes scanned and
	 * deduped what the job was set up to skip, exiting 0.
	 */
#define SELECT_CONFIG "select keyval from config where keyname=?1;"
	what = "preparing the config query";
	ret = sqlite3_prepare_v2(db, SELECT_CONFIG, -1, &stmt, NULL);
	if (ret)
		goto err;

	/* get_config_int*() report their own errors. */
	if (get_config_int(stmt, "scan_config", &present))
		goto fail;
	if (!present)
		return 0;	/* no stored configuration */

	if (get_config_int(stmt, "opt_run_dedupe", &sc->run_dedupe) ||
	    get_config_int(stmt, "opt_recurse", &sc->recurse) ||
	    get_config_int(stmt, "opt_skip_zeroes", &sc->skip_zeroes) ||
	    /*
	     * Absent in a hashfile written before #156, and written as -1
	     * ("auto") by 1.7.x, which resolved it to "skip" under -d. Both
	     * mean "the user never asked for it", so both must land on the
	     * current default rather than on 1.7.x's; only an explicit 1
	     * survives a replay (#182).
	     */
	    get_config_int(stmt, "opt_skip_readonly_subvols",
			   &sc->skip_readonly_subvols) ||
	    get_config_int(stmt, "opt_only_whole_files", &sc->only_whole_files) ||
	    get_config_int(stmt, "opt_do_block_hash", &sc->do_block_hash) ||
	    get_config_int(stmt, "opt_dedupe_same_file", &sc->dedupe_same_file))
		goto fail;
	if (sc->skip_readonly_subvols < 0)
		sc->skip_readonly_subvols = 0;

	if (get_config_int64(stmt, "opt_min_filesize", &mfs))
		goto fail;
	sc->min_filesize = (uint64_t)mfs;
	/*
	 * Additive key: a hashfile written before --max-filesize existed has
	 * no row, and get_config_int64() then leaves the caller's value
	 * alone - 0, "no upper bound", which is the behaviour those runs had.
	 */
	mfs = 0;
	if (get_config_int64(stmt, "opt_max_filesize", &mfs))
		goto fail;
	sc->max_filesize = (uint64_t)mfs;

	what = "reading the stored scan roots";
	ret = load_string_rows(db, "select path from scan_roots order by rowid;",
			       &sc->roots, &sc->nroots);
	if (ret)
		goto err;
	what = "reading the stored excludes";
	ret = load_string_rows(db,
			       "select pattern from scan_excludes order by rowid;",
			       &sc->excludes, &sc->nexcludes);
	if (ret)
		goto err;

	return 1;

err:
	perror_sqlite(ret, what);
fail:
	scan_config_free(sc);
	return -1;
}

void scan_config_free(struct scan_config *sc)
{
	int i;

	for (i = 0; i < sc->nroots; i++)
		free(sc->roots[i]);
	free(sc->roots);
	for (i = 0; i < sc->nexcludes; i++)
		free(sc->excludes[i]);
	free(sc->excludes);
	memset(sc, 0, sizeof(*sc));
}

int dbfile_record_run(struct dbhandle *dbh, const struct run_record *r)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret;

	ret = sqlite3_prepare_v2(dbh->db,
		"insert into run_history(ts, duration_ms, files_scanned, "
		"reclaimed, groups, kernel_bytes, deduped, skip_permission, "
		"skip_unreadable, skip_path_too_long, skip_unsupported_fs, "
		"readonly_subvols) "
		"values (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)",
		-1, &stmt, NULL);
	if (ret)
		goto out;

	sqlite3_bind_int64(stmt, 1, r->ts);
	sqlite3_bind_int64(stmt, 2, r->duration_ms);
	sqlite3_bind_int64(stmt, 3, r->files_scanned);
	sqlite3_bind_int64(stmt, 4, r->reclaimed);
	sqlite3_bind_int64(stmt, 5, r->groups);
	/* Legacy NOT NULL column, no longer read; mirror reclaimed to satisfy it. */
	sqlite3_bind_int64(stmt, 6, r->reclaimed);
	sqlite3_bind_int64(stmt, 7, r->deduped);
	sqlite3_bind_int64(stmt, 8, r->skip_permission);
	sqlite3_bind_int64(stmt, 9, r->skip_unreadable);
	sqlite3_bind_int64(stmt, 10, r->skip_path_too_long);
	sqlite3_bind_int64(stmt, 11, r->skip_unsupported_fs);
	sqlite3_bind_int64(stmt, 12, r->readonly_subvols);

	if (sqlite3_step(stmt) != SQLITE_DONE)
		ret = -1;
out:
	if (ret)
		perror_sqlite(ret, "recording run history");
	return ret;
}

int dbfile_get_run_summary(struct dbhandle *dbh, struct run_summary *s)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret;

	memset(s, 0, sizeof(*s));
	ret = sqlite3_prepare_v2(dbh->db,
		"select count(*), ifnull(sum(reclaimed),0), "
		"ifnull(sum(files_scanned),0), ifnull(min(ts),0), "
		"ifnull(max(ts),0), ifnull(sum(skip_permission "
		"+ skip_unreadable + skip_path_too_long "
		"+ skip_unsupported_fs),0) from run_history", -1, &stmt, NULL);
	if (ret) {
		perror_sqlite(ret, "reading run summary");
		return ret;
	}
	if (sqlite3_step(stmt) == SQLITE_ROW) {
		s->runs = sqlite3_column_int64(stmt, 0);
		s->total_reclaimed = sqlite3_column_int64(stmt, 1);
		s->total_files = sqlite3_column_int64(stmt, 2);
		s->first_ts = sqlite3_column_int64(stmt, 3);
		s->last_ts = sqlite3_column_int64(stmt, 4);
		s->total_skip_errors = sqlite3_column_int64(stmt, 5);
	}

	/*
	 * The most recent run's buckets, separately: a lifetime total only ever
	 * grows, so it cannot tell "last night's run lost a subtree" from "one
	 * run did, months ago". The alarm belongs on the latest row.
	 */
	sqlite3_finalize(stmt);
	stmt = NULL;
	ret = sqlite3_prepare_v2(dbh->db,
		"select skip_permission, skip_unreadable, skip_path_too_long, "
		"skip_unsupported_fs, readonly_subvols "
		"from run_history order by rowid desc limit 1",
		-1, &stmt, NULL);
	if (ret) {
		perror_sqlite(ret, "reading last run skips");
		return ret;
	}
	if (sqlite3_step(stmt) == SQLITE_ROW) {
		s->last_skip_permission = sqlite3_column_int64(stmt, 0);
		s->last_skip_unreadable = sqlite3_column_int64(stmt, 1);
		s->last_skip_path_too_long = sqlite3_column_int64(stmt, 2);
		s->last_skip_unsupported_fs = sqlite3_column_int64(stmt, 3);
		s->last_readonly_subvols = sqlite3_column_int64(stmt, 4);
	}
	return 0;
}

static int __dbfile_count_rows(sqlite3_stmt *s, uint64_t *num)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = s;

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "retrieving count from table (step)");
		return ret;
	}

	*num = sqlite3_column_int64(stmt, 0);
	return 0;
}

int dbfile_get_stats(struct dbhandle *db, struct dbfile_stats *stats)
{
	int ret = 0;
	ret = __dbfile_count_rows(db->stmts.count_b_hashes, &(stats->num_b_hashes));
	if (ret)
		return ret;

	ret = __dbfile_count_rows(db->stmts.count_e_hashes, &(stats->num_e_hashes));
	if (ret)
		return ret;

	ret = __dbfile_count_rows(db->stmts.count_files, &(stats->num_files));
	if (ret)
		return ret;

	return ret;
}

/*
 * VACUUM reclaims free pages, but SQLite reuses them - so under normal scanning
 * the freelist stays near empty and a full-database rewrite would reclaim
 * nothing. It only fills up after a large prune (e.g. many deleted files
 * removed from the hashfile), which is exactly when the rewrite pays off. So
 * VACUUM only when a meaningful fraction of the file is actually free.
 *
 * The exception is a from-scratch build (hashfile_rebuilt): it has no freelist,
 * but its pages sit at insert density - the random-key path_hash/digest indexes
 * fill to only ~2/3 - so a one-off VACUUM meaningfully compacts it.
 */
#define VACUUM_FREE_PCT		25

int64_t dbfile_drop_block_hashes(struct dbhandle *db)
{
	int64_t before;
	int ret;

	before = (int64_t)dbfile_query_u64(db->db, "select count(*) from blocks");
	if (!before)
		return 0;

	ret = sqlite3_exec(db->db, "delete from blocks", NULL, NULL, NULL);
	if (ret) {
		perror_sqlite(ret, "deleting block hashes");
		return -1;
	}

	return before;
}

int dbfile_vacuum(struct dbhandle *db)
{
	int ret = sqlite3_exec(db->db, "VACUUM", NULL, NULL, NULL);

	if (ret)
		perror_sqlite(ret, "vacuuming hashfile");
	return ret;
}

void dbfile_maybe_vacuum(struct dbhandle *db)
{
	uint64_t freelist, total;
	int ret;

	freelist = dbfile_query_u64(db->db, "PRAGMA freelist_count");
	total = dbfile_query_u64(db->db, "PRAGMA page_count");

	if (!hashfile_rebuilt &&
	    (total == 0 || freelist * 100 < total * VACUUM_FREE_PCT))
		return;

	/* Announce without a trailing newline and finish the line with "done"
	 * afterwards, so the compaction never looks like it is still running once
	 * it has completed. The progress printer is not running here, so the
	 * partial line is buffered - flush it before the (possibly slow) VACUUM. */
	if (hashfile_rebuilt) {
		qprintf("Compacting the rebuilt hashfile ... ");
	} else {
		vprintf("Vacuuming hashfile: %"PRIu64" of %"PRIu64" pages free ... ",
			freelist, total);
	}
	fflush(stdout);

	/* Maintenance only: a failure here must not fail the run. */
	ret = sqlite3_exec(db->db, "VACUUM", NULL, NULL, NULL);

	if (ret) {
		if (hashfile_rebuilt) {
			qprintf("\n");
		} else {
			vprintf("\n");
		}
		perror_sqlite(ret, "vacuuming hashfile");
	} else if (hashfile_rebuilt) {
		qprintf("done\n");
	} else {
		vprintf("done\n");
	}
}

static int get_config_int(sqlite3_stmt *stmt, const char *name, int *val)
{
	int64_t v = val ? *val : 0;	/* preserve caller's default if no row */
	int ret = get_config_int64(stmt, name, val ? &v : NULL);

	if (val)
		*val = (int)v;
	return ret;
}

static int get_config_int64(sqlite3_stmt *stmt, const char *name, int64_t *val)
{
	int ret;

	if (!val)
		return 0;

	ret = sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
	if (ret) {
		perror_sqlite(ret, "retrieving row from config table (bind)");
		return ret;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW)
		*val = sqlite3_column_int64(stmt, 0);

	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "retrieving row from config table (step)");
		return ret;
	}

	sqlite3_reset(stmt);
	return 0;
}

static int get_config_text(sqlite3_stmt *stmt, const char *name, char *val, int len)
{
	int ret;
	const unsigned char *local;

	if (!val)
		return 0;

	ret = sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
	if (ret) {
		perror_sqlite(ret, "retrieving row from config table (bind)");
		return ret;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		int have;

		/* A foreign or damaged config can hold a shorter value, or NULL
		 * (#288): copy only what is there. */
		local = sqlite3_column_text(stmt, 0);
		have = local ? sqlite3_column_bytes(stmt, 0) : 0;
		memset(val, 0, len);
		memcpy(val, local ? (const void *)local : "", have < len ? have : len);
	}

	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "retrieving row from config table (step)");
		return ret;
	}

	sqlite3_reset(stmt);

	return 0;
}

static int __dbfile_get_config(sqlite3 *db, struct dbfile_config *cfg)
{
	int ret;
	/*
	 * Zero-initialised so the buffer is always NUL-terminated: get_config_text
	 * memcpy()s exactly `len` (36) bytes without terminating, and if the
	 * config row is absent it writes nothing at all - either way uuid_parse()
	 * below would otherwise strlen() past uninitialised bytes.
	 */
	char uuid[37] = "";	/* 36-byte uuid + NUL */
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;

#define SELECT_CONFIG "select keyval from config where keyname=?1;"
	ret = sqlite3_prepare_v2(db, SELECT_CONFIG, -1, &stmt, NULL);
	if (ret) {
		perror_sqlite(ret, "preparing statement");
		goto out;
	}

	ret = get_config_int(stmt, "block_size", (int *)&cfg->blocksize);
	if (ret)
		goto out;

	ret = get_config_text(stmt, "hash_type", cfg->hash_type, 8);
	if (ret)
		goto out;

	ret = get_config_int(stmt, "version_major", &cfg->major);
	if (ret)
		goto out;

	ret = get_config_int(stmt, "version_minor", &cfg->minor);
	if (ret)
		goto out;

	ret = get_config_int(stmt, "dedupe_sequence", (int *)&cfg->dedupe_seq);
	if (ret)
		goto out;

	ret = get_config_text(stmt, "fs_uuid", uuid, 36);
	if (ret)
		goto out;

	uuid_parse(uuid, cfg->fs_uuid);

out:
	if (ret != 0)
		perror_sqlite(ret, "__dbfile_get_config");
	return ret;
}

static int read_config(sqlite3 *db, struct dbfile_config *cfg)
{
	dbfile_config_defaults(cfg);
	return __dbfile_get_config(db, cfg);
}

int dbfile_get_config(struct dbhandle *db, struct dbfile_config *cfg)
{
	return read_config(db->db, cfg);
}

/* Returns 0 on error, and the inserted rowid on success */
int64_t dbfile_store_file_info(struct dbhandle *db, struct file *dbfile)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.write_file;

	ret = sqlite3_bind_int64(stmt, 1, dbfile->ino);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 2, dbfile->subvol);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_text(stmt, 3, dbfile->filename, -1, SQLITE_STATIC);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 4, csum_path(dbfile->filename));
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 5, dbfile->size);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 6, dbfile->mtime);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int(stmt, 7, dbfile->dedupe_seq);
	if (ret)
		goto bind_error;

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing sql");
		goto out_error;
	}

	return sqlite3_last_insert_rowid(db->db);

bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");
out_error:
	return 0;
}

/* Step a statement that returns no rows, reporting anything but a clean end. */
static int step_done(sqlite3_stmt *stmt)
{
	int ret = sqlite3_step(stmt);

	if (ret == SQLITE_DONE)
		return 0;

	perror_sqlite(ret, "executing statement");
	return ret;
}

/* Run a statement whose only parameter is a fileid. */
static int run_by_fileid(sqlite3_stmt *stmt, int64_t fileid)
{
	int ret = sqlite3_bind_int64(stmt, 1, fileid);

	if (ret) {
		perror_sqlite(ret, "binding values");
		return ret;
	}
	return step_done(stmt);
}

/* ... and one that takes a second value after it. */
static int run_by_fileid_arg(sqlite3_stmt *stmt, int64_t fileid, uint64_t arg)
{
	int ret = sqlite3_bind_int64(stmt, 2, arg);

	if (ret) {
		perror_sqlite(ret, "binding values");
		return ret;
	}
	return run_by_fileid(stmt, fileid);
}

int dbfile_remove_extent_hashes(struct dbhandle *db, int64_t fileid)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.remove_extent_hashes;
	return run_by_fileid_arg(stmt, fileid, 0);
}

int dbfile_remove_hashes_from(struct dbhandle *db, int64_t fileid, uint64_t loff)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *b = db->stmts.remove_block_hashes;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *e = db->stmts.remove_extent_hashes;

	ret = run_by_fileid_arg(b, fileid, loff);
	if (ret)
		return ret;
	return run_by_fileid_arg(e, fileid, loff);
}

int dbfile_remove_hashes(struct dbhandle *db, int64_t fileid)
{
	return dbfile_remove_hashes_from(db, fileid, 0);
}

int dbfile_store_block_hashes(struct dbhandle *db, int64_t fileid,
				uint64_t nb_hash, struct block_csum *hashes)
{
	int ret;
	uint64_t i;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.insert_block;

	for (i = 0; i < nb_hash; i++) {
		ret = sqlite3_bind_int64(stmt, 1, fileid);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_int64(stmt, 2, hashes[i].loff);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_blob(stmt, 3, hashes[i].digest, DIGEST_LEN,
					SQLITE_STATIC);
		if (ret)
			goto bind_error;

		ret = sqlite3_step(stmt);
		if (ret != SQLITE_DONE) {
			perror_sqlite(ret, "executing statement");
			goto out_error;
		}

		sqlite3_reset(stmt);
	}

	ret = 0;
bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");
out_error:

	return ret;
}

int dbfile_update_scanned_file(struct dbhandle *db, int64_t fileid,
				unsigned char *digest, unsigned int flags,
				unsigned int nr_extents)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.update_scanned_file;

	ret = sqlite3_bind_blob(stmt, 1, digest, DIGEST_LEN,
				SQLITE_STATIC);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 2, flags);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 3, fileid);
	if (ret)
		goto bind_error;

	ret = sqlite3_bind_int64(stmt, 4, nr_extents);
	if (ret)
		goto bind_error;

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing statement");
		goto out_error;
	}

	ret = 0;
bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");
out_error:
	return ret;
}

int dbfile_store_checkpoint(struct dbhandle *db, int64_t fileid,
			    const struct scan_checkpoint *cp)
{
	int ret;
	size_t len = running_checksum_state_size();
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.write_checkpoint;

	ret = sqlite3_bind_int64(stmt, 1, fileid);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 2, cp->loff);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 3, cp->size);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 4, cp->mtime);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_blob(stmt, 5, cp->file_state, len, SQLITE_STATIC);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 6, cp->ext_loff);
	if (ret)
		goto bind_error;
	ret = sqlite3_bind_int64(stmt, 7, cp->ext_len);
	if (ret)
		goto bind_error;
	ret = cp->has_ext_state ?
		sqlite3_bind_blob(stmt, 8, cp->ext_state, len, SQLITE_STATIC) :
		sqlite3_bind_null(stmt, 8);
	if (ret)
		goto bind_error;

	return step_done(stmt);

bind_error:
	perror_sqlite(ret, "binding values");
	return ret;
}

/*
 * Read one file's checkpoint into the caller's buffers, which must each hold
 * running_checksum_state_size() bytes.
 *
 * False when there is no checkpoint, or when a stored state is not exactly that
 * size - a blob written by a build whose snapshot differed, which is unreadable
 * here for the same reason a foreign one is (running_checksum_restore() would
 * refuse it a moment later anyway).
 */
bool dbfile_load_checkpoint(struct dbhandle *db, int64_t fileid,
			    struct scan_checkpoint *cp)
{
	int ret;
	size_t len = running_checksum_state_size();
	int ext_len;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.select_checkpoint;

	ret = sqlite3_bind_int64(stmt, 1, fileid);
	if (ret) {
		perror_sqlite(ret, "binding fileid");
		return false;
	}

	ret = sqlite3_step(stmt);
	if (ret == SQLITE_DONE)
		return false;
	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "fetching a checkpoint");
		return false;
	}

	ext_len = sqlite3_column_bytes(stmt, 6);
	if ((size_t)sqlite3_column_bytes(stmt, 3) != len ||
	    (ext_len != 0 && (size_t)ext_len != len))
		return false;

	cp->loff = sqlite3_column_int64(stmt, 0);
	cp->size = sqlite3_column_int64(stmt, 1);
	cp->mtime = sqlite3_column_int64(stmt, 2);
	memcpy(cp->file_state, sqlite3_column_blob(stmt, 3), len);
	cp->ext_loff = sqlite3_column_int64(stmt, 4);
	cp->ext_len = sqlite3_column_int64(stmt, 5);
	cp->has_ext_state = ext_len != 0;
	if (cp->has_ext_state)
		memcpy(cp->ext_state, sqlite3_column_blob(stmt, 6), len);

	return true;
}

int dbfile_load_checkpointed_paths(struct dbhandle *db, char ***out, int *nout)
{
	/*
	 * Biggest remainder first, which is the order the csum queue wants them
	 * in anyway - though the queue re-sorts, so this is only a tie-break.
	 */
	return load_string_rows(db->db,
				"select f.filename from scan_checkpoints c "
				"join files f on f.id = c.fileid "
				"order by f.size - c.loff desc;", out, nout);
}

int dbfile_remove_checkpoint(struct dbhandle *db, int64_t fileid)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.delete_checkpoint;
	return run_by_fileid(stmt, fileid);
}

int dbfile_layout_matches(struct dbhandle *db, int64_t donor,
			  const struct fiemap *fm)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.select_layout;
	unsigned int i = 0;
	int ret;

	ret = sqlite3_bind_int64(stmt, 1, donor);
	if (ret) {
		perror_sqlite(ret, "binding values");
		return -1;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		const struct fiemap_extent *e;

		if (i >= fm->fm_mapped_extents)
			return 0;		/* donor has more records */
		e = &fm->fm_extents[i++];
		if ((uint64_t)sqlite3_column_int64(stmt, 0) != e->fe_logical ||
		    (uint64_t)sqlite3_column_int64(stmt, 1) != e->fe_physical ||
		    (uint64_t)sqlite3_column_int64(stmt, 2) != e->fe_length)
			return 0;
	}

	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "reading a donor's extent layout");
		return -1;
	}

	/* Zero rows means the donor stored no extents at all - nothing to
	 * verify against, so decline. */
	return i == fm->fm_mapped_extents && i > 0;
}

int dbfile_copy_scanned_file(struct dbhandle *db, int64_t dst, int64_t donor,
			     unsigned int flags)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *ext = db->stmts.copy_extent_hashes;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *blk = db->stmts.copy_block_hashes;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *row = db->stmts.copy_scanned_file;
	int ret;

	/* ?1 = destination, ?2 = donor - run_by_fileid_arg()'s shape exactly. */
	ret = run_by_fileid_arg(ext, dst, donor);
	if (!ret)
		ret = run_by_fileid_arg(blk, dst, donor);
	if (!ret)
		ret = sqlite3_bind_int64(row, 3, flags);
	if (!ret)
		ret = run_by_fileid_arg(row, dst, donor);
	if (ret)
		perror_sqlite(ret, "copying a donor's hashes");
	return ret;
}

int dbfile_update_dedupe_seq(struct dbhandle *db, int64_t fileid, uint64_t seq)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.update_dedupe_seq;
	return run_by_fileid_arg(stmt, fileid, seq);
}

int dbfile_add_file_flags(struct dbhandle *db, int64_t fileid,
			  unsigned int flags)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.add_file_flags;
	return run_by_fileid_arg(stmt, fileid, flags);
}

int dbfile_store_extent_hashes(struct dbhandle *db, int64_t fileid,
				uint64_t nb_hash, struct extent_csum *hashes)
{
	int ret;
	uint64_t i;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.insert_extent;

	for (i = 0; i < nb_hash; i++) {
		/*
		 * If len == 0, then this extent was never scanned and
		 * must be skipped.
		 */
		if (hashes[i].len == 0)
			continue;

		ret = sqlite3_bind_int64(stmt, 1, fileid);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_int64(stmt, 2, hashes[i].loff);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_int64(stmt, 3, hashes[i].poff);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_int64(stmt, 4, hashes[i].len);
		if (ret)
			goto bind_error;

		ret = sqlite3_bind_blob(stmt, 5, hashes[i].digest, DIGEST_LEN,
					SQLITE_STATIC);
		if (ret)
			goto bind_error;

		ret = sqlite3_step(stmt);
		if (ret != SQLITE_DONE) {
			perror_sqlite(ret, "executing statement");
			goto out_error;
		}

		sqlite3_reset(stmt);
	}

	ret = 0;
bind_error:
	if (ret)
		perror_sqlite(ret, "binding values");
out_error:

	return ret;
}

int dbfile_load_one_filerec(struct dbhandle *db, int64_t fileid,
				   struct filerec **file)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.load_filerec;
	const unsigned char *filename;
	uint64_t size;

	*file = NULL;

	ret = sqlite3_bind_int64(stmt, 1, fileid);
	if (ret) {
		perror_sqlite(ret, "binding fileid");
		return ret;
	}

	ret = sqlite3_step(stmt);
	if (ret == SQLITE_DONE) {
		dprintf("dbfile_load_one_filerec: no file found in hashdb: fileid = %lu\n", fileid);
		return 0;
	}

	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "executing statement");
		return ret;
	}

	filename = sqlite3_column_text(stmt, 0);
	size = sqlite3_column_int64(stmt, 1);

	*file = filerec_new((const char *)filename, fileid, size);
	if (!*file)
		return ENOMEM;

	return 0;
}

/* Return the cached filerec for fileid, loading it from the db if needed. */
static int find_or_load_filerec(struct dbhandle *db, int64_t fileid,
				struct filerec **file)
{
	int ret;

	*file = filerec_find(fileid);
	if (*file)
		return 0;

	ret = dbfile_load_one_filerec(db, fileid, file);
	if (ret)
		eprintf("Error loading filerec (%"PRIu64") from db\n", fileid);
	return ret;
}

int dbfile_load_block_hashes(struct dbhandle *db, struct hash_tree *hash_tree,
			     unsigned int seq_lo, unsigned int seq_hi)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_duplicate_blocks;
	uint64_t loff;
	int64_t fileid;
	unsigned char *digest;
	struct filerec *file;

	ret = sqlite3_bind_int64(stmt, 1, seq_lo);
	if (!ret)
		ret = sqlite3_bind_int64(stmt, 2, seq_hi);
	if (ret) {
		perror_sqlite(ret, "binding value");
		return ret;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		digest = (unsigned char *)sqlite3_column_blob(stmt, 0);
		fileid = sqlite3_column_int64(stmt, 1);
		loff = sqlite3_column_int64(stmt, 2);

		ret = find_or_load_filerec(db, fileid, &file);
		if (ret)
			return ret;

		ret = insert_hashed_block(hash_tree, digest, file, loff);
		if (ret)
			return ENOMEM;
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "looking up hash");
		return ret;
	}

	return 0;
}

int dbfile_load_extent_hashes(struct dbhandle *db, struct results_tree *res,
			      unsigned int seq_lo, unsigned int seq_hi)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_duplicate_extents;
	uint64_t loff, poff, len;
	int64_t fileid;
	unsigned char *digest;
	struct filerec *file;

	ret = sqlite3_bind_int64(stmt, 1, seq_lo);
	if (!ret)
		ret = sqlite3_bind_int64(stmt, 2, seq_hi);
	if (ret) {
		perror_sqlite(ret, "binding value");
		return ret;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		digest = (unsigned char *)sqlite3_column_blob(stmt, 0);
		fileid = sqlite3_column_int64(stmt, 1);
		loff = sqlite3_column_int64(stmt, 2);
		len = sqlite3_column_int64(stmt, 3);
		poff = sqlite3_column_int64(stmt, 4);

		ret = find_or_load_filerec(db, fileid, &file);
		if (ret)
			return ret;

		ret = insert_one_result(res, digest, file, loff, len, poff);
		if (ret)
			return ENOMEM;
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "looking up hash");
		return ret;
	}

	return 0;
}

int dbfile_load_nondupe_file_extents(struct dbhandle *db, struct filerec *file,
				     struct file_extent **ret_extents,
				     unsigned int *num_extents)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_nondupe_extents;
	uint64_t count = 0, capacity = 0;
	struct file_extent *extents = NULL;

	ret = sqlite3_bind_int64(stmt, 1, file->fileid);
	if (ret) {
		perror_sqlite(ret, "binding values");
		goto out;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (count == capacity) {
			struct file_extent *tmp;

			/* Grow geometrically to avoid O(n^2) copying. */
			capacity = capacity ? capacity * 2 : 16;
			tmp = realloc(extents, capacity * sizeof(struct file_extent));
			if (!tmp) {
				ret = ENOMEM;
				goto out;
			}
			extents = tmp;
		}

		extents[count].loff = sqlite3_column_int64(stmt, 0);
		extents[count].len = sqlite3_column_int64(stmt, 1);
		extents[count].poff = sqlite3_column_int64(stmt, 2);

		count++;
	}

	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "stepping nondupe extents statement");
		goto out;
	}
	ret = 0;
out:
	/*
	 * Publish only what survives. Assigning the out-parameters before the
	 * free would hand a failing caller a pointer to freed memory, and a
	 * partial count beside it - and the count is the more dangerous half,
	 * since a caller that trusts it over the return value reads freed
	 * memory of a plausible length. Clearing both is what makes "this
	 * returned an error" and "there is nothing here" the same state.
	 */
	if (ret) {
		free(extents);
		extents = NULL;
		count = 0;
	}
	*ret_extents = extents;
	*num_extents = count;
	return ret;
}

static int iter_cb(void *priv, int argc, char **argv,
		char **column [[maybe_unused]])
{
	iter_files_func func = priv;

	abort_on(argc != 3);
	func(argv[0], argv[1], argv[2]);
	return 0;
}

int dbfile_iter_files(struct dbhandle *db, iter_files_func func)
{
	int ret;

#define	LIST_FILES	"select filename, ino, subvol from files;"
	ret = sqlite3_exec(db->db, LIST_FILES, iter_cb, func, NULL);
	if (ret) {
		perror_sqlite(ret, "Running sql to list files.");
		return ret;
	}

	return 0;
}

int dbfile_remove_file(struct dbhandle *db, const char *filename)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.delete_file;

	if (debug) {
		declare_display_path(disp, filename);

		dprintf("Remove file \"%s\" from the db\n", disp);
	}

	ret = sqlite3_bind_int64(stmt, 1, csum_path(filename));
	if (ret) {
		perror_sqlite(ret, "binding path_hash for sql");
		return ret;
	}

	ret = sqlite3_bind_text(stmt, 2, filename, -1, SQLITE_STATIC);
	if (ret) {
		perror_sqlite(ret, "binding filename for sql");
		return ret;
	}

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing sql");
		return ret;
	}

	return 0;
}

/* Check if the data in the hashfile is in synced with the disk.
 * Returns false only if they match.
 * Returns true if not, or if there is not data found, or on error.
 */
int dbfile_describe_file(struct dbhandle *db, uint64_t ino, uint64_t subvol,
				struct file *dbfile)
{
	int ret;
	char *buf;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.select_file_changes;

	/* in-memory databases has no wal support,
	 * so we must do the lock by ourselves
	 */
	if (!options.hashfile)
		dbfile_lock();

	ret = sqlite3_bind_int64(stmt, 1, ino);
	if (ret) {
		perror_sqlite(ret, "binding values");
		goto out;
	}

	ret = sqlite3_bind_int64(stmt, 2, subvol);
	if (ret) {
		perror_sqlite(ret, "binding values");
		goto out;
	}

	ret = sqlite3_step(stmt);
	if (ret == SQLITE_DONE) {
		ret = 0;
		goto out;
	}

	if (ret != SQLITE_ROW) {
		perror_sqlite(ret, "fetching a file");
		goto out;
	}

	dbfile->mtime = sqlite3_column_int64(stmt, 0);
	dbfile->size = sqlite3_column_int64(stmt, 1);

	buf = (char *)sqlite3_column_text(stmt, 2);
	if (file_set_filename(dbfile, buf)) {
		ret = ENOMEM;
		goto out;
	}

	dbfile->id = sqlite3_column_int64(stmt, 3);
	dbfile->digest_valid = sqlite3_column_int(stmt, 4) != 0;
	dbfile->flags = sqlite3_column_int(stmt, 5);

	ret = 0;

out:
	if (!options.hashfile)
		dbfile_unlock();
	return ret;
}

int dbfile_load_same_files(struct dbhandle *db, struct results_tree *res,
			   unsigned int seq_lo, unsigned int seq_hi,
			   unsigned int phase_lo)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_duplicate_files;
	uint64_t size;
	int64_t fileid;
	unsigned char *digest;
	struct filerec *file;
	const unsigned char *filename;

	ret = sqlite3_bind_int64(stmt, 1, seq_lo);
	if (!ret)
		ret = sqlite3_bind_int64(stmt, 2, seq_hi);
	if (!ret)
		ret = sqlite3_bind_int64(stmt, 3, phase_lo);
	if (ret) {
		perror_sqlite(ret, "binding value");
		return ret;
	}

	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW) {
		fileid = sqlite3_column_int64(stmt, 0);
		size = sqlite3_column_int64(stmt, 1);
		digest = (unsigned char *)sqlite3_column_blob(stmt, 2);
		filename = sqlite3_column_text(stmt, 3);

		file = filerec_find(fileid);
		if (!file) {
			file = filerec_new((const char *)filename, fileid, size);
			if (!file)
				return ENOMEM;
		}

		/*
		 * The order of these calls *is* the target election (#197).
		 * GET_DUPLICATE_FILES ranks each group and sorts `is_target
		 * desc` first, insert_extent_list_free() appends, and
		 * dedupe_extent_list() takes list_first_entry() - so the target
		 * arrives first and stays first. Nothing reads the is_target
		 * column; loading in the query's order is what carries it. Do
		 * not add an ORDER BY of your own here, and do not sort
		 * de_extents afterwards.
		 */
		ret = insert_one_result(res, digest, file, 0, size, 0);
		if (ret)
			return ENOMEM;
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "looking up hash");
		return ret;
	}

	return 0;
}

int dbfile_rename_file(struct dbhandle *db, int64_t fileid, char *path)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.rename_file;

	ret = sqlite3_bind_text(stmt, 1, path, -1, SQLITE_STATIC);
	if (ret) {
		perror_sqlite(ret, "binding values");
		return ret;
	}

	ret = sqlite3_bind_int64(stmt, 2, csum_path(path));
	if (ret) {
		perror_sqlite(ret, "binding values");
		return ret;
	}

	ret = sqlite3_bind_int64(stmt, 3, fileid);
	if (ret) {
		perror_sqlite(ret, "binding values");
		return ret;
	}

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "renaming a file");
		return ret;
	}

	return 0;
}

void dbfile_set_gdb(struct dbhandle *db)
{
	gdb = db;
}

unsigned int get_max_dedupe_seq(struct dbhandle *db)
{
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.get_max_dedupe_seq;

	int ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		eprintf("error %d, get max dedupe seq: %s\n",
			ret, sqlite3_errstr(ret));
		return 0;
	}

	return sqlite3_column_int64(stmt, 0);
}

/*
 * The two queries of dbfile_count_dupe_work(): how many duplicate groups this
 * dedupe phase touches, and how many bytes it will byte-compare.
 *
 * Same shape as the pass loaders (#265): group only this run's new rows
 * (dedupe_seq > ?1) through the sorter, and ask once per group whether it has
 * an older member, through the digest index (#270). Before, a group was
 * admitted by an IN (...) set of the new rows, which SQLite fills in random
 * key order and so rewrites about one temp page per row (#260) - gigabytes
 * when much of the hashfile is new - and the extent query ran FILEDUP_MEMBER
 * once per extent row instead of once per file.
 *
 * Each group yields its work as w, or NULL when it is no group: count(w) and
 * sum(w) then skip it, with no WHERE for SQLite to push back into the grouping
 * and evaluate the probe a second time. The work mirrors the loaders: with an
 * older member, every new one is deduped against it (new copies); without,
 * one new member becomes the target (new copies - 1), and a single new member
 * with no older one is no group at all.
 *
 * Two forms of each, chosen by the caller:
 *
 *   *_SINCE (seq_lo > 0) reads only the new rows, through idx_files_dedupeseq.
 *   The files query groups by `+f.digest` for that: with the bare column,
 *   SQLite reads the whole (digest, size) index in group order to save a sort,
 *   which on 2M files took 3 s for one new generation instead of 0.
 *
 *   *_ALL (seq_lo == 0, a first scan or a run without --hashfile) has no
 *   window, since every generation is at least 1, and no older member to ask
 *   for. The files query then reads the (digest, size) index in order. `?1 > 0`
 *   stands in for the probe: it is false here, and it keeps ?1 in the
 *   statement for the caller to bind.
 *
 * The extent query takes the window's files first (cross join) and reads
 * their extents by fileid, so FILEDUP_MEMBER runs once per file.
 */
#define FILES_OLD_MEMBERS						\
"(select count(*) from files o "					\
"	where o.digest = f.digest and o.size = f.size "			\
"	and o.dedupe_seq <= ?1 and not (o.flags & 1))"

/*
 * Whether the group's elected target (GET_DUPLICATE_FILES's ranking) is new
 * this run. If so, its window also moves the o older copies onto it (#272),
 * so the group is c - 1 + o copies instead of c.
 */
#define FILES_TARGET_IS_NEW						\
"(select t.dedupe_seq > ?1 from files t "				\
"	where t.digest = g.digest and t.size = g.size "			\
"	and not (t.flags & 1) "						\
"	order by (t.flags & 2) desc, t.nr_extents, t.id limit 1)"

#define EXTENTS_OLD_MEMBER						\
"exists (select 1 " EXTENTS_OLDER_COPY("e") ")"

#define COUNT_FILES_WORK(OLD, WINDOW, KEY)				\
"select count(w), coalesce(sum(w), 0) from ( "				\
"  select case when o > 0 then size * (c + "				\
"                  case when " FILES_TARGET_IS_NEW " then o - 1 else 0 end) " \
"              when c > 1 then size * (c - 1) end as w "		\
"  from ( "								\
"    select f.digest as digest, f.size as size, count(*) as c, "	\
"           " OLD " as o "						\
"    from files f "							\
"    where f.digest is not null and not (f.flags & 1) " WINDOW		\
"    group by " KEY ", f.size) g)"

#define COUNT_EXTENTS_WORK(OLD, WINDOW)					\
"select count(w), coalesce(sum(w), 0) from ( "				\
"  select case when " OLD " then e.len * count(*) "			\
"              when count(*) > 1 then e.len * (count(*) - 1) end as w "	\
"  from files f cross join extents e on e.fileid = f.id "		\
"  where not " FILEDUP_MEMBER("f") WINDOW				\
"  group by e.digest, e.len)"

#define COUNT_FILES_WORK_SINCE						\
	COUNT_FILES_WORK(FILES_OLD_MEMBERS, "and f.dedupe_seq > ?1 ", "+f.digest")
#define COUNT_FILES_WORK_ALL						\
	COUNT_FILES_WORK("(?1 > 0)", "", "f.digest")
#define COUNT_EXTENTS_WORK_SINCE					\
	COUNT_EXTENTS_WORK(EXTENTS_OLD_MEMBER, "and f.dedupe_seq > ?1 ")
#define COUNT_EXTENTS_WORK_ALL						\
	COUNT_EXTENTS_WORK("?1 > 0", "")

/* Run `sql` with seq_lo bound to ?1 and read the first two columns. */
static void dbfile_query_2u64_arg(sqlite3 *db, const char *sql, uint64_t arg,
				  uint64_t *a, uint64_t *b)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;

	int ret;

	*a = *b = 0;
	ret = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
	if (ret == SQLITE_OK)
		ret = sqlite3_bind_int64(stmt, 1, arg);
	if (ret == SQLITE_OK)
		ret = sqlite3_step(stmt);
	if (ret != SQLITE_ROW) {
		/* Only the progress total is lost, so the run goes on. */
		perror_sqlite(ret, "estimating the dedupe work");
		return;
	}
	*a = sqlite3_column_int64(stmt, 0);
	*b = sqlite3_column_int64(stmt, 1);
}

/*
 * How much the dedupe phase is about to do, for the progress bar: the number of
 * duplicate groups and the exact kernel byte-verify volume, both counting only
 * generations newer than seq_lo. Pure display - nothing here decides what gets
 * deduplicated.
 *
 * One query per pass yields both figures, rather than one per figure: they group
 * over the identical row set, so counting and summing separately scanned it
 * twice (measured 5.10 s vs 10.00 s at 100% new) and left two copies of a
 * predicate that must not drift.
 */
void dbfile_count_dupe_work(struct dbhandle *db, unsigned int seq_lo,
			    bool whole_file_only, uint64_t *groups,
			    uint64_t *bytes)
{
	uint64_t fgroups, fbytes, egroups = 0, ebytes = 0;

	/*
	 * Whole-file work: a group with an older member counts all its new
	 * members, and a group with only new members counts all but one (see
	 * COUNT_FILES_WORK). Summing per group does not depend on how the
	 * generations are split into passes: across passes the first new member
	 * becomes the older member of the later ones. A group whose elected
	 * target is new this run counts its older members too, as the loader
	 * moves them onto it (FILES_TARGET_IS_NEW, #272).
	 */
	dbfile_query_2u64_arg(db->db, seq_lo ?
		COUNT_FILES_WORK_SINCE : COUNT_FILES_WORK_ALL,
		seq_lo, &fgroups, &fbytes);

	/*
	 * Extent work, excluding extents whose file is a whole-file dup-group
	 * member: the whole-file pass deletes those extent rows
	 * (dbfile_remove_extent_hashes) before the extent loader runs in the
	 * same pass, so counting them would double-count. GET_DUPLICATE_EXTENTS
	 * excludes them statically too, so the group count gets the exclusion
	 * for free by sharing this query - it used to over-count them (400k vs
	 * 200k groups on a 2M-extent hashfile).
	 */
	if (!whole_file_only)
		dbfile_query_2u64_arg(db->db, seq_lo ?
			COUNT_EXTENTS_WORK_SINCE : COUNT_EXTENTS_WORK_ALL,
			seq_lo, &egroups, &ebytes);

	/*
	 * The whole-file and extent groups overlap heavily (a duplicate file is
	 * also a set of duplicate extents), so summing the counts overshoots.
	 * The larger of the two is a closer, under-biased estimate for the bar;
	 * the caller clamps it up if the running count exceeds it. The *bytes*
	 * do sum: the exclusion above makes the two disjoint.
	 */
	*groups = fgroups > egroups ? fgroups : egroups;
	*bytes = fbytes + ebytes;
}

/*
 * Remove entries from the files table that were listed but never csummed, i.e.
 * whose digest is still NULL. This happens when a previous run was interrupted
 * (e.g. ctrl^C) after inserting a file record but before storing its hashes.
 *
 * Files deleted from disk are handled separately by
 * dbfile_prune_missing_files() (they keep a valid digest, so they are not
 * caught here).
 */
int dbfile_prune_unscanned_files(struct dbhandle *db)
{
	int ret;
	_cleanup_(sqlite3_reset_stmt) sqlite3_stmt *stmt = db->stmts.delete_unscanned_files;

	ret = sqlite3_step(stmt);
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "executing sql");
		return ret;
	}

	return 0;
}

/*
 * Drop rows for files that no longer exist on disk (deleted since they were
 * scanned). Runs automatically after a scan. It is stat-based, not
 * "delete everything not walked this run": a row is removed only when its path
 * genuinely resolves to ENOENT, so scanning a subset of the tree (or sharing
 * one hashfile across several trees) never prunes files that still exist but
 * were simply out of scope this run. Extent/block hashes cascade away via the
 * ON DELETE CASCADE foreign key. Returns the number of files pruned, or -1 on
 * error.
 *
 * seen(id) is an optional "this row's file was confirmed on disk this run"
 * oracle (the scan's seen-set): rows it accepts are skipped without a stat(),
 * so the common nothing-deleted case does no stat()s at all. Pass NULL to
 * stat() every row.
 *
 * A large prune drops the search indexes (prune_by_rebuild()); the caller
 * builds them with dbfile_create_search_indexes(), as it does after a scan.
 */
int64_t dbfile_prune_missing_files(struct dbhandle *db, bool (*seen)(int64_t))
{
	return dbfile_prune_missing_files_report(db, seen, NULL);
}

/*
 * A prune that removes at least this share of the files table copies the
 * survivors out and back instead of deleting the gone rows one by one; see
 * prune_by_rebuild().
 */
#define PRUNE_REBUILD_PCT	50

/*
 * The tables holding a file's rows, children first: every table with a
 * foreign key to files (test_dbfile_prune_tables_are_every_child_of_files).
 */
static const struct {
	const char *table, *fileid;
} prune_tables[] = {
	{ "extents", "fileid" },
	{ "blocks", "fileid" },
	{ "scan_checkpoints", "fileid" },
	{ "files", "id" },
};

/*
 * Remove the gone files by keeping the rest: copy the surviving rows of each
 * table to a temp table, empty the table, copy them back. Deleting row by row
 * removes every gone row's key from every index, and the digest, path_hash
 * and ino keys are random, so each delete lands on its own B-tree pages. A
 * NAS that lost 2.9M of its files spent minutes at 100% CPU there; emptying a
 * table frees its pages in one sweep instead, and the survivors are a
 * minority by the time this runs. The pages freed here are what the
 * end-of-run VACUUM (dbfile_maybe_vacuum()) compacts.
 *
 * The search indexes are dropped first, so the copy-back does not insert
 * random digest keys one at a time either; the caller re-sorts them.
 *
 * Rows go back in rowid order. The rowids of extents and blocks change, but
 * the pass loaders only compare them (lowest rowid is the anchor, #265, #279),
 * so keeping their order keeps every election.
 *
 * Foreign keys are off for the copy: with them on, emptying files would
 * cascade row by row, and the children are emptied first anyway. The pragma
 * is a no-op inside a transaction, so this needs autocommit; it returns
 * nonzero without changing anything if that, or any step, fails.
 */
static int prune_by_rebuild(struct dbhandle *db, const int64_t *gone, size_t n)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *ins = NULL;
	sqlite3 *sdb = db->db;
	int ret;

	if (!sqlite3_get_autocommit(sdb))
		return -1;
	ret = dbfile_exec(sdb, "PRAGMA foreign_keys = OFF");
	if (ret)
		return ret;
	ret = dbfile_begin_trans(sdb);
	if (ret)
		goto out_fk;

	ret = dbfile_exec(sdb, DROP_SEARCH_INDEXES
			  "create temp table prune_gone(id integer primary key);");
	if (!ret) {
		ret = sqlite3_prepare_v2(sdb, "insert into temp.prune_gone values (?1);",
					 -1, &ins, NULL);
		for (size_t i = 0; !ret && i < n; i++) {
			sqlite3_bind_int64(ins, 1, gone[i]);
			ret = sqlite3_step(ins);
			if (ret == SQLITE_DONE)
				ret = sqlite3_reset(ins);
		}
		if (ret)
			perror_sqlite(ret, "pruning deleted files");
	}

	for (size_t t = 0; !ret && t < ARRAY_SIZE(prune_tables); t++) {
		g_autofree char *sql = g_strdup_printf(
			"create temp table prune_keep as select * from main.%1$s "
			"where %2$s not in (select id from temp.prune_gone) "
			"order by rowid;"
			"delete from main.%1$s;"
			"insert into main.%1$s select * from temp.prune_keep "
			"order by rowid;"
			"drop table temp.prune_keep;",
			prune_tables[t].table, prune_tables[t].fileid);

		ret = dbfile_exec(sdb, sql);
	}

	if (!ret)
		ret = dbfile_exec(sdb, "drop table temp.prune_gone;");
	if (!ret)
		ret = dbfile_commit_trans(sdb);
	if (ret)
		dbfile_abort_trans(sdb);
out_fk:
	/* Back on whatever happened: every other writer relies on the cascade. */
	dbfile_exec(sdb, "PRAGMA foreign_keys = ON");
	return ret;
}

/* Delete the gone files one by one, the cascade taking their hashes along. */
static int prune_by_delete(struct dbhandle *db, const int64_t *gone, size_t n)
{
	sqlite3_stmt *del = db->stmts.delete_file_by_id;
	int ret = SQLITE_DONE;

	if (dbfile_begin_trans(db->db))
		return -1;
	for (size_t i = 0; i < n && ret == SQLITE_DONE; i++) {
		sqlite3_reset(del);
		sqlite3_bind_int64(del, 1, gone[i]);
		ret = sqlite3_step(del);
	}
	sqlite3_reset(del);
	if (ret != SQLITE_DONE)
		perror_sqlite(ret, "deleting missing file");
	/* Keep what went, even after an error, and never leave the transaction
	 * open (#288). */
	if (dbfile_commit_trans(db->db)) {
		dbfile_abort_trans(db->db);
		return -1;
	}
	return ret == SQLITE_DONE ? 0 : -1;
}

static bool path_is_gone(const char *path)
{
	struct stat st;

	/* Only ENOENT/ENOTDIR mean "gone"; keep rows on EACCES, EIO, etc. */
	return longpath_stat(path, &st) != 0 &&
	       (errno == ENOENT || errno == ENOTDIR);
}

/* Whether path lies below dir (len bytes, no trailing slash). */
static bool path_is_below(const char *path, const char *dir, size_t len)
{
	return dir && strncmp(path, dir, len) == 0 && path[len] == '/';
}

/*
 * The highest directory above path that is gone, or NULL if its parent is
 * still there. Climbing costs a stat() per level, once per deleted tree.
 */
static char *gone_ancestor(const char *path)
{
	const char *slash = strrchr(path, '/');
	char *dir, *up;

	if (!slash || slash == path)
		return NULL;
	dir = strndup(path, (size_t)(slash - path));
	if (!dir || !path_is_gone(dir)) {
		free(dir);
		return NULL;
	}
	while ((up = strrchr(dir, '/')) && up != dir) {
		*up = '\0';
		if (!path_is_gone(dir)) {
			*up = '/';
			break;
		}
	}
	return dir;
}

int64_t dbfile_prune_missing_files_report(struct dbhandle *db,
					  bool (*seen)(int64_t),
					  struct prune_report *report)
{
	_cleanup_(freep) char *gone_dir = NULL;
	size_t gone_dir_len = 0;
	sqlite3_stmt *sel = NULL;
	int64_t *gone = NULL;
	size_t n = 0, cap = 0, rows = 0;
	int64_t removed = -1;
	int ret;

	ret = sqlite3_prepare_v2(db->db, "select id, filename from files;",
				 -1, &sel, NULL);
	if (ret) {
		perror_sqlite(ret, "preparing prune-missing query");
		return -1;
	}

	/* Collect the ids first, then delete: don't mutate the table mid-scan. */
	while ((ret = sqlite3_step(sel)) == SQLITE_ROW) {
		int64_t id = sqlite3_column_int64(sel, 0);
		const char *fn;
		bool below;

		rows++;
		/* The walk already confirmed this file on disk - skip the stat. */
		if (seen && seen(id))
			continue;

		fn = (const char *)sqlite3_column_text(sel, 1);
		if (!fn)
			continue;

		/*
		 * Rows come roughly in walk order, so a deleted tree's files are
		 * mostly adjacent. Once its top directory is known to be gone,
		 * the rest of the tree is too: no stat() for each file.
		 */
		below = path_is_below(fn, gone_dir, gone_dir_len);
		if (!below) {
			char *top;

			if (!path_is_gone(fn))
				continue;
			top = gone_ancestor(fn);
			if (top) {
				free(gone_dir);
				gone_dir = top;
				gone_dir_len = strlen(top);
				below = true;
			}
		}

		if (report && below) {
			report->in_gone_dirs++;
			if (!report->gone_dir)
				report->gone_dir = strdup(gone_dir);
		}

		if (n == cap) {
			size_t ncap = cap ? cap * 2 : 512;
			int64_t *tmp = realloc(gone, ncap * sizeof(*gone));
			if (!tmp) {
				eprintf("Out of memory pruning missing files.\n");
				goto out;
			}
			gone = tmp;
			cap = ncap;
		}
		gone[n++] = id;
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "scanning files to prune");
		goto out;
	}
	sqlite3_finalize(sel);
	sel = NULL;

	/* A failed rebuild has changed nothing; delete row by row instead. */
	if (n == 0 ||
	    (n * 100 >= rows * PRUNE_REBUILD_PCT &&
	     prune_by_rebuild(db, gone, n) == 0) ||
	    prune_by_delete(db, gone, n) == 0)
		removed = (int64_t)n;
out:
	if (sel)
		sqlite3_finalize(sel);
	free(gone);
	return removed;
}
