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
 * The walkers open no hashfile connection and keep no per-file state: what
 * a file means to the scan is the consumer's business (file_scan.c), which is
 * single-threaded so that its write batch, seen-inode set and read
 * transaction need no lock. The walk only asks the caller, through
 * scan_walk_ops, whether to take an entry (scan_roots.c answers for the scan).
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
	struct scan_item *next;		/* scan_walk.c's: the file queue's link */
	char		path[];		/* NUL-terminated */
};

/*
 * The file queue from the walkers to the consumer: a list of scan_items in the
 * order they were queued, linked through `next`. A walker appends a chain of
 * files under one take of `lock`; the consumer takes the whole list under one
 * (scan_walk.c).
 */
struct walk_fileq {
	GMutex		lock;
	GCond		cond;		/* signalled when the consumer waits */
	struct scan_item *head, *tail;	/* under `lock` */
	bool		ended;		/* under `lock`: every file is queued */
	bool		waiting;	/* under `lock`: the consumer waits */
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
};

/*
 * One walk, owned by the caller (struct filescan's `walk`) and passed to every
 * call below. Only scan_walk.c touches the fields.
 */
struct scan_walk {
	GAsyncQueue	*dirq;		/* char* directories to visit */
	struct walk_fileq fileq;
	/*
	 * The consumer's own: what it took from `fileq` and has not handed out
	 * yet, in queue order. Only the consumer touches it.
	 */
	struct scan_item *taken;
	/*
	 * Outstanding directories, plus a +1 "seeding" token held until
	 * scan_walk_start() releases it, so the count can't hit zero while
	 * roots are still being queued. A walker queues the rest of a
	 * directory's files (its chain) before dirq_finished() decrements, so
	 * when this reaches zero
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

/* Hand a regular file to the consumer, behind every file queued before it. */
void scan_walk_push_file(struct scan_walk *w, const char *path,
			 const struct statx *st);

/* Spawn the walkers. Call once, after seeding. */
void scan_walk_start(struct scan_walk *w);

/*
 * The next file the walk found, waiting for it; NULL once the walk is over.
 * The consumer takes everything queued at once and hands it out from
 * `taken`, in queue order, so these take the queue's lock only when that runs
 * out. One consumer thread.
 */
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
