#ifndef	__FIEMAP_H__
#define	__FIEMAP_H__

#include <linux/fiemap.h>
#include <sys/types.h>
#include <stdint.h>
#include <stdbool.h>

#include <glib.h>

#include "range_set.h"

struct running_checksum;

struct dedupe_io_ops;

/*
 * Given a filled fiemap structure, extract the struct fiemap_extent
 * which covers the loff offset.
 * If index is not NULL, then it will be filled with the extent's index.
 * If no extent is found, returns NULL and index is garbage.
 * The returned value must not be used after fiemap is freed, and must not
 * be freed directly either.
 */
struct fiemap_extent *get_extent(struct fiemap *fiemap, size_t loff,
				 unsigned int *index);

/*
 * Extract the extents mapping of a file, after flushing its dirty data so the
 * map describes what a read returns (see the definition). Returns NULL on
 * error, and with errno set to EAGAIN when the file kept gaining extents while
 * it was being mapped: a map that cannot vouch for its tail is no map at all.
 */
struct fiemap *do_fiemap(int fd);

/*
 * The three below are the dedupe phase's, and issue their ioctls through `io`
 * (dedupe_io.h): dedupe_io_sys, or a test's in-memory filesystem.
 *
 * Extract the extent mapping for a specific byte range. Only returns extents
 * overlapping [start, start+length); one that is all hole gets an empty map.
 * NULL on error.
 */
struct fiemap *do_fiemap_range(const struct dedupe_io_ops *io, int fd,
			       uint64_t start, uint64_t length);

/*
 * The disk address of [start, start+length), via a single fiemap ioctl; for a
 * range inside a compressed extent, the extent's. In *poff, 0 when no single
 * record covers the range. Ranges of one length with the same address, not 0,
 * share all their storage as fiemap_maps_share() has it. Returns 0 on success,
 * -1 on error or when the range maps no extents.
 */
int fiemap_range_poff(const struct dedupe_io_ops *io, int fd,
		      uint64_t start, uint64_t length, uint64_t *poff);
/*
 * Count how much of the area between start_off and end_off is shared.
 */
int fiemap_count_shared(const struct dedupe_io_ops *io, int fd,
			size_t start_off, size_t end_off, uint64_t *shared);

/*
 * True if [dest_off, dest_off+len) described by `dm` is already on the stored
 * extents [tgt_off, tgt_off+len) described by `tgt` is on, place by place, so
 * deduping them would free nothing. Both maps come from do_fiemap_range(); a
 * caller comparing one target against many destinations fetches the target's
 * once.
 *
 * Only for ranges with equal digests: of a compressed extent it is not known
 * which part a range refers to, so two parts of one count as shared whatever
 * they hold. Skipping such a pair loses nothing, also if a digest is stale: the
 * target keeps the whole extent on disk.
 *
 * Compares storage, not extent records: it may be described with different
 * record boundaries in each file. Matching holes count as shared, and so do two
 * ranges that are all hole. Conservative otherwise - returns false on any
 * missing map, any difference it cannot prove away, or any extent without a
 * real physical location.
 *
 * `len` must be what the kernel would actually dedupe, i.e. run it through
 * dedupe_shareable_len() first. A trailing partial block is never shared, so
 * including one makes this permanently false for every unaligned file.
 */
bool fiemap_maps_share(const struct fiemap *tgt, uint64_t tgt_off,
		       const struct fiemap *dm, uint64_t dest_off, uint64_t len);

/*
 * How much of the start of [off, off+len) has inline data, in whole blocks of
 * `bs`: btrfs keeps the first block of a file in its metadata if it was written
 * alone and is small, or compresses well, and other data can follow it. 0
 * without a map.
 */
uint64_t fiemap_inline_head(const struct fiemap *fm, uint64_t off, uint64_t len,
			    unsigned int bs);

/*
 * Where a piece of a range is stored. `addr` names the bytes: two pieces at one
 * address are the same storage, and it is the disk address of an uncompressed
 * extent. Only a reported figure may depend on it, never a decision to skip
 * work: a compressed extent does not tell which part of it a record refers to,
 * so two parts of one can come out as the same bytes.
 */
struct storage_piece {
	uint64_t	off;	/* in the range */
	uint64_t	addr;
	uint64_t	len;
};

/* Append the storage of [off, off+len), as mapped by `fm`, to `out`, an array of
 * struct storage_piece, in the order of the range. Without a map (NULL) none is
 * known, and nothing is added. */
void fiemap_storage(const struct fiemap *fm, uint64_t off, uint64_t len,
		    GArray *out);

/*
 * The addresses that stay in use as long as a file refers to `p`: its own, and
 * for a compressed extent all of the extent's.
 */
struct range storage_held(const struct storage_piece *p);

/*
 * Add the parts of [off, off+len) that are no hole, relative to `off` and in
 * whole blocks of `bs` but for the range's end, to `out`. Without a map (NULL)
 * nothing is known to be a hole, and that is all of it.
 */
void fiemap_data(const struct fiemap *fm, uint64_t off, uint64_t len,
		 unsigned int bs, struct range_set *out);

/*
 * Number of physical extents overlapping [start, start+length), via a single
 * empty fiemap ioctl (no per-extent buffer). Pass start=0, length=~0ULL for the
 * whole file. Returns 0 on error.
 */
unsigned int fiemap_count_extents(int fd, uint64_t start, uint64_t length);

/*
 * A digest of the (offset, length) of every record of `fm` the scan stores a row
 * for (not preallocated or inline ones): equal to that of a file's rows
 * (dbfile_rows_match_layout()), they still are its extents. Their addresses are
 * left out: who reads such rows again does not trust them (unkeep_work()). False
 * without a map, or for one without such a record. Not a key for the layout
 * copy: it names no storage and no size.
 */
bool fiemap_layout_digest(const struct fiemap *fm, unsigned char *digest);
/* One record's part of it. */
void layout_digest_add(struct running_checksum *c, uint64_t loff, uint64_t len);

/*
 * One version of one inode's content, for fiemap_layout_key(). Times are in
 * nanoseconds (time_ns()), and the key compares them for equality only.
 *
 * A snapshot's copy of a file keeps all three. Whatever changes what a file
 * holds moves its ctime (write, truncate, a cloned range), and no call sets
 * one; FIDEDUPERANGE and a defrag leave ctime alone, and the bytes as well. So
 * two files that agree in all three hold what one inode held at that ctime,
 * before a snapshot parted them - as good as always, since the times come from
 * a clock with ticks of 1 to 10 ms and every subvolume numbers its inodes alike:
 *
 *   - two files made within one tick in two subvolumes can agree without ever
 *     having been one inode,
 *   - so can one inode's copies, changed again within the tick of their ctime.
 *
 * The key holds the records as well, so either needs two range clones of
 * different parts of the same compressed extents, to the same place and of the
 * same lengths, within that tick. Such a file gets the other's digest. That
 * costs a missed or a futile dedupe: the kernel compares the bytes.
 */
struct file_version {
	uint64_t	ino;
	uint64_t	btime;	/* 0: the filesystem does not say */
	uint64_t	ctime;
};

/*
 * Identity of a file's physical layout, for the snapshot-aware scan (#206).
 *
 * Two files whose fiemaps describe the same records - same logical offset,
 * same physical address, same length, same flags, for every record, over the
 * same file size - are backed by exactly the same stored bytes, so one's
 * content digest describes the other. This condenses that record array into a
 * DIGEST_LEN key, so a scan can recognise "I have already hashed these very
 * extents" without keeping the array around.
 *
 * The direction of the error matters: a miss costs one redundant hash, a false
 * hit stores a digest of bytes the file never had. So this refuses rather than
 * guesses -
 *
 *   - no extents at all (a hole-only file has no layout to speak of),
 *   - any record the kernel says it cannot pin down: UNKNOWN, DELALLOC (still
 *     in page cache, no stable address), DATA_INLINE (lives in the metadata, so
 *     `fe_physical` names nothing), or DATA_ENCRYPTED (equal ciphertext
 *     addresses need not mean equal plaintext), or that the hashfile keeps no
 *     row of to check a hit by (UNWRITTEN),
 *   - an ENCODED record of a file whose `version` is not known.
 *
 * On a compressed (ENCODED) extent `fe_physical` names the extent as a whole,
 * not the offset a file references (#287). Measured on btrfs, kernel 7.1: two
 * files built by cloning the first and the second half of the same compressed
 * extents report identical records, hold different bytes, and the second was
 * stored with the first's digest. The offset is only visible to root
 * (BTRFS_IOC_TREE_SEARCH). So with any such record the key takes in `version`
 * too, which copies of one inode by a snapshot have in common, and other files
 * only by the coincidence described there.
 *
 * SHARED and LAST are masked out of the key: the first is a refcount property
 * that changes when an unrelated file is deduped, the second is positional.
 * Neither says anything about content.
 *
 * The key is a hash, so it cannot be the whole test. The caller must still
 * compare the records themselves before trusting a hit.
 *
 * Returns false (and leaves `key` untouched) when no key can be formed.
 */
bool fiemap_layout_key(const struct fiemap *fm, uint64_t size,
		       const struct file_version *version, unsigned char *key);

/* Whether other files use all of the file's storage; false without a record. */
bool fiemap_all_shared(const struct fiemap *fm);

/* Whether part of a file of `size` bytes is a hole: no record covers it. A
 * preallocated extent is none, its blocks are allocated. */
bool fiemap_has_hole(const struct fiemap *fm, uint64_t size);

#endif	/* __FIEMAP_H__ */
