/*
 * Per-device btrfs subvolume caches for the scan (subvol_cache.h): the
 * subvolume id of each device, and whether it is a read-only subvolume.
 */

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

#include <glib.h>

#include "btrfs-util.h"
#include "longpath.h"
#include "scan_stats.h"
#include "subvol_cache.h"

/*
 * Cache of btrfs subvolume ids, keyed by device.
 *
 * btrfs assigns a distinct anonymous st_dev to every subvolume, and
 * lookup_btrfs_subvol() returns the same tree id for every file within a
 * subvolume. So rather than open()+ioctl() on each individual file just to
 * learn its subvolume, we do it once per subvolume and reuse the result for
 * every later file on the same device.
 *
 * Touched only from the single __scan_file() consumer (not the walker threads),
 * so no locking is needed.
 */
static GHashTable *subvol_cache;	/* dev_t -> subvol id */

bool subvol_cache_get(dev_t dev, uint64_t *subvol)
{
	gpointer val;

	if (!subvol_cache ||
	    !g_hash_table_lookup_extended(subvol_cache,
					  GSIZE_TO_POINTER((gsize)dev),
					  NULL, &val))
		return false;

	*subvol = GPOINTER_TO_SIZE(val);
	return true;
}

void subvol_cache_put(dev_t dev, uint64_t subvol)
{
	if (!subvol_cache)
		subvol_cache = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_hash_table_insert(subvol_cache, GSIZE_TO_POINTER((gsize)dev),
			    GSIZE_TO_POINTER((gsize)subvol));
}

void subvol_cache_free(void)
{
	g_clear_pointer(&subvol_cache, g_hash_table_destroy);
}

/*
 * Read-only-subvolume cache (#156).
 *
 * btrfs gives every subvolume its own anonymous st_dev, so read-only-ness is a
 * per-device fact and one ioctl answers it for every file below. Like
 * fs_lock.c's verified_devs (and unlike subvol_cache, which is consumer-thread
 * only) this is read from scan_roots.c's scan_filter() on the walker threads,
 * so it is mutex-guarded.
 *
 * Detected by property rather than by directory name: a name list would be
 * silent, would fire on a real directory that merely happens to be called
 * .snapshots, and -- being an implicit default -- would never reach
 * scan_excludes, so a replay's scope would depend on the binary version.
 */
static GHashTable *ro_subvols;		/* dev_t -> (gpointer)(bool) read-only */
static GMutex ro_subvol_lock;

void ro_subvol_cache_free(void)
{
	g_clear_pointer(&ro_subvols, g_hash_table_destroy);
}

/* The cached answer for `dev`, if it has one. */
static bool ro_subvol_cached(dev_t dev, bool *rdonly)
{
	gpointer key = GSIZE_TO_POINTER((gsize)dev), val;
	bool found;

	g_mutex_lock(&ro_subvol_lock);
	found = ro_subvols &&
		g_hash_table_lookup_extended(ro_subvols, key, NULL, &val);
	if (found)
		*rdonly = GPOINTER_TO_INT(val);
	g_mutex_unlock(&ro_subvol_lock);
	return found;
}

/*
 * Core lookup: is `fd`'s subvolume read-only? `fd` must be open on a file or
 * directory inside it, and `dev` is its device, used as the cache key.
 *
 * count_in belongs to the walk: it reports "N read-only subvolumes skipped",
 * which must be counted once per subvolume rather than once per query, so only
 * the call that actually resolves the device counts. The dedupe phase asks the
 * same question about the same devices and must not inflate that number.
 */
bool ro_subvol_lookup(int fd, dev_t dev, struct scan_stats *count_in)
{
	gpointer key = GSIZE_TO_POINTER((gsize)dev), val;
	bool rdonly = false;

	if (ro_subvol_cached(dev, &rdonly))
		return rdonly;

	/*
	 * Probe outside the lock: the ioctl is the slow part, and a duplicate
	 * probe from a second thread is harmless (same answer, idempotent
	 * insert) where holding the lock across it would serialise the walk.
	 */
	if (btrfs_subvol_is_readonly(fd, &rdonly))
		rdonly = false;	/* not a subvolume, or an old kernel */

	g_mutex_lock(&ro_subvol_lock);
	if (!ro_subvols)
		ro_subvols = g_hash_table_new(g_direct_hash, g_direct_equal);
	if (g_hash_table_lookup_extended(ro_subvols, key, NULL, &val)) {
		rdonly = GPOINTER_TO_INT(val);	/* lost the race; agree */
	} else {
		g_hash_table_insert(ro_subvols, key,
				    GINT_TO_POINTER((int)rdonly));
		if (rdonly && count_in)
			filescan_count_skip(count_in, SCAN_SKIP_READONLY_SUBVOL);
	}
	g_mutex_unlock(&ro_subvol_lock);

	return rdonly;
}

/*
 * True when `path` (on device `dev`) lives in a read-only btrfs subvolume.
 * One ioctl per device; the answer is cached for every later path on it, and
 * for the csum workers (see scan_fd_is_readonly_subvol).
 */
bool dev_is_readonly_subvol(dev_t dev, const char *path,
			    struct scan_stats *count_in)
{
	bool rdonly;
	int fd;

	/* Every entry comes through here: open only for a device not yet asked. */
	if (ro_subvol_cached(dev, &rdonly))
		return rdonly;

	/* O_NONBLOCK for a FIFO (#281); O_NOFOLLOW, as the walk's statx. */
	fd = longpath_open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
	if (fd == -1)
		return false;	/* unreadable is someone else's error to report */
	rdonly = ro_subvol_lookup(fd, dev, count_in);
	close(fd);

	return rdonly;
}
