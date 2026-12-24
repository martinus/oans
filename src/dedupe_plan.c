/*
 * dedupe_plan.c
 *
 * Dedupe one group: cull the members already on the target's storage, elect
 * the target, plan each member, issue the batches and read their results. Runs
 * on a dedupe worker (dedupe_queue.c); owns no thread and no global.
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

#include <stdint.h>
#include <errno.h>
#include <string.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <sys/stat.h>

#include <glib.h>

#include "rbtree.h"
#include "list.h"
#include "csum.h"
#include "filerec.h"
#include "results-tree.h"
#include "dedupe.h"
#include "dedupe_io.h"
#include "util.h"
#include "term.h"
#include "progress.h"
#include "debug.h"
#include "fiemap.h"

#include "dedupe_sink.h"
#include "dedupe_plan.h"

static void add_shared_extents(struct dupe_extents *dext, uint64_t *shared)
{
	struct extent *extent;

	list_for_each_entry(extent, &dext->de_extents, e_list)
		*shared += extent_shared_bytes(extent);
}

/*
 * Fiemap the file and get our post-dedupe extent state.
 */
static void add_shared_extents_post(const struct dedupe_io_ops *io,
				    struct dupe_extents *dext, uint64_t *shared)
{
	int ret;
	uint64_t bytes = 0;
	struct extent *extent;
	struct filerec *file;

	list_for_each_entry(extent, &dext->de_extents, e_list) {
		file = extent->e_file;
		ret = filerec_open(file, true, io);
		if (ret)
			return;

		ret = fiemap_count_shared(io, file->fd, extent->e_loff,
					  extent->e_loff + dext->de_len, &bytes);

		*shared += bytes;
		filerec_close(file, io);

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

/* The file a group's progress row names: its first member's. */
const char *dext_first_path(struct dupe_extents *dext)
{
	return list_first_entry(&dext->de_extents, struct extent,
				e_list)->e_file->filename;
}

/* The group on the thread's status line (dedupe_plan.h). */
void slot_show_group(struct pscan_thread *slot, struct dupe_extents *dext)
{
	pscan_set_file(slot, dext_first_path(dext), dext_work(dext));
}

/* Credit `bytes` of the group's work (struct group_progress, dedupe_plan.h). */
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
	MEMBER_REPLACED,	/* its name holds another file, or none we read */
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
	/* The phase's io, sink and tally. */
	struct dedupe_env		*env;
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

	/* The members queued in the current batch: what a result names. */
	struct extent			*batch[MAX_DEDUPES_PER_IOCTL - 1];
	unsigned int			nr_batch;

	/*
	 * A target the kernel shares with only some members (a NOCOW file and
	 * its normal copies) leaves the rest to another target: `refused`
	 * collects the members this target was refused for, `only` is the set
	 * the current target was elected from (NULL: the whole group).
	 * next_round() turns one into the other. `took` counts the members the
	 * current target got, by a dedupe or because they shared it already,
	 * and `copy` is the last of them; `fruitless` the targets in a row that
	 * got none.
	 */
	GHashTable			*refused;
	GHashTable			*only;
	unsigned int			took;
	struct extent			*copy;
	unsigned int			fruitless;

	/*
	 * The files the next run has to try again (struct dedupe_sink_retry,
	 * repeats allowed): every member an error kept from being deduped,
	 * refused ones included. retry_all adds the whole group: its target
	 * failed, or is not the file it was, so its members may now sit on
	 * another one than the group's members of other windows, and only a run
	 * that loads them all together merges them. That ends once the target
	 * opens again or is out of the group, which a changed one is at once:
	 * its row is dropped.
	 */
	GArray				*retry;
	bool				retry_all;
};

/*
 * After this many targets in a row that share with nobody, the group is given
 * up for this run: each costs a call for all that are left. The kinds of files
 * the kernel keeps apart are few (NOCOW or not, the filesystem), so only a
 * filesystem that refuses every pair gets here.
 */
#define	MAX_FRUITLESS_TARGETS	8

/* Forget the target and what was measured against it. */
static void group_plan_drop_target(struct group_plan *plan)
{
	fiemap_phys_set_free(&plan->seen);
	free(plan->tgt_map);
	plan->tgt_map = NULL;
	plan->tgt_mapped = plan->seen_built = false;
	plan->target = NULL;
	plan->copy = NULL;
}

static void group_plan_release(struct group_plan *plan)
{
	group_plan_drop_target(plan);
	g_clear_pointer(&plan->refused, g_hash_table_unref);
	g_clear_pointer(&plan->only, g_hash_table_unref);
	if (plan->retry)
		g_array_free(plan->retry, TRUE);
	plan->retry = NULL;
}

/* What an open that failed with `err` makes of a member. */
static enum member_fate open_failed_fate(int err)
{
	return err == ENOENT ? MEMBER_GONE :
	       err == FILEREC_REPLACED ? MEMBER_REPLACED : MEMBER_UNOPENABLE;
}

/*
 * Decide one member's fate, issuing no FIDEDUPERANGE: open it (once open, it
 * stays on plan->open_files whatever the verdict, until its batch closes),
 * check that it has not changed since the scan, and - once a target is
 * elected - whether it already shares the target's storage, measuring what it
 * does not share. Counts nothing; the caller accounts a member it does not
 * queue (account_skip()). Prints the -v "Add extent" line, and filerec_open()
 * prints an open error ("Error N ... while opening") at any verbosity, but not
 * for a file gone or replaced.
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
		p.fate = open_failed_fate(err);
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
	if (plan->env->io->fstat(file->fd, &st) == 0 &&
	    (plan->whole_file ?
	     (uint64_t)st.st_size != plan->len :
	     (uint64_t)st.st_size + dedupe_blocksize(plan->env->io, file->fd) - 1 <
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
		plan->cmp_len = dedupe_shareable_len(plan->env->io,
						     plan->target->e_file->fd,
						     plan->len);
		plan->tgt_map = do_fiemap_range(plan->env->io,
						plan->target->e_file->fd,
						plan->target->e_loff,
						plan->cmp_len);
	}
	/* Nothing to measure against: credit the whole range, as the figure
	 * did before it could measure at all. */
	p.unshared = plan->cmp_len;
	if (!plan->tgt_map)
		return p;

	dest_map = do_fiemap_range(plan->env->io, file->fd, member->e_loff,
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

/* Report `file` to the hashfile as one the next run tries again. */
static void plan_retry(struct group_plan *plan, const struct filerec *file,
		       bool refused)
{
	struct dedupe_sink_retry r = {
		.fileid = file->fileid, .refused = refused,
	};

	if (!plan->retry)
		plan->retry = g_array_new(FALSE, FALSE, sizeof(r));
	g_array_append_val(plan->retry, r);
}

/*
 * `member` is on the current target's storage. One the kernel refused in an
 * earlier run is forgiven, unless an earlier target of this group was refused
 * for it just now.
 */
static void plan_took(struct group_plan *plan, struct extent *member)
{
	const struct dedupe_sink_ops *sink = plan->env->sink;

	plan->took++;
	plan->copy = member;
	if (member->e_file->refused && !plan->only)
		sink->accept_file(sink->arg, member->e_file->fileid);
}

/*
 * Count and report a member plan_member() did not find READY. A changed or
 * already-shared one was opened and stays open with the rest of its batch; a
 * gone, replaced or unopenable one never was.
 *
 * The row of a changed or replaced one goes like a gone one's: it describes no
 * file any more, and the scan replaces it only if it still scans that name (not
 * one now empty, excluded, or outside this run's roots). Kept, it could be the
 * group's target for good, and have the group tried again by every run.
 */
static void account_skip(struct group_plan *plan, const struct member_plan *p,
			 struct extent *member, struct group_progress *gp)
{
	struct dedupe_env *env = plan->env;
	struct filerec *file = member->e_file;

	/* The group's target, which every window elects. */
	if (p->fate != MEMBER_READY && p->fate != MEMBER_SHARED &&
	    member == list_first_entry(&member->e_parent->de_extents,
				       struct extent, e_list))
		plan->retry_all = true;

	if (p->fate == MEMBER_GONE || p->fate == MEMBER_CHANGED ||
	    p->fate == MEMBER_REPLACED)
		env->sink->remove_file(env->sink->arg, file->filename);

	switch (p->fate) {
	case MEMBER_READY:
		break;
	case MEMBER_GONE:
	case MEMBER_UNOPENABLE:
		if (p->fate == MEMBER_UNOPENABLE) {
			/* Still there, and not deduped: a failure the
			 * summary has to name (EACCES, EIO, ...). */
			atomic_fetch_add(&env->tally.dest_errors, 1);
			plan_retry(plan, file, false);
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
		atomic_fetch_add(&env->tally.dest_changed, 1);
		if (verbose) {
			declare_display_path(disp, file->filename);

			vprintf("%s: size changed since the scan (now %llu "
				"bytes, needs at least %llu). Skipped - the "
				"next scan will re-hash it.\n", disp,
				(unsigned long long)p->size,
				(unsigned long long)(member->e_loff + plan->len));
		}
		break;
	case MEMBER_REPLACED:
		atomic_fetch_add(&env->tally.dest_changed, 1);
		if (verbose) {
			declare_display_path(disp, file->filename);

			vprintf("%s: no longer the file that was scanned. "
				"Skipped - the next scan will look at it "
				"again.\n", disp);
		}
		break;
	case MEMBER_SHARED:
		atomic_fetch_add(&env->tally.dest_already_shared, 1);
		plan_took(plan, member);
		group_tick(gp, plan->len); /* skipped, but credit its work */
		if (verbose) {
			declare_display_path(disp, file->filename);

			vprintf("[%p] %s already shares the target's extents; "
				"skipping.\n", g_thread_self(), disp);
		}
		break;
	}
}

/*
 * The member after `prev` (the first one, for NULL) that the current target is
 * for: any, or one of plan->only. The group's order, whichever it is.
 */
static struct extent *next_member(const struct group_plan *plan,
				  struct dupe_extents *dext,
				  struct extent *prev)
{
	struct list_head *pos = prev ? prev->e_list.next :
				dext->de_extents.next;

	for (; pos != &dext->de_extents; pos = pos->next) {
		struct extent *member = list_entry(pos, struct extent, e_list);

		if (!plan->only || g_hash_table_contains(plan->only, member))
			return member;
	}
	return NULL;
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

		*next = next_member(plan, dext, member);
		if (p.fate == MEMBER_READY) {
			if (unshared)
				*unshared = p.unshared;
			return member;
		}
		account_skip(plan, &p, member, gp);
	}
	return NULL;
}

/*
 * Elect the target: the first member that can be used - the group's first,
 * unless it is gone, unopenable or changed since the scan - provided another
 * member follows it to dedupe against it. Without one, close everything opened
 * and return NULL: there is nothing to dedupe. Of the members an earlier target
 * was refused for, one left alone like that has failed.
 */
static struct extent *elect_target(struct group_plan *plan,
				   struct dupe_extents *dext,
				   struct extent **next,
				   struct group_progress *gp)
{
	struct extent *target = next_ready(plan, dext, next, gp, NULL);

	if (target && *next)
		return target;
	if (target && plan->only)
		atomic_fetch_add(&plan->env->tally.dest_errors, 1);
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
						   plan->env->io);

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

	plan->nr_batch = 0;
	while ((member = next_ready(plan, dext, next, gp, &unshared))) {
		int rc = add_extent_to_dedupe(ctxt, member->e_loff,
					      member->e_file, unshared);

		if (rc < 0) {
			/* This can only be ENOMEM. */
			declare_display_path(disp, member->e_file->filename);

			eprintf("%s: Request not queued.\n", disp);
			return ENOMEM;
		}
		plan->batch[plan->nr_batch++] = member;
		if (rc == 0)
			break;	/* full */
	}
	return 0;
}

/*
 * Whether the kernel turned down the pair rather than the destination: it
 * never shares between a NOCOW (no checksums) and a normal file, nor across
 * filesystems. Such a member may still take another target.
 */
static bool refused_by_target(int status, uint64_t done)
{
	return !done && (status == -EINVAL || status == -EXDEV ||
			 status == -EOPNOTSUPP);
}

/* The member queued in this batch that the next result is about. */
static struct extent *next_result_member(const struct group_plan *plan,
					 const struct filerec *file,
					 uint64_t loff)
{
	for (unsigned int i = 0; i < plan->nr_batch; i++)
		if (plan->batch[i]->e_file == file &&
		    plan->batch[i]->e_loff == loff)
			return plan->batch[i];
	abort_lineno();		/* every result was queued by fill_batch() */
}

static void process_dedupe_results(struct group_plan *plan,
				   struct dedupe_ctxt *ctxt,
				   uint64_t *freed_bytes)
{
	int done = 0;
	int target_status;
	uint64_t target_freed, target_done;
	struct dedupe_tally *tally = &plan->env->tally;
	struct filerec *f;

	while (!done) {
		const char *status_str = "[unknown status]";
		uint64_t loff = dedupe_next_result_off(ctxt);

		done = pop_one_dedupe_result(ctxt, &target_status,
					     &target_freed, &target_done, &f);
		/* Space freed, not length compared (#187). */
		if (freed_bytes)
			*freed_bytes += target_freed;

		/*
		 * The summary's "Files deduped": a destination whose every
		 * call succeeded and got bytes through. A request the source
		 * outgrew comes back 0 with nothing done; a partial DIFFERS
		 * is a content mismatch, an error a failure.
		 */
		if (target_status == 0 && target_done) {
			atomic_fetch_add(&tally->dest_deduped, 1);
			plan_took(plan, next_result_member(plan, f, loff));
		}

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
			atomic_fetch_add(&tally->dest_differs, 1);
		} else {
			if (target_status < 0)
				status_str = strerror(-target_status);
			plan_retry(plan, f, !target_done);
			/* Refused: counted once no target is left for it. */
			if (refused_by_target(target_status, target_done)) {
				if (!plan->refused)
					plan->refused = g_hash_table_new(NULL,
									 NULL);
				g_hash_table_add(plan->refused,
						 next_result_member(plan, f,
								    loff));
			} else {
				atomic_fetch_add(&tally->dest_errors, 1);
			}
		}
		if (verbose) {
			declare_display_path(disp, f->filename);

			vprintf("[%p] Dedupe for file \"%s\" had status (%d) "
				"\"%s\".\n", g_thread_self(), disp,
				target_status, status_str);
		}
	}
}

/*
 * Issue a batch: every round of its request (dedupe_extents() drives the round
 * iterator), then its results. A batch whose members were all skipped has
 * nothing queued and asks nothing.
 */
static void run_batch(struct group_plan *plan, struct dedupe_ctxt *ctxt,
		      struct dupe_extents *dext, uint64_t *freed_bytes)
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
	process_dedupe_results(plan, ctxt, freed_bytes);
}

/*
 * The target is gone or another file now, with members from *next on still to
 * dedupe. The next one is a member already deduped onto its storage, which
 * keeps the group on one copy; without one, elect it from the members left.
 * False when that finds none.
 */
static bool replace_target(struct group_plan *plan, struct dupe_extents *dext,
			   struct extent **next, struct group_progress *gp)
{
	struct extent *copy = plan->copy;

	group_plan_drop_target(plan);
	if (copy && plan_member(plan, copy).fate == MEMBER_READY)
		plan->target = copy;
	else
		plan->target = elect_target(plan, dext, next, gp);
	return plan->target != NULL;
}

/*
 * Re-open the target for the batch starting at *next: closing the last batch
 * closed it. One that is no longer the file it was makes room for another
 * (replace_target()). If it cannot be opened, nothing from *next on is deduped,
 * so those members are counted as failed (#317). Either way the next run gets
 * the whole group again. False when no target is open.
 */
static bool reopen_target(struct group_plan *plan, struct dupe_extents *dext,
			  struct extent **next, struct group_progress *gp)
{
	struct extent *rest;
	uint64_t dropped = 0;
	struct member_plan p;
	int err = filerec_open_once(plan->target->e_file, plan->open_files);

	if (!err)
		return true;

	plan->retry_all = true;
	p = (struct member_plan) { .fate = open_failed_fate(err) };
	if (p.fate != MEMBER_UNOPENABLE) {
		account_skip(plan, &p, plan->target, gp);
		return replace_target(plan, dext, next, gp);
	}

	declare_display_path(disp, plan->target->e_file->filename);

	for (rest = *next; rest; rest = next_member(plan, dext, rest))
		dropped++;
	atomic_fetch_add(&plan->env->tally.dest_errors, dropped);
	eprintf("%s: Could not re-open as target: %s; %"PRIu64" remaining "
		"duplicates not deduped.\n", disp, strerror(err), dropped);
	return false;
}

/*
 * The current target is done with its members. Set the plan up to dedupe the
 * ones it was refused for among themselves, by electing a target from them;
 * false when there is nothing left to try. A member still refused then has
 * failed, and so has a target from an earlier refusal that got nobody: the two
 * ways a refused member ends up counted. One that is deduped in the end, or
 * whose copies are deduped onto it, is no failure.
 */
static bool next_round(struct group_plan *plan)
{
	unsigned int left = plan->refused ? g_hash_table_size(plan->refused) : 0;

	if (plan->target && plan->only && !plan->took)
		atomic_fetch_add(&plan->env->tally.dest_errors, 1);

	plan->fruitless = plan->took ? 0 : plan->fruitless + 1;
	if (left < 2 || plan->fruitless >= MAX_FRUITLESS_TARGETS) {
		atomic_fetch_add(&plan->env->tally.dest_errors, left);
		return false;
	}

	g_clear_pointer(&plan->only, g_hash_table_unref);
	plan->only = plan->refused;
	plan->refused = NULL;
	plan->took = 0;
	group_plan_drop_target(plan);
	return true;
}

/* Hand the sink the files the next run has to try again. */
static void report_retries(struct group_plan *plan, struct dupe_extents *dext)
{
	const struct dedupe_sink_ops *sink = plan->env->sink;
	struct extent *member;

	if (plan->retry_all)
		list_for_each_entry(member, &dext->de_extents, e_list)
			plan_retry(plan, member->e_file, false);
	if (plan->retry)
		sink->retry_files(sink->arg, dext->de_hash,
				  (const struct dedupe_sink_retry *)
				  (void *)plan->retry->data,
				  plan->retry->len);
}

/*
 * Dedupe one group: cull the members already on the target's storage
 * (plan_cull_by_poff()), elect the target, then one batch at a time - plan
 * members into a request until it holds one call's worth of destinations
 * (plan_member()), issue its rounds, close every member it opened, re-open the
 * target for the next. Then the same again for the members the kernel refused
 * to share with that target, among themselves (next_round()). Returns 0, ENOMEM
 * (the only error worth bubbling up), or DEDUPE_EXTENTS_CLEANED when the cull
 * freed the group.
 */
int dedupe_extent_list(struct dedupe_env *env, struct dupe_extents *dext,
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
	OPEN_ONCE(open_files, env->io);
	_cleanup_(group_plan_release) struct group_plan plan = {
		.env		= env,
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
			   (int)atomic_load_explicit(&env->leading_spaces,
						     memory_order_relaxed),
			   passno,
			   atomic_load_explicit(&env->total_dedupe_passes,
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
	if (env->report_net_shared)
		add_shared_extents(dext, &shared_prev);

	/* The cull may have changed the group; show the real target and
	 * remaining work on this thread's status line. */
	slot_show_group(slot, dext);

	do {
		next = next_member(&plan, dext, NULL);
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

			run_batch(&plan, ctxt, dext, freed_bytes);

			/* Every member the batch opened, skipped ones and the
			 * target included. */
			filerec_close_open_list(&open_files);
			free_dedupe_ctxt(ctxt);
			ctxt = NULL;

			if (next && !reopen_target(&plan, dext, &next, gp))
				break;
		}
	} while (next_round(&plan));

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

	if (env->report_net_shared)
		add_shared_extents_post(env->io, dext, &shared_post);

	/*
	 * It's entirely possible that some other process is
	 * manipulating files underneath us. Take care not to
	 * report some randomly enormous 64 bit value.
	 */
	if (shared_prev  < shared_post)
		*fiemap_bytes += shared_post - shared_prev;

out:
	/* ENOMEM leaves members open and a request allocated, and members
	 * nothing was asked for. */
	if (ret)
		plan.retry_all = true;
	report_retries(&plan, dext);
	filerec_close_open_list(&open_files);
	free_dedupe_ctxt(ctxt);

	abort_on(!RB_EMPTY_ROOT(&open_files.root));

	return ret;
}
