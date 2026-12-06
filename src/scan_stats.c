/*
 * Scan-side counters (scan_stats.h): files skipped per cause (#145) and the
 * ETA calibration. Bumped by the walkers and csum workers, read once the walk
 * has joined.
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "scan_stats.h"

/*
 * Per-file overhead vs byte-proportional hash time (DUPEREMOVE_SCAN_STATS).
 * Their ratio is the ideal ETA file weight B = (overhead/file)/(hash/byte),
 * for checking the fixed weight against real storage (see report_scan_stats).
 */
static _Atomic uint64_t scan_overhead_ns, scan_hash_ns, scan_hashed_files,
			scan_hashed_bytes;

void scan_stats_add_hashed(uint64_t overhead_ns, uint64_t hash_ns,
			   uint64_t bytes)
{
	atomic_fetch_add(&scan_overhead_ns, overhead_ns);
	atomic_fetch_add(&scan_hash_ns, hash_ns);
	atomic_fetch_add(&scan_hashed_files, 1);
	atomic_fetch_add(&scan_hashed_bytes, bytes);
}

void filescan_get_eta_calibration(uint64_t *overhead_ns, uint64_t *hash_ns,
				  uint64_t *files, uint64_t *bytes)
{
	*overhead_ns = atomic_load(&scan_overhead_ns);
	*hash_ns = atomic_load(&scan_hash_ns);
	*files = atomic_load(&scan_hashed_files);
	*bytes = atomic_load(&scan_hashed_bytes);
}

/*
 * Scan-phase skip accounting (#145). Relaxed ordering is fine: the walkers only
 * ever increment, and the totals are read once, after the walk has joined.
 */
static _Atomic uint64_t scan_skips[SCAN_SKIP__COUNT];

static const struct {
	const char *key;
	const char *desc;
	bool is_error;
} skip_info[SCAN_SKIP__COUNT] = {
	[SCAN_SKIP_PERMISSION]	  = { "permission",	"permission denied",	true  },
	[SCAN_SKIP_UNREADABLE]	  = { "unreadable",	"unreadable",		true  },
	[SCAN_SKIP_PATH_TOO_LONG] = { "path_too_long",	"path too long",	true  },
	[SCAN_SKIP_UNSUPPORTED_FS]= { "unsupported_fs",	"unsupported filesystem", true },
	[SCAN_SKIP_EXCLUDED]	  = { "excluded",	"excluded",		false },
	[SCAN_SKIP_TOO_SMALL]	  = { "too_small",	"below --min-filesize",	false },
	[SCAN_SKIP_TOO_LARGE]	  = { "too_large",	"above --max-filesize",	false },
	[SCAN_SKIP_NOT_REGULAR]	  = { "not_regular",	"not a regular file",	false },
	[SCAN_SKIP_READONLY_SUBVOL] = { "readonly_subvol",
					"read-only subvolume",		false },
	[SCAN_SKIP_CHANGED]	  = { "changed",	"changed while hashing", false },
};

bool scan_skip_is_error(enum scan_skip_bucket b)
{
	return skip_info[b].is_error;
}

const char *scan_skip_key(enum scan_skip_bucket b)
{
	return skip_info[b].key;
}

const char *scan_skip_desc(enum scan_skip_bucket b)
{
	return skip_info[b].desc;
}

void filescan_count_skip(enum scan_skip_bucket b)
{
	atomic_fetch_add_explicit(&scan_skips[b], 1, memory_order_relaxed);
}

void filescan_count_errno_skip(int err)
{
	filescan_count_skip((err == EACCES || err == EPERM)
			    ? SCAN_SKIP_PERMISSION : SCAN_SKIP_UNREADABLE);
}

void filescan_get_skips(uint64_t out[SCAN_SKIP__COUNT])
{
	for (unsigned int i = 0; i < SCAN_SKIP__COUNT; i++)
		out[i] = atomic_load_explicit(&scan_skips[i], memory_order_relaxed);
}
