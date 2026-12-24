/*
 * progress.c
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
 */

/*
 * The progress state and its counters: what the scan, search and dedupe
 * threads write through progress.h. Drawing it is progress_tty.c's and
 * progress_json.c's business, driving the drawing progress_printer.c's; the
 * map is in progress_int.h.
 */
#include <stdatomic.h>
#include <string.h>

#include "debug.h"
#include "progress.h"
#include "progress_int.h"

/*
 * ETA by weighted progress. Hashing a file costs roughly k*bytes + d: a
 * per-byte rate plus a fixed per-file overhead (open, fiemap, the DB write).
 * Rather than fit k and d - which is ill-conditioned while only big files have
 * been hashed, and blows the ETA up to hours on a cold scan when the per-file
 * overhead spikes under I/O contention - we fix the *ratio* d/k as a constant
 * file weight (in byte-equivalents) and let the elapsed time supply the scale.
 *
 * Each file counts as `weight` bytes of work, so total work = bytes +
 * weight*files is known from the listing up front (no warm-up, no discovery of
 * the small-file tail mid-scan). The remaining fraction is extrapolated by the
 * time already spent, which measures the true speed empirically - parallelism,
 * cache state and device all fold into elapsed/done. A wrong weight only
 * reweights files vs bytes and is self-limiting (too large and it degrades to a
 * plain file-rate ETA; it cannot run away), so a fixed value per storage class
 * is robust where fitting d was not.
 */
#define ETA_FILE_WEIGHT_SSD	(32u << 10)	/* 32 KiB: measured d/k ~30 KiB on flash */
#define ETA_FILE_WEIGHT_HDD	(256u << 10)	/* 256 KiB: measured d/k ~268 KiB on a
						 * 4-HDD btrfs RAID (1.7M files, cold) */

/* The one instance; why a singleton is in progress_int.h. */
struct progress_state pstate = {
	.eta_file_weight = ETA_FILE_WEIGHT_SSD,
};

void progress_set_json(bool on)
{
	pstate.json = on;
}

void progress_stage_set(struct progress_state *ps, enum stage s,
			enum stage_state st)
{
	ps->stages[s] = st;
}

void pscan_set_storage_rotational(bool rotational)
{
	pstate.eta_file_weight = rotational ? ETA_FILE_WEIGHT_HDD
					    : ETA_FILE_WEIGHT_SSD;
}

uint64_t pscan_eta_file_weight(void)
{
	return pstate.eta_file_weight;
}

/*
 * Seconds left, or -1 if nothing measurable yet. weight is the per-file work in
 * byte-equivalents. Pure, unit-tested (test_scan_eta in test_progress.c).
 */
double scan_eta_seconds(uint64_t done_bytes, uint64_t done_files,
			uint64_t total_bytes, uint64_t total_files,
			uint64_t weight, double elapsed)
{
	double done = (double)done_bytes + (double)weight * done_files;
	double total = (double)total_bytes + (double)weight * total_files;

	if (done <= 0.0)
		return -1.0;
	if (total <= done)
		return 0.0;
	return elapsed * (total - done) / done;
}

/*
 * Dedupe ETA: linear extrapolation from the rate so far, once enough groups are
 * done for it to be stable. -1 until measurable. Shared by the live bar and the
 * JSON stream so they never diverge.
 */
double dedupe_eta_seconds(uint64_t done, uint64_t total, double elapsed)
{
	if (done > 20 && elapsed > 2.0 && done < total)
		return (double)(total - done) / (done / elapsed);
	return -1.0;
}

/*
 * The byte total to render against: the exact upfront sum, clamped up to the
 * work actually pushed (the byte analog of max(estimate, queued)). With an
 * exact upfront total this only rises for block-hash-discovered groups.
 */
uint64_t progress_work_total_clamped(const struct progress_state *ps)
{
	uint64_t total = ps->dd.work_total_bytes, pushed = ps->dd.pushed_bytes;

	return pushed > total ? pushed : total;
}

void pscan_finish_listing(void)
{
	pstate.scan.listing_completed = true;
	progress_stage_set(&pstate, STAGE_SCAN, ST_DONE);
}

void pscan_set_progress(uint64_t added_files, uint64_t added_bytes)
{
	pstate.scan.total_files_count += added_files;
	pstate.scan.total_bytes_count += added_bytes;
}

void pscan_examined(void)
{
	pstate.scan.files_examined++;	/* listing is single-threaded; plain ++ is fine */
}

/* Files that needed (re)hashing this run - the work actually done. Distinct
 * from files_examined, which counts every file the walk visited (including
 * those already up to date). */
uint64_t pscan_files_scanned(void)
{
	return pstate.scan.total_files_count;
}

/*
 * Fit `path` into at most `cols` columns by replacing its middle with a
 * single ellipsis, so both the leading directories and the filename stay
 * readable. The filename end matters more, so it gets the bigger share.
 */
void ellipsize_path(const char *path, char *out, size_t out_len, int cols)
{
	int len = strlen(path);
	int head, tail;

	/*
	 * Clamp before comparing (#286): a narrow terminal asks for fewer than
	 * eight columns, and a path shorter than eight then made the tail start
	 * before the path.
	 */
	if (cols < 8)
		cols = 8;
	if (cols >= len) {
		snprintf(out, out_len, "%s", path);
		return;
	}

	head = (cols - 1) * 2 / 5;
	tail = cols - 1 - head;
	/* Cut between characters, not inside a UTF-8 one. */
	while (head > 0 && ((unsigned char)path[head] & 0xc0) == 0x80)
		head--;
	while (tail > 0 && ((unsigned char)path[len - tail] & 0xc0) == 0x80)
		tail--;
	snprintf(out, out_len, "%.*s…%s", head, path, path + len - tail);
}

/*
 * Copy a file path into a fixed status-line buffer, always NUL-terminated. A
 * path too long for the buffer (an absolute path over PATH_MAX, #117) is
 * elided by ellipsize_path() above -- the same helper, and so the same single
 * "…" marker, the renderer uses when it later fits the path to the terminal
 * width. Display only; never used to reopen the file.
 *
 * The budget is cols = cap - 3 so head + "…" (3 bytes) + tail + NUL is exactly
 * cap. ellipsize_path() raises cols to 8 below that, where snprintf() would
 * bound the result by truncating -- possibly mid-"…", emitting broken UTF-8 --
 * so buffers too small to elide cleanly get a plain truncating copy instead.
 */
#define ELIDE_MIN_CAP	16

void progress_copy_path(char *dst, size_t cap, const char *src)
{
	size_t n;

	if (cap == 0)
		return;
	if (strlen(src) >= cap && cap >= ELIDE_MIN_CAP) {
		ellipsize_path(src, dst, cap, (int)cap - 3);
		return;
	}

	/*
	 * A plain truncating copy, and the truncation is deliberate - a buffer
	 * too small to elide cleanly is documented above as getting exactly
	 * this. snprintf() does the same thing, but -Wformat-truncation cannot
	 * tell a deliberate truncation from an accidental one and warns at -O2,
	 * so the bound is spelled out instead of implied.
	 */
	n = strlen(src);
	if (n >= cap)
		n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/* Refresh the per-run scanned totals from the live slots. Caller holds mutex. */
void progress_sum_scanned(struct progress_state *ps)
{
	ps->files_scanned = ps->bytes_scanned = 0;
	for (unsigned int i = 0; i < ps->scan.thread_count; i++) {
		ps->files_scanned += ps->scan.threads[i]->total_scanned_files;
		ps->bytes_scanned += ps->scan.threads[i]->total_scanned_bytes;
	}
}

void pscan_free_threads(struct progress_state *ps)
{
	for (unsigned int i = 0; i < ps->scan.thread_count; i++)
		free(ps->scan.threads[i]);
	free(ps->scan.threads);
	ps->scan.threads = NULL;
	ps->scan.thread_count = 0;
}

/* Point `slot` at `path` and `total` bytes, none done; nothing for NULL. */
static void slot_point_at(struct pscan_thread *slot, const char *path,
			  uint64_t total)
{
	if (!path)
		return;
	progress_copy_path(slot->file_path, sizeof(slot->file_path), path);
	slot->file_total_bytes = total;
	slot->file_scanned_bytes = 0;
}

/*
 * Allocate a fresh slot, already claimed by `tid`, and publish it. The status
 * is set before publication: the moment the slot is in scan.threads a
 * concurrent pscan_claim_slot() may look at it, and a still-idle slot there
 * would be handed to a second worker.
 */
static struct pscan_thread *pscan_register_thread(struct pscan_global *scan,
						  pid_t tid,
						  enum pscan_thread_status status,
						  const char *path,
						  uint64_t total)
{
	struct pscan_thread *tprogress = calloc(1, sizeof(struct pscan_thread));
	struct pscan_thread **threads;

	abort_on(!tprogress);
	tprogress->tid = tid;
	tprogress->status = status;
	slot_point_at(tprogress, path, total);

	g_mutex_lock(&scan->mutex);
	threads = realloc(scan->threads, (scan->thread_count + 1) *
					 sizeof(struct pscan_thread *));
	abort_on(!threads);
	scan->threads = threads;
	scan->threads[scan->thread_count] = tprogress;
	scan->thread_count++;
	g_mutex_unlock(&scan->mutex);
	return tprogress;
}

void pscan_reset_thread(struct pscan_thread **progress)
{
	/*
	 * The churning dedupe pool re-claims a slot per work item, so its reset
	 * is just "finish this file's accounting, then park the slot idle" - the
	 * two persistent-slot primitives composed, so the byte reconciliation has
	 * a single source of truth.
	 */
	pscan_finish_file(progress);
	if (progress && *progress)
		pscan_slot_idle(*progress);
}

/*
 * Roll a persistently-held slot from one file to the next: do the per-file
 * accounting pscan_reset_thread() does (reconcile scanned-vs-total bytes, bump
 * the file count) but leave the slot claimed and non-idle, so a worker that
 * hands off directly to its next file never flashes "idle" in the microsecond
 * gap between them. The status/path stay showing the just-finished file until
 * the next one overwrites them. _cleanup_ compatible.
 */
void pscan_finish_file(struct pscan_thread **progress)
{
	if (!progress || !*progress)
		return;
	pscan_finish_file_bytes(*progress);
	pscan_files_done(*progress, 1);
}

void pscan_finish_file_bytes(struct pscan_thread *slot)
{
	uint64_t scanned, total;

	if (!slot)
		return;
	scanned = slot->file_scanned_bytes;
	total = slot->file_total_bytes;

	/*
	 * The file may have shrunk between the statx and the end of the scan;
	 * fake-fill the missing bytes so the global progress doesn't diverge.
	 * It may also have grown, so trim the overshoot.
	 */
	if (scanned < total)
		slot->total_scanned_bytes += total - scanned;
	if (scanned > total)
		slot->total_scanned_bytes -= scanned - total;
}

void pscan_files_done(struct pscan_thread *slot, unsigned int n)
{
	if (slot)
		slot->total_scanned_files += n;
}

/*
 * Point a claimed slot at its current unit of work. The path is a plain string
 * the renderer reads under scan.mutex, so the write takes that mutex too, and
 * the sizes with it, so a frame never pairs the new path with the old size.
 */
void pscan_set_file(struct pscan_thread *slot, const char *path,
		    uint64_t total_bytes)
{
	if (!slot)
		return;

	g_mutex_lock(&pstate.scan.mutex);
	slot_point_at(slot, path, total_bytes);
	g_mutex_unlock(&pstate.scan.mutex);
}

/*
 * Park a persistently-held slot as idle once its worker has no more work (drain).
 * No per-file accounting - pscan_finish_file() already ran for the last file.
 */
void pscan_slot_idle(struct pscan_thread *slot)
{
	if (!slot)
		return;
	/*
	 * Park the slot under the same mutex pscan_claim_slot() scans with, so
	 * that lock is the handoff edge to whichever worker picks it up next.
	 * (Every other slot field is either _Atomic or written under this mutex.)
	 */
	g_mutex_lock(&pstate.scan.mutex);
	slot->file_path[0] = '\0';
	slot->status = thread_idle;
	slot->waiting_since = 0;
	g_mutex_unlock(&pstate.scan.mutex);
}

/* See progress.h: the worker publishes the wait, reads_idle() judges it. */
gint64 pscan_slot_waiting(struct pscan_thread *slot, bool waiting)
{
	gint64 now = waiting ? g_get_monotonic_time() : 0;

	if (slot)
		slot->waiting_since = now;
	return now;
}

/*
 * Claim a per-thread display slot for one unit of work (a file scan, a dedupe
 * group). Worker pools churn OS threads (glib reaps idle pool threads and
 * spawns fresh ones), so slots are claimed per work item and released via
 * pscan_reset_thread() instead of being tied to the OS thread - dead threads
 * can't strand "idle" lines and the number of live slots stays bounded by the
 * pool size instead of growing with thread turnover.
 */
struct pscan_thread *pscan_claim_slot(pid_t tid,
				      enum pscan_thread_status status)
{
	return pscan_claim_slot_for(tid, status, NULL, 0);
}

/*
 * The slot takes its path and total with its status, under the mutex the
 * renderer reads under. Claimed first and pointed at the work after, a
 * dedupe row showed "dedupe" with no path and the last group's bytes
 * ("41.7 KiB/41.7 KiB (100.00%)") whenever a frame fell in between: with
 * thousands of small groups a second, a real run caught it.
 */
struct pscan_thread *pscan_claim_slot_for(pid_t tid,
					  enum pscan_thread_status status,
					  const char *path, uint64_t total)
{
	struct pscan_global *scan = &pstate.scan;
	struct pscan_thread *slot = NULL;

	g_mutex_lock(&scan->mutex);
	for (unsigned int i = 0; i < scan->thread_count; i++) {
		/*
		 * Only a released slot is free. A persistent worker waiting for
		 * its next file keeps a non-idle status (that is what
		 * waiting_since exists to soften, in the renderer only), so its
		 * line is never handed to a sibling.
		 */
		if (scan->threads[i]->status == thread_idle) {
			slot = scan->threads[i];
			slot->tid = tid;
			slot_point_at(slot, path, total);
			slot->status = status;
			break;
		}
	}
	g_mutex_unlock(&scan->mutex);

	if (!slot)
		slot = pscan_register_thread(scan, tid, status, path, total);
	return slot;
}

void pdedupe_set_batch(unsigned int cur)
{
	pstate.dd.batch = cur;
}

void pdedupe_set_activity(const char *activity)
{
	pstate.dd.activity = activity;
}

void pdedupe_set_estimate(uint64_t estimated_groups)
{
	pstate.dd.estimate = estimated_groups;
}

void pdedupe_add_queued(uint64_t ngroups)
{
	atomic_fetch_add(&pstate.dd.queued, ngroups);
}

void pdedupe_set_work_total(uint64_t bytes)
{
	pstate.dd.work_total_bytes = bytes;
}

void pdedupe_add_work_done(uint64_t bytes)
{
	atomic_fetch_add(&pstate.dd.work_done_bytes, bytes);
}

/*
 * A group of W0 = de_len*(de_num_dupes-1) bytes was pushed to the pool. Track
 * the running sum so the renderer can clamp the total up (total = max(upfront,
 * pushed)) - the byte analog of the old max(estimate, queued). With an exact
 * upfront total this only engages for block-hash-discovered work.
 */
void pdedupe_add_pushed_work(uint64_t bytes)
{
	atomic_fetch_add(&pstate.dd.pushed_bytes, bytes);
}

void pdedupe_add_reclaimed(uint64_t added, uint64_t removed)
{
	atomic_fetch_add(&pstate.dd.reclaimed, added - removed);
}

void pdedupe_group_done(uint64_t net_shared_bytes)
{
	atomic_fetch_add(&pstate.dd.done, 1);
	atomic_fetch_add(&pstate.dd.net_shared, net_shared_bytes);
}

void pdedupe_counters(uint64_t *groups, uint64_t *reclaimed, uint64_t *net_shared)
{
	*groups = pstate.dd.done;
	*reclaimed = pstate.dd.reclaimed;
	if (net_shared)
		*net_shared = pstate.dd.net_shared;
}

void psearch_update_processed_count(unsigned int processed)
{
	atomic_fetch_add(&pstate.search_processed, processed);
}
