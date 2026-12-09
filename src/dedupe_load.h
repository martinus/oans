#ifndef	__DEDUPE_LOAD_H__
#define	__DEDUPE_LOAD_H__

#include <stdint.h>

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
 * also brings its members from before phase_lo, where the phase began (#272). */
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
 * The hashfile sink's state, owned by the phase's caller (stream_duplicates()):
 * the run's handle, and what DUPEREMOVE_SCAN_STATS reports. The counters are
 * written under dbfile_lock(); read them after the phase.
 */
struct dedupe_sink_hashfile {
	struct dbhandle	*db;
	uint64_t	groups;		/* commit_group() calls */
	uint64_t	commits;	/* COMMITs it ran */
	uint64_t	commit_ns;	/* and how long they took */
};

/*
 * The workers' reports (struct dedupe_sink_ops, dedupe_sink.h) written to `db`,
 * the run's hashfile handle, each under dbfile_lock(): a gone member's files
 * row deleted; a group's rows in one transaction. A failed statement is not
 * reported back: the next scan corrects the row. `s` is set up here and must
 * outlive the ops.
 */
struct dedupe_sink_ops dedupe_sink_hashfile(struct dedupe_sink_hashfile *s,
					    struct dbhandle *db);

#endif	/* __DEDUPE_LOAD_H__ */
