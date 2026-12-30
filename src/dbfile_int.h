#ifndef	__DBFILE_INT_H__
#define	__DBFILE_INT_H__

/*
 * The hashfile layer's private half: the SQLite handle behind the opaque
 * `struct dbhandle`, and the helpers that take a raw `sqlite3 *`. Only
 * src/dbfile*.c include it, so nothing outside the hashfile layer reaches
 * SQLite.
 */

#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sqlite3.h>

#include "debug.h"
#include "file_flags.h"

struct dbfile_config;
struct scan_config;

struct stmts {
	sqlite3_stmt *insert_block;
	sqlite3_stmt *insert_extent;
	sqlite3_stmt *update_scanned_file;
	sqlite3_stmt *update_extent_poff;
	sqlite3_stmt *forget_extent_poff;
	sqlite3_stmt *write_file;
	sqlite3_stmt *remove_block_hashes;
	sqlite3_stmt *remove_extent_hashes;
	sqlite3_stmt *load_filerec;
	sqlite3_stmt *get_duplicate_blocks;
	sqlite3_stmt *get_duplicate_extents;
	sqlite3_stmt *get_nondupe_extents;
	sqlite3_stmt *delete_file;
	sqlite3_stmt *delete_file_by_id;
	sqlite3_stmt *select_file_changes;
	sqlite3_stmt *count_b_hashes;
	sqlite3_stmt *count_e_hashes;
	sqlite3_stmt *count_files;
	sqlite3_stmt *get_max_dedupe_seq;
	sqlite3_stmt *delete_unscanned_files;
	sqlite3_stmt *write_checkpoint;
	sqlite3_stmt *select_checkpoint;
	sqlite3_stmt *delete_checkpoint;
	sqlite3_stmt *update_dedupe_seq;
	sqlite3_stmt *requeue_file;
	sqlite3_stmt *set_file_flags;
	sqlite3_stmt *stored_hash_kinds;
	sqlite3_stmt *may_have_copy;
	sqlite3_stmt *copy_keeps_extents;
	sqlite3_stmt *change_file_flags;
	sqlite3_stmt *select_layout;
	sqlite3_stmt *copy_extent_hashes;
	sqlite3_stmt *copy_block_hashes;
	sqlite3_stmt *copy_scanned_file;
};

struct dbhandle {
	sqlite3 *db;
	struct stmts stmts;
	/*
	 * Opened with no filename: the shared-cache in-memory database, which
	 * has no WAL, so its users take dbfile_lock() themselves. Set at open.
	 */
	bool inmem;
	/*
	 * files.path_hash is csum_path_clustered(), not csum_path()
	 * (dbfile_config.path_hash). Set at open; whatever binds a path hash
	 * asks it.
	 */
	bool clustered_paths;
};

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
 * True when file F is a member of a whole-file dup group (scanned, same
 * digest+size, >1 member), which the whole-file pass loads (dbfile_groups.c).
 * Whole-file dedupe remaps their extents, and leaves the rows of some of them
 * in place for the day they have no copy (FILE_EXTENTS_KEPT), so both the extent
 * loader (GET_DUPLICATE_EXTENTS) and the pending-work byte count
 * (dbfile_count_dupe_work) must exclude them (EXTENTS_LEFT_OUT, below). Defined
 * once so the loader and the progress total can't silently drift.
 *
 * Deliberately a correlated exists probe (via idx_files_groups), NOT a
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
 * Whether the extent rows of file F are in no extent group: it is a member of a
 * whole-file group, or was one and nobody has looked at its rows since
 * (FILE_EXTENTS_KEPT). The prune forgets the last copy of such a file after the
 * scan, so that run finds it in no group and in an old generation. Read then, it
 * can be the anchor new files are deduped onto; the next run gives it a new
 * generation (rehash_lone_files()), moves it onto somebody else, and they stay
 * behind on storage only a fresh hashfile finds. Every read of `extents` that
 * looks for groups asks this, the loader and the estimate alike.
 */
_Static_assert(FILE_EXTENTS_KEPT == 2048,
	       "EXTENTS_LEFT_OUT spells the flag as a number");
#define EXTENTS_LEFT_OUT(F)						\
"(" F ".flags & 2048 or " FILEDUP_MEMBER(F) ") "

/*
 * How a whole-file group elects its dedupe target: the first row in this order.
 * A member in a read-only subvolume, because the kernel will not write into one
 * (#172); then one with a hole, because its copies store the hole's zeroes and
 * give them back only when they are deduped against it; then the least
 * fragmented, whose extents every copy inherits; then the lowest id. No column
 * changes while a dedupe phase runs. Defined once because the loader and the
 * work estimate must elect the same file, or the progress total is wrong.
 *
 * The indexes of FILES_ELECTED (below) are in this order. A hashfile keeps the
 * index it has: another order needs another index name, or each election there
 * sorts its whole group.
 *
 * F prefixes the columns: "" or an alias with its dot, as a string literal.
 */
_Static_assert(FILE_RO_SUBVOL == 2 && FILE_HAS_HOLE == 1024,
	       "FILES_TARGET_ORDER spells the flags as numbers");
#define FILES_TARGET_ORDER(F)						\
"(" F "flags & 2) desc, (" F "flags & 1024) desc, " F "nr_extents, " F "id"

/*
 * Column COL (not null) of the target of the group that row G is in; an inlined
 * file is no member. For the loader (dbfile_groups.c) and the estimate.
 *
 * Two lookups in the order of FILES_TARGET_ORDER, each the first row of an index
 * (dbfile_maint.c): the read-only files and those with a hole, few or none, in
 * idx_files_first, and without one of them the rest in idx_files_groups. One
 * index for both would hold the flags, and a dedupe changes those of every file
 * it handles: 8M random page writes on 15M files.
 */
#define FILES_ELECTED(COL, G)						\
"coalesce((select m." COL " from files m "				\
"	where m.digest = " G ".digest and m.size = " G ".size "		\
"	and m.flags & 1026 and not (m.flags & 1) "			\
"	order by " FILES_TARGET_ORDER("m.") " limit 1), "		\
"(select m." COL " from files m "					\
"	where m.digest = " G ".digest and m.size = " G ".size "		\
"	and not (m.flags & 1) order by m.nr_extents, m.id limit 1))"

/* The index of whole-file groups, now and in a hashfile up to 1.16.1. */
#define FILES_GROUP_INDEXES "'idx_files_groups', 'idx_files_digest_size'"

/*
 * The extent rows that can be the older member of the group of extent W: same
 * (digest, len), from a generation at or below ?1, and not left out
 * (EXTENTS_LEFT_OUT). For the loader (GET_DUPLICATE_EXTENTS) ?1 is the start of the pass,
 * and it takes the first such row as the group's anchor. For the work estimate
 * (dbfile_count_dupe_work) ?1 is the start of this run's extent pass, and it
 * asks only whether one exists. Across the passes of one phase the two agree:
 * a group's first new member is the older member of every later pass. Defined
 * once for the same reason as FILEDUP_MEMBER: if the rule differs, the
 * progress total is wrong.
 */
#define EXTENTS_OLDER_COPY(W)						\
"from extents o join files wo on o.fileid = wo.id "			\
"where o.digest = " W ".digest and o.len = " W ".len "			\
"and wo.dedupe_seq <= ?1 and not " EXTENTS_LEFT_OUT("wo")

/* Shared between the src/dbfile_*.c, so not static; nothing else calls them. */
int read_config(sqlite3 *db, struct dbfile_config *cfg);	/* dbfile_history.c */
void dbfile_config_defaults(struct dbfile_config *cfg);		/* likewise */
int load_string_rows(sqlite3 *db, const char *sql,
		     char ***out, int *nout);			/* dbfile_history.c */
/* dbfile_load_scan_config() and dbfile_store_scan_config() on a raw handle, the
 * store in the caller's transaction (dbfile_history.c). */
int read_scan_config(sqlite3 *db, struct scan_config *sc);
int write_scan_config(sqlite3 *db, const struct scan_config *sc);

/*
 * What the rows are: the version and the hashes. Only for the open that made or
 * checked them, in its transaction: a run that wrote it back later could name
 * the rows of another oans, which rebuilt the file meanwhile.
 */
int dbfile_store_format(sqlite3 *db, struct dbfile_config *cfg);
/* The rest of the configuration, what a run changes. */
int __dbfile_sync_config(sqlite3 *db, struct dbfile_config *cfg);

/*
 * The scan writer's connection (dbfile_schema.c, for dbfile_scan.c):
 * dbfile_open_handle() with a lookaside allocator of
 * SCAN_WRITER_LOOKASIDE_SLOTS slots. SQLite's default (40 slots of 1200 bytes)
 * is all taken by the connection's prepared statements, so every cursor and
 * register of every write went to malloc() - 6M times on a 250k-file scan,
 * each under SQLite's global memory mutex, and all of them under the write
 * lock (.claude/rules/hashfile-sqlite.md).
 *
 * Every other writing connection gets HANDLE_LOOKASIDE_SLOTS for the
 * same reason, about 300 KB each: the listing connection's lookup
 * (dbfile_describe_file()) took 4 mallocs per file, the report's and the
 * dedupe loader's queries and the search pool's lookups likewise. Sized by
 * measurement: 128 slots still missed every other lookup, from 192 on only a
 * fixed few at set-up, and 256 timed the same as 512. The read-only
 * report handles keep SQLite's default: they prepare few statements (-L and
 * --stats measured: no misses).
 */
#define LOOKASIDE_SLOT_SIZE		1200
#define SCAN_WRITER_LOOKASIDE_SLOTS	768
#define HANDLE_LOOKASIDE_SLOTS		256
struct dbhandle *dbfile_open_scan_writer(char *filename);

/* Run a query returning one integer and return its value; 0 on error/no row. */
uint64_t dbfile_query_u64(sqlite3 *db, const char *sql);

/*
 * The same into *out, 0 for no row; a failure is an SQLite error code rather
 * than a 0: "no such table" and "file is not a database" must not read as
 * "empty".
 */
int dbfile_query_i64(sqlite3 *db, const char *sql, int64_t *out);
/* The first column of a prepared `select count(*)`, which is reset; an error is
 * printed. */
int dbfile_count_rows(sqlite3_stmt *stmt, uint64_t *num);

int dbfile_begin_trans(sqlite3 *db);
int dbfile_exec(sqlite3 *db, const char *sql);
int dbfile_commit_trans(sqlite3 *db);
int dbfile_checkpoint(sqlite3 *db);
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
