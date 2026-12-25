/*
 * row_state.c
 *
 * The states of a file's row in the hashfile, and what moves it between them.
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

#include "row_state.h"

static const struct row_change row_changes[ROW_EVENTS] = {
	/* No bit may claim rows that are gone: the file would be current for
	 * ever, and what its extents share never found (#469). */
	[ROW_EXTENTS_DROPPED]	= { .clear = FILE_EXTENT_HASHES |
					     FILE_EXTENTS_KEPT },
	[ROW_EXTENTS_KEPT]	= { .set = FILE_EXTENT_HASHES |
					   FILE_EXTENTS_KEPT },
	[ROW_COPIES_GONE]	= { .clear = FILE_EXTENTS_KEPT },
	[ROW_BLOCKS_DROPPED]	= { .clear = FILE_BLOCK_HASHES },
	[ROW_REFUSED]		= { .set = FILE_DEDUPE_REFUSED },
	[ROW_ACCEPTED]		= { .clear = FILE_DEDUPE_REFUSED },
	[ROW_GOT_HOLE]		= { .set = FILE_HAS_HOLE },
	[ROW_LOST_HOLES]	= { .clear = FILE_HAS_HOLE },
};

struct row_change row_change(enum row_event event)
{
	return row_changes[event];
}

bool row_was_deduped(unsigned int flags, bool digest)
{
	return digest && !(flags & FILE_INLINED) &&
	       (!(flags & FILE_EXTENT_HASHES) || flags & FILE_EXTENTS_KEPT);
}

bool row_has_hashes(unsigned int flags, bool digest, unsigned int need)
{
	unsigned int lacks = need & ~flags;

	return !lacks ||
	       (lacks == FILE_EXTENT_HASHES && row_was_deduped(flags, digest));
}

bool row_can_resume(unsigned int flags, unsigned int need)
{
	return !(need & ~flags);
}

bool row_may_keep_extents(unsigned int flags)
{
	return !(flags & FILE_RO_SUBVOL) &&
	       (!(flags & FILE_HASH_KINDS_KNOWN) || flags & FILE_EXTENT_HASHES);
}
