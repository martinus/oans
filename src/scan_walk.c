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
#include <sys/sysmacros.h>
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
 * admit() - which is the listing cost and scales nearly linearly across cores.
 * Every regular file they find is handed to a single consumer that does all
 * the per-file work, so the hashfile writes, the generation counter, the
 * seen-inode set and the batched read stay single-threaded (file_scan.c).
 */

#define WALK_STOP	((void *)1)	/* directory queue sentinel */

/*
 * A walker queues the files it finds in blocks of up to this many, and the
 * rest of a directory's once it is listed (struct walk_chain). One push per
 * file took the file queue's lock once per file, against every other walker
 * and the consumer, and woke a waiting consumer once per file. Measured in
 * .claude/rules/scan-walk.md. A build may pick another
 * (CPPFLAGS=-DWALK_CHAIN_MAX=N) to measure.
 */
#ifndef WALK_CHAIN_MAX
#define WALK_CHAIN_MAX	32
#endif

/*
 * Up to WALK_CHAIN_MAX files of one directory, in one allocation: the
 * directory's path (with its trailing '/', not NUL-terminated), then a record
 * per file in the order found: its struct walk_stat, then its name,
 * NUL-terminated. A file's path is the directory and the name. A file seeded
 * on its own has an empty directory and its whole path as its name. Records
 * are read in order only, by memcpy(), so nothing in `data` is aligned.
 *
 * A file queued this way costs ~60 bytes of heap (its record and its share of
 * the block's directory and malloc() overhead, measured on a 5.4M-file tree),
 * where a struct statx, its whole path and a malloc() of its own cost ~377
 * (#413).
 */
struct walk_block {
	struct walk_block *next;	/* the file queue's link */
	uint32_t	n;		/* records */
	uint32_t	dirlen;		/* bytes of the directory */
	char		data[];
};

/*
 * A file's mtime as the hashfile stores it, in nanoseconds. Only ever compared
 * for equality, so it is computed unsigned and may wrap: a time past 2262 or
 * before 1677 does not fit a signed 64-bit count, and clamping would give
 * every such file one mtime and hide its changes.
 */
static uint64_t mtime_ns(const struct statx *st)
{
	return (uint64_t)st->stx_mtime.tv_sec * 1000000000 +
	       st->stx_mtime.tv_nsec;
}

/* What the scan reads of a listed file's statx (struct walk_stat). */
static void walk_stat_of(struct walk_stat *ws, const struct statx *st)
{
	*ws = (struct walk_stat){
		.ino = st->stx_ino,
		.size = st->stx_size,
		.mtime = mtime_ns(st),
		.dev = makedev(st->stx_dev_major, st->stx_dev_minor),
		.nlink = st->stx_nlink,
		.uid = st->stx_uid,
		.mode = st->stx_mode,
	};
}

/*
 * The block a walker fills, in a buffer of its own it reuses for every
 * block: queuing one costs one malloc() of exactly its size.
 */
struct walk_chain {
	struct walk_block *b;		/* `cap` bytes, `used` of them filled */
	size_t		used, cap;
};

/* `need` bytes in `c`'s buffer; false if they could not be had. */
static bool chain_reserve(struct walk_chain *c, size_t need)
{
	size_t cap = c->cap ? c->cap : 4096;
	struct walk_block *b;

	if (need <= c->cap)
		return true;
	while (cap < need)
		cap *= 2;
	b = realloc(c->b, cap);
	if (!b)
		return false;
	c->b = b;
	c->cap = cap;
	return true;
}

/*
 * Append the blocks head..tail to the file queue, and with `end` mark the
 * walk over: under the same take of the lock, so the consumer never sees the
 * end before files queued ahead of it. Wakes the consumer only if it waits,
 * and after unlocking, as scan_workq_push() does: it re-checks the queue
 * under the lock before it waits, so no wake is lost.
 */
static void fileq_append(struct scan_walk *w, struct walk_block *head,
			 struct walk_block *tail, bool end)
{
	struct walk_fileq *q = &w->fileq;
	bool wake;

	g_mutex_lock(&q->lock);
	if (head) {
		/* The consumer may already have taken the end: lost files. */
		abort_on(q->ended);
		if (q->tail)
			q->tail->next = head;
		else
			q->head = head;
		q->tail = tail;
	}
	if (end)
		q->ended = true;
	wake = q->waiting;
	g_mutex_unlock(&q->lock);
	if (wake)
		g_cond_signal(&q->cond);
}

/* Queue the files `c` holds, as a block of their own. */
static void chain_flush(struct scan_walk *w, struct walk_chain *c)
{
	struct walk_block *b;

	if (!c->used)
		return;
	b = malloc(c->used);
	if (b) {
		memcpy(b, c->b, c->used);
		b->next = NULL;
		fileq_append(w, b, b, false);
	} else {
		eprintf("scan: out of memory queuing %u files\n", c->b->n);
	}
	c->used = 0;
}

/*
 * Add a file to the block `c` fills: `path`, whose first `dirlen` bytes are
 * its directory, the same for every file of the block, and the `namelen`
 * bytes after them its name. A full block is queued.
 */
static void chain_add(struct scan_walk *w, struct walk_chain *c,
		      const char *path, size_t dirlen, size_t namelen,
		      const struct statx *st)
{
	size_t head = offsetof(struct walk_block, data) + dirlen;
	size_t rec = sizeof(struct walk_stat) + namelen + 1;
	struct walk_stat ws;

	if (!chain_reserve(c, (c->used ? c->used : head) + rec)) {
		declare_display_path(disp, path);

		eprintf("scan: out of memory queuing %s\n", disp);
		return;
	}
	if (!c->used) {
		c->b->n = 0;
		c->b->dirlen = dirlen;
		memcpy(c->b->data, path, dirlen);
		c->used = head;
	}
	walk_stat_of(&ws, st);
	memcpy((char *)c->b + c->used, &ws, sizeof(ws));
	memcpy((char *)c->b + c->used + sizeof(ws), path + dirlen, namelen + 1);
	c->used += rec;
	if (++c->b->n == WALK_CHAIN_MAX)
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
	fileq_append(w, NULL, NULL, true);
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

void scan_walk_push_file(struct scan_walk *w, const char *path,
			 const struct statx *st)
{
	struct walk_chain c = {0};

	chain_add(w, &c, path, 0, strlen(path), st);
	chain_flush(w, &c);
	free(c.b);
}

/*
 * Read one directory: queue subdirs, add regular files to the walker's chain
 * `c` for the consumer.
 *
 * It was a directory when it was listed, and may be a symlink by now:
 * longpath_opendir() refuses that, or files outside the tree would be scanned
 * under names inside it. A root never is one: scan_roots_add() resolves it.
 */
static void process_dir(struct scan_walk *w, struct walk_chain *c,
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
			chain_add(w, c, child, dirlen, namelen, &st);
		else if (w->recurse)
			scan_walk_push_dir(w, strdup(child));
	}
}

static gpointer walk_thread(gpointer arg)
{
	struct scan_walk *w = arg;
	struct walk_chain c = {0};

	for (;;) {
		char *path = g_async_queue_pop(w->dirq);

		if (path == WALK_STOP)
			break;
		/*
		 * Interrupted, or the walk was stopped (the filesystem turned
		 * out not to support dedupe at all, or the hashfile lost its
		 * batch): drain the queue instead of walking it. Skipping
		 * dirq_finished() would leave dir_pending non-zero, so the file
		 * queue would never be marked ended and the consumer would wait
		 * on it forever - the counter still has to unwind.
		 */
		if (!interrupted() && !walk_aborted(w))
			process_dir(w, &c, path);
		free(path);
		/* Its files before its end: the end of the walk follows them. */
		chain_flush(w, &c);
		dirq_finished(w);
	}
	free(c.b);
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
	w->fileq = (struct walk_fileq){0};
	g_mutex_init(&w->fileq.lock);
	g_cond_init(&w->fileq.cond);
	w->taken = NULL;
	w->taken_left = 0;
	w->path = NULL;
	w->path_cap = 0;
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

/* Room for `need` bytes of path in the consumer's buffer, keeping its start. */
static void path_reserve(struct scan_walk *w, size_t need)
{
	size_t cap = w->path_cap ? w->path_cap : PATH_MAX;

	if (need <= w->path_cap)
		return;
	while (cap < need)
		cap *= 2;
	w->path = realloc(w->path, cap);
	abort_on(!w->path);
	w->path_cap = cap;
}

/* Start handing out the first block taken: its directory leads every path. */
static void taken_begin(struct scan_walk *w)
{
	struct walk_block *b = w->taken;

	if (!b)
		return;
	w->taken_off = b->dirlen;
	w->taken_left = b->n;
	/*
	 * Room for the directory and any name a walker lists: only a seeded
	 * file's name, its whole path, needs hand_out() to make more.
	 */
	path_reserve(w, b->dirlen + NAME_MAX + 1);
	memcpy(w->path, b->data, b->dirlen);
}

/*
 * The next file the consumer took and has not handed out, if any. A block is
 * freed at the pop after its last file's, whose path still begins with its
 * directory until then.
 */
static bool hand_out(struct scan_walk *w, const struct scan_item **it)
{
	struct walk_block *b = w->taken;
	const char *rec, *name;
	size_t namelen;

	if (b && !w->taken_left) {
		w->taken = b->next;
		free(b);
		taken_begin(w);
		b = w->taken;
	}
	if (!b)
		return false;
	rec = b->data + w->taken_off;
	name = rec + sizeof(struct walk_stat);
	namelen = strlen(name);
	memcpy(&w->item.st, rec, sizeof(w->item.st));
	path_reserve(w, b->dirlen + namelen + 1);
	memcpy(w->path + b->dirlen, name, namelen + 1);
	w->item.path = w->path;
	w->taken_off += sizeof(struct walk_stat) + namelen + 1;
	w->taken_left--;
	*it = &w->item;
	return true;
}

/*
 * The consumer's pop. Hands out what it took before; only once that is gone
 * does it take the file queue's lock, and then it takes everything queued, so
 * a walk ahead of the consumer costs one take of the lock per drain, not one
 * per file. With `wait`, an empty queue is waited on until `end_time`
 * (g_get_monotonic_time(); -1 for no limit), with one last look when the wait
 * runs out. False if nothing came; true with `*it` set otherwise, NULL once
 * the walk is over and every file handed out.
 */
static bool walk_pop(struct scan_walk *w, bool wait, gint64 end_time,
		     const struct scan_item **it)
{
	struct walk_fileq *q = &w->fileq;
	bool ended;

	if (hand_out(w, it))
		return true;
	g_mutex_lock(&q->lock);
	while (wait && !q->head && !q->ended) {
		bool woken = true;

		q->waiting = true;
		if (end_time < 0)
			g_cond_wait(&q->cond, &q->lock);
		else
			woken = g_cond_wait_until(&q->cond, &q->lock, end_time);
		q->waiting = false;
		if (!woken)
			break;
	}
	w->taken = q->head;
	q->head = q->tail = NULL;
	ended = q->ended;
	g_mutex_unlock(&q->lock);
	taken_begin(w);
	if (hand_out(w, it))
		return true;
	if (!ended)
		return false;
	*it = NULL;
	return true;
}

const struct scan_item *scan_walk_next(struct scan_walk *w)
{
	const struct scan_item *it = NULL;

	/* Never false without a deadline, but gcc cannot see that. */
	walk_pop(w, true, -1, &it);
	return it;
}

bool scan_walk_next_within(struct scan_walk *w, uint64_t usec,
			   const struct scan_item **it)
{
	return walk_pop(w, true, g_get_monotonic_time() + (gint64)usec, it);
}

bool scan_walk_try_next(struct scan_walk *w, const struct scan_item **it)
{
	return walk_pop(w, false, 0, it);
}

static void blocks_free(struct walk_block *b)
{
	while (b) {
		struct walk_block *next = b->next;

		free(b);
		b = next;
	}
}

void scan_walk_finish(struct scan_walk *w)
{
	unsigned int i;

	/* No threads when scan_walk_start() never ran. */
	for (i = 0; w->threads && i < w->nthreads; i++)
		g_thread_join(w->threads[i]);
	free(w->threads);
	w->threads = NULL;

	/* Whatever a consumer that left early did not take or hand out. */
	blocks_free(w->taken);
	blocks_free(w->fileq.head);
	w->taken = w->fileq.head = w->fileq.tail = NULL;
	w->taken_left = 0;
	free(w->path);
	w->path = NULL;
	w->path_cap = 0;
	g_mutex_clear(&w->fileq.lock);
	g_cond_clear(&w->fileq.cond);
	g_async_queue_unref(w->dirq);
	w->dirq = NULL;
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
