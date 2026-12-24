/*
 * results-tree.h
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
 *
 */

#ifndef __RESULTS_TREE_
#define __RESULTS_TREE_

#include <stdbool.h>
#include <glib.h>

#include "csum.h"
#include "list.h"
#include "rbtree.h"
#include "memstats.h"
#include "progress.h"

/*
 * The locking, one policy per tree:
 *
 * - tree_mutex guards the tree's structure and counters: root (and with it
 *   every group's de_node), num_dupes and num_extents. Every function below
 *   that changes them takes it itself, inserts and removes alike; no caller
 *   wraps a call in a lock of its own.
 * - de_mutex guards one group's members (de_extents, de_extents_root,
 *   de_num_dupes) while the group is being filled. Only the producer inserts
 *   today (the loaders, the partial-mode search), so it is uncontended.
 * - Once the producer pushes a group to a dedupe worker, that worker is the
 *   only thread that touches its members, and it does so without de_mutex:
 *   every insert into the tree happened before its first group was pushed
 *   (the loaders fill a tree completely, then dedupe_push() hands it out).
 *   The locks would let an insert into another group of the tree run beside
 *   the workers; an insert into a pushed group would race its worker.
 *   Removing a member still changes the tree's counters and can erase the
 *   group from root, so results_tree_remove_extent() and
 *   results_tree_free_group() hold tree_mutex for the whole removal.
 * - Never both at once: inserts take tree_mutex to find or add the group,
 *   drop it, take de_mutex for the members, drop it, and take tree_mutex
 *   again for num_extents. A remove takes only tree_mutex.
 * - A plain read of root or a counter needs no lock only while no other
 *   thread can change the tree: on the producer before the tree's first
 *   push (print_dupes_table(), push_results()), or after every worker on it
 *   finished (the reap's free_results_tree(), the report path).
 */
struct results_tree {
	struct rb_root	root;		/* tree_mutex */
	unsigned int	num_dupes;	/* tree_mutex: groups in root */
	GMutex		tree_mutex;
	unsigned long long	num_extents;	/* tree_mutex: members, all groups */
};

/*
 * Which party a group belongs to (L1): the producer, which fills the tree (the
 * loaders, the partial-mode search), until push_results() hands it to a dedupe
 * worker, then that worker, until the reap frees what is left.
 * Written and checked only in a build with ownership checks (ownership.h);
 * release builds leave it 0.
 */
enum dext_owner {
	DEXT_PRODUCER = 0,
	DEXT_WORKER,
};

struct dupe_extents {
	unsigned int	de_num_dupes;	/* de_mutex, then the owning worker */
	/*
	 * enum dext_owner. Present in every build, though only a checking
	 * build writes it: it sits in the padding after de_num_dupes, so the
	 * struct keeps its size and layout whether or not the checks are
	 * compiled in (the unit suite links objects built both ways).
	 */
	unsigned char	de_owner;
	uint64_t	de_len;		/* fixed at creation */
	unsigned char		de_hash[DIGEST_LEN];	/* fixed at creation */

	struct list_head	de_extents;	/* as de_num_dupes */
	struct rb_root		de_extents_root;	/* as de_num_dupes */

	struct rb_node		de_node;	/* in res->root: tree_mutex */
	GMutex			de_mutex;
};

/*
 * Bytes the kernel byte-verifies for a group: its length times the copies to
 * dedupe against the target. The single definition of a group's "work" - the
 * largest-first sort key, the per-thread status total, the byte-progress
 * settlement target, and (restated in SQL) the upfront progress total all use
 * it, so they must agree. Cut at PDEDUPE_GROUP_WORK_MAX: the lengths of sparse
 * files times the copies pass 2^64.
 */
static inline uint64_t dext_work(const struct dupe_extents *d)
{
	uint64_t work;

	if (__builtin_mul_overflow(d->de_len, d->de_num_dupes - 1, &work))
		return PDEDUPE_GROUP_WORK_MAX;
	return MIN(work, PDEDUPE_GROUP_WORK_MAX);
}

struct extent {
	struct dupe_extents	*e_parent;

	uint64_t	e_loff;
	struct filerec	*e_file;

	struct list_head	e_list; /* For de_extents */
	struct rb_node		e_node; /* For de_extents_root */

	/*
	 * Physical offset and length are used to figure out whether
	 * we have already deduped this extent yet.
	 */
	uint64_t		e_poff;
	uint64_t		e_plen;
	uint64_t		e_shared_bytes;
	/* Set by its worker: the kernel no longer refuses e_file
	 * (struct dedupe_sink_row's `accepted`). */
	bool			e_accepted;
};
#define extent_len(_e)	((_e)->e_parent->de_len)
#define extent_poff(_e)	((_e)->e_poff)
#define extent_plen(_e)	((_e)->e_plen)
#define extent_shared_bytes(_e)	((_e)->e_shared_bytes)

/*
 * insert_result and insert_one_result take the locks above and may run on
 * several threads at once, as long as no worker owns a group of the tree yet.
 */
int insert_result(struct results_tree *res, unsigned char *digest,
		  struct filerec *recs[2], uint64_t startoff[2],
		  uint64_t endoff[2]);
int insert_one_result(struct results_tree *res, unsigned char *digest,
		      struct filerec *file, uint64_t startoff, uint64_t len,
		      uint64_t poff);

void init_results_tree(struct results_tree *res);
void free_results_tree(struct results_tree *res);

/*
 * Remove one member from its group, under tree_mutex. A group left with one
 * member loses that one too and is freed (there is nothing to dedupe it
 * against). Returns the members left: 0 means the group is gone.
 */
unsigned int results_tree_remove_extent(struct results_tree *res,
					struct extent *extent);
/* Remove every member of dext and free it, under tree_mutex. */
void results_tree_free_group(struct results_tree *res,
			     struct dupe_extents *dext);

declare_alloc_tracking_header(dupe_extents)
declare_alloc_tracking_header(extent)

/*
 * print_mem_stats() for the whole model: blocks, groups, extents, filerecs.
 * Here because results-tree is the one model module that already links
 * filerec and may link hash-tree without a cycle; SQLite's figures come from
 * the caller (dbfile_memory_usage()), as model and hashfile are peers.
 */
void model_mem_stats(uint64_t sqlite_used, uint64_t sqlite_highwater);

#endif /* __RESULTS_TREE__ */
