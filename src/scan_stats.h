#ifndef	__SCAN_STATS_H__
#define	__SCAN_STATS_H__

#include <stdatomic.h>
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

/*
 * One scan's counters, owned by the scan (struct filescan's `stats`) and
 * bumped through a pointer by the walkers, the csum workers, the roots, the
 * filesystem lock and the read-only subvolume cache. Atomic; only the
 * functions below touch the fields.
 */
struct scan_stats {
	_Atomic uint64_t skips[SCAN_SKIP__COUNT];	/* #145 */
	/* Regular files the consumer examined, once per inode, and sizes. */
	_Atomic uint64_t examined_files;
	_Atomic uint64_t examined_bytes;
	/*
	 * Per-file overhead vs byte-proportional hash time
	 * (DUPEREMOVE_SCAN_STATS). Their ratio is the ideal ETA file weight
	 * B = (overhead/file)/(hash/byte), for checking the fixed weight
	 * against real storage (see report_scan_stats). The file and byte
	 * counts are also the summary's "Files hashed" (scan_totals).
	 */
	_Atomic uint64_t overhead_ns;
	_Atomic uint64_t hash_ns;
	_Atomic uint64_t hashed_files;
	_Atomic uint64_t hashed_bytes;
};

/*
 * What one scan covered, for the dedupe run's summary (dedupe_report.c):
 * the files the walk examined (a hard-linked inode once) and their sizes,
 * and the files hashed this run with the bytes read for them. Latched by
 * scan_files() into struct dedupe_driver.
 */
struct scan_totals {
	uint64_t	files;
	uint64_t	bytes;
	uint64_t	hashed_files;
	uint64_t	hashed_bytes;
};

void filescan_count_skip(struct scan_stats *s, enum scan_skip_bucket b);
/* EACCES/EPERM land in PERMISSION, everything else in UNREADABLE. */
void filescan_count_errno_skip(struct scan_stats *s, int err);

/* Count one regular file the consumer examined, of `bytes` bytes. */
void scan_stats_add_examined(struct scan_stats *s, uint64_t bytes);

/* Snapshot what the scan covered: the summary's "Files scanned/hashed". */
void filescan_get_totals(const struct scan_stats *s, struct scan_totals *out);

/*
 * Snapshot the counters. Like pscan_files_scanned(), this must be read while
 * still inside scan_files(): the dedupe phase reuses the progress counters, and
 * keeping the two reads in one place stops the same trap being re-learned.
 */
void filescan_get_skips(const struct scan_stats *s,
			uint64_t out[SCAN_SKIP__COUNT]);

/*
 * Count one file hashed by a csum worker, for the ETA calibration below and
 * the summary: per-file overhead (setup + finalize + DB write), read+hash
 * time, and the bytes this run read. Counted in every run.
 */
void scan_stats_add_hashed(struct scan_stats *s, uint64_t overhead_ns,
			   uint64_t hash_ns, uint64_t bytes);

/*
 * Diagnostic ETA-calibration counters (DUPEREMOVE_SCAN_STATS): summed per-file
 * overhead (setup + finalize + DB write) and read+hash time, with their file
 * and byte counts. overhead/file over hash/byte is the ideal ETA file weight.
 */
void filescan_get_eta_calibration(const struct scan_stats *s,
				  uint64_t *overhead_ns, uint64_t *hash_ns,
				  uint64_t *files, uint64_t *bytes);

#endif	/* __SCAN_STATS_H__ */
