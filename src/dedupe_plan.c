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

/*
 * Whether the cull drops `member` before any I/O: by the physical offsets the
 * hashfile has, it already sits on `target`'s storage, so deduping it would be
 * a no-op. A cheap pre-filter that saves the exact fiemap_maps_share() call
 * plan_member() would otherwise make for it.
 *
 * It must never cull what fiemap_maps_share() would not also skip. A poff is
 * the address of the whole range: the scan's rows are one record each,
 * fiemap_range_poff() answers for no other range, and a row that a dedupe
 * covered in part has none (dbfile_update_extent_poff()). So two equal ones are
 * what that check calls shared. (Not in a row that 1.16.1 or older wrote after
 * such a dedupe, or one that failed half way; nothing repairs those.)
 * It holds against the target only: culling pairwise, one survivor per distinct
 * poff, made dedupe non-convergent; see .claude/rules/dedupe-convergence.md for
 * why (#186).
 *
 * 0 means it is not known where the range is, or that it is in several places:
 * whole-file groups load that way (the scan stores no address for a whole file)
 * and lean entirely on the exact check.
 */
static bool plan_cull_by_poff(const struct extent *target,
			      const struct extent *member)
{
	return member != target && extent_poff(target) != 0 &&
	       extent_poff(member) == extent_poff(target);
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

		if (!plan_cull_by_poff(target, extent))
			continue;

		if (debug) {
			declare_display_path(disp, extent->e_file->filename);

			dprintf("Remove extent (\"%s\", %"PRIu64", %"PRIu64")\n",
				disp, extent_poff(extent), extent_len(extent));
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
 * Nothing in this file ranks the members. The whole-file loader does
 * (dbfile_groups.c), by FILES_TARGET_ORDER (dbfile_int.h), and hands that member
 * over first. Its columns are fixed at scan time, so every run, and every part
 * of a group that is loaded in several, elects the same target and the copies
 * converge on one physical extent instead of one cluster per part (#197).
 *
 * Why fragmentation is part of that order: deduping every copy against a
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

/* Credit `bytes` of the group's work (struct group_progress, dedupe_plan.h), up
 * to all of it: dext_work() cuts a huge group's short. */
static void group_tick(void *arg, uint64_t bytes)
{
	struct group_progress *gp = arg;

	bytes = MIN(bytes, gp->work - gp->ticked);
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
	/* A READY destination's extents before its dedupe, for the caller to
	 * free; NULL when they are not known. */
	struct fiemap		*map;
	/* CHANGED: its size now. */
	uint64_t		size;
};

/* A queued destination, the tag of its request. */
struct batch_dest {
	struct extent		*member;
	/* Its storage before its dedupe, in plan->storage. */
	unsigned int		piece;
	unsigned int		nr_pieces;
	/* Where its request starts: 0 or plan->tgt_inline. */
	uint64_t		from;
	/* Bytes it shares now, a last partial block as a whole one. */
	uint64_t		shared;
};

/* One group's plan: what plan_member() is given and keeps across members. */
struct group_plan {
	/* The phase's io, sink and tally. */
	struct dedupe_env		*env;
	/* Every member opened, until its batch closes them all. */
	struct open_once		*open_files;
	uint64_t			len;		/* the group's de_len */
	/* NULL until elect_target() picks one; from then on plan_member()
	 * also asks whether a member already shares the target's storage. */
	struct extent			*target;
	/*
	 * The target's extent map, fetched for the first destination asked,
	 * once the target is open; tgt_mapped says the attempt was made, so a
	 * target we cannot fiemap is not retried for every remaining member.
	 * store_len is how much storage `len` bytes take, in whole blocks of
	 * `bs`.
	 *
	 * The first tgt_inline bytes of the target are inline (0: none are).
	 * The kernel cannot share those: a dedupe gives the destination a new
	 * block with the same data, each time. So they are no difference to a
	 * member that shares the rest, and freeing them is not counted. Any
	 * other member is asked for them, once, unless it has them inline too:
	 * its first block can be all that is left of a long extent, which it
	 * keeps on disk, and no map tells.
	 */
	struct fiemap			*tgt_map;
	bool				tgt_mapped;
	uint64_t			tgt_inline;
	unsigned int			bs;
	uint64_t			store_len;

	/*
	 * The current batch: its destinations, their storage before it (struct
	 * storage_piece), and where any of them or the target has data (struct
	 * dedupe_ctxt).
	 */
	struct batch_dest		dest[MAX_DEDUPES_PER_IOCTL - 1];
	unsigned int			nr_dests;
	GArray				*storage;
	struct range_set		data;

	/*
	 * A target the kernel shares with only some members (a NOCOW file and
	 * its normal copies) leaves the rest to another target: `refused`
	 * collects the members this target was refused for, `only` is the set
	 * the current target was elected from (NULL: the whole group).
	 * next_round() turns one into the other. `took` says that the current
	 * target got a member, by a dedupe or because it shared it already, and
	 * `copy` is the last one; `fruitless` counts the targets in a row that
	 * got none.
	 */
	GHashTable			*refused;
	GHashTable			*only;
	bool				took;
	struct extent			*copy;
	unsigned int			fruitless;

	/*
	 * The files the next run has to try again (struct dedupe_sink_retry,
	 * repeats allowed): every member an error kept from being deduped,
	 * refused ones included. retry_all adds the whole group: its target
	 * failed, or is not the file it was, so its members may now sit on
	 * another one than the group's members of other batches, and only a run
	 * that loads them all together merges them. That ends once the target
	 * opens again or is out of the group, which a changed one is at once:
	 * its row is dropped.
	 */
	GArray				*retry;
	bool				retry_all;

	/* Whose extent hashes may stay; NULL for an extent group. */
	struct dedupe_keep		*keep;
};

/*
 * After this many targets in a row that share with nobody, the group is given
 * up for this run: each costs a call for all that are left. The kinds of files
 * the kernel keeps apart are few (NOCOW or not, the filesystem), so only a
 * filesystem that refuses every pair gets here.
 */
#define	MAX_FRUITLESS_TARGETS	8

/*
 * A batch is full with this many pieces of storage, 24 bytes each: the maps of
 * 119 copies of a fragmented disk image would take gigabytes.
 */
#ifndef BATCH_MAX_PIECES	/* the unit suite's is smaller */
#define	BATCH_MAX_PIECES	(1U << 20)
#endif

/*
 * Whether the target is the one the loader elected for the group. Another one
 * (that one failed, or was refused for some members) is on trial for this run
 * only: the next target moves it.
 */
static bool target_is_elected(const struct group_plan *plan)
{
	return !plan->only &&
	       plan->target == list_first_entry(&plan->target->e_parent->de_extents,
						struct extent, e_list);
}

/* `member` of a whole-file group stays where `map` says. */
static void keep_member(struct dedupe_kept *kept, const struct extent *member,
			const struct fiemap *map)
{
	if (!kept->member && fiemap_layout_digest(map, kept->layout))
		kept->member = member;
}

/* Forget the target and its map. */
static void group_plan_drop_target(struct group_plan *plan)
{
	if (plan->keep && plan->target && target_is_elected(plan))
		keep_member(&plan->keep->target, plan->target, plan->tgt_map);
	free(plan->tgt_map);
	plan->tgt_map = NULL;
	plan->tgt_mapped = false;
	plan->target = NULL;
	plan->copy = NULL;
}

static void group_plan_release(struct group_plan *plan)
{
	group_plan_drop_target(plan);
	g_clear_pointer(&plan->refused, g_hash_table_unref);
	g_clear_pointer(&plan->only, g_hash_table_unref);
	g_clear_pointer(&plan->storage, g_array_unref);
	range_set_free(&plan->data);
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

/* `len` bytes from the start of a range, in whole blocks. */
static uint64_t in_blocks(const struct group_plan *plan, uint64_t len)
{
	return len % plan->bs ? len - len % plan->bs + plan->bs : len;
}

/*
 * Whether the file was rewritten since it was scanned, as far as its size, put
 * in *now, tells. A range past the current EOF makes the kernel fail the whole
 * destination with EINVAL, and the last, partial block of one is shared only
 * if both files end there.
 *
 * So a range that reaches the scanned end needs the scanned size, to the byte.
 * An extent's length comes from fiemap in whole blocks, so it usually passes
 * that end (and is clamped before the ioctl). A size that is off by less than a
 * block used to pass: a group of such last blocks shared nothing, and was tried
 * again by every run.
 */
static bool size_changed(const struct group_plan *plan,
			 const struct extent *member, uint64_t *now)
{
	const struct filerec *file = member->e_file;
	uint64_t end = member->e_loff + plan->len;
	struct stat st;

	if (plan->env->io->fstat(file->fd, &st))
		return false;
	*now = st.st_size;
	return end < file->size ? *now < end : *now != file->size;
}

/*
 * Whether `member`, mapped by `map`, is on the target's storage already, but
 * for a first block that one of the two has inline: that is in the way of
 * nothing (plan->tgt_inline), and moving a member's own frees no data. A run
 * without the last one's hashfile may elect the other one of a pair.
 *
 * Compares only what a dedupe would actually share, or the trailing partial
 * block of an unaligned file - which the kernel never shares - makes the check
 * unsatisfiable and every such file is resubmitted on every run.
 */
static bool shares_storage(const struct group_plan *plan,
			   const struct extent *member,
			   const struct fiemap *map)
{
	uint64_t skip = MAX(plan->tgt_inline,
			    fiemap_inline_head(map, member->e_loff, plan->len,
					       plan->bs));
	uint64_t len = dedupe_shareable_len(plan->env->io,
					    plan->target->e_file->fd,
					    plan->len - skip);

	return !len || fiemap_maps_share(plan->tgt_map,
					 plan->target->e_loff + skip, map,
					 member->e_loff + skip, len);
}

/*
 * Decide one member's fate, issuing no FIDEDUPERANGE: open it (once open, it
 * stays on plan->open_files whatever the verdict, until its batch closes),
 * check that it has not changed since the scan, and - once a target is
 * elected - whether it already shares the target's storage, handing over the
 * map of one that does not. Counts nothing; the caller accounts a member
 * it does not queue (account_skip()). Prints the -v "Add extent" line, and
 * filerec_open() prints an open error ("Error N ... while opening") at any
 * verbosity, but not for a file gone or replaced.
 */
static struct member_plan plan_member(struct group_plan *plan,
				      struct extent *member)
{
	struct member_plan p = { .fate = MEMBER_READY };
	struct filerec *file = member->e_file;
	int err;

	err = filerec_open_once(file, plan->open_files);
	if (err) {
		p.fate = open_failed_fate(err);
		return p;
	}

	if (size_changed(plan, member, &p.size)) {
		p.fate = MEMBER_CHANGED;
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
	 * One map of this destination answers three questions: is it already
	 * on the target's extents, so deduping it would be a byte-for-byte
	 * no-op the kernel would still read and compare in full (upstream
	 * #331); if not, which storage does it leave, which is all the run may
	 * claim it freed (#187); and where are its holes. The last two are
	 * asked once it is in a batch (batch_take()).
	 */
	if (!plan->tgt_mapped) {
		plan->tgt_mapped = true;
		plan->bs = dedupe_blocksize(plan->env->io,
					    plan->target->e_file->fd);
		plan->store_len = in_blocks(plan, plan->len);
		plan->tgt_map = do_fiemap_range(plan->env->io,
						plan->target->e_file->fd,
						plan->target->e_loff,
						plan->len);
		plan->tgt_inline = fiemap_inline_head(plan->tgt_map,
						      plan->target->e_loff,
						      plan->len, plan->bs);
	}

	p.map = do_fiemap_range(plan->env->io, file->fd, member->e_loff,
				plan->len);
	if (shares_storage(plan, member, p.map)) {
		p.fate = MEMBER_SHARED;
		if (plan->keep && file->may_keep && target_is_elected(plan))
			keep_member(&plan->keep->second, member, p.map);
		free(p.map);
		p.map = NULL;
	}
	return p;
}

/* Report `file` to the hashfile as one the next run tries again. */
static void retry_add(struct group_plan *plan, const struct filerec *file,
		      bool refused)
{
	struct dedupe_sink_retry r = {
		.fileid = file->fileid, .refused = refused,
	};

	if (!plan->retry)
		plan->retry = g_array_new(FALSE, FALSE, sizeof(r));
	g_array_append_val(plan->retry, r);
}

/* The same for a member that failed. Those of a later round are on the list
 * since the first target was refused for them. */
static void plan_retry(struct group_plan *plan, const struct filerec *file,
		       bool refused)
{
	if (!plan->only)
		retry_add(plan, file, refused);
}

/*
 * A member that is on the target's storage from end to end has a hole exactly
 * if the target has one, whatever the scan found: the kernel gives back written
 * zeroes for a hole, and fills a hole with references to written ones. Say so
 * if its row does not, or the next election of a target goes by the layout it
 * no longer has (#475).
 */
static void report_holes(const struct group_plan *plan,
			 const struct extent *member)
{
	const struct dedupe_sink_ops *sink = plan->env->sink;
	const struct filerec *file = member->e_file;
	bool has_hole;

	if (!plan->tgt_map || plan->target->e_loff || member->e_loff ||
	    plan->len != file->size)
		return;
	has_hole = fiemap_has_hole(plan->tgt_map, plan->len);
	if (has_hole != file->has_hole)
		sink->set_has_hole(sink->arg, file->fileid, has_hole);
}

/*
 * `member` is on the current target's storage. One the kernel refused in an
 * earlier run is forgiven, unless an earlier target of this group was refused
 * for it just now.
 */
static void plan_took(struct group_plan *plan, struct extent *member)
{
	plan->took = true;
	plan->copy = member;
	if (member->e_file->refused && !plan->only)
		member->e_accepted = true;
	report_holes(plan, member);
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

	if (p->fate == MEMBER_SHARED) {
		atomic_fetch_add(&env->tally.dest_already_shared, 1);
		plan_took(plan, member);
		group_tick(gp, plan->len); /* skipped, but credit its work */
		if (verbose) {
			declare_display_path(disp, file->filename);

			vprintf("[%p] %s already shares the target's extents; "
				"skipping.\n", g_thread_self(), disp);
		}
		return;
	}

	/* The group's target, the same in every batch with a part of it. */
	if (member == list_first_entry(&member->e_parent->de_extents,
				       struct extent, e_list))
		plan->retry_all = true;

	if (p->fate == MEMBER_UNOPENABLE) {
		/* Still there, and not deduped: a failure the summary has to
		 * name (EACCES, EIO, ...). */
		atomic_fetch_add(&env->tally.dest_errors, 1);
		plan_retry(plan, file, false);
	} else {
		if (p->fate != MEMBER_GONE)
			atomic_fetch_add(&env->tally.dest_changed, 1);
		if (!env->sink->remove_file(env->sink->arg, file->filename))
			plan_retry(plan, file, false);
	}

	/*
	 * Verbose-only: worker threads run while the in-place dedupe status bar
	 * is redrawing, and an eprintf here lands in the middle of that line.
	 * This matches the other per-file dedupe notices (vprintf), and the bar
	 * is disabled under -v anyway, so it prints cleanly.
	 */
	if (verbose) {
		declare_display_path(disp, file->filename);

		if (p->fate == MEMBER_CHANGED)
			vprintf("%s: size changed since the scan (from %llu "
				"to %llu bytes). Skipped - the next scan will "
				"re-hash it.\n", disp,
				(unsigned long long)file->size,
				(unsigned long long)p->size);
		else if (p->fate == MEMBER_REPLACED)
			vprintf("%s: no longer the file that was scanned. "
				"Skipped - the next scan will look at it "
				"again.\n", disp);
		else
			vprintf("%s: Skipping dedupe.\n", disp);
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
 * *next moves past every member planned. `ready`, if given, gets the READY
 * member's plan, and with it the map to free.
 */
static struct extent *next_ready(struct group_plan *plan,
				 struct dupe_extents *dext,
				 struct extent **next,
				 struct group_progress *gp,
				 struct member_plan *ready)
{
	while (*next) {
		struct extent *member = *next;
		struct member_plan p = plan_member(plan, member);

		*next = next_member(plan, dext, member);
		if (p.fate == MEMBER_READY) {
			if (ready)
				*ready = p;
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
		ctxt->data = &plan->data;
		ctxt->progress_fn = group_tick;
		ctxt->progress_arg = gp;
	}
	return ctxt;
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

/* Count and report a member whose dedupe ended with `status`, after `done`
 * bytes; status 0 is no failure. */
static void account_failure(struct group_plan *plan, struct extent *member,
			    int status, uint64_t done)
{
	struct dedupe_tally *tally = &plan->env->tally;
	const char *status_str = "[unknown status]";
	struct filerec *file = member->e_file;

	/*
	 * Only report errors.
	 *
	 * Kernels older than 4.2 can't handle the target and
	 * dedupe files being the same and -EINVAL in that
	 * case. Don't bubble it up so as to avoid user
	 * confusion.
	 */
	if (status == 0 ||
	    (status == -EINVAL && file == plan->target->e_file))
		return;

	if (status == FILE_DEDUPE_RANGE_DIFFERS) {
		status_str = done ?
			"content stopped matching the target "
			"(kernel byte-compare); deduplicated up to there" :
			"content does not match the target "
			"(kernel byte-compare); left untouched";
		atomic_fetch_add(&tally->dest_differs, 1);
	} else {
		if (status < 0)
			status_str = strerror(-status);
		plan_retry(plan, file, !done);
		/* Refused: counted once no target is left for it. */
		if (refused_by_target(status, done)) {
			if (!plan->refused)
				plan->refused = g_hash_table_new(NULL, NULL);
			g_hash_table_add(plan->refused, member);
		} else {
			atomic_fetch_add(&tally->dest_errors, 1);
		}
	}
	if (verbose) {
		declare_display_path(disp, file->filename);

		vprintf("[%p] Dedupe for file \"%s\" had status (%d) "
			"\"%s\".\n", g_thread_self(), disp,
			status, status_str);
	}
}

/* Add a destination's storage and data to the batch, and the target's data to
 * its first one's. */
static void batch_take(struct group_plan *plan, struct extent *member,
		       const struct fiemap *map)
{
	struct batch_dest *dest = &plan->dest[plan->nr_dests];

	*dest = (struct batch_dest) {
		.member = member,
		.piece = plan->storage->len,
		.from = fiemap_inline_head(map, member->e_loff, plan->len,
					   plan->bs) ? plan->tgt_inline : 0,
	};
	fiemap_storage(map, member->e_loff, plan->store_len, plan->storage);
	dest->nr_pieces = plan->storage->len - dest->piece;

	if (!plan->nr_dests)
		fiemap_data(plan->tgt_map, plan->target->e_loff, plan->len,
			    plan->bs, &plan->data);
	fiemap_data(map, member->e_loff, plan->len, plan->bs, &plan->data);
	plan->nr_dests++;
}

/*
 * Queue READY members from *next on until `ctxt` holds as many destinations as
 * one call takes (MAX_DEDUPES_PER_IOCTL - 1: add_extent_to_dedupe() says when)
 * or the group runs out; *next is then where the next batch starts, or NULL.
 * One the kernel refused in an earlier run is asked for a block first: refused
 * again, it is not queued, and so not read (up to 32 MiB, on every run), and
 * nothing of it is kept. ENOMEM when a destination could not be queued.
 */
static int fill_batch(struct group_plan *plan, struct dedupe_ctxt *ctxt,
		      struct dupe_extents *dext, struct extent **next,
		      struct group_progress *gp)
{
	struct extent *member;
	struct member_plan p;

	plan->nr_dests = 0;
	g_array_set_size(plan->storage, 0);
	range_set_free(&plan->data);

	while ((member = next_ready(plan, dext, next, gp, &p))) {
		int rc = 0;

		if (member->e_file->refused)
			rc = dedupe_ask_block(plan->env->io,
					      plan->target->e_file->fd,
					      plan->target->e_loff +
					      plan->tgt_inline,
					      plan->len - plan->tgt_inline,
					      member->e_file->fd,
					      member->e_loff +
					      plan->tgt_inline);
		if (!rc)
			batch_take(plan, member, p.map);
		free(p.map);
		if (rc) {
			account_failure(plan, member, rc, 0);
			continue;
		}

		rc = add_extent_to_dedupe(ctxt, member->e_loff,
					  plan->dest[plan->nr_dests - 1].from,
					  member->e_file,
					  &plan->dest[plan->nr_dests - 1]);
		if (rc < 0) {
			/* This can only be ENOMEM. */
			declare_display_path(disp, member->e_file->filename);

			eprintf("%s: Request not queued.\n", disp);
			return ENOMEM;
		}
		if (rc == 0 || plan->storage->len >= BATCH_MAX_PIECES)
			break;	/* full */
	}
	return 0;
}

/* Cut a piece to what is in [from, to) of its range; false if nothing is. */
static bool piece_within(struct storage_piece *p, uint64_t from, uint64_t to)
{
	uint64_t gone = from > p->off ? from - p->off : 0;

	if (gone >= p->len || p->off + gone >= to)
		return false;
	p->off += gone;
	p->addr += gone;
	p->len = MIN(p->len - gone, to - p->off);
	return true;
}

/* Add to `held` the storage of `n` pieces from `first` on, but for what is in
 * the first `from` bytes of their range. */
static void list_held(const struct group_plan *plan, unsigned int first,
		      unsigned int n, uint64_t from, GArray *held)
{
	for (unsigned int k = first; k < first + n; k++) {
		struct storage_piece p = g_array_index(plan->storage,
						       struct storage_piece, k);
		struct range r;

		if (!piece_within(&p, from, UINT64_MAX))
			continue;
		r = storage_held(&p);
		g_array_append_val(held, r);
	}
}

/* The same for the part `fm` maps of a file of the group, at `loff`. */
static void list_mapped(struct group_plan *plan, const struct fiemap *fm,
			uint64_t loff, GArray *held)
{
	unsigned int first = plan->storage->len;

	fiemap_storage(fm, loff, plan->store_len, plan->storage);
	list_held(plan, first, plan->storage->len - first, 0, held);
	g_array_set_size(plan->storage, first);
}

/* What the batch's files are on, by the maps made before it: all the target
 * was, and what each destination was not moved off. */
static void held_as_planned(struct group_plan *plan, GArray *held)
{
	list_mapped(plan, plan->tgt_map, plan->target->e_loff, held);
	for (unsigned int i = 0; i < plan->nr_dests; i++) {
		const struct batch_dest *d = &plan->dest[i];

		list_held(plan, d->piece, d->nr_pieces, d->shared, held);
	}
}

/* What they are on now. */
static void held_now(struct group_plan *plan, GArray *held)
{
	g_array_set_size(held, 0);
	for (unsigned int i = 0; i <= plan->nr_dests; i++) {
		const struct extent *e = i ? plan->dest[i - 1].member :
					     plan->target;
		struct fiemap *fm = do_fiemap_range(plan->env->io,
						    e->e_file->fd, e->e_loff,
						    plan->len);

		list_mapped(plan, fm, e->e_loff, held);
		free(fm);
	}
}

/* Whether the run counts any of it as freed. */
static bool any_freed(const struct dedupe_env *env, const GArray *held)
{
	for (unsigned int i = 0; i < held->len; i++) {
		const struct range *h = &g_array_index(held, struct range, i);
		struct range r;

		if (range_set_next(&env->freed, h->start, &r) &&
		    r.start < h->end)
			return true;
	}
	return false;
}

/* How often account_freed() maps a batch's files again. */
#define	MAX_HELD_LOOKS	3

/*
 * Bring the run's freed storage up to date with a batch, and "Reclaimed" with
 * that. What each destination was on before is free as far as it was moved to
 * the target's, unless the target is on it too, or a destination that was not
 * moved. That a file outside the batch holds it is not known: it counts.
 *
 * The maps are from before the batch's compare. Where they name storage the run
 * has freed since, either a file not moved is still on it, or another thread's
 * batch moved ours off it (an overlapping group of partial mode), and only a
 * new map tells. It is made without the lock, so it is made again if the freed
 * storage changed meanwhile; a move that is not in there yet is counted by its
 * own batch, after this one. Every other batch that ends changes it, and with a
 * thread busy on small groups one always does, so the third map is final:
 * storage a file left since then stays uncounted.
 */
static void account_freed(struct group_plan *plan)
{
	struct dedupe_env *env = plan->env;
	uint64_t added = 0, removed = 0;
	GArray *held = g_array_new(FALSE, FALSE, sizeof(struct range));

	held_as_planned(plan, held);

	g_mutex_lock(&env->freed_lock);
	if (any_freed(env, held)) {
		uint64_t seen;
		int looks = 0;

		do {
			seen = env->freed_changes;
			g_mutex_unlock(&env->freed_lock);
			held_now(plan, held);
			g_mutex_lock(&env->freed_lock);
		} while (seen != env->freed_changes &&
			 ++looks < MAX_HELD_LOOKS);
	}

	for (unsigned int i = 0; i < plan->nr_dests; i++) {
		const struct batch_dest *d = &plan->dest[i];

		for (unsigned int k = d->piece; k < d->piece + d->nr_pieces; k++) {
			struct storage_piece p =
				g_array_index(plan->storage,
					      struct storage_piece, k);

			/* For the target's inline data it got a new block. */
			if (piece_within(&p, plan->tgt_inline, d->shared))
				added += range_set_add(&env->freed, p.addr,
						       p.addr + p.len);
		}
	}
	for (unsigned int i = 0; i < held->len; i++) {
		const struct range *h = &g_array_index(held, struct range, i);

		removed += range_set_remove(&env->freed, h->start, h->end);
	}
	env->freed_changes++;
	/* Under the lock: the figure never misses what another thread added
	 * and this one took back, which would leave it below zero. */
	pdedupe_add_reclaimed(added, removed);
	g_mutex_unlock(&env->freed_lock);
	g_array_free(held, TRUE);
}

/* Forget the row of a file whose size is no longer the scanned one, as
 * account_skip() does. False when it is. */
static bool drop_if_changed(struct group_plan *plan, struct extent *member)
{
	const struct dedupe_sink_ops *sink = plan->env->sink;
	uint64_t size;

	if (!size_changed(plan, member, &size))
		return false;
	if (!sink->remove_file(sink->arg, member->e_file->filename))
		plan_retry(plan, member->e_file, false);
	return true;
}

static void process_dedupe_results(struct group_plan *plan,
				   struct dedupe_ctxt *ctxt)
{
	bool none_shared = false;
	int done = 0;
	int status;
	uint64_t shared;
	void *tag;

	while (!done) {
		struct batch_dest *dest;

		done = pop_one_dedupe_result(ctxt, &status, &shared, &tag);
		dest = tag;
		dest->shared = in_blocks(plan, shared);

		/*
		 * The summary's "Files deduped": a destination whose every
		 * call succeeded and got bytes through; a partial DIFFERS is a
		 * content mismatch, an error a failure. No error and nothing
		 * shared: it or the target changed its size since it was
		 * planned.
		 */
		if (status == 0 && shared) {
			atomic_fetch_add(&plan->env->tally.dest_deduped, 1);
			plan_took(plan, dest->member);
		} else if (status == 0) {
			atomic_fetch_add(&plan->env->tally.dest_changed, 1);
			drop_if_changed(plan, dest->member);
			none_shared = true;
		}
		account_failure(plan, dest->member, status, shared);
	}
	/* Tried again only without the row that was in the way: a pair that
	 * shares nothing for another reason would come back on every run. */
	if (none_shared && drop_if_changed(plan, plan->target))
		plan->retry_all = true;
	account_freed(plan);
}

/*
 * Issue a batch: every round of its request (dedupe_extents() drives the round
 * iterator), then its results. A batch whose members were all skipped has
 * nothing queued and asks nothing.
 */
static void run_batch(struct group_plan *plan, struct dedupe_ctxt *ctxt,
		      struct dupe_extents *dext)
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
	process_dedupe_results(plan, ctxt);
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
	int err = filerec_open_once(plan->target->e_file, plan->open_files);
	struct member_plan p = { .fate = open_failed_fate(err) };

	if (!err)
		return true;

	plan->retry_all = true;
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

	/* First: it asks what the target was elected from. */
	group_plan_drop_target(plan);
	g_clear_pointer(&plan->only, g_hash_table_unref);
	plan->only = plan->refused;
	plan->refused = NULL;
	plan->took = false;
	return true;
}

/* Hand the sink the files the next run has to try again. */
static void report_retries(struct group_plan *plan, struct dupe_extents *dext)
{
	const struct dedupe_sink_ops *sink = plan->env->sink;
	struct extent *member;

	if (plan->retry_all)
		list_for_each_entry(member, &dext->de_extents, e_list)
			retry_add(plan, member->e_file, false);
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
		       struct group_progress *gp,
		       struct results_tree *res,
		       uint64_t *fiemap_bytes, unsigned long long passno,
		       struct dedupe_keep *keep)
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
		.storage	= g_array_new(FALSE, FALSE,
					      sizeof(struct storage_piece)),
		.keep		= keep,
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
	 * fixed at scan time, so that every part of a group and every run picks
	 * the same one; electing it here from a live fiemap made them disagree
	 * and strand a cluster (#197). See dbfile_groups.c.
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

			run_batch(&plan, ctxt, dext);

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
