/*
 * The config table and the run history: the hashfile's own settings (version,
 * block size, hash type), the scan config a bare --hashfile replays, and
 * run_history.
 */

#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>
#include <sqlite3.h>

#include "csum.h"
#include "debug.h"
#include "dbfile.h"
#include "dbfile_int.h"

void dbfile_config_defaults(struct dbfile_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->blocksize = blocksize;
	memcpy(cfg->hash_type, HASH_TYPE, 8);

	cfg->major = DB_FILE_MAJOR;
	cfg->minor = DB_FILE_MINOR;
}

static int sync_config_text(sqlite3_stmt *stmt, const char *key,
			    const char *val, int len)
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

static int sync_config_blob(sqlite3_stmt *stmt, const char *key,
			    const unsigned char *val, int len)
{
	int ret = sqlite3_bind_text(stmt, 1, key, -1, SQLITE_STATIC);

	if (!ret)
		ret = sqlite3_bind_blob(stmt, 2, val, len, SQLITE_TRANSIENT);
	if (!ret) {
		ret = sqlite3_step(stmt);
		if (ret == SQLITE_DONE)
			ret = sqlite3_reset(stmt);
	}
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

/*
 * How a 5.1 file that was a 5.0 one says that its path hashes are csum_path()
 * (enum path_hash_type). A file with the clustered ones has no such key.
 */
#define PATH_HASH_KEY		"path_hash_type"
#define PATH_HASH_KEY_PLAIN	"plain"

/*
 * The three keys of an unfinished whole-file pass, or none of them. No version
 * that does not know them works on a 5.1 file.
 */
#define UNFINISHED_SEQ		"file_pass_sequence"
#define UNFINISHED_DIGEST	"file_pass_digest"
#define UNFINISHED_SIZE		"file_pass_size"

static int sync_unfinished(sqlite3 *db, sqlite3_stmt *stmt,
			   const struct dbfile_unfinished *u)
{
	int ret;

	if (!u->hi)
		return sqlite3_exec(db, "delete from config where keyname in ('"
				    UNFINISHED_SEQ "', '" UNFINISHED_DIGEST
				    "', '" UNFINISHED_SIZE "');", NULL, NULL,
				    NULL);
	ret = sync_config_int(stmt, UNFINISHED_SEQ, u->hi);
	if (!ret)
		ret = sync_config_int(stmt, UNFINISHED_SIZE,
				      (int64_t)u->last.size);
	if (!ret)
		ret = sync_config_blob(stmt, UNFINISHED_DIGEST, u->last.digest,
				       sizeof(u->last.digest));
	return ret;
}

static int prepare_config_store(sqlite3 *db, sqlite3_stmt **stmt)
{
	int ret = sqlite3_prepare_v2(db, "insert or replace into config "
				     "VALUES (?1, ?2)", -1, stmt, NULL);

	if (ret)
		perror_sqlite(ret, "preparing statement");
	return ret;
}

/* A rebuild dropped the table, and with it the path hash's key of the old file. */
int dbfile_store_format(sqlite3 *db, struct dbfile_config *cfg)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret = prepare_config_store(db, &stmt);

	if (ret)
		return ret;
	ret = sync_config_text(stmt, "hash_type", cfg->hash_type, 8);
	if (!ret && cfg->minor > 0 && cfg->path_hash == PATH_HASH_PLAIN)
		ret = sync_config_text(stmt, PATH_HASH_KEY, PATH_HASH_KEY_PLAIN,
				       -1);
	if (!ret)
		ret = sync_config_int(stmt, "version_minor", cfg->minor);
	if (!ret)
		ret = sync_config_int(stmt, "version_major", cfg->major);
	if (ret)
		perror_sqlite(ret, "binding");
	return ret;
}

int __dbfile_sync_config(sqlite3 *db, struct dbfile_config *cfg)
{
	int ret = 0;
	char uuid[37]; /* 36-bytes uuid + \0 */
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;

	ret = prepare_config_store(db, &stmt);
	if (ret)
		return ret;

	ret = sync_config_int(stmt, "block_size", cfg->blocksize);
	if (ret)
		goto out;

	ret = sync_config_int(stmt, "dedupe_sequence", cfg->dedupe_seq);
	if (ret)
		goto out;

	ret = sync_config_int(stmt, "extent_sequence", cfg->extent_seq);
	if (ret)
		goto out;

	ret = sync_config_int(stmt, "block_sequence", cfg->block_seq);
	if (ret)
		goto out;

	ret = sync_unfinished(db, stmt, &cfg->unfinished);
	if (ret)
		goto out;

	uuid_unparse(cfg->fs_uuid, uuid);
	ret = sync_config_text(stmt, "fs_uuid", uuid, 36);
out:
	if (ret)
		perror_sqlite(ret, "binding");
	return ret;
}

/*
 * The keys belong together: with a watermark that moved and an unfinished pass
 * that was not taken back, or a place with half its key, a killed run would
 * leave one that never was. A savepoint, as the dedupe's sink may have a
 * transaction open on this handle.
 */
int dbfile_sync_config(struct dbhandle *db, struct dbfile_config *cfg)
{
	int ret = dbfile_exec(db->db, "savepoint sync_config");

	if (ret)
		return ret;
	ret = __dbfile_sync_config(db->db, cfg);
	if (!ret)
		ret = dbfile_exec(db->db, "release sync_config");
	/* Not if SQLite rolled everything back by itself: then there is none. */
	if (ret && !sqlite3_get_autocommit(db->db))
		dbfile_exec(db->db, "rollback to sync_config; "
				    "release sync_config");
	return ret;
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
		if (ret)
			return ret;
		ret = sqlite3_step(stmt);
		if (ret != SQLITE_DONE)
			return ret;
	}
	return 0;
}

/* Store `sc` in the caller's transaction. */
int write_scan_config(sqlite3 *db, const struct scan_config *sc)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret;

	ret = sqlite3_prepare_v2(db,
		"insert or replace into config values (?1, ?2)", -1, &stmt, NULL);
	if (ret)
		return ret;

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
		return ret;

	ret = replace_string_rows(db,
		"insert into scan_roots(path) values (?1)",
		"delete from scan_roots", sc->roots, sc->nroots);
	if (ret)
		return ret;

	return replace_string_rows(db,
		"insert into scan_excludes(pattern) values (?1)",
		"delete from scan_excludes", sc->excludes, sc->nexcludes);
}

int dbfile_store_scan_config(struct dbhandle *dbh, const struct scan_config *sc)
{
	sqlite3 *db = dbh->db;
	int ret;

	ret = sqlite3_exec(db, "begin transaction", NULL, NULL, NULL);
	if (ret)
		return ret;

	ret = write_scan_config(db, sc);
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
int load_string_rows(sqlite3 *db, const char *sql,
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
	return read_scan_config(dbh->db, sc);
}

int read_scan_config(sqlite3 *db, struct scan_config *sc)
{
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

	ret = sqlite3_step(stmt);
	if (ret == SQLITE_DONE)
		ret = 0;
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
	ret = sqlite3_step(stmt);
	if (ret == SQLITE_ROW) {
		s->runs = sqlite3_column_int64(stmt, 0);
		s->total_reclaimed = sqlite3_column_int64(stmt, 1);
		s->total_files = sqlite3_column_int64(stmt, 2);
		s->first_ts = sqlite3_column_int64(stmt, 3);
		s->last_ts = sqlite3_column_int64(stmt, 4);
		s->total_skip_errors = sqlite3_column_int64(stmt, 5);
	} else if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "reading run summary");
		return ret;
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
	ret = sqlite3_step(stmt);
	if (ret == SQLITE_ROW) {
		s->last_skip_permission = sqlite3_column_int64(stmt, 0);
		s->last_skip_unreadable = sqlite3_column_int64(stmt, 1);
		s->last_skip_path_too_long = sqlite3_column_int64(stmt, 2);
		s->last_skip_unsupported_fs = sqlite3_column_int64(stmt, 3);
		s->last_readonly_subvols = sqlite3_column_int64(stmt, 4);
	} else if (ret != SQLITE_DONE) {	/* done: no run yet */
		perror_sqlite(ret, "reading last run skips");
		return ret;
	}
	return 0;
}

static int get_config_int64(sqlite3_stmt *stmt, const char *name, int64_t *val)
{
	int ret;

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

/*
 * A value from min to max. One outside - a damaged hashfile - reads as max,
 * which none of the numbers read this way may be, instead of as whatever its
 * low 32 bits say.
 */
static int get_config_ranged(sqlite3_stmt *stmt, const char *name,
			     int64_t min, int64_t max, int64_t *val)
{
	int ret = get_config_int64(stmt, name, val);

	if (*val < min || *val > max)
		*val = max;
	return ret;
}

/* Both keep the caller's value when there is no row. */
static int get_config_int(sqlite3_stmt *stmt, const char *name, int *val)
{
	int64_t v = *val;
	int ret = get_config_ranged(stmt, name, INT_MIN, INT_MAX, &v);

	*val = v;
	return ret;
}

static int get_config_uint(sqlite3_stmt *stmt, const char *name,
			   unsigned int *val)
{
	int64_t v = *val;
	int ret = get_config_ranged(stmt, name, 0, UINT_MAX, &v);

	*val = v;
	return ret;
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

/* The row of one config key: SQLITE_ROW, SQLITE_DONE for none, or an error. */
static int find_config(sqlite3_stmt *stmt, const char *name)
{
	int ret;

	sqlite3_reset(stmt);
	ret = sqlite3_bind_text(stmt, 1, name, -1, SQLITE_STATIC);
	return ret ? ret : sqlite3_step(stmt);
}

/* A key's number, -1 when it has none, or one below 0. */
static int find_config_number(sqlite3_stmt *stmt, const char *name, int64_t *val)
{
	int ret = find_config(stmt, name);

	*val = -1;
	if (ret == SQLITE_ROW &&
	    sqlite3_column_type(stmt, 0) == SQLITE_INTEGER)
		*val = sqlite3_column_int64(stmt, 0);
	return ret == SQLITE_ROW || ret == SQLITE_DONE ? 0 : ret;
}

/* Into cfg->path_hash, by the version in cfg and what the file says of it. */
static int get_path_hash(sqlite3_stmt *stmt, struct dbfile_config *cfg)
{
	const char *val;
	int ret;

	cfg->path_hash = PATH_HASH_PLAIN;
	if (cfg->minor < 1)
		return 0;
	ret = find_config(stmt, PATH_HASH_KEY);
	if (ret == SQLITE_DONE) {
		cfg->path_hash = PATH_HASH_CLUSTERED;
	} else if (ret == SQLITE_ROW) {
		val = (const char *)sqlite3_column_text(stmt, 0);
		if (!val || strcmp(val, PATH_HASH_KEY_PLAIN))
			cfg->path_hash = PATH_HASH_UNKNOWN;
	}
	sqlite3_reset(stmt);
	return ret == SQLITE_ROW || ret == SQLITE_DONE ? 0 : ret;
}

/*
 * Into cfg->unfinished, which is none before. Anything but a whole and possible
 * one stays none: then the pass is done over from cfg->dedupe_seq, which costs
 * time and nothing else.
 */
static int get_unfinished(sqlite3_stmt *stmt, struct dbfile_config *cfg)
{
	struct dbfile_unfinished *u = &cfg->unfinished;
	int64_t hi, size;
	int ret;

	ret = find_config_number(stmt, UNFINISHED_SEQ, &hi);
	if (ret || hi <= (int64_t)cfg->dedupe_seq || hi > DEDUPE_SEQ_MAX)
		goto out;
	ret = find_config_number(stmt, UNFINISHED_SIZE, &size);
	if (ret || size < 0)
		goto out;
	ret = find_config(stmt, UNFINISHED_DIGEST);
	if (ret == SQLITE_ROW && sqlite3_column_bytes(stmt, 0) == DIGEST_LEN) {
		u->hi = hi;
		u->last.size = size;
		memcpy(u->last.digest, sqlite3_column_blob(stmt, 0), DIGEST_LEN);
	}
	ret = ret == SQLITE_ROW || ret == SQLITE_DONE ? 0 : ret;
out:
	sqlite3_reset(stmt);
	return ret;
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

	ret = get_config_uint(stmt, "block_size", &cfg->blocksize);
	if (ret)
		goto out;

	ret = get_config_text(stmt, "hash_type", cfg->hash_type, 8);
	if (ret)
		goto out;

	ret = get_config_int(stmt, "version_major", &cfg->major);
	if (ret)
		goto out;

	/* No row: a creation that died half-way, by a version that stored its
	 * config row by row. Those wrote 5.0. */
	cfg->minor = 0;
	ret = get_config_int(stmt, "version_minor", &cfg->minor);
	if (ret)
		goto out;

	ret = get_path_hash(stmt, cfg);
	if (ret)
		goto out;

	ret = get_config_uint(stmt, "dedupe_sequence", &cfg->dedupe_seq);
	if (ret)
		goto out;

	/* Absent: every version before them moved the one for all passes. */
	cfg->extent_seq = cfg->block_seq = cfg->dedupe_seq;
	ret = get_config_uint(stmt, "extent_sequence", &cfg->extent_seq);
	if (ret)
		goto out;

	ret = get_config_uint(stmt, "block_sequence", &cfg->block_seq);
	if (ret)
		goto out;
	cfg->extent_seq = MIN(cfg->extent_seq, cfg->dedupe_seq);
	cfg->block_seq = MIN(cfg->block_seq, cfg->dedupe_seq);

	ret = get_unfinished(stmt, cfg);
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

int read_config(sqlite3 *db, struct dbfile_config *cfg)
{
	dbfile_config_defaults(cfg);
	return __dbfile_get_config(db, cfg);
}

int dbfile_get_config(struct dbhandle *db, struct dbfile_config *cfg)
{
	return read_config(db->db, cfg);
}
