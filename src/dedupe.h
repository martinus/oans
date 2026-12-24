/*
 * dedupe.h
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
 */

#ifndef	__DEDUPE_H__
#define	__DEDUPE_H__

#include "list.h"
#include "ioctl.h"
#include "range_set.h"

#define MAX_DEDUPES_PER_IOCTL	120

struct dedupe_io_ops;

struct dedupe_ctxt {

	/* The source range. Its length shrinks with the file (see
	 * clamp_len_to_ioctl_file()). */
	uint64_t	orig_len;
	uint64_t	orig_file_off;

	struct filerec	*ioctl_file;
	/* Every system call of this request goes through here (dedupe_io.h). */
	const struct dedupe_io_ops	*io;

	/*
	 * Where, from the start of the ranges, any file of this request has
	 * data (fiemap_data()). The rest is a hole in all of them and, but
	 * for short ones, is not asked about, so the work follows the data and
	 * not the length. The caller's; NULL when nothing is known to be a
	 * hole.
	 */
	const struct range_set		*data;

	/* Next two are used for sanity checking */
	unsigned int		max_queable;
	unsigned int		num_queued;

	unsigned int		same_size;

	/*
	 * This request's destination came back EINVAL once, so its lengths
	 * are rounded down to whole blocks from here on - for older kernels
	 * that reject an unaligned length rather than shorten it. Per request,
	 * not per process (#280): one EINVAL, say from a NODATASUM mismatch,
	 * used to shorten every later request on every thread, and so leave
	 * every later file's last partial block unshared for good.
	 */
	bool			aligned;

	/*
	 * The last call came back EINVAL and is asked again in whole blocks:
	 * the round iterator (dedupe.c) hands out the same call once more.
	 */
	bool			retry;

	/*
	 * request tracking.
	 *	queued: request is awaiting dedupe
	 *	in_progress: currently undergoing dedupe operations
	 *	completed: results of dedupe for this request are available
	 */
	struct list_head	queued;
	struct list_head	in_progress;
	struct list_head	completed;

	/*
	 * Optional live progress callback: when set, dedupe_extents() reports
	 * the bytes deduped after every ioctl round, so a status display can
	 * show movement inside large requests instead of one jump at the end.
	 * A callback (rather than a bare counter) keeps dedupe.c free of the
	 * progress.h layering: group_tick() (dedupe_plan.c) both ticks its
	 * per-thread status line and credits the global byte bar from the same
	 * callback.
	 */
	void			(*progress_fn)(void *arg, uint64_t bytes);
	void			*progress_arg;

	struct file_dedupe_range *same;

	/* What a round's ranges are read into, allocated by the first one. */
	char			*prefetch_buf;
};

struct dedupe_ctxt *new_dedupe_ctxt(unsigned int max_extents, uint64_t loff,
				    uint64_t elen, struct filerec *ioctl_file,
				    const struct dedupe_io_ops *io);
void free_dedupe_ctxt(struct dedupe_ctxt *ctxt);

/*
 * How much of a `len`-byte dedupe request the kernel would actually share:
 * it rounds the length down to a whole filesystem block
 * (generic_remap_check_len()), so a trailing partial block never gets shared.
 * A range under one block is returned unchanged - there is nothing to round
 * down to, and the kernel takes it whole or not at all.
 *
 * The one rule, for both the code that submits requests and the code that
 * reasons about what a request would achieve.
 */
uint64_t dedupe_shareable_len(const struct dedupe_io_ops *io, int fd,
			      uint64_t len);

/*
 * The filesystem's block size: fstatfs() through `io`. Asked of the real
 * filesystem (dedupe_io_sys) once per process; any other table is asked every
 * time, so a test's filesystem never answers for the real one or the reverse.
 */
unsigned int dedupe_blocksize(const struct dedupe_io_ops *io, int fd);

/*
 * Queue one destination, to be deduped from `from` bytes into the range on.
 * pop_one_dedupe_result() hands `tag` back, so the caller knows which
 * destination a result is about.
 *
 * Returns:
 *  < 0: error
 * == 0: no more extents after this one
 *  > 0: ok, can accept more extents
 */
int add_extent_to_dedupe(struct dedupe_ctxt *ctxt, uint64_t loff,
			 uint64_t from, struct filerec *file, void *tag);
int dedupe_extents(struct dedupe_ctxt *ctxt);
/*
 * The next destination's result; 1 when it is the last. `shared` is how far
 * into the range it is on the target's storage now: 0 for not at all, and short
 * of what the kernel compared for a partial last block it does not share. It
 * counts the rounds that succeeded even when a later one failed (#280): the 32
 * MiB rounds are separate ioctls, and what an earlier one shared stays shared.
 */
int pop_one_dedupe_result(struct dedupe_ctxt *ctxt, int *status,
			  uint64_t *shared, void **tag);

/*
 * Dedupe the first block of a `len`-byte range (all of a shorter one) into one
 * destination, reading nothing ahead: the kernel turns a file down (EPERM, a
 * NOCOW file and a normal one) before it reads any of it. The destination's
 * status, or -errno when the call failed; 0 for a source range past EOF, which
 * dedupe_extents() skips.
 */
int dedupe_ask_block(const struct dedupe_io_ops *io, int src_fd,
		     uint64_t src_off, uint64_t len, int dest_fd,
		     uint64_t dest_off);

/* What a FIDEDUPERANGE probe learned about a filesystem (#224). */
enum dedupe_support {
	DEDUPE_SUPPORT_NO,	/* the filesystem does not implement the ioctl */
	DEDUPE_SUPPORT_YES,	/* it does */
	DEDUPE_SUPPORT_UNKNOWN,	/* this file could not answer the question */
};

/*
 * Classify one probe result from the ioctl's return and the per-destination
 * status it fills in. Pure, so the taxonomy can be unit-tested against every
 * errno that matters instead of against whichever filesystem the test host
 * happens to have.
 *
 * Reading `status` is not optional; see dedupe_probe_fd for why, and for the
 * measurements behind it.
 */
enum dedupe_support dedupe_classify_probe(int rc, int err, int64_t status);

/*
 * The length of each of the two ranges the probe compares in the file behind
 * `fd`, `size` bytes long, or 0 when it is too small to hold them. Such a file
 * is not asked at all.
 */
uint64_t dedupe_probe_len(int fd, uint64_t size);

/*
 * Ask the filesystem behind `fd` whether it implements FIDEDUPERANGE. `fd`
 * must be one the ioctl accepts as a destination (open for writing, or a file
 * the caller owns) and refer to a regular file of `size` bytes; a file too
 * small to hold two disjoint ranges cannot answer.
 */
enum dedupe_support dedupe_probe_fd(int fd, uint64_t size);

#endif	/* __DEDUPE_H__ */
