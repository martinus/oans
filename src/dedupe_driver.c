/*
 * dedupe_driver.c - the run's two phases: the scan of the roots, and the
 * dedupe (or, without -d, the report) of what it found: the whole-file groups
 * one after the other, then extents and blocks by generation window.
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
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <glib.h>

#include "csum.h"
#include "dbfile.h"
#include "debug.h"
#include "dedupe_io.h"
#include "dedupe_load.h"
#include "exclude.h"
#include "file_scan.h"
#include "filerec.h"
#include "find_dupes.h"
#include "fs_lock.h"
#include "hash-tree.h"
#include "interrupt.h"
#include "progress.h"
#include "prune.h"
#include "results-tree.h"
#include "run_dedupe.h"
#include "scan_stats.h"
#include "term.h"
#include "test_hooks.h"
#include "util.h"

#include "cli.h"
#include "dedupe_report.h"
#include "hashfile_admin.h"
#include "report.h"

#include "dedupe_driver.h"

/*
 * Read the hashfile's config into the copy the run writes back, so the dedupe
 * watermark starts where the last run left it.
 */
int dedupe_driver_load_config(struct dedupe_driver *dd, struct dbhandle *db)
{
	*dd = (struct dedupe_driver){0};
	return dbfile_get_config(db, &dd->config);
}

static int add_one_stdin_file(char *path, void *arg)
{
	if (scan_file(arg, path)) {
		declare_display_path(disp, path);

		eprintf("Error: cannot add %s into the lookup list\n",
			disp);
		return 1;
	}
	return 0;
}

static int add_files_from_stdin(struct filescan *fs)
{
	return for_each_stdin_line(add_one_stdin_file, fs);
}

static int scan_files_from_cmdline(struct filescan *fs, int numfiles,
				   char **files)
{
	int i;

	for (i = 0; i < numfiles; i++) {
		char *name = files[i];

		if (scan_file(fs, name)) {
			/* escape-ok: a command-line argument, typed by whoever runs oans. */
			eprintf("Error: cannot scan %s\n", name);
			return 1;
		}
	}

	return 0;
}

/*
 * Hand what the scan freed back to the system. The file queue, the seen-inode
 * set and the csum workers' buffers are gone once filescan_free() returns, but
 * glibc keeps their pages in its arenas, so the report or the dedupe phase
 * ran at the scan's high-water mark: 5.4M-file warm rerun, the report at
 * ~280 MB, ~130 MB after a trim of 12-15 ms (#413).
 */
static void release_scan_memory(void)
{
#ifdef __GLIBC__
	malloc_trim(0);
#endif
}

/*
 * The run's file count: what was queued for hashing, or, for a scan cut short,
 * the files that got their hashes, read or copied.
 */
static uint64_t files_done(uint64_t queued, const struct scan_totals *scan,
			   const struct layout_copy_stats *copied,
			   bool cut_short)
{
	return cut_short ? scan->hashed_files + copied->files : queued;
}

int scan_files(struct dedupe_driver *dd, struct filescan *fs,
	       const struct options *cfg,
	       bool stdin_list, char **roots, int nroots, struct dbhandle *db,
	       uint64_t *files_scanned, uint64_t *skips)
{
	int ret;
	struct filescan_params params = config_scan_params(cfg);
	/* Run the progress thread whenever there's an output to feed - the live
	 * display (unless -q) or the JSON stream. The run/join calls must gate on
	 * the same thing, so decide once. */
	bool want_progress = !quiet || cfg->progress_json;

	if (filescan_init(fs, &params, dbfile_config_top_seq(&dd->config)))
		return 1;
	/* A hashfile stays on the filesystem it was written on. Pinned before
	 * any root, so the UUID stored back below is it even when none locks. */
	fs_lock_pin(&fs->lock, dd->config.fs_uuid);
	filescan_walk_begin(fs);
	if (want_progress)
		pscan_run();

	/* Seed the walk with the roots (this only queues them). */
	if (stdin_list)
		ret = add_files_from_stdin(fs);
	else
		ret = scan_files_from_cmdline(fs, nroots, roots);

	/* Run the parallel walk + scan over everything seeded above. */
	if (!ret)
		ret = filescan_walk_run(fs, db);
	if (filescan_batch_lost(fs))
		ret = 1;

	/*
	 * Nothing could be locked onto a usable filesystem, so the walk saw no
	 * files. Fail loudly rather than printing a misleading "Nothing to
	 * deduplicate" and exiting 0. The most common cause is XFS on a kernel
	 * older than 6.4 scanned without root (its UUID needs libblkid).
	 */
	if (!ret && fs_lock_seed_failed(filescan_fs_lock(fs))) {
		eprintf("Error: none of the given paths are on a filesystem oans "
			"can deduplicate. It needs FIDEDUPERANGE, which btrfs "
			"and XFS provide; for XFS on a kernel older than 6.4, "
			"run oans as root.\n");
		ret = 1;
	}

	/*
	 * The walk ended without establishing that this filesystem supports
	 * FIDEDUPERANGE. Nothing was proved, so say so rather than exiting 0 on
	 * a filesystem that may well be unusable.
	 */
	if (!ret && fs_lock_report_unusable(filescan_fs_lock(fs)))
		ret = 1;

	/* Only once the walk actually ran: after a failure every pattern would
	 * trivially have "matched nothing" and would bury the real error. */
	if (!ret)
		filescan_report_excludes();

	pscan_finish_listing();
	filescan_free(fs);
	release_scan_memory();
	/* The csum workers write until filescan_free() has drained them (#274). */
	if (filescan_batch_lost(fs))
		ret = 1;
	if (want_progress) {
		/*
		 * A live dedupe phase (the only one that keeps drawing the block)
		 * runs when deduping on an interactive, non-verbose tty. Tell the
		 * scan to leave its worker block in place for it; otherwise (incl.
		 * JSON mode) the area is wiped clean.
		 *
		 * An interrupted run has no dedupe phase to hand the block to
		 * (process_duplicates returns before pdedupe_begin), so it must be
		 * wiped here or the worker rows are stranded on screen - the #179
		 * failure, which is what "a live block" and "a live printer" being
		 * different things keeps producing. So must one that could use
		 * none of its roots, which run() ends after the scan.
		 */
		bool dedupe_live = cfg->run_dedupe && !verbose &&
				   !cfg->progress_json && !interrupted() &&
				   !ret && isatty(STDOUT_FILENO) &&
				   !fs_lock_none_usable(filescan_fs_lock(fs));

		pscan_join(dedupe_live);
	}

	/* What the dedupe summary's first rows say the scan covered. */
	filescan_get_totals(filescan_stats(fs), &dd->scanned);

	/*
	 * Latch the per-run file count here, while the scan owns the progress
	 * counters: the dedupe phase reuses them, so a later read would be 0.
	 */
	if (files_scanned) {
		struct layout_copy_stats copied = filescan_layout_copied(fs);

		*files_scanned = files_done(pscan_files_scanned(), &dd->scanned,
					    &copied, ret || interrupted());
	}

	/*
	 * Same latch point, same reason (#145): read the walk's skip counters
	 * here, while the scan still owns them.
	 */
	if (skips)
		filescan_get_skips(filescan_stats(fs), skips);

	report_scan_stats(fs, cfg->scan_stats);

	if (ret)
		return ret;

	/*
	 * Note: the find-dupes indexes are built later, in process_duplicates(),
	 * so the (deferred, potentially slow) build happens under the live dedupe
	 * block rather than during a frozen gap after hashing.
	 *
	 * Sync the locked filesystem informations in the hashfile
	 */
	uuid_copy(dd->config.fs_uuid, fs_lock_get(filescan_fs_lock(fs))->uuid);
	ret = dbfile_sync_config(db, &dd->config);
	if (ret)
		return ret;

	return 0;
}

/*
 * Whether the run looks for duplicates at all. With -d it dedupes them; without,
 * it only prints them, and -q without -v prints nothing of the report: not the
 * groups (print_dupes_table()), not the -v load lines, not the search's notice
 * (find_additional_dedupe()). The report fills no counter, no run_history row
 * and no --progress=json record either (those come from the dedupe phase), so
 * such a run would load every group only to drop it: 0.7 s of a 1.2 s warm
 * rescan of 223k files.
 */
static bool finds_duplicates(const struct options *cfg)
{
	return cfg->run_dedupe || !quiet || verbose;
}

static struct pass_starts pass_starts(const struct dbfile_config *c,
				      const struct options *cfg)
{
	return (struct pass_starts){
		.files = c->dedupe_seq,
		.extents = cfg->only_whole_files ? PASS_LEFT_OUT :
						   c->extent_seq,
		.blocks = cfg->do_block_hash ? c->block_seq : PASS_LEFT_OUT,
		.unfinished = c->unfinished,
	};
}

/* A pass over the whole-file groups behind `after`, for generations (lo, hi]. */
struct file_pass {
	unsigned int		lo, hi;
	struct file_group_key	after;
};

/*
 * The whole-file passes of a run up to generation `max`, how many: the rest of
 * the one an earlier run was stopped in, and one over all groups for the files
 * scanned since. They cannot be one. A group before the place has had the older
 * files, which are new behind it; and if a file scanned since is elected as its
 * target, the older ones move onto that, also those the stopped run was done
 * with (#272), so for the second pass they have to be old.
 */
static unsigned int file_passes(const struct pass_starts *s, unsigned int max,
				struct file_pass pass[2])
{
	unsigned int n = 0, lo = s->files;

	if (s->unfinished.hi) {
		pass[n++] = (struct file_pass){
			.lo = lo, .hi = s->unfinished.hi,
			.after = s->unfinished.last,
		};
		lo = s->unfinished.hi;
	}
	if (lo < max)
		pass[n++] = (struct file_pass){ .lo = lo, .hi = max };
	return n;
}

/* Where the generation windows start: the whole files have none. */
static unsigned int first_window(const struct pass_starts *s)
{
	return MIN(s->extents, s->blocks);
}

/*
 * Report-only path (no -d): print the whole-file groups of a pass, a chunk of
 * about max_files at a time. The dedupe path is stream_file_groups(). After a
 * failure it still prints what it has; -1 then, and stderr says that the list
 * is incomplete.
 */
static int report_file_groups(struct dbhandle *db, const struct file_pass *fp,
			      unsigned int max_files)
{
	struct dbfile_file_pass *pass;
	bool more = true;
	int ret;

	vprintf("Loading identical files...\n");
	pass = dbfile_file_pass_begin(db, fp->lo, fp->hi, &fp->after, max_files);
	ret = pass ? 0 : -1;
	while (!ret && more && !interrupted()) {
		struct results_tree res;

		/* Report path is sequential: drop the last chunk's filerecs. */
		free_all_filerecs();
		init_results_tree(&res);
		ret = dedupe_load_same_files(pass, &res, &more);
		print_dupes_table(&res, true);
		free_results_tree(&res);
	}
	dbfile_file_pass_end(pass);
	if (ret)
		eprintf("Error looking for identical files; the list is "
			"incomplete\n");
	return ret ? -1 : 0;
}

/* All that are not deduped yet, up to generation `max`. */
static int report_whole_files(struct dbhandle *db, const struct pass_starts *start,
			      unsigned int max, unsigned int max_files)
{
	struct file_pass pass[2];
	unsigned int n = file_passes(start, max, pass);
	int ret = 0;

	for (unsigned int i = 0; i < n; i++)
		if (report_file_groups(db, &pass[i], max_files))
			ret = -1;
	return ret;
}

/* The same for the extent groups, and in partial mode the blocks, of
 * generations (seq_lo, seq_hi], each pass from its own start on. */
static int report_window(struct dbhandle *db, unsigned int seq_lo,
			 unsigned int seq_hi, const struct pass_starts *start)
{
	unsigned int extents_lo = MAX(seq_lo, start->extents);
	unsigned int blocks_lo = MAX(seq_lo, start->blocks);
	bool failed = false;
	struct results_tree res;
	struct hash_tree dups_tree;

	free_all_filerecs();
	init_results_tree(&res);
	init_hash_tree(&dups_tree);

	vprintf("Loading duplicated hashes...\n");
	if (extents_lo < seq_hi)
		failed = dedupe_load_extent_hashes(db, &res, extents_lo, seq_hi);
	vprintf("Found %llu identical extents\n", res.num_extents);
	if (blocks_lo < seq_hi) {
		if (dedupe_load_block_hashes(db, &dups_tree, blocks_lo, seq_hi))
			failed = true;
		else
			failed |= find_additional_dedupe(&dups_tree, &res,
							 blocks_lo);
	}

	print_dupes_table(&res, false);
	free_results_tree(&res);
	free_hash_tree(&dups_tree);

	if (failed)
		eprintf("Error looking for the duplicates of generations "
			"(%u, %u]; the list is incomplete\n", seq_lo, seq_hi);
	return failed ? -1 : 0;
}

static bool raise_seq(unsigned int *seq, unsigned int to)
{
	if (to <= *seq)
		return false;
	*seq = to;
	return true;
}

/*
 * A batch of a whole-file pass is done. The last one takes the watermark to the
 * pass's last generation. After any other the pass is unfinished, and the next
 * run begins behind the last group done, if it can be told.
 */
static bool move_file_pass(const struct dedupe_driver *dd,
			   struct dbfile_config *c,
			   const struct dedupe_mark *mark)
{
	if (raise_seq(&c->dedupe_seq, mark->seq_hi)) {
		c->unfinished = (struct dbfile_unfinished){0};
		return true;
	}
	if (!dd->keeps_place || !mark->any_group)
		return false;
	c->unfinished = (struct dbfile_unfinished){
		.hi = mark->pass_hi, .last = mark->group,
	};
	return true;
}

/*
 * Reaped-batch callback (producer thread): advance the durable watermarks once
 * a batch and all earlier ones are done. A whole-file pass moves its own and
 * its place, the generation windows those of extents and blocks (the ones this
 * run does), and never past a load that failed.
 *
 * dedupe_seq has to stay the highest of the three (struct dbfile_config): the
 * whole-file pass goes first, and one that failed holds the windows' marks at
 * where it started too (load_failed_at).
 *
 * Serialized against worker writes on the shared write handle via
 * dbfile_lock(). The reap committed the batch's rows just before (the sink's
 * flush); a worker of a later batch may have opened the sink's transaction
 * again since, and then this write commits with that transaction: later, never
 * before the rows it covers.
 *
 * Nor does it move once a write of this phase failed: which groups' rows that
 * took is not known here, so the next run does every group again from where
 * watermark and place stood, and finds shared what is.
 *
 * Once a file has to be tried again by the next run, the stored watermark and
 * place stay where they are until the phase's end stores all of it
 * (stream_duplicates()): moved past that file's generation or its group, a run
 * killed before its end, or one that cannot store them, would forget it, where
 * now the next one goes over what is since and finds it shared.
 */
static void dedupe_advance_seq(void *ctx, const struct dedupe_mark *mark)
{
	struct dedupe_driver *dd = ctx;
	struct dbfile_config moved = dd->config;
	unsigned int seq_hi = mark->seq_hi;
	bool in_memory, moves = false;

	if (mark->pass == DEDUPE_PASS_FILES) {
		moves = move_file_pass(dd, &moved, mark);
	} else {
		if (dd->load_failed_any && seq_hi > dd->load_failed_at)
			seq_hi = dd->load_failed_at;
		if (dd->start.extents != PASS_LEFT_OUT)
			moves |= raise_seq(&moved.extent_seq, seq_hi);
		if (dd->start.blocks != PASS_LEFT_OUT)
			moves |= raise_seq(&moved.block_seq, seq_hi);
	}
	if (!moves)
		return;
	in_memory = dedupe_sink_hashfile_retries(dd->sink);
	dbfile_lock();
	if (!dd->sink->failed) {
		moved.blocksize = blocksize;
		if (!in_memory && dbfile_sync_config(dd->write_db, &moved))
			dd->sink->failed = true;
		else
			dd->config = moved;
	}
	dbfile_unlock();
}

/*
 * The in-memory shared-cache db (no WAL) shares its handle with the dedupe
 * workers, so the producer must serialize its loads against worker writes with
 * dbfile_lock(); the hashfile path loads on a separate WAL read connection that
 * doesn't block the writer, so there these are no-ops.
 */
static void load_lock(bool inmem)   { if (inmem) dbfile_lock(); }
static void load_unlock(bool inmem) { if (inmem) dbfile_unlock(); }

static void load_failed(struct dedupe_driver *dd, unsigned int seq_lo)
{
	if (!dd->load_failed_any || seq_lo < dd->load_failed_at)
		dd->load_failed_at = seq_lo;
	dd->load_failed_any = true;
}

/*
 * A whole-file pass: every group with a new file, once, in the order of
 * (digest, size), in batches of about max_files members. 0, 1 if the run was
 * interrupted before it was done, or -1 when a load failed.
 *
 * Only its last batch moves the watermark, for all generations at once: a group
 * has its members in any of them. The batches before it say which groups are
 * done, and the next run goes on behind those.
 */
static int stream_file_groups(struct dedupe_driver *dd,
			      struct dbhandle *pdb, bool inmem,
			      struct dedupe_phase *ph,
			      const struct file_pass *fp, unsigned int max_files)
{
	struct dedupe_mark mark = {
		.pass = DEDUPE_PASS_FILES, .seq_hi = fp->lo, .pass_hi = fp->hi,
	};
	struct dbfile_file_pass *pass;
	bool more = true, stopped = false;
	int ret;

	pdedupe_set_activity("loading identical files");
	load_lock(inmem);
	pass = dbfile_file_pass_begin(pdb, fp->lo, fp->hi, &fp->after, max_files);
	load_unlock(inmem);
	ret = pass ? 0 : -1;
	while (!ret && more) {
		struct dedupe_batch *batch;

		stopped = interrupted();
		if (stopped)
			break;

		dedupe_await_slot(ph);		/* bound to 2 batches in flight */
		batch = dedupe_begin_batch(ph, mark);
		pdedupe_set_activity("loading identical files");
		load_lock(inmem);
		ret = dedupe_load_same_files(pass, dedupe_batch_files(batch),
					     &more);
		load_unlock(inmem);
		dedupe_push(ph, batch, true);

		mark.any_group = dbfile_file_pass_done(pass, &mark.group);
		if (!ret && !more)
			mark.seq_hi = fp->hi;
		dedupe_batch_set_mark(batch, mark);
		dedupe_seal_batch(ph, batch);
		interrupt_test_batch_tick();
	}
	load_lock(inmem);
	dbfile_file_pass_end(pass);
	load_unlock(inmem);

	if (ret) {
		eprintf("Error loading whole-file duplicates; deduping what was "
			"loaded\n");
		load_failed(dd, fp->lo);
		return -1;
	}
	if (stopped)
		interrupt_report();
	return stopped;
}

/*
 * All the whole files up to generation `max`. False if the run was interrupted
 * before they were done. A pass that failed is the last one: the watermark of
 * the next would say that this one is done.
 */
static bool stream_whole_files(struct dedupe_driver *dd,
			       struct dbhandle *pdb, bool inmem,
			       struct dedupe_phase *ph,
			       unsigned int max, unsigned int max_files)
{
	struct file_pass pass[2];
	unsigned int n = file_passes(&dd->start, max, pass);
	int ret = 0;

	for (unsigned int i = 0; !ret && i < n; i++)
		ret = stream_file_groups(dd, pdb, inmem, ph, &pass[i], max_files);
	return ret <= 0;
}

/* Load the extent groups due in one generation window into a batch and submit
 * it. */
static void stream_extent_groups(struct dedupe_driver *dd,
				 struct dbhandle *pdb, bool inmem,
				 struct dedupe_phase *ph,
				 struct dedupe_mark mark,
				 unsigned int seq_lo, unsigned int seq_hi)
{
	unsigned int extents_lo = MAX(seq_lo, dd->start.extents);
	struct dedupe_batch *batch;
	int ret;

	if (extents_lo >= seq_hi)
		return;

	batch = dedupe_begin_batch(ph, mark);
	pdedupe_set_activity("loading duplicate extents");
	load_lock(inmem);
	ret = dedupe_load_extent_hashes(pdb, dedupe_batch_extents(batch),
					extents_lo, seq_hi);
	load_unlock(inmem);
	if (ret) {
		eprintf("Error loading duplicate extents for generations "
			"(%u, %u]; deduping what was loaded\n", extents_lo,
			seq_hi);
		load_failed(dd, extents_lo);
	}

	dedupe_push(ph, batch, false);
	dedupe_seal_batch(ph, batch);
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
static bool stream_search_blocks(struct dedupe_driver *dd,
				 struct dbhandle *pdb, bool inmem,
				 struct dedupe_phase *ph,
				 unsigned int seq_lo, unsigned int seq_hi)
{
	struct hash_tree dups_tree;
	struct dedupe_batch *batch;
	int ret;

	dedupe_drain(ph);
	if (interrupted()) {
		interrupt_report();
		return false;
	}
	if (rows_uncommitted(dd)) {
		eprintf("Error: the hashfile did not take the rows of the groups "
			"before; not searching the blocks of generations "
			"(%u, %u]\n", seq_lo, seq_hi);
		load_failed(dd, seq_lo);
		return true;
	}
	batch = dedupe_begin_batch(ph, (struct dedupe_mark){
		.pass = DEDUPE_PASS_WINDOWS, .seq_hi = seq_hi,
	});

	init_hash_tree(&dups_tree);
	pdedupe_set_activity("loading duplicate blocks");
	load_lock(inmem);
	ret = dedupe_load_block_hashes(pdb, &dups_tree, seq_lo, seq_hi);
	load_unlock(inmem);
	if (ret) {
		eprintf("Error loading block hashes for generations "
			"(%u, %u]; partial dedupe may be incomplete\n",
			seq_lo, seq_hi);
		load_failed(dd, seq_lo);
	} else if (find_additional_dedupe(&dups_tree, dedupe_batch_extents(batch),
					  seq_lo)) {
		eprintf("Error searching the blocks of generations "
			"(%u, %u]; deduping what was found\n",
			seq_lo, seq_hi);
		load_failed(dd, seq_lo);
	}
	free_hash_tree(&dups_tree);
	dedupe_push(ph, batch, false);

	/*
	 * A file with a duplicate block that the search matched to nothing is
	 * in no group, so no batch holds it, and the filerecs would pile up for
	 * the whole run. Every filerec this batch references holds its ref now
	 * that it is pushed.
	 */
	filerec_free_unreferenced();
	dedupe_seal_batch(ph, batch);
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

/*
 * The next window (*lo, *hi] of generations that has a file, from where the
 * last one ended (*hi; the caller starts it at the first generation) up to
 * `max`. Returns 1, 0 when no file is left, or -1 when the hashfile could not
 * say: nothing after *lo is done then.
 *
 * The windows keep their grid; those without a file have nothing to load, and a
 * hashfile whose highest generation is far off (many small runs, a damaged row)
 * has millions.
 */
static int next_window(struct dbhandle *db, unsigned int max,
		       unsigned int stride, unsigned int *lo, unsigned int *hi)
{
	unsigned int next = 0;

	*lo = *hi;
	if (*lo < max && dbfile_next_dedupe_seq(db, *lo, &next)) {
		eprintf("Error: cannot tell which files are left to check for "
			"duplicates; the next run checks them\n");
		return -1;
	}
	if (!next)
		return 0;
	*lo += (next - 1 - *lo) / stride * stride;
	*hi = *lo + stride < max ? *lo + stride : max;
	return 1;
}

/*
 * The extent and block passes, by window of `stride` generations up to `max`.
 */
static void stream_windows(struct dedupe_driver *dd, struct dbhandle *pdb,
			   bool inmem, struct dedupe_phase *ph, bool partial,
			   unsigned int max, unsigned int stride)
{
	const unsigned int first = first_window(&dd->start);
	unsigned int lo, hi = first;
	int more;

	for (;;) {
		struct dedupe_mark mark = { .pass = DEDUPE_PASS_WINDOWS };
		unsigned int blocks_lo;
		bool search;

		load_lock(inmem);
		more = next_window(pdb, max, stride, &lo, &hi);
		load_unlock(inmem);
		if (more <= 0)
			break;

		/*
		 * Interrupted: load no further batches. Groups already running
		 * finish - FIDEDUPERANGE is atomic, and stopping a worker
		 * mid-group would buy nothing - while queued ones are skipped
		 * and keep their batch from moving the watermark (see
		 * dedupe_worker_body()). dedupe_phase_end() reaps in order, so
		 * the durable watermarks still name only fully-processed
		 * generations.
		 */
		if (interrupted()) {
			interrupt_report();
			break;
		}

		dedupe_await_slot(ph);		/* bound to 2 batches in flight */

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
		if (partial)
			dedupe_drain(ph);

		pdedupe_set_batch((lo - first) / stride + 1);
		/* The window is done with its last batch. */
		blocks_lo = MAX(lo, dd->start.blocks);
		search = blocks_lo < hi;
		mark.seq_hi = search ? lo : hi;
		stream_extent_groups(dd, pdb, inmem, ph, mark, lo, hi);

		if (search && !stream_search_blocks(dd, pdb, inmem, ph,
						    blocks_lo, hi))
			break;
		interrupt_test_batch_tick();
	}
	if (more < 0)
		load_failed(dd, lo);
}

/*
 * Streaming dedupe: one persistent pool for the whole phase; the main thread is
 * a bounded producer that loads batch i+1 while batch i dedupes (at most two
 * batches in flight), so the pool never drains between batches or between the
 * whole-file and extent passes. The watermarks advance as batches complete, in
 * the order they were sealed (see dedupe_advance_seq), preserving the Ctrl+C
 * invariant.
 *
 * All of the whole files come first (stream_whole_files()), then extents and
 * blocks by generation (stream_windows()): `max` is the last one, `stride` how
 * many a window of about `files_per_pass` files has.
 */
static int stream_duplicates(struct dedupe_driver *dd,
			     const struct options *cfg, struct dbhandle *db,
			     unsigned int max, unsigned int files_per_pass,
			     unsigned int stride, struct dedupe_report *report)
{
	bool inmem = !cfg->hashfile;
	struct dbhandle *pdb = inmem ? db : dbfile_open_handle(cfg->hashfile);
	struct dedupe_sink_hashfile hs;
	struct dedupe_sink_ops sink;
	struct dedupe_phase phase = {0};
	struct dedupe_stats stats = {0};

	/*
	 * Nothing is deduped without it, so the run fails (#284); and the
	 * progress block process_duplicates() started is ended here, since the
	 * dedupe phase that would end it never begins (#286).
	 */
	if (!pdb) {
		eprintf("Unable to open a read handle for the dedupe phase\n");
		pdedupe_end();
		return -1;
	}

	dd->write_db = db;
	dd->keeps_place = !inmem &&
			  dd->config.minor >= DB_FILE_MINOR_UNFINISHED;
	/* The workers' writes go to the run's handle; the phase reads it. */
	sink = dedupe_sink_hashfile(&hs, db);
	hs.keep = &dd->away;
	dd->sink = &hs;
	dedupe_stats_begin(&stats, cfg->scan_stats);
	dedupe_phase_begin(&phase, dedupe_advance_seq, dd, &dedupe_io_sys,
			   &sink, cfg->dedupe_threads);

	/* Interrupted in the first, the second would only find out again. */
	if (stream_whole_files(dd, pdb, inmem, &phase, max, files_per_pass))
		stream_windows(dd, pdb, inmem, &phase, cfg->do_block_hash, max,
			       stride);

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

	if (!inmem)
		dbfile_close_handle(pdb);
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

/*
 * How many files a batch of the dedupe phase is about: members of whole-file
 * groups, or the files of a window of generations for extents and blocks. The
 * scan seals a generation every --batchsize (default 1024) files, and a window
 * of one made each a barrier: the thread pool drained at every 1024 files, so
 * one large group regularly left every other worker idle, thousands of times
 * over on a big hashfile. Merging generations keeps the pool full; the cap
 * keeps the filerec/results memory of a batch bounded.
 */
#define DEDUPE_FILES_PER_PASS	(64 * 1024)

/* Say which stored roots look unmounted: rows below them, no files. */
static void report_kept_rows(const struct prune_keep *away)
{
	for (int i = 0; i < away->n; i++) {
		const struct prune_keep_root *r = &away->roots[i];

		if (!r->rows)
			continue;

		declare_display_path(disp, r->path);

		eprintf("Warning: stored path \"%s\" is %s, but the hashfile "
			"holds %lld file%s of it. It is probably not mounted, "
			"so this run removes nothing of it; one that names the "
			"paths still there does.\n", disp,
			r->missing ? "missing" : "empty", (long long)r->rows,
			r->rows == 1 ? "" : "s");
	}
}

/* Drop the rows of files that are gone or left out by now, and say how many. */
static void prune_and_report(struct dedupe_driver *dd, struct filescan *fs,
			     struct dbhandle *db)
{
	struct prune_report pr = { .keep = &dd->away };
	int64_t pruned = filescan_prune_deleted(fs, db, &pr);
	int64_t deleted = pruned - pr.rejected;

	if (pruned > 0 && deleted)
		qprintf("Pruned %lld deleted file%s from the hashfile\n",
			(long long)deleted, deleted == 1 ? "" : "s");
	if (pruned > 0 && pr.rejected)
		qprintf("Dropped %lld file%s from the hashfile that this scan "
			"leaves out\n",
			(long long)pr.rejected, pr.rejected == 1 ? "" : "s");
	/*
	 * Not only -v: the prune is by existence, so a filesystem that is not
	 * mounted right now loses its rows, and they are hashed again once it
	 * is back (#288).
	 */
	if (pr.in_gone_dirs && pr.gone_dir) {
		declare_display_path(dir, pr.gone_dir);

		eprintf("Note: %lld of them were in directories that are gone "
			"too, such as %s. If that is a filesystem that is not "
			"mounted right now, its files are hashed again once it "
			"is back.\n",
			(long long)pr.in_gone_dirs, dir);
	}
	free(pr.gone_dir);
	report_kept_rows(&dd->away);
}

/*
 * `report` is left as the caller set it (zeroed) unless the dedupe phase runs:
 * no -d, an interrupted scan, or a failed read handle dedupe nothing.
 */
int process_duplicates(struct dedupe_driver *dd, struct filescan *fs,
		       const struct options *cfg, struct dbhandle *db,
		       struct dedupe_report *report)
{
	unsigned int max, first;
	unsigned int files_per_pass = DEDUPE_FILES_PER_PASS;
	unsigned int stride, windows;
	int ret = 0;
	/* Tests force many small batches to exercise what spans several. */
	const char *env = test_hook(HOOK_FILES_PER_PASS);
	int env_val = env ? atoi(env) : 0;

	if (env_val > 0)
		files_per_pass = (unsigned int)env_val;
	stride = files_per_pass / cfg->batch_size;

	if (stride < 1)
		stride = 1;

	/*
	 * Start the live dedupe block first, then do the deferred post-scan prep
	 * under it so the seconds it can take on a big hashfile animate instead of
	 * freezing the display. With the printer running, qprintf() routes these
	 * status lines above the block (see progress_log_sink). The prep:
	 *   - drop rows for files deleted from disk since they were scanned, so a
	 *     stale hashfile does not grow and the dedupe phase does not load
	 *     phantom groups (must precede the count and the per-pass loads);
	 *   - build the find-dupes indexes (deferred from the scan so it is not
	 *     maintained per row). Best-effort: the lookups are correct without
	 *     them, so a failure here (e.g. a read-only hashfile) must not abort;
	 *   - estimate the dup-group total so the bar and ETA have a scale.
	 * The pdedupe_set_activity() calls are harmless no-ops without a live block.
	 */
	if (cfg->hashfile)
		qprintf("Hashfile \"%s\" written\n", cfg->hashfile);

	/*
	 * An interrupted scan stops here. The batch is already committed
	 * (filescan_free, on the way out of scan_files), so everything below is
	 * work for a run that is going to continue - and none of it is cheap on
	 * a large hashfile: the prune walks every row, the index build is the
	 * one deferred from the scan, and the group analysis is the query that
	 * measured ~9 s on 2M files. Doing it anyway made Ctrl-C look ignored,
	 * because the run visibly moved on to the dedupe phase and then claimed
	 * "Nothing to deduplicate" when it had simply stopped looking.
	 */
	if (interrupted())
		return 0;

	/*
	 * Before the progress block begins, so there is none to end, and before
	 * anything moves the watermark: the next run does all of it.
	 */
	if (dbfile_max_dedupe_seq(db, &max)) {
		eprintf("Error: cannot tell which files are new since the last "
			"dedupe; the next run looks for their duplicates\n");
		return -1;
	}
	dd->start = pass_starts(&dd->config, cfg);
	first = first_window(&dd->start);
	windows = max > first ? (max - first + stride - 1) / stride : 0;

	if (cfg->run_dedupe)
		pdedupe_begin(windows, cfg->dedupe_threads);

	pdedupe_set_activity("checking for deleted files");
	prune_and_report(dd, fs, db);

	/*
	 * A run that looks for no duplicates stops after the prune: the indexes
	 * serve only the loads below (and the work estimate), and the next run
	 * that loads builds them. A hashfile that has them keeps them up to date
	 * on every scan anyway (dbfile_create_search_indexes()).
	 */
	if (!finds_duplicates(cfg))
		return 0;

	pdedupe_set_activity("building search indexes");
	(void)dbfile_create_search_indexes(db);

	/* Spawn a dedicated thread pool for block-based lookup */
	if (cfg->do_block_hash) {
		struct search_params sp = config_search_params(cfg);

		extents_search_init(&sp);
	}

	/*
	 * Scale the bar, from where the passes start, so both figures match
	 * exactly what the loaders hand the workers however that splits into
	 * batches. Skipped when no pass has anything to do: it is pure display,
	 * and there would be nothing to describe.
	 */
	if (cfg->run_dedupe && (windows || max > dd->start.files)) {
		uint64_t groups, bytes;

		pdedupe_set_activity("analyzing duplicates");
		dbfile_count_dupe_work(db, dd->start.files,
				       &dd->start.unfinished, dd->start.extents,
				       cfg->only_whole_files, &groups, &bytes);
		pdedupe_set_estimate(groups);
		pdedupe_set_work_total(bytes);
	}

	if (cfg->run_dedupe) {
		/*
		 * Streaming producer: it owns the per-batch loads, advances
		 * the watermarks as batches complete (in order), and prints the
		 * summary. Filerecs are held per batch and released
		 * at batch completion - no free_all_filerecs() between batches.
		 */
		ret = stream_duplicates(dd, cfg, db, max, files_per_pass,
					stride, report);
	} else {
		unsigned int lo, hi = first;
		bool failed = report_whole_files(db, &dd->start, max,
						 files_per_pass);

		while ((ret = next_window(db, max, stride, &lo, &hi)) > 0) {
			if (interrupted()) {
				ret = 0;
				break;
			}
			if (report_window(db, lo, hi, &dd->start))
				failed = true;
		}
		if (failed)
			ret = -1;
	}

	if (cfg->do_block_hash)
		extents_search_free();
	return ret;
}
