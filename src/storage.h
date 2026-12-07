/*
 * storage.h
 *
 * Best-effort detection of the backing storage of a scan target, so oans can
 * pick I/O concurrency that suits the device: spinning disks want few
 * concurrent readers (seeks dominate), SSDs want more, and a multi-device
 * btrfs pool wants roughly one reader per spindle.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */

#ifndef	__STORAGE_H__
#define	__STORAGE_H__

#include <stdbool.h>
#include <stddef.h>

/*
 * Upper bound for any auto-detected worker-thread count. On btrfs the walk
 * plateaus at ~8 threads on metadata b-tree lock contention regardless of the
 * disk, so more just burns cores. Both the io-threads recommendation and the
 * cpu-threads default are capped here; an explicit --io-threads/--cpu-threads
 * overrides it. The csum pool on known non-rotational storage has its own cap,
 * HASH_THREADS_CAP.
 */
#define AUTO_THREADS_CAP	8

/*
 * Upper bound for the auto-detected csum (hashing) pool on known
 * non-rotational storage. Hashers are read-latency bound (about 1.1 CPU used
 * across 8 of them), so more of them deepen the device's I/O queue: a cold
 * bench.py run with walkers held at 8 measured `many` 10.98 s at 8 hashers
 * and 6.28 s at 32, `realistic` 5.62 -> 4.49 s. 32 is the first measured
 * point, not a tuned optimum; a later benchmark is to set it.
 */
#define HASH_THREADS_CAP	32

struct storage_profile {
	/*
	 * True if any backing device is a spinning disk. Conservative: on a
	 * mixed pool one rotational member makes the whole profile rotational,
	 * because the slowest spindle sets the seek-bound ceiling.
	 */
	bool		rotational;
	/* False when we could not read rotational state for any device. */
	bool		rotational_known;
	/* Backing block devices: btrfs pool member count, else 1. */
	unsigned int	num_devices;
};

/*
 * Fill *p for the filesystem containing `path`. Always succeeds in the sense
 * that *p is fully initialised; check p->rotational_known before trusting
 * p->rotational. Returns 0, or a negative errno if `path` could not be
 * inspected at all (p is still zeroed/defaulted in that case).
 */
int storage_detect(const char *path, struct storage_profile *p);

/*
 * Recommend a default --io-threads for this profile and CPU count. Pure, so
 * it is unit-tested directly (tests/unit/test_storage.c). The SSD/unknown
 * path (min(nproc,8)) is the measured one; the HDD and pool constants are conservative estimates,
 * not measured -- see .claude/rules/io-threads.md before changing them.
 */
unsigned int storage_recommend_io_threads(const struct storage_profile *p,
					  unsigned int ncpus);

/*
 * Recommend the csum (hashing) pool size when --io-threads was not given.
 * Pure. Known non-rotational storage gets min(ncpus, HASH_THREADS_CAP), at
 * least 1; rotational or unknown media get exactly
 * storage_recommend_io_threads(), since more readers there are unmeasured.
 */
unsigned int storage_recommend_hash_threads(const struct storage_profile *p,
					    unsigned int ncpus);

/* One-line human summary, e.g. "btrfs pool of 4 devices, rotational (HDD)". */
void storage_describe(const struct storage_profile *p, char *buf, size_t len);

#endif	/* __STORAGE_H__ */
