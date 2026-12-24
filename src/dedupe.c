/*
 * dedupe.c
 *
 * Copyright (C) 2013 SUSE.  All rights reserved.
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
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/vfs.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <errno.h>

#include "kernel.h"
#include "list.h"
#include "filerec.h"
#include "dedupe.h"
#include "dedupe_io.h"
#include "debug.h"
#include "util.h"
#include "term.h"

struct dedupe_req {
	struct filerec		*req_file;
	struct list_head	req_list; /* see comment in dedupe.h */

	uint64_t		req_loff; /* as queued */
	uint64_t		req_pos; /* how far it got, passed holes included */
	uint64_t		req_shared; /* the end of the last part shared */
	int			req_status;
	int			req_idx; /* index into same->info */
	void			*req_tag; /* the caller's, handed back */
};

static struct dedupe_req *new_dedupe_req(struct filerec *file, uint64_t loff,
					 void *tag)
{
	struct dedupe_req *req = calloc(1, sizeof(*req));

	if (req) {
		INIT_LIST_HEAD(&req->req_list);
		req->req_file = file;
		req->req_loff = loff;
		req->req_tag = tag;
	}
	return req;
}

static void free_dedupe_req(struct dedupe_req *req)
{
	if (req) {
		if (!list_empty(&req->req_list)) {
			struct filerec *file = req->req_file;
			const char *name = file ? file->filename : "(null)";
			declare_display_path(disp, name);

			eprintf("%s: freeing request with nonempty list\n",
				disp);
			list_del(&req->req_list);
		}
		free(req);
	}
}

/*
 * The request behind destination `idx` of the call just answered. Every one of
 * them is in progress; a request waiting for another call, or done, still has
 * the index of an earlier one.
 */
static struct dedupe_req *same_idx_to_request(struct dedupe_ctxt *ctxt, int idx)
{
	struct dedupe_req *req;

	list_for_each_entry(req, &ctxt->in_progress, req_list) {
		if (req->req_idx == idx)
			return req;
	}

	return NULL;
}

#define _PRE	"(dedupe) "
static void print_btrfs_same_info(struct dedupe_ctxt *ctxt)
{
	int i;
	struct filerec *file = ctxt->ioctl_file;
	struct file_dedupe_range *same = ctxt->same;
	struct file_dedupe_range_info *info;
	struct dedupe_req *req;
	/* Only called under --debug, so escaping here costs a normal run nothing. */
	const char *src_name = file ? file->filename : "(null)";
	declare_display_path(src_disp, src_name);

	dprintf(_PRE"btrfs same info: ioctl_file: \"%s\"\n", src_disp);
	dprintf(_PRE"logical_offset: %llu, length: %llu, dest_count: %u\n",
		(unsigned long long)same->src_offset,
		(unsigned long long)same->src_length, same->dest_count);

	for (i = 0; i < same->dest_count; i++) {
		info = &same->info[i];
		req = same_idx_to_request(ctxt, i);
		file = req->req_file;

		const char *name = file ? file->filename : "(null)";
		declare_display_path(disp, name);

		dprintf(_PRE"info[%d]: name: \"%s\", fd: %lld, logical_offset: "
			"%llu, bytes_deduped: %llu, status: %d\n",
			i, disp, (long long)info->dest_fd,
			(unsigned long long)info->dest_offset,
			(unsigned long long)info->bytes_deduped, info->status);
	}
}

static void clear_lists(struct dedupe_ctxt *ctxt)
{
	int i;
	struct list_head *lists[3] = { &ctxt->queued,
				      &ctxt->in_progress,
				      &ctxt->completed, };
	struct dedupe_req *req, *tmp;

	for (i = 0; i < 3; i++) {
		list_for_each_entry_safe(req, tmp, lists[i], req_list) {
			list_del_init(&req->req_list);
			free_dedupe_req(req);
		}
	}
}

void free_dedupe_ctxt(struct dedupe_ctxt *ctxt)
{
	if (ctxt) {
		clear_lists(ctxt);
		free(ctxt->same);
		free(ctxt->prefetch_buf);
		free(ctxt);
	}
}

static unsigned int get_fs_blocksize(const struct dedupe_io_ops *io, int fd)
{
	int ret;
	struct statfs fs;

	ret = io->fstatfs(fd, &fs);
	if (ret) {
		eprintf("Error %d (\"%s\") while getting fs "
			"blocksize, defaulting to 4096 bytes for this "
			"dedupe.\n", errno, strerror(errno));
		return 4096;
	}
	return fs.f_bsize;
}

/*
 * The filesystem's block size, queried once.
 *
 * Every dedupe worker reaches this, so the cache is atomic. Relaxed is enough:
 * racing threads all store the same value (one filesystem, one fstatfs answer),
 * and the only ordering that matters is that a reader sees either 0 or that
 * value. A plain int here is a genuine data race, not a benign one - TSan flags
 * it, and the compiler is entitled to reload it.
 */
static unsigned int cached_blocksize(const struct dedupe_io_ops *io, int fd)
{
	static _Atomic unsigned int cached;
	unsigned int bs;

	/* The cache is the real filesystem's; see dedupe_blocksize(). */
	if (io != &dedupe_io_sys)
		return get_fs_blocksize(io, fd);

	bs = atomic_load_explicit(&cached, memory_order_relaxed);
	if (!bs) {
		bs = get_fs_blocksize(io, fd);
		atomic_store_explicit(&cached, bs, memory_order_relaxed);
	}
	return bs;
}

unsigned int dedupe_blocksize(const struct dedupe_io_ops *io, int fd)
{
	return cached_blocksize(io, fd);
}

uint64_t dedupe_shareable_len(const struct dedupe_io_ops *io, int fd,
			      uint64_t len)
{
	unsigned int bs = cached_blocksize(io, fd);

	/* Under a block there is nothing to round down to - the kernel takes
	 * such a range whole or not at all. */
	return len < bs ? len : len & ~((uint64_t)bs - 1);
}

struct dedupe_ctxt *new_dedupe_ctxt(unsigned int max_extents, uint64_t loff,
				    uint64_t elen, struct filerec *ioctl_file,
				    const struct dedupe_io_ops *io)
{
	struct dedupe_ctxt *ctxt = calloc(1, sizeof(*ctxt));
	struct file_dedupe_range *same;
	unsigned int same_size;
	unsigned int max_dest_files;

	if (ctxt == NULL)
		return NULL;

	if (max_extents > MAX_DEDUPES_PER_IOCTL)
		max_extents = MAX_DEDUPES_PER_IOCTL;

	max_dest_files = max_extents - 1;

	same_size = sizeof(*same) +
		max_dest_files * sizeof(struct file_dedupe_range_info);
	same = calloc(1, same_size);
	if (same == NULL) {
		free(same);
		free(ctxt);
		return NULL;
	}

	ctxt->same = same;
	ctxt->same_size = same_size;

	ctxt->max_queable = max_dest_files;
	ctxt->orig_len = elen;
	ctxt->ioctl_file = ioctl_file;
	ctxt->io = io;
	ctxt->orig_file_off = loff;
	INIT_LIST_HEAD(&ctxt->queued);
	INIT_LIST_HEAD(&ctxt->in_progress);
	INIT_LIST_HEAD(&ctxt->completed);

	return ctxt;
}

int add_extent_to_dedupe(struct dedupe_ctxt *ctxt, uint64_t loff,
			 uint64_t from, struct filerec *file, void *tag)
{
	struct dedupe_req *req = new_dedupe_req(file, loff, tag);

	abort_on(ctxt->num_queued >= ctxt->max_queable);

	if (req == NULL)
		return -1;

	req->req_pos = from;
	list_add_tail(&req->req_list, &ctxt->queued);
	ctxt->num_queued++;

	return ctxt->max_queable - ctxt->num_queued;
}

static void add_dedupe_request(struct dedupe_ctxt *ctxt,
			       struct file_dedupe_range *same,
			       struct dedupe_req *req)
{
	int same_idx = same->dest_count;
	struct file_dedupe_range_info *info;
	struct filerec *file = req->req_file;

	abort_on(same->dest_count >= ctxt->max_queable);

	req->req_idx = same_idx;
	info = &same->info[same_idx];
	info->dest_fd = file->fd;
	info->dest_offset = req->req_loff + req->req_pos;
	info->bytes_deduped = 0;
	same->dest_count++;

	if (debug) {
		declare_display_path(disp, file->filename);

		dprintf("add ioctl request %s, off: %llu, dest: %d\n",
			disp,
			(unsigned long long)info->dest_offset, same->dest_count);
	}
}

/*
 * Cap on the length a single ioctl round requests. Modern kernels dedupe the
 * whole requested length in one call, which would make a large group a single
 * opaque multi-second syscall; short rounds keep the requeue loop (and with it
 * the live status and cancellation points) turning over. The per-round setup
 * cost is trivial next to the kernel's byte-compare of the data itself.
 */
#define DEDUPE_ROUND_LEN	(32ULL * 1024 * 1024)

/*
 * A hole shorter than this is asked about with the data around it: comparing it
 * (0.2 ms for so many zeros) costs less than reading what follows on its own,
 * which the page cache does not read ahead. A pair of 64 MiB files with a hole
 * after each block took 11.5 s instead of 0.4 s.
 */
#define SHORT_HOLE	(256ULL * 1024)

/*
 * The first position at or after `pos` where a file of the request has data,
 * or the request's end; *end, if asked for, is where that stretch of data ends,
 * short holes included, or a place past what one round takes.
 */
static uint64_t next_data(const struct dedupe_ctxt *ctxt, uint64_t pos,
			  uint64_t *end)
{
	struct range r = { pos, ctxt->orig_len }, next;

	if (ctxt->data) {
		if (!range_set_next(ctxt->data, pos, &r))
			r.start = r.end = ctxt->orig_len;
		while (end && r.end - pos < DEDUPE_ROUND_LEN &&
		       range_set_next(ctxt->data, r.end, &next) &&
		       next.start - r.end < SHORT_HOLE)
			r.end = next.end;
	}
	if (end)
		*end = r.end < ctxt->orig_len ? r.end : ctxt->orig_len;
	if (r.start < pos)
		return pos;
	return r.start < ctxt->orig_len ? r.start : ctxt->orig_len;
}

static void populate_dedupe_request(struct dedupe_ctxt *ctxt,
				    struct file_dedupe_range *same)
{
	struct dedupe_req *req, *tmp;
	uint64_t base = UINT64_MAX, end;

	memset(same, 0, ctxt->same_size);

	/*
	 * The call has one source offset, so it asks only the destinations that
	 * got the least far, and at most up to where the next one stands: from
	 * there on they go together again. Usually all stand at one offset.
	 * Nor past the data there: a hole in every file is not asked about.
	 */
	list_for_each_entry(req, &ctxt->queued, req_list)
		base = req->req_pos < base ? req->req_pos : base;
	next_data(ctxt, base, &end);
	list_for_each_entry(req, &ctxt->queued, req_list)
		if (req->req_pos > base && req->req_pos < end)
			end = req->req_pos;

	same->src_offset = ctxt->orig_file_off + base;
	same->src_length = end - base;
	if (same->src_length > DEDUPE_ROUND_LEN)
		same->src_length = DEDUPE_ROUND_LEN;
	/* Only once this request came back EINVAL, rather than shortened for
	 * us; the rounding rule itself is dedupe_shareable_len's. */
	if (ctxt->aligned)
		same->src_length = dedupe_shareable_len(ctxt->io,
							ctxt->ioctl_file->fd,
							same->src_length);

	list_for_each_entry_safe(req, tmp, &ctxt->queued, req_list) {
		if (req->req_pos != base)
			continue;
		add_dedupe_request(ctxt, same, req);

		list_move_tail(&req->req_list, &ctxt->in_progress);
		ctxt->num_queued--;
	}
}

/*
 * `req` needs no more, or goes on where its request next has data: queue it for
 * that, or complete it. Returns the hole it passed.
 */
static uint64_t queue_or_complete(struct dedupe_ctxt *ctxt,
				  struct dedupe_req *req, bool done)
{
	uint64_t from = req->req_pos;

	/* It can start past the end of a source that shrank. */
	if (!done && from < ctxt->orig_len)
		req->req_pos = next_data(ctxt, from, NULL);
	/* In whole blocks, less than one left only gets EINVAL. */
	if (ctxt->aligned && ctxt->orig_len - req->req_pos <
	    cached_blocksize(ctxt->io, ctxt->ioctl_file->fd))
		done = true;

	if (done || req->req_pos >= ctxt->orig_len) {
		list_move_tail(&req->req_list, &ctxt->completed);
	} else {
		list_move_tail(&req->req_list, &ctxt->queued);
		ctxt->num_queued++;
	}
	return req->req_pos - from;
}

static bool ends_at_eof(const struct dedupe_ctxt *ctxt, int fd, uint64_t end)
{
	struct stat st;

	return ctxt->io->fstat(fd, &st) == 0 && (uint64_t)st.st_size == end;
}

/*
 * How much of what the kernel says it deduped for `req` it did share. It takes
 * the last, partial block of a range only if both files end there, and leaves
 * it out without a word when one does not: the target shrank, or grew, since
 * the scan. `src_eof` is where the round ends if the source does too, else 0.
 */
static uint64_t bytes_shared(const struct dedupe_ctxt *ctxt,
			     const struct dedupe_req *req, uint64_t bytes,
			     uint64_t src_eof)
{
	uint64_t tail = bytes % cached_blocksize(ctxt->io, ctxt->ioctl_file->fd);
	uint64_t end = req->req_pos + bytes;

	if (!tail || (end == src_eof &&
		      ends_at_eof(ctxt, req->req_file->fd, req->req_loff + end)))
		return bytes;
	return bytes - tail;
}

/*
 * Applies one round of ioctl results: each destination moves on by what it got
 * itself, and is queued again if it needs more. One shared less than another is
 * asked next from its own offset (populate_dedupe_request()); moving them all
 * by the largest answer compared it with the wrong part of the source. Returns
 * how far they moved, summed.
 */
static uint64_t process_dedupes(struct dedupe_ctxt *ctxt,
				struct file_dedupe_range *same)
{
	struct file_dedupe_range_info *info;
	struct dedupe_req *req, *tmp;
	uint64_t moved = 0, src_eof = 0;
	uint64_t end = same->src_offset + same->src_length;

	/* Asked once for all of them, and only if it matters. */
	if (same->src_length % cached_blocksize(ctxt->io, ctxt->ioctl_file->fd) &&
	    ends_at_eof(ctxt, ctxt->ioctl_file->fd, end))
		src_eof = end - ctxt->orig_file_off;

	list_for_each_entry_safe(req, tmp, &ctxt->in_progress, req_list) {
		uint64_t shared;

		info = &same->info[req->req_idx];
		shared = bytes_shared(ctxt, req, info->bytes_deduped, src_eof);
		if (shared)
			req->req_shared = req->req_pos + shared;
		req->req_pos += info->bytes_deduped;
		/* Only the last one matters: the rest are 0. */
		req->req_status = info->status;

		/*
		 * No bytes and no error: the same call would get the same
		 * answer (upstream #396/#407: 100% CPU forever). Productive
		 * dedupe always moves on (a large extent in fs-block chunks),
		 * so this never cuts real work short.
		 */
		moved += info->bytes_deduped +
			 queue_or_complete(ctxt, req, info->status ||
						      !info->bytes_deduped);
	}
	return moved;
}

/*
 * The kernel rejects the *entire* FIDEDUPERANGE ioctl with EINVAL when the
 * source range extends past the end of the source (ioctl) file, see the
 * "off + len > i_size_read(src)" check in vfs_dedupe_file_range().
 *
 * This happens more often than one might expect: extent lengths are recorded
 * from fiemap's fe_length, which is rounded up to the filesystem block size,
 * so a file's final extent typically reports a length that overshoots the real
 * end of file. It can also happen if a file shrank since it was scanned. Either
 * way, clamp our request to the file's current size so we dedupe what actually
 * exists instead of failing the whole batch (a too-short *destination* file is
 * fine, the kernel reports that per-file via info->status).
 */
static void clamp_len_to_ioctl_file(struct dedupe_ctxt *ctxt)
{
	struct stat st;
	uint64_t src_size, off = ctxt->orig_file_off;

	if (ctxt->io->fstat(ctxt->ioctl_file->fd, &st))
		return; /* Let the ioctl surface whatever the real error is */

	src_size = st.st_size;

	if (off + ctxt->orig_len <= src_size)
		return;

	if (off >= src_size) {
		/*
		 * The source range no longer exists at all. Move every queued
		 * request to the completed list so the caller cleans up without
		 * issuing a doomed ioctl. These reqs keep their initial state
		 * (req_status 0, req_shared 0), so pop_one_dedupe_result() reports
		 * each as a quiet 0-byte no-op rather than an error - which is
		 * what we want, since nothing was (or could be) deduped here.
		 */
		if (debug) {
			declare_display_path(disp, ctxt->ioctl_file->filename);

			dprintf("Skipping dedupe: source offset %llu is past "
				"the end of file \"%s\" (size %llu)\n",
				(unsigned long long)off, disp,
				(unsigned long long)src_size);
		}
		list_splice_init(&ctxt->queued, &ctxt->completed);
		ctxt->num_queued = 0;
		return;
	}

	/*
	 * A file's last extent overshoots its size on most dedupes, so escape
	 * only when the message prints: dprintf()'s own check is too late.
	 */
	if (debug) {
		declare_display_path(disp, ctxt->ioctl_file->filename);

		dprintf("Clamping dedupe length for \"%s\" from %llu to %llu "
			"to fit source file size %llu\n", disp,
			(unsigned long long)ctxt->orig_len,
			(unsigned long long)(src_size - off),
			(unsigned long long)src_size);
	}

	ctxt->orig_len = src_size - off;
}

/* Move every request to where its data starts: a hole in all of their files is
 * neither read nor compared. */
static void skip_leading_hole(struct dedupe_ctxt *ctxt)
{
	struct list_head start = LIST_HEAD_INIT(start);
	struct dedupe_req *req, *tmp;
	uint64_t moved = 0;

	list_splice_init(&ctxt->queued, &start);
	ctxt->num_queued = 0;
	list_for_each_entry_safe(req, tmp, &start, req_list)
		moved += queue_or_complete(ctxt, req, false);
	if (moved && ctxt->progress_fn)
		ctxt->progress_fn(ctxt->progress_arg, moved);
}

/*
 * Read this round's ranges into the page cache right before the FIDEDUPERANGE
 * ioctl. The kernel byte-compares the source against every destination in-kernel
 * before sharing; on btrfs that read path is very slow when the pages are cold
 * (it doesn't read ahead), so on a tree larger than the page cache - where the
 * data we hashed has already been evicted by the time dedupe runs - dedupe
 * crawls (~10x). A plain sequential read primes those pages fast, so the ioctl
 * compares from RAM.
 *
 * It must be a real read: posix_fadvise(WILLNEED) is asynchronous and the ioctl
 * outruns it (measured ~10x slower, i.e. no better than not prefetching). We
 * prefetch only the current round (src_length <= DEDUPE_ROUND_LEN per range), so
 * a duplicated file far larger than RAM is warmed a chunk at a time - the working
 * set is (1 + dest_count) * <=32 MiB, independent of file size. When the data is
 * already resident (the common case, since the scan just hashed it) these reads
 * are cheap page-cache hits.
 *
 * The buffer is the request's, on the heap. Thread-local, it came out of every
 * thread's stack, which `ulimit -s` sizes: at 1 MiB no thread could start.
 */
#define PREFETCH_BUF_LEN	((size_t)1 << 20)

static void prefetch_range(const struct dedupe_ctxt *ctxt, int fd,
			   uint64_t off, uint64_t len)
{
	while (len) {
		size_t chunk = len < PREFETCH_BUF_LEN ? len : PREFETCH_BUF_LEN;
		ssize_t r = ctxt->io->pread(fd, ctxt->prefetch_buf, chunk, off);

		if (r <= 0)
			return;	/* unreadable range: let the ioctl take the cold path */
		off += r;
		len -= r;
	}
}

static void prefetch_dedupe_round(struct dedupe_ctxt *ctxt,
				  struct file_dedupe_range *same)
{
	/* No round is longer than the request. Without a buffer the ioctl
	 * reads the ranges itself. */
	if (!ctxt->prefetch_buf)
		ctxt->prefetch_buf = malloc(ctxt->orig_len < PREFETCH_BUF_LEN ?
					    ctxt->orig_len : PREFETCH_BUF_LEN);
	if (!ctxt->prefetch_buf)
		return;

	prefetch_range(ctxt, ctxt->ioctl_file->fd, same->src_offset,
		       same->src_length);
	for (unsigned int i = 0; i < same->dest_count; i++)
		prefetch_range(ctxt, same->info[i].dest_fd,
			       same->info[i].dest_offset, same->src_length);
}

/*
 * The ioctl itself failed, so no destination of this round got a status. Hand
 * every request still in flight back as failed with `err`, keeping what earlier
 * rounds shared (#280): they used to be left unreported, and their space
 * uncredited. errno survives for the caller's message.
 */
static void fail_in_flight(struct dedupe_ctxt *ctxt, int err)
{
	struct dedupe_req *req, *tmp;

	list_for_each_entry_safe(req, tmp, &ctxt->in_progress, req_list) {
		req->req_status = -err;
		list_move_tail(&req->req_list, &ctxt->completed);
	}
	list_for_each_entry_safe(req, tmp, &ctxt->queued, req_list) {
		req->req_status = -err;
		list_move_tail(&req->req_list, &ctxt->completed);
	}
	errno = err;
}

/*
 * The round iterator: the FIDEDUPERANGE calls one request takes, one at a time
 * in ctxt->same - which destinations, the source offset, the length.
 * dedupe_extents() below is the loop that issues each and hands the answer
 * back to dedupe_round_done(); these two decide what the next call asks.
 *
 * The next call is
 *  - the last one again in whole blocks, when dedupe_round_done() asked for it;
 *  - else the destinations that got the least far (all of them, unless the
 *    kernel shared less for one), at the source offset they stand at, for at
 *    most DEDUPE_ROUND_LEN and no further than the data there: none stands in a
 *    hole of all the files (queue_or_complete()). The last round asks for what
 *    is left, unaligned tail included: the kernel shares it when both ranges
 *    end at EOF.
 *
 * A request's destinations all fit one call (at most max_queable,
 * MAX_DEDUPES_PER_IOCTL - 1; the caller splits a larger group into requests),
 * so rounds split by length only. False once nothing is left to ask.
 */
static bool dedupe_round_next(struct dedupe_ctxt *ctxt)
{
	if (ctxt->retry)
		return true;
	if (list_empty(&ctxt->queued))
		return false;
	populate_dedupe_request(ctxt, ctxt->same);
	return true;
}

/*
 * Take the answer to the call dedupe_round_next() set up, which succeeded.
 *
 * An EINVAL on the first destination of a request not yet aligned asks for the
 * same call again in whole blocks (#280: older kernels refuse an unaligned
 * length rather than shorten it) - unless it already is whole blocks, when the
 * EINVAL is about something else and the same call would get it again. That
 * retry keeps the answer out of the results: it replaces it.
 *
 * Otherwise the answer is applied: each destination moves on by what it got
 * through, finished ones complete, the rest are queued for the next round, and
 * the progress callback hears the round's bytes.
 */
static void dedupe_round_done(struct dedupe_ctxt *ctxt)
{
	struct file_dedupe_range *same = ctxt->same;
	uint64_t moved;

	if (same->info[0].status == -EINVAL && !ctxt->aligned) {
		uint64_t asked = same->src_length;

		ctxt->aligned = true;
		same->src_length = dedupe_shareable_len(ctxt->io,
							ctxt->ioctl_file->fd,
							asked);
		if (same->src_length != asked) {
			ctxt->retry = true;
			return;
		}
	}
	ctxt->retry = false;

	moved = process_dedupes(ctxt, same);

	if (ctxt->progress_fn)
		ctxt->progress_fn(ctxt->progress_arg, moved);
}

int dedupe_extents(struct dedupe_ctxt *ctxt)
{
	clamp_len_to_ioctl_file(ctxt);
	skip_leading_hole(ctxt);

	while (dedupe_round_next(ctxt)) {
		int ret;

		/* A retry asks for what the first try already read. */
		if (!ctxt->retry)
			prefetch_dedupe_round(ctxt, ctxt->same);

		ret = ctxt->io->ioctl(ctxt->ioctl_file->fd, FIDEDUPERANGE,
				      ctxt->same);
		if (ret) {
			fail_in_flight(ctxt, errno);
			return ret;
		}

		if (debug)
			print_btrfs_same_info(ctxt);

		dedupe_round_done(ctxt);
	}

	return 0;
}

/*
 * Returns 1 when we have no more items.
 */
int pop_one_dedupe_result(struct dedupe_ctxt *ctxt, int *status,
			  uint64_t *shared, void **tag)
{
	struct dedupe_req *req;

	/*
	 * We should not be called if dedupe_extents wasn't called or if
	 * we already passed back all the results..
	 */
	abort_on(list_empty(&ctxt->completed));

	req = list_entry(ctxt->completed.next, struct dedupe_req, req_list);
	list_del_init(&req->req_list);

	*status = req->req_status;
	*shared = req->req_shared;
	*tag = req->req_tag;

	free_dedupe_req(req);

	return !!list_empty(&ctxt->completed);
}

/* One FIDEDUPERANGE with one destination: its return value, and in *status the
 * destination's. */
static int dedupe_one_dest(const struct dedupe_io_ops *io, int src_fd,
			   uint64_t src_off, uint64_t len, int dest_fd,
			   uint64_t dest_off, int *status)
{
	char buf[sizeof(struct file_dedupe_range) +
		 sizeof(struct file_dedupe_range_info)] = {0,};
	struct file_dedupe_range *same = (struct file_dedupe_range *)buf;
	int rc;

	same->src_offset = src_off;
	same->src_length = len;
	same->dest_count = 1;
	same->info[0].dest_fd = dest_fd;
	same->info[0].dest_offset = dest_off;
	rc = io->ioctl(src_fd, FIDEDUPERANGE, same);
	*status = same->info[0].status;
	return rc;
}

int dedupe_ask_block(const struct dedupe_io_ops *io, int src_fd,
		     uint64_t src_off, uint64_t len, int dest_fd,
		     uint64_t dest_off)
{
	unsigned int bs = cached_blocksize(io, src_fd);
	struct stat st;
	int status;

	if (len > bs)
		len = bs;
	/* An extent's length is rounded up to a block, and past the source's
	 * EOF the kernel fails the whole call; see clamp_len_to_ioctl_file(). */
	if (io->fstat(src_fd, &st) == 0) {
		if (src_off >= (uint64_t)st.st_size)
			return 0;
		if (len > (uint64_t)st.st_size - src_off)
			len = (uint64_t)st.st_size - src_off;
	}
	if (dedupe_one_dest(io, src_fd, src_off, len, dest_fd, dest_off,
			    &status))
		return -errno;
	return status;
}

/*
 * Probing a filesystem for FIDEDUPERANGE (#224)
 *
 * oans used to decide what it could deduplicate by matching the statfs magic
 * against btrfs and XFS. That allowlist needs editing and releasing every time
 * another filesystem gains the ioctl, so filesystems it does not name are now
 * asked directly rather than assumed hopeless.
 *
 * The question is a real, block-sized request rather than a zero-length one,
 * and the answer is read from BOTH the ioctl return and the per-destination
 * status. Measured, on a container's overlayfs over ext4:
 *
 *	zero-length	rc=0			(overlayfs answers for itself)
 *	4K request	rc=0, status=-EINVAL	(the lower fs refuses)
 *
 * against plain ext4, where every shape returns rc=-1/EOPNOTSUPP. A stacking
 * filesystem implements remap_file_range as a pass-through, so a zero-length
 * request never reaches the storage underneath and it answers yes for a
 * filesystem that cannot dedupe a single byte. Reading only errno therefore
 * accepts every containerised run on an overlay root, which then hashes the
 * whole tree and fails at dedupe time -- exactly the behaviour refusing
 * unsupported filesystems upfront exists to prevent.
 *
 * The cost of a real request is that on a filesystem that *does* support
 * dedupe, the two ranges may turn out identical and get shared. That is a
 * genuine dedupe of one block within one file, byte-verified by the kernel
 * like any other: it cannot change the file's contents, size or mtime, and it
 * only ever happens when the answer is yes -- that is, when oans is about to
 * deduplicate this tree anyway. test_fs_probe.py pins the file being left
 * alone.
 */

/* Never probe with more than this, however large the file: one block answers
 * the question, and a longer range only means more bytes the kernel might end
 * up sharing. Raised to the block size where that is bigger. */
#define DEDUPE_PROBE_LEN_MAX	(64 * 1024)

enum dedupe_support dedupe_classify_probe(int rc, int err, int64_t status)
{
	if (rc == 0) {
		/*
		 * The ioctl was dispatched; the verdict for this destination is
		 * in status. Zero is FILE_DEDUPE_RANGE_SAME and 1 is
		 * FILE_DEDUPE_RANGE_DIFFERS -- both mean the filesystem did the
		 * work and compared the bytes, which is all we are asking.
		 */
		if (status >= 0)
			return DEDUPE_SUPPORT_YES;
		if (status == -EOPNOTSUPP || status == -ENOTTY)
			return DEDUPE_SUPPORT_NO;
		return DEDUPE_SUPPORT_UNKNOWN;
	}

	/*
	 * An answer about the filesystem: it has no remap_file_range at all
	 * (EOPNOTSUPP), or the kernel does not know the ioctl (ENOTTY).
	 */
	if (err == EOPNOTSUPP || err == ENOTTY)
		return DEDUPE_SUPPORT_NO;

	/*
	 * Anything else is about this file or this caller, not the filesystem.
	 * EINVAL in particular is documented both for "the filesystem does not
	 * support deduplicating the ranges of the given files" and for a dozen
	 * ordinary per-file conditions, so it cannot be read either way;
	 * EACCES/EROFS/EPERM are permission, EISDIR the wrong kind of file.
	 *
	 * Refusing to guess is what keeps this safe in both directions: a wrong
	 * "no" would silently skip someone's whole tree, and a wrong "yes"
	 * brings back the per-file dedupe errors the upfront rejection exists
	 * to avoid. The caller tries the next file instead.
	 */
	return DEDUPE_SUPPORT_UNKNOWN;
}

uint64_t dedupe_probe_len(int fd, uint64_t size)
{
	unsigned int bs = cached_blocksize(&dedupe_io_sys, fd);
	uint64_t cap = bs > DEDUPE_PROBE_LEN_MAX ? bs : DEDUPE_PROBE_LEN_MAX;
	uint64_t len = size / 2;

	/*
	 * Two disjoint ranges of one file: [0, len) against [len, 2 * len).
	 * One file is all the caller has - the probe runs on whatever the walk
	 * produced first.
	 *
	 * Whole blocks only, and at least one: dest_offset has to be block
	 * aligned, or a filesystem that does implement the ioctl answers
	 * EINVAL, which reads as UNKNOWN and quietly defeats the probe.
	 * dedupe_shareable_len() owns that rounding rule and queries the real
	 * block size, so this does not have to guess it. A file too small to
	 * hold both ranges cannot answer.
	 */
	if (len > cap)
		len = cap;
	len = dedupe_shareable_len(&dedupe_io_sys, fd, len);
	return len < bs ? 0 : len;
}

enum dedupe_support dedupe_probe_fd(int fd, uint64_t size)
{
	uint64_t len = dedupe_probe_len(fd, size);
	int rc, status;

	if (!len)
		return DEDUPE_SUPPORT_UNKNOWN;

	/* errno matters only when the ioctl fails, and then it sets it. */
	rc = dedupe_one_dest(&dedupe_io_sys, fd, 0, len, fd, len, &status);

	return dedupe_classify_probe(rc, errno, status);
}
