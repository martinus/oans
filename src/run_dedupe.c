/*
 * run_dedupe.c
 *
 * Implements dedupe of duplicate extents from our results tree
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

#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <sys/stat.h>

#include <glib.h>

#include "rbtree.h"
#include "test_hooks.h"
#include "list.h"
#include "csum.h"
#include "filerec.h"
#include "hash-tree.h"
#include "results-tree.h"
#include "dedupe.h"
#include "util.h"
#include "term.h"
#include "progress.h"
#include "memstats.h"
#include "debug.h"
#include "dbfile.h"
#include "fiemap.h"
#include "find_dupes.h"
#include "file_scan.h"
#include "tsan.h"
#include "interrupt.h"

#include "run_dedupe.h"

static GMutex mutex;
static GMutex console_mutex;
/*
 * The producer adds each batch's groups while workers print "(n/total)" under
 * -v, so both are read across threads: atomic, relaxed - they order nothing,
 * and a worker seeing the previous batch's total only prints a smaller one.
 */
static _Atomic unsigned long long total_dedupe_passes;
/*
 * Groups push_results() found with fewer than two members, over the phase.
 * Producer thread only. One -v line at the end instead of one line per group:
 * the loaders are not meant to produce them, and when GET_DUPLICATE_FILES did
 * (a window holding only a group's target) a first scan printed thousands.
 */
static unsigned long long single_groups_skipped;
static volatile unsigned long long curr_dedupe_pass;
static _Atomic unsigned int leading_spaces;
/*
 * Whether to measure the fiemap "net change in shared extents". It feeds only
 * the machine-readable line (non-tty or -q; see dedupe_phase_end), so on an
 * interactive run the per-group post-dedupe FIEMAP is pure waste. Set once when
 * the phase starts, from the same condition that governs that line.
 */
static bool report_net_shared;

/*
 * Streaming dedupe pipeline (Stage 2). One thread pool serves the whole phase;
 * the main thread is a bounded producer that loads batch i+1 while batch i
 * dedupes, so the pool never drains between generation batches or between the
 * whole-file and extent passes.
 *
 * A batch owns its two results trees (whole-file + extent; disjoint filerec
 * sets thanks to the static whole-file exclusion in GET_DUPLICATE_EXTENTS) and
 * holds one lifetime ref on every filerec it loaded, released at completion.
 * The producer admits at most DEDUPE_MAX_INFLIGHT batches (RAM double buffer)
 * and reaps them strictly in generation order, so the durable dedupe_seq
 * watermark only advances past a generation once that batch and all earlier
 * ones are done - preserving the Ctrl+C invariant.
 */
#define DEDUPE_MAX_INFLIGHT	2

struct dedupe_batch {
	struct results_tree	res_files;	/* whole-file groups */
	struct results_tree	res_extents;	/* extent groups */
	GPtrArray		*held;		/* filerecs to put at completion */
	unsigned int		seq_hi;		/* generation watermark on completion */
	_Atomic int		outstanding;	/* work items not yet finished */
	bool			fully_pushed;	/* producer has pushed every item */
	bool			cut_short;	/* a group was skipped on a signal */
	struct list_head	list;		/* in-flight FIFO, generation order */
};

/* One unit of pool work: dedupe this group, then account against its batch. */
struct dedupe_work_item {
	struct dupe_extents	*dext;
	struct dedupe_batch	*batch;
	bool			whole_file;
};

static GThreadPool	*dedupe_pool;
/*
 * Address only: the happens-before token workers publish on when they finish,
 * collected in dedupe_phase_end(). Deliberately not dedupe_pool, which that
 * teardown clears out from under a worker's tail. See tsan.h.
 */
static char		dedupe_pool_token;
static GMutex		producer_mutex;	/* guards the in-flight list + counts */
static GCond		producer_cond;	/* producer waits; workers/seal signal */
static struct list_head	inflight_batches = LIST_HEAD_INIT(inflight_batches);
static unsigned int	inflight_count;
/*
 * The batch the producer is loading into, between dedupe_begin_batch() and
 * dedupe_seal_batch(); NULL the rest of the time. Producer thread only, and
 * only ever read by the assert in free_batch().
 */
static struct dedupe_batch *open_batch;
/*
 * Set when a reaped batch was cut short by a signal: from then on no batch
 * moves the watermark, not even a later one that did finish, because the
 * watermark names a prefix of generations and this one has groups left.
 * Producer thread only.
 */
static bool watermark_frozen;

/*
 * Test hook (DUPEREMOVE_DEDUPE_DELAY_MS): hold each dedupe worker back so a
 * batch is still in flight while the producer loads the next one. That is the
 * ordering #227 needs - a reap has to land in the middle of a load - and on a
 * test-sized tree a batch otherwise finishes long before the next load starts,
 * so the window never opens. Read once on the producer thread in
 * dedupe_phase_begin(); unset in normal use, so this costs one
 * predictable-branch load per group.
 */
static useconds_t dedupe_delay_us;
/* Called on the producer thread when a batch (and all earlier ones) complete,
 * to advance the durable dedupe_seq. Provided by the caller of the phase. */
static void		(*batch_complete_cb)(unsigned int seq_hi);

void print_dupes_table(struct results_tree *res, bool whole_file)
{
	struct rb_root *root = &res->root;
	struct rb_node *node = rb_first(root);
	struct dupe_extents *dext;
	struct extent *extent;
	char *kind;

	if (whole_file)
		kind = "files";
	else
		kind = "extents";

	if (quiet || res->num_dupes == 0)
		return;

	printf("Simple read and compare of file data found %u instances of "
	       "%s that might benefit from deduplication.\n",
	       res->num_dupes, kind);

	while (1) {
		if (node == NULL)
			break;

		dext = rb_entry(node, struct dupe_extents, de_node);

		printf("Showing %u identical %s of length %s with id ",
		       dext->de_num_dupes, kind, pretty_size(dext->de_len));
		debug_print_digest_short(stdout, dext->de_hash);
		printf("\n");
		printf("Start\t\tFilename\n");
		list_for_each_entry(extent, &dext->de_extents, e_list) {
			/*
			 * Sized to the whole escaped name rather than a fixed
			 * buffer: a path may exceed PATH_MAX (#117), and this
			 * report is what a user feeds back to -R - truncating
			 * one to a valid-looking parent directory made two
			 * distinct members of a group print identically.
			 */
			declare_display_path(name, extent->e_file->filename);

			printf("%s\t\"%s\"\n",
			       pretty_size(extent->e_loff), name);
		}

		node = rb_next(node);
	}
}

/*
 * Per-destination failures, tallied across the whole phase. A single bad
 * group can have a hundred failing destinations; printing one line each
 * floods the console, so the default view is one aggregate line in the final
 * summary and the per-file detail moved behind -v. dest_changed is our own
 * pre-flight size check (this file moved since the scan); dest_differs is the
 * kernel's byte-compare verdict on a pair we believed identical - a property
 * of the pair, not of the file we happen to name. Different causes, counted
 * apart so the summary can name the right one.
 */
static _Atomic uint64_t dedupe_dest_changed;
static _Atomic uint64_t dedupe_dest_differs;
static _Atomic uint64_t dedupe_dest_errors;
/* Destinations skipped because they already shared all storage with the
 * target (deduping them would have been a no-op). See fiemap_maps_share(). */
static _Atomic uint64_t dedupe_dest_already_shared;

static void process_dedupe_results(struct dedupe_ctxt *ctxt,
				   uint64_t *freed_bytes)
{
	int done = 0;
	int target_status;
	uint64_t target_freed, target_done;
	struct filerec *f;
	const char *status_str = "[unknown status]";

	while (!done) {
		done = pop_one_dedupe_result(ctxt, &target_status,
					     &target_freed, &target_done, &f);
		/* Space freed, not length compared (#187). */
		if (freed_bytes)
			*freed_bytes += target_freed;

		/*
		 * Only report errors.
		 *
		 * Kernels older than 4.2 can't handle the target and
		 * dedupe files being the same and -EINVAL in that
		 * case. Don't bubble it up so as to avoid user
		 * confusion.
		 */
		if (target_status == 0 ||
		    (target_status == -EINVAL && f == ctxt->ioctl_file))
			continue;

		if (target_status == FILE_DEDUPE_RANGE_DIFFERS) {
			status_str = target_done ?
				"content stopped matching the target "
				"(kernel byte-compare); deduplicated up to there" :
				"content does not match the target "
				"(kernel byte-compare); left untouched";
			atomic_fetch_add(&dedupe_dest_differs, 1);
		} else {
			if (target_status < 0)
				status_str = strerror(-target_status);
			atomic_fetch_add(&dedupe_dest_errors, 1);
		}
		if (verbose) {
			declare_display_path(disp, f->filename);

			vprintf("[%p] Dedupe for file \"%s\" had status (%d) "
				"\"%s\".\n", g_thread_self(), disp,
				target_status, status_str);
		}
	}
}

static void add_shared_extents(struct dupe_extents *dext, uint64_t *shared)
{
	struct extent *extent;

	list_for_each_entry(extent, &dext->de_extents, e_list)
		*shared += extent_shared_bytes(extent);
}

/*
 * Fiemap the file and get our post-dedupe extent state.
 */
static void add_shared_extents_post(struct dupe_extents *dext, uint64_t *shared)
{
	int ret;
	uint64_t bytes = 0;
	struct extent *extent;
	struct filerec *file;

	list_for_each_entry(extent, &dext->de_extents, e_list) {
		file = extent->e_file;
		ret = filerec_open(file, true);
		if (ret)
			return;

		ret = fiemap_count_shared(file->fd, extent->e_loff, extent->e_loff + dext->de_len,
					   &bytes);

		*shared += bytes;
		filerec_close(file);

		if (ret)
			return;
	}
}

static int disk_extent_grew(struct dupe_extents *dext, struct extent *extent)
{
	/*
	 * Check length of the virtual extent versus that of the 1st
	 * physical extent in our range.
	 *
	 * If the physical extent is smaller than our virtual
	 * (duplicate) extent, we want to go ahead and dedupe in order
	 * to catch two cases:
	 *
	 * - The files were appended to (separately) with duplicate
	 *   data - this will result in a pair of new extents on each
	 *   file that can be deduped.
	 *
	 * - Kernels before 4.2 rejected unaligned lengths, so we can
	 *   have a residual tail extent to dedupe.
	 */
	return extent_plen(extent) < dext->de_len;
}

/*
 * Drop the members that already share `target`'s storage: deduping them would
 * be a no-op. Cheap pre-filter over the poffs the scan already stored, so it
 * saves the exact fiemap_maps_share() call the loop would otherwise make
 * per destination.
 *
 * The two tiers only coexist safely under one rule: **this must never cull
 * anything fiemap_maps_share() would not also skip.** Both are therefore
 * relative to the target. Culling pairwise instead - one survivor per distinct
 * poff - is what broke that and made dedupe non-convergent; see
 * .claude/rules/dedupe-convergence.md for why (#186).
 *
 * Whole-file groups load with poff 0 (GET_DUPLICATE_FILES has no fiemap to draw
 * on), so they bail below and lean entirely on the exact check.
 */
static void clean_deduped(struct dupe_extents **ret_dext,
			  struct results_tree *res, struct extent *target)
{
	struct dupe_extents *dext = *ret_dext;
	struct extent *extent, *tmp;
	uint64_t tgt_poff = extent_poff(target);

	/*
	 * A poff of 0 means fiemap failed or was never run, so we cannot tell
	 * what is shared; disk_extent_grew() means the target's physical extent
	 * is shorter than the duplicate range. Either way, keep everything.
	 */
	if (tgt_poff == 0 || disk_extent_grew(dext, target))
		return;

	list_for_each_entry_safe(extent, tmp, &dext->de_extents, e_list) {
		unsigned int left;

		if (extent == target || extent_poff(extent) != tgt_poff ||
		    disk_extent_grew(dext, extent))
			continue;

		if (debug) {
			declare_display_path(disp, extent->e_file->filename);

			dprintf("Remove extent (\"%s\", %"PRIu64", %"PRIu64")\n",
				disp, extent_poff(extent), extent_plen(extent));
		}

		g_mutex_lock(&mutex);
		/* Cascades to a full free once fewer than two members remain. */
		left = remove_extent(res, extent);
		g_mutex_unlock(&mutex);

		if (left == 0) {
			*ret_dext = NULL;
			return;
		}
	}
}

/*
 * The dedupe target - the source the kernel reads, and what every other member
 * is pointed at - is the group's *first* member, here and in the dedupe loop
 * below.
 *
 * Nothing in this file picks it. GET_DUPLICATE_FILES does, ranking each group
 * with row_number() over (partition by digest, size order by (flags & 2) desc,
 * nr_extents, id) and sorting that member first: read-only first, because the
 * kernel will not write into one (#172), then least-fragmented, then lowest id
 * to break the tie. Every column is fixed at scan time, so every window elects
 * the same target and the copies converge on one physical extent instead of one
 * cluster per pass (#197).
 *
 * Why it matters that it is the least fragmented: deduping every copy against a
 * fragmented target makes each copy inherit that fragmentation - one extent-tree
 * op per target extent per copy, and all copies left fragmented on disk
 * (measured ~linear in target extents once past a fixed per-copy floor).
 * Extent-dedupe members are single extents, so the ranking is moot there.
 */
/* Show this group on the thread's status line: target path (the group's first
 * member) plus the bytes the kernel still has to byte-verify as work total. */
static void slot_show_group(struct pscan_thread *slot, struct dupe_extents *dext)
{
	pscan_set_file(slot,
		       list_first_entry(&dext->de_extents, struct extent,
					e_list)->e_file->filename,
		       dext_work(dext));
}

/*
 * Per-group byte-progress accounting. Every credit path - real ioctl rounds and
 * the already-shared skip - goes through group_tick(), which moves the per-thread
 * status line, records how much this group has credited so far (`ticked`), and
 * feeds the global byte bar. dedupe_worker() then settles up any shortfall
 * against W0 for the paths that never reach the kernel (clean_deduped, changed
 * since scan, ENOENT, ...), so each group credits exactly W0 by the time it ends.
 */
struct group_progress {
	struct pscan_thread	*slot;
	uint64_t		ticked;	/* bytes credited globally for this group */
};

static void group_tick(void *arg, uint64_t bytes)
{
	struct group_progress *gp = arg;

	gp->slot->file_scanned_bytes += bytes;	/* per-thread status line */
	gp->ticked += bytes;
	pdedupe_add_work_done(bytes);		/* the main bar */
}

#define	DEDUPE_EXTENTS_CLEANED	(-1)
static int dedupe_extent_list(struct dupe_extents *dext,
			      struct group_progress *gp, bool whole_file_dedup,
			      struct results_tree *res,
			      uint64_t *fiemap_bytes, uint64_t *freed_bytes,
			      unsigned long long passno)
{
	int ret = 0;
	int last = 0;
	int rc;
	uint64_t shared_prev, shared_post;
	struct extent *extent;
	struct dedupe_ctxt *ctxt = NULL;
	struct pscan_thread *slot = gp->slot;
	uint64_t len = dext->de_len;
	/* Target's extent map, used to skip already-shared destinations (see the
	 * shared-check below). Fetched on the first destination, once the target
	 * is open; tgt_mapped says the attempt was made, so a target we cannot
	 * fiemap is not retried for every remaining member. */
	_cleanup_(freep) struct fiemap *tgt_map = NULL;
	/* Storage this group has already accounted for: the target's, plus each
	 * destination's as it is measured, so two destinations that already
	 * share an extent are not both credited for it. */
	_cleanup_(fiemap_phys_set_free) struct fiemap_phys_set seen = {0};
	bool seen_built = false;
	bool tgt_mapped = false;
	/* What that check compares: all of `len` the kernel would dedupe. */
	uint64_t cmp_len = 0;
	OPEN_ONCE(open_files);
	struct extent *tgt_extent = NULL;

	abort_on(dext->de_num_dupes < 2);

	/* Per-group detail is noisy on large runs; show it only with -v. The
	 * default view is the live progress bar started in dedupe_results(). */
	if (verbose) {
		g_mutex_lock(&console_mutex);
		printf("[%p] (%0*llu/%llu) Try to dedupe extents with id ",
		       g_thread_self(),
		       (int)atomic_load_explicit(&leading_spaces,
						 memory_order_relaxed),
		       passno,
		       atomic_load_explicit(&total_dedupe_passes,
					    memory_order_relaxed));
		debug_print_digest_short(stdout, dext->de_hash);
		printf("\n");
		g_mutex_unlock(&console_mutex);
	}

	shared_prev = shared_post = 0ULL;

	/*
	 * The target is the head of the list, and everything below is relative
	 * to it - clean_deduped() culls against it, so nothing may reorder the
	 * list from here on.
	 *
	 * Whole-file groups get their target elected by the loader, from data
	 * fixed at scan time, so that every generation window picks the same
	 * one; electing it here from a live fiemap made windows disagree and
	 * strand a cluster (#197). See GET_DUPLICATE_FILES.
	 */
	/*
	 * Remove any extents which have already been deduped. This
	 * will free dext for us if the number of available extents
	 * goes below 2. If that happens, we return a special value so
	 * the caller knows not to reference dext any more.
	 */
	clean_deduped(&dext, res,
		      list_first_entry(&dext->de_extents, struct extent, e_list));
	if (!dext) {
		vprintf("[%p] Skipping - extents are already deduped.\n",
		       g_thread_self());
		return DEDUPE_EXTENTS_CLEANED;
	}

	/*
	 * Do this after clean_deduped as we may have removed some extents.
	 * Skipped unless we'll actually report net_shared (see report_net_shared).
	 */
	if (report_net_shared)
		add_shared_extents(dext, &shared_prev);

	/* clean_deduped/target selection may have changed the group; show the
	 * real target and remaining work on this thread's status line. */
	slot_show_group(slot, dext);

	list_for_each_entry(extent, &dext->de_extents, e_list) {
		/* Declared before the gotos below jump forward past it. */
		uint64_t unshared;

		if (list_is_last(&extent->e_list, &dext->de_extents))
			last = 1;

		ret = filerec_open_once(extent->e_file, &open_files);
		if (ret) {
			if (ret == ENOENT) {
				/*
				 * File were deleted. Maybe it was scanned
				 * a long time ago. Let's clean the db.
				 */
				dbfile_lock();
				dbfile_remove_file(dbfile_get_handle(), extent->e_file->filename);
				dbfile_unlock();
			} else {
				/* Still there, and not deduped: a failure the
				 * summary has to name (EACCES, EIO, ...). */
				atomic_fetch_add(&dedupe_dest_errors, 1);
			}
			/*
			 * Verbose-only: worker threads run while the in-place
			 * dedupe status bar is redrawing, and an eprintf here
			 * lands in the middle of that line. This matches the
			 * other per-file dedupe notices (vprintf), and the bar
			 * is disabled under -v anyway, so it prints cleanly.
			 */
			if (verbose) {
				declare_display_path(disp,
						     extent->e_file->filename);

				vprintf("%s: Skipping dedupe.\n", disp);
			}
			/*
			 * If this was our last duplicate extent in
			 * the list, and we added dupes from a
			 * previous iteration of the loop we need to
			 * run dedupe before exiting.
			 */
			if (ctxt && last)
				goto run_dedupe;
			continue;
		}

		/*
		 * The file may have been rewritten since it was scanned. A
		 * range past the current EOF makes the kernel fail the whole
		 * destination with EINVAL, as does an unaligned length that no
		 * longer ends exactly at EOF (whole-file dedupe of odd-sized
		 * files relies on that). Either way the content changed - skip
		 * the member and let the next scan re-hash it, and count it
		 * with the "changed since scan" results.
		 *
		 * Whole-file groups carry the exact scanned size, so any size
		 * change disqualifies. Extent lengths come from fiemap and are
		 * rounded up to the next block, so a final extent legitimately
		 * overshoots EOF by up to a block (clamped before the ioctl) -
		 * only a shortfall of a whole block or more means the file
		 * really shrank.
		 */
		{
			struct stat st;

			if (fstat(extent->e_file->fd, &st) == 0 &&
			    (whole_file_dedup ?
			     (uint64_t)st.st_size != len :
			     (uint64_t)st.st_size +
			     dedupe_blocksize(extent->e_file->fd) - 1 <
			     extent->e_loff + len)) {
				atomic_fetch_add(&dedupe_dest_changed, 1);
				if (verbose) {
					declare_display_path(disp,
						extent->e_file->filename);

					vprintf("%s: size changed since the "
						"scan (now %llu bytes, needs at "
						"least %llu). Skipped - the next "
						"scan will re-hash it.\n", disp,
						(unsigned long long)st.st_size,
						(unsigned long long)
						(extent->e_loff + len));
				}
				/* stays on open_files; closed with the group */
				if (ctxt && last)
					goto run_dedupe;
				continue;
			}
		}

		if (verbose) {
			declare_display_path(disp, extent->e_file->filename);

			vprintf("[%p] Add extent for file \"%s\" at offset %s (%d)\n",
				g_thread_self(),
				disp,
				pretty_size(extent->e_loff),
				extent->e_file->fd);
		}

		if (ctxt == NULL) {
			if (tgt_extent == NULL) {
				/*
				 * We had some errors adding files
				 * previously and are down to the last
				 * dedupe candidate. Proceed only if
				 * we can guarantee two extents for
				 * dedupe (target, and this file).
				 */
				if (last)
					goto close_files;

				tgt_extent = extent;
			}
			ctxt = new_dedupe_ctxt(dext->de_num_dupes,
					       tgt_extent->e_loff, len,
					       tgt_extent->e_file);
			if (ctxt == NULL) {
				eprintf("Out of memory while "
					"allocating dedupe context.\n");
				ret = ENOMEM;
				goto out;
			}
			/* Tick the status line + global byte bar as ioctl
			 * rounds complete. */
			ctxt->progress_fn = group_tick;
			ctxt->progress_arg = gp;

			/*
			 * If we just picked the target, it got added
			 * with the new context. Otherwise fall
			 * through to let other extents onto the
			 * dedupe ctxt.
			 */
			if (tgt_extent == extent)
				continue;
		}

		/*
		 * One map of this destination answers both questions: is it
		 * already on the target's extents, so deduping it would be a
		 * byte-for-byte no-op the kernel would still read and compare in
		 * full (upstream #331), and if not, how much of it is genuinely
		 * duplicated - which is all the run may claim it freed (#187).
		 */
		if (!tgt_mapped) {
			tgt_mapped = true;
			/* Compare only what a dedupe would actually share, or
			 * the trailing partial block of an unaligned file - which
			 * the kernel never shares - makes the check unsatisfiable
			 * and every such file is resubmitted on every run. */
			cmp_len = dedupe_shareable_len(tgt_extent->e_file->fd, len);
			tgt_map = do_fiemap_range(tgt_extent->e_file->fd,
						  tgt_extent->e_loff, cmp_len);
		}
		/* Nothing to measure against: credit the whole range, as the
		 * figure did before it could measure at all. */
		unshared = cmp_len;
		if (tgt_map) {
			/* Measure while the map is in hand, free it once, then
			 * act on the verdict. */
			struct fiemap *dest_map =
				do_fiemap_range(extent->e_file->fd,
						extent->e_loff, cmp_len);
			bool shared = fiemap_maps_share(tgt_map,
							tgt_extent->e_loff,
							dest_map,
							extent->e_loff, cmp_len);

			if (!shared) {
				/* Seeded on first real use: a run over an
				 * already-shared tree never needs it. */
				if (!seen_built) {
					seen_built = true;
					fiemap_phys_set_init(&seen, tgt_map);
				}
				unshared = fiemap_unshared_bytes(&seen,
								 dest_map,
								 extent->e_loff,
								 cmp_len);
			}
			free(dest_map);
			if (shared) {
				atomic_fetch_add(&dedupe_dest_already_shared, 1);
				group_tick(gp, len); /* skipped, but credit its work */
				if (verbose) {
					declare_display_path(disp,
						extent->e_file->filename);

					vprintf("[%p] %s already shares the "
						"target's extents; skipping.\n",
						g_thread_self(), disp);
				}
				if (ctxt && last)
					goto run_dedupe;
				continue;
			}
		}

		rc = add_extent_to_dedupe(ctxt, extent->e_loff, extent->e_file,
					  unshared);
		if (rc) {
			if (rc < 0) {
				/* This can only be ENOMEM. */
				declare_display_path(disp,
						     extent->e_file->filename);

				eprintf("%s: Request not queued.\n", disp);
				ret = ENOMEM;
				goto out;
			}

			if (!last)
				continue;
		}

run_dedupe:
		/*
		 * We can get here with only the target extent (0
		 * queued) for many reasons. Skip the dedupe in that
		 * case but always do cleanup.
		 */
		if (ctxt->num_queued) {
			if (verbose) {
				declare_display_path(disp, ctxt->ioctl_file->filename);

				g_mutex_lock(&console_mutex);
				printf("[%p] Dedupe %u extents (id: ",
				       g_thread_self(), ctxt->num_queued);
				debug_print_digest_short(stdout, dext->de_hash);
				printf(") with target: (%s, %s), "
				       "\"%s\"\n",
				       pretty_size(ctxt->orig_file_off),
				       pretty_size(ctxt->orig_len),
				       disp);
				g_mutex_unlock(&console_mutex);
			}

			ret = dedupe_extents(ctxt);
			if (ret) {
				ret = errno;
				eprintf("FAILURE: Dedupe ioctl returns %d: %s\n",
					ret, strerror(ret));
			}
			/* Earlier rounds may have shared part of it (#280). */
			process_dedupe_results(ctxt, freed_bytes);
		}
close_files:
		filerec_close_open_list(&open_files);
		free_dedupe_ctxt(ctxt);
		ctxt = NULL;

		if (!last) {
			/* reopen target file as it got closed above */
			ret = filerec_open_once(tgt_extent->e_file,
						&open_files);
			if (ret) {
				struct extent *rest = extent;
				uint64_t dropped = 0;
				declare_display_path(disp,
						     tgt_extent->e_file->filename);

				/* No target, so the members not yet reached
				 * are not deduped: count them as failed. */
				list_for_each_entry_continue(rest,
							     &dext->de_extents,
							     e_list)
					dropped++;
				atomic_fetch_add(&dedupe_dest_errors, dropped);
				eprintf("%s: Could not re-open as target: %s; "
					"%"PRIu64" remaining duplicates not "
					"deduped.\n", disp, strerror(ret),
					dropped);
				break;
			}
		}
	}

	/*
	 * The loop can reach here with files still open, so close them before
	 * asserting the list is empty (upstream #392, which aborted a whole run
	 * on a large tree).
	 *
	 * close_files above reopens the target for the round that would follow,
	 * and the member that round starts with may be both the last one and
	 * one that gets skipped - it cannot be opened, it changed since the
	 * scan, or it already shares the target's extents. Each of those paths
	 * takes `if (ctxt && last) goto run_dedupe`, but a round that has only
	 * just begun has no ctxt yet, so they fall out of the loop instead,
	 * leaving the target behind (and the skipped member too, if it opened).
	 *
	 * A group therefore has to be big enough to fill an ioctl batch before
	 * any of this is reachable: max_queable is one below
	 * MAX_DEDUPES_PER_IOCTL, so the rounds restart at members 120, 239, ...
	 * Snapshot and backup trees are exactly that shape - hundreds of
	 * identical copies, some of which are routinely skipped.
	 */
	filerec_close_open_list(&open_files);

	abort_on(ctxt != NULL);
	abort_on(!RB_EMPTY_ROOT(&open_files.root));

	if (report_net_shared)
		add_shared_extents_post(dext, &shared_post);

	/*
	 * It's entirely possible that some other process is
	 * manipulating files underneath us. Take care not to
	 * report some randomly enormous 64 bit value.
	 */
	if (shared_prev  < shared_post)
		*fiemap_bytes += shared_post - shared_prev;

	/* The only error we want to bubble up is ENOMEM */
	ret = 0;
out:
	/*
	 * ENOMEM error during context allocation may have caused open
	 * files to stay in our list.
	 */
	filerec_close_open_list(&open_files);
	/*
	 * We might have allocated a context above but not
	 * filled it with any extents, make sure to free it
	 * here.
	 */
	free_dedupe_ctxt(ctxt);

	abort_on(!RB_EMPTY_ROOT(&open_files.root));

	return ret;
}

static int fiemap_scan_extent(struct extent *extent)
{
	int ret = 0;

	ret = filerec_open(extent->e_file, true);
	if (ret)
		return ret;

	/*
	 * We only need this one extent's physical offset. On a large/fragmented
	 * file, do_fiemap() would enumerate every extent just to fetch it.
	 */
	ret = fiemap_first_extent_poff(extent->e_file->fd, extent->e_loff,
				       extent_len(extent), &extent->e_poff);
	filerec_close(extent->e_file);
	return ret;
}

static int extent_dedupe_worker(struct dupe_extents *dext,
				struct group_progress *gp, bool whole_file_dedup,
				struct results_tree *res,
				uint64_t *fiemap_bytes, uint64_t *freed_bytes)
{
	int ret;
	unsigned long long passno = __atomic_add_fetch(&curr_dedupe_pass, 1, __ATOMIC_SEQ_CST);

	struct extent *extent;
	struct pscan_thread *slot = gp->slot;
	struct dbhandle *db = dbfile_get_handle();
	bool *rescanned = NULL;
	unsigned int i = 0;

	ret = dedupe_extent_list(dext, gp, whole_file_dedup, res, fiemap_bytes,
				 freed_bytes, passno);
	if (ret) {
		if (ret == DEDUPE_EXTENTS_CLEANED)
			return 0;
		/* dedupe_extent_list already printed to stderr for us */
		return ret;
	}

	/*
	 * Rescan the members' physical offsets before taking the lock. Each one
	 * is an open + FIEMAP + close, about half of what the commit below used
	 * to hold dbfile_lock() for, and every other worker's commit (and, with
	 * an in-memory hashfile, the producer's loads) waits on that lock.
	 */
	if (!whole_file_dedup) {
		unsigned int n = 0;

		list_for_each_entry(extent, &dext->de_extents, e_list)
			n++;
		rescanned = g_new(bool, n);
		n = 0;
		list_for_each_entry(extent, &dext->de_extents, e_list)
			rescanned[n++] = fiemap_scan_extent(extent) == 0;
	}

	slot->status = thread_waiting_lock;
	dbfile_lock();
	slot->status = thread_committing;
	/*
	 * Wrap all of this group's hashfile updates in a single transaction.
	 * Otherwise every dbfile_update_extent_poff()/remove is its own implicit
	 * transaction, forcing a WAL commit per extent - which dominates the
	 * dedupe phase for groups with many duplicates.
	 */
	dbfile_begin_trans(db->db);
	list_for_each_entry(extent, &dext->de_extents, e_list) {
		if (whole_file_dedup) {
			/* If we are deduping a whole file, then the extents may be remapped
			 * by Linux. Let's drop them from the hashfile: even if some other file
			 * share one on those extents, keeping the whole file deduplicated is
			 * a better move.
			 * TODO: do not delete the extents but rescan every files to fetch
			 * the new extents mapping as well as their new hashes
			 */
			dbfile_remove_extent_hashes(db, extent->e_file->fileid);
		} else if (rescanned[i++]) {
			/* Store the physical offset rescanned above */
			dbfile_update_extent_poff(db, extent->e_file->fileid, extent->e_loff, extent->e_poff);
		}
	}
	dbfile_commit_trans(db->db);
	dbfile_unlock();
	g_free(rescanned);

	if (!list_empty(&dext->de_extents)) {
		g_mutex_lock(&mutex);
		dupe_extents_free(dext, res);
		g_mutex_unlock(&mutex);
	}

	return 0;
}

/* Signal the producer when a batch has no work left to run. Caller must hold
 * producer_mutex. A batch is complete only once every item finished AND the
 * producer finished pushing (so an all-fast batch isn't reaped early). */
static void batch_maybe_complete_locked(struct dedupe_batch *batch)
{
	if (batch->outstanding == 0 && batch->fully_pushed)
		g_cond_signal(&producer_cond);
}

static void dedupe_worker_body(void *priv)
{
	uint64_t fiemap_bytes = 0ULL;
	uint64_t freed_bytes = 0ULL;
	struct dedupe_work_item *item = priv;
	struct dupe_extents *dext = item->dext;
	struct dedupe_batch *batch = item->batch;
	bool whole_file = item->whole_file;
	struct results_tree *res = whole_file ? &batch->res_files
					      : &batch->res_extents;
	_cleanup_(pscan_reset_thread) struct pscan_thread *slot =
				pscan_claim_slot(gettid(), thread_deduping);
	struct group_progress gp = { .slot = slot, .ticked = 0 };
	/*
	 * The group's total byte work, captured BEFORE any dedupe: the worker
	 * can free dext (dupe_extents_free), so de_len/de_num_dupes must not be
	 * read afterwards.
	 */
	uint64_t w0 = dext_work(dext);

	free(item);	/* the item is consumed; dext/batch captured above */

	if (dedupe_delay_us)
		usleep(dedupe_delay_us);	/* test hook, see above */

	/*
	 * Interrupted (Ctrl-C, systemctl stop): leave this group for the next
	 * run rather than work through the rest of the batch, which can hold
	 * thousands of groups - a stop that takes minutes is killed by
	 * systemd's TimeoutStopSec. The group stays in the results tree, which
	 * the reap frees, and the batch is marked so its generation is not
	 * counted as done: the watermark is what makes the next run load it.
	 * Its work is credited so the bar does not stall below the total.
	 */
	if (interrupted()) {
		pdedupe_add_work_done(w0);
		g_mutex_lock(&producer_mutex);
		batch->cut_short = true;
		batch->outstanding--;
		batch_maybe_complete_locked(batch);
		g_mutex_unlock(&producer_mutex);
		return;
	}

	/*
	 * Seed the display line from the group before any work: first member
	 * as the (provisional) target path, and the data the kernel has to
	 * byte-verify - group length times the number of copies to dedupe -
	 * as the work total.
	 */
	slot_show_group(slot, dext);

	extent_dedupe_worker(dext, &gp, whole_file, res, &fiemap_bytes,
			     &freed_bytes);

	/*
	 * Settle up the byte bar: credit whatever work never reached the kernel
	 * (clean_deduped removals, changed-since-scan, ENOENT/EINVAL failures,
	 * the DEDUPE_EXTENTS_CLEANED early return) in one lump, so every group
	 * credits exactly W0. Over-ticking (ioctl retries, clamped lengths) is
	 * possible and harmless - the 99% cap, monotone clamp and exact upfront
	 * total absorb it.
	 */
	if (gp.ticked < w0)
		pdedupe_add_work_done(w0 - gp.ticked);

	/*
	 * Space reclaimed = kernel-deduped bytes (each deduped copy frees its
	 * length). The fiemap delta counts the surviving copy as newly shared
	 * too (~2x for pairs), so it is reported only as the "net change in
	 * shared extents" diagnostic, not as space reclaimed.
	 */
	pdedupe_group_done(freed_bytes, fiemap_bytes);

	/* Last one out of this batch wakes the producer to reap it. */
	g_mutex_lock(&producer_mutex);
	batch->outstanding--;
	batch_maybe_complete_locked(batch);
	g_mutex_unlock(&producer_mutex);
}

/*
 * The pool entry point. The body's _cleanup_ handlers (the progress slot among
 * them) run as it returns, so the ThreadSanitizer release has to sit out here
 * to cover what they write; it pairs with the acquire in the
 * g_thread_pool_free() wrapper. Both calls compile away outside a TSAN build.
 */
static void dedupe_worker(void *priv, void *unused [[maybe_unused]])
{
	oans_tsan_work_acquire(priv);
	dedupe_worker_body(priv);
	oans_tsan_work_done(&dedupe_pool_token);
}

/*
 * The kernel byte-verifies group length times (copies - 1), so that product
 * is the work a group costs. Largest first (longest-processing-time
 * scheduling): a giant group started early runs concurrently with everything
 * else, instead of alone at the tail of the pass while the other workers
 * sit idle.
 */
static int cmp_dext_work(const void *pa, const void *pb)
{
	const struct dupe_extents *a = *(const struct dupe_extents **)pa;
	const struct dupe_extents *b = *(const struct dupe_extents **)pb;
	uint64_t wa = dext_work(a);
	uint64_t wb = dext_work(b);

	return wa > wb ? -1 : wa < wb ? 1 : 0;
}

/*
 * Hold one lifetime ref on every filerec this tree references (released when the
 * batch is reaped), then LPT-sort the groups and push one work item each. The
 * tree is stable here: this runs on the producer thread before any of this
 * batch's items can be dequeued. Errors are fatal.
 */
static void push_results(struct dedupe_batch *batch, struct results_tree *res,
			 bool whole_file)
{
	struct rb_node *node;
	struct dupe_extents *dext;
	struct extent *extent;
	_cleanup_(freep) struct dupe_extents **sorted = NULL;
	unsigned int nr = 0, i;

	sorted = malloc((size_t)res->num_dupes * sizeof(*sorted));
	abort_on(!sorted);	/* OOM: the whole program is out of memory */

	/*
	 * One walk: hold a ref on every filerec the tree references (all dexts -
	 * free_results_tree frees them all at reap), and collect the >=2-member
	 * groups to sort and push.
	 */
	for (node = rb_first(&res->root); node; node = rb_next(node)) {
		dext = rb_entry(node, struct dupe_extents, de_node);

		list_for_each_entry(extent, &dext->de_extents, e_list) {
			filerec_get(extent->e_file);
			g_ptr_array_add(batch->held, extent->e_file);
		}

		/*
		 * Nothing to dedupe, and nothing to settle on the progress bar:
		 * dext_work() is 0 at one member, and the upfront total counts
		 * groups, never a window's share of one.
		 */
		if (dext->de_num_dupes < 2) {
			dprintf("Skipping extent - insufficient duplicates (%u)\n",
				dext->de_num_dupes);
			single_groups_skipped++;
			continue;
		}
		if (nr < res->num_dupes)	/* nr > num_dupes can't happen */
			sorted[nr++] = dext;
	}

	qsort(sorted, nr, sizeof(*sorted), cmp_dext_work);

	for (i = 0; i < nr; i++) {
		struct dedupe_work_item *item = malloc(sizeof(*item));
		/*
		 * The group's byte work, captured BEFORE the push: the moment
		 * the item is in the pool a worker owns the dext and can free
		 * it (an already-shared group is cleaned and freed in
		 * microseconds), so sorted[i] must not be dereferenced after
		 * g_thread_pool_push(). Reading it afterwards once fed
		 * len * (0 - 1) from a freed dext into the pushed-work total,
		 * blowing the progress denominator up to ~2^59 (a frozen bar
		 * and a multi-thousand-year ETA).
		 */
		uint64_t w0 = dext_work(sorted[i]);

		/* A single group can't verify a pebibyte; a value this big is
		 * a corrupt dext, not work. (The freed-dext read this guards
		 * against fed len * (0 - 1): 128 MiB * (2^32 - 1) ~= 2^59, so
		 * the cap must sit well below that.) */
		abort_on(w0 > 1ULL << 50);

		abort_on(!item);	/* OOM */
		item->dext = sorted[i];
		item->batch = batch;
		item->whole_file = whole_file;

		/*
		 * Reserve the slot before the push so a fast worker can't drive
		 * outstanding to 0 (and race completion) before its item is
		 * counted. Completion is still gated on fully_pushed, so the
		 * count only matters once the producer has sealed the batch.
		 */
		atomic_fetch_add(&batch->outstanding, 1);
		pool_push(dedupe_pool, item);
		pdedupe_add_queued(1);
		/* Byte analog of add_queued: lets the renderer clamp the total
		 * up for block-hash-discovered groups not in the upfront sum. */
		pdedupe_add_pushed_work(w0);
	}
}

struct results_tree *dedupe_batch_files(struct dedupe_batch *b)
{
	return &b->res_files;
}

struct results_tree *dedupe_batch_extents(struct dedupe_batch *b)
{
	return &b->res_extents;
}

struct dedupe_batch *dedupe_begin_batch(unsigned int seq_hi)
{
	struct dedupe_batch *b = calloc(1, sizeof(*b));

	abort_on(!b);	/* OOM; calloc zeroed outstanding/fully_pushed */
	init_results_tree(&b->res_files);
	init_results_tree(&b->res_extents);
	b->held = g_ptr_array_new();
	b->seq_hi = seq_hi;
	INIT_LIST_HEAD(&b->list);
	open_batch = b;
	return b;
}

void dedupe_push(struct dedupe_batch *b, bool whole_file)
{
	struct results_tree *res = whole_file ? &b->res_files : &b->res_extents;

	pdedupe_set_activity(whole_file ? "deduplicating identical files"
					: "deduplicating duplicate extents");

	/* The pre-dedupe listing is a wall of text; show it only with -v. */
	if (verbose)
		print_dupes_table(res, whole_file);

	if (RB_EMPTY_ROOT(&res->root))
		return;

	atomic_store_explicit(&leading_spaces,
			      num_digits(atomic_fetch_add_explicit(
				      &total_dedupe_passes, res->num_dupes,
				      memory_order_relaxed) + res->num_dupes),
			      memory_order_relaxed);

	push_results(b, res, whole_file);
}

/* Reap a completed batch (producer thread): advance the durable watermark, then
 * free its results trees and drop its filerec refs. */
static void free_batch(struct dedupe_batch *b)
{
	unsigned int i;

	/*
	 * Dropping the refs below can free these filerecs, and the block-hash
	 * search (--dedupe-options=partial) reads filerecs on its own pool. It
	 * must therefore be idle by now -- find_additional_dedupe() guarantees
	 * that on return. Assert rather than trust it: this was #123, where the
	 * search returned while its workers were still running and a worker
	 * dereferenced a filerec freed right here. A silent UAF is far worse
	 * than an abort.
	 */
	abort_on(!extents_search_idle());

	/*
	 * Nor may a batch be reaped while another one is being loaded. A batch
	 * takes its filerec refs in push_results(), so between a load and its
	 * push the open batch's groups point at filerecs kept alive only by the
	 * refs of the batches reaped here - and a group spanning two windows
	 * (the anchor member) is exactly that shape. Dropping those refs here
	 * frees the filerec out from under the open batch, which then walks
	 * into it: issue #227, where dedupe_drain() for the block-hash search
	 * sat in the middle of the load. Reaps belong before dedupe_begin_batch.
	 */
	abort_on(open_batch != NULL);

	/* cut_short was written under producer_mutex before the worker's
	 * last decrement, which the reap observed under the same lock. */
	if (b->cut_short)
		watermark_frozen = true;
	if (batch_complete_cb && !watermark_frozen)
		batch_complete_cb(b->seq_hi);

	free_results_tree(&b->res_files);
	free_results_tree(&b->res_extents);
	for (i = 0; i < b->held->len; i++)
		filerec_put(g_ptr_array_index(b->held, i));
	g_ptr_array_free(b->held, TRUE);
	free(b);
}

/*
 * Reap completed batches from the front of the in-flight FIFO, in generation
 * order, advancing dedupe_seq only as far as a fully-completed prefix. Called
 * with producer_mutex held; drops it around the per-batch teardown (which does
 * DB I/O) and re-takes it. Producer thread only.
 */
static void reap_ready_locked(void)
{
	while (!list_empty(&inflight_batches)) {
		struct dedupe_batch *b = list_first_entry(&inflight_batches,
							  struct dedupe_batch,
							  list);

		if (b->outstanding != 0 || !b->fully_pushed)
			break;	/* front not done; FIFO order => stop here */

		list_del(&b->list);
		inflight_count--;
		g_mutex_unlock(&producer_mutex);
		free_batch(b);
		g_mutex_lock(&producer_mutex);
	}
}

/* Block the producer until an in-flight slot is free (the RAM double buffer),
 * reaping completed batches while it waits. */
void dedupe_await_slot(void)
{
	g_mutex_lock(&producer_mutex);
	reap_ready_locked();
	while (inflight_count >= DEDUPE_MAX_INFLIGHT) {
		g_cond_wait(&producer_cond, &producer_mutex);
		reap_ready_locked();
	}
	g_mutex_unlock(&producer_mutex);
}

/* Finish a batch: mark it fully pushed, enqueue it in generation order, and
 * reap it (and any earlier ready batch) if it is already complete. */
void dedupe_seal_batch(struct dedupe_batch *b)
{
	open_batch = NULL;
	g_mutex_lock(&producer_mutex);
	b->fully_pushed = true;
	list_add_tail(&b->list, &inflight_batches);
	inflight_count++;
	reap_ready_locked();
	g_mutex_unlock(&producer_mutex);
}

/*
 * Open the streaming dedupe phase: one pool for the whole phase. on_complete is
 * invoked (producer thread) as each batch is reaped, in generation order, to
 * advance the durable dedupe_seq watermark.
 */
void dedupe_phase_begin(void (*on_complete)(unsigned int seq_hi))
{
	GError *err = NULL;
	const char *delay = test_hook_env("DUPEREMOVE_DEDUPE_DELAY_MS");

	batch_complete_cb = on_complete;
	/* Kept in step with the print condition in dedupe_phase_end(): this
	 * gates the fiemap work that produces net_shared, so reporting it
	 * without computing it would print a hard 0. */
	report_net_shared = !isatty(STDOUT_FILENO);
	curr_dedupe_pass = 0;
	total_dedupe_passes = 0;
	single_groups_skipped = 0;
	open_batch = NULL;
	watermark_frozen = false;
	inflight_count = 0;
	INIT_LIST_HEAD(&inflight_batches);
	if (delay)
		dedupe_delay_us = (useconds_t)strtoul(delay, NULL, 10) * 1000;

	vprintf("Using %u threads for dedupe phase\n", options.io_threads);

	dedupe_pool = g_thread_pool_new((GFunc) dedupe_worker, NULL,
					options.io_threads, TRUE, &err);
	if (err) {
		/*
		 * Fatal: the phase cannot run without a pool, and limping on
		 * would push items into a NULL pool - never run, so their
		 * batches never complete and dedupe_phase_end() waits forever.
		 */
		eprintf("Unable to create dedupe thread pool: %s\n",
			err->message);
		g_error_free(err);
		abort_on(1);
	}
}

/*
 * Close the dedupe phase: drain every in-flight batch (reaping in generation
 * order so the watermark lands on the last completed generation), tear down the
 * pool, then print one aggregated summary spanning the whole phase.
 */
/*
 * Wait until every sealed batch has completed and been reaped (producer
 * thread). Needed by the block-hash search (--dedupe-options=partial):
 * find_additional_dedupe() walks the GLOBAL filerec list, so earlier batches'
 * filerecs must be reaped first or the search would rescan the previous
 * window's files. Everywhere else the pipeline overlap is the whole point -
 * don't add drain points.
 */
void dedupe_drain(void)
{
	g_mutex_lock(&producer_mutex);
	while (inflight_count > 0) {
		reap_ready_locked();
		if (inflight_count > 0)
			g_cond_wait(&producer_cond, &producer_mutex);
	}
	g_mutex_unlock(&producer_mutex);
}

void dedupe_phase_end(void)
{
	uint64_t groups, reclaimed, net_shared;

	dedupe_drain();

	if (dedupe_pool) {
		g_thread_pool_free(dedupe_pool, FALSE, TRUE);	/* waits for exit */
		dedupe_pool = NULL;
		oans_tsan_work_collect(&dedupe_pool_token);
	}

	pdedupe_end();
	pdedupe_counters(&groups, &reclaimed, &net_shared);

	if (single_groups_skipped)
		vprintf("%llu groups skipped: fewer than two members loaded\n",
			single_groups_skipped);

	/*
	 * Name only the causes that actually occurred: three numbers where two
	 * are usually 0 reads as noise and buries the one that matters. Built
	 * before the quiet split because both forms of the summary report it -
	 * "print only errors and a one-line summary" makes these the half of
	 * -q's contract that must survive (#148).
	 */
	const struct {
		uint64_t n;
		const char *what;
	} causes[] = {
		{ dedupe_dest_changed, "changed since scan" },
		{ dedupe_dest_differs, "content mismatch" },
		{ dedupe_dest_errors,  "failed" },
	};
	uint64_t not_deduped = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(causes); i++)
		not_deduped += causes[i].n;

	/*
	 * -q is the mode the shipped systemd unit runs, so it gets one honest
	 * line: the same Reclaimed figure the full block reports, not the
	 * fiemap net-change diagnostic (which counts the surviving copy too,
	 * ~2x for pairs) that used to be the only thing -q printed.
	 */
	if (quiet) {
		if (groups == 0)
			printf("Nothing to deduplicate (%.1fs)\n",
			       elapsed_seconds());
		else
			printf("Reclaimed %s across %lu group%s in %.1fs\n",
			       human_size(reclaimed), groups,
			       groups == 1 ? "" : "s", elapsed_seconds());

		if (not_deduped) {
			const char *sep = "";

			printf("Not deduped: ");
			for (unsigned int i = 0; i < ARRAY_SIZE(causes); i++) {
				if (!causes[i].n)
					continue;
				printf("%s%"PRIu64" %s", sep, causes[i].n,
				       causes[i].what);
				sep = ", ";
			}
			printf(" (rerun with -v for detail)\n");
		}
	}

	if (!quiet) {
		if (groups == 0) {
			printf("%sNothing to deduplicate.%s\n", col_dim, col_reset);
		} else {
			printf("%s%sSummary%s\n", col_bold, col_blue, col_reset);
			printf("  %sReclaimed%s      %s%s%s across %lu group%s\n",
			       col_dim, col_reset, col_green,
			       human_size(reclaimed), col_reset,
			       groups, groups == 1 ? "" : "s");
			printf("  %sElapsed%s        %.1fs\n",
			       col_dim, col_reset, elapsed_seconds());
		}
		if (not_deduped) {
			const char *sep = "";

			printf("  %sNot deduped%s    ", col_dim, col_reset);
			for (unsigned int i = 0; i < ARRAY_SIZE(causes); i++) {
				if (!causes[i].n)
					continue;
				printf("%s%"PRIu64" %s", sep, causes[i].n,
				       causes[i].what);
				sep = ", ";
			}
			printf(" %s(rerun with -v for detail)%s\n",
			       col_dim, col_reset);
		}
		if (dedupe_dest_already_shared)
			printf("  %sAlready shared%s %lu file%s skipped (no work "
			       "needed)\n", col_dim, col_reset,
			       (uint64_t)dedupe_dest_already_shared,
			       dedupe_dest_already_shared == 1 ? "" : "s");
	}

	/*
	 * Stable, exact machine-readable line for scripts: printed whenever the
	 * output is piped/redirected, which is what `oans -qd ... | grep 'net
	 * change'` and a journal capture both are - so those keep working.
	 *
	 * No longer printed for -q on a terminal: there the honest Reclaimed
	 * one-liner above is what a human wants, and this figure counts the
	 * surviving copy too (#148). Must stay in step with report_net_shared,
	 * which gates whether net_shared is computed at all.
	 */
	if (!isatty(STDOUT_FILENO))
		printf("Comparison of extent info shows a net change in "
		       "shared extents of: %s\n", pretty_size(net_shared));
}
