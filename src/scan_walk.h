#ifndef	__SCAN_WALK_H__
#define	__SCAN_WALK_H__

#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>

#include <glib.h>

/*
 * The parallel directory walk: a pool of walker threads that list the tree
 * (opendir/readdir/statx) and hand every regular file to one consumer.
 *
 * The walk knows nothing of a hashfile and keeps no per-file state: what a
 * file means to the scan is the consumer's business (file_scan.c), which is
 * single-threaded so that its write batch, seen-inode set and generation
 * counter need no lock. The walk asks the caller, through scan_walk_ops,
 * whether to take an entry (scan_roots.c answers for the scan), and lets it
 * attach a note to each file it hands over, written on the walker that found
 * the file with that walker's own state (file_scan.c looks the file up in the
 * hashfile there, on the walker's own connection).
 *
 * The protocol, all of it on one thread except where noted:
 *
 *   scan_walk_begin()       set up the queues; nothing runs yet
 *   scan_walk_push_dir()    seed the roots: directories for the walkers,
 *   scan_walk_push_file()   regular files straight to the consumer, in the
 *                           order the consumer will see them
 *   scan_walk_start()       spawn the walkers
 *   scan_walk_next()        consume until it returns NULL (end of the walk)
 *   scan_walk_finish()      join the walkers, free the queues
 *
 * The walk ends once every queued directory has been listed: the consumer
 * then gets every file the walkers found, and NULL after the last one. A
 * stopped walk (scan_walk_abort(), interrupted(), ops->stopped) still ends
 * this way: the walkers pass over the directories still queued instead of
 * listing them, so a stop is never a hang.
 *
 * A struct scan_walk holds one walk at a time, finished before the next
 * begins; scan_walk_begin() clears the last one's abort, so it may walk more
 * than once.
 */

/* A regular file the walk found, for the consumer. free() it. */
struct scan_item {
	struct statx	st;
	/*
	 * What ops->describe wrote about the file (ops->note_size bytes, in the
	 * same allocation), or NULL: it declined, the walk has no describe, or
	 * the file was seeded with scan_walk_push_file().
	 */
	void		*note;
	struct scan_item *next;		/* scan_walk.c's: the chain it came in */
	char		path[];		/* NUL-terminated */
};

struct scan_stats;

struct scan_walk_ops {
	/*
	 * Whether to take an entry met below a root: a directory it takes is
	 * listed in turn, a regular file is handed to the consumer. Called on
	 * the walker threads, once per regular file or directory, with the
	 * entry's absolute path and its own statx (never d_type, #278), and
	 * the context scan_walk_begin() was given.
	 */
	bool (*admit)(const char *path, const struct statx *st, void *ctx);
	/*
	 * Whether the caller wants the walk stopped, beside interrupted() and
	 * scan_walk_abort(). Polled on the walker threads before each
	 * directory. May be NULL.
	 */
	bool (*stopped)(void *ctx);
	/*
	 * Each walker's own state, made by walker_begin() on the walker's thread
	 * when it starts and handed to walker_end() there when it stops, after
	 * its last describe(). Both may be NULL; walker_begin() may return NULL.
	 */
	void *(*walker_begin)(void *ctx);
	void (*walker_end)(void *ctx, void *wctx);
	/*
	 * The walker found no directory queued and is about to wait for one.
	 * May be NULL.
	 */
	void (*walker_idle)(void *ctx, void *wctx);
	/*
	 * Called on the walker before each directory entry it reads (and once
	 * more at the end of each listing): a cold run of entries it hands over
	 * without a describe() can take long. Keep it cheap. May be NULL.
	 */
	void (*walker_tick)(void *ctx, void *wctx);
	/*
	 * Write a note of note_size bytes about a regular file the walk takes,
	 * before it is queued: its path, its statx, the walker's state. False
	 * hands the file over without one. Walker threads only. May be NULL.
	 */
	bool (*describe)(const char *path, const struct statx *st, void *note,
			 void *ctx, void *wctx);
	size_t note_size;
};

/*
 * One walk, owned by the caller (struct filescan's `walk`) and passed to every
 * call below. Only scan_walk.c touches the fields.
 */
struct scan_walk {
	GAsyncQueue	*dirq;		/* char* directories to visit */
	/*
	 * Chains of struct scan_item for the consumer, linked by `next`: a
	 * walker queues the files it finds WALK_BATCH_MAX at a time, and the
	 * rest of a directory's at its end (scan_walk.c).
	 */
	GAsyncQueue	*fileq;
	/* The consumer's: what is left of the chain it is handing out. */
	struct scan_item *chain;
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
};

/*
 * Set up a walk of `nthreads` walkers (at least 1). Without `recurse` only the
 * seeded directories are listed, not the directories found in them. `ops` and
 * `ctx`, which is handed to each of them, must outlive the walk, and so must
 * `stats`, where the walkers count what they skip.
 */
void scan_walk_begin(struct scan_walk *w, const struct scan_walk_ops *ops,
		     void *ctx, struct scan_stats *stats,
		     unsigned int nthreads, bool recurse);

/*
 * Queue a directory to be listed. Takes ownership of `path`, which may be
 * NULL (a failed strdup()): that is counted as an unreadable directory and
 * skipped (#288).
 */
void scan_walk_push_dir(struct scan_walk *w, char *path);

/*
 * Hand a regular file to the consumer, behind every file queued before it,
 * without a note.
 */
void scan_walk_push_file(struct scan_walk *w, const char *path,
			 const struct statx *st);

/* Spawn the walkers. Call once, after seeding. */
void scan_walk_start(struct scan_walk *w);

/* The next file the walk found, waiting for it; NULL once the walk is over. */
struct scan_item *scan_walk_next(struct scan_walk *w);

/*
 * Like scan_walk_next(), but wait at most `usec`: false if nothing came in
 * time, true with `*it` set otherwise (NULL once the walk is over).
 */
bool scan_walk_next_within(struct scan_walk *w, uint64_t usec,
			   struct scan_item **it);

/* Like scan_walk_next_within() with no wait: false if the queue is empty. */
bool scan_walk_try_next(struct scan_walk *w, struct scan_item **it);

/*
 * Stop the walk: the walkers finish the directories they are listing and pass
 * over every one still queued. The consumer still drains scan_walk_next()
 * to its NULL. Any thread.
 */
void scan_walk_abort(struct scan_walk *w);

/*
 * Join the walkers and free the queues, with any file the consumer did not
 * take. Blocks until the walk is over: to leave early, scan_walk_abort()
 * first.
 */
void scan_walk_finish(struct scan_walk *w);

/*
 * Open a file the walk listed as regular, for reading: never blocks on a FIFO
 * swapped in since, never follows a symlink (#278), refuses what is no longer
 * a regular file (*not_regular, no errno). The descriptor, or -1. Use it, never
 * a bare open(), on every listed name: the consumer, the probe and the csum
 * workers. open_listed() takes the access mode, for the probe's O_RDWR.
 */
int open_listed(const char *path, int mode, bool *not_regular);
int open_listed_file(const char *path, bool *not_regular);

#endif	/* __SCAN_WALK_H__ */
