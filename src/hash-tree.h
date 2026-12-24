/*
 * hash-tree.h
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

#ifndef __HASH_TREE__
#define __HASH_TREE__
#include <stdint.h>

#include "csum.h"
#include "debug.h"
#include "list.h"
#include "rbtree.h"

#include "file_flags.h"
#include "memstats.h"

struct hash_tree {
	struct rb_root	root;
	uint64_t	num_blocks;
	uint64_t	num_hashes;
	struct list_head	files;	/* filerecs that have a block here, by
					 * filerec->block_files; the order in
					 * which their first one came */
	uint64_t	num_files;
};

struct dupe_blocks_list {
	struct rb_node		dl_node; /* sorted by hash */

	unsigned long long	dl_num_elem;
	struct list_head	dl_list;

	unsigned char		dl_hash[DIGEST_LEN];
};

struct file_block {
	struct dupe_blocks_list	*b_parent;
	struct filerec	*b_file;
	uint64_t	b_loff;

	/*
	 * The partial search's (find_dupes.c): the worker that has b_file sets
	 * the state to BLOCK_TODO; the rest is the producer's, after them.
	 */
	enum block_state {
		BLOCK_STAYS = 0,	/* for good, may be a source */
		BLOCK_TODO,		/* not decided yet */
		BLOCK_MOVED,		/* in a recorded run, onto another */
	} __attribute__((packed)) b_state;
	uint8_t		b_uses;		/* as a source of area b_used_by */
	uint32_t	b_used_by;	/* an area's number in the search */

	/* All blocks with this hash: on dupe_blocks_list->dl_list. */
	struct list_head	b_list;

	struct rb_node		b_file_next; /* filerec->block_tree, by b_loff */
};

struct dupe_blocks_list *find_block_list(struct hash_tree *tree,
					 unsigned char *digest);

int insert_hashed_block(struct hash_tree *tree, unsigned char *digest,
			struct filerec *file, uint64_t loff);
int remove_hashed_block(struct hash_tree *tree, struct file_block *block);
/* The file's first block at or after @loff, or NULL. */
struct file_block *first_filerec_block_from(struct filerec *file,
					    uint64_t loff);

void init_hash_tree(struct hash_tree *tree);
void free_hash_tree(struct hash_tree *tree);
declare_alloc_tracking_header(file_block)
declare_alloc_tracking_header(dupe_blocks_list)

#endif /* __HASH_TREE__ */
