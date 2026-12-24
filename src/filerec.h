/*
 * filerec.h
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

#ifndef __FILEREC__
#define __FILEREC__

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <glib.h>
#include <bsd/sys/queue.h>
#include "list.h"
#include "rbtree.h"
#include "dedupe_io.h"
#include "memstats.h"

/* Doubly-linked (kernel list_head) so an individual filerec can be removed in
 * O(1): the streaming dedupe phase frees filerecs per batch, in load order, not
 * head-first, so a singly-linked list's O(n) removal made teardown O(n^2). */
extern struct list_head filerec_head;

extern unsigned long long num_filerecs;

struct filerec {
	int		fd;			/* file descriptor */
	unsigned int	fd_refs;			/* fd refcount */
	/*
	 * Lifetime refcount, distinct from fd_refs. In the streaming dedupe
	 * phase a filerec can be referenced by more than one in-flight batch
	 * (e.g. a cross-window anchor); each batch that loads it holds one ref,
	 * taken when the batch is pushed (not when it is loaded: between the
	 * two a filerec new to the batch has none), and drops it at its reap.
	 * All get/put happen on the single producer thread, so this needs no
	 * lock (checked in a build with ownership checks, filerec.c).
	 * filerec_new() starts at 0.
	 */
	unsigned int	refs;

	char	*filename;		/* path to file */
	int64_t fileid;
	/* The inode the scan recorded, set by the loaders; 0 is not checked. */
	uint64_t		ino;
	/* The kernel refused it as a destination when last asked
	 * (FILE_DEDUPE_REFUSED); set by the loaders too. */
	bool			refused;
	/* Part of it is a hole (FILE_HAS_HOLE), as of the load; likewise. */
	bool			has_hole;
	/* Its extent hashes are worth keeping when a dedupe finds the file on
	 * the target's storage: it has some, and is no snapshot's; likewise. */
	bool			may_keep;

	struct rb_node		fileid_node;

	uint64_t		size;
	struct rb_root		block_tree;	/* root for hash blocks tree */
	struct list_head	block_files;	/* hash_tree->files, while
						 * block_tree has a block */

	struct list_head	rec_list;	/* all filerecs */
};

/* Empty the registry; the calling thread owns it from now on (filerec.c). */
void init_filerec(void);
void free_all_filerecs(void);

struct filerec *filerec_new(const char *filename, int64_t fileid,
			    uint64_t size);
struct filerec *filerec_find(int64_t fileid);

/*
 * Lifetime refcount (see struct filerec::refs). filerec_put() frees the filerec
 * when its count reaches zero. Producer-thread only; not thread-safe by design.
 */
void filerec_get(struct filerec *file);
void filerec_put(struct filerec *file);
void filerec_free_unreferenced(void);

/*
 * Abort unless no filerec holds a reference: true once the dedupe phase reaped
 * its last batch. Only in a build with ownership checks (ownership.h).
 */
#ifdef OANS_OWNERSHIP_CHECKS
void filerec_check_unreferenced(void);
#else
static inline void filerec_check_unreferenced(void) { }
#endif

/*
 * Open and close the file through `io` (dedupe_io.h): the dedupe phase's table,
 * dedupe_io_sys outside a test. A file is closed through the table it was
 * opened with. The open answers 0 or an errno, FILEREC_REPLACED for a name that
 * no longer holds the regular file the scan recorded.
 */
#define	FILEREC_REPLACED	ESTALE
int filerec_open(struct filerec *file, bool quiet,
		 const struct dedupe_io_ops *io);
void filerec_close(struct filerec *file, const struct dedupe_io_ops *io);

/* Files opened through `io`, each at most once; closed all at once. */
struct open_once {
	struct rb_root			root;
	const struct dedupe_io_ops	*io;
};
#define	OPEN_ONCE_INIT(_io)	(struct open_once) { RB_ROOT, (_io) }
#define OPEN_ONCE(name, _io)	struct open_once name = OPEN_ONCE_INIT(_io)

int filerec_open_once(struct filerec *file,
		      struct open_once *open_files);
void filerec_close_open_list(struct open_once *open_files);

/*
 * Track unique filerecs in a tree. Two places in the code use this:
 *	- filerec comparison tracking in filerec.c
 *	- conversion of large dupe lists in hash-tree.c
 * User has to define an rb_root, and a "free all" function.
 */
struct filerec_token {
	struct filerec	*t_file;
	struct rb_node	t_node;
};
struct filerec_token *find_filerec_token_rb(struct rb_root *root,
					    struct filerec *val);
void insert_filerec_token_rb(struct rb_root *root,
			     struct filerec_token *token);
void filerec_token_free(struct filerec_token *token);
struct filerec_token *filerec_token_new(struct filerec *file);

declare_alloc_tracking_header(filerec)
declare_alloc_tracking_header(filerec_token)

#endif /* __FILEREC__ */
