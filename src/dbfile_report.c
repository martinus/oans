/*
 * The report modes' queries (--stats, --history, --json, -R). Moved out of
 * oans.c so only the hashfile layer speaks SQL; report.c and hashfile_admin.c
 * print what these return. The SQL is unchanged from there: the report modes meet old hashfiles
 * (tests/integration/test_hashfile_compat.py), so a reworded query can name a
 * column one of them lacks. The row counts (dbfile_get_stats()) and the -L
 * listing (dbfile_iter_files()) came here from dbfile.c.
 */

#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "util.h"
#include "file_flags.h"
#include "dbfile.h"
#include "dbfile_int.h"
#include "dbfile_report.h"

void dbfile_get_identity(struct dbhandle *db, struct dbfile_identity *id)
{
	sqlite3 *sq = db->db;

	id->app_id = dbfile_query_u64(sq, "PRAGMA application_id");
	id->page_size = dbfile_query_u64(sq, "PRAGMA page_size");
	id->page_count = dbfile_query_u64(sq, "PRAGMA page_count");
	id->freelist = dbfile_query_u64(sq, "PRAGMA freelist_count");
}

/*
 * An in-memory qsort beats a second SQLite "order by size" over millions of
 * rows, which is otherwise the most expensive query in the report.
 */
void dbfile_get_size_summary(struct dbhandle *db, uint64_t files,
			     struct dbfile_size_summary *out)
{
	sqlite3 *sq = db->db;
	uint64_t *sizes = files ? malloc(files * sizeof(*sizes)) : NULL;
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *s = NULL;
	size_t n = 0;

	memset(out, 0, sizeof(*out));
	if (sizes && sqlite3_prepare_v2(sq,
		"select size, digest is not null from files",
		-1, &s, NULL) == SQLITE_OK) {
		while (n < files && sqlite3_step(s) == SQLITE_ROW) {
			uint64_t sz = sqlite3_column_int64(s, 0);

			sizes[n++] = sz;
			out->logical += sz;
			if (sz > out->largest)
				out->largest = sz;
			if (sqlite3_column_int(s, 1))
				out->hashed++;
		}
		qsort(sizes, n, sizeof(*sizes), cmp_u64);
		out->median = n ? sizes[n / 2] : 0;
	} else {
		/* OOM: fall back to per-figure queries (median sorts in SQL). */
		out->hashed  = dbfile_query_u64(sq, "select count(*) from files where digest is not null");
		out->logical = dbfile_query_u64(sq, "select ifnull(sum(size),0) from files");
		out->largest = dbfile_query_u64(sq, "select ifnull(max(size),0) from files");
		out->median  = dbfile_query_u64(sq, "select size from files order by size "
			"limit 1 offset (select (count(*)-1)/2 from files)");
	}
	free(sizes);
}

void dbfile_get_file_totals(struct dbhandle *db, uint64_t *logical,
			    uint64_t *hashed)
{
	*logical = dbfile_query_u64(db->db, "select ifnull(sum(size),0) from files");
	*hashed = dbfile_query_u64(db->db, "select count(*) from files where digest is not null");
}

/*
 * The example path is min() over a fixed-width length prefix; substr() strips
 * it.
 *
 * A group is what the dedupe would load (FILEDUP_MEMBER in dbfile_int.h): inlined
 * files are never deduped, so they are filtered out before grouping.
 */
_Static_assert(FILE_INLINED == 1, "the summary SQL spells FILE_INLINED as 1");
void dbfile_dup_summary(struct dbhandle *db, uint64_t *groups,
			uint64_t *dupfiles, uint64_t *reclaim,
			struct dbfile_dup_group *top, int top_cap, int *ntop)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *s = NULL;
	/* The example-path column and ordering are only needed for the top-N. */
	const char *sql = top ?
		"select size, count(*) c, (count(*)-1)*size w, "
		"substr(min(printf('%010d', length(filename)) || filename), 11) "
		"from files where digest is not null and not (flags & 1) "
		"group by digest, size having c > 1 order by w desc, size desc" :
		"select size, count(*) c, (count(*)-1)*size w from files "
		"where digest is not null and not (flags & 1) "
		"group by digest, size having c > 1";

	*groups = *dupfiles = *reclaim = 0;
	if (ntop)
		*ntop = 0;
	if (sqlite3_prepare_v2(db->db, sql, -1, &s, NULL) != SQLITE_OK)
		return;
	while (sqlite3_step(s) == SQLITE_ROW) {
		uint64_t c = sqlite3_column_int64(s, 1);
		uint64_t w = sqlite3_column_int64(s, 2);

		(*groups)++;
		*dupfiles += c;
		*reclaim += w;
		if (top && *ntop < top_cap) {
			const char *fn = (const char *)sqlite3_column_text(s, 3);

			top[*ntop].size = sqlite3_column_int64(s, 0);
			top[*ntop].count = c;
			top[*ntop].waste = w;
			top[*ntop].path = fn ? strdup(fn) : NULL;
			(*ntop)++;
		}
	}
}

/*
 * A hashfile older than the skip columns reads them as 0 through the TEMP VIEW
 * that dbfile_open_handle_ro() creates. A failed prepare lists nothing, as it
 * always has: the summary above it is already printed.
 */
void dbfile_iter_recent_runs(struct dbhandle *db, dbfile_run_row_func func,
			     void *arg)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;

	if (sqlite3_prepare_v2(db->db,
		"select ts, reclaimed, duration_ms, files_scanned, deduped, "
		"skip_permission + skip_unreadable + skip_path_too_long "
		"+ skip_unsupported_fs "
		"from run_history order by rowid desc limit 20", -1, &stmt, NULL) != SQLITE_OK)
		return;
	while (sqlite3_step(stmt) == SQLITE_ROW) {
		struct dbfile_run_row row = {
			.ts = sqlite3_column_int64(stmt, 0),
			.reclaimed = sqlite3_column_int64(stmt, 1),
			.duration_ms = sqlite3_column_int64(stmt, 2),
			.files_scanned = sqlite3_column_int64(stmt, 3),
			.deduped = sqlite3_column_int(stmt, 4) != 0,
			.skipped = sqlite3_column_int64(stmt, 5),
		};

		func(&row, arg);
	}
}

/*
 * sqlite3_changes() counts the rows the DELETE itself removed, not the hash
 * rows its foreign keys cascade to: one when the path was stored, else none.
 */
int dbfile_remove_file_checked(struct dbhandle *db, const char *filename)
{
	if (dbfile_remove_file(db, filename))
		return -1;
	return sqlite3_changes(db->db) != 0;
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
