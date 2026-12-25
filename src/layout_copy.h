#ifndef	__LAYOUT_COPY_H__
#define	__LAYOUT_COPY_H__

/*
 * Snapshot-aware scan (#206): a file whose fiemap describes the same records
 * as a file this run already hashed gets that file's digest, extent hashes and
 * block hashes copied instead of read. See layout_copy.c.
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include <glib.h>

#include "csum.h"
#include "u128set.h"

struct fiemap;
struct file_version;

/*
 * One scan's donor table and counters, owned by the scan (struct filescan) and
 * shared by its csum workers. Only the functions below touch the fields.
 */
struct layout_copy {
	/*
	 * Layout key -> file id: one entry per candidate in the tree, so
	 * inline slots rather than a GHashTable, like the seen-inode set
	 * (scan_seen.c). Under `lock`, because the csum workers share it,
	 * unlike that set, which the single consumer owns.
	 */
	struct u128set		donors;
	/*
	 * Whether the table is in use, for layout_copy_on() on the csum
	 * workers. Set before any worker starts and cleared after they stop,
	 * where the table's capacity is rewritten under `lock` when it grows -
	 * reading that unlocked was a race (#288).
	 */
	bool			on;
	GMutex			lock;
	_Atomic uint64_t	copied_files;
	_Atomic uint64_t	copied_bytes;
};

/*
 * Set up the donor table, or leave the feature off (`on` false: the
 * DUPEREMOVE_NO_LAYOUT_COPY kill switch, or a run that stores no extent hashes
 * to check a donor by). Before any csum worker starts.
 */
void layout_copy_init(struct layout_copy *lc, bool on);
/* After the csum workers have stopped. The counters stay readable. */
void layout_copy_free(struct layout_copy *lc);

/* Whether the copy is in use: a run without it need not watch its files. */
bool layout_copy_on(const struct layout_copy *lc);

/*
 * The key to look a file up by and to offer it with, from its map (not NULL).
 * False for a file that can neither take nor give a copy, and always with the
 * feature off.
 */
bool layout_copy_key(const struct layout_copy *lc, const struct fiemap *fm,
		     uint64_t size, const struct file_version *version,
		     unsigned char *key);

/* Offer a freshly hashed file as a donor for the rest of this run. */
void layout_copy_add(struct layout_copy *lc, const unsigned char *key,
		     int64_t fileid);

/*
 * The file offered with `key`, or 0. Its rows may be gone, and a hash is no
 * proof: dbfile_layout_matches() before it is believed.
 */
int64_t layout_copy_find(struct layout_copy *lc, const unsigned char *key);

/*
 * A file of `bytes` took a donor's hashes over. Not counted as hashed: it took
 * no hash time, and the rate DUPEREMOVE_SCAN_STATS derives would be skewed
 * (#288).
 */
void layout_copy_count(struct layout_copy *lc, uint64_t bytes);

/*
 * Files whose hashes were copied, and the bytes not read because of it. Read
 * after the scan, like the skip counters.
 */
struct layout_copy_stats {
	uint64_t files;
	uint64_t bytes;
};

struct layout_copy_stats layout_copy_get_stats(const struct layout_copy *lc);

#endif	/* __LAYOUT_COPY_H__ */
