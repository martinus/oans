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
#include "dbfile.h"
#include "dbfile_scan.h"
#include "file_flags.h"
#include "hash_core.h"
#include "progress.h"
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
 * record, and dbfile_layout_matches() then re-checks the donor's stored
 * (loff, poff, len) triples one by one. Nothing here ever normalises or merges
 * records to chase more hits: the same storage described with different record
 * boundaries (see #186) must read as a miss.
 *
 * Donors are only files hashed by *this* run, which is what makes the copied
 * rows safe to reuse: the block size, --skip-zeroes and the rest of the hashing
 * options are then the same by construction, where an older hashfile's rows
 * might have been produced under different ones.
 *
 * Lives entirely in memory, and the entry is small (a key and a file id), but
 * there is one per candidate donor - so only files worth the saving are
 * registered. Below one read buffer, hashing a file is a single I/O and the
 * bookkeeping would cost more than it saves.
 */
#define LAYOUT_COPY_MIN_SIZE	READ_BUF_LEN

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
	 * way and the hashfile must come out byte-identical. Nothing else gates
	 * this - a run without --hashfile keeps its rows in an in-memory
	 * database that this reads and writes exactly the same way.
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

/*
 * A run with the feature off - or a file too small to ever match, since
 * donors are only registered at LAYOUT_COPY_MIN_SIZE and the size is part of
 * the key - pays one compare rather than a hash of the record array.
 */
bool layout_copy_wanted(const struct layout_copy *lc, uint64_t filesize)
{
	return lc->on && filesize >= LAYOUT_COPY_MIN_SIZE;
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

/* The file id registered for `key`, or 0 if none. */
static int64_t layout_donor_find(struct layout_copy *lc,
				 const unsigned char *key)
{
	int64_t found = 0;

	g_mutex_lock(&lc->lock);
	u128set_find(&lc->donors, donor_key(key), &found);
	g_mutex_unlock(&lc->lock);
	return found;
}

struct layout_copy_stats layout_copy_get_stats(const struct layout_copy *lc)
{
	return (struct layout_copy_stats){
		.files = atomic_load(&lc->copied_files),
		.bytes = atomic_load(&lc->copied_bytes),
	};
}

/*
 * Runs before a single byte is read, and everything it needs is already in
 * hand: the csum worker has the fiemap because it hashes per extent, so the
 * miss path costs one key over the record array and one hash-table probe -
 * no extra ioctl, no extra I/O.
 */
struct layout_copy_unit {
	const struct layout_copy_file *f;
	int64_t donor;
	unsigned int flags;
};

/*
 * The re-check and the copy share the writer connection *and* the open
 * transaction, so a donor hashed seconds ago is visible even though nothing
 * has been committed yet - and the two cannot see different states of the
 * donor's rows.
 */
static int layout_copy_check(struct dbhandle *wdb, void *arg)
{
	struct layout_copy_unit *u = arg;

	u->f->tprogress->status = thread_committing;
	return dbfile_layout_matches(wdb, u->donor, u->f->fiemap) > 0 ? 0 : 1;
}

static int layout_copy_work(struct dbhandle *wdb, void *arg)
{
	struct layout_copy_unit *u = arg;

	return dbfile_copy_scanned_file(wdb, u->f->fileid, u->donor, u->flags);
}

bool layout_copy_try(struct layout_copy *lc, const struct layout_copy_file *f,
		     const unsigned char *key)
{
	static const struct scanw_ops ops = { .locked = layout_copy_check,
					      .work = layout_copy_work,
					      .name = "layout-copy" };
	struct layout_copy_unit u = { .f = f,
				      .donor = layout_donor_find(lc, key) };

	if (!u.donor || u.donor == f->fileid)
		return false;

	/* Where the file lives is this file's business, not the donor's. */
	u.flags = FILE_SCAN_CHECKED |
		(f->readonly_subvol(f->readonly_subvol_ctx, f->fd) ?
		 FILE_RO_SUBVOL : 0);

	f->tprogress->status = thread_waiting_lock;
	/* Declined, or the batch is gone: hash it instead. */
	if (scanw_unit(f->writer, &ops, &u))
		return false;

	/*
	 * Credit the file to the run's bytes as well as to its row, as
	 * job_progress() does for bytes read: the listing counted it in the
	 * total, and pscan_finish_file() sees a full row and adds nothing.
	 */
	f->tprogress->total_scanned_bytes += f->filesize;
	f->tprogress->file_scanned_bytes = f->filesize;
	atomic_fetch_add(&lc->copied_files, 1);
	atomic_fetch_add(&lc->copied_bytes, f->filesize);
	/* Not counted as hashed: it took no hash time, and the rate
	 * DUPEREMOVE_SCAN_STATS derives would be skewed (#288). */
	return true;
}
