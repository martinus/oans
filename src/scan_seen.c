/*
 * scan_seen.c
 *
 * The scan's seen-inode and seen-file sets, and the prune that reads the
 * second. Moved out of file_scan.c.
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

#include <stdlib.h>
#include <string.h>

#include "debug.h"
#include "prune.h"
#include "u128set.h"

#include "scan_seen.h"

/*
 * The inode set: (ino, subvol) of every inode this scan has already written a
 * filerec for.
 *
 * The scan batches many files into a single uncommitted transaction on the
 * shared writer connection. The change-detection lookup in __scan_file() runs
 * on a separate read connection, which under WAL cannot see rows the writer has
 * not committed yet. So when two hardlinks to the same inode are visited within
 * one batch, the second lookup misses the first's pending row and we would
 * INSERT OR REPLACE the same (ino, subvol) again. That REPLACE deletes the
 * pending row - cascade-deleting the hashes a worker is still writing for it -
 * and the resulting constraint failure aborts the whole batch, silently losing
 * every file in it.
 *
 * oans keeps exactly one filerec per inode anyway (UNIQUE(ino, subvol)),
 * so track the inodes written this scan and skip any further hardlink to one we
 * have already handled. Touched only from the single __scan_file() consumer
 * (not the walker threads), so it needs no locking.
 *
 * A u128set (inline keys, no per-entry node or malloc, roughly half a
 * GHashTable's ~50 B/file). Probes compare the full 128-bit key, so there are
 * no false positives - a hash-only key could report a distinct inode as "seen"
 * and silently drop a real file.
 */
void scan_seen_init(struct scan_seen *s)
{
	abort_on(!u128set_init(&s->inodes, 1024, false));
	abort_on(!u128set_init(&s->links, 64, false));
}

void scan_seen_free_inodes(struct scan_seen *s)
{
	u128set_free(&s->inodes);
	u128set_free(&s->links);
}

bool scan_seen_inode(const struct scan_seen *s, uint64_t ino, uint64_t subvol)
{
	return u128set_find(&s->inodes,
			    (struct u128){ .lo = ino, .hi = subvol }, NULL);
}

/* If the set is uninitialised, or growth OOMs and the set is full, the inode
 * goes unrecorded: the worst case is the pre-fix behavior. */
void scan_seen_mark_inode(struct scan_seen *s, uint64_t ino, uint64_t subvol)
{
	u128set_add(&s->inodes, (struct u128){ .lo = ino, .hi = subvol }, 0);
}

/*
 * The link set: only inodes with more than one link go in, so it stays small
 * on a tree without hard links. A full set that cannot grow refuses the add,
 * and the link is counted again: a figure off, nothing lost.
 */
bool scan_seen_first_link(struct scan_seen *s, uint64_t ino, uint64_t subvol)
{
	struct u128 key = { .lo = ino, .hi = subvol };

	if (u128set_find(&s->links, key, NULL))
		return false;
	u128set_add(&s->links, key, 0);
	return true;
}

/*
 * The file set: a bitset of file ids (rowids) confirmed to exist on disk during
 * this walk, so the post-scan deleted-file prune can skip re-stat()ing them (the
 * walk already stat()d every file it visited). It is only a "definitely exists,
 * skip stat" hint: a missed id just gets stat()d by the prune (still correct),
 * and a set bit always means the file was seen this run, so it can never cause
 * a live file to be pruned. Populated on the single __scan_file() consumer, so
 * no locking. It deliberately outlives filescan_free(): the prune writes to the
 * hashfile, so it has to run after the batched scan writer has committed and
 * released the WAL write lock (i.e. after filescan_free()), and it reads this
 * set. scan_seen_prune() consumes and frees it.
 */
void scan_seen_mark_file(struct scan_seen *s, int64_t id)
{
	size_t word;

	if (id < 0)
		return;
	word = (size_t)id / 64;
	if (word >= s->files_nwords) {
		size_t ncap = s->files_nwords ? s->files_nwords : 1024;
		uint64_t *tmp;

		while (ncap <= word)
			ncap *= 2;
		tmp = realloc(s->files, ncap * sizeof(*s->files));
		if (!tmp)	/* OOM: skip; prune just stat()s it (still correct) */
			return;
		memset(tmp + s->files_nwords, 0,
		       (ncap - s->files_nwords) * sizeof(*tmp));
		s->files = tmp;
		s->files_nwords = ncap;
	}
	s->files[word] |= (uint64_t)1 << ((size_t)id % 64);
}

bool scan_seen_file(const struct scan_seen *s, int64_t id)
{
	size_t word = (size_t)id / 64;

	if (id < 0 || word >= s->files_nwords)
		return false;
	return (s->files[word] >> ((size_t)id % 64)) & 1;
}

/* The prune's seen-oracle. */
static bool file_was_seen(int64_t id, void *ctx)
{
	return scan_seen_file(ctx, id);
}

void scan_seen_free_files(struct scan_seen *s)
{
	free(s->files);
	s->files = NULL;
	s->files_nwords = 0;
}

int64_t scan_seen_prune(struct scan_seen *s, struct dbhandle *db,
			struct prune_report *report)
{
	int64_t pruned = prune_missing_files(db, file_was_seen, s, report);

	scan_seen_free_files(s);
	return pruned;
}
