/*
 * dedupe_plan.h - dedupe one group: cull, elect the target, plan each member,
 * issue the batches. Runs on a dedupe worker (dedupe_queue.c) and owns no
 * thread and no global: what it reads of its phase comes in a struct
 * dedupe_env.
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

#ifndef	__DEDUPE_PLAN_H__
#define	__DEDUPE_PLAN_H__

#include <stdbool.h>
#include <stdint.h>

#include <glib.h>

#include "csum.h"
#include "range_set.h"

struct dupe_extents;
struct extent;
struct results_tree;
struct pscan_thread;
struct dedupe_io_ops;
struct dedupe_sink_ops;

/*
 * Per-destination failures, tallied across the whole phase. A single bad group
 * can have a hundred failing destinations; printing one line each floods the
 * console, so the default view is one aggregate line in the final summary and
 * the per-file detail moved behind -v. dest_changed is our own pre-flight size
 * check (this file moved since the scan); dest_differs is the kernel's
 * byte-compare verdict on a pair we believed identical - a property of the
 * pair, not of the file we happen to name. Different causes, counted apart so
 * the summary can name the right one.
 */
struct dedupe_tally {
	/* Destinations the kernel shared some bytes of, with no error. */
	_Atomic uint64_t	dest_deduped;
	_Atomic uint64_t	dest_changed;
	_Atomic uint64_t	dest_differs;
	_Atomic uint64_t	dest_errors;
	/* Destinations skipped because they already shared all storage with
	 * the target (deduping them would have been a no-op). See
	 * fiemap_maps_share(). */
	_Atomic uint64_t	dest_already_shared;
};

/*
 * What a group's dedupe reads of its phase, and what it counts there. One per
 * phase, set by dedupe_phase_begin() before any worker exists.
 */
struct dedupe_env {
	/*
	 * Every system call the workers make on the files they dedupe
	 * (dedupe_io.h): dedupe_io_sys, or a unit test's in-memory filesystem.
	 */
	const struct dedupe_io_ops	*io;
	/*
	 * Where the workers report what the hashfile has to learn: a member
	 * gone, a group's rows after its dedupe (dedupe_sink.h).
	 */
	const struct dedupe_sink_ops	*sink;
	/*
	 * Whether to measure the fiemap "net change in shared extents". It
	 * feeds only the machine-readable line (stdout not a tty; see
	 * dedupe_report_print()), so on an interactive run the per-group
	 * post-dedupe FIEMAP is pure waste. Set once when the phase starts;
	 * the report carries it, so the printer prints that line exactly when
	 * the figure was measured.
	 */
	bool				report_net_shared;
	/*
	 * The producer adds each batch's groups while workers print
	 * "(n/total)" under -v, so both are read across threads: atomic,
	 * relaxed - they order nothing, and a worker seeing the previous
	 * batch's total only prints a smaller one.
	 */
	_Atomic unsigned long long	total_dedupe_passes;
	_Atomic unsigned int		leading_spaces;
	volatile unsigned long long	curr_dedupe_pass;
	struct dedupe_tally		tally;
	/*
	 * The storage this run freed: the addresses (struct storage_piece)
	 * destinations were moved off, but for those a file of the same group
	 * is still on. "Reclaimed" is its size, so nothing counts twice,
	 * whichever groups, windows and threads come across it: in partial
	 * mode groups overlap, and each credited the bytes they had in common.
	 * dedupe_phase_end() frees it. The lock is held for no I/O.
	 */
	GMutex				freed_lock;
	struct range_set		freed;
	/* Counts the changes of `freed`, for one who reads extent maps without
	 * the lock (account_freed()). */
	uint64_t			freed_changes;
};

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
	uint64_t		work;	/* W0: what the group may credit */
	uint64_t		ticked;	/* bytes credited globally for this group */
};

/* Show this group on the thread's status line: target path (the group's first
 * member) plus the bytes the kernel still has to byte-verify as work total. */
void slot_show_group(struct pscan_thread *slot, struct dupe_extents *dext);
/* The group's first member's path: the provisional target a row shows. */
const char *dext_first_path(struct dupe_extents *dext);

/*
 * The members of a whole-file group that the dedupe left where they were, and
 * whose extent hashes may therefore stay (enum dedupe_sink_hashes), each with
 * the digest of its extent map: the target, if it is the group's first member,
 * the one every window elects, and the first member found on its storage.
 */
struct dedupe_kept {
	const struct extent	*member;	/* NULL: none */
	unsigned char		layout[DIGEST_LEN];
};
struct dedupe_keep {
	struct dedupe_kept	target;
	struct dedupe_kept	second;
};

#define	DEDUPE_EXTENTS_CLEANED	(-1)
/* `keep` is NULL for an extent group, else zeroed. */
int dedupe_extent_list(struct dedupe_env *env, struct dupe_extents *dext,
		       struct group_progress *gp,
		       struct results_tree *res,
		       uint64_t *fiemap_bytes, unsigned long long passno,
		       struct dedupe_keep *keep);

#endif	/* __DEDUPE_PLAN_H__ */
