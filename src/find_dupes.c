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
#include <stdatomic.h>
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
	unsigned int		seq_lo;	/* the window's; older files stay */
	atomic_bool		failed;	/* a worker skipped a file it had to search */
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

/*
 * Record a run: @start to @end of the source ([0]) and of the blocks that move
 * onto it ([1]). A group's first member is the one the others are deduped
 * onto, so the source goes in first; and the digest covers where the source
 * is, so that two runs of equal content never share a group: one source would
 * move onto the other and leave its own copies behind.
 */
static void record_match(struct results_tree *res, struct running_checksum *csum,
			 struct file_block **start, struct file_block **end)
{
	int ret;
	uint64_t soff[2], eoff[2];
	struct filerec *recs[2];
	unsigned char digest[DIGEST_LEN];
	uint64_t len;

	recs[0] = start[0]->b_file;
	recs[1] = start[1]->b_file;

	soff[0] = start[0]->b_loff;
	soff[1] = start[1]->b_loff;

	eoff[0] = block_len(end[0]) + end[0]->b_loff - 1;
	eoff[1] = block_len(end[1]) + end[1]->b_loff - 1;

	len = eoff[0] - soff[0] + 1;

	add_to_running_checksum(csum, (unsigned char *)&recs[0]->fileid,
				sizeof(recs[0]->fileid));
	add_to_running_checksum(csum, (unsigned char *)&soff[0],
				sizeof(soff[0]));
	running_checksum_digest(csum, digest);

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
		declare_display_path(dorig, recs[0]->filename);
		declare_display_path(dwalk, recs[1]->filename);

		dprintf("Duplicated extent of %llu blocks in files:\n%s\t\t%s\n",
			(unsigned long long)len / blocksize, dorig, dwalk);
	}

	dprintf("%llu-%llu\t\t%llu-%llu\n",
		(unsigned long long)soff[0] / blocksize,
		(unsigned long long)eoff[0] / blocksize,
		(unsigned long long)soff[1] / blocksize,
		(unsigned long long)eoff[1] / blocksize);
}

/* The block after @b in its file, or NULL. */
static inline struct file_block *next_block(struct file_block *b)
{
	struct rb_node *node = rb_next(&b->b_file_next);

	return node ? rb_entry(node, struct file_block, b_file_next) : NULL;
}

/* The same, but NULL too when it does not follow @b directly. */
static inline struct file_block *adjacent_block(struct file_block *b)
{
	struct file_block *next = next_block(b);

	return next && next->b_loff == b->b_loff + blocksize ? next : NULL;
}

/* The block directly before @b if it has the same content, or NULL. */
static inline struct file_block *same_block_before(struct file_block *b)
{
	struct rb_node *node = rb_prev(&b->b_file_next);
	struct file_block *prev;

	if (!node)
		return NULL;
	prev = rb_entry(node, struct file_block, b_file_next);
	return prev->b_loff + blocksize == b->b_loff &&
	       prev->b_parent == b->b_parent ? prev : NULL;
}

/*
 * How many of a block's copies the search for a source looks at. A block of
 * zeroes can have millions; the first one in the list is always a source,
 * unless this area is or has used it.
 */
#define SEARCH_MAX_COPIES	64

/*
 * How often blocks of one area, neighbours of equal content, move onto one
 * source block. Without a limit a single block of zeroes at the start of the
 * list becomes the storage of every block of a large zeroed area, one request
 * and one reference each.
 */
#define SEARCH_MAX_USES		16

/* Whether blocks of the area with number @area may move onto @b. */
static bool may_be_source(const struct file_block *b, unsigned int area)
{
	if (b->b_state != BLOCK_FIXED && b->b_state != BLOCK_KEPT)
		return false;
	return b->b_used_by != area || b->b_uses < SEARCH_MAX_USES;
}

/*
 * How many blocks from @x on could move onto those from @src on. When @src is
 * a little before @x in the same file, the run can reach @x itself: more
 * blocks than lie between the two then repeat with that distance.
 */
static uint64_t run_length(struct file_block *x, struct file_block *src,
			   unsigned int area)
{
	const struct filerec *file = x->b_file;
	const uint64_t from = x->b_loff;
	const bool may_overlap = src->b_file == file && src->b_loff < from;
	uint64_t n = 0;

	while (x && src && x->b_state == BLOCK_TODO &&
	       x->b_parent == src->b_parent) {
		if (!may_be_source(src, area) &&
		    !(may_overlap && src->b_loff >= from &&
		      src->b_state == BLOCK_TODO))
			break;
		n++;
		x = adjacent_block(x);
		src = adjacent_block(src);
	}
	return n;
}

/* Move @n blocks from @x on onto those from @src on. Returns the next one. */
static struct file_block *move_run(struct file_block *x, struct file_block *src,
				   uint64_t n, unsigned int area,
				   struct results_tree *res)
{
	struct file_block *start[2] = { src, x }, *end[2] = { src, x };
	struct running_checksum csum;

	running_checksum_init(&csum);
	for (; n; n--) {
		end[0] = src;
		end[1] = x;
		x->b_state = BLOCK_MOVED;
		if (src->b_used_by != area) {
			src->b_used_by = area;
			src->b_uses = 0;
		}
		src->b_uses++;
		add_to_running_checksum(&csum, x->b_parent->dl_hash, DIGEST_LEN);
		x = next_block(x);
		src = next_block(src);
	}
	record_match(res, &csum, start, end);
	return x;
}

/*
 * What to do with the blocks of a run: @keep of them stay, then @move move onto
 * those from @src on, @step at a time.
 *
 * The kernel refuses a range that overlaps its source. So a run longer than the
 * distance to its source, which then repeats with that distance (zeroes: any),
 * is moved in steps, SEARCH_MAX_USES at the most: of a large area enough stays
 * to do with that many.
 */
struct run_use {
	struct file_block	*src;
	uint64_t		keep;
	uint64_t		move;
	uint64_t		step;
};

static struct run_use use_run(const struct file_block *x, struct file_block *src,
			      uint64_t len)
{
	struct run_use use = { .src = src, .move = len, .step = len };
	uint64_t dist, most;

	if (src->b_file != x->b_file || src->b_loff > x->b_loff)
		return use;
	dist = (x->b_loff - src->b_loff) / blocksize;
	if (len <= dist)
		return use;
	most = dist * (SEARCH_MAX_USES + 1);
	use.step = (dist + len + most - 1) / most * dist;
	use.keep = use.step - dist;
	use.move = len - use.keep;
	return use;
}

/*
 * Settle the blocks from @x, a BLOCK_TODO one, on: they move onto what is the
 * longest run among @x's copies, or @x stays. Returns the block to go on with.
 *
 * Every copy looked at costs no more than about twice the steps of the blocks
 * that are settled, so the whole search is linear in the blocks.
 */
static struct file_block *settle_run(struct file_block *x, unsigned int area,
				     struct results_tree *res)
{
	struct file_block *copy, *before = NULL;
	struct run_use use, best = { 0 };
	unsigned int looked_at = 0;

	list_for_each_entry(copy, &x->b_parent->dl_list, b_list) {
		if (++looked_at > SEARCH_MAX_COPIES)
			break;
		if (!search.params.same_file && copy->b_file == x->b_file)
			continue;
		if (!may_be_source(copy, area))		/* @x is not one yet */
			continue;
		use = use_run(x, copy, run_length(x, copy, area));
		if (use.move > best.move)
			best = use;
	}

	/* What is left of an area that used up its sources moves onto itself. */
	if (!best.src && search.params.same_file)
		before = same_block_before(x);
	if (before && may_be_source(before, area))
		best = use_run(x, before, run_length(x, before, area));

	if (!best.src) {
		x->b_state = BLOCK_KEPT;
		return next_block(x);
	}
	for (; best.keep; best.keep--) {
		x->b_state = BLOCK_KEPT;
		x = next_block(x);
	}
	for (; best.move > best.step; best.move -= best.step)
		x = move_run(x, best.src, best.step, area, res);
	return move_run(x, best.src, best.move, area, res);
}

/*
 * Decide for every BLOCK_TODO block whether it stays or which block it moves
 * onto. One thread, one file after the other: a block moves only onto one that
 * stays for good, so it does not matter in which order the groups are deduped,
 * and all copies of a block end up on the first one that stayed.
 */
static void settle_blocks(struct results_tree *res)
{
	struct filerec *file;
	unsigned int area = 0;

	/* Oldest first, the order of the copy lists: SEARCH_MAX_COPIES counts
	 * on the first entry being settled. */
	list_for_each_entry_reverse(file, &filerec_head, rec_list) {
		struct file_block *b = first_filerec_block_from(file, 0);

		while (b) {
			if (b->b_state != BLOCK_TODO) {
				b = next_block(b);
				continue;
			}
			if (!same_block_before(b))
				area++;
			b = settle_run(b, area, res);
		}
	}
}

/*
 * Mark the blocks of @file that lie whole in the @n extents, which are in the
 * order of their offsets, for settle_blocks(). Extents that follow each other
 * count as one: a block or a run may lie across them.
 */
static void mark_blocks(struct filerec *file, const struct file_extent *extents,
			unsigned int n)
{
	for (unsigned int i = 0; i < n; ) {
		uint64_t end = extents[i].loff + extents[i].len;
		struct file_block *b = first_filerec_block_from(file,
								extents[i].loff);

		while (++i < n && extents[i].loff == end)
			end += extents[i].len;
		for (; b && b->b_loff + block_len(b) <= end; b = next_block(b))
			b->b_state = BLOCK_TODO;
	}
}

/*
 * Find the parts of @file the block search may move: its extents that nothing
 * else shares. Not a file of an older generation: its blocks may be the storage
 * of others already. All blocks stay possible sources.
 */
static void search_file_extents(struct filerec *file)
{
	int ret;
	static __thread struct dbhandle *db = NULL;
	_cleanup_(freep) struct file_extent *extents = NULL;
	unsigned int num_extents;

	if (!db) {
		db = dbfile_open_handle_thread(&search.pool,
					       search.params.hashfile);

		if (!db) {
			eprintf("ERROR: Couldn't open db file %s\n",
				search.params.hashfile == NULL ? "(null)" :
				search.params.hashfile);
			atomic_store(&search.failed, true);
			return;
		}
		/* Up to search_threads of these run at once; a smaller per-connection
		 * cache bounds peak RSS on large hashfiles. The hot index/DB pages
		 * stay warm in the shared OS page cache, so the joins keep their
		 * speed. */
		dbfile_set_cache_kb(db, DB_CACHE_KB_SEARCH);
	}

	ret = dbfile_load_nondupe_file_extents(db, file->fileid, search.seq_lo,
					       &extents, &num_extents);
	if (ret) {
		atomic_store(&search.failed, true);
		return;
	}

	if (debug) {
		declare_display_path(disp, file->filename);

		dprintf("search_file_extents: %s (size=%"PRIu64" num_extents: "
			"%u\n", disp, file->size, num_extents);
	}
	mark_blocks(file, extents, num_extents);
}

/*
 * Signature must match struct threads_pool's worker exactly: pool_trampoline()
 * calls it through void (*)(void *, void *), and calling a function through a
 * pointer of a different type is UB -- clang's -fsanitize=function traps it.
 * It went unseen while GLib called the worker directly (an uninstrumented
 * library), which is why the trampoline is what surfaced it.
 */
static void find_dupes_thread(void *item, void *priv [[maybe_unused]])
{
	struct filerec *file = item;

	if (search_delay_us)
		usleep(search_delay_us);	/* test hook, see above */

	search_file_extents(file);

	/*
	 * Always bump the processed count, regardless of
	 * the function's outcome.
	 */
	psearch_update_processed_count(1);
}

int find_additional_dedupe(struct results_tree *dupe_extents,
			   unsigned int seq_lo)
{
	unsigned long long searched = 0;
	struct filerec *file;

	qprintf("Using %u threads to search within extents for "
		"additional dedupe. This process will take some time, during "
		"which oans can safely be ctrl-c'd.\n", search.params.nthreads);

	atomic_store(&search.failed, false);
	search.seq_lo = seq_lo;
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
		 * No duplicate block in this window, so the search can
		 * find nothing - but only after a get_nondupe_extents query.
		 * Whole-file and extent group members of this window are on
		 * the list too, and most of them have no block here.
		 */
		if (RB_EMPTY_ROOT(&file->block_tree)) {
			psearch_update_processed_count(1);
			continue;
		}
		searched++;
		threads_pool_push(&search.pool, file);
	}

	/*
	 * Wait for the workers: settle_blocks() reads what they marked.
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

	settle_blocks(dupe_extents);

	psearch_join();

	dprintf("find_additional_dedupe: searched %llu of %llu filerecs\n",
		searched, num_filerecs);

	return atomic_load(&search.failed) ? EIO : 0;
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
