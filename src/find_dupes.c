/*
 * find_dupes.c
 *
 * Implementation of duplicate extent search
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
 *
 * Authors: Mark Fasheh <mfasheh@suse.de>
 */

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#include <inttypes.h>

#include "csum.h"
#include "test_hooks.h"
#include "rbtree.h"
#include "list.h"
#include "filerec.h"
#include "hash-tree.h"
#include "dbfile.h"
#include "results-tree.h"
#include "debug.h"
#include "util.h"
#include "term.h"
#include "progress.h"
#include "threads.h"
#include "tsan.h"

#include "find_dupes.h"

/*
 * The search's pool, and its slice of the run's configuration: copied by
 * extents_search_init(), read by the workers and find_additional_dedupe().
 */
static struct {
	struct threads_pool	pool;
	struct search_params	params;
} search;


/*
 * Test hook (DUPEREMOVE_SEARCH_DELAY_MS): hold each worker back so the producer
 * reliably wins the race the wait above exists to prevent. Without it the
 * window is microseconds wide and reproduces in only a few percent of runs.
 * Unset in normal use, so this costs a predictable-branch load per file.
 */
static useconds_t search_delay_us;

static inline unsigned long block_len(struct file_block *block)
{
	/* Block is not near the end of file */
	if (block->b_loff + blocksize <= block->b_file->size)
		return blocksize;

	/* Block is at the end, or passed the end .. should not happen */
	if (block->b_loff >= block->b_file->size)
		return 0;

	/* We are in the last "blocksize" part of the file */
	return (block->b_file->size - block->b_loff) % blocksize;
}

static void record_match(struct results_tree *res, unsigned char *digest,
			 struct filerec *orig, struct filerec *walk,
			 struct file_block **start, struct file_block **end)
{
	int ret;
	uint64_t soff[2], eoff[2];
	struct filerec *recs[2];
	uint64_t len;

	abort_on(start[0]->b_file != orig);
	abort_on(start[1]->b_file != walk);

	recs[0] = start[0]->b_file;
	recs[1] = start[1]->b_file;

	soff[0] = start[0]->b_loff;
	soff[1] = start[1]->b_loff;

	eoff[0] = block_len(end[0]) + end[0]->b_loff - 1;
	eoff[1] = block_len(end[1]) + end[1]->b_loff - 1;

	len = eoff[0] - soff[0] + 1;

	ret = insert_result(res, digest, recs, soff, eoff);
	if (ret) {
		uint64_t sq_used, sq_highwater;

		abort_on(ret != ENOMEM); /* Only error possible here. */
		eprintf("Out of memory while processing results\n");
		dbfile_memory_usage(&sq_used, &sq_highwater);
		model_mem_stats(sq_used, sq_highwater);
		exit(ENOMEM);
	}

	if (debug) {
		declare_display_path(dorig, orig->filename);
		declare_display_path(dwalk, walk->filename);

		dprintf("Duplicated extent of %llu blocks in files:\n%s\t\t%s\n",
			(unsigned long long)len / blocksize, dorig, dwalk);
	}

	dprintf("%llu-%llu\t\t%llu-%llu\n",
		(unsigned long long)soff[0] / blocksize,
		(unsigned long long)eoff[0] / blocksize,
		(unsigned long long)soff[1] / blocksize,
		(unsigned long long)eoff[1] / blocksize);
}


static inline struct file_block *get_next_block(struct file_block *b)
{
	struct rb_node *node;

	node = rb_next(&b->b_file_next);

	abort_on(!node);

	return rb_entry(node, struct file_block, b_file_next);
}

static inline int end_of_block_list(struct file_block *b)
{
	return !rb_next(&b->b_file_next);
}

/*
 * We search search_len bytes. If search_len == UINT64_MAX
 * then we'll search until end of file.
 */
static int compare_extents(struct filerec *orig_file,
			   struct file_block *orig_file_block,
			   struct filerec *walk_file,
			   struct file_block *walk_file_block,
			   uint64_t search_len,
			   struct results_tree *res)
{
	struct file_block *orig = orig_file_block;
	struct file_block *block = walk_file_block;
	struct file_block *start[2];
	struct file_block *end[2] = { NULL, NULL };
	uint64_t extent_end;
	struct running_checksum *csum;
	unsigned char match_id[DIGEST_LEN] = {0, };
	uint64_t orig_blkno, walk_blkno, match_end;
	bool matchmore = true;

	extent_end = block->b_loff + search_len - 1;

next_match:
	/*
	 * Fast-forward to a match, if we can find one. This doesn't
	 * run on the first match as callers start the search on
	 * identical blocks. We might also exit without finding any
	 * match start.
	 */
	while (block->b_parent != orig->b_parent && block->b_loff < extent_end) {
		/*
		 * Check that we don't walk off either tree
		 */
		if (end_of_block_list(orig) || end_of_block_list(block))
			return 0;

		orig = get_next_block(orig);
		block = get_next_block(block);
	}
	/*
	 * *After* the fast-forward, not before: the match starts where the
	 * digests start agreeing. Recording the pre-skip position instead
	 * hands the kernel a range whose bytes differ, which it byte-verifies
	 * and refuses whole - taking the genuinely matching tail down with it.
	 */
	start[0] = orig;
	start[1] = block;
	/*
	 * XXX: There's no need for this, we ought to just generate a
	 * unique identifier for our tree.
	 */
	csum = start_running_checksum();

	while (block->b_parent == orig->b_parent && block->b_loff < extent_end) {
		end[0] = orig;
		end[1] = block;

		add_to_running_checksum(csum, block->b_parent->dl_hash,
					DIGEST_LEN);

		if (end_of_block_list(orig) || end_of_block_list(block)) {
			matchmore = false;
			break;
		}

		orig_blkno = orig->b_loff;
		walk_blkno = block->b_loff;

		orig = get_next_block(orig);
		block = get_next_block(block);

		/*
		 * Check that our next blocks are contiguous wrt the
		 * old ones. If they aren't, then this has to be the
		 * end of our extent.
		 */
		if (orig->b_loff != (orig_blkno + blocksize) ||
		    block->b_loff != (walk_blkno + blocksize)) {
			matchmore = false;
			break;
		}
	}

	finish_running_checksum(csum, match_id);

	/*
	 * No matches - we never even entered the search loop. This
	 * would happen if we were called on two start blocks that do
	 * not have a match.
	 */
	if (!end[0])
		return 0;

	/*
	 * Our options:
	 *
	 * - limit searches and matches to length of original
	 *   extent (what we do now)
	 *
	 * - don't limit search or matches at all (what we have in
         *   walk_dupe_block())
	 */
	match_end = block_len(end[1]) + end[1]->b_loff - 1;
	if (match_end <= extent_end)
		record_match(res, match_id, orig_file, walk_file, start, end);
	else
		return 0;

	if (matchmore) {
		if (end_of_block_list(end[0]) || end_of_block_list(end[1]))
			return 0;

		if (block->b_loff > extent_end)
			return 0;

		orig = get_next_block(end[0]);
		block = get_next_block(end[1]);

		end[0] = end[1] = NULL;

		goto next_match;
	}
	return 0;
}

static int search_extent(struct filerec *file, struct file_extent *extent,
			 struct results_tree *dupe_extents)
{
	int ret = 0;
	struct file_block *block, *found_block;
	struct filerec *found_file;
	struct dupe_blocks_list *blocklist;

	block = find_filerec_block(file, extent->loff);
	/* No dupe block so no possible dupe. */
	if (!block)
		return 0;

	blocklist = block->b_parent;

	list_for_each_entry(found_block, &blocklist->dl_list, b_list) {
		if (found_block == block)
			continue;

		found_file = found_block->b_file;
		if (!search.params.same_file && file == found_file)
			continue;

		/*
		 * TODO: Allow us to solve for a dupe that straddles
		 * two extents.
		 */
		ret = compare_extents(file, block, found_file,
				      found_block, extent->len,
				      dupe_extents);
		if (ret)
			break;
		ret = 0;
	}
	return ret;
}

/*
 * Find any file extents which have not been duped and see if we can
 * match them up inside of any of our already duped extents.
 *
 * We don't yet catch the case where a non duped extent straddles more
 * than one extent.
 */
static void search_file_extents(struct filerec *file, struct results_tree *dupe_extents)
{
	int ret;
	static __thread struct dbhandle *db = NULL;
	_cleanup_(freep) struct file_extent *extents = NULL;
	struct file_extent *extent;
	unsigned int num_extents, i;

	if (!db) {
		db = dbfile_open_handle_thread(&search.pool,
					       search.params.hashfile);

		if (!db) {
			eprintf("ERROR: Couldn't open db file %s\n",
				search.params.hashfile == NULL ? "(null)" :
				search.params.hashfile);
			return;
		}
		/* Up to search_threads of these run at once; a smaller per-connection
		 * cache bounds peak RSS on large hashfiles. The hot index/DB pages
		 * stay warm in the shared OS page cache, so the joins keep their
		 * speed. */
		dbfile_set_cache_kb(db, DB_CACHE_KB_SEARCH);
	}

	/*
	 * Pick a non-deduped extent from file. The extent info
	 * returned here is what was given to us by fiemap.
	 */
	ret = dbfile_load_nondupe_file_extents(db, file->fileid, &extents,
					       &num_extents);
	if (ret || !num_extents)
		return;

	if (debug) {
		declare_display_path(disp, file->filename);

		dprintf("search_file_extents: %s (size=%"PRIu64" ret %d num_extents: "
			"%u\n", disp, file->size, ret, num_extents);
	}
	for(i = 0; i < num_extents; i++) {
		extent = &extents[i];
		dprintf("search_file_extents:   nondupe extent # %d loff %"
			PRIu64" len %"PRIu64" poff %"PRIu64"\n",
			i, extent->loff, extent->len, extent->poff);
		/*
		 * XXX: Here we should collapse contiguous extents
		 * into one larger one
		 */
	}
	for(i = 0; i < num_extents; i++) {
		extent = &extents[i];

		ret = search_extent(file, extent, dupe_extents);
		if (ret)
			return;
	}
}

struct cmp_ctxt {
	struct filerec *file;
	struct results_tree *dupe_extents;
};

/*
 * Signature must match struct threads_pool's worker exactly: pool_trampoline()
 * calls it through void (*)(void *, void *), and calling a function through a
 * pointer of a different type is UB -- clang's -fsanitize=function traps it.
 * It went unseen while GLib called the worker directly (an uninstrumented
 * library), which is why the trampoline is what surfaced it.
 */
static void find_dupes_thread(void *item, void *priv [[maybe_unused]])
{
	struct cmp_ctxt *ctxt = item;

	struct results_tree *dupe_extents = ctxt->dupe_extents;
	struct filerec *file = ctxt->file;

	free(ctxt);

	if (search_delay_us)
		usleep(search_delay_us);	/* test hook, see above */

	search_file_extents(file, dupe_extents);

	/*
	 * Always bump the processed count, regardless of
	 * the function's outcome.
	 */
	psearch_update_processed_count(1);
}

int find_additional_dedupe(struct results_tree *dupe_extents)
{
	int ret = 0;
	unsigned long long searched = 0;
	struct filerec *file;

	qprintf("Using %u threads to search within extents for "
		"additional dedupe. This process will take some time, during "
		"which oans can safely be ctrl-c'd.\n", search.params.nthreads);

	psearch_run(allocs_filerec.num);

	list_for_each_entry(file, &filerec_head, rec_list) {
		/*
		 * This is an empty file - or maybe an error somewhere ?
		 * Anyway, let's skip it and mark it as "processed"
		 */
		if (file->size == 0) {
			psearch_update_processed_count(1);
			continue;
		}

		/*
		 * No duplicate block in this window, so search_extent() can
		 * find nothing - but only after a get_nondupe_extents query.
		 * Whole-file and extent group members of this window are on
		 * the list too, and most of them have no block here.
		 */
		if (RB_EMPTY_ROOT(&file->block_tree)) {
			psearch_update_processed_count(1);
			continue;
		}
		searched++;

		struct cmp_ctxt *ctxt = malloc(sizeof(*ctxt));

		if (!ctxt) {
			ret = ENOMEM;
			break;		/* still wait for what we pushed */
		}

		ctxt->file = file;
		ctxt->dupe_extents = dupe_extents;

		threads_pool_push(&search.pool, ctxt);
	}

	/*
	 * Wait for the workers before returning - including on the error paths
	 * above, hence the breaks rather than bare returns.
	 *
	 * Each worker holds a struct filerec * taken from the global list. Our
	 * caller is the streaming dedupe producer, which goes straight back to
	 * sealing and reaping batches, and reaping drops the batch's filerec refs
	 * (free_batch -> filerec_put -> free). Returning with work still in
	 * flight therefore lets a worker dereference a filerec the producer has
	 * already freed (#123).
	 *
	 * psearch_join() does not cover this: in the dedupe phase it returns
	 * immediately, and otherwise it joins the progress printer, not the pool
	 * - it only ever outlasted the workers by accident.
	 */
	threads_pool_wait_idle(&search.pool);

	psearch_join();

	dprintf("find_additional_dedupe: searched %llu of %llu filerecs\n",
		searched, num_filerecs);

	return ret;
}

/*
 * True when no search worker is running. The dedupe producer asserts this
 * before freeing a batch's filerecs (#123): find_additional_dedupe() already
 * guarantees it on return, and asserting turns a reintroduced early return into
 * an abort at the point of the violation instead of a silent read of freed
 * memory.
 */
bool extents_search_idle(void)
{
	return threads_pool_is_idle(&search.pool);
}

void extents_search_init(const struct search_params *p)
{
	const char *delay = test_hook(HOOK_SEARCH_DELAY_MS);

	if (delay)
		search_delay_us = (useconds_t)strtoul(delay, NULL, 10) * 1000;

	search.params = *p;
	setup_pool(&search.pool, find_dupes_thread, NULL, search.params.nthreads);
}

void extents_search_free(void)
{
	free_pool(&search.pool);
}
