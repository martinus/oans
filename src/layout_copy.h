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
struct pscan_thread;
struct scan_writer;

/*
 * One scan's donor table and counters, owned by the scan (struct filescan) and
 * shared by its csum workers. Only the functions below touch the fields.
 */
struct layout_copy {
	/*
	 * Layout key -> file id: one entry per large file in the tree, so
	 * inline slots rather than a GHashTable, like the seen-inode set
	 * (scan_seen.c). Under `lock`, because the csum workers share it,
	 * unlike that set, which the single consumer owns.
	 */
	struct u128set		donors;
	/*
	 * Whether the table is in use, for layout_copy_wanted() on the csum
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
 * DUPEREMOVE_NO_LAYOUT_COPY kill switch). Before any csum worker starts.
 */
void layout_copy_init(struct layout_copy *lc, bool on);
/* After the csum workers have stopped. The counters stay readable. */
void layout_copy_free(struct layout_copy *lc);

/*
 * Is a file of this size worth keying at all? Asked before the key is built,
 * so a run with the feature off pays one compare.
 */
bool layout_copy_wanted(const struct layout_copy *lc, uint64_t filesize);

/* Offer a freshly hashed file as a donor for the rest of this run. */
void layout_copy_add(struct layout_copy *lc, const unsigned char *key,
		     int64_t fileid);

/* The file a csum worker is about to hash. */
struct layout_copy_file {
	struct scan_writer	*writer;
	struct fiemap		*fiemap;
	uint64_t		filesize;
	int64_t			fileid;
	int			fd;
	/* hash_core_row_flags(): the donor's too, being of the same run and
	 * the same layout. */
	unsigned int		flags;
	/* Whether `fd` is in a read-only subvolume, asked only on a hit. */
	bool			(*readonly_subvol)(const void *ctx, int fd);
	const void		*readonly_subvol_ctx;
	struct pscan_thread	*tprogress;
};

/*
 * Take over an already-hashed file's results when `f` is backed by exactly
 * the same extents (`key`, from fiemap_layout_key()). True when the hashes were
 * copied and there is nothing left to do for this file.
 */
bool layout_copy_try(struct layout_copy *lc, const struct layout_copy_file *f,
		     const unsigned char *key);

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
