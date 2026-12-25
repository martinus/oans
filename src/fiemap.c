/*
 * fiemap.c
 *
 * Abstract and add helpers to the fiemap ioctl.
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

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/fs.h>

#include "csum.h"
#include "debug.h"
#include "dedupe_io.h"
#include "fiemap.h"
#include "file_flags.h"
#include "test_hooks.h"
#include "util.h"

/*
 * Empty fiemap ioctl to count the extents overlapping [start, start+length)
 * into *count. Pass start=0, length=~0ULL for the whole file. 0, or -1 with
 * errno set: a failure is not a count of 0, which would make a map cut short
 * read as complete, or an unflushed file as flushed (FIEMAP_FLAG_SYNC).
 */
static int count_extents(const struct dedupe_io_ops *io, int fd,
			 uint64_t start, uint64_t length, uint32_t flags,
			 unsigned int *count)
{
	struct fiemap fiemap = {0,};

	fiemap.fm_start = start;
	fiemap.fm_length = length;
	fiemap.fm_flags = flags;

	if (io->ioctl(fd, FS_IOC_FIEMAP, &fiemap) < 0)
		return -1;

	*count = fiemap.fm_mapped_extents;
	return 0;
}

unsigned int fiemap_count_extents(int fd, uint64_t start, uint64_t length)
{
	unsigned int count;

	if (count_extents(&dedupe_io_sys, fd, start, length, 0, &count)) {
		eprintf("fiemap_count_extents: %s\n", strerror(errno));
		return 0;
	}
	return count;
}

/*
 * Find the first extent whose range reaches loff (i.e. ends at or after it).
 *
 * `index` is an optional in/out resume cursor. Extents are sorted by logical
 * offset, so a caller that queries monotonically increasing offsets (the scan
 * of one file) can pass the previous result's index to avoid rescanning from 0
 * every call, turning an O(extents^2) walk into O(extents). Starting at the
 * hint is safe whenever the previous extent ends at or before loff (so no
 * earlier extent could be the answer); that also covers loff landing in the
 * hole just before the pointed extent - the case where the scan resumes right
 * after skipping a hole. A stale hint pointing past loff fails the test and
 * falls back to a full scan. Either way the answer is identical to scanning
 * from 0.
 */
struct fiemap_extent *get_extent(struct fiemap *fiemap, size_t loff,
				 unsigned int *index)
{
	struct fiemap_extent *extent;
	size_t ext_end_off;
	unsigned int start = 0;

	if (index && *index < fiemap->fm_mapped_extents &&
	    (*index == 0 ||
	     fiemap->fm_extents[*index - 1].fe_logical +
	     fiemap->fm_extents[*index - 1].fe_length <= loff))
		start = *index;

	for (unsigned int i = start; i < fiemap->fm_mapped_extents; i++) {
		extent = &fiemap->fm_extents[i];
		ext_end_off = extent->fe_logical + extent->fe_length - 1;
		if (ext_end_off < loff)
			continue;

		if (index)
			*index = i;

		return extent;
	}
	return NULL;
}

/*
 * Does a map that was given `count` slots provably hold every record of
 * [start, start+length)? The kernel stops copying when the slots run out, and a
 * full buffer then looks exactly like a range with that many extents: the file
 * gained some between the count pass and this one. Readers take running out of
 * records for a hole, so two maps cut off at the same index would compare their
 * unknown tails as matching holes (fiemap_maps_share()).
 *
 * False means "cannot tell from the records": the buffer is full, the last
 * record is not the file's last, and it ends before the range does. The caller
 * then asks the kernel about the remainder.
 */
static bool fiemap_map_complete(const struct fiemap *fm, unsigned int count,
				uint64_t start, uint64_t length)
{
	const struct fiemap_extent *last;
	uint64_t end = length > UINT64_MAX - start ? UINT64_MAX : start + length;

	if (fm->fm_mapped_extents > count)
		return false;	/* no slots: the kernel only counted (#288) */
	if (fm->fm_mapped_extents < count || count == 0)
		return true;	/* slots to spare, so the kernel ran out first */

	last = &fm->fm_extents[count - 1];
	return (last->fe_flags & FIEMAP_EXTENT_LAST) ||
	       last->fe_logical + last->fe_length >= end;
}

/* 1 if records are missing, 0 if the map is whole, -1 (errno) if the kernel
 * would not say: a tail nobody could ask about is not a tail without extents. */
static int fiemap_map_truncated(const struct dedupe_io_ops *io, int fd,
				const struct fiemap *fm,
				unsigned int count, uint64_t start,
				uint64_t length)
{
	const struct fiemap_extent *last;
	unsigned int rest;
	uint64_t from, end;

	if (fiemap_map_complete(fm, count, start, length))
		return 0;
	if (fm->fm_mapped_extents > count)
		return 1;

	last = &fm->fm_extents[count - 1];
	from = last->fe_logical + last->fe_length;
	end = length > UINT64_MAX - start ? UINT64_MAX : start + length;
	if (count_extents(io, fd, from, end - from, 0, &rest))
		return -1;
	return rest > 0;
}

/*
 * Tries fiemap_map() makes before it calls the file changed. Each one doubles
 * the slots, so the last has 8x what the count said.
 */
#define FIEMAP_MAP_TRIES	4

/*
 * Map `count` extents of [start, start+length) into a freshly allocated fiemap.
 * `count` normally comes from a preceding count_extents() pass. Returns NULL
 * with errno set, printing nothing: the caller knows which file it was. That is
 * on allocation or ioctl error, and when the file keeps gaining extents
 * faster than the retries grow the buffer: a map that cannot vouch for its
 * tail is no map at all, and errno says EAGAIN so that the scan can tell that
 * case from an error and count the file as changed.
 *
 * The count is only a lower bound, so a retry does not count again. btrfs
 * counts without its shared check (`fi_extents_max == 0` in
 * fs/btrfs/fiemap.c), and two physically adjacent extents only one of which
 * is shared then merge into one record when counting and stay two when
 * mapping. A deduplicated file is that layout, and a recount comes back
 * exactly as short: a 50 GiB VM image was skipped as changed on every run.
 *
 * DUPEREMOVE_FIEMAP_UNSTABLE makes every map read as one the file outran: a
 * file that changes twice between two ioctls cannot be arranged from a test.
 */
static struct fiemap *fiemap_map(const struct dedupe_io_ops *io, int fd,
				 uint64_t start, uint64_t length,
				 unsigned int count)
{
	struct fiemap *fiemap;
	unsigned int next;
	int truncated, err;

	for (int attempt = 0; attempt < FIEMAP_MAP_TRIES; attempt++) {
		/*
		 * The structure must be large enough to fit one struct fiemap
		 * plus $count struct fiemap_extent. We over-allocate a pointer
		 * per extent to match historical behaviour; it is harmless. See
		 * https://www.kernel.org/doc/Documentation/filesystems/fiemap.txt
		 */
		fiemap = calloc(1, sizeof(struct fiemap) +
				count * (sizeof(struct fiemap_extent) +
				sizeof(struct fiemap_extent *)));
		if (!fiemap)
			return NULL;

		fiemap->fm_start = start;
		fiemap->fm_length = length;
		fiemap->fm_extent_count = count;

		truncated = -1;
		if (io->ioctl(fd, FS_IOC_FIEMAP, fiemap) == 0)
			truncated = fiemap_map_truncated(io, fd, fiemap, count,
							 start, length);
		if (truncated < 0) {
			err = errno;
			free(fiemap);
			errno = err;
			return NULL;
		}
		if (!truncated && !test_hook(HOOK_FIEMAP_UNSTABLE))
			return fiemap;

		/* With no slots the kernel reported its count instead (#288). */
		next = 2 * (fiemap->fm_mapped_extents > count ?
			    fiemap->fm_mapped_extents : count);
		dprintf("fiemap: %u slots did not hold the whole map, "
			"trying %u\n", count, next);
		free(fiemap);
		count = next;
	}
	errno = EAGAIN;
	return NULL;
}

/*
 * FIEMAP_FLAG_SYNC on the counting call: the scan decides from this map which
 * bytes it may skip reading, so the map must describe data, not writeback in
 * progress. Data written but not yet flushed can sit over an UNWRITTEN extent:
 * XFS converts delalloc to unwritten before the write, and to written only
 * when the I/O completes, and a write into a preallocated range stays
 * unwritten until it is flushed. Mapped then, that data was faked as zeroes
 * and the file stored a digest of bytes it never held. The flush makes the
 * kernel finish all of that first, and costs nothing on a clean file.
 */
static struct fiemap *map_whole_file(const struct dedupe_io_ops *io, int fd)
{
	unsigned int count;

	if (count_extents(io, fd, 0, ~0ULL, FIEMAP_FLAG_SYNC, &count))
		return NULL;
	return fiemap_map(io, fd, 0, ~0ULL, count);
}

struct fiemap *do_fiemap(int fd)
{
	return map_whole_file(&dedupe_io_sys, fd);
}

/*
 * Like do_fiemap() but only maps the [start, start+length) byte range. The
 * dedupe phase only needs the extent(s) at one offset, so this avoids
 * enumerating the whole (possibly huge/fragmented) file's extent map. A range
 * that is all hole gets an empty map, without a second ioctl.
 */
struct fiemap *do_fiemap_range(const struct dedupe_io_ops *io, int fd,
			       uint64_t start, uint64_t length)
{
	struct fiemap *fm = NULL;
	unsigned int count;
	int err = count_extents(io, fd, start, length, 0, &count);

	if (!err && count == 0)
		return calloc(1, sizeof(struct fiemap));	/* a hole */
	if (!err)
		fm = fiemap_map(io, fd, start, length, count);
	if (!fm)
		eprintf("fiemap: %s\n", strerror(errno));
	return fm;
}

/* Extents whose fe_physical is not a real, stable on-disk location. */
#define FIEMAP_NO_PHYS (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC | \
			FIEMAP_EXTENT_DATA_INLINE)

/*
 * Where offset `off` of a file, inside record `e`, is stored.
 *
 * An uncompressed record's address goes with the offset into it, so equal
 * answers are the same bytes on disk.
 *
 * A compressed one's (ENCODED) names the stored extent as a whole and must
 * never get an offset added. Which part of the extent a record refers to is
 * not known, and need not be: a reference to any part keeps all of the extent
 * on disk, so moving one file from its part to the other's frees nothing.
 */
static uint64_t address_at(const struct fiemap_extent *e, uint64_t off)
{
	if (e->fe_flags & FIEMAP_EXTENT_ENCODED)
		return e->fe_physical;
	return e->fe_physical + (off - e->fe_logical);
}

/*
 * The disk address of [start, start+length), for the hashfile's rows: two
 * ranges of one length with the same address are the same storage.
 *
 * The dedupe rescan only needs the first record, so unlike do_fiemap_range()
 * this issues a single ioctl (no separate count pass) into a one-extent buffer.
 * Returns 0 and stores the address in *poff, or 0 there when one address does
 * not describe the range: it lies in several records, or in one without a real
 * address. -1 on ioctl error or when the range maps no extents (a hole).
 */
int fiemap_range_poff(const struct dedupe_io_ops *io, int fd,
		      uint64_t start, uint64_t length, uint64_t *poff)
{
	struct {
		struct fiemap		fiemap;
		struct fiemap_extent	extent;
	} buf = {0,};
	const struct fiemap_extent *e = &buf.fiemap.fm_extents[0];

	buf.fiemap.fm_start = start;
	buf.fiemap.fm_length = length;
	buf.fiemap.fm_extent_count = 1;

	if (io->ioctl(fd, FS_IOC_FIEMAP, &buf.fiemap) < 0) {
		eprintf("fiemap_range_poff: %s\n", strerror(errno));
		return -1;
	}

	if (buf.fiemap.fm_mapped_extents == 0)
		return -1;

	*poff = 0;
	if ((e->fe_flags & FIEMAP_NO_PHYS) || e->fe_logical > start ||
	    e->fe_logical + e->fe_length < start + length)
		return 0;
	*poff = address_at(e, start);
	return 0;
}

/* The part of record `e` inside [off, off + len), relative to `off`. False when
 * there is none. */
static bool record_in_range(const struct fiemap_extent *e, uint64_t off,
			    uint64_t len, struct range *r)
{
	uint64_t end = e->fe_logical + e->fe_length;

	if (end <= off || e->fe_logical >= off + len)
		return false;
	r->start = e->fe_logical > off ? e->fe_logical - off : 0;
	r->end = end - off < len ? end - off : len;
	return true;
}

int fiemap_count_shared(const struct dedupe_io_ops *io, int fd,
			size_t start_off, size_t end_off, uint64_t *shared)
{
	_cleanup_(freep) struct fiemap *fiemap = NULL;

	abort_on(start_off >= end_off);

	*shared = 0;
	fiemap = do_fiemap_range(io, fd, start_off, end_off - start_off);
	if (!fiemap)
		return 0;

	for (unsigned int i = 0; i < fiemap->fm_mapped_extents; i++) {
		const struct fiemap_extent *e = &fiemap->fm_extents[i];
		struct range r;

		if ((e->fe_flags & FIEMAP_EXTENT_SHARED) &&
		    !(e->fe_flags & FIEMAP_EXTENT_DELALLOC) &&
		    record_in_range(e, start_off, end_off - start_off, &r))
			*shared += r.end - r.start;
	}
	return 0;
}

/*
 * Unallocated bytes at `off`: fiemap omits holes, so a gap before the record -
 * or having run out of records - is one. `rest` is what remains of the range;
 * a map may hold records past it.
 */
static uint64_t gap_at(const struct fiemap_extent *e, uint64_t off, uint64_t rest)
{
	if (!e || e->fe_logical > off + rest)
		return rest;
	return e->fe_logical > off ? e->fe_logical - off : 0;
}

/* The first record from *i on that ends after `off`, NULL when none does. */
static const struct fiemap_extent *record_from(const struct fiemap *fm,
					       unsigned int *i, uint64_t off)
{
	for (; *i < fm->fm_mapped_extents; ++*i) {
		const struct fiemap_extent *e = &fm->fm_extents[*i];

		if (e->fe_logical + e->fe_length > off)
			return e;
	}
	return NULL;
}

/* Whether offset `a_off` of a file, inside record `a`, and `b_off` inside `b`
 * are on the same storage. */
static bool same_storage(const struct fiemap_extent *a, uint64_t a_off,
			 const struct fiemap_extent *b, uint64_t b_off)
{
	/* An address means another thing for each kind. */
	if ((a->fe_flags ^ b->fe_flags) & FIEMAP_EXTENT_ENCODED)
		return false;
	return !((a->fe_flags | b->fe_flags) & FIEMAP_NO_PHYS) &&
	       address_at(a, a_off) == address_at(b, b_off);
}

/*
 * Are the two ranges already on the same stored extents, so that deduping the
 * destination against the target would free nothing?
 *
 * `len` must already be what the kernel would actually dedupe (see
 * dedupe_shareable_len()); see fiemap.h.
 *
 * This walks the range, each map at its own pace, instead of comparing extent
 * records one for one: the same storage gets described with different record
 * boundaries in each file, and treating that as "not shared" resubmits the
 * whole file to the kernel on every run (#186, #471). Holes count as shared
 * when both sides have one.
 */
bool fiemap_maps_share(const struct fiemap *tgt, uint64_t tgt_off,
		       const struct fiemap *dm, uint64_t dest_off,
		       uint64_t len)
{
	unsigned int i = 0, j = 0;
	uint64_t pos = 0;	/* bytes of the range proven shared so far */

	if (len == 0 || !tgt || !dm)
		return false;

	while (pos < len) {
		uint64_t a = tgt_off + pos, b = dest_off + pos;
		const struct fiemap_extent *ea = record_from(tgt, &i, a);
		const struct fiemap_extent *eb = record_from(dm, &j, b);
		uint64_t ha = gap_at(ea, a, len - pos);
		uint64_t hb = gap_at(eb, b, len - pos);

		if (ha || hb) {
			/* A hole facing data is a real difference. */
			if (ha != hb)
				return false;
			pos += ha;
			continue;
		}
		if (!same_storage(ea, a, eb, b))
			return false;
		pos += MIN(ea->fe_logical + ea->fe_length - a,
			   eb->fe_logical + eb->fe_length - b);
	}
	return true;
}

uint64_t fiemap_inline_head(const struct fiemap *fm, uint64_t off, uint64_t len,
			    unsigned int bs)
{
	const struct fiemap_extent *e;
	unsigned int i = 0;
	struct range r;

	e = fm ? record_from(fm, &i, off) : NULL;
	if (!e || !(e->fe_flags & FIEMAP_EXTENT_DATA_INLINE) ||
	    !record_in_range(e, off, len, &r) || r.start)
		return 0;
	r.end += bs - 1;
	r.end -= r.end % bs;
	return MIN(r.end, len);
}

/*
 * A compressed extent has one address, whichever part of it a record refers
 * to, so its bytes get addresses of their own: 128 KiB (btrfs's limit for one)
 * for each 4 KiB block it could start at, and a bit no disk address has.
 */
#define ENCODED_ADDR	(1ULL << 63)
#define ENCODED_SLOT	(128ULL * 1024)

void fiemap_storage(const struct fiemap *fm, uint64_t off, uint64_t len,
		    GArray *out)
{
	for (unsigned int i = 0; fm && i < fm->fm_mapped_extents; i++) {
		const struct fiemap_extent *e = &fm->fm_extents[i];
		struct storage_piece p;
		struct range r;

		/* Not on disk yet, or in the metadata: nothing to free. */
		if ((e->fe_flags & FIEMAP_NO_PHYS) ||
		    !record_in_range(e, off, len, &r))
			continue;

		p.off = r.start;
		p.len = r.end - r.start;
		p.addr = off + r.start - e->fe_logical;
		if (e->fe_flags & FIEMAP_EXTENT_ENCODED)
			p.addr += ENCODED_ADDR |
				  e->fe_physical / 4096 * ENCODED_SLOT;
		else
			p.addr += e->fe_physical;
		g_array_append_val(out, p);
	}
}

struct range storage_held(const struct storage_piece *p)
{
	struct range r = { p->addr, p->addr + p->len };

	if (p->addr & ENCODED_ADDR) {
		r.start -= r.start % ENCODED_SLOT;
		r.end = r.start + ENCODED_SLOT;
	}
	return r;
}

void fiemap_data(const struct fiemap *fm, uint64_t off, uint64_t len,
		 unsigned int bs, struct range_set *out)
{
	struct range r;

	if (!fm) {
		range_set_add(out, 0, len);
		return;
	}
	for (unsigned int i = 0; i < fm->fm_mapped_extents; i++) {
		if (!record_in_range(&fm->fm_extents[i], off, len, &r))
			continue;
		r.start -= r.start % bs;
		r.end += bs - 1;
		r.end -= r.end % bs;
		range_set_add(out, r.start, r.end < len ? r.end : len);
	}
}

/*
 * Flags that make a record's physical address meaningless or unstable. And
 * UNWRITTEN: no extent row is stored for such a record, so a donor with one
 * always fails the check against its rows (dbfile_layout_matches()).
 */
#define LAYOUT_REJECT_FLAGS	(FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC | \
				 FIEMAP_EXTENT_DATA_INLINE | FIEMAP_EXTENT_DATA_ENCRYPTED | \
				 FIEMAP_EXTENT_UNWRITTEN)
/* Flags that say nothing about content. */
#define LAYOUT_IGNORE_FLAGS	(FIEMAP_EXTENT_SHARED | FIEMAP_EXTENT_LAST)

/* Extents whose records fit here are keyed without touching the heap; a real
 * file has one. The fragmented case falls back to a single allocation. */
#define LAYOUT_KEY_STACK_EXTENTS	32
/* The words of a struct file_version, after the records. */
#define LAYOUT_KEY_VERSION_WORDS	3

bool fiemap_all_shared(const struct fiemap *fm)
{
	for (unsigned int i = 0; i < fm->fm_mapped_extents; i++)
		if (!(fm->fm_extents[i].fe_flags & FIEMAP_EXTENT_SHARED))
			return false;
	return fm->fm_mapped_extents > 0;
}

bool fiemap_layout_key(const struct fiemap *fm, uint64_t size,
		       const struct file_version *version, unsigned char *key)
{
	uint64_t stack_rec[2 + 4 * LAYOUT_KEY_STACK_EXTENTS +
			   LAYOUT_KEY_VERSION_WORDS];
	_cleanup_(freep) uint64_t *heap_rec = NULL;
	uint64_t *rec = stack_rec;
	size_t words, bytes;
	bool encoded = false;
	unsigned int i;

	if (!fm || fm->fm_mapped_extents == 0)
		return false;

	words = 2 + 4 * (size_t)fm->fm_mapped_extents;
	bytes = (words + LAYOUT_KEY_VERSION_WORDS) * sizeof(*rec);
	/* checksum_block() takes an int length. Nothing real gets here, and a
	 * miss costs only a redundant hash. */
	if (bytes > INT_MAX)
		return false;

	if (bytes > sizeof(stack_rec)) {
		heap_rec = malloc(bytes);
		if (!heap_rec)
			return false;
		rec = heap_rec;
	}

	/*
	 * Size and extent count go in first, so a layout that is a prefix of
	 * another cannot hash the same, and the size covers a trailing hole -
	 * which fiemap does not report at all.
	 */
	rec[0] = size;
	rec[1] = fm->fm_mapped_extents;

	for (i = 0; i < fm->fm_mapped_extents; i++) {
		const struct fiemap_extent *e = &fm->fm_extents[i];
		uint64_t *r = &rec[2 + 4 * i];

		if (e->fe_flags & LAYOUT_REJECT_FLAGS)
			return false;
		if (e->fe_flags & FIEMAP_EXTENT_ENCODED)
			encoded = true;

		r[0] = e->fe_logical;
		r[1] = e->fe_physical;
		r[2] = e->fe_length;
		r[3] = e->fe_flags & ~(uint64_t)LAYOUT_IGNORE_FLAGS;
	}

	/*
	 * Such an address does not name the bytes: struct file_version. The
	 * flag is in the records, so no key without these words is the same.
	 */
	if (encoded) {
		if (!version->btime)
			return false;
		rec[words++] = version->ino;
		rec[words++] = version->btime;
		rec[words++] = version->ctime;
	}

	/* One shot rather than the streaming API: this runs per file, and
	 * running_checksum_init() would mean a 576-byte clear and reset of an
	 * XXH3 state to hash the 48 bytes a one-extent file has. */
	checksum_block((char *)rec, (int)(words * sizeof(*rec)), key);
	return true;
}

void layout_digest_add(struct running_checksum *c, uint64_t loff, uint64_t len)
{
	uint64_t rec[2] = { loff, len };

	add_to_running_checksum(c, (unsigned char *)rec, sizeof(rec));
}

bool fiemap_layout_digest(const struct fiemap *fm, unsigned char *digest)
{
	struct running_checksum c;
	bool any = false;

	running_checksum_init(&c);
	for (unsigned int i = 0; fm && i < fm->fm_mapped_extents; i++) {
		const struct fiemap_extent *e = &fm->fm_extents[i];

		if (e->fe_flags & FIEMAP_SKIP_FLAGS)
			continue;
		any = true;
		layout_digest_add(&c, e->fe_logical, e->fe_length);
	}
	running_checksum_digest(&c, digest);
	return any;
}

bool fiemap_has_hole(const struct fiemap *fm, uint64_t size)
{
	uint64_t end = 0;

	for (unsigned int i = 0; i < fm->fm_mapped_extents && end < size; i++) {
		const struct fiemap_extent *e = &fm->fm_extents[i];

		if (e->fe_logical > end)
			return true;
		end = e->fe_logical + e->fe_length;
	}
	return end < size;
}
