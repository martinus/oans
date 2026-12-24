#ifndef	__SUBVOL_CACHE_H__
#define	__SUBVOL_CACHE_H__

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include <glib.h>

struct scan_stats;

/*
 * One scan's per-device caches, owned by the scan (struct filescan's
 * `subvols`). Zeroed memory is an empty cache; only the functions below touch
 * the fields.
 */
struct subvol_cache {
	/*
	 * The btrfs subvolume id of each device the scan has met: dev_t ->
	 * subvol id.
	 *
	 * btrfs assigns a distinct anonymous st_dev to every subvolume, and
	 * lookup_btrfs_subvol() returns the same tree id for every file within
	 * a subvolume. So rather than open()+ioctl() on each individual file
	 * just to learn its subvolume, we do it once per subvolume and reuse
	 * the result for every later file on the same device.
	 *
	 * Touched only from the single __scan_file() consumer (not the walker
	 * threads), so no locking is needed.
	 */
	GHashTable	*ids;
	/*
	 * Read-only-subvolume cache (#156): dev_t -> (gpointer)(bool)
	 * read-only.
	 *
	 * btrfs gives every subvolume its own anonymous st_dev, so
	 * read-only-ness is a per-device fact and one ioctl answers it for
	 * every file below. Like fs_lock's verified_devs (and unlike `ids`,
	 * which is consumer-thread only) this is read from scan_roots.c's
	 * scan_filter() on the walker threads, so it is under `ro_lock`.
	 *
	 * Detected by property rather than by directory name: a name list
	 * would be silent, would fire on a real directory that merely happens
	 * to be called .snapshots, and -- being an implicit default -- would
	 * never reach scan_excludes, so a replay's scope would depend on the
	 * binary version.
	 */
	GHashTable	*ro;
	GMutex		ro_lock;
};

/*
 * The btrfs subvolume id of each device the scan has met. Consumer thread
 * only, so not locked: a walker must not touch it.
 */
bool subvol_cache_get(const struct subvol_cache *c, dev_t dev,
		      uint64_t *subvol);
void subvol_cache_put(struct subvol_cache *c, dev_t dev, uint64_t subvol);
void subvol_cache_free(struct subvol_cache *c);

/*
 * Whether a device is a read-only btrfs subvolume (#156), cached per device
 * and mutex-guarded: the walkers and the csum workers both ask.
 *
 * ro_subvol_lookup() asks about the open `fd` on device `dev`;
 * dev_is_readonly_subvol() opens `path` only for a device not yet asked.
 * Both count a newly found read-only device as SCAN_SKIP_READONLY_SUBVOL in
 * `count_in`, once per device; ro_subvol_lookup() counts nothing when it is
 * NULL.
 */
bool ro_subvol_lookup(struct subvol_cache *c, int fd, dev_t dev,
		      struct scan_stats *count_in);
bool dev_is_readonly_subvol(struct subvol_cache *c, dev_t dev,
			    const char *path, struct scan_stats *count_in);
/* filescan_release(), once the walkers, csum workers and prune that ask are
 * done. */
void ro_subvol_cache_free(struct subvol_cache *c);

#endif	/* __SUBVOL_CACHE_H__ */
