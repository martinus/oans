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

#define WALK_STOP	((void *)1)	/* queue sentinel */

static struct {
	GAsyncQueue	*dirq;		/* char* directories to visit */
	GAsyncQueue	*fileq;		/* struct scan_item* for the consumer */
	/*
	 * Outstanding directories, plus a +1 "seeding" token held until
	 * scan_walk_start() releases it, so the count can't hit zero while
	 * roots are still being queued. process_dir() enqueues a directory's
	 * files before dirq_finished() decrements, so when this reaches zero
	 * every file has been queued: we then stop the walkers and tell the
	 * consumer no more are coming.
	 */
	gint		dir_pending;
	unsigned int	nthreads;
	GThread		**threads;
	const struct scan_walk_ops *ops;
	void		*ctx;		/* handed to every op */
	struct scan_stats *stats;	/* the caller's skip counters */
	bool		recurse;
	/*
	 * Stops the walk, not just the hashing. Set by the consumer (once the
	 * filesystem is proved unusable) and polled by the walker threads, so
	 * it is atomic for the reason interrupt.c documents: `volatile` orders
	 * nothing across threads and ThreadSanitizer is right to say so.
	 * Relaxed on both sides -- the flag carries no data.
	 */
	_Atomic bool	abort;
} walk;

static bool walk_aborted(void)
{
	return atomic_load_explicit(&walk.abort, memory_order_relaxed) ||
	       (walk.ops->stopped && walk.ops->stopped(walk.ctx));
}

void scan_walk_abort(void)
{
	atomic_store_explicit(&walk.abort, true, memory_order_relaxed);
}

/*
 * Whether the walk takes an entry of this type: a regular file, or a directory
 * under --recurse. Counts only what is genuinely neither (symlinks, sockets,
 * devices - see #126); a directory passed over because --recurse was not given
 * is the user's own choice, not a skip worth reporting.
 */
static bool walk_takes(bool reg, bool dir)
{
	if (reg || (dir && walk.recurse))
		return true;
	if (!dir)
		filescan_count_skip(walk.stats, SCAN_SKIP_NOT_REGULAR);
	return false;
}

static void dirq_stop_walkers(void)
{
	unsigned int i;

	for (i = 0; i < walk.nthreads; i++)
		g_async_queue_push(walk.dirq, WALK_STOP);
	g_async_queue_push(walk.fileq, WALK_STOP);
}

void scan_walk_push_dir(char *path)
{
	/*
	 * Callers pass strdup()'s result. GLib refuses a NULL item, and with
	 * the pending count already raised the walk would then never end
	 * (#288).
	 */
	if (!path) {
		eprintf("Out of memory queueing a directory; skipping it\n");
		filescan_count_skip(walk.stats, SCAN_SKIP_UNREADABLE);
		return;
	}
	g_atomic_int_inc(&walk.dir_pending);
	g_async_queue_push(walk.dirq, path);
}

/* Called when a directory is done (or to release the seeding token). */
static void dirq_finished(void)
{
	if (g_atomic_int_dec_and_test(&walk.dir_pending))
		dirq_stop_walkers();
}

void scan_walk_push_file(const char *path, const struct statx *st)
{
	size_t n = strlen(path) + 1;
	struct scan_item *it = malloc(sizeof(*it) + n);

	if (!it) {
		declare_display_path(disp, path);

		eprintf("scan: out of memory queuing %s\n", disp);
		return;
	}
	it->st = *st;
	memcpy(it->path, path, n);
	g_async_queue_push(walk.fileq, it);
}

/* Read one directory: queue subdirs, hand regular files to the consumer. */
static void process_dir(const char *path)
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
		filescan_count_errno_skip(walk.stats, errno);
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
		filescan_count_skip(walk.stats, SCAN_SKIP_UNREADABLE);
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
				filescan_count_errno_skip(walk.stats, errno);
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
		    !walk_takes(entry->d_type == DT_REG,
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
			filescan_count_skip(walk.stats, SCAN_SKIP_PATH_TOO_LONG);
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
			filescan_count_errno_skip(walk.stats, errno);
			continue;
		}

		if (entry->d_type == DT_UNKNOWN &&
		    !walk_takes(S_ISREG(st.stx_mode), S_ISDIR(st.stx_mode)))
			continue;

		if (!walk.ops->admit(child, &st, walk.ctx))
			continue;

		if (S_ISREG(st.stx_mode))
			scan_walk_push_file(child, &st);
		else if (walk.recurse)
			scan_walk_push_dir(strdup(child));
	}
}

static gpointer walk_thread(gpointer arg)
{
	(void)arg;

	for (;;) {
		char *path = g_async_queue_pop(walk.dirq);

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
		if (!interrupted() && !walk_aborted())
			process_dir(path);
		free(path);
		dirq_finished();
	}

	return NULL;
}

void scan_walk_begin(const struct scan_walk_ops *ops, void *ctx,
		     struct scan_stats *stats,
		     unsigned int nthreads, bool recurse)
{
	walk.ops = ops;
	walk.ctx = ctx;
	walk.stats = stats;
	walk.nthreads = nthreads ? nthreads : 1;
	walk.recurse = recurse;
	walk.threads = NULL;
	atomic_store_explicit(&walk.abort, false, memory_order_relaxed);
	walk.dirq = g_async_queue_new();
	walk.fileq = g_async_queue_new();
	walk.dir_pending = 1;	/* seeding token; released by scan_walk_start() */
}

void scan_walk_start(void)
{
	unsigned int i;

	walk.threads = calloc(walk.nthreads, sizeof(*walk.threads));
	abort_on(!walk.threads);

	for (i = 0; i < walk.nthreads; i++)
		walk.threads[i] = g_thread_new("walker", walk_thread, NULL);

	/*
	 * Release the seeding token now the roots are queued. If nothing was
	 * queued this drops the count to zero and stops the walkers at once;
	 * otherwise the last directory to finish does it.
	 */
	dirq_finished();
}

struct scan_item *scan_walk_next(void)
{
	struct scan_item *it = g_async_queue_pop(walk.fileq);

	return it == WALK_STOP ? NULL : it;
}

bool scan_walk_next_within(uint64_t usec, struct scan_item **it)
{
	struct scan_item *got = g_async_queue_timeout_pop(walk.fileq, usec);

	if (!got)
		return false;
	*it = got == WALK_STOP ? NULL : got;
	return true;
}

void scan_walk_finish(void)
{
	void *left;
	unsigned int i;

	/* No threads when scan_walk_start() never ran. */
	for (i = 0; walk.threads && i < walk.nthreads; i++)
		g_thread_join(walk.threads[i]);
	free(walk.threads);
	walk.threads = NULL;

	/* Whatever a consumer that left early did not take. */
	while ((left = g_async_queue_try_pop(walk.fileq)))
		if (left != WALK_STOP)
			free(left);
	g_async_queue_unref(walk.dirq);
	g_async_queue_unref(walk.fileq);
	walk.dirq = walk.fileq = NULL;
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
