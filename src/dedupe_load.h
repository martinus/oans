#ifndef	__DEDUPE_LOAD_H__
#define	__DEDUPE_LOAD_H__

#include <stdbool.h>
#include <stdint.h>

#include <glib.h>

struct dbfile_config;
struct dbhandle;
struct filerec;
struct hash_tree;
struct results_tree;
struct dedupe_sink_ops;

/*
 * The dedupe phase's side of the hashfile. The loaders: the hashfile's duplicate rows
 * (dbfile_each_dupe_*) built into filerecs, a hash tree and results trees.
 * The hashfile hands over rows; turning them into the model is this module's
 * job, so neither layer includes the other.
 *
 * Each loads one dedupe pass: the groups with a member whose generation is in
 * (seq_lo, seq_hi]. Rows are inserted in the order the query gives them, and
 * that order is the target election (#197, #265, #279): the results tree
 * appends, and the dedupe takes a group's first member as its target.
 *
 * A filerec already loaded (by an earlier loader of this window, or a batch
 * still in flight) is reused; others are read from the hashfile. Each returns
 * 0, ENOMEM, or the SQLite error that ended the load; what was inserted before
 * an error stays inserted.
 */

/* Whole-file groups, members at poff 0. A group whose target is new this run
 * also brings its members up to phase_lo, where this pass began: the watermark
 * of the whole-file pass, which can be above the phase's first window (#272). */
int dedupe_load_same_files(struct dbhandle *db, struct results_tree *res,
			   unsigned int seq_lo, unsigned int seq_hi,
			   unsigned int phase_lo);
/* Duplicate extents, grouped on (digest, len), each with its stored poff. */
int dedupe_load_extent_hashes(struct dbhandle *db, struct results_tree *res,
			      unsigned int seq_lo, unsigned int seq_hi);
/* Duplicate blocks, for the extent search (--dedupe-options=partial). */
int dedupe_load_block_hashes(struct dbhandle *db, struct hash_tree *hash_tree,
			     unsigned int seq_lo, unsigned int seq_hi);

/*
 * A new filerec for the files row `fileid`. An id with no row is not an error:
 * *file is NULL and this returns 0 (the row may have been pruned since).
 */
int dedupe_load_one_filerec(struct dbhandle *db, int64_t fileid,
			    struct filerec **file);

/*
 * The hashfile sink commits a transaction of extent groups, not one per group.
 * A COMMIT appends the pages it dirtied to the WAL (two pwrites each, through
 * the filesystem) and, every 1000 frames, checkpoints them, all under the
 * write lock the workers queue on. Two copies of a 313k-file tree (92.7k
 * groups, 8 workers): a commit per group held the lock 8.0 s of a 9.3 s
 * phase (commits 6.4 s), 16 groups per commit 5.8 s of 8.2 s (4.7 s), 256
 * per commit 4.1 s of 7.1 s (3.2 s). A group's rows sit on pages far from
 * the next group's, so a commit costs about its groups' pages: batching saves
 * the per-commit part and what pages the groups share.
 *
 * Commit every DEDUPE_COMMIT_GROUPS groups, and at each batch's reap
 * (flush()). And within about DEDUPE_COMMIT_AGE_NS of a transaction's begin,
 * whatever the workers do: the sink's timer thread commits a transaction that
 * old. An open transaction holds the hashfile's write lock against every other
 * process, and opening a hashfile writes its config table (dbfile_prepare()),
 * so `oans -R` or a second scan waited out the busy timeout (30 s) and failed
 * while every worker sat in a long FIDEDUPERANGE with rows uncommitted. A
 * check at the next group's commit cannot bound that: the next group may be
 * minutes away.
 */
#define	DEDUPE_COMMIT_GROUPS	256
#define	DEDUPE_COMMIT_AGE_NS	(100ULL * 1000 * 1000)

/*
 * The members of whole-file groups wait in memory for the flush(), which writes
 * them sorted by file id, in transactions of this many (of small files, 0.02 s
 * each on average) or DEDUPE_COMMIT_AGE_NS, and lets go of the write lock
 * between two. A group's members are far apart in
 * the files table, so written group by group they dirtied most pages of a window
 * many times over, under the lock. 200k small files in groups of 4, already
 * shared, 32 threads: phase 5.0 -> 3.5 s, lock held 2.6 -> 1.0 s, lock-wait
 * 13 -> 0 s. Nothing reads the rows before the flush: the extent loaders leave
 * members out (EXTENTS_LEFT_OUT). A kill loses them before the watermark names
 * their generations, so the next run loads the groups again.
 */
#define	DEDUPE_COMMIT_FILES	4096U

/*
 * The hashfile sink's state, owned by the phase's caller (stream_duplicates()):
 * the run's handle, the open transaction, its timer, and what
 * DUPEREMOVE_SCAN_STATS reports. Set the limits before the first group (the
 * timer starts with it); every field from `pending` to `timer` but
 * `groups` is written under dbfile_lock(); read the counters after dedupe_sink_hashfile_end().
 */
struct dedupe_sink_hashfile {
	struct dbhandle	*db;
	unsigned int	max_groups;	/* DEDUPE_COMMIT_GROUPS; tests lower it */
	uint64_t	max_age_ns;	/* DEDUPE_COMMIT_AGE_NS */
	unsigned int	max_files;	/* DEDUPE_COMMIT_FILES */
	unsigned int	pending;	/* groups in the open transaction */
	uint64_t	begun_ns;	/* when it began */
	_Atomic uint64_t groups;	/* commit_group() calls */
	uint64_t	commits;	/* COMMITs it ran */
	uint64_t	commit_ns;	/* and how long they took */
	uint64_t	aged;		/* of which the timer's */
	bool		failed;		/* a write or a COMMIT did */
	bool		holes_failed;	/* that of `holes`, after the last window */
	/* Roots away in this run (prune.h): a member of one that does not open
	 * keeps its row and is tried again. NULL: none. Set before the phase. */
	const struct prune_keep *keep;
	/*
	 * The timer thread (sink_timer()), started by the first transaction.
	 * Under `mu`: open_since, the open transaction's begun_ns as the timer
	 * last heard of it (0: none), and stop.
	 */
	GThread		*timer;
	GMutex		mu;
	GCond		cond;
	uint64_t	open_since;
	bool		stop;
	/* Under `mu` too: the files to try again next run (retry_files()), as
	 * struct dbfile_requeue. */
	GArray		*retry;
	/* And the files whose FILE_HAS_HOLE is to change (set_has_hole()), as
	 * struct dbfile_has_hole, in the order they were reported. */
	GArray		*holes;
	/* And the members of the whole-file groups since the last flush(). */
	GArray		*members;
};

/*
 * The workers' reports (struct dedupe_sink_ops, dedupe_sink.h) written to `db`,
 * the run's hashfile handle, each under dbfile_lock(): a gone member's files
 * row deleted; an extent group's rows in the open transaction, committed with
 * the groups around it (above); a whole-file group's at the flush. A failed
 * statement, BEGIN or COMMIT is not reported to the worker but sets `failed`,
 * which stops the watermark and fails the run.
 * A transaction SQLite rolls back (disk full, I/O error) or whose COMMIT fails
 * loses the rows of every group in it, at most DEDUPE_COMMIT_GROUPS; the next
 * group begins a new one. A transaction of members is undone when any write of
 * it fails: their rows and the flags that name them never disagree. `s` is set
 * up here and must outlive the ops; end it with dedupe_sink_hashfile_end().
 *
 * Files to try again are only collected here: their generation decides what
 * the phase's own windows load, so it may not change before the last of them.
 * dedupe_sink_hashfile_retries() says whether there are any yet, and once the
 * phase is over dedupe_sink_hashfile_requeue() writes them: generations just
 * above cfg->dedupe_seq, of about `per_generation` files
 * (dbfile_requeue_files()), stored together with `cfg` itself (why:
 * dedupe_advance_seq(), dedupe_driver.c). 0, or the SQLite error, and then
 * neither was written.
 *
 * Which files have a hole now is also only collected: the order of a group's
 * targets goes by it (FILES_TARGET_ORDER), and every window has to elect the
 * same one (#197). dedupe_sink_hashfile_end() writes it, in one transaction. A
 * run killed before that loses it, and the generations it finished are not
 * loaded again. The rows then say what the scan found, as they did before
 * anything was reported: a dense copy that comes later can become the target
 * and fill the holes. That costs their space, never data.
 */
struct dedupe_sink_ops dedupe_sink_hashfile(struct dedupe_sink_hashfile *s,
					    struct dbhandle *db);
bool dedupe_sink_hashfile_retries(struct dedupe_sink_hashfile *s);
int dedupe_sink_hashfile_requeue(struct dedupe_sink_hashfile *s,
				 unsigned int per_generation,
				 struct dbfile_config *cfg);
/* Commit what is open, stop the timer, write which files have a hole now, free
 * what the sink holds. After the last call through its ops (the phase's end). */
void dedupe_sink_hashfile_end(struct dedupe_sink_hashfile *s);

#endif	/* __DEDUPE_LOAD_H__ */
