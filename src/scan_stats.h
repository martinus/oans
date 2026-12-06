#ifndef	__SCAN_STATS_H__
#define	__SCAN_STATS_H__

#include <stdbool.h>
#include <stdint.h>

/*
 * Scan-phase skip accounting (#145).
 *
 * Every "I skipped this" path in the walk used to write a line to stderr and be
 * forgotten: nothing counted them, so an unattended run that lost a whole
 * subtree to a permissions change looked identical to a healthy one in --json,
 * --history and the summary.
 *
 * Bucketed by cause, chosen so each maps to a distinct operator action. The
 * first four are problems; the rest are the user's own configuration doing
 * its job, or a file that changed under the scan, and must be reported apart
 * from them, or "812 skipped" reads as alarming when 812 of them are
 * --exclude hits.
 */
enum scan_skip_bucket {
	SCAN_SKIP_PERMISSION = 0,	/* EACCES/EPERM from opendir/open/statx */
	SCAN_SKIP_UNREADABLE,		/* any other errno on the same paths */
	SCAN_SKIP_PATH_TOO_LONG,	/* over PATH_MAX, or a name over NAME_MAX */
	SCAN_SKIP_UNSUPPORTED_FS,	/* not btrfs/XFS, or a foreign fs */
	SCAN_SKIP_EXCLUDED,		/* --exclude matched */
	SCAN_SKIP_TOO_SMALL,		/* below --min-filesize */
	SCAN_SKIP_TOO_LARGE,		/* above --max-filesize */
	SCAN_SKIP_NOT_REGULAR,		/* neither a regular file nor a directory */
	SCAN_SKIP_READONLY_SUBVOL,	/* read-only btrfs subvolume, see #156 */
	SCAN_SKIP_CHANGED,		/* changed while hashing: next run's work */
	SCAN_SKIP__COUNT
};

/* True for the buckets that indicate a problem rather than a config choice. */
bool scan_skip_is_error(enum scan_skip_bucket b);
/* Stable snake_case key for --json and the run_history columns. */
const char *scan_skip_key(enum scan_skip_bucket b);
/* Human phrase for the summary line, e.g. "unreadable (permission denied)". */
const char *scan_skip_desc(enum scan_skip_bucket b);

void filescan_count_skip(enum scan_skip_bucket b);
/* EACCES/EPERM land in PERMISSION, everything else in UNREADABLE. */
void filescan_count_errno_skip(int err);

/*
 * Snapshot the counters. Like pscan_files_scanned(), this must be read while
 * still inside scan_files(): the dedupe phase reuses the progress counters, and
 * keeping the two reads in one place stops the same trap being re-learned.
 */
void filescan_get_skips(uint64_t out[SCAN_SKIP__COUNT]);

/*
 * Count one file hashed by a csum worker for the ETA calibration below:
 * per-file overhead (setup + finalize + DB write), read+hash time, and the
 * bytes this run read.
 */
void scan_stats_add_hashed(uint64_t overhead_ns, uint64_t hash_ns,
			   uint64_t bytes);

/*
 * Diagnostic ETA-calibration counters (DUPEREMOVE_SCAN_STATS): summed per-file
 * overhead (setup + finalize + DB write) and read+hash time, with their file
 * and byte counts. overhead/file over hash/byte is the ideal ETA file weight.
 */
void filescan_get_eta_calibration(uint64_t *overhead_ns, uint64_t *hash_ns,
				  uint64_t *files, uint64_t *bytes);

#endif	/* __SCAN_STATS_H__ */
