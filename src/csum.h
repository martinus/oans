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

#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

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

/* What the members of a whole-file group have in common, and no other file. */
struct file_group_key {
	unsigned char	digest[DIGEST_LEN];
	uint64_t	size;
};

static inline bool file_group_key_eq(const struct file_group_key *a,
				     const struct file_group_key *b)
{
	return a->size == b->size &&
	       !memcmp(a->digest, b->digest, sizeof(a->digest));
}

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
 *
 * A hashfile uses one of the two for all its rows: csum_path_clustered(), or
 * csum_path() if an oans up to 1.16.1 made it (enum path_hash_type, dbfile.h).
 *
 * The clustered one takes its top 12 bits from the directory above the file's
 * own and the other 52 from the whole path, so a walk's new rows go to index
 * pages near each other. With csum_path() each goes to a random page, and once
 * the index outgrows SQLite's cache nearly every row costs a page write
 * (.claude/rules/hashfile-sqlite.md).
 *
 * The price is that two files below one such directory (two levels up, so all
 * of /data/<id>/file is one group) differ by 52 bits only, and on a collision
 * the two rows replace each other: one of the files is hashed again in every
 * run and not deduped. For a million files in one group the odds of a single
 * such pair are 1e-4, for 17 million 3%; with all 64 bits 3e-8 and 8e-6. Every
 * bit more for the directory doubles that.
 */
uint64_t csum_path(const char *path);
uint64_t csum_path_clustered(const char *path);

/*
 * Keeping a 'running' checksum - we add data to it a bit at a time.
 *
 * The state is a plain struct, so a caller that hashes one thing after another
 * keeps one and running_checksum_init()s it per use: no allocation. The hashing
 * core holds its two that way and find_dupes keeps one on the stack; per file,
 * start_running_checksum() was two allocations (a wrapper and the XXH3 state),
 * 4 of a first scan's ~19 allocations per small file (#413).
 *
 * The bytes are XXH3_state_t, which csum.c alone knows: it checks the size and
 * the alignment at compile time. An xxhash that grows the state fails the
 * build there; raise RUNNING_CSUM_BYTES. Copying the struct is legitimate
 * (XXH3_copyState is a plain copy).
 */
#define	RUNNING_CSUM_BYTES	576

struct running_checksum {
	_Alignas(64) unsigned char opaque[RUNNING_CSUM_BYTES];
};

void running_checksum_init(struct running_checksum *c);
void add_to_running_checksum(struct running_checksum *c,
			     unsigned char *buf, unsigned int len);
/* The digest of what was added so far; `c` stays usable. */
void running_checksum_digest(const struct running_checksum *c,
			     unsigned char *digest);

/*
 * A heap-allocated one, for a state that changes hands: a checkpoint restored
 * on the listing thread and adopted by a csum worker. finish frees it, after
 * writing the digest unless `digest` is NULL.
 */
struct running_checksum *start_running_checksum(void);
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

#endif	/* csum.h */
