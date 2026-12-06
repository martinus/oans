#ifndef	__SUBVOL_CACHE_H__
#define	__SUBVOL_CACHE_H__

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/*
 * The btrfs subvolume id of each device the scan has met. Consumer thread
 * only, so not locked: a walker must not touch it.
 */
bool subvol_cache_get(dev_t dev, uint64_t *subvol);
void subvol_cache_put(dev_t dev, uint64_t subvol);
void subvol_cache_free(void);

/*
 * Whether a device is a read-only btrfs subvolume (#156), cached per device
 * and mutex-guarded: the walkers, the csum workers and the dedupe phase all
 * ask.
 *
 * ro_subvol_lookup() asks about the open `fd` on device `dev`;
 * dev_is_readonly_subvol() opens `path` only for a device not yet asked.
 * count_skip (and dev_is_readonly_subvol(), always) counts a newly found
 * read-only device as SCAN_SKIP_READONLY_SUBVOL, once per device.
 */
bool ro_subvol_lookup(int fd, dev_t dev, bool count_skip);
bool dev_is_readonly_subvol(dev_t dev, const char *path);
/* Outlives the scan: the dedupe phase still asks (filescan_free_late()). */
void ro_subvol_cache_free(void);

#endif	/* __SUBVOL_CACHE_H__ */
