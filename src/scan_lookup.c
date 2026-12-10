/*
 * scan_lookup.c
 *
 * The walkers' hashfile lookups and the gate on their read snapshots
 * (scan_lookup.h).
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

#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <glib.h>

#include "btrfs-util.h"
#include "dbfile.h"
#include "dbfile_scan.h"
#include "longpath.h"
#include "scan_lookup.h"
#include "scan_walk.h"
#include "subvol_cache.h"
#include "util.h"

struct walk_lookup {
	struct dbhandle		*db;	/* NULL: no lookups */
	bool			is_btrfs;
	struct subvol_cache	subvols;	/* `ids` only: this walker's */
	bool			snap;		/* holds a read snapshot */
	double			snap_start;
	/* Added to scan_lookups.stats when the walker ends. */
	uint64_t		lookups, rows, subvol_opens, snapshots;
	uint64_t		lookup_ns;
};

void scan_lookups_init(struct scan_lookups *l, bool timed)
{
	*l = (struct scan_lookups){ .timed = timed,
				    .wait_us = WALK_SNAPSHOT_WAIT_US };
	g_mutex_init(&l->lock);
	g_cond_init(&l->released);
}

void scan_lookups_free(struct scan_lookups *l)
{
	g_cond_clear(&l->released);
	g_mutex_clear(&l->lock);
}

/*
 * One walker less holds a snapshot. The last one out of a closed gate wakes
 * the consumer: both sides go through `held` and `closed`, sequentially
 * consistent, so either this walker sees the gate closed or the consumer sees
 * the count it left.
 */
static void held_drop(struct scan_lookups *l)
{
	if (atomic_fetch_sub(&l->held, 1) == 1 && atomic_load(&l->closed)) {
		g_mutex_lock(&l->lock);
		g_cond_broadcast(&l->released);
		g_mutex_unlock(&l->lock);
	}
}

static void snap_end(struct scan_lookups *l, struct walk_lookup *wl)
{
	if (!wl->snap)
		return;
	dbfile_snapshot_end(wl->db);
	wl->snap = false;
	held_drop(l);
}

/*
 * Take a snapshot for the lookups to come, unless the gate is closed: counted
 * before the gate is read, so a consumer that closes it meanwhile waits for
 * this one. Without one, each lookup is its own transaction.
 */
static void snap_begin(struct scan_lookups *l, struct walk_lookup *wl,
		       double now)
{
	atomic_fetch_add(&l->held, 1);
	if (atomic_load(&l->closed) || dbfile_snapshot_begin(wl->db)) {
		held_drop(l);
		return;
	}
	wl->snap = true;
	wl->snap_start = now;
	wl->snapshots++;
}

struct walk_lookup *scan_lookup_begin(struct scan_lookups *l, bool is_btrfs)
{
	struct walk_lookup *wl = calloc(1, sizeof(*wl));

	if (!wl)
		return NULL;
	if (l->hashfile)
		wl->db = dbfile_open_lookup(l->hashfile, WALK_LOOKUP_CACHE_KB);
	wl->is_btrfs = is_btrfs;
	return wl;
}

void scan_lookup_end(struct scan_lookups *l, struct walk_lookup *wl)
{
	if (!wl)
		return;
	snap_end(l, wl);
	atomic_fetch_add(&l->stats.lookups, wl->lookups);
	atomic_fetch_add(&l->stats.rows, wl->rows);
	atomic_fetch_add(&l->stats.subvol_opens, wl->subvol_opens);
	atomic_fetch_add(&l->stats.snapshots, wl->snapshots);
	atomic_fetch_add(&l->stats.lookup_ns, wl->lookup_ns);
	dbfile_close_handle(wl->db);
	subvol_cache_free(&wl->subvols);
	free(wl);
}

void scan_lookup_idle(struct scan_lookups *l, struct walk_lookup *wl)
{
	if (wl)
		snap_end(l, wl);
}

/*
 * The subvolume of a file on btrfs, from this walker's cache, or by opening
 * the file once per device. False if the file cannot be opened or asked: the
 * consumer then asks again itself, and reports why.
 */
static bool lookup_subvol(struct walk_lookup *wl, const char *path,
			  const struct statx *st, uint64_t *subvol)
{
	dev_t dev = makedev(st->stx_dev_major, st->stx_dev_minor);
	bool not_regular;
	int fd, ret;

	*subvol = 0;
	if (!wl->is_btrfs || subvol_cache_get(&wl->subvols, dev, subvol))
		return true;

	wl->subvol_opens++;
	fd = open_listed_file(path, &not_regular);
	if (fd == -1)
		return false;
	ret = lookup_btrfs_subvol(fd, subvol);
	close(fd);
	if (ret)
		return false;
	subvol_cache_put(&wl->subvols, dev, *subvol);
	return true;
}

/*
 * Let the snapshot go if the gate is closed or it is COMMIT_INTERVAL_SEC old.
 */
static void snap_end_if_due(struct scan_lookups *l, struct walk_lookup *wl,
			    double now)
{
	if (wl->snap && (atomic_load(&l->closed) ||
			 now - wl->snap_start >= COMMIT_INTERVAL_SEC))
		snap_end(l, wl);
}

void scan_lookup_tick(struct scan_lookups *l, struct walk_lookup *wl)
{
	if (wl && wl->snap)
		snap_end_if_due(l, wl, elapsed_seconds());
}

bool scan_lookup_describe(struct scan_lookups *l, struct walk_lookup *wl,
			  const char *path, const struct statx *st,
			  struct walk_note *n)
{
	_cleanup_(file_cleanup) struct file f = {0,};
	uint64_t t0;
	double now;
	bool ok;

	if (!wl || !wl->db)
		return false;
	t0 = l->timed ? mono_ns() : 0;

	now = elapsed_seconds();
	snap_end_if_due(l, wl, now);
	if (!wl->snap)
		snap_begin(l, wl, now);

	ok = lookup_subvol(wl, path, st, &n->subvol) &&
	     !dbfile_describe_file(wl->db, st->stx_ino, n->subvol, &f);
	if (ok) {
		n->id = f.id;
		n->mtime = f.mtime;
		n->size = f.size;
		n->flags = f.flags;
		n->digest_valid = f.digest_valid;
		n->renamed = scan_file_renamed(f.filename, path);
		wl->lookups++;
		wl->rows += f.id != 0;
	}
	if (l->timed)
		wl->lookup_ns += mono_ns() - t0;
	return ok;
}

bool scan_lookups_close(struct scan_lookups *l)
{
	uint64_t t0 = l->timed ? mono_ns() : 0;
	gint64 deadline = g_get_monotonic_time() + (gint64)l->wait_us;
	bool all;

	atomic_store(&l->closed, true);
	g_mutex_lock(&l->lock);
	/* A false return is the deadline: one last look at the count. */
	while (atomic_load(&l->held) &&
	       g_cond_wait_until(&l->released, &l->lock, deadline))
		;
	all = atomic_load(&l->held) == 0;
	g_mutex_unlock(&l->lock);

	l->stats.closes++;
	l->stats.closes_late += !all;
	if (l->timed)
		l->stats.close_wait_ns += mono_ns() - t0;
	return all;
}

void scan_lookups_open(struct scan_lookups *l)
{
	atomic_store(&l->closed, false);
}

bool scan_lookups_held(struct scan_lookups *l)
{
	return atomic_load(&l->held) != 0;
}

bool scan_file_renamed(const char *path_in_db, const char *path)
{
	struct stat st;

	if (!path_in_db || path_in_db[0] == '\0' || strcmp(path_in_db, path) == 0)
		return false;

	/*
	 * Old path and new paths differs. Could be hardlink,
	 * so we check if the old still exists (tolerating a >PATH_MAX
	 * stored path, which the scan can now record - #117).
	 */
	return longpath_lstat(path_in_db, &st);
}
