/*
 * csum.h
 *
 * Copyright (C) 2016 SUSE.  All rights reserved.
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

#ifndef __CSUM_H__
#define __CSUM_H__

#include <stdio.h>
#include <stdint.h>

#define	DIGEST_LEN	16
#define	HASH_TYPE	"XXHASH3 "

#define MIN_BLOCKSIZE   (4U*1024)
/* max blocksize is somewhat arbitrary. */
#define MAX_BLOCKSIZE   (1024U*1024)
#define DEFAULT_BLOCKSIZE       (128U*1024)

/*
 * The hash rows a scan stores: one per block (--dedupe-options=partial) and one
 * per extent. hash_core.c produces them, dbfile_store_block_hashes() and
 * dbfile_store_extent_hashes() write them. Here, below both, so the hashing
 * core needs no hashfile header.
 */
struct block_csum {
	uint64_t	loff;
	unsigned char	digest[DIGEST_LEN];
};

struct extent_csum {
	uint64_t	loff;
	uint64_t	poff;
	uint64_t	len;
	unsigned char	digest[DIGEST_LEN];
};

/* The hash block size: -b, or the one an existing hashfile was built with. */
extern unsigned int blocksize;

/*
 * The first `len` bytes of `digest` as lowercase hex into `out`, which holds
 * 2 * len + 1 bytes. A string rather than a print, so a message carrying a
 * digest is still one log_printf() call (one line above the live block).
 */
void digest_to_hex(char *out, const unsigned char *digest, unsigned int len);

/* The short form the dupes table and the -v dedupe messages show. */
#define	DIGEST_SHORT_LEN	4
#define	DIGEST_SHORT_HEX	(2 * DIGEST_SHORT_LEN + 1)

/* Checksums a single block in one go. */
void checksum_block(char *buf, int len, unsigned char *digest);

/*
 * Hash a NUL-terminated path to a 64-bit value. Used as a compact stand-in for
 * the full path in the files table's uniqueness index (the path text itself is
 * still stored, since files must be opened by name to dedupe).
 */
uint64_t csum_path(const char *path);

/* Keeping a 'running' checksum - we add data to it a bit at a time */
struct running_checksum;
struct running_checksum *start_running_checksum(void);
void add_to_running_checksum(struct running_checksum *c,
			     unsigned char *buf, unsigned int len);
void finish_running_checksum(struct running_checksum *c, unsigned char *digest);

/*
 * Freeze a running checksum so hashing can be picked up later, in another
 * process (#159). Together these let a multi-hour hash of one huge file survive
 * an interruption without changing what the digest *is* - the alternative,
 * redefining the file digest as a hash of chunk digests, would have invalidated
 * every existing hashfile.
 *
 * The blob is an opaque snapshot of the hash library's internal streaming
 * state, self-describing enough to be recognised as unreadable rather than
 * misread: restore returns NULL for a blob written by a different xxhash than
 * this binary links against, which a distro upgrade can and will produce. That
 * is not an error - the caller simply rehashes from the beginning, which is
 * what it would have done anyway.
 *
 * Saving does not consume the checksum: it stays usable afterwards.
 */
size_t running_checksum_state_size(void);
int running_checksum_save(struct running_checksum *c, void *buf, size_t len);
struct running_checksum *running_checksum_restore(const void *buf, size_t len);
/*
 * Which generation of binary wrote a saved state: 1 for the binaries whose
 * extent digests took in the hole before their extent, 2 since; 0 for a blob
 * that is not a state at all. Restore accepts both.
 */
unsigned int running_checksum_state_version(const void *buf, size_t len);

#define	DECLARE_RUNNING_CSUM_CAST_FUNCS(_type)				\
static inline struct _type *						\
rc_to_priv(struct running_checksum *rc)					\
{									\
	return (struct _type *)rc;					\
}									\
static inline struct running_checksum *					\
priv_to_rc(struct _type *priv)						\
{									\
	return (struct running_checksum *)priv;				\
}

#endif	/* csum.h */
