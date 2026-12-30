/*
 * dedupe_state.h - what the run's scan and dedupe phases keep between them:
 * struct dedupe_driver. A header of its own, because the four sources that work
 * on it use each other in one direction only.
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

#ifndef	OANS_DEDUPE_STATE_H
#define	OANS_DEDUPE_STATE_H

#include <limits.h>
#include <stdbool.h>

#include "dbfile.h"
#include "prune.h"
#include "scan_stats.h"

struct dedupe_sink_hashfile;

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
 * config the run writes back, and the dedupe watermark's bookkeeping. Only
 * scan_phase.c, dedupe_marks.c, dedupe_stream.c and dedupe_driver.c touch the
 * fields; main() has the replay fill `away`, reads and frees it.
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

#endif	/* OANS_DEDUPE_STATE_H */
