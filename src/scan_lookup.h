#ifndef	__SCAN_LOOKUP_H__
#define	__SCAN_LOOKUP_H__

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>

#include <glib.h>

/*
 * The walkers' half of a file's change detection (scan_walk_ops.describe):
 * each walker reads a file's subvolume and its hashfile row on its own
 * read-only connection, beside its statx, and hands them to the consumer with
 * the file (struct walk_note). The consumer keeps every decision that must stay
 * serialized (file_scan.c's __scan_file()).
 *
 * A walker holds one read snapshot across its lookups: a transaction per
 * lookup cost each one a begin and an end, both on the mutex every connection
 * of the process shares for the WAL index, and that mutex was a third of the
 * walkers' lookup time. A held snapshot pins the WAL (#261), so it is let go
 *
 *   - when the consumer closes the gate (scan_lookups_close()), on its
 *     COMMIT_INTERVAL_SEC cadence: it waits for every walker to let go, then
 *     commits and checkpoints the whole WAL, then reopens the gate; a walker
 *     that meets a closed gate looks up without a snapshot until it reopens;
 *   - when the snapshot is COMMIT_INTERVAL_SEC old, should the consumer be
 *     held up elsewhere;
 *   - both checked at each lookup and before each directory entry
 *     (scan_lookup_tick()): a walker listing a cold run of
 *     directories, or of files it does not take, makes no lookup, and held
 *     its snapshot until its next file;
 *   - when the walker waits for work (scan_lookup_idle()), and when it ends.
 *
 * The state is a struct scan_lookups the scan owns (struct filescan's
 * `lookups`); each walker's own is a struct walk_lookup made by
 * scan_lookup_begin() on its thread.
 */

struct walk_lookup;

/*
 * What a walker read about a file, for the consumer: the file's subvolume and
 * its row as dbfile_describe_file() returned it (id 0: no row). The stored
 * name stays behind; only whether the file was renamed comes along.
 */
struct walk_note {
	uint64_t	subvol;
	int64_t		id;
	uint64_t	mtime;
	uint64_t	size;
	unsigned int	flags;
	bool		digest_valid;
	bool		renamed;
};

/*
 * The walkers' lookups, summed as each walker ends; the time
 * (DUPEREMOVE_SCAN_STATS only) is thread time on the walkers, the subvolume
 * lookup included, beside the consumer's loop rather than in it. The gate's
 * figures are the consumer's: its closes, those whose wait ran out with a
 * snapshot still held, and the time it waited.
 */
struct scan_lookup_stats {
	_Atomic uint64_t	lookups;	/* files described */
	_Atomic uint64_t	rows;		/* ... that had a row */
	_Atomic uint64_t	subvol_opens;	/* opens to learn a subvolume */
	_Atomic uint64_t	snapshots;	/* read snapshots taken */
	_Atomic uint64_t	lookup_ns;
	uint64_t		closes;
	uint64_t		closes_late;
	uint64_t		close_wait_ns;
};

/*
 * Each walker's page cache for its lookup connection. The lookups read the
 * `files` index on (ino, subvol) and the table, in about the order the walk
 * meets the inodes; the OS page cache holds the hashfile, so a miss costs a
 * pread, and 8-64 walkers' caches add up. Measured in
 * .claude/rules/scan-walk.md. A build may pick another
 * (CPPFLAGS=-DWALK_LOOKUP_CACHE_KB=N) to measure.
 */
#ifndef WALK_LOOKUP_CACHE_KB
#define WALK_LOOKUP_CACHE_KB	512
#endif

/*
 * How long the consumer waits for the walkers to let their snapshots go before
 * it commits and checkpoints anyway, leaving the last commit's frames in the
 * WAL until the next close. A walker lets go at its next lookup, or when it
 * runs out of directories; one deep in a slow directory may take longer.
 */
#define WALK_SNAPSHOT_WAIT_US	(100 * 1000)

struct scan_lookups {
	/*
	 * The file the scan's own connection opened (dbfile_path()), set
	 * before the walkers start; NULL: no lookups.
	 */
	const char	*hashfile;
	bool		timed;		/* DUPEREMOVE_SCAN_STATS */
	uint64_t	wait_us;	/* WALK_SNAPSHOT_WAIT_US; tests lower it */
	/* Walkers holding a snapshot, and whether the gate is closed. */
	_Atomic unsigned int held;
	_Atomic bool	closed;
	GMutex		lock;		/* for `released` */
	GCond		released;	/* `held` reached 0 while closed */
	struct scan_lookup_stats stats;
};

/*
 * No lookups until `hashfile` is set. It stays NULL for an in-memory
 * hashfile (no --hashfile, or --hashfile=:memory:): a new connection to one
 * opens another, empty database. Walkers then describe nothing and the
 * consumer looks every file up itself. `hashfile` must outlive the walk.
 */
void scan_lookups_init(struct scan_lookups *l, bool timed);
/* After the walkers have ended. */
void scan_lookups_free(struct scan_lookups *l);

/*
 * One walker's state, on its thread: its connection (none without a hashfile)
 * and its subvolume-id cache (`is_btrfs`: the scan's filesystem). NULL when
 * there is no memory for it, which describes nothing.
 */
struct walk_lookup *scan_lookup_begin(struct scan_lookups *l, bool is_btrfs);
void scan_lookup_end(struct scan_lookups *l, struct walk_lookup *wl);

/* The walker waits for work: let its snapshot go. */
void scan_lookup_idle(struct scan_lookups *l, struct walk_lookup *wl);
/*
 * Between the walker's entries: let its snapshot go if the gate is closed or
 * the snapshot is COMMIT_INTERVAL_SEC old, as a lookup would.
 */
void scan_lookup_tick(struct scan_lookups *l, struct walk_lookup *wl);

/*
 * Describe the regular file `path` (its statx `st`) into `n`. False when this
 * walker cannot (no connection, a failed lookup, a file it cannot open to
 * learn its subvolume): the consumer then does it all itself, and reports
 * why.
 */
bool scan_lookup_describe(struct scan_lookups *l, struct walk_lookup *wl,
			  const char *path, const struct statx *st,
			  struct walk_note *n);

/*
 * The consumer: close the gate and wait, at most `wait_us`, until
 * no walker holds a snapshot; scan_lookups_open() after the commit and
 * checkpoint. Returns whether every walker let go in time.
 */
bool scan_lookups_close(struct scan_lookups *l);
void scan_lookups_open(struct scan_lookups *l);

/* Whether a walker holds a snapshot now. */
bool scan_lookups_held(struct scan_lookups *l);

/*
 * Whether the row stored for a file under `path_in_db` names another file:
 * the stored path differs from `path` and no longer exists (a hard link keeps
 * both). Reads the file system: walker or consumer.
 */
bool scan_file_renamed(const char *path_in_db, const char *path);

#endif	/* __SCAN_LOOKUP_H__ */
