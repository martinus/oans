#ifndef	__LAYOUT_COPY_H__
#define	__LAYOUT_COPY_H__

/*
 * Snapshot-aware scan (#206): a file whose fiemap describes the same records
 * as a file this run already hashed gets that file's digest, extent hashes and
 * block hashes copied instead of read. See layout_copy.c.
 */

#include <stdbool.h>
#include <stdint.h>

#include "csum.h"

struct fiemap;
struct pscan_thread;
struct scan_writer;

/*
 * Set up the donor table, or leave the feature off (`on` false: the
 * DUPEREMOVE_NO_LAYOUT_COPY kill switch). Before any csum worker starts.
 */
void layout_copy_init(bool on);
/* After the csum workers have stopped. */
void layout_copy_free(void);

/*
 * Is a file of this size worth keying at all? Asked before the key is built,
 * so a run with the feature off pays one compare.
 */
bool layout_copy_wanted(uint64_t filesize);

/* Offer a freshly hashed file as a donor for the rest of this run. */
void layout_copy_add(const unsigned char *key, int64_t fileid);

/* The file a csum worker is about to hash. */
struct layout_copy_file {
	struct scan_writer	*writer;
	struct fiemap		*fiemap;
	uint64_t		filesize;
	int64_t			fileid;
	int			fd;
	/* Whether `fd` is in a read-only subvolume, asked only on a hit. */
	bool			(*readonly_subvol)(int fd);
	struct pscan_thread	*tprogress;
};

/*
 * Take over an already-hashed file's results when `f` is backed by exactly
 * the same extents (`key`, from fiemap_layout_key()). True when the hashes were
 * copied and there is nothing left to do for this file.
 */
bool layout_copy_try(const struct layout_copy_file *f,
		     const unsigned char *key);

/*
 * Files whose hashes were copied, and the bytes not read because of it. Read
 * after the scan, like the skip counters.
 */
void layout_copy_get_stats(uint64_t *files, uint64_t *bytes);

#endif	/* __LAYOUT_COPY_H__ */
