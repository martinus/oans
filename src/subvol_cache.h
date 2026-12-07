#ifndef	__SUBVOL_CACHE_H__
#define	__SUBVOL_CACHE_H__

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

struct scan_stats;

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
 * Both count a newly found read-only device as SCAN_SKIP_READONLY_SUBVOL in
 * `count_in`, once per device; ro_subvol_lookup() counts nothing when it is
 * NULL.
 */
bool ro_subvol_lookup(int fd, dev_t dev, struct scan_stats *count_in);
bool dev_is_readonly_subvol(dev_t dev, const char *path,
			    struct scan_stats *count_in);
/* filescan_free(), once the walkers and csum workers that ask are gone. */
void ro_subvol_cache_free(void);

#endif	/* __SUBVOL_CACHE_H__ */
