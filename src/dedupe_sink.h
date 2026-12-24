/*
 * dedupe_sink.h - what the dedupe workers report to the hashfile.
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

#ifndef	__DEDUPE_SINK_H__
#define	__DEDUPE_SINK_H__

#include <stdbool.h>
#include <stdint.h>

#include "csum.h"

/*
 * What a worker reports to the hashfile, as rows: the workers make no SQL call
 * and take no hashfile lock themselves. The phase takes the table in
 * dedupe_phase_begin(), like the dedupe_io_ops; oans passes
 * dedupe_sink_hashfile (dedupe_load.h), the unit suite a recorder.
 */

/* What becomes of the extent hashes of a whole-file group's member. */
enum dedupe_sink_hashes {
	/* They go: the kernel may have moved the file. */
	SINK_HASHES_DROP,
	/* The group's target, which is never moved: they stay. */
	SINK_HASHES_KEEP,
	/* A member that was on the target's storage already, and was not
	 * touched: they stay unless another member but the target kept its. */
	SINK_HASHES_KEEP_ONE,
};

/* One member of a deduped group. */
struct dedupe_sink_row {
	int64_t		fileid;
	uint64_t	loff;	/* extent groups: the extent's logical offset */
	uint64_t	poff;	/* and its physical offset, rescanned after; 0
				 * when it is not one, or not known */
	/* The kernel took the file (struct filerec's `refused`), which it
	 * refused in an earlier run. */
	bool		accepted;
	/* Whole-file groups. To stay, the hashes have to be those of the layout
	 * the dedupe found (fiemap_layout_digest()); else they go too. */
	enum dedupe_sink_hashes	hashes;
	unsigned char	layout[DIGEST_LEN];
};

/* A file for the next run to try again. */
struct dedupe_sink_retry {
	int64_t		fileid;
	bool		refused;	/* by the kernel, as a destination */
};

/* A deduped group's update, members in the group's order. */
struct dedupe_sink_group {
	/*
	 * Whole-file: each row's `hashes` (no offset is read); the first is the
	 * group's target. Extent: `len` bytes from each row's
	 * loff are at its poff now. For a group of the block search that is
	 * only part of the extent the hashfile has.
	 */
	bool				whole_file;
	uint64_t			len;
	unsigned int			n;
	const struct dedupe_sink_row	*rows;
	/*
	 * Called once the sink holds its lock, before it takes the rows: the
	 * worker's progress line turns from "wait lock" to "commit" there.
	 */
	void				(*locked)(void *ctx);
	void				*ctx;
};

struct dedupe_sink_ops {
	/* A member is gone (ENOENT at open), or its name or size is no longer
	 * what the scan stored: forget its file. False when its row is kept
	 * instead (its root is away): the next run is to try it again. */
	bool	(*remove_file)(void *arg, const char *filename);
	/*
	 * One group, after its dedupe: called with the group's rows, every one
	 * of them, even none. Takes its lock, calls g->locked, applies the
	 * rows or keeps them, unlocks. They may wait until flush(): the
	 * hashfile sink keeps the members of whole-file groups in memory, and
	 * writes an extent group's rows in a transaction shared with later
	 * groups (committed every DEDUPE_COMMIT_GROUPS groups, and by its timer
	 * thread when it is DEDUPE_COMMIT_AGE_NS old).
	 */
	void	(*commit_group)(void *arg, const struct dedupe_sink_group *g);
	/*
	 * Files of the group with digest `digest` whose dedupe did not finish
	 * (an error, or the group's target failed), for the next run to load
	 * again though they do not change: called before the group's
	 * commit_group(), only when there are any; a file may repeat. The
	 * hashfile sink keeps them until the phase is over.
	 */
	void	(*retry_files)(void *arg, const unsigned char *digest,
			       const struct dedupe_sink_retry *files,
			       unsigned int n);
	/*
	 * A file deduped whole took over its target's layout, and with it a
	 * hole it did not have, or lost its holes to a target without: its row
	 * says the opposite. Called only for such a file. The hashfile sink
	 * keeps it until the phase is over.
	 */
	void	(*set_has_hole)(void *arg, int64_t fileid, bool has_hole);
	/*
	 * Commit whatever commit_group() and remove_file() left waiting. The
	 * phase calls it as it reaps each batch, before the batch's generations
	 * may move the watermark: a batch's rows are committed before the
	 * dedupe_seq that says they are done.
	 */
	void	(*flush)(void *arg);
	void	*arg;
};

#endif	/* __DEDUPE_SINK_H__ */
