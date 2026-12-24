/*
 * csum.c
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
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csum.h"
#include "debug.h"
#include "test_hooks.h"
#include "util.h"

#define XXH_STATIC_LINKING_ONLY
#define XXH_INLINE_ALL
#include "xxhash.h"

unsigned int blocksize = DEFAULT_BLOCKSIZE;

/*
 * The caller's bytes as the XXH3 state they hold. Only this file looks inside
 * them, and only through this type, so no other type ever reads the bytes.
 */
_Static_assert(sizeof(XXH3_state_t) <= sizeof(struct running_checksum),
	       "XXH3_state_t outgrew RUNNING_CSUM_BYTES (csum.h)");
_Static_assert(_Alignof(XXH3_state_t) <= _Alignof(struct running_checksum),
	       "XXH3_state_t needs more alignment than struct running_checksum");

static inline XXH3_state_t *xxh_state(struct running_checksum *c)
{
	return (XXH3_state_t *)(void *)c->opaque;
}

static inline const XXH3_state_t *xxh_cstate(const struct running_checksum *c)
{
	return (const XXH3_state_t *)(const void *)c->opaque;
}

void digest_to_hex(char *out, const unsigned char *digest, unsigned int len)
{
	static const char hex[] = "0123456789abcdef";

	abort_on(len > DIGEST_LEN);

	for (unsigned int i = 0; i < len; i++) {
		out[2 * i] = hex[digest[i] >> 4];
		out[2 * i + 1] = hex[digest[i] & 0xf];
	}
	out[2 * len] = '\0';
}

/* Serialize a 128-bit xxhash into digest. The one place the layout is defined. */
static inline void store_digest(unsigned char *digest, XXH128_hash_t hash)
{
	((uint64_t*)digest)[0] = hash.low64;
	((uint64_t*)digest)[1] = hash.high64;
}

void checksum_block(char *buf, int len, unsigned char *digest)
{
	store_digest(digest, XXH128(buf, len, 0));
}

uint64_t csum_path(const char *path)
{
	return XXH3_64bits(path, strlen(path));
}

void running_checksum_init(struct running_checksum *c)
{
	/*
	 * Zero the whole state before resetting it, which xxhash sanctions
	 * (XXH3_INITSTATE is a field-wise version of the same thing). A reset
	 * only initialises the fields it uses, so the alignment padding and the
	 * unused tail of the internal buffer stay whatever was there - fine
	 * while the state never leaves the process, but running_checksum_save()
	 * copies it out verbatim and those bytes would then be written to the
	 * hashfile uninitialised, or, in a reused state, hold the previous
	 * file's bytes. Caught by valgrind, and worth keeping caught: a snapshot
	 * must be fully defined bytes.
	 */
	memset(c, 0, sizeof(*c));
	XXH3_128bits_reset(xxh_state(c));
}

void add_to_running_checksum(struct running_checksum *c,
			     unsigned char *buf, unsigned int len)
{
	XXH3_128bits_update(xxh_state(c), buf, len);
}

void running_checksum_digest(const struct running_checksum *c,
			     unsigned char *digest)
{
	store_digest(digest, XXH3_128bits_digest(xxh_cstate(c)));
}

struct running_checksum *start_running_checksum(void)
{
	struct running_checksum *c =
		aligned_alloc(_Alignof(struct running_checksum), sizeof(*c));

	abort_on(!c);
	running_checksum_init(c);
	return c;
}

void finish_running_checksum(struct running_checksum *c, unsigned char *digest)
{
	if (digest)
		running_checksum_digest(c, digest);
	free(c);
}

/*
 * Serialized form of an in-progress XXH3 hash: a header identifying the exact
 * layout, then the state struct verbatim.
 *
 * xxhash publishes no serialization of XXH3_state_t, so this snapshots the
 * struct itself - which is legitimate (XXH3_copyState is a plain copy of those
 * same bytes) but only within one build. The header pins everything the layout
 * depends on: the library version, the size of the struct, and the byte order.
 * Anything unrecognised is refused rather than reinterpreted, so the cost of
 * being wrong is a rehash, never a wrong digest. oans links xxhash from the
 * system, so a distro upgrade genuinely can invalidate a saved state.
 */
#define CSUM_STATE_MAGIC	0x4f414e5343534d34ULL	/* "OANSCSM4" */

/*
 * The magic doubles as the writer's generation; the layout behind it is the
 * same. Version 1 is what binaries wrote before an extent digest left out the
 * hole in front of its extent, so an extent state of that version may hold the
 * hole's zeroes, and only the caller can tell from the layout whether it does.
 * Up to version 2, a file state holds the offset and length of each hole it
 * passed where version 3 holds the hole's zeroes; again the layout tells.
 * A binary refuses a version newer than its own and rehashes, which is safe.
 * Version 3 is "4" in the magic: "3" is one flipped bit from "2" and from "1",
 * and a damaged header must not read as another version.
 */
#define CSUM_STATE_MAGIC_V1	0x4f414e5343534d31ULL	/* "OANSCSM1" */
#define CSUM_STATE_MAGIC_V2	0x4f414e5343534d32ULL	/* "OANSCSM2" */

struct csum_state_hdr {
	uint64_t	magic;
	uint32_t	xxh_version;	/* XXH_versionNumber() at save time */
	uint32_t	state_size;	/* sizeof(XXH3_state_t) at save time */
};

/* By version. */
static const uint64_t state_magic[] = {
	[1] = CSUM_STATE_MAGIC_V1,
	[2] = CSUM_STATE_MAGIC_V2,
	[CSUM_STATE_VERSION] = CSUM_STATE_MAGIC,
};

static unsigned int state_version(uint64_t magic)
{
	unsigned int v = CSUM_STATE_VERSION;

	while (v && state_magic[v] != magic)
		v--;
	return v;
}

unsigned int running_checksum_old_version(void)
{
	const char *old = test_hook(HOOK_OLD_HOLE_DIGESTS);

	if (!old)
		return 0;
	return strcmp(old, "2") == 0 ? 2 : 1;
}

unsigned int running_checksum_state_version(const void *buf, size_t len)
{
	struct csum_state_hdr hdr;

	if (len != running_checksum_state_size())
		return 0;
	memcpy(&hdr, buf, sizeof(hdr));
	return state_version(hdr.magic);
}

size_t running_checksum_state_size(void)
{
	return sizeof(struct csum_state_hdr) + sizeof(XXH3_state_t);
}

int running_checksum_save(struct running_checksum *c, void *buf, size_t len)
{
	unsigned int old = running_checksum_old_version();
	struct csum_state_hdr hdr = {
		.magic		= state_magic[old ? old : CSUM_STATE_VERSION],
		.xxh_version	= XXH_versionNumber(),
		.state_size	= sizeof(XXH3_state_t),
	};

	if (len < running_checksum_state_size())
		return -EINVAL;

	memcpy(buf, &hdr, sizeof(hdr));
	memcpy((char *)buf + sizeof(hdr), xxh_state(c), sizeof(XXH3_state_t));
	return 0;
}

/*
 * Whether `s`, read from a hashfile, is a state XXH3 can go on from. `fresh` is
 * one just reset: oans uses neither a seed nor a secret of its own, so all but
 * the counters and the hashed bytes are the same in both. XXH3 checks none of
 * it, and a damaged count sends it past the ends of its buffer or its secret.
 * What this cannot see (a flipped bit in the hashed bytes) costs a duplicate
 * missed, no more.
 */
static bool state_is_sound(const XXH3_state_t *s, const XXH3_state_t *fresh)
{
	return s->bufferedSize <= XXH3_INTERNALBUFFER_SIZE &&
	       s->nbStripesSoFar < fresh->nbStripesPerBlock &&
	       s->nbStripesPerBlock == fresh->nbStripesPerBlock &&
	       s->secretLimit == fresh->secretLimit &&
	       s->useSeed == fresh->useSeed && s->seed == fresh->seed;
}

struct running_checksum *running_checksum_restore(const void *buf, size_t len)
{
	struct csum_state_hdr hdr;
	struct running_checksum *c;
	XXH3_state_t *state, saved;
	const unsigned char *secret;

	if (len != running_checksum_state_size())
		return NULL;

	memcpy(&hdr, buf, sizeof(hdr));
	if (!state_version(hdr.magic) ||
	    hdr.xxh_version != XXH_versionNumber() ||
	    hdr.state_size != sizeof(XXH3_state_t))
		return NULL;

	c = start_running_checksum();
	state = xxh_state(c);
	memcpy(&saved, (const char *)buf + sizeof(hdr), sizeof(saved));
	if (!state_is_sound(&saved, state)) {
		finish_running_checksum(c, NULL);
		return NULL;
	}

	/*
	 * The state holds a pointer to the library's static default secret, so
	 * the saved copy of it means nothing in this process. Everything else
	 * is plain data: take the freshly-reset state's pointer and overwrite
	 * the rest.
	 */
	secret = state->extSecret;
	memcpy(state, (const char *)buf + sizeof(hdr), sizeof(XXH3_state_t));
	state->extSecret = secret;

	return c;
}
