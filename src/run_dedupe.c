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
#include "dedupe_io.h"
#include "util.h"
#include "term.h"
#include "progress.h"
#include "memstats.h"
#include "debug.h"
#include "fiemap.h"
#include "find_dupes.h"
#include "threads.h"
#include "tsan.h"
#include "interrupt.h"
#include "ownership.h"

#include "run_dedupe.h"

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

/*
 * A batch's life, one way only: LOADING from dedupe_begin_batch() while the
 * producer loads and pushes its groups, SEALED from dedupe_seal_batch() once
 * every item is pushed. It joins the in-flight FIFO at its seal, so the batch
 * being loaded is phase.open_batch, not a list entry. free_batch() frees a
 * SEALED batch; a checking build poisons it, so a second reap or seal sees
 * neither state.
 */
enum batch_state {
	BATCH_LOADING,	/* 0: calloc's */
	BATCH_SEALED,
};

struct dedupe_batch {
	struct results_tree	res_files;	/* whole-file groups */
	struct results_tree	res_extents;	/* extent groups */
	GPtrArray		*held;		/* filerecs to put at completion */
	unsigned int		seq_hi;		/* generation watermark on completion */
	_Atomic int		outstanding;	/* work items not yet finished */
	/* LOADING from the calloc; dedupe_seal_batch() sets SEALED under
	 * producer_mutex, and workers read it there
	 * (batch_maybe_complete_locked()). */
	enum batch_state	state;
	bool			cut_short;	/* a group was skipped on a signal */
	struct list_head	list;		/* in-flight FIFO, generation order */
};

/* One unit of pool work: dedupe this group, then account against its batch. */
struct dedupe_work_item {
	struct dupe_extents	*dext;
	struct dedupe_batch	*batch;
	bool			whole_file;
};

/*
 * Everything one dedupe phase keeps between dedupe_phase_begin() and
 * dedupe_phase_end(). One instance: a process runs one phase at a time, and
 * begin resets every field but the locks, so a second phase starts from zero.
 */
static struct dedupe_phase {
	/*
	 * The producer adds each batch's groups while workers print
	 * "(n/total)" under -v, so both are read across threads: atomic,
	 * relaxed - they order nothing, and a worker seeing the previous
	 * batch's total only prints a smaller one.
	 */
	_Atomic unsigned long long total_dedupe_passes;
	_Atomic unsigned int	leading_spaces;
	volatile unsigned long long curr_dedupe_pass;
	/*
	 * Groups push_results() found with fewer than two members, over the
	 * phase. Producer thread only. One -v line at the end instead of one
	 * line per group: the loaders are not meant to produce them, and when
	 * GET_DUPLICATE_FILES did (a window holding only a group's target) a
	 * first scan printed thousands.
	 */
	unsigned long long	single_groups_skipped;
	/*
	 * Whether to measure the fiemap "net change in shared extents". It
	 * feeds only the machine-readable line (stdout not a tty; see
	 * dedupe_report_print()), so on an interactive run the per-group
	 * post-dedupe FIEMAP is pure waste. Set once when the phase starts;
	 * the report carries it, so the printer prints that line exactly when
	 * the figure was measured.
	 */
	bool			report_net_shared;

	GThreadPool		*dedupe_pool;
	/*
	 * Address only: the happens-before token workers publish on when they
	 * finish, collected in dedupe_phase_end(). Deliberately not
	 * dedupe_pool, which that teardown clears out from under a worker's
	 * tail. See tsan.h.
	 */
	char			dedupe_pool_token;
	GMutex			producer_mutex;	/* guards the in-flight list + counts */
	GCond			producer_cond;	/* producer waits; workers/seal signal */
	/* Every batch from its seal to its reap, in generation order. */
	struct list_head	inflight_batches;
	unsigned int		inflight_count;
	/*
	 * The batch the producer is loading into, between dedupe_begin_batch()
	 * and dedupe_seal_batch(); NULL the rest of the time. Producer thread
	 * only; read by the L2 checks in free_batch() and dedupe_drain().
	 */
	struct dedupe_batch	*open_batch;
	/*
	 * Set when a reaped batch was cut short by a signal: from then on no
	 * batch moves the watermark, not even a later one that did finish,
	 * because the watermark names a prefix of generations and this one has
	 * groups left. Producer thread only.
	 */
	bool			watermark_frozen;
	/*
	 * Test hook (DUPEREMOVE_DEDUPE_DELAY_MS): hold each dedupe worker back
	 * so a batch is still in flight while the producer loads the next one.
	 * That is the ordering #227 needs - a reap has to land in the middle of
	 * a load - and on a test-sized tree a batch otherwise finishes long
	 * before the next load starts, so the window never opens. Read once on
	 * the producer thread in dedupe_phase_begin(); unset in normal use, so
	 * this costs one predictable-branch load per group.
	 */
	useconds_t		dedupe_delay_us;
	/* Called on the producer thread when a batch (and all earlier ones)
	 * complete, to advance the durable dedupe_seq. Provided by the caller
	 * of the phase. */
	void			(*batch_complete_cb)(unsigned int seq_hi);
	/*
	 * Every system call the workers make on the files they dedupe
	 * (dedupe_io.h): dedupe_io_sys, or a unit test's in-memory filesystem.
	 * Set by dedupe_phase_begin(), before any worker exists.
	 */
	const struct dedupe_io_ops	*io;
	/*
	 * Where the workers report what the hashfile has to learn: a member
	 * gone, a group's rows after its dedupe (run_dedupe.h). Set by
	 * dedupe_phase_begin(), like io.
	 */
	const struct dedupe_sink_ops	*sink;

	/*
	 * Per-destination failures, tallied across the whole phase. A single
	 * bad group can have a hundred failing destinations; printing one line
	 * each floods the console, so the default view is one aggregate line
	 * in the final summary and the per-file detail moved behind -v.
	 * dest_changed is our own pre-flight size check (this file moved since
	 * the scan); dest_differs is the kernel's byte-compare verdict on a
	 * pair we believed identical - a property of the pair, not of the file
	 * we happen to name. Different causes, counted apart so the summary
	 * can name the right one.
	 */
	_Atomic uint64_t	dedupe_dest_changed;
	_Atomic uint64_t	dedupe_dest_differs;
	_Atomic uint64_t	dedupe_dest_errors;
	/* Destinations skipped because they already shared all storage with
	 * the target (deduping them would have been a no-op). See
	 * fiemap_maps_share(). */
	_Atomic uint64_t	dedupe_dest_already_shared;
} phase = {
	.inflight_batches = LIST_HEAD_INIT(phase.inflight_batches),
};

void print_dupes_table(struct results_tree *res, bool whole_file)
{
	struct rb_root *root = &res->root;
	struct rb_node *node = rb_first(root);
	struct dupe_extents *dext;
	struct extent *extent;
	char *kind;
	char id[DIGEST_SHORT_HEX];

	if (whole_file)
		kind = "files";
	else
		kind = "extents";

	if (quiet || res->num_dupes == 0)
		return;

	log_printf(stdout, "Simple read and compare of file data found %u "
		   "instances of %s that might benefit from deduplication.\n",
		   res->num_dupes, kind);

	while (1) {
		if (node == NULL)
			break;

		dext = rb_entry(node, struct dupe_extents, de_node);
		digest_to_hex(id, dext->de_hash, DIGEST_SHORT_LEN);

		log_printf(stdout, "Showing %u identical %s of length %s with "
			   "id %s\n", dext->de_num_dupes, kind,
			   pretty_size(dext->de_len), id);
		log_printf(stdout, "Start\t\tFilename\n");
		list_for_each_entry(extent, &dext->de_extents, e_list) {
			/*
			 * Sized to the whole escaped name rather than a fixed
			 * buffer: a path may exceed PATH_MAX (#117), and this
			 * report is what a user feeds back to -R - truncating
			 * one to a valid-looking parent directory made two
			 * distinct members of a group print identically.
			 */
			declare_display_path(name, extent->e_file->filename);

			log_printf(stdout, "%s\t\"%s\"\n",
				   pretty_size(extent->e_loff), name);
		}

		node = rb_next(node);
	}
}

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
			atomic_fetch_add(&phase.dedupe_dest_differs, 1);
		} else {
			if (target_status < 0)
				status_str = strerror(-target_status);
			atomic_fetch_add(&phase.dedupe_dest_errors, 1);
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
		ret = filerec_open(file, true, phase.io);
		if (ret)
			return;

		ret = fiemap_count_shared(phase.io, file->fd, extent->e_loff,
					  extent->e_loff + dext->de_len, &bytes);

		*shared += bytes;
		filerec_close(file, phase.io);

		if (ret)
			return;
	}
}

static int disk_extent_grew(const struct dupe_extents *dext,
			    const struct extent *extent)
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
 * Whether the cull drops `member` before any I/O: by the physical offsets the
 * scan stored, it already sits on `target`'s storage, so deduping it would be
 * a no-op. A cheap pre-filter that saves the exact fiemap_maps_share() call
 * plan_member() would otherwise make for it.
 *
 * The two tiers only coexist safely under one rule: **this must never cull
 * anything fiemap_maps_share() would not also skip.** Both are therefore
 * relative to the target. Culling pairwise instead - one survivor per distinct
 * poff - is what broke that and made dedupe non-convergent; see
 * .claude/rules/dedupe-convergence.md for why (#186).
 *
 * A target poff of 0 means fiemap failed or was never run, so we cannot tell
 * what is shared: whole-file groups load that way (GET_DUPLICATE_FILES has no
 * fiemap to draw on) and lean entirely on the exact check. disk_extent_grew()
 * means a physical extent is shorter than the duplicate range. Either way,
 * the member stays.
 */
static bool plan_cull_by_poff(const struct dupe_extents *dext,
			      const struct extent *target,
			      const struct extent *member)
{
	uint64_t tgt_poff = extent_poff(target);

	if (tgt_poff == 0 || disk_extent_grew(dext, target))
		return false;
	return member != target && extent_poff(member) == tgt_poff &&
	       !disk_extent_grew(dext, member);
}

/*
 * Remove the members plan_cull_by_poff() drops, against the group's first
 * member, from the group and its results tree. Once fewer than two remain the
 * group is freed, and *ret_dext is NULL.
 */
static void cull_by_poff(struct dupe_extents **ret_dext,
			 struct results_tree *res)
{
	struct dupe_extents *dext = *ret_dext;
	struct extent *target = list_first_entry(&dext->de_extents,
						 struct extent, e_list);
	struct extent *extent, *tmp;

	list_for_each_entry_safe(extent, tmp, &dext->de_extents, e_list) {
		unsigned int left;

		if (!plan_cull_by_poff(dext, target, extent))
			continue;

		if (debug) {
			declare_display_path(disp, extent->e_file->filename);

			dprintf("Remove extent (\"%s\", %"PRIu64", %"PRIu64")\n",
				disp, extent_poff(extent), extent_plen(extent));
		}

		/* Cascades to a full free once fewer than two members remain;
		 * takes the tree's own lock (results-tree.h). */
		left = results_tree_remove_extent(res, extent);

		if (left == 0) {
			*ret_dext = NULL;
			return;
		}
	}
}

/*
 * The dedupe target - the source the kernel reads, and what every other member
 * is pointed at - is the group's *first* member: the cull culls against it, and
 * elect_target() takes it unless it cannot be used at all.
 *
 * Nothing in this file ranks the members. GET_DUPLICATE_FILES does, ranking
 * each group with row_number() over (partition by digest, size order by
 * (flags & 2) desc, nr_extents, id) and sorting that member first: read-only
 * first, because the kernel will not write into one (#172), then
 * least-fragmented, then lowest id to break the tie. Every column is fixed at
 * scan time, so every window elects the same target and the copies converge on
 * one physical extent instead of one cluster per pass (#197).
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
 * against W0 for the paths that never reach the kernel (the poff cull, changed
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

/* What plan_member() decided for one member. */
enum member_fate {
	MEMBER_READY,		/* the target, or a destination to queue */
	MEMBER_GONE,		/* ENOENT: deleted since the scan */
	MEMBER_UNOPENABLE,	/* any other open error: EACCES, EIO, ... */
	MEMBER_CHANGED,		/* its size changed since the scan */
	MEMBER_SHARED,		/* already on the target's storage */
};

struct member_plan {
	enum member_fate	fate;
	/* A READY destination's bytes not yet on storage the group accounted
	 * for: what add_extent_to_dedupe() credits it with (#187, #191). */
	uint64_t		unshared;
	/* CHANGED: its size now. */
	uint64_t		size;
};

/* One group's plan: what plan_member() is given and keeps across members. */
struct group_plan {
	const struct dedupe_io_ops	*io;
	/* Every member opened, until its batch closes them all. */
	struct open_once		*open_files;
	uint64_t			len;		/* the group's de_len */
	bool				whole_file;
	/* NULL until elect_target() picks one; from then on plan_member()
	 * also asks whether a member already shares the target's storage. */
	struct extent			*target;
	/*
	 * The target's extent map, fetched for the first destination asked,
	 * once the target is open; tgt_mapped says the attempt was made, so a
	 * target we cannot fiemap is not retried for every remaining member.
	 * cmp_len is what the check compares: all of `len` the kernel would
	 * dedupe.
	 */
	struct fiemap			*tgt_map;
	bool				tgt_mapped;
	uint64_t			cmp_len;
	/*
	 * Storage this group has already accounted for: the target's, plus
	 * each destination's as it is measured, so two destinations that
	 * already share an extent are not both credited for it (#191). Seeded
	 * on first real use: a run over an already-shared tree never needs it.
	 */
	struct fiemap_phys_set		seen;
	bool				seen_built;
};

static void group_plan_release(struct group_plan *plan)
{
	fiemap_phys_set_free(&plan->seen);
	free(plan->tgt_map);
}

/*
 * Decide one member's fate, issuing no FIDEDUPERANGE: open it (once open, it
 * stays on plan->open_files whatever the verdict, until its batch closes),
 * check that it has not changed since the scan, and - once a target is
 * elected - whether it already shares the target's storage, measuring what it
 * does not share. Counts nothing; the caller accounts a member it does not
 * queue (account_skip()). Prints the -v "Add extent" line, and filerec_open()
 * prints an open error other than ENOENT ("Error N ... while opening") at any
 * verbosity.
 */
static struct member_plan plan_member(struct group_plan *plan,
				      struct extent *member)
{
	struct member_plan p = { .fate = MEMBER_READY };
	struct filerec *file = member->e_file;
	struct fiemap *dest_map;
	struct stat st;
	int err;

	err = filerec_open_once(file, plan->open_files);
	if (err) {
		p.fate = err == ENOENT ? MEMBER_GONE : MEMBER_UNOPENABLE;
		return p;
	}

	/*
	 * The file may have been rewritten since it was scanned. A range past
	 * the current EOF makes the kernel fail the whole destination with
	 * EINVAL, as does an unaligned length that no longer ends exactly at
	 * EOF (whole-file dedupe of odd-sized files relies on that). Either way
	 * the content changed - skip the member and let the next scan re-hash
	 * it, and count it with the "changed since scan" results.
	 *
	 * Whole-file groups carry the exact scanned size, so any size change
	 * disqualifies. Extent lengths come from fiemap and are rounded up to
	 * the next block, so a final extent legitimately overshoots EOF by up
	 * to a block (clamped before the ioctl) - only a shortfall of a whole
	 * block or more means the file really shrank.
	 */
	if (plan->io->fstat(file->fd, &st) == 0 &&
	    (plan->whole_file ?
	     (uint64_t)st.st_size != plan->len :
	     (uint64_t)st.st_size + dedupe_blocksize(plan->io, file->fd) - 1 <
	     member->e_loff + plan->len)) {
		p.fate = MEMBER_CHANGED;
		p.size = (uint64_t)st.st_size;
		return p;
	}

	if (verbose) {
		declare_display_path(disp, file->filename);

		vprintf("[%p] Add extent for file \"%s\" at offset %s (%d)\n",
			g_thread_self(), disp, pretty_size(member->e_loff),
			file->fd);
	}

	/* The target has nothing to be compared with. */
	if (!plan->target)
		return p;

	/*
	 * One map of this destination answers both questions: is it already
	 * on the target's extents, so deduping it would be a byte-for-byte
	 * no-op the kernel would still read and compare in full (upstream
	 * #331), and if not, how much of it is genuinely duplicated - which is
	 * all the run may claim it freed (#187).
	 */
	if (!plan->tgt_mapped) {
		plan->tgt_mapped = true;
		/* Compare only what a dedupe would actually share, or the
		 * trailing partial block of an unaligned file - which the
		 * kernel never shares - makes the check unsatisfiable and every
		 * such file is resubmitted on every run. */
		plan->cmp_len = dedupe_shareable_len(plan->io,
						     plan->target->e_file->fd,
						     plan->len);
		plan->tgt_map = do_fiemap_range(plan->io,
						plan->target->e_file->fd,
						plan->target->e_loff,
						plan->cmp_len);
	}
	/* Nothing to measure against: credit the whole range, as the figure
	 * did before it could measure at all. */
	p.unshared = plan->cmp_len;
	if (!plan->tgt_map)
		return p;

	dest_map = do_fiemap_range(plan->io, file->fd, member->e_loff,
				   plan->cmp_len);
	if (fiemap_maps_share(plan->tgt_map, plan->target->e_loff, dest_map,
			      member->e_loff, plan->cmp_len)) {
		p.fate = MEMBER_SHARED;
	} else {
		if (!plan->seen_built) {
			plan->seen_built = true;
			fiemap_phys_set_init(&plan->seen, plan->tgt_map);
		}
		p.unshared = fiemap_unshared_bytes(&plan->seen, dest_map,
						   member->e_loff,
						   plan->cmp_len);
	}
	free(dest_map);
	return p;
}

/*
 * Count and report a member plan_member() did not find READY. A changed or
 * already-shared one was opened and stays open with the rest of its batch; a
 * gone or unopenable one never was.
 */
static void account_skip(const struct member_plan *p, struct extent *member,
			 struct group_progress *gp, uint64_t len)
{
	struct filerec *file = member->e_file;

	switch (p->fate) {
	case MEMBER_READY:
		break;
	case MEMBER_GONE:
	case MEMBER_UNOPENABLE:
		if (p->fate == MEMBER_GONE) {
			/*
			 * File were deleted. Maybe it was scanned
			 * a long time ago. Let's clean the db.
			 */
			phase.sink->remove_file(phase.sink->arg,
						file->filename);
		} else {
			/* Still there, and not deduped: a failure the
			 * summary has to name (EACCES, EIO, ...). */
			atomic_fetch_add(&phase.dedupe_dest_errors, 1);
		}
		/*
		 * Verbose-only: worker threads run while the in-place
		 * dedupe status bar is redrawing, and an eprintf here
		 * lands in the middle of that line. This matches the
		 * other per-file dedupe notices (vprintf), and the bar
		 * is disabled under -v anyway, so it prints cleanly.
		 */
		if (verbose) {
			declare_display_path(disp, file->filename);

			vprintf("%s: Skipping dedupe.\n", disp);
		}
		break;
	case MEMBER_CHANGED:
		atomic_fetch_add(&phase.dedupe_dest_changed, 1);
		if (verbose) {
			declare_display_path(disp, file->filename);

			vprintf("%s: size changed since the scan (now %llu "
				"bytes, needs at least %llu). Skipped - the "
				"next scan will re-hash it.\n", disp,
				(unsigned long long)p->size,
				(unsigned long long)(member->e_loff + len));
		}
		break;
	case MEMBER_SHARED:
		atomic_fetch_add(&phase.dedupe_dest_already_shared, 1);
		group_tick(gp, len); /* skipped, but credit its work */
		if (verbose) {
			declare_display_path(disp, file->filename);

			vprintf("[%p] %s already shares the target's extents; "
				"skipping.\n", g_thread_self(), disp);
		}
		break;
	}
}

static struct extent *next_member(struct dupe_extents *dext,
				  struct extent *member)
{
	return list_is_last(&member->e_list, &dext->de_extents) ? NULL :
	       list_next_entry(member, e_list);
}

/*
 * The member iterator: plan members from *next on until one is READY and
 * return it, accounting each one that is not; NULL once the group runs out.
 * *next moves past every member planned. `unshared`, if given, gets the READY
 * member's plan.unshared.
 */
static struct extent *next_ready(struct group_plan *plan,
				 struct dupe_extents *dext,
				 struct extent **next,
				 struct group_progress *gp, uint64_t *unshared)
{
	while (*next) {
		struct extent *member = *next;
		struct member_plan p = plan_member(plan, member);

		*next = next_member(dext, member);
		if (p.fate == MEMBER_READY) {
			if (unshared)
				*unshared = p.unshared;
			return member;
		}
		account_skip(&p, member, gp, plan->len);
	}
	return NULL;
}

/*
 * Elect the target: the first member that can be used - the group's first,
 * unless it is gone, unopenable or changed since the scan - provided another
 * member follows it to dedupe against it. Without one, close everything opened
 * and return NULL: there is nothing to dedupe.
 */
static struct extent *elect_target(struct group_plan *plan,
				   struct dupe_extents *dext,
				   struct extent **next,
				   struct group_progress *gp)
{
	struct extent *target = next_ready(plan, dext, next, gp, NULL);

	if (target && *next)
		return target;
	filerec_close_open_list(plan->open_files);
	return NULL;
}

/* An empty request against the target, its rounds ticking the progress. */
static struct dedupe_ctxt *new_batch(const struct group_plan *plan,
				     unsigned int members,
				     struct group_progress *gp)
{
	struct dedupe_ctxt *ctxt = new_dedupe_ctxt(members,
						   plan->target->e_loff,
						   plan->len,
						   plan->target->e_file,
						   plan->io);

	if (ctxt) {
		ctxt->progress_fn = group_tick;
		ctxt->progress_arg = gp;
	}
	return ctxt;
}

/*
 * Queue READY members from *next on until `ctxt` holds as many destinations as
 * one call takes (MAX_DEDUPES_PER_IOCTL - 1: add_extent_to_dedupe() says when)
 * or the group runs out; *next is then where the next batch starts, or NULL.
 * ENOMEM when a destination could not be queued.
 */
static int fill_batch(struct group_plan *plan, struct dedupe_ctxt *ctxt,
		      struct dupe_extents *dext, struct extent **next,
		      struct group_progress *gp)
{
	struct extent *member;
	uint64_t unshared;

	while ((member = next_ready(plan, dext, next, gp, &unshared))) {
		int rc = add_extent_to_dedupe(ctxt, member->e_loff,
					      member->e_file, unshared);

		if (rc < 0) {
			/* This can only be ENOMEM. */
			declare_display_path(disp, member->e_file->filename);

			eprintf("%s: Request not queued.\n", disp);
			return ENOMEM;
		}
		if (rc == 0)
			break;	/* full */
	}
	return 0;
}

/*
 * Issue a batch: every round of its request (dedupe_extents() drives the round
 * iterator), then its results. A batch whose members were all skipped has
 * nothing queued and asks nothing.
 */
static void run_batch(struct dedupe_ctxt *ctxt, struct dupe_extents *dext,
		      uint64_t *freed_bytes)
{
	if (!ctxt->num_queued)
		return;

	if (verbose) {
		declare_display_path(disp, ctxt->ioctl_file->filename);
		char id[DIGEST_SHORT_HEX];

		digest_to_hex(id, dext->de_hash, DIGEST_SHORT_LEN);
		log_printf(stdout, "[%p] Dedupe %u extents (id: %s) with "
			   "target: (%s, %s), \"%s\"\n",
			   g_thread_self(), ctxt->num_queued, id,
			   pretty_size(ctxt->orig_file_off),
			   pretty_size(ctxt->orig_len), disp);
	}

	if (dedupe_extents(ctxt)) {
		int err = errno;

		eprintf("FAILURE: Dedupe ioctl returns %d: %s\n", err,
			strerror(err));
	}
	/* Earlier rounds may have shared part of it (#280). */
	process_dedupe_results(ctxt, freed_bytes);
}

/*
 * Re-open the target for the batch starting at `next`: closing the last batch
 * closed it. If it cannot be, nothing from `next` on is deduped, so those
 * members are counted as failed (#317) and this returns false.
 */
static bool reopen_target(struct group_plan *plan, struct dupe_extents *dext,
			  struct extent *next)
{
	struct extent *rest;
	uint64_t dropped = 0;
	int err = filerec_open_once(plan->target->e_file, plan->open_files);

	if (!err)
		return true;

	declare_display_path(disp, plan->target->e_file->filename);

	for (rest = next; rest; rest = next_member(dext, rest))
		dropped++;
	atomic_fetch_add(&phase.dedupe_dest_errors, dropped);
	eprintf("%s: Could not re-open as target: %s; %"PRIu64" remaining "
		"duplicates not deduped.\n", disp, strerror(err), dropped);
	return false;
}

#define	DEDUPE_EXTENTS_CLEANED	(-1)
/*
 * Dedupe one group: cull the members already on the target's storage
 * (plan_cull_by_poff()), elect the target, then one batch at a time - plan
 * members into a request until it holds one call's worth of destinations
 * (plan_member()), issue its rounds, close every member it opened, re-open the
 * target for the next. Returns 0, ENOMEM (the only error worth bubbling up), or
 * DEDUPE_EXTENTS_CLEANED when the cull freed the group.
 */
static int dedupe_extent_list(struct dupe_extents *dext,
			      struct group_progress *gp, bool whole_file_dedup,
			      struct results_tree *res,
			      uint64_t *fiemap_bytes, uint64_t *freed_bytes,
			      unsigned long long passno)
{
	int ret = 0;
	uint64_t shared_prev = 0, shared_post = 0;
	struct pscan_thread *slot = gp->slot;
	struct dedupe_ctxt *ctxt = NULL;
	struct extent *next;
	OPEN_ONCE(open_files, phase.io);
	_cleanup_(group_plan_release) struct group_plan plan = {
		.io		= phase.io,
		.open_files	= &open_files,
		.len		= dext->de_len,
		.whole_file	= whole_file_dedup,
	};

	abort_on(dext->de_num_dupes < 2);

	/* Per-group detail is noisy on large runs; show it only with -v. The
	 * default view is the live progress bar started in dedupe_results(). */
	if (verbose) {
		char id[DIGEST_SHORT_HEX];

		digest_to_hex(id, dext->de_hash, DIGEST_SHORT_LEN);
		/* One call, one line: concurrent output cannot tear it. */
		log_printf(stdout, "[%p] (%0*llu/%llu) Try to dedupe extents "
			   "with id %s\n", g_thread_self(),
			   (int)atomic_load_explicit(&phase.leading_spaces,
						     memory_order_relaxed),
			   passno,
			   atomic_load_explicit(&phase.total_dedupe_passes,
						memory_order_relaxed),
			   id);
	}

	/*
	 * The target is the head of the list, and everything below is relative
	 * to it, so nothing may reorder the list from here on.
	 *
	 * Whole-file groups get their target elected by the loader, from data
	 * fixed at scan time, so that every generation window picks the same
	 * one; electing it here from a live fiemap made windows disagree and
	 * strand a cluster (#197). See GET_DUPLICATE_FILES.
	 *
	 * The cull frees dext once fewer than two members are left; the caller
	 * is then told not to reference it any more.
	 */
	cull_by_poff(&dext, res);
	if (!dext) {
		vprintf("[%p] Skipping - extents are already deduped.\n",
		       g_thread_self());
		return DEDUPE_EXTENTS_CLEANED;
	}

	/*
	 * Do this after the cull as it may have removed some extents.
	 * Skipped unless we'll actually report net_shared (see report_net_shared).
	 */
	if (phase.report_net_shared)
		add_shared_extents(dext, &shared_prev);

	/* The cull may have changed the group; show the real target and
	 * remaining work on this thread's status line. */
	slot_show_group(slot, dext);

	next = list_first_entry(&dext->de_extents, struct extent, e_list);
	plan.target = elect_target(&plan, dext, &next, gp);

	while (plan.target && next) {
		ctxt = new_batch(&plan, dext->de_num_dupes, gp);
		if (ctxt == NULL) {
			eprintf("Out of memory while "
				"allocating dedupe context.\n");
			ret = ENOMEM;
			goto out;
		}
		ret = fill_batch(&plan, ctxt, dext, &next, gp);
		if (ret)
			goto out;

		run_batch(ctxt, dext, freed_bytes);

		/* Every member the batch opened, skipped ones and the target
		 * included. */
		filerec_close_open_list(&open_files);
		free_dedupe_ctxt(ctxt);
		ctxt = NULL;

		if (next && !reopen_target(&plan, dext, next))
			break;
	}

	/*
	 * Every batch closes what it opened, and elect_target() what it opened
	 * when it found no target, so nothing is open here. It used to be
	 * (upstream #392, #218, which aborted a whole run on a large tree):
	 * the round after a full batch begins with the re-opened target, and
	 * when its only member was skipped the loop left with the target still
	 * open. A group has to fill an ioctl batch before that is reachable -
	 * the rounds restart at members 120, 239, ... - and snapshot and backup
	 * trees are exactly that shape: hundreds of identical copies, some of
	 * which are routinely skipped.
	 */
	abort_on(!RB_EMPTY_ROOT(&open_files.root));

	if (phase.report_net_shared)
		add_shared_extents_post(dext, &shared_post);

	/*
	 * It's entirely possible that some other process is
	 * manipulating files underneath us. Take care not to
	 * report some randomly enormous 64 bit value.
	 */
	if (shared_prev  < shared_post)
		*fiemap_bytes += shared_post - shared_prev;

out:
	/* ENOMEM leaves members open and a request allocated. */
	filerec_close_open_list(&open_files);
	free_dedupe_ctxt(ctxt);

	abort_on(!RB_EMPTY_ROOT(&open_files.root));

	return ret;
}

static int fiemap_scan_extent(struct extent *extent)
{
	int ret = 0;

	ret = filerec_open(extent->e_file, true, phase.io);
	if (ret)
		return ret;

	/*
	 * We only need this one extent's physical offset. On a large/fragmented
	 * file, do_fiemap() would enumerate every extent just to fetch it.
	 */
	ret = fiemap_first_extent_poff(phase.io, extent->e_file->fd,
				       extent->e_loff, extent_len(extent),
				       &extent->e_poff);
	filerec_close(extent->e_file, phase.io);
	return ret;
}

/* The sink holds its write lock: the progress line says "commit" from here. */
static void slot_committing(void *ctx)
{
	struct pscan_thread *slot = ctx;

	slot->status = thread_committing;
}

static int extent_dedupe_worker(struct dupe_extents *dext,
				struct group_progress *gp, bool whole_file_dedup,
				struct results_tree *res,
				uint64_t *fiemap_bytes, uint64_t *freed_bytes)
{
	int ret;
	unsigned long long passno = __atomic_add_fetch(&phase.curr_dedupe_pass, 1, __ATOMIC_SEQ_CST);

	struct extent *extent;
	struct pscan_thread *slot = gp->slot;
	struct dedupe_sink_row *rows;
	unsigned int members = 0, n = 0;

	ret = dedupe_extent_list(dext, gp, whole_file_dedup, res, fiemap_bytes,
				 freed_bytes, passno);
	if (ret) {
		if (ret == DEDUPE_EXTENTS_CLEANED)
			return 0;
		/* dedupe_extent_list already printed to stderr for us */
		return ret;
	}

	/*
	 * The group's rows for the hashfile, in member order. Whole-file: every
	 * member, whose extent hashes the sink drops - the kernel may have
	 * remapped them, and even if some other file shares one of those
	 * extents, keeping the whole file deduplicated is the better move.
	 * TODO: do not delete the extents but rescan every file to fetch the
	 * new extent mapping as well as the new hashes.
	 *
	 * Extent: each member whose physical offset rescans, with the new one.
	 * The rescan happens here, before the sink takes the write lock (#325):
	 * each is an open + FIEMAP + close, about half of what the commit used
	 * to hold dbfile_lock() for, and every other worker's commit (and, with
	 * an in-memory hashfile, the producer's loads) waits on that lock.
	 */
	list_for_each_entry(extent, &dext->de_extents, e_list)
		members++;
	rows = g_new(struct dedupe_sink_row, members);
	list_for_each_entry(extent, &dext->de_extents, e_list) {
		if (!whole_file_dedup && fiemap_scan_extent(extent))
			continue;
		rows[n++] = (struct dedupe_sink_row){
			.fileid	= extent->e_file->fileid,
			.loff	= extent->e_loff,
			.poff	= extent->e_poff,
		};
	}

	/* "wait lock" until the sink holds it (slot_committing()). The sink
	 * writes the whole group in one transaction: otherwise every row is
	 * its own implicit one, a WAL commit per extent, which dominates the
	 * phase for groups with many duplicates. */
	slot->status = thread_waiting_lock;
	phase.sink->commit_group(phase.sink->arg, &(struct dedupe_sink_group){
		.whole_file	= whole_file_dedup,
		.n		= n,
		.rows		= rows,
		.locked		= slot_committing,
		.ctx		= slot,
	});
	g_free(rows);

	if (!list_empty(&dext->de_extents))
		results_tree_free_group(res, dext);

	return 0;
}

/* Signal the producer when a batch has no work left to run. Caller must hold
 * producer_mutex. A batch is complete only once every item finished AND the
 * producer sealed it (so an all-fast batch isn't reaped early). */
static void batch_maybe_complete_locked(struct dedupe_batch *batch)
{
	if (batch->outstanding == 0 && batch->state == BATCH_SEALED)
		g_cond_signal(&phase.producer_cond);
}

static void dedupe_worker_body(void *priv)
{
	uint64_t fiemap_bytes = 0ULL;
	uint64_t freed_bytes = 0ULL;
	struct dedupe_work_item *item = priv;
	struct dupe_extents *dext = item->dext;
	struct dedupe_batch *batch = item->batch;
	bool whole_file = item->whole_file;

	/* Before anything below reads the group. */
	ownership_check(dext->de_owner == DEXT_WORKER,
			"L1: a worker runs only a group pushed to it");
	struct results_tree *res = whole_file ? &batch->res_files
					      : &batch->res_extents;
	_cleanup_(pscan_reset_thread) struct pscan_thread *slot =
				pscan_claim_slot(gettid(), thread_deduping);
	struct group_progress gp = { .slot = slot, .ticked = 0 };
	/*
	 * The group's total byte work, captured BEFORE any dedupe: the worker
	 * can free dext (results_tree_free_group()), so de_len/de_num_dupes
	 * must not be read afterwards.
	 */
	uint64_t w0 = dext_work(dext);

	free(item);	/* the item is consumed; dext/batch captured above */

	if (phase.dedupe_delay_us)
		usleep(phase.dedupe_delay_us);	/* test hook, see above */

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
		g_mutex_lock(&phase.producer_mutex);
		batch->cut_short = true;
		batch->outstanding--;
		batch_maybe_complete_locked(batch);
		g_mutex_unlock(&phase.producer_mutex);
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
	 * (poff-cull removals, changed-since-scan, ENOENT/EINVAL failures,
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
	g_mutex_lock(&phase.producer_mutex);
	batch->outstanding--;
	batch_maybe_complete_locked(batch);
	g_mutex_unlock(&phase.producer_mutex);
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
	oans_tsan_work_done(&phase.dedupe_pool_token);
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
 * The producer's read of a group: one it has not pushed (L1). A pushed group is
 * its worker's, which may already have freed it.
 */
static inline struct dupe_extents *producer_dext(struct dupe_extents *dext)
{
	ownership_check(dext->de_owner == DEXT_PRODUCER,
			"L1: the producer reads no group it pushed");
	return dext;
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
		dext = producer_dext(rb_entry(node, struct dupe_extents,
					      de_node));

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
			phase.single_groups_skipped++;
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
		uint64_t w0 = dext_work(producer_dext(sorted[i]));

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
		 * counted. Completion is still gated on the seal, so the
		 * count only matters once the producer has sealed the batch.
		 */
		atomic_fetch_add(&batch->outstanding, 1);
#ifdef OANS_OWNERSHIP_CHECKS
		/* The worker's from here on: the pool may run it at once. */
		sorted[i]->de_owner = DEXT_WORKER;
#endif
		pool_push(phase.dedupe_pool, item);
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

	abort_on(!b);	/* OOM; calloc zeroed outstanding, state LOADING */
	init_results_tree(&b->res_files);
	init_results_tree(&b->res_extents);
	b->held = g_ptr_array_new();
	b->seq_hi = seq_hi;
	INIT_LIST_HEAD(&b->list);
	ownership_check(phase.open_batch == NULL,
			"the producer loads one batch at a time");
	phase.open_batch = b;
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

	atomic_store_explicit(&phase.leading_spaces,
			      num_digits(atomic_fetch_add_explicit(
				      &phase.total_dedupe_passes, res->num_dupes,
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
	 * Nor may a batch be reaped while another one is being loaded (L2). A
	 * batch takes its filerec refs in push_results(), so between a load and
	 * its push the loading batch's groups point at filerecs kept alive only
	 * by the refs of the batches reaped here - and a group spanning two
	 * windows (the anchor member) is exactly that shape. Dropping those
	 * refs here frees the filerec out from under the loading batch, which
	 * then walks into it: issue #227, where dedupe_drain() for the
	 * block-hash search sat in the middle of the load. Reaps belong before
	 * dedupe_begin_batch.
	 */
	rule_check(phase.open_batch == NULL,
		   "L2: no batch is reaped while one is loading (#227)");
	ownership_check(b->state == BATCH_SEALED,
			"a batch is reaped once, after its seal");

	/* cut_short was written under producer_mutex before the worker's
	 * last decrement, which the reap observed under the same lock. */
	if (b->cut_short)
		phase.watermark_frozen = true;
	if (phase.batch_complete_cb && !phase.watermark_frozen)
		phase.batch_complete_cb(b->seq_hi);

	free_results_tree(&b->res_files);
	free_results_tree(&b->res_extents);
	for (i = 0; i < b->held->len; i++)
		filerec_put(g_ptr_array_index(b->held, i));
	g_ptr_array_free(b->held, TRUE);
	ownership_poison(b, sizeof(*b));	/* a stale reap sees no state */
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
	while (!list_empty(&phase.inflight_batches)) {
		struct dedupe_batch *b = list_first_entry(&phase.inflight_batches,
							  struct dedupe_batch,
							  list);

		if (b->outstanding != 0 || b->state != BATCH_SEALED)
			break;	/* front not done; FIFO order => stop here */

		list_del(&b->list);
		phase.inflight_count--;
		g_mutex_unlock(&phase.producer_mutex);
		free_batch(b);
		g_mutex_lock(&phase.producer_mutex);
	}
}

/* Block the producer until an in-flight slot is free (the RAM double buffer),
 * reaping completed batches while it waits. */
void dedupe_await_slot(void)
{
	g_mutex_lock(&phase.producer_mutex);
	reap_ready_locked();
	while (phase.inflight_count >= DEDUPE_MAX_INFLIGHT) {
		g_cond_wait(&phase.producer_cond, &phase.producer_mutex);
		reap_ready_locked();
	}
	g_mutex_unlock(&phase.producer_mutex);
}

/* Finish a batch: mark it sealed, enqueue it in generation order, and reap it
 * (and any earlier ready batch) if it is already complete. */
void dedupe_seal_batch(struct dedupe_batch *b)
{
	ownership_check(phase.open_batch == b && b->state == BATCH_LOADING,
			"a batch is sealed once, after its begin");
	phase.open_batch = NULL;
	g_mutex_lock(&phase.producer_mutex);
	b->state = BATCH_SEALED;
	list_add_tail(&b->list, &phase.inflight_batches);
	phase.inflight_count++;
	reap_ready_locked();
	g_mutex_unlock(&phase.producer_mutex);
}

/*
 * Open the streaming dedupe phase: one pool for the whole phase. on_complete is
 * invoked (producer thread) as each batch is reaped, in generation order, to
 * advance the durable dedupe_seq watermark.
 */
void dedupe_phase_begin(void (*on_complete)(unsigned int seq_hi),
			const struct dedupe_io_ops *io,
			const struct dedupe_sink_ops *sink,
			unsigned int nthreads)
{
	GError *err = NULL;
	const char *delay = test_hook(HOOK_DEDUPE_DELAY_MS);

	/*
	 * Every field but the locks, before any worker exists: a second phase
	 * in one process (the unit suite, a future multi-run) must not report
	 * the first one's counts.
	 */
	phase.batch_complete_cb = on_complete;
	phase.io = io;
	phase.sink = sink;
	/* The report carries this as net_shared_measured, and the printer
	 * prints the net-change line on it: this gates the fiemap work that
	 * produces net_shared, so reporting it without computing it would
	 * print a hard 0. */
	phase.report_net_shared = !isatty(STDOUT_FILENO);
	phase.curr_dedupe_pass = 0;
	phase.total_dedupe_passes = 0;
	phase.leading_spaces = 0;
	phase.single_groups_skipped = 0;
	phase.open_batch = NULL;
	phase.watermark_frozen = false;
	phase.inflight_count = 0;
	INIT_LIST_HEAD(&phase.inflight_batches);
	phase.dedupe_delay_us = delay ?
		(useconds_t)strtoul(delay, NULL, 10) * 1000 : 0;
	phase.dedupe_dest_changed = 0;
	phase.dedupe_dest_differs = 0;
	phase.dedupe_dest_errors = 0;
	phase.dedupe_dest_already_shared = 0;

	vprintf("Using %u threads for dedupe phase\n", nthreads);

	phase.dedupe_pool = g_thread_pool_new((GFunc) dedupe_worker, NULL,
					nthreads, TRUE, &err);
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
 * Wait until every sealed batch has completed and been reaped (producer
 * thread). Needed by the block-hash search (--dedupe-options=partial):
 * find_additional_dedupe() walks the GLOBAL filerec list, so earlier batches'
 * filerecs must be reaped first or the search would rescan the previous
 * window's files. Everywhere else the pipeline overlap is the whole point -
 * don't add drain points.
 */
void dedupe_drain(void)
{
	g_mutex_lock(&phase.producer_mutex);
	/* It would wait for a batch only the caller can seal, and reap the
	 * ones before it mid-load (#227): a drain belongs before
	 * dedupe_begin_batch(). */
	rule_check(phase.open_batch == NULL,
		   "L2: no drain while a batch is loading (#227)");
	while (phase.inflight_count > 0) {
		reap_ready_locked();
		if (phase.inflight_count > 0)
			g_cond_wait(&phase.producer_cond, &phase.producer_mutex);
	}
	g_mutex_unlock(&phase.producer_mutex);
}

/*
 * Close the dedupe phase: drain every in-flight batch (reaping in generation
 * order so the watermark lands on the last completed generation), tear down the
 * pool, and return the figures for one summary spanning the whole phase. This
 * prints nothing; the front end prints the report (dedupe_report_print()).
 */
struct dedupe_report dedupe_phase_end(void)
{
	struct dedupe_report r = { 0 };

	dedupe_drain();

	if (phase.dedupe_pool) {
		g_thread_pool_free(phase.dedupe_pool, FALSE, TRUE);	/* waits for exit */
		phase.dedupe_pool = NULL;
		oans_tsan_work_collect(&phase.dedupe_pool_token);
	}

	/* Every batch was reaped, and with it every ref. */
	filerec_check_unreferenced();

	pdedupe_end();
	pdedupe_counters(&r.groups, &r.reclaimed, &r.net_shared);
	/* Read after the pool joined: every worker's increments are in. */
	r.dest_changed = phase.dedupe_dest_changed;
	r.dest_differs = phase.dedupe_dest_differs;
	r.dest_errors = phase.dedupe_dest_errors;
	r.dest_already_shared = phase.dedupe_dest_already_shared;
	r.single_groups_skipped = phase.single_groups_skipped;
	r.net_shared_measured = phase.report_net_shared;
	return r;
}
