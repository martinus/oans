/*
 * layout_copy.c
 *
 * Snapshot-aware scan (#206): copy the hashes of a file with the same extent
 * layout. Moved out of file_scan.c.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */

#include <stdatomic.h>
#include <string.h>

#include <glib.h>

#include "layout_copy.h"
#include "fiemap.h"
#include "hash_core.h"
#include "u128set.h"

/*
 * Hashing N snapshots of a subvolume reads N times the data for nothing,
 * because a snapshot shares the live subvolume's extents. Two files whose
 * fiemaps describe the same records are backed by the same stored bytes, so
 * the second one's digest, extent hashes and block hashes can be copied from
 * the first without reading a byte.
 *
 * The direction of the error is what shapes this: a miss costs one redundant
 * hash, a false hit stores a digest of bytes the file never had. So a hit has
 * to clear three separate bars - fiemap_layout_key() refuses any record whose
 * address it cannot vouch for, the key itself is a 128-bit digest of every
 * record (and, for a compressed file, of which version of which inode it is),
 * and dbfile_layout_matches() then re-checks the donor's stored
 * (loff, poff, len) triples one by one. Nothing here ever normalises or merges
 * records to chase more hits: the same storage described with different record
 * boundaries (see #186) must read as a miss.
 *
 * Donors are only files hashed by *this* run, which is what makes the copied
 * rows safe to reuse: the block size, --skip-zeroes and the rest of the hashing
 * options are then the same by construction, where an older hashfile's rows
 * might have been produced under different ones.
 *
 * The table is in memory, an entry (a key and a file id) per candidate donor.
 * A file with a twin has all its storage shared, so below one read buffer only
 * such a file is a candidate: a tree without snapshots or clones pays nothing
 * for its small files. A larger one is a candidate either way, since what the
 * flag says may be out of date by the time its clone is mapped.
 *
 * The check and the copy are the csum worker's (struct file_done_unit,
 * scan_hash.c).
 */
#define LAYOUT_COPY_UNSHARED_MIN	READ_BUF_LEN

_Static_assert(DIGEST_LEN == sizeof(struct u128),
	       "a layout key is one u128set key");

static inline struct u128 donor_key(const unsigned char *key)
{
	struct u128 k;

	memcpy(&k, key, sizeof(k));
	return k;
}

void layout_copy_init(struct layout_copy *lc, bool on)
{
	*lc = (struct layout_copy){0};
	g_mutex_init(&lc->lock);

	/*
	 * DUPEREMOVE_NO_LAYOUT_COPY (`on` false) is the kill switch a bisect or
	 * an A/B measurement needs: with it set, every file is hashed the old
	 * way and the hashfile must come out byte-identical. The only other
	 * run without it stores no extent hashes (filescan_init()): one without
	 * --hashfile keeps its rows in an in-memory database that this reads
	 * and writes exactly the same way.
	 */
	if (!on)
		return;

	/* An optimisation, not state: on OOM, run on without it. */
	lc->on = u128set_init(&lc->donors, 1024, true);
	lc->donors.lossy = true;
}

void layout_copy_free(struct layout_copy *lc)
{
	lc->on = false;
	u128set_free(&lc->donors);
	g_mutex_clear(&lc->lock);
}

bool layout_copy_on(const struct layout_copy *lc)
{
	return lc->on;
}

bool layout_copy_key(const struct layout_copy *lc, const struct fiemap *fm,
		     uint64_t size, const struct file_version *version,
		     unsigned char *key)
{
	return lc->on &&
	       (size >= LAYOUT_COPY_UNSHARED_MIN || fiemap_all_shared(fm)) &&
	       fiemap_layout_key(fm, size, version, key);
}

void layout_copy_add(struct layout_copy *lc, const unsigned char *key,
		     int64_t fileid)
{
	g_mutex_lock(&lc->lock);
	/* The first donor wins. If the table cannot grow it stops taking
	 * donors (lossy), which costs hashing and nothing else. */
	u128set_add(&lc->donors, donor_key(key), fileid);
	g_mutex_unlock(&lc->lock);
}

int64_t layout_copy_find(struct layout_copy *lc, const unsigned char *key)
{
	int64_t found = 0;

	g_mutex_lock(&lc->lock);
	u128set_find(&lc->donors, donor_key(key), &found);
	g_mutex_unlock(&lc->lock);
	return found;
}

void layout_copy_count(struct layout_copy *lc, uint64_t bytes)
{
	atomic_fetch_add(&lc->copied_files, 1);
	atomic_fetch_add(&lc->copied_bytes, bytes);
}

struct layout_copy_stats layout_copy_get_stats(const struct layout_copy *lc)
{
	return (struct layout_copy_stats){
		.files = atomic_load(&lc->copied_files),
		.bytes = atomic_load(&lc->copied_bytes),
	};
}
