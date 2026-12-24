#ifndef	__SCAN_SEEN_H__
#define	__SCAN_SEEN_H__

/*
 * What a scan has seen: the inodes it wrote a row for (so a further hardlink
 * is skipped), the hard-linked inodes it counted, and the file ids it
 * confirmed on disk (so the prune after the scan need not stat() them again).
 * Touched only by the single consumer (file_scan.c) and, after the scan, the
 * prune, so nothing here locks.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "u128set.h"

/* Part of struct filescan. Zeroed is empty. */
struct scan_seen {
	/*
	 * (ino, subvol) of every inode this scan wrote a row for.
	 * scan_seen_init() sets it up, scan_seen_free_inodes() drops it.
	 */
	struct u128set	inodes;
	/*
	 * (ino, subvol) of every inode with several links the scan counted
	 * for the summary's "Files scanned", so a further link is not counted
	 * again. Freed with `inodes`.
	 */
	struct u128set	links;
	/*
	 * Bitset of file ids (rowids) confirmed on disk. Outlives the scan
	 * writer: the prune reads it once the batch is committed.
	 */
	uint64_t	*files;
	size_t		files_nwords;
	/*
	 * The files without extent hashes since a dedupe deleted them, one per
	 * digest: digest -> its index in `lone`, which holds (ino, subvol), or
	 * ino 0 once a copy was visited too. Freed when the walk is over.
	 */
	struct u128set	copies;
	struct u128	*lone;
	size_t		nlone;
	size_t		lone_cap;
};

void scan_seen_init(struct scan_seen *s);
void scan_seen_free_inodes(struct scan_seen *s);

/* Whether this scan already wrote a row for (ino, subvol). */
bool scan_seen_inode(const struct scan_seen *s, uint64_t ino, uint64_t subvol);
void scan_seen_mark_inode(struct scan_seen *s, uint64_t ino, uint64_t subvol);

/*
 * True the first time (ino, subvol) is asked, false after: one link of a
 * hard-linked inode is looked up and counted as scanned. Unlike scan_seen_inode(), it does
 * not depend on whether the scan wrote a row (an up-to-date file gets none).
 */
bool scan_seen_first_link(struct scan_seen *s, uint64_t ino, uint64_t subvol);

/* Record that file `id`'s row names a file on disk; the prune can skip it. */
void scan_seen_mark_file(struct scan_seen *s, int64_t id);
bool scan_seen_file(const struct scan_seen *s, int64_t id);

/*
 * The walk visits (ino, subvol), whose stored digest is `digest` and whose
 * extent hashes the dedupe deleted. `stands`: its row is up to date; when not,
 * the file is hashed again anyway, but may well turn out the same. Files with
 * one digest are copies of each other and need no extent hashes, so what is
 * left once the walk is over is the files whose copies it did not come across:
 * only those are worth a lookup in the hashfile, which for every file doubled
 * the time of a rerun over a deduped tree (.claude/rules/hashfile-schema.md).
 */
void scan_seen_deduped(struct scan_seen *s, const unsigned char *digest,
		       uint64_t ino, uint64_t subvol, bool stands);
/* The next of them from *pos on (start at 0); false when there is none. */
bool scan_seen_next_lone(const struct scan_seen *s, size_t *pos, uint64_t *ino,
			 uint64_t *subvol);
void scan_seen_free_copies(struct scan_seen *s);

/* Free the file set, once the prune has read it or a run ends before that. */
void scan_seen_free_files(struct scan_seen *s);

#endif	/* __SCAN_SEEN_H__ */
