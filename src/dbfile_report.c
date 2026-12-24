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

/* One figure of a report, by a query that returns one integer. */
static int query_figure(struct dbhandle *db, const char *sql, uint64_t *out)
{
	int64_t v;
	int ret = query_i64(db->db, sql, &v);

	*out = v;
	if (ret)
		perror_sqlite(ret, sql);
	return ret;
}

int dbfile_get_identity(struct dbhandle *db, struct dbfile_identity *id)
{
	int ret = query_figure(db, "PRAGMA application_id", &id->app_id);

	if (!ret)
		ret = query_figure(db, "PRAGMA page_size", &id->page_size);
	if (!ret)
		ret = query_figure(db, "PRAGMA page_count", &id->page_count);
	if (!ret)
		ret = query_figure(db, "PRAGMA freelist_count", &id->freelist);
	return ret;
}

/* The size summary out of memory: a query per figure, the median sorted in
 * SQL. */
static int size_summary_by_query(struct dbhandle *db,
				 struct dbfile_size_summary *out)
{
	int ret = dbfile_get_file_totals(db, &out->logical, &out->hashed);

	if (!ret)
		ret = query_figure(db, "select ifnull(max(size),0) from files",
				   &out->largest);
	if (!ret)
		ret = query_figure(db, "select size from files order by size "
			"limit 1 offset (select (count(*)-1)/2 from files)",
			&out->median);
	return ret;
}

/*
 * An in-memory qsort beats a second SQLite "order by size" over millions of
 * rows, which is otherwise the most expensive query in the report.
 */
int dbfile_get_size_summary(struct dbhandle *db, uint64_t files,
			    struct dbfile_size_summary *out)
{
	uint64_t *sizes = files ? malloc(files * sizeof(*sizes)) : NULL;
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *s = NULL;
	size_t n = 0;
	int ret;

	memset(out, 0, sizeof(*out));
	if (!sizes)
		return size_summary_by_query(db, out);

	ret = sqlite3_prepare_v2(db->db,
		"select size, digest is not null from files", -1, &s, NULL);
	if (ret)
		goto out;
	while (n < files && (ret = sqlite3_step(s)) == SQLITE_ROW) {
		uint64_t sz = sqlite3_column_int64(s, 0);

		sizes[n++] = sz;
		out->logical += sz;
		if (sz > out->largest)
			out->largest = sz;
		if (sqlite3_column_int(s, 1))
			out->hashed++;
	}
	if (ret == SQLITE_ROW || ret == SQLITE_DONE)
		ret = 0;
	qsort(sizes, n, sizeof(*sizes), cmp_u64);
	out->median = n ? sizes[n / 2] : 0;
out:
	if (ret)
		perror_sqlite(ret, "reading the file sizes");
	free(sizes);
	return ret;
}

int dbfile_get_file_totals(struct dbhandle *db, uint64_t *logical,
			   uint64_t *hashed)
{
	int ret = query_figure(db, "select ifnull(sum(size),0) from files",
			       logical);

	if (!ret)
		ret = query_figure(db, "select count(*) from files "
				   "where digest is not null", hashed);
	return ret;
}

/*
 * The example path is min() over a fixed-width length prefix; substr() strips
 * it.
 *
 * A group is what the dedupe would load (FILEDUP_MEMBER in dbfile_int.h): inlined
 * files are never deduped, so they are filtered out before grouping.
 */
_Static_assert(FILE_INLINED == 1, "the summary SQL spells FILE_INLINED as 1");
int dbfile_dup_summary(struct dbhandle *db, uint64_t *groups,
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
	int ret;

	*groups = *dupfiles = *reclaim = 0;
	if (ntop)
		*ntop = 0;
	ret = sqlite3_prepare_v2(db->db, sql, -1, &s, NULL);
	if (ret)
		goto err;
	while ((ret = sqlite3_step(s)) == SQLITE_ROW) {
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
	if (ret == SQLITE_DONE)
		return 0;
err:
	perror_sqlite(ret, "summing up the duplicates");
	while (top && *ntop)
		free(top[--*ntop].path);
	return ret;
}

/*
 * A hashfile older than the skip columns reads them as 0 through the TEMP VIEW
 * that dbfile_open_handle_ro() creates.
 */
int dbfile_get_recent_runs(struct dbhandle *db, struct dbfile_run_row *rows,
			   int cap, int *n)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *stmt = NULL;
	int ret;

	*n = 0;
	ret = sqlite3_prepare_v2(db->db,
		"select ts, reclaimed, duration_ms, files_scanned, deduped, "
		"skip_permission + skip_unreadable + skip_path_too_long "
		"+ skip_unsupported_fs "
		"from run_history order by rowid desc limit ?1", -1, &stmt, NULL);
	if (!ret)
		ret = sqlite3_bind_int(stmt, 1, cap);
	if (ret)
		goto err;
	while ((ret = sqlite3_step(stmt)) == SQLITE_ROW)
		rows[(*n)++] = (struct dbfile_run_row){
			.ts = sqlite3_column_int64(stmt, 0),
			.reclaimed = sqlite3_column_int64(stmt, 1),
			.duration_ms = sqlite3_column_int64(stmt, 2),
			.files_scanned = sqlite3_column_int64(stmt, 3),
			.deduped = sqlite3_column_int(stmt, 4) != 0,
			.skipped = sqlite3_column_int64(stmt, 5),
		};
	if (ret == SQLITE_DONE)
		return 0;
err:
	perror_sqlite(ret, "reading the recent runs");
	return ret;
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
