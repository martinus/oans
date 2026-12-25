/*
 * Keeping the hashfile in shape: the search indexes, removing the rows of
 * files that are gone (a large removal copies the survivors out and back),
 * and VACUUM. Which files are gone is the scan side's question (prune.c):
 * nothing here looks at the filesystem.
 */

#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdbool.h>
#include <sqlite3.h>
#include <glib.h>

#include "util.h"
#include "debug.h"
#include "row_state.h"
#include "dbfile.h"
#include "dbfile_int.h"

/*
 * Indexes used only by the find-dupes phase, not while scanning. They are
 * created after the scan's bulk insert rather than at open, so the first scan
 * of a fresh hashfile does not pay to maintain them on every insert - random
 * digest keys are the worst case for incremental B-tree maintenance, and a
 * one-shot build sorts once instead. Once built they persist in the hashfile,
 * so later incremental scans keep them up to date cheaply and the "if not
 * exists" below is a no-op. A run that looks for no duplicates (-q without -d
 * or -v, process_duplicates()) does not build them, and a prune's rebuild
 * puts back only a set that was there (dbfile_remove_file_ids()).
 */
int dbfile_create_search_indexes(struct dbhandle *db)
{
/*
 * idx_files_groups and idx_files_first hold a whole-file group in the order of
 * its election, for FILES_ELECTED (dbfile_int.h; also on why there are two).
 * Neither may hold a column a dedupe changes in most rows, which is `flags`:
 * the second is partial, so an update skips it for a row that is in neither
 * state. They replace idx_files_digest_size, which an older oans on the same
 * hashfile makes again for itself.
 */
#define CREATE_SEARCH_INDEXES						\
"create index if not exists idx_blocks_digest on blocks(digest);"	\
"create index if not exists idx_extents_digest_len on extents(digest, len);" \
"drop index if exists idx_files_digest_size;"				\
"create index if not exists idx_files_groups on files("			\
"digest, size, nr_extents, id, dedupe_seq);"				\
"create index if not exists idx_files_first on files("			\
"digest, size, " FILES_TARGET_ORDER("") ") where flags & 1026;"
/* Their names once more, for a bulk change that would rather re-sort. */
#define DROP_SEARCH_INDEXES						\
"drop index if exists idx_blocks_digest;"				\
"drop index if exists idx_extents_digest_len;"				\
"drop index if exists idx_files_digest_size;"				\
"drop index if exists idx_files_groups;"				\
"drop index if exists idx_files_first;"
	return dbfile_exec(db->db, CREATE_SEARCH_INDEXES);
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
	int64_t before = (int64_t)dbfile_query_u64(db->db,
						   "select count(*) from blocks");

	/*
	 * In one transaction, so that no row claims block hashes that are gone:
	 * the next partial run would take it for up to date and find nothing.
	 * Also with no block hash stored: a binary that did not know the flag
	 * may have dropped them.
	 */
	struct row_change c = row_change(ROW_BLOCKS_DROPPED);
	char change_flags[128];

	snprintf(change_flags, sizeof(change_flags),
		 "update files set flags = (flags | %u) & ~%u "
		 "where flags & %u <> %u or flags & %u",
		 c.set, c.clear, c.set, c.set, c.clear);
	if (dbfile_begin_trans(db->db))
		return -1;
	if (dbfile_exec(db->db, "delete from blocks") ||
	    dbfile_exec(db->db, change_flags) ||
	    dbfile_commit_trans(db->db)) {
		dbfile_abort_trans(db->db);
		return -1;
	}

	return before;
}

int dbfile_vacuum(struct dbhandle *db)
{
	return dbfile_exec(db->db, "VACUUM");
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
 * Files deleted from disk are handled separately by the prune after a scan
 * (prune.c; they keep a valid digest, so they are not caught here).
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
 * The files table for the prune (prune.c), which decides from each path
 * whether the file is gone. Reads with its own statement, finished before
 * returning, so the caller can delete what it collected afterwards.
 */
int dbfile_each_file_path(struct dbhandle *db,
			  bool (*skip)(int64_t id, void *ctx), void *skip_ctx,
			  dbfile_path_row_fn fn, void *priv)
{
	_cleanup_(sqlite3_stmt_cleanup) sqlite3_stmt *sel = NULL;
	struct dbfile_path_row row;
	int ret;

	ret = sqlite3_prepare_v2(db->db,
				 "select id, filename, ino, subvol from files;",
				 -1, &sel, NULL);
	if (ret) {
		perror_sqlite(ret, "preparing prune-missing query");
		return ret;
	}

	while ((ret = sqlite3_step(sel)) == SQLITE_ROW) {
		row.fileid = sqlite3_column_int64(sel, 0);
		if (skip && skip(row.fileid, skip_ctx))
			continue;
		row.filename = (const char *)sqlite3_column_text(sel, 1);
		row.ino = sqlite3_column_int64(sel, 2);
		row.subvol = sqlite3_column_int64(sel, 3);

		ret = fn(&row, priv);
		if (ret)
			return ret;
	}
	if (ret != SQLITE_DONE) {
		perror_sqlite(ret, "scanning files to prune");
		return ret;
	}
	return 0;
}

/*
 * A removal of at least this share of the files table copies the survivors
 * out and back instead of deleting the gone rows one by one; see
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
 * random digest keys one at a time either; dbfile_remove_file_ids() re-sorts
 * them once this has committed.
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

/*
 * Whether the hashfile has the search indexes. They are built as one set, so
 * any of them counts: a set a failed build left short is completed by the next
 * dbfile_create_search_indexes().
 */
static bool has_search_indexes(struct dbhandle *db)
{
	return dbfile_query_u64(db->db,
		"select count(*) from sqlite_master where type = 'index' and "
		"name in ('idx_blocks_digest', 'idx_extents_digest_len', "
		FILES_GROUP_INDEXES ")") > 0;
}

int64_t dbfile_remove_file_ids(struct dbhandle *db, const int64_t *ids,
			       size_t n)
{
	uint64_t rows;
	bool indexed;

	if (n == 0)
		return 0;

	/*
	 * A failed rebuild has changed nothing; delete row by row instead. So
	 * does a failed count, which reads 0: that would otherwise copy the
	 * whole table out and back to drop one row.
	 */
	rows = dbfile_query_u64(db->db, "select count(*) from files");
	indexed = has_search_indexes(db);
	if (rows > 0 && n * 100 >= rows * PRUNE_REBUILD_PCT &&
	    prune_by_rebuild(db, ids, n) == 0) {
		/*
		 * Put back the search indexes the rebuild dropped, in one sort
		 * each. A failure is reported there and leaves the rows gone:
		 * the indexes are rebuilt by the next caller that wants them.
		 * A hashfile that had none gets none: the runs that look for no
		 * duplicates (process_duplicates()) leave them unbuilt.
		 */
		if (indexed)
			(void)dbfile_create_search_indexes(db);
		return (int64_t)n;
	}
	if (prune_by_delete(db, ids, n) == 0)
		return (int64_t)n;
	return -1;
}
