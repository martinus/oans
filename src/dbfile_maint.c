/*
 * Keeping the hashfile in shape: the search indexes, the prunes of rows whose
 * files are gone (stat-based; a large one copies the survivors out and back),
 * and VACUUM.
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <sqlite3.h>
#include <glib.h>

#include "util.h"
#include "debug.h"
#include "longpath.h"
#include "dbfile.h"
#include "dbfile_int.h"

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
