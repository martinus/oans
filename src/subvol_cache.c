/*
 * Per-device btrfs subvolume caches for the scan (subvol_cache.h): the
 * subvolume id of each device, and whether it is a read-only subvolume.
 */

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <glib.h>

#include "btrfs-util.h"
#include "longpath.h"
#include "scan_stats.h"
#include "subvol_cache.h"

bool subvol_cache_get(const struct subvol_cache *c, dev_t dev,
		      uint64_t *subvol)
{
	gpointer val;

	if (!c->ids ||
	    !g_hash_table_lookup_extended(c->ids,
					  GSIZE_TO_POINTER((gsize)dev),
					  NULL, &val))
		return false;

	*subvol = GPOINTER_TO_SIZE(val);
	return true;
}

void subvol_cache_put(struct subvol_cache *c, dev_t dev, uint64_t subvol)
{
	if (!c->ids)
		c->ids = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_hash_table_insert(c->ids, GSIZE_TO_POINTER((gsize)dev),
			    GSIZE_TO_POINTER((gsize)subvol));
}

void subvol_cache_free(struct subvol_cache *c)
{
	g_clear_pointer(&c->ids, g_hash_table_destroy);
}

void ro_subvol_cache_free(struct subvol_cache *c)
{
	g_clear_pointer(&c->ro, g_hash_table_destroy);
}

/* The cached answer for `dev`, if it has one. */
static bool ro_subvol_cached(struct subvol_cache *c, dev_t dev, bool *rdonly)
{
	gpointer key = GSIZE_TO_POINTER((gsize)dev), val;
	bool found;

	g_mutex_lock(&c->ro_lock);
	found = c->ro &&
		g_hash_table_lookup_extended(c->ro, key, NULL, &val);
	if (found)
		*rdonly = GPOINTER_TO_INT(val);
	g_mutex_unlock(&c->ro_lock);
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
bool ro_subvol_lookup(struct subvol_cache *c, int fd, dev_t dev,
		      struct scan_stats *count_in)
{
	gpointer key = GSIZE_TO_POINTER((gsize)dev), val;
	bool rdonly = false;

	if (ro_subvol_cached(c, dev, &rdonly))
		return rdonly;

	/*
	 * Probe outside the lock: the ioctl is the slow part, and a duplicate
	 * probe from a second thread is harmless (same answer, idempotent
	 * insert) where holding the lock across it would serialise the walk.
	 */
	if (btrfs_subvol_is_readonly(fd, &rdonly))
		rdonly = false;	/* not a subvolume, or an old kernel */

	g_mutex_lock(&c->ro_lock);
	if (!c->ro)
		c->ro = g_hash_table_new(g_direct_hash, g_direct_equal);
	if (g_hash_table_lookup_extended(c->ro, key, NULL, &val)) {
		rdonly = GPOINTER_TO_INT(val);	/* lost the race; agree */
	} else {
		g_hash_table_insert(c->ro, key,
				    GINT_TO_POINTER((int)rdonly));
		if (rdonly && count_in)
			filescan_count_skip(count_in, SCAN_SKIP_READONLY_SUBVOL);
	}
	g_mutex_unlock(&c->ro_lock);

	return rdonly;
}

/*
 * `path`'s directory, if it is on the same device, or -1. Any file or directory
 * of a subvolume answers for all of it, so an unreadable file need not.
 */
static int open_parent_on(const char *path, dev_t dev)
{
	g_autofree char *dir = g_path_get_dirname(path);
	struct stat st;
	int fd = longpath_open(dir, O_RDONLY | O_DIRECTORY);

	if (fd != -1 && (fstat(fd, &st) || st.st_dev != dev)) {
		close(fd);
		fd = -1;
	}
	return fd;
}

/*
 * True when `path` (on device `dev`) lives in a read-only btrfs subvolume.
 * One ioctl per device; the answer is cached for every later path on it, and
 * for the csum workers (see scan_fd_is_readonly_subvol).
 */
bool dev_is_readonly_subvol(struct subvol_cache *c, dev_t dev,
			    const char *path, struct scan_stats *count_in)
{
	bool rdonly;
	int fd;

	/* Every entry comes through here: open only for a device not yet asked. */
	if (ro_subvol_cached(c, dev, &rdonly))
		return rdonly;

	/* O_NONBLOCK for a FIFO (#281); O_NOFOLLOW, as the walk's statx. */
	fd = longpath_open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
	if (fd == -1)
		fd = open_parent_on(path, dev);
	if (fd == -1)
		return false;	/* unreadable is someone else's error to report */
	rdonly = ro_subvol_lookup(c, fd, dev, count_in);
	close(fd);

	return rdonly;
}
