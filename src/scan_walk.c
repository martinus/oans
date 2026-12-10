/*
 * scan_walk.c
 *
 * The parallel directory walk: walker threads, the directory queue they share,
 * and the file queue that hands what they find to the single consumer.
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

#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <glib.h>

#include "scan_walk.h"
#include "debug.h"
#include "interrupt.h"
#include "longpath.h"
#include "scan_stats.h"
#include "term.h"
#include "util.h"

/*
 * Walker threads traverse the tree - opendir/readdir/statx plus the caller's
 * admit() and describe() - which is the listing cost and scales nearly
 * linearly across cores. Every regular file they find is handed to a single
 * consumer that decides what to do with it, so the hashfile writes, the
 * generation counter and the seen-inode set stay single-threaded
 * (file_scan.c).
 */

#define WALK_STOP	((void *)1)	/* queue sentinel */

/*
 * A walker queues the files it finds in chains of up to this many, and the
 * rest of each directory's when it is listed (struct walk_chain). One push per
 * file took the file queue's lock once per file, and woke a waiting consumer
 * once per file: with the hashfile lookups on the walkers the consumer often
 * waits, and the wakes were a sixth of the walkers' time. Measured in
 * .claude/rules/scan-walk.md. A build may pick another
 * (CPPFLAGS=-DWALK_BATCH_MAX=N) to measure.
 */
#ifndef WALK_BATCH_MAX
#define WALK_BATCH_MAX	32
#endif

/* The files a walker has found and not queued yet, in the order found. */
struct walk_chain {
	struct scan_item *head, *tail;
	unsigned int n;
};

static void chain_flush(struct scan_walk *w, struct walk_chain *c)
{
	if (!c->head)
		return;
	g_async_queue_push(w->fileq, c->head);
	*c = (struct walk_chain){0};
}

static void chain_add(struct scan_walk *w, struct walk_chain *c,
		      struct scan_item *it)
{
	if (c->tail)
		c->tail->next = it;
	else
		c->head = it;
	c->tail = it;
	if (++c->n == WALK_BATCH_MAX)
		chain_flush(w, c);
}

static bool walk_aborted(struct scan_walk *w)
{
	return atomic_load_explicit(&w->abort, memory_order_relaxed) ||
	       (w->ops->stopped && w->ops->stopped(w->ctx));
}

void scan_walk_abort(struct scan_walk *w)
{
	atomic_store_explicit(&w->abort, true, memory_order_relaxed);
}

/*
 * Whether the walk takes an entry of this type: a regular file, or a directory
 * under --recurse. Counts only what is genuinely neither (symlinks, sockets,
 * devices - see #126); a directory passed over because --recurse was not given
 * is the user's own choice, not a skip worth reporting.
 */
static bool walk_takes(struct scan_walk *w, bool reg, bool dir)
{
	if (reg || (dir && w->recurse))
		return true;
	if (!dir)
		filescan_count_skip(w->stats, SCAN_SKIP_NOT_REGULAR);
	return false;
}

static void dirq_stop_walkers(struct scan_walk *w)
{
	unsigned int i;

	for (i = 0; i < w->nthreads; i++)
		g_async_queue_push(w->dirq, WALK_STOP);
	g_async_queue_push(w->fileq, WALK_STOP);
}

void scan_walk_push_dir(struct scan_walk *w, char *path)
{
	/*
	 * Callers pass strdup()'s result. GLib refuses a NULL item, and with
	 * the pending count already raised the walk would then never end
	 * (#288).
	 */
	if (!path) {
		eprintf("Out of memory queueing a directory; skipping it\n");
		filescan_count_skip(w->stats, SCAN_SKIP_UNREADABLE);
		return;
	}
	g_atomic_int_inc(&w->dir_pending);
	g_async_queue_push(w->dirq, path);
}

/* Called when a directory is done (or to release the seeding token). */
static void dirq_finished(struct scan_walk *w)
{
	if (g_atomic_int_dec_and_test(&w->dir_pending))
		dirq_stop_walkers(w);
}

/*
 * A queue item for `path`, with room for a note after the path when the walk
 * has a describe(); NULL, reported, when there is no memory for it.
 */
static struct scan_item *item_new(const struct scan_walk *w, const char *path,
				  const struct statx *st, size_t *note_off)
{
	size_t n = strlen(path) + 1;
	size_t note = w->ops && w->ops->describe ? w->ops->note_size : 0;
	struct scan_item *it;

	/* The note goes after the path, aligned for any member. */
	*note_off = (sizeof(*it) + n + _Alignof(max_align_t) - 1) &
		    ~(_Alignof(max_align_t) - 1);
	it = malloc(note ? *note_off + note : sizeof(*it) + n);
	if (!it) {
		declare_display_path(disp, path);

		eprintf("scan: out of memory queuing %s\n", disp);
		return NULL;
	}
	it->st = *st;
	it->note = NULL;
	it->next = NULL;
	memcpy(it->path, path, n);
	return it;
}

void scan_walk_push_file(struct scan_walk *w, const char *path,
			 const struct statx *st)
{
	size_t off;
	struct scan_item *it = item_new(w, path, st, &off);

	if (it)
		g_async_queue_push(w->fileq, it);
}

/*
 * A file a walker found: described with the walker's state, then added to its
 * chain.
 */
static void walker_push_file(struct scan_walk *w, void *wctx,
			     struct walk_chain *c, const char *path,
			     const struct statx *st)
{
	size_t off;
	struct scan_item *it = item_new(w, path, st, &off);

	if (!it)
		return;
	if (w->ops->describe && w->ops->describe(it->path, &it->st,
						 (char *)it + off, w->ctx,
						 wctx))
		it->note = (char *)it + off;
	chain_add(w, c, it);
}

/* Read one directory: queue subdirs, hand regular files to the consumer. */
static void process_dir(struct scan_walk *w, void *wctx, struct walk_chain *c,
			const char *path)
{
	struct dirent *entry;
	struct statx st;
	_cleanup_(closedirectory) DIR *dirp = longpath_opendir(path);
	_cleanup_(freep) char *child = NULL;
	size_t dirlen;

	/* Report before allocating anything: malloc() may leave errno set even
	 * when it succeeds, which would misattribute the opendir failure. */
	if (dirp == NULL) {
		declare_display_path(disp, path);

		eprintf("Error %d: %s while opening directory %s\n",
			errno, strerror(errno), disp);
		filescan_count_errno_skip(w->stats, errno);
		return;
	}

	/*
	 * Full child path. A deep directory prefix can itself exceed PATH_MAX
	 * (#117), so size the buffer to the prefix plus one component (bounded
	 * by NAME_MAX) instead of a fixed PATH_MAX. The absolute string is only
	 * built for exclude matching, queueing and messages; children are
	 * reached with dir-fd-relative syscalls below.
	 *
	 * calloc, not malloc: each entry writes only up to its own terminator,
	 * so with malloc the tail past it stays uninitialised for the life of
	 * the buffer. PCRE2's JIT matches a word at a time and reads those
	 * bytes - harmlessly, they are inside the allocation, but memcheck
	 * rightly flags the branch on them. Zeroing once per directory (not per
	 * entry) makes every byte defined; the cost is nothing next to the
	 * opendir/readdir/statx this loop is about to do.
	 */
	dirlen = strlen(path);
	child = calloc(1, dirlen + 1 + NAME_MAX + 1);
	if (child == NULL) {
		declare_display_path(disp, path);

		eprintf("Out of memory while scanning directory %s\n",
			disp);
		filescan_count_skip(w->stats, SCAN_SKIP_UNREADABLE);
		return;
	}

	/* Seed the (constant) directory prefix once; append names below. */
	memcpy(child, path, dirlen);
	if (dirlen != 1 || path[0] != '/')
		child[dirlen++] = '/';

	while (true) {
		size_t namelen;

		if (w->ops->walker_tick)
			w->ops->walker_tick(w->ctx, wctx);
		errno = 0;
		entry = readdir(dirp);
		if (!entry) {
			if (errno) {
				declare_display_path(disp, path);

				eprintf("Error %d: %s while reading directory %s\n",
					errno, strerror(errno),
					disp);
				filescan_count_errno_skip(w->stats, errno);
			}
			break;
		}

		if (strcmp(entry->d_name, ".") == 0
		    || strcmp(entry->d_name, "..") == 0)
			continue;

		/*
		 * A filesystem that leaves d_type DT_UNKNOWN is answered by
		 * the statx below, which every entry the walk takes gets
		 * anyway; asking a statx of its own here cost such an entry
		 * two.
		 */
		if (entry->d_type != DT_UNKNOWN &&
		    !walk_takes(w, entry->d_type == DT_REG,
				entry->d_type == DT_DIR))
			continue;

		/* A component is bounded by NAME_MAX; guard defensively so the
		 * child buffer can never overflow. */
		namelen = strlen(entry->d_name);
		if (namelen > NAME_MAX) {
			declare_display_path(disp, path);
			declare_display_path(dname, entry->d_name);

			eprintf("Skipping \"%s/%s\": name length %zu exceeds NAME_MAX (%d)\n",
				disp,
				dname, namelen, NAME_MAX);
			filescan_count_skip(w->stats, SCAN_SKIP_PATH_TOO_LONG);
			continue;
		}
		/* memcpy, not strcpy: namelen is already known, so this avoids a
		 * second pass over every name in the walk's hottest loop. */
		memcpy(child + dirlen, entry->d_name, namelen + 1);

		/*
		 * Stat relative to the open directory fd, not by absolute path:
		 * the child's absolute path may exceed PATH_MAX, which the
		 * kernel would reject with ENAMETOOLONG (#117).
		 */
		/*
		 * AT_SYMLINK_NOFOLLOW: d_type, where known, already left
		 * symlinks out, and what goes where is decided from this statx.
		 * An entry replaced between readdir() and here - a file by a
		 * directory, or by a symlink to one - used to be pushed as a
		 * file and abort the run in the consumer (#278).
		 */
		if (statx(dirfd(dirp), entry->d_name, AT_SYMLINK_NOFOLLOW,
			  STATX_BASIC_STATS, &st) ||
		    !(st.stx_mask & STATX_BASIC_STATS)) {
			declare_display_path(disp, child);

			eprintf("Failed to stat %s: %s\n",
				disp, strerror(errno));
			filescan_count_errno_skip(w->stats, errno);
			continue;
		}

		if (entry->d_type == DT_UNKNOWN &&
		    !walk_takes(w, S_ISREG(st.stx_mode), S_ISDIR(st.stx_mode)))
			continue;

		if (!w->ops->admit(child, &st, w->ctx))
			continue;

		if (S_ISREG(st.stx_mode))
			walker_push_file(w, wctx, c, child, &st);
		else if (w->recurse)
			scan_walk_push_dir(w, strdup(child));
	}
}

static gpointer walk_thread(gpointer arg)
{
	struct scan_walk *w = arg;
	void *wctx = w->ops->walker_begin ? w->ops->walker_begin(w->ctx) : NULL;
	struct walk_chain c = {0};

	for (;;) {
		char *path = g_async_queue_try_pop(w->dirq);

		if (!path) {
			if (w->ops->walker_idle)
				w->ops->walker_idle(w->ctx, wctx);
			path = g_async_queue_pop(w->dirq);
		}

		if (path == WALK_STOP)
			break;
		/*
		 * Interrupted, or the walk was stopped (the filesystem turned
		 * out not to support dedupe at all, or the hashfile lost its
		 * batch): drain the queue instead of walking it. Skipping
		 * dirq_finished() would leave dir_pending non-zero, so
		 * WALK_STOP would never be pushed and the consumer would block
		 * on an empty queue forever - the counter still has to unwind.
		 */
		if (!interrupted() && !walk_aborted(w))
			process_dir(w, wctx, &c, path);
		free(path);
		/* Its files before its end: the end-of-walk marker follows them. */
		chain_flush(w, &c);
		dirq_finished(w);
	}

	if (w->ops->walker_end)
		w->ops->walker_end(w->ctx, wctx);
	return NULL;
}

void scan_walk_begin(struct scan_walk *w, const struct scan_walk_ops *ops,
		     void *ctx, struct scan_stats *stats,
		     unsigned int nthreads, bool recurse)
{
	w->ops = ops;
	w->ctx = ctx;
	w->stats = stats;
	w->nthreads = nthreads ? nthreads : 1;
	w->recurse = recurse;
	w->threads = NULL;
	atomic_store_explicit(&w->abort, false, memory_order_relaxed);
	w->dirq = g_async_queue_new();
	w->fileq = g_async_queue_new();
	w->chain = NULL;
	w->dir_pending = 1;	/* seeding token; released by scan_walk_start() */
}

void scan_walk_start(struct scan_walk *w)
{
	unsigned int i;

	w->threads = calloc(w->nthreads, sizeof(*w->threads));
	abort_on(!w->threads);

	for (i = 0; i < w->nthreads; i++)
		w->threads[i] = g_thread_new("walker", walk_thread, w);

	/*
	 * Release the seeding token now the roots are queued. If nothing was
	 * queued this drops the count to zero and stops the walkers at once;
	 * otherwise the last directory to finish does it.
	 */
	dirq_finished(w);
}

/* The first item of a chain just popped, the rest kept for the next calls. */
static struct scan_item *chain_take(struct scan_walk *w, struct scan_item *got)
{
	if (got == WALK_STOP)
		return NULL;
	w->chain = got->next;
	got->next = NULL;
	return got;
}

/* The next item of the chain being handed out, if any is left. */
static bool chain_next(struct scan_walk *w, struct scan_item **it)
{
	if (!w->chain)
		return false;
	*it = chain_take(w, w->chain);
	return true;
}

struct scan_item *scan_walk_next(struct scan_walk *w)
{
	struct scan_item *it;

	if (chain_next(w, &it))
		return it;
	return chain_take(w, g_async_queue_pop(w->fileq));
}

/* What a pop that may come back empty (`got` NULL) hands the consumer. */
static bool walk_took(struct scan_walk *w, struct scan_item *got,
		      struct scan_item **it)
{
	if (!got)
		return false;
	*it = chain_take(w, got);
	return true;
}

bool scan_walk_next_within(struct scan_walk *w, uint64_t usec,
			   struct scan_item **it)
{
	return chain_next(w, it) ||
	       walk_took(w, g_async_queue_timeout_pop(w->fileq, usec), it);
}

bool scan_walk_try_next(struct scan_walk *w, struct scan_item **it)
{
	return chain_next(w, it) ||
	       walk_took(w, g_async_queue_try_pop(w->fileq), it);
}

static void chain_free(struct scan_item *it)
{
	while (it) {
		struct scan_item *next = it->next;

		free(it);
		it = next;
	}
}

void scan_walk_finish(struct scan_walk *w)
{
	void *left;
	unsigned int i;

	/* No threads when scan_walk_start() never ran. */
	for (i = 0; w->threads && i < w->nthreads; i++)
		g_thread_join(w->threads[i]);
	free(w->threads);
	w->threads = NULL;

	/* Whatever a consumer that left early did not take. */
	chain_free(w->chain);
	w->chain = NULL;
	while ((left = g_async_queue_try_pop(w->fileq)))
		if (left != WALK_STOP)
			chain_free(left);
	g_async_queue_unref(w->dirq);
	g_async_queue_unref(w->fileq);
	w->dirq = w->fileq = NULL;
}

/*
 * Open for reading a file the walk listed as regular. Anything may have been
 * put at that name since the walker's statx, and opening a FIFO without
 * O_NONBLOCK waits for a writer that never comes: on the consumer thread that
 * stops the whole walk, on a csum worker it stops the run at its end, and
 * SA_RESTART restarts the open after the first Ctrl-C. So the open neither
 * blocks nor follows a symlink (#278), and what it opened must still be a
 * regular file.
 *
 * O_NOATIME: a scan reads every byte of every file, and must not stamp every
 * file as read, which also costs a metadata write per file on a relatime
 * mount. Only the owner (or CAP_FOWNER) may ask, and that is decided per file,
 * so an EPERM is retried without it rather than remembered.
 *
 * Returns the descriptor, back in blocking mode, or -1 with errno set. A name
 * that is no longer a regular file sets *not_regular instead of errno; the
 * caller counts it as SCAN_SKIP_NOT_REGULAR, as __scan_file() does.
 *
 * open_listed() takes the access mode, for the probe, which asks for O_RDWR.
 */
int open_listed(const char *path, int mode, bool *not_regular)
{
	const int flags = mode | O_NOFOLLOW | O_NONBLOCK;
	int fd = longpath_open(path, flags | O_NOATIME);
	struct stat st;
	int fl;

	*not_regular = false;
	if (fd == -1 && errno == EPERM)
		fd = longpath_open(path, flags);
	if (fd == -1)
		return -1;
	if (fstat(fd, &st) == -1)
		goto fail;
	if (!S_ISREG(st.st_mode)) {
		*not_regular = true;
		close(fd);
		return -1;
	}
	/* Means nothing on a regular file, but no read should see it. */
	fl = fcntl(fd, F_GETFL);
	if (fl == -1 || fcntl(fd, F_SETFL, fl & ~O_NONBLOCK) == -1)
		goto fail;
	return fd;
fail:
	fl = errno;
	close(fd);
	errno = fl;
	return -1;
}

int open_listed_file(const char *path, bool *not_regular)
{
	return open_listed(path, O_RDONLY, not_regular);
}
