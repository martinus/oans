/*
 * opt.h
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

#ifndef	__OPT_H__
#define	__OPT_H__

#include <stdbool.h>
#include <stdint.h>

/*
 * The run's configuration: what the command line asked for (cli_parse()),
 * amended by a replay of the hashfile's stored scan config and by the storage
 * defaults, then frozen. The front end alone sees it (`make lint-arch`: opt is
 * a front-layer module); every layer below gets its own slice of it as an
 * argument - filescan_params, search_params, dedupe_phase_begin()'s thread
 * count, a hashfile handle's inmem flag.
 */
struct options {
	int run_dedupe;
	bool recurse_dirs : 1;
	/*
	 * Worker-thread counts, one per pool, each 0 (== auto) until
	 * apply_storage_defaults() resolves it once the roots are known
	 * (resolve_thread_defaults(), cli.c): a pool's own option, else the
	 * --io-threads shorthand (walk, hash, dedupe), else the storage's pick.
	 * After that every pool field is non-zero. io_threads is the shorthand
	 * as given (0: not given); nothing reads it after the resolve.
	 */
	unsigned int io_threads;	/* --io-threads: walk + hash + dedupe */
	unsigned int walk_threads;	/* --walk-threads: directory walkers */
	unsigned int hash_threads;	/* --hash-threads: csum pool */
	unsigned int dedupe_threads;	/* --dedupe-threads: FIDEDUPERANGE pool */
	unsigned int search_threads;	/* --search-threads, --cpu-threads */
	bool skip_zeroes : 1;
	/*
	 * Keep read-only btrfs subvolumes (snapshots) out of the scan. Off by
	 * default: the kernel deduplicates *into* a read-only subvolume quite
	 * happily, so snapshots are ordinary dedupe material and a backup target
	 * made of them is a workload oans exists to serve (#182). Worth turning
	 * on where snapshots are near-copies of the live subvolume already
	 * sharing its extents - a snapper/Timeshift desktop - since there the
	 * read and hash of every file in every snapshot buys nothing and the
	 * cost scales with snapshot count.
	 */
	bool skip_readonly_subvols : 1;
	bool only_whole_files : 1;
	bool do_block_hash : 1;
	bool dedupe_same_file : 1;
	bool blocksize_given : 1;	/* -b, which sets `blocksize` */
	unsigned int batch_size;
	char *hashfile;
	uint64_t min_filesize;	/* skip regular files smaller than this */
	uint64_t max_filesize;	/* skip regular files larger than this; 0 = no limit */
	bool progress_json : 1;	/* stream JSONL progress to stderr, no ANSI UI */
	/*
	 * From the environment, which cli_parse() alone reads (`make
	 * lint-arch`), in every build: not test hooks (test_hooks.h).
	 */
	bool scan_stats : 1;	 /* DUPEREMOVE_SCAN_STATS: contention counters */
	bool no_layout_copy : 1; /* DUPEREMOVE_NO_LAYOUT_COPY: hash every file */
};

#endif	/* __OPT_H__ */
