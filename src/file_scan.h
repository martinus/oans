#ifndef	__FILE_SCAN_H__
#define	__FILE_SCAN_H__

#include <sys/types.h>
#include <stdbool.h>
#include <uuid/uuid.h>

#include "dbfile.h"

#include "csum.h"

/*
 * The hashfile's dedupe watermark: generations at or below it are deduped.
 * The scan stamps new files with the generation after it; the dedupe phase
 * advances it.
 */
extern unsigned int dedupe_seq;

/*
 * Returns nonzero on fatal errors only
 */
int scan_file(char *name, struct dbhandle *db);

/*
 * Parallel directory walk. Bracket the scan_file() seeding calls with
 * filescan_walk_begin()/filescan_walk_run(): begin sets up the walk queues,
 * scan_file() seeds each root, and run() spawns the walker pool and consumes
 * every file found on the calling thread.
 */
void filescan_walk_begin(void);
int filescan_walk_run(struct dbhandle *db);

/*
 * Remove hashfile rows for files deleted from disk since the last scan. Uses
 * the walk's seen-set (built during filescan_walk_run) to skip re-stat()ing
 * files it already confirmed, so call this after scan_files() returns. Returns
 * the number of rows pruned, or -1 on error.
 */
struct prune_report;
int64_t filescan_prune_deleted(struct dbhandle *db,
			       struct prune_report *report);

void fs_get_locked_uuid(uuid_t *uuid);

/*
 * True after filescan_walk_run() when no root could be seeded because none
 * could be locked onto a supported filesystem (e.g. XFS whose UUID could not
 * be read without root on an old kernel). Lets the caller fail loudly instead
 * of reporting a silent, successful no-op.
 */
bool filescan_seed_failed(void);
/*
 * Say, once the walk has ended, that it never established this filesystem can
 * be deduplicated; true when it said so (see #224). file_scan owns the verdict
 * and the wording, the way filescan_report_excludes() does.
 */
bool filescan_report_fs_unusable(void);
/*
 * True once a failed hashfile write has cost the scan its open batch (#274).
 * The scan stops, and the run must fail: the next run rehashes those files.
 */
bool filescan_batch_lost(void);

/*
 * How many scan roots named on the command line (or in a "-" stdin list) could
 * not be resolved or stat()ed (#146). A typo, an unmounted path, a renamed
 * share or an accidentally-quoted glob all land here, and each means the run
 * covered less than it was asked to - so the caller reports it in the exit
 * status instead of exiting 0. Config-driven skips are deliberately excluded.
 */
unsigned int filescan_roots_unusable(void);

/*
 * True when the already-open `fd` lives in a read-only btrfs subvolume. One
 * ioctl per device, cached and genuinely shared with the walk's own lookups.
 * False for anything that is not a btrfs subvolume, and false by construction
 * whenever the walk is skipping read-only subvolumes (the default), since then
 * none can be in the hashfile to ask about.
 *
 * Used by the dedupe phase, which must never make such a file a dedupe
 * *destination*: FIDEDUPERANGE only ever rewrites the destination, so a
 * read-only member can legally be the source and nothing else (#171).
 */
bool filescan_fd_is_readonly_subvol(int fd);

/*
 * Release scan state that the dedupe phase still needs, so it cannot be freed
 * by filescan_free() while a second consumer is about to read it. Call once,
 * after the dedupe phase.
 */
void filescan_free_late(void);

/*
 * Where an earlier, interrupted run got to, and the running checksums as they
 * stood there (#159). All zero for the normal case of hashing a file from the
 * beginning: `csum` NULL means "there is nothing to resume".
 *
 * The checksums are restored on the listing thread, so a state this binary
 * cannot read is spotted while the decision to rescan from scratch is still
 * cheap to make. `ext_csum` is the digest of the extent that was mid-flight,
 * with ext_loff/ext_len naming it so the worker can confirm the layout has not
 * been rewritten since; NULL when the offset fell on an extent boundary.
 */
struct scan_resume {
	uint64_t off;
	struct running_checksum *csum;
	struct running_checksum *ext_csum;
	uint64_t ext_loff;
	uint64_t ext_len;
	bool v1;		/* saved by a binary that hashed holes into extents */
};

/* Release checksums nothing has taken ownership of yet. */
void scan_resume_drop(struct scan_resume *resume);

struct file_to_scan {
	char *path;
	int64_t fileid;
	size_t filesize;
	uint64_t mtime;		/* stamped into any checkpoint this file writes */

	/*
	 * NULL for the ordinary case of hashing from the start, which is every
	 * file in almost every run - hence a pointer rather than the struct
	 * inline. A scan queues one of these per listed file and the walk runs
	 * far ahead of the hashing, so this is 32 bytes per *listed* file of
	 * resident memory, ~17 MB on a half-million-file tree.
	 *
	 * Owned by whoever holds this file_to_scan, until the worker adopts the
	 * checksums into its scan context.
	 */
	struct scan_resume *resume;

	/*
	 * Used to record the current file position in the scan queue,
	 * to print the progress bar
	 */
	unsigned long long file_position;

	/* Intrusive FIFO link, owned by the scan work queue (file_scan.c). */
	struct file_to_scan *next;
};

void filescan_init(void);
void filescan_free(void);

/*
 * Diagnostic csum-queue counters (DUPEREMOVE_SCAN_STATS): files dequeued by
 * workers and how many of those dequeues had to block on an empty queue
 * (workers starved by the single-threaded producer).
 */
void filescan_get_workq_stats(uint64_t *pops, uint64_t *empty_waits);

/*
 * Files whose hashes were copied from an already-scanned file with an identical
 * physical layout (#206), and the bytes not read because of it. Read after the
 * scan, like the skip counters.
 */
void filescan_get_layout_copies(uint64_t *files, uint64_t *bytes);

#endif	/* __FILE_SCAN_H__ */
