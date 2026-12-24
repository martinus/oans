#ifndef	__HASH_CORE_H__
#define	__HASH_CORE_H__

/*
 * The hashing core: one file's digest, extent digests and block digests, from
 * its extent map (fiemap) and its bytes.
 *
 * Pure: the bytes come from hash_source.read and every result goes to the
 * caller, through hash_sink or the rows staged in struct hash_rows. Nothing
 * here opens a file, reads an option, writes the hashfile or prints, so the
 * unit tests drive it with a synthetic map and an in-memory file. The scan's
 * driver (scan_hash.c) supplies pread() and the hashfile writer.
 *
 * What a digest is (each rule has broken before; see .claude/rules/
 * prealloc-holes.md and hash-resume.md):
 *
 * - The file digest takes every byte the file reads back, in order, however
 *   the file is laid out: written zeroes, a preallocated (UNWRITTEN) extent and
 *   a hole of the same length give the same digest. A run of whole hash blocks
 *   that hold no data (holes and preallocated extents, in any mix) is not read;
 *   its zeroes are hashed from memory. Only in a file with more than
 *   hash_params.zero_max bytes without data does each run go in as a 16-byte
 *   (offset, length) descriptor (#87), so there the digest does tell a run
 *   from written zeroes.
 * - An extent digest covers the extent's bytes up to EOF and nothing else: not
 *   the hole before it (#315), and the extent holding EOF gets its row however
 *   far it runs past the size, LAST or not (#314). A preallocated extent gets
 *   an empty row (len 0) and no digest.
 * - Block digests are per hash block on the grid from offset 0, with the final
 *   partial block hashed short. Blocks that map no data, and with skip_zeroes
 *   blocks of zeroes, get none.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "csum.h"

struct fiemap;

/*
 * The read buffer's size. Files larger than this are read in successive
 * passes, so it only trades read() syscall count against memory: at
 * 8 hashing threads the old 8 MiB cost 64 MiB of resident buffers on large-file
 * trees. 1 MiB saturates sequential read throughput (the scan is
 * I/O/metadata-bound). Measured perf-neutral; see scripts/bench.py (--rss).
 */
#define READ_BUF_LEN (1*1024*1024) // 1MB

/*
 * Cap on the block digests held in memory for one file (#161).
 *
 * Block hashes are write-only while a file is being scanned: each is filled
 * once, in file order, and then only serialized to the database. Holding all of
 * them meant one 8 TiB file at -b 4K needed ~48 GiB of anonymous memory
 * (2^31 blocks x 24 bytes) purely as a staging buffer, which is an OOM rather
 * than a slowdown.
 *
 * So the array is a bounded ring: once it fills, the batch goes to
 * hash_sink.blocks and is reused. 64Ki entries is 1.5 MiB of struct block_csum,
 * and even at the 4K minimum blocksize that is 256 MiB of file data per flush -
 * rare enough that the extra lock acquisitions do not matter, while the memory
 * is now flat in file size instead of linear.
 *
 * Only reached with --dedupe-options=partial; block hashing is off by default.
 */
#define BLOCK_BATCH_MAX		(64U * 1024)

/*
 * A worker's streaming read buffer, reused across files. READ_BUF_LEN bytes;
 * the caller allocates `buf` and sets `size`.
 */
struct hash_buffer {
	char *buf;
	size_t size; /* Size of buf */

	/*
	 * Data has been processed up to this offset
	 * Whatever is afterward should be move at the begining of buf
	 * and not thrown away.
	 */
	size_t dl_offset;

	/* Size of the unprocessed data left in the buf */
	size_t dl_len;
};

/*
 * The digests staged for the caller to store. The counts are the allocated
 * array sizes, the indexes the next free entries. Extent rows accumulate for
 * the whole file; block rows go to hash_sink.blocks whenever block_batch_max of
 * them are staged, and the caller stores what is left.
 */
struct hash_rows {
	unsigned int extents_count;
	unsigned int extents_index;
	struct extent_csum *extents;

	unsigned int blocks_count;
	unsigned int blocks_index;
	struct block_csum *blocks;
	/*
	 * Block rows already handed over. Only ever non-zero for a file large
	 * enough to overflow block_batch_max, and used solely to assert that an
	 * early flush and the inlined-file check cannot both apply to the same
	 * file.
	 */
	uint64_t blocks_flushed;
};

/*
 * The most bytes without data (holes and preallocated extents, by the extent
 * map) a file may have for its digest to take them as the zeroes they read back
 * as. Hashing zeroes runs at about 18 GiB/s and needs no I/O, so this costs a
 * file at most a second, where the 1 TiB behind `truncate -s 1T` would take a
 * minute (#87). Per file, not per run: a disk image has a little metadata every
 * few hundred MiB. A stored digest depends on it: changing it needs a recheck
 * bit like FILE_ZERO_RUN_CHECKED (file_flags.h).
 */
#define HASH_ZERO_MAX		(16ULL << 30)

/* How to hash: the same for every file of a run. */
struct hash_params {
	unsigned int blocksize;		/* -b */
	unsigned int block_batch_max;	/* BLOCK_BATCH_MAX, or a test's */
	bool block_hashes;		/* digest every block (partial mode) */
	bool skip_zeroes;		/* ... but no block of zeroes */
	bool extent_hashes;		/* digest every extent (not only_whole_files) */
	uint64_t zero_max;		/* HASH_ZERO_MAX, or a test's */
	/*
	 * DUPEREMOVE_OLD_HOLE_DIGESTS: hash holes as the binaries before
	 * FILE_HOLE_EXTENT_CHECKED did. One the scan reads goes into the next
	 * extent's digest, and a run of whole blocks into the file digest as a
	 * descriptor however short it is (FILE_ZERO_RUN_CHECKED).
	 */
	bool old_digests;
};

/* Where the bytes come from. */
struct hash_source {
	/* pread()'s contract: bytes read, 0 at EOF, -1 with errno set. */
	ssize_t (*read)(void *arg, void *buf, size_t len, uint64_t off);
	void *arg;
};

struct hash_core;

/* Where the results go, beside the rows staged in hash_core.rows. */
struct hash_sink {
	/*
	 * A full batch of block digests, in file order, mid-file. 0 once they
	 * are stored, and the core reuses the array; nonzero fails the file
	 * (HASH_BLOCKS_FAILED).
	 */
	int (*blocks)(void *arg, const struct block_csum *blocks,
		      unsigned int n);
	/*
	 * `bytes` more of the file are done: read and hashed as whole blocks,
	 * or known to hold no data (a final partial block hashed as a block
	 * is not reported). May be NULL.
	 */
	void (*progress)(void *arg, uint64_t bytes);
	/*
	 * After every pass that read data short of EOF, and every few MiB
	 * within a run of blocks without data, with hc->off past it: where a
	 * caller checkpoints (hash_core_save()) or gives up. Nonzero stops the
	 * file (HASH_STOPPED). May be NULL.
	 */
	int (*pass)(void *arg, struct hash_core *hc);
	void *arg;
};

/*
 * One file being hashed. hash_core_init() sets it up; the caller then sets
 * `fiemap` and may hash_core_resume() before hash_core_run().
 */
struct hash_core {
	struct hash_params p;
	struct hash_source src;
	struct hash_sink sink;
	struct hash_buffer *buffer;

	size_t filesize;
	size_t off; /* file offset of the last processed bytes */
	size_t read_cap; /* offset of the next block without data: reads stop here (see fill_buffer) */
	struct fiemap *fiemap;		/* the caller's; never freed here */
	unsigned int extent_cursor; /* resume hint for get_extent() */
	struct hash_rows rows;
	int error;			/* errno of HASH_READ_FAILED */
	bool extent_open;		/* an extent digest is in flight */
	bool zeroes_as_desc;		/* the file is past zero_max */
	/*
	 * The digests in flight, held here so a file allocates no hash state
	 * (#413): the file's from hash_core_start() to hash_core_finish(), the
	 * extent's while extent_open. Last, being 64-byte aligned.
	 */
	struct running_checksum file_csum;
	struct running_checksum extent_csum;
};

/*
 * Set up `hc` for a file of `filesize` bytes, reading through `src` into
 * `buffer` (its leftovers from another file are dropped). Allocates nothing.
 */
void hash_core_init(struct hash_core *hc, const struct hash_params *p,
		    size_t filesize, struct hash_buffer *buffer,
		    const struct hash_source *src,
		    const struct hash_sink *sink);

/* Start the file digest. */
void hash_core_start(struct hash_core *hc);

/*
 * Size the staged rows from hc->fiemap. False on OOM. Before hash_core_run(),
 * after the fiemap is set.
 */
bool hash_core_alloc_rows(struct hash_core *hc);

/*
 * Carry on where a checkpoint left off (#159): the core copies in both running
 * checksums and frees them (ext_csum may be NULL: no extent digest in flight),
 * and continues at `off`.
 */
void hash_core_resume(struct hash_core *hc, struct running_checksum *file_csum,
		      struct running_checksum *ext_csum, uint64_t off);

enum hash_result {
	/*
	 * The loop ended. hc->off == hc->filesize unless the file shrank under
	 * the read or an extent row could not be staged: the caller checks.
	 */
	HASH_DONE = 0,
	HASH_STOPPED,		/* hash_sink.pass said so */
	HASH_READ_FAILED,	/* hc->error */
	HASH_BLOCKS_FAILED,	/* hash_sink.blocks failed, or OOM */
	HASH_LAST_BLOCK_FAILED,	/* the same, for the final partial block */
};

/* Read and hash from hc->off to the end of the file. */
enum hash_result hash_core_run(struct hash_core *hc);

/* The extent digest in flight at a checkpoint, from hash_core_save(). */
struct hash_extent_state {
	uint64_t loff;		/* the extent it belongs to */
	uint64_t len;
	bool saved;		/* false: none in flight, ext_state unused */
};

/*
 * Save the running checksums at hc->off into `file_state` and `ext_state`
 * (each `len` bytes, running_checksum_state_size()), for a checkpoint. The
 * extent digest in flight covers bytes the file digest has already consumed,
 * so it is saved too, with the extent it belongs to so a resume can tell the
 * layout has not moved under it. 0, or the error.
 */
int hash_core_save(struct hash_core *hc, void *file_state, void *ext_state,
		   size_t len, struct hash_extent_state *ext);

/* The file digest, after HASH_DONE at hc->filesize. */
void hash_core_finish(struct hash_core *hc, unsigned char *digest);

/* Whether the extent holding the last byte is inline (FIEMAP_EXTENT_DATA_INLINE). */
bool hash_core_inlined(const struct hash_core *hc);

/* The staged block rows have been stored: reuse the array. */
void hash_rows_blocks_stored(struct hash_rows *rows);

/* Release what `hc` holds: the staged rows. */
void hash_core_free(struct hash_core *hc);

/* Release staged rows: hash_core_free()'s, or rows taken from it. */
void hash_rows_free(struct hash_rows *rows);

/* Take over the staged rows; `hc` holds none after, so frees none. */
struct hash_rows hash_core_take_rows(struct hash_core *hc);

/*
 * The kinds of hashes a run with these parameters computes, as bits of
 * files.flags (file_flags.h): FILE_HASH_KINDS_KNOWN with FILE_*_HASHES.
 */
unsigned int hash_core_kinds(const struct hash_params *p);

/* The bits a recheck of a row against its file's map earns: FILE_SCAN_CHECKED,
 * and FILE_HAS_HOLE if it has one. */
unsigned int hash_core_map_flags(const struct fiemap *fiemap, size_t filesize);

/* Both: what the row of a file says that was hashed with `p` by this map, to
 * its end or to a checkpoint, or that has its hashes from one that was. */
unsigned int hash_core_row_flags(const struct hash_params *p,
				 const struct fiemap *fiemap, size_t filesize);

/*
 * Whether a binary older than FILE_HOLE_EXTENT_CHECKED may have read a hole into
 * the digest of a data extent of a file with this map, at hash block size
 * `bsize`. Erring wide costs one rehash.
 */
bool hash_core_extent_digests_changed(const struct fiemap *fiemap,
				      unsigned int bsize, size_t filesize);

/*
 * Whether a binary older than FILE_ZERO_RUN_CHECKED gave a file with this map
 * another file digest than this one does. Erring wide costs one rehash.
 */
bool hash_core_zero_runs_changed(struct fiemap *fiemap, size_t filesize,
				 unsigned int bsize, uint64_t zero_max);

#endif	/* __HASH_CORE_H__ */
