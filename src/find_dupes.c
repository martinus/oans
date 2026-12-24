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


/* The block after @b in its file, or NULL. */
static inline struct file_block *next_block(struct file_block *b)
{
	struct rb_node *node = rb_next(&b->b_file_next);

	return node ? rb_entry(node, struct file_block, b_file_next) : NULL;
}

/*
 * How much block-by-block work one extent's search may do past the first gap
 * of each pair, in walks over the extent's length.
 *
 * Going on after a gap walks the extent once per copy of its first block, and
 * on repetitive data (zeroes, padding) there are as many copies as blocks:
 * without a limit that is quadratic in them. With it, the work is linear in
 * the data searched. The copies past the limit are still compared up to the
 * first gap.
 */
#define SEARCH_MAX_WALKS	64

/* The search of one extent against all the copies of its first block. */
struct extent_search {
	struct filerec		*file;
	struct file_block	*first;	/* the first one with a duplicate */
	uint64_t		end;	/* of the extent, exclusive */
	/*
	 * The extent starts with @first: a pair's steps up to its first gap
	 * are free. Otherwise every step is paid from the budget.
	 */
	bool			free_start;
	uint64_t		budget;	/* steps left, SEARCH_MAX_WALKS */
	struct file_block	*todo;	/* no unmatched block before it */
	struct results_tree	*res;
};

/* Whether a step past the first gap may be taken and can still find anything. */
static bool search_may_go_on(struct extent_search *s)
{
	while (s->todo && s->todo->b_matched)
		s->todo = next_block(s->todo);

	return s->budget > 0 && s->todo && s->todo->b_loff < s->end;
}

/*
 * Record the runs of equal blocks between the extent, from its first duplicate
 * block, and what follows @copy, another block with the same digest.
 *
 * Only blocks with a duplicate are in the trees, so the two are walked by
 * offset, not node by node: a block the other side has none for at the same
 * distance from the start is a difference, as is one with another digest. The
 * search goes on after a difference, in a new run. A recorded range must hold
 * nothing but compared blocks: the kernel byte-verifies a request and refuses
 * it whole.
 *
 * Up to the first gap every run is recorded. Past it a run takes only blocks
 * of the extent no earlier copy matched: each pair of a file's many versions
 * differs in other places, and all their overlapping runs would have the
 * dedupe phase share the same bytes again and again.
 *
 * A block that ends past the extent is not looked at, so a run going on into
 * the next extent is recorded up to the last block that fits.
 */
static void compare_extents(struct extent_search *s, struct file_block *copy)
{
	const uint64_t orig_base = s->first->b_loff;
	const uint64_t walk_base = copy->b_loff;
	struct file_block *orig = s->first, *walk = copy;
	struct file_block *start[2] = { NULL, NULL };	/* the open run's */
	struct file_block *end[2] = { NULL, NULL };
	unsigned char match_id[DIGEST_LEN];
	struct running_checksum csum;
	bool paying = !s->free_start;
	uint64_t next_off = 0;		/* where a step without a gap leads */

	while (orig && walk) {
		uint64_t orig_off = orig->b_loff - orig_base;
		uint64_t walk_off = walk->b_loff - walk_base;

		if (orig->b_loff + block_len(orig) > s->end)
			break;

		if (orig_off != next_off || walk_off != next_off)
			paying = true;
		next_off = orig_off + blocksize;
		if (paying) {
			if (!search_may_go_on(s))
				break;
			s->budget--;
		}

		if (orig_off == walk_off && orig->b_parent == walk->b_parent &&
		    !(paying && orig->b_matched)) {
			if (start[0] &&
			    orig->b_loff != end[0]->b_loff + blocksize) {
				running_checksum_digest(&csum, match_id);
				record_match(s->res, match_id, s->file,
					     copy->b_file, start, end);
				start[0] = NULL;
			}
			if (!start[0]) {
				start[0] = orig;
				start[1] = walk;
				running_checksum_init(&csum);
			}
			end[0] = orig;
			end[1] = walk;
			orig->b_matched = true;
			add_to_running_checksum(&csum, orig->b_parent->dl_hash,
						DIGEST_LEN);
		}

		if (orig_off <= walk_off)
			orig = next_block(orig);
		if (walk_off <= orig_off)
			walk = next_block(walk);
	}

	if (start[0]) {
		running_checksum_digest(&csum, match_id);
		record_match(s->res, match_id, s->file, copy->b_file, start,
			     end);
	}
}

/*
 * Compare an extent with what follows each copy of its first block that has
 * any. The blocks before that one have no duplicate, so nothing is missed
 * there.
 *
 * Copies of the later blocks are not looked up: a file that shares a run with
 * this extent but differs at its first duplicate block is not compared.
 */
static void search_extent(struct filerec *file, struct file_extent *extent,
			  struct results_tree *dupe_extents)
{
	struct file_block *block = first_filerec_block_from(file, extent->loff);
	struct extent_search s = {
		.file = file,
		.first = block,
		.end = extent->loff + extent->len,
		.budget = SEARCH_MAX_WALKS *
			  ((extent->len + blocksize - 1) / blocksize),
		.todo = block,
		.res = dupe_extents,
	};
	struct file_block *copy;

	/* No dupe block so no possible dupe. */
	if (!block || block->b_loff >= s.end)
		return;

	s.free_start = block->b_loff == extent->loff;

	/*
	 * The other files' copies at the same offset first: a changed copy of
	 * this file is there, and must not find the budget spent on the
	 * copies of a padding block.
	 */
	for (int same_off = 1; same_off >= 0; same_off--) {
		list_for_each_entry(copy, &block->b_parent->dl_list, b_list) {
			if (copy == block)
				continue;

			if (!search.params.same_file && file == copy->b_file)
				continue;

			if ((copy->b_loff == block->b_loff) != same_off)
				continue;

			if (!s.free_start && !search_may_go_on(&s))
				return;

			/*
			 * TODO: Allow us to solve for a dupe that straddles
			 * two extents.
			 */
			compare_extents(&s, copy);
		}
	}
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
			atomic_store(&search.failed, true);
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
	if (ret)
		atomic_store(&search.failed, true);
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

		search_extent(file, extent, dupe_extents);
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

	atomic_store(&search.failed, false);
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

	if (atomic_load(&search.failed))
		ret = EIO;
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
