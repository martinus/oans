/*
 * dedupe_driver.h - the run's two phases: the scan of the roots, and the
 * dedupe (or, without -d, the report) of what it found.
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

#ifndef	OANS_DEDUPE_DRIVER_H
#define	OANS_DEDUPE_DRIVER_H

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>

#include "dbfile.h"
#include "file_scan.h"
#include "opt.h"
#include "prune.h"
#include "run_dedupe.h"

/*
 * Where each dedupe pass of this run starts: above its own watermark. A run
 * that leaves a pass out (another --dedupe-options) leaves that pass's
 * watermark behind. With one for all of them, the files it went past were
 * never compared by their extents or blocks, though the hashfile had the
 * hashes.
 */
#define PASS_LEFT_OUT	UINT_MAX	/* above every generation: never due */
struct pass_starts {
	unsigned int	files, extents, blocks;
	/* The whole-file pass of an earlier run, which this one finishes. */
	struct dbfile_unfinished unfinished;
};

/*
 * What the run's two phases keep between them, owned by main(): the hashfile's
 * config the run writes back, and the dedupe watermark's bookkeeping. Only the
 * functions below touch the fields.
 */
struct dedupe_driver {
	/*
	 * The hashfile's config, which the run writes back: the locked
	 * filesystem after the scan, and the dedupe watermarks (dedupe_seq:
	 * generations at or below it are deduped; extent_seq and block_seq for
	 * those two passes; and the place of a whole-file pass that is not
	 * finished) as batches finish.
	 */
	struct dbfile_config	config;
	/* Taken from the config before the dedupe phase, which moves that. */
	struct pass_starts	start;
	/* Whether the next run can know how far a whole-file pass came: not in
	 * memory, nor in a file an older oans would work on. */
	bool			keeps_place;
	/*
	 * The run's handle, which the watermark is written to. The streaming
	 * dedupe producer loads on a separate read connection, so its per-batch
	 * loads don't share a sqlite handle with the workers writing on this
	 * one. In WAL (hashfile) mode readers don't block the writer; the
	 * in-memory shared-cache db has no WAL, so there the producer reuses
	 * this handle and serializes loads with dbfile_lock() (worker writes
	 * take the same lock).
	 */
	struct dbhandle		*write_db;
	/*
	 * The lowest generation bound a failed load left undone, when one did:
	 * where its window began, or the whole-file pass. A batch whose loader
	 * stopped partway still reaps, and moving a watermark past it would
	 * leave its groups unloaded until their files change (#288): extents
	 * and blocks stop here, a failed whole-file pass moves nothing, and the
	 * next run loads that again. Producer thread only, like the
	 * watermark callback. A flag beside the value, because on a first scan
	 * the bound is generation 0.
	 */
	bool			load_failed_any;
	unsigned int		load_failed_at;
	/*
	 * The stored roots a replay found away (scan_config.h). The prune keeps
	 * their rows, and the dedupe phase gives a copy there to the next run
	 * to try again.
	 */
	struct prune_keep	away;
	/*
	 * The dedupe phase's hashfile sink, NULL outside the phase:
	 * dedupe_advance_seq() asks it for files to try again next run. Its
	 * `failed` also covers the watermark's own write, and holds the
	 * watermark where it is.
	 */
	struct dedupe_sink_hashfile *sink;
	/* What the scan covered, latched at its end for the dedupe summary. */
	struct scan_totals	scanned;
};

/*
 * Start `dd` with the hashfile's config (the run's handle's), before the run:
 * the scan and the dedupe phase write it back, and the dedupe watermark starts
 * from it. Answers dbfile_get_config()'s status.
 */
int dedupe_driver_load_config(struct dedupe_driver *dd, struct dbhandle *db);

/*
 * Scan the roots (or, with stdin_list, the paths on stdin) into the hashfile,
 * with `fs` as the scan's state; what it keeps for the prune stays there for
 * process_duplicates() (filescan_release() frees it). *files_scanned and
 * skips[SCAN_SKIP__COUNT] are latched from the scan's counters before they are
 * reused; either may be NULL. dd->scanned gets the scan's totals. Answers 0
 * or nonzero.
 */
int scan_files(struct dedupe_driver *dd, struct filescan *fs,
	       const struct options *cfg,
	       bool stdin_list, char **roots, int nroots, struct dbhandle *db,
	       uint64_t *files_scanned, uint64_t *skips);

/*
 * After the scan: prune deleted files, build the search indexes, then dedupe
 * (-d) or print the duplicates: first the identical files, then what the others
 * have in common, a window of generations at a time. A run
 * that would print none of it (-q without -d or -v) stops after the prune. *report
 * is filled only when the dedupe phase ran. Answers 0, or -1 when a load or a
 * write of the dedupe phase failed.
 */
int process_duplicates(struct dedupe_driver *dd, struct filescan *fs,
		       const struct options *cfg, struct dbhandle *db,
		       struct dedupe_report *report);

#endif	/* OANS_DEDUPE_DRIVER_H */
