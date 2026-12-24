/*
 * hash_core.c
 *
 * The hashing core: digests of one file from its extent map and its bytes.
 * See hash_core.h. Moved out of file_scan.c.
 *
 * Copyright (C) 2014 SUSE.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * Authors: Mark Fasheh <mfasheh@suse.de>
 */

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "hash_core.h"
#include "csum.h"
#include "fiemap.h"
#include "file_flags.h"

void hash_core_init(struct hash_core *hc, const struct hash_params *p,
		    size_t filesize, struct hash_buffer *buffer,
		    const struct hash_source *src,
		    const struct hash_sink *sink)
{
	*hc = (struct hash_core){
		.p = *p,
		.src = *src,
		.sink = *sink,
		.buffer = buffer,
		.filesize = filesize,
	};
	/* Clean leftovers from another file */
	buffer->dl_offset = 0;
	buffer->dl_len = 0;
}

void hash_core_start(struct hash_core *hc)
{
	running_checksum_init(&hc->file_csum);
}

bool hash_core_alloc_rows(struct hash_core *hc)
{
	struct hash_rows *rows = &hc->rows;
	unsigned int bsize = hc->p.blocksize;

	rows->extents_count = hc->fiemap->fm_mapped_extents;
	rows->extents = calloc(rows->extents_count, sizeof(struct extent_csum));

	/*
	 * Size the block array from the bytes that are actually mapped, not
	 * from filesize: a large sparse file (e.g. `truncate -s 1T`) maps few
	 * or no extents, so sizing by filesize would eagerly allocate hundreds
	 * of MB of block records we will never fill. Holes are skipped in the
	 * scan loop, so they contribute no block hashes. add_block_hash()
	 * grows the array if this estimate is ever short.
	 *
	 * Count the oans blocks each extent *touches*, not fe_length/blocksize:
	 * FIEMAP extents are aligned to the filesystem block size (~4K), not to
	 * oans blocksize (128K by default), so an extent can start and end mid
	 * block and a partially-overlapped block is still read and hashed. Sum
	 * (last block touched - first block touched) so the estimate is a tight
	 * upper bound and add_block_hash() rarely has to grow it. Adjacent extents
	 * sharing a block can over-count, but erring high just wastes a little
	 * memory once, the safe bias here.
	 */
	size_t mapped_blocks = 0;
	for (unsigned int i = 0; i < hc->fiemap->fm_mapped_extents; i++) {
		struct fiemap_extent *e = &hc->fiemap->fm_extents[i];
		uint64_t first = e->fe_logical / bsize;
		uint64_t last = (e->fe_logical + e->fe_length + bsize - 1) / bsize;
		mapped_blocks += last - first;
	}
	size_t max_blocks = hc->filesize / bsize + 1;
	if (mapped_blocks > max_blocks)
		mapped_blocks = max_blocks;

	/*
	 * Never allocate beyond one batch: past that the array is recycled, so
	 * a huge file no longer sizes its staging buffer from its own length
	 * (#161).
	 */
	if (mapped_blocks > hc->p.block_batch_max)
		mapped_blocks = hc->p.block_batch_max;

	rows->blocks_count = mapped_blocks + 1;
	rows->blocks = calloc(rows->blocks_count, sizeof(struct block_csum));

	return rows->extents && rows->blocks;
}

void hash_core_free(struct hash_core *hc)
{
	hash_rows_free(&hc->rows);
}

void hash_rows_free(struct hash_rows *rows)
{
	free(rows->extents);
	free(rows->blocks);
	rows->extents = NULL;
	rows->blocks = NULL;
}

struct hash_rows hash_core_take_rows(struct hash_core *hc)
{
	struct hash_rows rows = hc->rows;

	hc->rows = (struct hash_rows){0};
	return rows;
}

void hash_core_resume(struct hash_core *hc, struct running_checksum *file_csum,
		      struct running_checksum *ext_csum, uint64_t off)
{
	hc->file_csum = *file_csum;
	finish_running_checksum(file_csum, NULL);
	hc->extent_open = ext_csum != NULL;
	if (ext_csum) {
		hc->extent_csum = *ext_csum;
		finish_running_checksum(ext_csum, NULL);
	}
	hc->off = off;
}

void hash_core_finish(struct hash_core *hc, unsigned char *digest)
{
	running_checksum_digest(&hc->file_csum, digest);
}

bool hash_core_inlined(const struct hash_core *hc)
{
	struct fiemap_extent *extent;

	extent = get_extent(hc->fiemap, hc->filesize - 1, NULL);
	return extent && extent->fe_flags & FIEMAP_EXTENT_DATA_INLINE;
}

void hash_rows_blocks_stored(struct hash_rows *rows)
{
	rows->blocks_flushed += rows->blocks_index;
	rows->blocks_index = 0;
}

/*
 * Whether a binary older than FILE_HOLE_EXTENT_CHECKED read the gap before
 * extent i into its digest. The scan skips only whole hash blocks of hole, and
 * only when it reaches one from a data extent or from the start of the file, so
 * a hole after one of those that starts and ends on a block boundary is the
 * case that was always right; any other gap before an extent may have been
 * read. Erring wide costs one rehash.
 */
bool hash_core_hole_read_before(const struct fiemap *fiemap, unsigned int i,
				unsigned int bsize)
{
	const struct fiemap_extent *e = &fiemap->fm_extents[i];
	uint64_t prev_end = 0;
	bool prev_skip = false;

	if (i > 0) {
		const struct fiemap_extent *p = &fiemap->fm_extents[i - 1];

		prev_end = p->fe_logical + p->fe_length;
		prev_skip = p->fe_flags & FIEMAP_SKIP_FLAGS;
	}
	return e->fe_logical > prev_end &&
	       (prev_skip || prev_end % bsize || e->fe_logical % bsize);
}

/* Check if the block starting at buf is full of zeroes */
static inline int is_block_zeroed(void *buf, unsigned int bsize)
{
	return buf && ((char *)buf)[0] == 0 && !memcmp(buf, buf + 1, bsize - 1);
}

/*
 * Ensure *arr can hold at least `index + 1` elements of `elem_size`. The
 * counts in hash_core_alloc_rows() are estimates; when one falls short we grow
 * geometrically (double) rather than by one element at a time, so a run of
 * short estimates costs O(log n) reallocs instead of O(n) reallocs / O(n^2)
 * copying on a fragmented file.
 */
static int ensure_hash_capacity(void **arr, unsigned int *count,
				unsigned int index, size_t elem_size)
{
	void *retp;
	unsigned int newcount;

	if (index < *count)
		return 0;

	newcount = *count ? *count * 2 : 4;
	retp = realloc(*arr, elem_size * newcount);
	if (!retp)
		return -ENOMEM;
	*arr = retp;
	*count = newcount;
	return 0;
}

static int add_block_hash(struct hash_core *hc,
			  uint64_t loff, unsigned char *digest)
{
	struct hash_rows *rows = &hc->rows;
	int ret;

	/*
	 * Full batch: drain it before adding, so the array never grows past
	 * block_batch_max no matter how large the file is (#161).
	 */
	if (rows->blocks_index >= hc->p.block_batch_max) {
		ret = hc->sink.blocks(hc->sink.arg, rows->blocks,
				      rows->blocks_index);
		if (ret)
			return ret;
		hash_rows_blocks_stored(rows);
	}

	ret = ensure_hash_capacity((void **)&rows->blocks,
				   &rows->blocks_count,
				   rows->blocks_index,
				   sizeof(struct block_csum));
	if (ret)
		return ret;

	rows->blocks[rows->blocks_index].loff = loff;
	memcpy(rows->blocks[rows->blocks_index].digest, digest, DIGEST_LEN);
	rows->blocks_index++;
	return 0;
}

/*
 * True if nothing in [start, start + len) is backed by data: every byte of it
 * lies in a hole or in an extent with FIEMAP_SKIP_FLAGS (preallocated or
 * inline), and at least one such extent overlaps it. That area reads back as
 * zeroes, so the caller may fake it instead of reading it.
 *
 * It must be the *whole* area (#273). This used to answer true as soon as any
 * extent it reached was preallocated, and on a hole it took the next extent
 * without checking that it starts inside the area at all - so a buffer of real
 * data followed by a preallocated tail was hashed as zeroes, and two different
 * files got one digest.
 *
 * `cursor` is the caller's get_extent() resume hint (see fiemap.c). The scan
 * queries strictly increasing offsets, so without a hint every call rescans the
 * extent array from index 0 - quadratic in the extent count. On a heavily
 * fragmented file (65k extents in 1 GiB is ordinary for btrfs CoW, and dedupe
 * itself fragments) that dominated the scan at ~49% of CPU. Only the lookup at
 * `start` is written back: that is the offset the caller asks about next, and
 * a hint pointing further ahead would be stale for it.
 */
static bool is_area_ignored(struct fiemap *fiemap, size_t start, size_t len,
			    unsigned int *cursor)
{
	size_t end = start + len;
	unsigned int cur = cursor ? *cursor : 0;
	bool first = true, skipped = false;

	while (start < end) {
		struct fiemap_extent *e = get_extent(fiemap, start, &cur);

		if (first && cursor)
			*cursor = cur;
		first = false;

		/* The rest of the area is a hole. */
		if (!e || e->fe_logical >= end)
			break;

		if (!(e->fe_flags & FIEMAP_SKIP_FLAGS))
			return false;

		skipped = true;
		start = e->fe_logical + e->fe_length;
	}

	return skipped;
}

/*
 * Holes (unmapped regions) are not reported by FIEMAP, so get_extent() returns
 * the next mapped extent for an offset inside a hole, or NULL past the last
 * extent (a trailing hole). Reading and hashing a large hole (e.g. the 1 TiB of
 * zeroes behind `truncate -s 1T`) is pure waste, so we skip whole blocks that
 * are entirely holes. We work in blocks, aligned to the file start, so block
 * boundaries - and therefore block hashes - stay identical to a plain read; a
 * block that only partially overlaps a hole is still read (its hole bytes come
 * back as zeroes) and hashed normally.
 */

/*
 * True if the block [off, off + bsize) maps no data: `e`, the result of
 * get_extent(fiemap, off, ...), is either NULL (off is past the last extent, a
 * trailing hole) or a mapped extent that starts beyond this block.
 */
static inline bool block_is_hole(const struct fiemap_extent *e, size_t off,
				 unsigned int bsize)
{
	return !e || e->fe_logical >= off + bsize;
}

/*
 * If the block at hc->off is entirely a hole, return the length of the
 * block-aligned run of all-hole blocks starting there; otherwise 0.
 */
static size_t hole_run_length(struct hash_core *hc)
{
	unsigned int bsize = hc->p.blocksize;
	struct fiemap_extent *e = get_extent(hc->fiemap, hc->off,
					     &hc->extent_cursor);

	if (!block_is_hole(e, hc->off, bsize))
		return 0;			/* block holds some data */

	/*
	 * A trailing hole (no extent follows) runs to EOF, which need not be
	 * block-aligned. Flooring here would leave the final partial block
	 * unconsumed: nothing can read it (it maps no data, so fill_buffer caps
	 * the read at zero bytes), the loop would exit with off < filesize, and
	 * the caller would report the file as "changed while hashing" and skip
	 * it - permanently, on every run (#152). Only an *interior* hole floors,
	 * so that the block holding the first data byte is read whole.
	 */
	if (!e)
		return hc->filesize - hc->off;

	/* Stop at the block that first contains data (floor to block size). */
	return (e->fe_logical / bsize) * bsize - hc->off;
}

/*
 * First block-aligned offset at or after `from` whose block is entirely a hole
 * (or filesize if none before EOF). fill_buffer() caps reads here so a buffer
 * never pulls in a full hole-block; sub-block hole tails before it are still
 * read (as zeroes) so blocks stay aligned to the file start.
 */
static size_t next_hole_block(struct hash_core *hc, size_t from)
{
	unsigned int bsize = hc->p.blocksize;
	unsigned int cur = hc->extent_cursor;
	size_t b = from;

	for (;;) {
		struct fiemap_extent *e = get_extent(hc->fiemap, b, &cur);

		if (block_is_hole(e, b, bsize))
			return b;		/* block [b, b+blocksize) is all hole */

		/* Skip past this extent's data, up to the next block boundary. */
		b = e->fe_logical + e->fe_length;
		b = ((b + bsize - 1) / bsize) * bsize;
		if (b >= hc->filesize)
			return hc->filesize;
	}
}

static int process_block(struct hash_core *hc, char *buf, unsigned int bsize,
			 size_t file_off)
{
	unsigned char digest[DIGEST_LEN];
	checksum_block(buf, bsize, digest);
	return add_block_hash(hc, file_off, digest);
}

/*
 * Processes entire blocks from buffer.
 * Partial blocks are ignored: the buffer needs to be refilled.
 * Sets *done to the total of bytes processed; returns 0 or the error.
 */
static int process_blocks(struct hash_core *hc, size_t *done)
{
	struct hash_buffer *buffer = hc->buffer;
	unsigned int bsize = hc->p.blocksize;
	int ret = 0;
	unsigned int nb_blocks = buffer->dl_len / bsize;
	size_t curr_file_off = hc->off;

	/* We do not actually need to process the blocks */
	if (!hc->p.block_hashes || buffer->faked) {
		*done = buffer->dl_len;
		return 0;
	}

	for (unsigned int i = 0; i < nb_blocks; i++) {
		if (!is_area_ignored(hc->fiemap, curr_file_off, bsize,
				     &hc->extent_cursor) &&
		    !(hc->p.skip_zeroes &&
		      is_block_zeroed(buffer->buf + i * bsize, bsize))) {
			ret = process_block(hc, buffer->buf + i * bsize,
					    bsize, curr_file_off);
			if (ret)
				return ret;
		}

		curr_file_off += bsize;
	}

	*done = (size_t)nb_blocks * bsize;
	return 0;
}

static int store_extent(struct hash_core *hc, struct fiemap_extent *extent)
{
	struct hash_rows *rows = &hc->rows;
	int ret = ensure_hash_capacity((void **)&rows->extents,
				       &rows->extents_count,
				       rows->extents_index,
				       sizeof(struct extent_csum));
	if (ret)
		return ret;

	if (extent->fe_flags & FIEMAP_SKIP_FLAGS) {
		rows->extents[rows->extents_index].len = 0;
	} else {
		rows->extents[rows->extents_index].loff = extent->fe_logical;
		rows->extents[rows->extents_index].poff = extent->fe_physical;
		rows->extents[rows->extents_index].len  = extent->fe_length;
		running_checksum_digest(&hc->extent_csum, rows->extents[rows->extents_index].digest);
		hc->extent_open = false;
	}
	rows->extents_index++;

	return 0;
}

static int process_extents(struct hash_core *hc, size_t bytes)
{
	/* Local variables to not overwrite the context etc */
	size_t file_off = hc->off;
	size_t buf_off = 0;

	int ret;
	struct fiemap_extent *extent;
	size_t ext_end_off;
	size_t to_add;

	while (file_off < hc->off + bytes) {
		extent = get_extent(hc->fiemap, file_off, &hc->extent_cursor);
		if (!extent) {
			/*
			 * No extent covers file_off, and get_extent() returns
			 * the next extent for a hole, so this means file_off is
			 * past the last mapped extent: a trailing hole in a
			 * sparse file (FIEMAP does not report holes). There is
			 * no more data to checksum here - the last real extent
			 * was already stored below - so stop cleanly instead of
			 * aborting the whole file's scan.
			 */
			hc->extent_open = false;
			return 0;
		}

		/*
		 * file_off is in a hole and get_extent() handed back the next
		 * extent. The buffer holds the hole as zeroes - a hole that does
		 * not fill whole blocks is read, see hole_run_length() - and
		 * those are no part of the extent: its row says it starts at
		 * fe_logical and runs fe_length. Hashing them in gave the same
		 * extent a different digest behind every hole size, and the
		 * extent pass never matched it (#315). Step over the gap.
		 */
		if (file_off < extent->fe_logical && !hc->p.old_hole_digests) {
			size_t gap = extent->fe_logical - file_off;

			if (gap > bytes - buf_off)
				gap = bytes - buf_off;
			buf_off += gap;
			file_off += gap;
			continue;
		}

		ext_end_off = extent->fe_logical + extent->fe_length;

		if (ext_end_off > hc->off + bytes)
			/* Extent ends after our buffer */
			to_add = bytes - buf_off;
		else
			to_add = ext_end_off - file_off;

		if (!(extent->fe_flags & FIEMAP_SKIP_FLAGS)) {
			if (!hc->extent_open) {
				running_checksum_init(&hc->extent_csum);
				hc->extent_open = true;
			}

			add_to_running_checksum(&hc->extent_csum, (unsigned char*)hc->buffer->buf + buf_off, to_add);
		}

		assert(file_off + to_add <= hc->off + bytes);

		buf_off += to_add;
		file_off += to_add;

		/*
		 * ext_end_off may be 4k-aligned:
		 * Unless FIEMAP_EXTENT_NOT_ALIGNED is returned,
		 * fe_logical, fe_physical, and fe_length will be aligned
		 * to the block size of the file system.
		 * So the extent holding EOF may end past the filesize. For it,
		 * add the part that will never be read. That extent need not be
		 * FIEMAP_EXTENT_LAST: a preallocated extent past EOF
		 * (fallocate -n) follows it, and keying this on LAST lost the
		 * data extent's row (#314). Only when the extent actually runs
		 * past EOF though - one that ends before filesize (a file with a
		 * trailing hole) must not underflow dummy, or the store below
		 * would never fire and the extent would be lost.
		 */
		size_t dummy = 0;
		if (ext_end_off > hc->filesize)
			dummy = ext_end_off - hc->filesize;
		if (file_off + dummy == ext_end_off) {
			ret = store_extent(hc, extent);
			if (ret)
				return ret;
		}
	}
	return 0;
}

/*
 * Try to fill the buffer with more data from the file
 * Unprocessed data could live in the buffer: in this case,
 * we avoid re-reading that data and, instead, move it at the beginning
 * of the buffer and (try to) fill whatever space is left.
 * Returns 1 on success, 0 when EOF is reached, negative int on error.
 */
static int fill_buffer(struct hash_core *hc)
{
	struct hash_buffer *buffer = hc->buffer;
	ssize_t ret;
	/*
	 * A whole number of blocks, so the offset after a faked buffer stays
	 * on the block grid: -b need not divide the 1 MiB buffer (96K does
	 * not), and a block hashed at an offset a plain read would not use
	 * matches no other file's.
	 */
	size_t fake = buffer->size - buffer->size % hc->p.blocksize;

	/*
	 * The entire buffer could be ignored. Let's fast forward
	 * and mark the buffer as faked
	 */
	if (is_area_ignored(hc->fiemap, hc->off, fake,
			    &hc->extent_cursor)
			&& hc->off + fake <= hc->filesize) {
		memset(buffer->buf, 0, fake);
		buffer->dl_len = fake;
		buffer->dl_offset = 0;
		buffer->faked = true;

		if (hc->filesize <= hc->off + fake)
			return 0; /* Simulate EOF */
		return 1;
	}

	/* Move leftovers back at the begining of the buffer */
	if (buffer->dl_len != 0)
		memmove(buffer->buf, buffer->buf + buffer->dl_offset, buffer->dl_len);
	buffer->dl_offset = 0;

	buffer->faked = false;

	/*
	 * The scan loop skips whole-hole blocks before calling us, so the block
	 * at hc->off holds data. Cache the offset of the next all-hole block
	 * and cap the read there, so the buffer never reads a full hole-block
	 * (which would hash its zeroes and defeat the skip). read_cap is
	 * recomputed once per run, when off catches up to the previous cap.
	 */
	if (hc->off >= hc->read_cap)
		hc->read_cap = next_hole_block(hc, hc->off);

	size_t pos = hc->off + buffer->dl_len;

	/*
	 * The scan loop skips all-hole blocks before calling us, so off's block
	 * holds data and the cap sits past off and past anything we already
	 * buffered. If that contract were ever broken the unsigned clamp below
	 * would underflow and read across a hole, so pin it.
	 */
	assert(pos <= hc->read_cap);

	size_t want = buffer->size - buffer->dl_len;
	if (want > hc->read_cap - pos)
		want = hc->read_cap - pos;

	if (want > 0) {
		ret = hc->src.read(hc->src.arg, buffer->buf + buffer->dl_len,
				   want, pos);
		if (ret < 0)
			return ret;
		if (ret == 0)
			return 0; /* file shrank since we stat()ed it */
		buffer->dl_len += ret;
		pos += ret;
	}

	/* We must never overflow */
	assert(buffer->dl_offset + buffer->dl_len <= buffer->size);

	/*
	 * Real EOF, or just the end of this mapped run: in the latter case a
	 * hole follows and the scan loop will skip it, so hand back what we have
	 * (dl_len > 0) rather than signalling EOF.
	 */
	if (pos >= hc->filesize)
		return 0;
	return buffer->dl_len;
}

/*
 * Main loop:
 * - grab some data into the buffer
 * - try to process as must entire blocks as possible
 * - consume that amount of bytes for the file csum
 * - consume that amount of bytes for the extents
 * loop again until the read returns 0 or
 * until we reach the expected EOF, based on the expected filesize
 */
enum hash_result hash_core_run(struct hash_core *hc)
{
	struct hash_buffer *buffer = hc->buffer;
	bool eof_reached = false;
	int ret;

	while (hc->off < hc->filesize) {
		/* In the buffer, how much bytes are processed as blocks
		 * Extents processing and file processing will not consumme
		 * more than that amount of bytes
		 */
		size_t bytes_processed = 0;

		/*
		 * Skip runs of all-hole blocks without reading or hashing them
		 * (#87). Rather than fold the hole's zero bytes into the file
		 * checksum (the whole point is not to touch them), fold a cheap
		 * (offset, length) descriptor so two files with identical data
		 * but different sparse layout still produce different digests.
		 * (Preallocated UNWRITTEN/INLINE extents deliberately keep the
		 * older faked-zeroes path in fill_buffer instead; unifying the
		 * two would change preallocated files' digests for no gain here.)
		 */
		size_t hole_length = hole_run_length(hc);
		if (hole_length) {
			uint64_t desc[2] = { hc->off, hole_length };
			add_to_running_checksum(&hc->file_csum,
						(unsigned char *)desc, sizeof(desc));
			hc->off += hole_length;
			if (hc->sink.progress)
				hc->sink.progress(hc->sink.arg, hole_length);
			continue;
		}

		ret = fill_buffer(hc);
		if (ret < 0) {
			hc->error = errno;
			return HASH_READ_FAILED;
		}

		if (ret == 0)
			eof_reached = true;

		if (process_blocks(hc, &bytes_processed))
			return HASH_BLOCKS_FAILED;

		if (hc->sink.progress)
			hc->sink.progress(hc->sink.arg, bytes_processed);

		/* Process the last partial block; preallocated or skipped as
		 * zeroes, it gets no row, like a whole one in process_blocks() */
		if (eof_reached && bytes_processed < buffer->dl_len) {
			size_t left = buffer->dl_len - bytes_processed;

			if (!is_area_ignored(hc->fiemap,
					     hc->off + bytes_processed, left,
					     &hc->extent_cursor) &&
			    !(hc->p.skip_zeroes &&
			      is_block_zeroed(buffer->buf + bytes_processed,
					      left)) &&
			    process_block(hc, buffer->buf + bytes_processed,
					  left, hc->off + bytes_processed))
				return HASH_LAST_BLOCK_FAILED;

			bytes_processed += left;
		}

		add_to_running_checksum(&hc->file_csum, (unsigned char*)(buffer->buf), bytes_processed);

		if (hc->p.extent_hashes) {
			if (process_extents(hc, bytes_processed))
				break;
		}

		buffer->dl_offset = bytes_processed;
		buffer->dl_len -= bytes_processed;

		/* Ack the processed data and move the current offset accordingly */
		hc->off += bytes_processed;

		if (eof_reached)
			/* File may have change */
			break;

		if (hc->sink.pass && hc->sink.pass(hc->sink.arg, hc))
			return HASH_STOPPED;
	}
	return HASH_DONE;
}

int hash_core_save(struct hash_core *hc, void *file_state, void *ext_state,
		   size_t len, struct hash_extent_state *ext)
{
	int ret;

	*ext = (struct hash_extent_state){0};
	ret = running_checksum_save(&hc->file_csum, file_state, len);
	if (ret)
		return ret;

	if (hc->extent_open) {
		struct fiemap_extent *e = get_extent(hc->fiemap, hc->off,
						     &hc->extent_cursor);

		if (!e)
			return -EINVAL;
		ret = running_checksum_save(&hc->extent_csum, ext_state, len);
		if (ret)
			return ret;
		ext->loff = e->fe_logical;
		ext->len = e->fe_length;
		ext->saved = true;
	}
	return 0;
}
