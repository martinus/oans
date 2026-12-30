#ifndef	__DBFILE_H__
#define	__DBFILE_H__

#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>
#include <uuid/uuid.h>

#include <linux/fiemap.h>

#include "util.h"
#include "csum.h"
#include "threads.h"
#include "row_state.h"

struct dbfile_config;

/*
 * oans's own hashfile format generation. Forked from upstream duperemove's 4.1;
 * bumped to 5.0 as a deliberate clean break so oans and duperemove never share
 * a version number.
 *
 * The minor is 1 for what an oans up to 1.16.1, which works on 5.0 files only,
 * would misread: another hash in files.path_hash (enum path_hash_type), and the
 * place of an unfinished whole-file pass (struct dbfile_unfinished), for it
 * gives new files generations the place counts as done. A scan's open makes a
 * 5.0 file a 5.1 one by its config alone: the rows stay, their path hash too.
 */
#define DB_FILE_MAJOR	5
#define DB_FILE_MINOR	1

/*
 * The highest scan generation (files.dedupe_seq, config dedupe_sequence) a scan
 * starts from: a hashfile with one past it, or below 0, is damaged and is
 * rebuilt when a scan opens it. dbfile_store_file_info() stores a signed int;
 * the other half of its range is room for the generations of one run, up to one
 * per file (-B 1).
 */
#define DEDUPE_SEQ_MAX	(INT32_MAX / 2)

/*
 * SQLite application_id stamped into every oans hashfile ("oans" in ASCII).
 * oans works only on a file that carries it: dbfile_identify() sorts out what
 * else a file can be, and only an empty one or one a scan rebuilds gets it.
 */
#define OANS_APP_ID	0x6f616e73

/*
 * An open hashfile connection. Opaque outside the hashfile layer: its SQLite
 * handle and prepared statements live in dbfile_int.h.
 */
struct dbhandle;

struct file {
	int64_t		id;
	/*
	 * Heap-owned so a path longer than PATH_MAX round-trips intact (#117).
	 * Manage only via file_set_filename(); free via file_cleanup() (usable
	 * as a _cleanup_ handler on a stack `struct file`).
	 */
	char		*filename;
	uint64_t	ino;
	uint64_t	subvol;
	size_t		size;
	uint64_t	blocks;
	uint64_t	mtime;
	unsigned int	dedupe_seq;
	char		digest[DIGEST_LEN];
	/*
	 * Whether the stored row actually has a digest. It gets one only once
	 * the file has been hashed all the way through, so this is what tells a
	 * scanned file from one an interrupted run left partway (#159) - mtime
	 * and size are written up front and say nothing about it.
	 */
	bool		digest_valid;
	unsigned int	flags;
};

/*
 * Snapshot-aware scan (#206). Two files with identical physical layouts hold
 * identical bytes, so the second one's hashes can be copied from the first
 * instead of read off the disk again.
 *
 * dbfile_layout_matches() re-checks a candidate donor record-for-record
 * against `fm`: fiemap_layout_key() only produces a hash, and a hash collision
 * must not become a wrong digest. The stored extent rows carry the very
 * (loff, poff, len) triples the donor's fiemap reported, so the check needs no
 * extra state and no second look at the donor on disk. Returns 1 on an exact
 * match, 0 on any difference (including a donor with no extent rows, e.g. one
 * scanned under --dedupe-options=only_whole_files), negative on error.
 *
 * dbfile_copy_scanned_file() copies the donor's extent rows, block rows and
 * content digest onto `dst`, which is everything hashing it would have
 * produced. `flags` is the destination's own - FILE_RO_SUBVOL describes where
 * a file lives, not what it holds; without FILE_BLOCK_HASHES no block rows are
 * copied.
 *
 * Both must run on the connection that wrote the donor's rows - the scan's
 * shared writer - so a donor hashed moments ago in the still-open batch is
 * visible; a different connection would not see it until commit.
 */
int dbfile_layout_matches(struct dbhandle *db, int64_t donor,
			  const struct fiemap *fm);
int dbfile_copy_scanned_file(struct dbhandle *db, int64_t dst, int64_t donor,
			     unsigned int flags);

/*
 * Process-wide SQLite settings: call once, before any thread starts and before
 * the first open (sqlite3_config(); a later call keeps SQLite's defaults).
 */
void dbfile_sqlite_config(void);
/*
 * Open the hashfile to write to it (NULL: the in-memory one), creating or
 * upgrading it. One that would have to be rebuilt is refused and left as it is:
 * that is dbfile_open_scan_handle()'s.
 */
struct dbhandle *dbfile_open_handle(char *filename);
/*
 * A scan's first open of its hashfile. It alone gives a 5.0 file the newest
 * version, and may start one over when this binary cannot use what is in it:
 * another version's, duperemove's, or damaged. The rebuilt file keeps the stored
 * scan configuration and the block size, or takes `blocksize` when -b set it
 * (@blocksize_given).
 */
struct dbhandle *dbfile_open_scan_handle(char *filename, bool blocksize_given);
/* Read-only open for report modes: no writes, safe to run while another oans
 * is deduping the same hashfile, and every read until the close sees the same
 * snapshot. NULL if missing or not an oans hashfile. */
struct dbhandle *dbfile_open_handle_ro(char *filename);
/*
 * Whether a bare `oans --hashfile=X` finds a scan configuration in `filename`
 * to replay: 1, 0 for none, < 0 when it could not be read (and why was
 * printed). Asked before dbfile_open_scan_handle(), which creates, upgrades or
 * rebuilds the file: a replay that has to be refused must leave it alone. 1
 * also for a file that open refuses, which then says why.
 */
int dbfile_has_scan_config(char *filename);
void dbfile_close_handle(struct dbhandle *db);
/*
 * Opened without a file name: the shared-cache database in memory. It has no
 * WAL, so who loads from it holds dbfile_lock() against the writers.
 */
bool dbfile_in_memory(const struct dbhandle *db);

/*
 * Replace f->filename with a heap copy of `name` (freeing the previous one);
 * `name` may be NULL to clear it. Returns 0, or -1 (errno set) if the copy
 * failed. file_cleanup() frees f->filename and is meant to be used as a
 * _cleanup_ handler on a stack `struct file`.
 */
int file_set_filename(struct file *f, const char *name);
void file_cleanup(struct file *f);

/*
 * Per-connection SQLite page-cache budgets, in KiB. Every connection defaults
 * to DB_CACHE_KB_DEFAULT; on a large hashfile that cache fills toward the cap,
 * so connections that don't run the heavy dedupe joins are given a smaller
 * budget to bound peak RSS (the search pool alone opens up to search_threads of
 * them). Override a handle's budget with dbfile_set_cache_kb() after opening.
 */
#define DB_CACHE_KB_DEFAULT	65536	/* loader / reader / writer: the heavy joins */
#define DB_CACHE_KB_SEARCH	32768	/* find_dupes search pool (x search_threads) */

void dbfile_set_cache_kb(struct dbhandle *db, unsigned int kb);

/*
 * Open the database `filename` (NULL: the in-memory one) for a pool worker.
 * On success, the handle is registered to be freed when the thread pool is freed
 */
struct dbhandle *dbfile_open_handle_thread(struct threads_pool *pool,
					   char *filename);

void dbfile_lock(void);
void dbfile_unlock(void);

/*
 * Diagnostic write-lock counters (DUPEREMOVE_SCAN_STATS): total acquisitions,
 * how many of those had to block behind another writer, and the total
 * nanoseconds spent blocked in those contended waits.
 */
void dbfile_get_lock_stats(uint64_t *total, uint64_t *contended,
			   uint64_t *wait_ns);

/*
 * The same three counters for the calling thread alone (DUPEREMOVE_SCAN_STATS):
 * read before and after a stretch of work, their difference is what that
 * stretch spent on the lock. The scan's consumer reports its share this way,
 * apart from the csum workers'.
 */
struct dbfile_lock_stats {
	uint64_t	total;
	uint64_t	contended;
	uint64_t	wait_ns;
	uint64_t	held_ns;	/* with dbfile_lock_timing() only */
};
void dbfile_get_thread_lock_stats(struct dbfile_lock_stats *out);
/* acc += now - before, field by field. */
void dbfile_lock_stats_add_since(struct dbfile_lock_stats *acc,
				 const struct dbfile_lock_stats *before,
				 const struct dbfile_lock_stats *now);

/*
 * Time every hold of the write lock, acquisition to release
 * (DUPEREMOVE_SCAN_STATS): the sums below and each thread's held_ns. Turn it
 * on before the threads that take the lock start.
 */
void dbfile_lock_timing(bool on);

/* The holds timed so far: <1 ms, <10 ms, <100 ms, and longer. */
#define DBFILE_HOLD_BUCKETS	4
struct dbfile_lock_holds {
	uint64_t	count;
	uint64_t	total_ns;
	uint64_t	max_ns;
	uint64_t	hist[DBFILE_HOLD_BUCKETS];
};
/* Takes the lock: not from a thread that holds it. */
void dbfile_get_lock_holds(struct dbfile_lock_holds *out);

/*
 * How far a whole-file pass came that was stopped: it is done with every group
 * up to `last` in the order of the keys, for the generations up to `hi`. The
 * groups behind it are done up to dbfile_config.dedupe_seq, as any.
 */
struct dbfile_unfinished {
	unsigned int		hi;		/* 0: no pass is unfinished */
	struct file_group_key	last;
};

/*
 * Which hash of the path files.path_hash holds, the same in every row (csum.h).
 * A 5.0 file has the plain one. So has a 5.1 file that came from it, and says so
 * in its config; one that says nothing has the clustered one.
 */
enum path_hash_type {
	PATH_HASH_CLUSTERED,	/* csum_path_clustered() */
	PATH_HASH_PLAIN,	/* csum_path() */
	PATH_HASH_UNKNOWN,	/* a value of no version: dbfile_check() refuses it */
};

struct dbfile_config {
	unsigned int	blocksize;
	int		major;
	int		minor;
	enum path_hash_type path_hash;
	char		hash_type[8];
	/* Generations at or below it had their whole-file pass. */
	unsigned int	dedupe_seq;
	/*
	 * And those the extent pass and the block search did: never above
	 * dedupe_seq, and below it after a run whose --dedupe-options left the
	 * pass out. A hashfile without them (1.16.1 and older) has dedupe_seq.
	 */
	unsigned int	extent_seq;
	unsigned int	block_seq;
	struct dbfile_unfinished unfinished;
	uuid_t		fs_uuid;
};
int dbfile_get_config(struct dbhandle *db, struct dbfile_config *cfg);
/*
 * All of it or nothing, in the open transaction if there is one. Not the version
 * and the two hash types: the open stores those (dbfile_int.h).
 */
int dbfile_sync_config(struct dbhandle *db, struct dbfile_config *cfg);
/*
 * The highest generation a dedupe is done with, for all groups or for some. A
 * file to be looked at by the next one needs a higher one: at or below it, an
 * unfinished pass may have been past the file's group.
 */
static inline unsigned int dbfile_config_top_seq(const struct dbfile_config *cfg)
{
	return cfg->unfinished.hi > cfg->dedupe_seq ? cfg->unfinished.hi :
						      cfg->dedupe_seq;
}

/*
 * Self-describing hashfile: the scan-shaping options plus the roots and
 * user exclude patterns of a run, so `oans --hashfile=X` (no file arguments)
 * can replay the last run. Ephemeral knobs (threads, verbosity, colour,
 * batchsize) are deliberately not stored; blocksize/hash live in dbfile_config
 * already. roots/excludes are heap arrays owned by the struct.
 */
struct scan_config {
	int		run_dedupe;
	int		recurse;
	int		skip_zeroes;
	int		skip_readonly_subvols;	/* off by default (#156, #182) */
	int		only_whole_files;
	int		do_block_hash;
	int		dedupe_same_file;
	uint64_t	min_filesize;
	uint64_t	max_filesize;	/* 0 = no upper bound */
	char		**roots;
	int		nroots;
	char		**excludes;
	int		nexcludes;
};

/* Persist sc (options + roots + excludes), replacing any previously stored set. */
int dbfile_store_scan_config(struct dbhandle *db, const struct scan_config *sc);
/*
 * Load the stored scan config into sc (zeroed first). Returns 1 if a stored
 * configuration was present, 0 if none, <0 on error. Caller frees with
 * scan_config_free().
 */
int dbfile_load_scan_config(struct dbhandle *db, struct scan_config *sc);
void scan_config_free(struct scan_config *sc);

/*
 * One recorded run, appended to the hashfile's run_history at the end of each
 * invocation (see dbfile_record_run). Fed to --history and the --json export.
 */
struct run_record {
	int64_t		ts;		/* unix seconds */
	int64_t		duration_ms;
	uint64_t	files_scanned;
	uint64_t	reclaimed;	/* bytes: space reclaimed (kernel-deduped) */
	uint64_t	groups;
	int		deduped;	/* 1 if -d, 0 for a scan-only run */
	/*
	 * Scan-phase skips that indicate a problem (#145). Named rather than
	 * indexed by enum scan_skip_bucket: that enum is in the engines layer
	 * (scan_stats.h), which the hashfile layer must not include. The
	 * config-driven buckets (excluded / too_small / not_regular) are a
	 * property of the run's arguments, not of its health, and are reported
	 * live rather than persisted.
	 */
	uint64_t	skip_permission;
	uint64_t	skip_unreadable;
	uint64_t	skip_path_too_long;
	uint64_t	skip_unsupported_fs;
	/*
	 * Read-only subvolumes skipped (#156). Not an error bucket -- it is a
	 * saving -- but it does mean the run covered less than the given tree,
	 * so it is recorded and reported rather than left silent.
	 */
	uint64_t	readonly_subvols;
};
int dbfile_record_run(struct dbhandle *db, const struct run_record *r);

/* Lifetime totals over run_history, for --history and --json. */
struct run_summary {
	uint64_t	runs;
	uint64_t	total_reclaimed;
	uint64_t	total_files;
	int64_t		first_ts;
	int64_t		last_ts;
	/* Error-skip buckets of the most recent run, for alarming (#145). */
	uint64_t	last_skip_permission;
	uint64_t	last_skip_unreadable;
	uint64_t	last_skip_path_too_long;
	uint64_t	last_skip_unsupported_fs;
	/* Lifetime sum of all four, so a total stays honest. */
	uint64_t	total_skip_errors;
	uint64_t	last_readonly_subvols;
};
int dbfile_get_run_summary(struct dbhandle *db, struct run_summary *s);

struct dbfile_stats {
	uint64_t	num_b_hashes;
	uint64_t	num_e_hashes;
	uint64_t	num_files;
};
int dbfile_get_stats(struct dbhandle *db, struct dbfile_stats *stats);

/* VACUUM the hashfile, but only when enough of it is free to be worth it. */
void dbfile_maybe_vacuum(struct dbhandle *db);

/*
 * Drop every row from the blocks table. Block hashes exist only to serve
 * --dedupe-options=partial; a hashfile that has stopped using it carries them
 * as dead weight, and they are only reclaimed incidentally, when a file
 * happens to be re-hashed (#160).
 *
 * Returns the number of rows deleted, or -1 on error.
 */
int64_t dbfile_drop_block_hashes(struct dbhandle *db);

/* Unconditional VACUUM, for a maintenance action that just freed a lot. */
int dbfile_vacuum(struct dbhandle *db);

/*
 * The dedupe-phase loaders. The block and the extent one run a GET_DUPLICATE_*
 * query each, the whole-file pass goes from group to group. All hand their rows,
 * one at a time, to `fn`; building filerecs and the hash and results trees from
 * them is dedupe_load.c's job, not the hashfile's.
 *
 * Row order is part of the contract: the first member of a group is its dedupe
 * target (#197, #265, #279), and nothing after the query re-sorts. A row's
 * pointers (digest, filename) point into SQLite's row buffer and are valid only
 * during the call. `fn` returns 0 to go on; anything else stops the walk, and
 * the loader returns it as is. Otherwise a loader returns 0, or the SQLite
 * error that ended the walk.
 *
 * The block and extent loaders process one generation window: the groups with at
 * least one member whose generation is in (seq_lo, seq_hi]. They hand over those
 * new members plus one older member per group, the anchor (from a
 * generation <= seq_lo, the same one in every window, #265/#279), first, so it
 * is the dedupe target; older members other than the anchor are not read.
 */
struct dbfile_block_row {
	const unsigned char	*digest;
	int64_t			fileid;
	uint64_t		loff;
};

struct dbfile_extent_row {
	const unsigned char	*digest;
	int64_t			fileid;
	uint64_t		loff;
	uint64_t		len;
	uint64_t		poff;
};

/*
 * A files row. The whole-file pass fills every field; dbfile_get_file_row()
 * reads no digest and leaves it NULL. No field says which row is the target, on
 * purpose: it is the group's first, and a reader of a flag would elect again
 * where #197 made one election (#237).
 */
struct dbfile_file_row {
	int64_t			fileid;
	uint64_t		size;
	uint64_t		ino;
	unsigned int		flags;		/* FILE_*, file_flags.h */
	const unsigned char	*digest;
	const char		*filename;
};

typedef int (*dbfile_block_row_fn)(const struct dbfile_block_row *row,
				   void *priv);
typedef int (*dbfile_extent_row_fn)(const struct dbfile_extent_row *row,
				    void *priv);
typedef int (*dbfile_file_row_fn)(const struct dbfile_file_row *row,
				  void *priv);

/* Blocks that have a duplicate, for the extent search (find_dupes.c). */
int dbfile_each_dupe_block(struct dbhandle *db, unsigned int seq_lo,
			   unsigned int seq_hi, dbfile_block_row_fn fn,
			   void *priv);
/* Extents that have a duplicate of the same length. */
int dbfile_each_dupe_extent(struct dbhandle *db, unsigned int seq_lo,
			    unsigned int seq_hi, dbfile_extent_row_fn fn,
			    void *priv);
/*
 * The whole-file groups a pass goes over: those with a member in generations
 * (lo, hi] and, when it goes on where another was stopped, only those behind the
 * key `after` (else all zero, a key no file has).
 */
struct file_pass {
	unsigned int		lo, hi;
	struct file_group_key	after;
};
/*
 * The whole-file pass (dbfile_groups.c): every group of `fp`, once, in the order
 * of (digest, size), in chunks of about max_members (1 or more).
 *
 * A group comes whole: its elected target (FILES_TARGET_ORDER) first, then by id
 * the members of generations (lo, hi], and if the target is newer than lo, those
 * up to lo too (#272; read_group() on why hi does not matter there). A group
 * with more than max_members beside the target comes in several chunks, the
 * target first in each. dbfile_count_dupe_work() counts the same rows.
 *
 * begin and next return errors as the loaders do (begin: NULL; end takes it).
 * After a failed chunk the pass is over. No transaction and no statement is
 * open between two calls, so the writer's checkpoints get through (#261); a
 * row another connection changes meanwhile is read as it is then. The pass is
 * its handle's user, so in memory each call needs the dbfile_lock().
 */
struct dbfile_file_pass;
struct dbfile_file_pass *dbfile_file_pass_begin(struct dbhandle *db,
						const struct file_pass *fp,
						unsigned int max_members);
/* The next chunk, which can be empty. *more: there may be another one. */
int dbfile_file_pass_next(struct dbfile_file_pass *p, dbfile_file_row_fn fn,
			  void *priv, bool *more);
/*
 * The last group all of whose members were handed over; false: none yet. A pass
 * begun `after` it, over the same generations, hands over the rest.
 */
bool dbfile_file_pass_done(const struct dbfile_file_pass *p,
			   struct file_group_key *last);
void dbfile_file_pass_end(struct dbfile_file_pass *p);
/*
 * The files row with this id, handed to `fn` (no digest). An id with no row is
 * not an error: `fn` is not called and this returns 0. The dedupe phase asks
 * for ids from rows that may have been pruned since.
 */
int dbfile_get_file_row(struct dbhandle *db, int64_t fileid,
			dbfile_file_row_fn fn, void *priv);

struct file_extent {
	uint64_t	poff;
	uint64_t	loff;
	uint64_t	len;
};

/*
 * Extents of file `fileid` that nothing else shares, in the order of their
 * offsets, malloc'd for the caller to free. None for a file of a generation up
 * to `seq_lo`.
 *
 * On failure both out-parameters are left as NULL and 0, so there is nothing to
 * read and nothing to free: an error and an empty answer are the same state.
 * Check the return value, not the count - a loader that published what it had
 * read before it failed would hand back a plausible array of a plausible
 * length, which is exactly what this used to do (#238).
 */
int dbfile_load_nondupe_file_extents(struct dbhandle *db, int64_t fileid,
				     unsigned int seq_lo,
				     struct file_extent **ret_extents,
				     unsigned int *num_extents);

/*
 * Following are used during file scan stage to get our hashes into
 * the database.
 */

int64_t dbfile_store_file_info(struct dbhandle *db, struct file *dbfile);
int dbfile_store_block_hashes(struct dbhandle *db, int64_t fileid,
				uint64_t nb_hash, const struct block_csum *hashes);
int dbfile_store_extent_hashes(struct dbhandle *db, int64_t fileid,
				uint64_t nb_hash, const struct extent_csum *hashes);
int dbfile_update_scanned_file(struct dbhandle *db, int64_t fileid,
				unsigned char *digest, unsigned int flags,
				unsigned int nr_extents);
/*
 * One transaction around dedupe groups' row updates, so they cost one commit
 * instead of one implicit transaction each. The caller holds dbfile_lock().
 * dbfile_group_open() says whether a transaction is open on the handle: false
 * after a commit, and after SQLite rolled one back by itself (SQLITE_FULL,
 * SQLITE_IOERR).
 */
int dbfile_group_begin(struct dbhandle *db);
int dbfile_group_commit(struct dbhandle *db);
bool dbfile_group_open(struct dbhandle *db);
/* Undo it, unless SQLite did. */
void dbfile_group_rollback(struct dbhandle *db);
/*
 * One read snapshot across many lookups, instead of one implicit transaction
 * (and its file locking) each. A long one pins the WAL (#261).
 */
int dbfile_snapshot_begin(struct dbhandle *db);
int dbfile_snapshot_end(struct dbhandle *db);
/*
 * [loff, loff + len) of a file is at disk address `poff` now, 0 for not known.
 * A stored poff is the address of the row's whole extent, or 0: a row that is
 * that range gets `poff`, one the range only overlaps (a group of the block
 * search) gets 0, since the rest of it is where it was.
 */
int dbfile_update_extent_poff(struct dbhandle *db, int64_t fileid,
			      uint64_t loff, uint64_t len, uint64_t poff);

/*
 * This is used for printing so we can get away with chars from sqlite
 * for now.
 */
typedef void (*iter_files_func)(char *filename, char *ino, char *subvol);
int dbfile_iter_files(struct dbhandle *db, iter_files_func func);

/* Delete a file's extent rows, and FILE_EXTENT_HASHES and FILE_EXTENTS_KEPT with
 * them: the row says what it has. Two statements, in the caller's transaction. */
int dbfile_remove_extent_hashes(struct dbhandle *db, int64_t fileid);
/* The same for its block rows and FILE_BLOCK_HASHES. */
int dbfile_remove_block_hashes(struct dbhandle *db, int64_t fileid);
/*
 * The other choice for a member of a deduped whole-file group: its extent rows
 * stay (FILE_EXTENTS_KEPT), if they are the extents the file had during the
 * dedupe (fiemap_layout_digest()). 1 when they are, 0 when they are not or there
 * are none, negative on an error.
 */
int dbfile_rows_match_layout(struct dbhandle *db, int64_t fileid,
			     const unsigned char *layout);
int dbfile_keep_extent_hashes(struct dbhandle *db, int64_t fileid);
/* Whether a copy of the file other than `target` kept its extent rows: 1 or 0,
 * negative on an error. */
int dbfile_copy_keeps_extents(struct dbhandle *db, int64_t fileid,
			      int64_t target);
int dbfile_remove_file(struct dbhandle *db, const char *filename);

int dbfile_describe_file(struct dbhandle *db, uint64_t ino, uint64_t subvol,
				struct file *dbfile);

/* A _cleanup_ handler for a `struct dbhandle *` that may be NULL. */
static inline void dbfile_close_cleanup(struct dbhandle **db)
{
	dbfile_close_handle(*db);
}

/* SQLite's own heap: bytes in use now, and the most ever in use. */
void dbfile_memory_usage(uint64_t *used, uint64_t *highwater);

int dbfile_remove_hashes(struct dbhandle *db, int64_t fileid);
/* Drop a file's block and extent hashes at or past `loff` (resume, #159). */
int dbfile_remove_hashes_from(struct dbhandle *db, int64_t fileid, uint64_t loff);

/*
 * How far hashing of one file got, and enough state to carry on from there
 * (#159). At most one checkpoint per file, alive only while that file is
 * partially hashed.
 *
 * The two states are opaque here - see running_checksum_save(). Both buffers
 * are owned by the caller and are always running_checksum_state_size() bytes;
 * has_ext_state is false when loff fell on an extent boundary and no extent
 * digest was in progress.
 */
struct scan_checkpoint {
	uint64_t	loff;		/* bytes of the file hashed so far */
	uint64_t	size;		/* the file as of the checkpoint, so a */
	uint64_t	mtime;		/* resume can tell it has since changed */
	uint64_t	ext_loff;	/* the extent being hashed at loff, */
	uint64_t	ext_len;	/* checked to still be there on resume */
	void		*file_state;
	void		*ext_state;
	bool		has_ext_state;
};

int dbfile_store_checkpoint(struct dbhandle *db, int64_t fileid,
			    const struct scan_checkpoint *cp);
/*
 * The caller owns the two state buffers and must point `file_state` and
 * `ext_state` at running_checksum_state_size() bytes each before calling:
 * this copies into them rather than allocating. A zeroed `struct
 * scan_checkpoint` is therefore a write through NULL, not an empty result.
 */
bool dbfile_load_checkpoint(struct dbhandle *db, int64_t fileid,
			    struct scan_checkpoint *cp);
int dbfile_remove_checkpoint(struct dbhandle *db, int64_t fileid);

/*
 * Paths of every file a checkpoint is waiting on. A scan hands these to the
 * consumer up front rather than waiting for the walk to rediscover them, which
 * on a large tree takes minutes (#159). Free with scan_config_free()'s idiom:
 * each string, then the array.
 */
int dbfile_load_checkpointed_paths(struct dbhandle *db, char ***out, int *nout);
/* Put a resumed file in this run's dedupe generation, leaving its row (and so
 * its checkpoint and stored hashes) otherwise intact. */
int dbfile_update_dedupe_seq(struct dbhandle *db, int64_t fileid, uint64_t seq);
/* A file the next run tries again. */
struct dbfile_requeue {
	uint64_t	group;		/* files of one group have one value;
					 * first, for cmp_u64() */
	int64_t		fileid;
	bool		refused;	/* set FILE_DEDUPE_REFUSED */
};
/*
 * At the end of a dedupe phase: give each file that is at or below
 * dbfile_config_top_seq(cfg) a generation above it, so the next run loads it as
 * new, and store cfg. One transaction, rolled back on an error, which is
 * returned. A file already above it keeps its generation. The caller
 * holds dbfile_lock(), with no transaction open.
 *
 * A generation is what the next run loads and finishes at a time, so they get
 * several: the next one starts once `per_generation` files are in the last. It
 * starts between two groups, never inside one, since the windows of an extent
 * group whose target fails again each settle on another. A file repeated, in one
 * group or in several, goes with the first, refused if any of them says so.
 * Sorts and compacts `files`.
 */
int dbfile_requeue_files(struct dbhandle *db, struct dbfile_requeue *files,
			 unsigned int n, unsigned int per_generation,
			 struct dbfile_config *cfg);
/* A file whose dedupe gave it a hole, or took its holes. */
struct dbfile_has_hole {
	int64_t		fileid;
	bool		has_hole;
};
/* At the end of a dedupe phase: set or clear each file's FILE_HAS_HOLE, in the
 * order given. One transaction, as dbfile_requeue_files()'s. */
int dbfile_set_has_hole(struct dbhandle *db, const struct dbfile_has_hole *files,
			unsigned int n);
/* Something happened to a file: its row's flags follow (row_state.h). */
int dbfile_row_event(struct dbhandle *db, int64_t fileid, enum row_event event);
/* Add what a recheck of the file found out about its row (hash_core_map_flags()). */
int dbfile_add_file_flags(struct dbhandle *db, int64_t fileid,
			  unsigned int flags);
/* Replace whatever the row had (NULL on one not hashed yet). */
int dbfile_set_file_flags(struct dbhandle *db, int64_t fileid,
			  unsigned int flags);

/*
 * The kinds of hashes a file has, as FILE_EXTENT_HASHES and FILE_BLOCK_HASHES,
 * read from its rows: for a row without FILE_HASH_KINDS_KNOWN. An inlined file
 * has both, as no run stores rows for it. A member of a whole-file group that the
 * dedupe moved has no extent hashes: that phase deleted them, and the scan looks
 * whether it still has a copy before it hashes it again (rehash_lone_files()). 0
 * on error, which costs hashing the file again.
 */
unsigned int dbfile_stored_hash_kinds(struct dbhandle *db, int64_t fileid);

/*
 * Whether another row holds a whole-file copy of the file (FILEDUP_MEMBER), or
 * may turn out to: one of its size without a digest, which this scan is about to
 * hash. No for a file without a digest, while the search indexes do not exist,
 * which would make it read every row, and on an error: that costs hashing the
 * file again.
 */
bool dbfile_may_have_copy(struct dbhandle *db, int64_t fileid);

/*
 * The highest generation of any file into *max, 0 when there is no file. An
 * SQLite error (printed) is no answer: 0 would read as "nothing to dedupe".
 */
int dbfile_max_dedupe_seq(struct dbhandle *db, unsigned int *max);

/*
 * The lowest generation above `seq` that has a file, into *next, 0 when none
 * has. An SQLite error (printed) is no answer: 0 would read as "no more files".
 */
int dbfile_next_dedupe_seq(struct dbhandle *db, unsigned int seq,
			   unsigned int *next);

/*
 * What the dedupe phase is about to do, for the progress bar and ETA: its n
 * whole-file passes (a group two of them load counts for each), and the extents
 * of generations above extents_lo. Both figures come from one query per pass, so
 * they cannot drift. A pass without `after` has to run to the highest
 * generation: its `hi` is not looked at.
 *
 * *groups is approximate (identical-file groups, and unless whole_file_only the
 * larger of that and the duplicate-extent group count, since the two overlap).
 * *bytes is exact and matches what the loaders (dbfile_file_pass_next(),
 * GET_DUPLICATE_EXTENTS) will hand the workers: de_len * (de_num_dupes - 1)
 * summed over every group, with the extent part excluding extents owned by
 * whole-file dup-group members (the whole-file pass sees to those files).
 */
void dbfile_count_dupe_work(struct dbhandle *db,
			    const struct file_pass *pass, unsigned int n,
			    unsigned int extents_lo, bool whole_file_only,
			    uint64_t *groups, uint64_t *bytes);
int dbfile_prune_unscanned_files(struct dbhandle *db);

/*
 * One row of the files table as the prune (prune.c) reads it. `filename` is
 * valid only during the call, and NULL if SQLite could not hand it over.
 */
struct dbfile_path_row {
	int64_t		fileid;
	const char	*filename;
	uint64_t	ino;
	uint64_t	subvol;
};
typedef int (*dbfile_path_row_fn)(const struct dbfile_path_row *row,
				  void *priv);

/*
 * Every row of the files table, in table order (roughly walk order, so a
 * deleted tree's rows are mostly adjacent). A row whose id skip(id, skip_ctx)
 * accepts is passed over before its name is read: with nothing deleted from a
 * 420k-file hashfile, reading every name made the prune's check 15% more
 * instructions. skip may be NULL. A nonzero return from fn stops the walk and
 * comes back as is; a failed query returns its SQLite code. The query is
 * finished before this returns, so fn may collect ids to hand to
 * dbfile_remove_file_ids() afterwards, never during.
 */
int dbfile_each_file_path(struct dbhandle *db,
			  bool (*skip)(int64_t id, void *ctx), void *skip_ctx,
			  dbfile_path_row_fn fn, void *priv);

/*
 * Remove the files with these ids and every row that belongs to them. Past
 * a share of the table, the survivors are copied out and back instead, and
 * the search indexes rebuilt (dbfile_maint.c). Returns n, or -1 on error.
 */
int64_t dbfile_remove_file_ids(struct dbhandle *db, const int64_t *ids,
			       size_t n);

/* Build the find-dupes-phase indexes, after the scan (dbfile_maint.c). */
int dbfile_create_search_indexes(struct dbhandle *db);
#endif	/* __DBFILE_H__ */
