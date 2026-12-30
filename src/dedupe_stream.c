/*
 * dedupe_stream.c - the streaming producer of the dedupe phase: it loads the
 * batches the workers dedupe (run_dedupe.c), the whole-file groups one after the
 * other, then extents and blocks by generation window.
 *
 * Copyright (C) 2013 SUSE.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * Authors: Mark Fasheh <mfasheh@suse.de>
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>

#include <glib.h>

#include "dbfile.h"
#include "debug.h"
#include "dedupe_io.h"
#include "dedupe_load.h"
#include "filerec.h"
#include "find_dupes.h"
#include "hash-tree.h"
#include "interrupt.h"
#include "progress.h"
#include "run_dedupe.h"
#include "util.h"

#include "dedupe_marks.h"
#include "dedupe_report.h"

#include "dedupe_stream.h"

/*
 * What the functions below share, from stream_duplicates(): the phase they feed
 * and the handle they load on. A batch is about files_per_pass files, a window
 * `stride` generations; `max` is the last one.
 */
struct stream {
	struct dedupe_driver	*dd;
	struct dedupe_phase	*ph;
	struct dbhandle		*db;
	unsigned int		max, files_per_pass, stride;
};

/*
 * The in-memory shared-cache db (no WAL) shares its handle with the dedupe
 * workers, so the producer must serialize its loads against worker writes with
 * dbfile_lock(); the hashfile path loads on a separate WAL read connection that
 * doesn't block the writer, so there these are no-ops.
 */
static void load_lock(const struct stream *s)
{
	if (dbfile_in_memory(s->db))
		dbfile_lock();
}

static void load_unlock(const struct stream *s)
{
	if (dbfile_in_memory(s->db))
		dbfile_unlock();
}

/*
 * Interrupted: load no further batches. Groups already running finish -
 * FIDEDUPERANGE is atomic, and stopping a worker mid-group would buy nothing -
 * while queued ones are skipped and keep their batch from moving the watermark
 * (see dedupe_worker_body()). dedupe_phase_end() reaps in order, so the durable
 * watermarks still name only what is fully processed.
 */
static bool stop_loading(void)
{
	if (!interrupted())
		return false;
	interrupt_report();
	return true;
}

/*
 * A whole-file pass: every group with a new file, once, in the order of
 * (digest, size), in batches of about files_per_pass members.
 *
 * Only its last batch moves the watermark, for all generations at once: a group
 * has its members in any of them. The batches before it say which groups are
 * done, and the next run goes on behind those.
 */
static void stream_file_groups(const struct stream *s,
			       const struct file_pass *fp)
{
	struct dedupe_mark mark = {
		.done = DEDUPE_DONE_GROUPS, .seq_hi = fp->hi,
	};
	struct dbfile_file_pass *pass;
	bool more = true;
	int ret;

	pdedupe_set_activity("loading identical files");
	load_lock(s);
	pass = dbfile_file_pass_begin(s->db, fp, s->files_per_pass);
	load_unlock(s);
	ret = pass ? 0 : -1;
	while (!ret && more && !stop_loading()) {
		struct dedupe_batch *batch;

		dedupe_await_slot(s->ph);	/* bound to 2 batches in flight */
		batch = dedupe_begin_batch(s->ph, true);
		pdedupe_set_activity("loading identical files");
		load_lock(s);
		ret = dedupe_load_same_files(pass, &batch->res, &more);
		load_unlock(s);
		dedupe_push(s->ph, batch);

		mark.any_group = dbfile_file_pass_done(pass, &mark.group);
		if (!ret && !more)
			mark.done = DEDUPE_DONE_FILES;
		dedupe_seal_batch(s->ph, batch, mark);
		interrupt_test_batch_tick();
	}
	load_lock(s);
	dbfile_file_pass_end(pass);
	load_unlock(s);

	if (ret) {
		eprintf("Error loading whole-file duplicates; deduping what was "
			"loaded\n");
		load_failed(s->dd, fp->lo);
	}
}

/*
 * All the whole files. A pass that failed is the last one: the watermark of the
 * next would say that this one is done.
 */
static void stream_whole_files(const struct stream *s)
{
	struct file_pass pass[2];
	unsigned int n = file_passes(&s->dd->start, s->max, pass);

	for (unsigned int i = 0; i < n; i++) {
		if (s->dd->load_failed_any || stop_loading())
			break;
		stream_file_groups(s, &pass[i]);
	}
}

/* Load the extent groups due in one generation window into a batch and submit
 * it. */
static void stream_extent_groups(const struct stream *s,
				 struct dedupe_mark mark,
				 unsigned int seq_lo, unsigned int seq_hi)
{
	unsigned int extents_lo = MAX(seq_lo, s->dd->start.extents);
	struct dedupe_batch *batch;
	int ret;

	if (extents_lo >= seq_hi)
		return;

	batch = dedupe_begin_batch(s->ph, false);
	pdedupe_set_activity("loading duplicate extents");
	load_lock(s);
	ret = dedupe_load_extent_hashes(s->db, &batch->res, extents_lo, seq_hi);
	load_unlock(s);
	if (ret) {
		eprintf("Error loading duplicate extents for generations "
			"(%u, %u]; deduping what was loaded\n", extents_lo,
			seq_hi);
		load_failed(s->dd, extents_lo);
	}

	dedupe_push(s->ph, batch);
	dedupe_seal_batch(s->ph, batch, mark);
}

/*
 * Whether the sink's transaction is still open: after a drain only if its
 * COMMIT failed and SQLite kept it (SQLITE_BUSY).
 */
static bool rows_uncommitted(struct dedupe_driver *dd)
{
	bool open;

	dbfile_lock();
	open = dbfile_group_open(dd->write_db);
	dbfile_unlock();
	return open;
}

/*
 * Load one generation window's duplicate blocks, search them
 * (--dedupe-options=partial) and submit what is found, as the window's last
 * batch. False if the run was interrupted before that batch began.
 *
 * A block onto which the search moves others must stay where it is, and one in
 * a member of a whole-file or extent group does so only once that group is
 * deduped. Hence the drain.
 *
 * It also leaves no transaction open: its last reap comes after every group
 * and commits their rows (free_batch()), and no worker has a group until this
 * batch is pushed. The search threads need that. Each opens its own handle,
 * which writes the config table (dbfile_prepare()): behind an open transaction
 * that fails at once in memory (SQLITE_LOCKED), and with a hashfile it waits
 * out the busy timeout holding dbfile_lock(), which the sink's timer needs to
 * commit. So a window whose rows could not be committed is not searched; that
 * run has failed already, and the next one does the window again.
 */
static bool stream_search_blocks(const struct stream *s,
				 unsigned int seq_lo, unsigned int seq_hi)
{
	struct dedupe_driver *dd = s->dd;
	struct hash_tree dups_tree;
	struct dedupe_batch *batch;
	int ret;

	dedupe_drain(s->ph);
	if (stop_loading())
		return false;
	if (rows_uncommitted(dd)) {
		eprintf("Error: the hashfile did not take the rows of the groups "
			"before; not searching the blocks of generations "
			"(%u, %u]\n", seq_lo, seq_hi);
		load_failed(dd, seq_lo);
		return true;
	}
	batch = dedupe_begin_batch(s->ph, false);
	init_hash_tree(&dups_tree);
	pdedupe_set_activity("loading duplicate blocks");
	load_lock(s);
	ret = dedupe_load_block_hashes(s->db, &dups_tree, seq_lo, seq_hi);
	load_unlock(s);
	if (ret) {
		eprintf("Error loading block hashes for generations "
			"(%u, %u]; partial dedupe may be incomplete\n",
			seq_lo, seq_hi);
		load_failed(dd, seq_lo);
	} else if (find_additional_dedupe(&dups_tree, &batch->res, seq_lo)) {
		eprintf("Error searching the blocks of generations "
			"(%u, %u]; deduping what was found\n",
			seq_lo, seq_hi);
		load_failed(dd, seq_lo);
	}
	free_hash_tree(&dups_tree);
	dedupe_push(s->ph, batch);

	/*
	 * A file with a duplicate block that the search matched to nothing is
	 * in no group, so no batch holds it, and the filerecs would pile up for
	 * the whole run. Every filerec this batch references holds its ref now
	 * that it is pushed.
	 */
	filerec_free_unreferenced();
	dedupe_seal_batch(s->ph, batch, (struct dedupe_mark){
		.done = DEDUPE_DONE_WINDOWS, .seq_hi = seq_hi,
	});
	return true;
}

/*
 * DUPEREMOVE_SCAN_STATS for the dedupe phase: where its write lock went. The
 * lock counters are process-wide, so the phase's share is what they moved
 * between dedupe_stats_begin() and dedupe_stats_end(); holds are timed only in
 * between (dbfile_lock_timing()).
 */
struct dedupe_stats {
	uint64_t			wall_ns;
	uint64_t			acquisitions, contended, wait_ns;
	struct dbfile_lock_holds	holds;	/* count and total_ns */
	/* The sink's (struct dedupe_sink_hashfile). */
	uint64_t			groups, commits, commit_ns, aged;
};

static void dedupe_stats_begin(struct dedupe_stats *st, bool on)
{
	if (!on)
		return;
	dbfile_get_lock_stats(&st->acquisitions, &st->contended, &st->wait_ns);
	dbfile_get_lock_holds(&st->holds);
	dbfile_lock_timing(true);
	st->wall_ns = mono_ns();
}

static void dedupe_stats_end(struct dedupe_stats *st,
			     const struct dedupe_sink_hashfile *hs, bool on)
{
	uint64_t total, contended, wait_ns;
	struct dbfile_lock_holds h;

	if (!on)
		return;
	st->wall_ns = mono_ns() - st->wall_ns;
	dbfile_lock_timing(false);
	dbfile_get_lock_stats(&total, &contended, &wait_ns);
	dbfile_get_lock_holds(&h);
	st->acquisitions = total - st->acquisitions;
	st->contended = contended - st->contended;
	st->wait_ns = wait_ns - st->wait_ns;
	st->holds.count = h.count - st->holds.count;
	st->holds.total_ns = h.total_ns - st->holds.total_ns;
	st->groups = hs->groups;
	st->commits = hs->commits;
	st->commit_ns = hs->commit_ns;
	st->aged = hs->aged;
}

static void dedupe_stats_print(const struct dedupe_stats *st)
{
	eprintf("scan-stats: dedupe wall=%.3fs groups=%" PRIu64 " commits=%"
		PRIu64 " (%.3fs, %" PRIu64 " by age); write-lock acquisitions=%"
		PRIu64 " contended=%" PRIu64 " lock-wait=%.3fs holds=%" PRIu64
		" held=%.3fs\n",
		st->wall_ns / 1e9, st->groups, st->commits,
		st->commit_ns / 1e9, st->aged, st->acquisitions, st->contended,
		st->wait_ns / 1e9, st->holds.count, st->holds.total_ns / 1e9);
}

/* The extent and block passes, by window of generations. */
static void stream_windows(const struct stream *s)
{
	const struct pass_starts *start = &s->dd->start;
	const unsigned int first = first_window(start);
	unsigned int lo, hi = first;
	int more;

	for (;;) {
		struct dedupe_mark mark = { .done = DEDUPE_DONE_WINDOWS };
		unsigned int blocks_lo;
		bool search;

		load_lock(s);
		more = next_window(s->db, s->max, s->stride, &lo, &hi);
		load_unlock(s);
		if (more <= 0 || stop_loading())
			break;

		dedupe_await_slot(s->ph);	/* bound to 2 batches in flight */

		/*
		 * Partial mode gives up the overlap of two windows, and of the
		 * whole-file pass and the first: the block search moves blocks
		 * onto others, which no group before may move away meanwhile.
		 *
		 * A drain has to come before the batch it makes room for is
		 * begun: reaping drops the refs that keep filerecs alive, and a
		 * batch takes its own refs only once its loaded groups are
		 * pushed. Draining between a batch's load and its push - where
		 * this used to sit - freed a filerec that the groups just
		 * loaded still pointed at (a cross-window anchor is the same
		 * filerec in both windows), and push_results() then
		 * dereferenced it: issue #227.
		 */
		if (start->blocks != PASS_LEFT_OUT)
			dedupe_drain(s->ph);

		pdedupe_set_batch((lo - first) / s->stride + 1);
		/* The window is done with its last batch. */
		blocks_lo = MAX(lo, start->blocks);
		search = blocks_lo < hi;
		mark.seq_hi = search ? lo : hi;
		stream_extent_groups(s, mark, lo, hi);

		if (search && !stream_search_blocks(s, blocks_lo, hi))
			break;
		interrupt_test_batch_tick();
	}
	if (more < 0)
		load_failed(s->dd, lo);
}

/*
 * Streaming dedupe: one persistent pool for the whole phase; the main thread is
 * a bounded producer that loads batch i+1 while batch i dedupes (at most two
 * batches in flight), so the pool never drains between batches or between the
 * whole-file and extent passes. The watermarks advance as batches complete, in
 * the order they were sealed (see dedupe_advance_seq), preserving the Ctrl+C
 * invariant.
 *
 * All of the whole files come first, then extents and blocks by generation.
 */
int stream_duplicates(struct dedupe_driver *dd,
		      const struct options *cfg, struct dbhandle *db,
		      unsigned int max, unsigned int files_per_pass,
		      unsigned int stride, struct dedupe_report *report)
{
	struct dedupe_phase phase = {0};
	const struct stream s = {
		.dd = dd, .ph = &phase,
		.db = cfg->hashfile ? dbfile_open_handle(cfg->hashfile) : db,
		.max = max, .files_per_pass = files_per_pass, .stride = stride,
	};
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops sink;
	struct dedupe_stats stats = {0};

	/*
	 * Nothing is deduped without it, so the run fails (#284); and the
	 * progress block process_duplicates() started is ended here, since the
	 * dedupe phase that would end it never begins (#286).
	 */
	if (!s.db) {
		eprintf("Unable to open a read handle for the dedupe phase\n");
		pdedupe_end();
		return -1;
	}

	dd->write_db = db;
	/* The workers' writes go to the run's handle; the phase reads it. */
	sink = dedupe_sink_hashfile(&hs, db);
	hs.keep = &dd->away;
	dd->sink = &hs;
	dedupe_stats_begin(&stats, cfg->scan_stats);
	dedupe_phase_begin(&phase, dedupe_advance_seq, dd, &dedupe_io_sys,
			   &sink, cfg->dedupe_threads);

	stream_whole_files(&s);
	stream_windows(&s);

	*report = dedupe_phase_end(&phase);
	/* On an error the next run gets to them too (dedupe_advance_seq()). */
	if (dedupe_sink_hashfile_retries(&hs) &&
	    dedupe_sink_hashfile_requeue(&hs, cfg->batch_size,
					 &dd->config))
		hs.failed = true;
	dedupe_sink_hashfile_end(&hs);
	dd->sink = NULL;
	dedupe_stats_end(&stats, &hs, cfg->scan_stats);
	dedupe_report_print(report, &dd->scanned, elapsed_seconds());
	if (cfg->scan_stats)
		dedupe_stats_print(&stats);

	if (s.db != db)
		dbfile_close_handle(s.db);
	if (hs.failed)
		eprintf("Error: a write to the hashfile failed while "
			"deduplicating. What was deduplicated stays so; the "
			"next run checks these files again.\n");
	/* Written after the last window: the next run does not come by again. */
	else if (hs.holes_failed)
		eprintf("Error: could not write to the hashfile which files "
			"have holes now. What was deduplicated stays so, but a "
			"later run may choose a less compact copy to keep.\n");
	/* A database error is a failed run (#288). */
	return dd->load_failed_any || hs.failed || hs.holes_failed ? -1 : 0;
}
