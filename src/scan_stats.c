/*
 * Scan-side counters (scan_stats.h): files skipped per cause (#145), files
 * examined and hashed (the summary's totals) and the ETA calibration, in the
 * scan's struct scan_stats. Bumped by the walkers and
 * csum workers, read once the walk has joined.
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "scan_stats.h"

void scan_stats_add_hashed(struct scan_stats *s, uint64_t overhead_ns,
			   uint64_t hash_ns, uint64_t bytes)
{
	atomic_fetch_add(&s->overhead_ns, overhead_ns);
	atomic_fetch_add(&s->hash_ns, hash_ns);
	atomic_fetch_add(&s->hashed_files, 1);
	atomic_fetch_add(&s->hashed_bytes, bytes);
}

void scan_stats_add_examined(struct scan_stats *s, uint64_t bytes)
{
	atomic_fetch_add_explicit(&s->examined_files, 1, memory_order_relaxed);
	atomic_fetch_add_explicit(&s->examined_bytes, bytes,
				  memory_order_relaxed);
}

/* Read once the walk and the csum workers have joined, like the skips. */
void filescan_get_totals(const struct scan_stats *s, struct scan_totals *out)
{
	out->files = atomic_load_explicit(&s->examined_files,
					  memory_order_relaxed);
	out->bytes = atomic_load_explicit(&s->examined_bytes,
					  memory_order_relaxed);
	out->hashed_files = atomic_load_explicit(&s->hashed_files,
						 memory_order_relaxed);
	out->hashed_bytes = atomic_load_explicit(&s->hashed_bytes,
						 memory_order_relaxed);
}

void filescan_get_eta_calibration(const struct scan_stats *s,
				  uint64_t *overhead_ns, uint64_t *hash_ns,
				  uint64_t *files, uint64_t *bytes)
{
	*overhead_ns = atomic_load(&s->overhead_ns);
	*hash_ns = atomic_load(&s->hash_ns);
	*files = atomic_load(&s->hashed_files);
	*bytes = atomic_load(&s->hashed_bytes);
}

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

/*
 * Relaxed ordering is fine: the walkers only ever increment, and the totals
 * are read once, after the walk has joined.
 */
void filescan_count_skip(struct scan_stats *s, enum scan_skip_bucket b)
{
	atomic_fetch_add_explicit(&s->skips[b], 1, memory_order_relaxed);
}

void filescan_count_errno_skip(struct scan_stats *s, int err)
{
	filescan_count_skip(s, (err == EACCES || err == EPERM)
			       ? SCAN_SKIP_PERMISSION : SCAN_SKIP_UNREADABLE);
}

void filescan_get_skips(const struct scan_stats *s,
			uint64_t out[SCAN_SKIP__COUNT])
{
	for (unsigned int i = 0; i < SCAN_SKIP__COUNT; i++)
		out[i] = atomic_load_explicit(&s->skips[i],
					      memory_order_relaxed);
}
