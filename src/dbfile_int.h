#ifndef	__DBFILE_INT_H__
#define	__DBFILE_INT_H__

/*
 * The hashfile layer's private half: the SQLite handle behind the opaque
 * `struct dbhandle`, and the helpers that take a raw `sqlite3 *`. Only
 * src/dbfile*.c include it, so nothing outside the hashfile layer reaches
 * SQLite.
 *
 * One exception, for now: src/file_scan.c's scan writer still drives its
 * connection directly (savepoints, autocommit checks, the WAL checkpoint), so it
 * includes this header too. Moving the scan writer into the hashfile layer
 * removes that include.
 */

#include <stdint.h>
#include <sqlite3.h>

struct dbfile_config;

struct stmts {
	sqlite3_stmt *insert_block;
	sqlite3_stmt *insert_extent;
	sqlite3_stmt *update_scanned_file;
	sqlite3_stmt *update_extent_poff;
	sqlite3_stmt *write_file;
	sqlite3_stmt *remove_block_hashes;
	sqlite3_stmt *remove_extent_hashes;
	sqlite3_stmt *load_filerec;
	sqlite3_stmt *get_duplicate_blocks;
	sqlite3_stmt *get_duplicate_extents;
	sqlite3_stmt *get_duplicate_files;
	sqlite3_stmt *get_nondupe_extents;
	sqlite3_stmt *delete_file;
	sqlite3_stmt *delete_file_by_id;
	sqlite3_stmt *select_file_changes;
	sqlite3_stmt *count_b_hashes;
	sqlite3_stmt *count_e_hashes;
	sqlite3_stmt *count_files;
	sqlite3_stmt *get_max_dedupe_seq;
	sqlite3_stmt *delete_unscanned_files;
	sqlite3_stmt *rename_file;
	sqlite3_stmt *write_checkpoint;
	sqlite3_stmt *select_checkpoint;
	sqlite3_stmt *delete_checkpoint;
	sqlite3_stmt *update_dedupe_seq;
	sqlite3_stmt *add_file_flags;
	sqlite3_stmt *select_layout;
	sqlite3_stmt *copy_extent_hashes;
	sqlite3_stmt *copy_block_hashes;
	sqlite3_stmt *copy_scanned_file;
};

struct dbhandle {
	sqlite3 *db;
	struct stmts stmts;
};

int __dbfile_sync_config(sqlite3 *db, struct dbfile_config *cfg);

/* Run a query returning one integer and return its value; 0 on error/no row. */
uint64_t dbfile_query_u64(sqlite3 *db, const char *sql);

int dbfile_begin_trans(sqlite3 *db);
int dbfile_exec(sqlite3 *db, const char *sql);
int dbfile_commit_trans(sqlite3 *db);
void dbfile_checkpoint(sqlite3 *db);
int dbfile_abort_trans(sqlite3 *db);

static inline void sqlite3_stmt_cleanup(void *p)
{
	sqlite3_finalize(*(sqlite3_stmt**) p);
}

static inline void sqlite3_reset_stmt(sqlite3_stmt **stmt)
{
	sqlite3_reset(*stmt);
}

#endif	/* __DBFILE_INT_H__ */
