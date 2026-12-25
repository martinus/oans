#ifndef	__ROW_STATE_H__
#define	__ROW_STATE_H__

#include <stdbool.h>

#include "file_flags.h"

/*
 * What the flags of a file's row (files.flags, file_flags.h) say about it, and
 * how they change after the scan wrote them. No I/O, no SQL: the hashfile layer
 * applies a change (dbfile_row_event()), the callers say what happened.
 */

enum row_event {
	/* The dedupe moved the file, and its extent rows are deleted. */
	ROW_EXTENTS_DROPPED,
	/* It did not: the rows stay, for the day the file has no copy. */
	ROW_EXTENTS_KEPT,
	/* That day: the next extent pass is to look at the kept rows. */
	ROW_COPIES_GONE,
	/* The file's block rows are deleted (--prune-block-hashes, or a resume
	 * by a run without them). */
	ROW_BLOCKS_DROPPED,
	/* The kernel would not dedupe into the file, or did after all. */
	ROW_REFUSED,
	ROW_ACCEPTED,
	/* The dedupe gave the file a hole, or filled its holes. */
	ROW_GOT_HOLE,
	ROW_LOST_HOLES,
	ROW_EVENTS		/* how many there are */
};

/* The bits an event sets and clears; every other bit stays. */
struct row_change {
	unsigned int	set;
	unsigned int	clear;
};
struct row_change row_change(enum row_event event);

/*
 * In the questions below `digest` is whether the row has a file digest, `need`
 * the kinds of hash a run computes (hash_core_kinds()). The first two want flags
 * that say which hashes the file has (FILE_HASH_KINDS_KNOWN; row_kinds() asks
 * for those of an older binary's row), the others take the row's as stored.
 */

/*
 * Whether the file was hashed to its end and is as the dedupe leaves the
 * members of a whole-file group: without extent hashes, or with those it kept,
 * which no extent pass looks at. An only_whole_files run stores none either.
 */
bool row_was_deduped(unsigned int flags, bool digest);

/*
 * Whether an unchanged file's row has every kind of hash the run needs. One that
 * lacks only what the dedupe took counts as complete: whether the file has to
 * be hashed again depends on its copies (rehash_lone_files()).
 */
bool row_has_hashes(unsigned int flags, bool digest, unsigned int need);

/*
 * Whether a run can carry on where an interrupted one stopped in the file: the
 * part before was hashed for every kind it needs. A row without
 * FILE_HASH_KINDS_KNOWN cannot tell, and starts over.
 */
bool row_can_resume(unsigned int flags, unsigned int need);

/*
 * Whether the dedupe may leave the file's extent rows in place. Not in a
 * read-only subvolume: snapshots come by the hundred. A row of an older binary
 * may have some, and says nothing.
 */
bool row_may_keep_extents(unsigned int flags);

#endif	/* __ROW_STATE_H__ */
