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
 * Upper bound for the io-threads recommendation (the dedupe pool, and the
 * walkers and hashers off known non-rotational storage) and the search-threads
 * default; an explicit thread option overrides it. The walkers and the csum
 * pool on known non-rotational storage have their own counts,
 * WALK_THREADS_CAP and HASH_THREADS_CAP.
 */
#define AUTO_THREADS_CAP	8

/*
 * The auto-detected walker count on known non-rotational storage, on any
 * number of cores. A first scan is bound by the csum pool, flat from 4 to 32
 * walkers; a rerun with an up-to-date hashfile is bound by the walk, whose
 * walkers mostly wait on cold metadata reads. 8 -> 16 cut cold reruns of real
 * trees by 10-54% (most on 4 cores), 32 bought little more. The numbers are
 * in .claude/rules/scan-walk.md.
 */
#define WALK_THREADS_CAP	16

/*
 * The auto-detected csum (hashing) pool on known non-rotational storage, on
 * any number of cores. Hashers are read-latency bound (about 1.1 CPU used
 * across 8 of them), so more of them deepen the device's I/O queue. Swept
 * 8..48 on NVMe: gains flatten at 24-32, 48 is no better, and limited to 4
 * or 8 cores 32 hashers still beat one per core by 36-68%. The numbers are in
 * .claude/rules/io-threads.md.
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
 * Recommend the dedupe pool size (--dedupe-threads), and the walkers' and
 * hashers' off known non-rotational storage, for this profile and CPU count.
 * Pure, so it is unit-tested directly (tests/unit/test_storage.c). The
 * SSD/unknown path (min(nproc,8)) is the measured one; the HDD and pool
 * constants are conservative estimates, not measured -- see
 * .claude/rules/io-threads.md before changing them.
 */
unsigned int storage_recommend_io_threads(const struct storage_profile *p,
					  unsigned int ncpus);

/*
 * Recommend the csum (hashing) pool size when neither --hash-threads nor
 * --io-threads was given.
 * Pure. Known non-rotational storage gets HASH_THREADS_CAP whatever ncpus is;
 * rotational or unknown media get exactly storage_recommend_io_threads(),
 * since more readers there are unmeasured.
 */
unsigned int storage_recommend_hash_threads(const struct storage_profile *p,
					    unsigned int ncpus);

/*
 * Recommend the walker count when neither --walk-threads nor --io-threads was
 * given. Pure. Known non-rotational storage gets WALK_THREADS_CAP whatever
 * ncpus is; rotational or unknown media get exactly
 * storage_recommend_io_threads(), since more walkers there are unmeasured.
 */
unsigned int storage_recommend_walk_threads(const struct storage_profile *p,
					    unsigned int ncpus);

/* One-line human summary, e.g. "btrfs pool of 4 devices, rotational (HDD)". */
void storage_describe(const struct storage_profile *p, char *buf, size_t len);

#endif	/* __STORAGE_H__ */
