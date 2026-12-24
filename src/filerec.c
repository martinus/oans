/*
 * filerec.c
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
 * Authors: Mark Fasheh <mfasheh@suse.de>
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>

#include "util.h"
#include "term.h"
#include "rbtree.h"
#include "debug.h"
#include "memstats.h"
#include "fiemap.h"
#include "ownership.h"

#include "filerec.h"

static GMutex filerec_fd_mutex;
struct list_head filerec_head = LIST_HEAD_INIT(filerec_head);

static struct rb_root filerec_by_fileid = RB_ROOT;
unsigned long long num_filerecs = 0ULL;

/*
 * The registry - filerec_head, filerec_by_fileid, num_filerecs, and every
 * filerec's refs - has no lock: one thread, the dedupe phase's producer, uses
 * it. init_filerec() records which, and a build with ownership checks
 * (ownership.h) aborts when another thread creates, finds, refs or frees a
 * filerec. Workers only read a filerec's fields, and open and close it under
 * filerec_fd_mutex.
 */
#define	RULE_REGISTRY	"L6: only the producer thread creates, finds, refs " \
			"or frees a filerec"
#ifdef OANS_OWNERSHIP_CHECKS
static struct thread_owner registry_owner;
#endif

declare_alloc_tracking(filerec);
declare_alloc_tracking(filerec_token);

void init_filerec(void)
{
	INIT_LIST_HEAD(&filerec_head);
	owner_claim(&registry_owner);
}

struct filerec_token *find_filerec_token_rb(struct rb_root *root,
					    struct filerec *val)
{
	struct rb_node *n = root->rb_node;
	struct filerec_token *t;

	while (n) {
		t = rb_entry(n, struct filerec_token, t_node);

		if (t->t_file > val)
			n = n->rb_left;
		else if (t->t_file < val)
			n = n->rb_right;
		else
			return t;
	}
	return NULL;
}

void insert_filerec_token_rb(struct rb_root *root,
			     struct filerec_token *token)
{
	struct rb_node **p = &root->rb_node;
	struct rb_node *parent = NULL;
	struct filerec_token *tmp;

	while (*p) {
		parent = *p;

		tmp = rb_entry(parent, struct filerec_token, t_node);

		if (tmp->t_file > token->t_file)
			p = &(*p)->rb_left;
		else if (tmp->t_file < token->t_file)
			p = &(*p)->rb_right;
		else
			abort_lineno(); /* We should never find a duplicate */
	}

	rb_link_node(&token->t_node, parent, p);
	rb_insert_color(&token->t_node, root);
}

void filerec_token_free(struct filerec_token *token)
{
	if (token)
		free_filerec_token(token);
}

static void filerec_token_init(struct filerec_token *token,
			       struct filerec *file)
{
	rb_init_node(&token->t_node);
	token->t_file = file;
}

struct filerec_token *filerec_token_new(struct filerec *file)
{
	struct filerec_token *token = malloc_filerec_token();

	if (token) {
		filerec_token_init(token, file);
	}
	return token;
}

static int cmp_filerecs(struct filerec *file1, int64_t file2_fileid)
{
	if (file1->fileid < file2_fileid)
		return -1;
	else if (file1->fileid > file2_fileid)
		return 1;
	return 0;
}

static void insert_filerec(struct filerec *file)
{
	int c;
	struct rb_node **p = &filerec_by_fileid.rb_node;
	struct rb_node *parent = NULL;
	struct filerec *tmp;

	while (*p) {
		parent = *p;

		tmp = rb_entry(parent, struct filerec, fileid_node);

		c = cmp_filerecs(tmp, file->fileid);
		if (c < 0)
			p = &(*p)->rb_left;
		else if (c > 0)
			p = &(*p)->rb_right;
		else
			abort_lineno(); /* We should never find a duplicate */
	}

	rb_link_node(&file->fileid_node, parent, p);
	rb_insert_color(&file->fileid_node, &filerec_by_fileid);
	return;
}

struct filerec *filerec_find(int64_t fileid)
{
	int c;
	struct rb_node *n = filerec_by_fileid.rb_node;
	struct filerec *file;

	confined_to(&registry_owner, RULE_REGISTRY);
	while (n) {
		file = rb_entry(n, struct filerec, fileid_node);

		c = cmp_filerecs(file, fileid);
		if (c < 0)
			n = n->rb_left;
		else if (c > 0)
			n = n->rb_right;
		else
			return file;
	}
	return NULL;
}

static struct filerec *filerec_alloc_insert(const char *filename,
					    int64_t fileid,
					    uint64_t size)
{
	struct filerec *file = calloc_filerec(1);

	if (!file)
		return NULL;

	file->filename = strdup(filename);
	if (!file->filename) {
		free_filerec(file);
		return NULL;
	}

	file->fd = -1;
	file->block_tree = RB_ROOT;
	rb_init_node(&file->fileid_node);
	file->fileid = fileid;
	file->size = size;

	insert_filerec(file);
	list_add(&file->rec_list, &filerec_head);
	num_filerecs++;

	return file;
}

struct filerec *filerec_new(const char *filename, int64_t fileid,
			    uint64_t size)
{
	struct filerec *file;

	confined_to(&registry_owner, RULE_REGISTRY);
	file = filerec_alloc_insert(filename, fileid, size);
	return file;
}

static void filerec_free(struct filerec *file)
{
	if (file) {
		confined_to(&registry_owner, RULE_REGISTRY);
		/*
		 * The block-hash loader links each file_block into its file's
		 * block_tree, and the hash tree owns the blocks: free it first,
		 * or the tree is left pointing into this freed filerec (L4).
		 * Every path does - the partial-mode load frees its hash tree
		 * before the push and the report path before the next window -
		 * which is why this check, commented out upstream since 2015
		 * (free_all_filerecs() then ran with blocks still loaded), holds.
		 */
		ownership_check(RB_EMPTY_ROOT(&file->block_tree),
				"L4: free the hash tree before its filerecs");
		free(file->filename);
		list_del(&file->rec_list);

		if (!RB_EMPTY_NODE(&file->fileid_node))
			rb_erase(&file->fileid_node, &filerec_by_fileid);
		free_filerec(file);
		num_filerecs--;
	}
}

void filerec_get(struct filerec *file)
{
	confined_to(&registry_owner, RULE_REGISTRY);
	file->refs++;
}

void filerec_put(struct filerec *file)
{
	confined_to(&registry_owner, RULE_REGISTRY);
	abort_on(file->refs == 0);
	if (--file->refs == 0)
		filerec_free(file);
}

/*
 * Free every filerec no batch holds. The block-hash loader creates one for each
 * file with a duplicate block, and a file the search then matched to nothing is
 * in no group, so no batch ever takes a ref on it: it would stay on the global
 * list for the rest of the run, and every later search would walk it again.
 * Producer thread only, and only once every filerec a batch's trees reference
 * holds that batch's ref - after its push - and the hash tree is freed.
 */
void filerec_free_unreferenced(void)
{
	struct filerec *file, *tmp;

	list_for_each_entry_safe(file, tmp, &filerec_head, rec_list) {
		if (file->refs)
			continue;
		abort_on(!RB_EMPTY_ROOT(&file->block_tree));
		filerec_free(file);
	}
}

#ifdef OANS_OWNERSHIP_CHECKS
void filerec_check_unreferenced(void)
{
	struct filerec *file;

	confined_to(&registry_owner, RULE_REGISTRY);
	list_for_each_entry(file, &filerec_head, rec_list)
		ownership_check(file->refs == 0,
				"a filerec is still referenced when the dedupe "
				"phase ends (every batch drops its refs at its "
				"reap)");
}
#endif

void free_all_filerecs(void)
{
	struct filerec *file, *tmp;

	list_for_each_entry_safe(file, tmp, &filerec_head, rec_list) {
		filerec_free(file);
	}
}

/*
 * Open the scanned file for reading: the same file, or FILEREC_REPLACED. The
 * dedupe may run long after the scan, and anything can be at the name by then,
 * so this opens as the scan does (open_listed(), scan_walk.c): O_NONBLOCK, or
 * a FIFO waits for a writer that never comes; O_NOFOLLOW, or a symlink brings
 * in a file outside the tree; and what it opened must be a regular file. The
 * inode number catches the rest, a directory above it swapped for a symlink
 * included. O_NOATIME, which only the owner may ask, so an EPERM is retried
 * without it.
 *
 * O_NONBLOCK stays set: it means nothing on a regular file. Returns 0 and *fd,
 * or an errno.
 */
static int open_scanned(const struct filerec *file,
			const struct dedupe_io_ops *io, int *fd)
{
	const int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK;
	struct stat st;
	int ret = 0;

	*fd = io->longpath_open(file->filename, flags | O_NOATIME);
	if (*fd == -1 && errno == EPERM)
		*fd = io->longpath_open(file->filename, flags);
	if (*fd == -1) {
		/* A symlink; a socket. */
		if (errno == ELOOP || errno == ENXIO)
			return FILEREC_REPLACED;
		return errno;
	}

	if (io->fstat(*fd, &st))
		ret = errno;
	else if (!S_ISREG(st.st_mode) ||
		 (file->ino && st.st_ino != file->ino))
		ret = FILEREC_REPLACED;
	if (ret) {
		io->close(*fd);
		*fd = -1;
	}
	return ret;
}

/*
 * Won't show error if quiet is true and the file does not exist, or is not the
 * one scanned any more
 */
int filerec_open(struct filerec *file, bool quiet,
		 const struct dedupe_io_ops *io)
{
	int ret = 0;
	int fd;

	g_mutex_lock(&filerec_fd_mutex);
	if (file->fd_refs == 0) {
		abort_on(file->fd != -1);

		ret = open_scanned(file, io, &fd);
		if (ret) {
			if ((ret != ENOENT && ret != FILEREC_REPLACED) ||
			    !quiet) {
				declare_display_path(disp, file->filename);

				eprintf("Error %d: %s while opening \"%s\"\n",
					ret, strerror(ret),
					disp);
			}
			goto out_unlock;
		}

		file->fd = fd;
	}
	file->fd_refs++;
out_unlock:
	g_mutex_unlock(&filerec_fd_mutex);

	return ret;
}

void filerec_close(struct filerec *file, const struct dedupe_io_ops *io)
{
	g_mutex_lock(&filerec_fd_mutex);
	abort_on(file->fd == -1);
	abort_on(file->fd_refs == 0);

	file->fd_refs--;

	if (file->fd_refs == 0) {
		io->close(file->fd);
		file->fd = -1;
	}
	g_mutex_unlock(&filerec_fd_mutex);
}

int filerec_open_once(struct filerec *file,
		      struct open_once *open_files)
{
	int ret;
	struct filerec_token *token;

	if (find_filerec_token_rb(&open_files->root, file))
		return 0;

	token = filerec_token_new(file);
	if (!token)
		return ENOMEM;

	ret = filerec_open(file, true, open_files->io);
	if (ret) {
		filerec_token_free(token);
		return ret;
	}

	insert_filerec_token_rb(&open_files->root, token);

	return 0;
}

void filerec_close_open_list(struct open_once *open_files)
{
	struct filerec_token *t;
	struct rb_node *n = rb_first(&open_files->root);

	while (n) {
		t = rb_entry(n, struct filerec_token, t_node);

		filerec_close(t->t_file, open_files->io);
		rb_erase(&t->t_node, &open_files->root);
		filerec_token_free(t);

		n = rb_first(&open_files->root);
	}
}

