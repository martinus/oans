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

struct dbhandle;
struct prune_report;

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
	 * writer: the prune reads it once the batch is committed, and frees it.
	 */
	uint64_t	*files;
	size_t		files_nwords;
};

void scan_seen_init(struct scan_seen *s);
void scan_seen_free_inodes(struct scan_seen *s);

/* Whether this scan already wrote a row for (ino, subvol). */
bool scan_seen_inode(const struct scan_seen *s, uint64_t ino, uint64_t subvol);
void scan_seen_mark_inode(struct scan_seen *s, uint64_t ino, uint64_t subvol);

/*
 * True the first time (ino, subvol) is asked, false after: one link of a
 * hard-linked inode is counted as scanned. Unlike scan_seen_inode(), it does
 * not depend on whether the scan wrote a row (an up-to-date file gets none).
 */
bool scan_seen_first_link(struct scan_seen *s, uint64_t ino, uint64_t subvol);

/* Record that file `id`'s row names a file on disk; the prune can skip it. */
void scan_seen_mark_file(struct scan_seen *s, int64_t id);
bool scan_seen_file(const struct scan_seen *s, int64_t id);

/*
 * Remove hashfile rows for files deleted from disk since the last scan,
 * skipping the ids this scan saw. Call once the scan writer has committed.
 * Frees the file set. Returns the number pruned, or -1 on error.
 */
int64_t scan_seen_prune(struct scan_seen *s, struct dbhandle *db,
			struct prune_report *report);

/* Free the file set; for a run that ends before its prune. */
void scan_seen_free_files(struct scan_seen *s);

#endif	/* __SCAN_SEEN_H__ */
