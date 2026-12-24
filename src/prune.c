/*
 * The prune after a scan (prune.h): which hashfile rows name files that are
 * gone. The hashfile hands over its rows (dbfile_each_file_path()) and removes
 * the ids collected here (dbfile_remove_file_ids()); the stat()s are this
 * module's, so the hashfile layer does no filesystem I/O.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <glib.h>

#include "debug.h"
#include "longpath.h"
#include "dbfile.h"
#include "prune.h"
#include "util.h"

/* stat(), or a test's stand-in that sets errno without a filesystem. */
typedef int (*prune_stat_fn)(const char *path, struct stat *st);

struct prune_walk {
	prune_stat_fn		stat_fn;
	const struct prune_oracles *ask;
	struct prune_report	*report;
	/* The highest directory found gone so far, without a trailing slash. */
	char			*gone_dir;
	size_t			gone_dir_len;
	int64_t			*gone;
	size_t			n, cap;
};

static bool path_is_gone(prune_stat_fn stat_fn, const char *path)
{
	struct stat st;

	/* Only ENOENT/ENOTDIR mean "gone"; keep rows on EACCES, EIO, etc. */
	return stat_fn(path, &st) != 0 &&
	       (errno == ENOENT || errno == ENOTDIR);
}

/* Whether path lies below dir (len bytes, no trailing slash). */
static bool path_is_below(const char *path, const char *dir, size_t len)
{
	return dir && strncmp(path, dir, len) == 0 && path[len] == '/';
}

void prune_keep_add(struct prune_keep *k, const char *path, bool missing)
{
	k->roots = g_renew(struct prune_keep_root, k->roots, k->n + 1);
	k->roots[k->n++] = (struct prune_keep_root){
		.path = g_strdup(path), .missing = missing,
	};
	k->missing += missing;
}

void prune_keep_free(struct prune_keep *k)
{
	for (int i = 0; i < k->n; i++)
		g_free(k->roots[i].path);
	g_free(k->roots);
	*k = (struct prune_keep){0};
}

struct prune_keep_root *prune_keep_find(const struct prune_keep *k,
					const char *path)
{
	for (int i = 0; i < k->n; i++) {
		struct prune_keep_root *r = &k->roots[i];

		if (path_at_or_below(path, r->path))
			return r;
	}
	return NULL;
}

bool prune_keep_any(const struct prune_keep *k)
{
	for (int i = 0; i < k->n; i++)
		if (k->roots[i].rows)
			return true;
	return false;
}

/*
 * The highest directory above path that is gone, or NULL if its parent is
 * still there. Climbing costs a stat() per level, once per deleted tree.
 */
static char *gone_ancestor(prune_stat_fn stat_fn, const char *path)
{
	const char *slash = strrchr(path, '/');
	char *dir, *up;

	if (!slash || slash == path)
		return NULL;
	dir = strndup(path, (size_t)(slash - path));
	if (!dir || !path_is_gone(stat_fn, dir)) {
		free(dir);
		return NULL;
	}
	while ((up = strrchr(dir, '/')) && up != dir) {
		*up = '\0';
		if (!path_is_gone(stat_fn, dir)) {
			*up = '/';
			break;
		}
	}
	return dir;
}

/* Collect a row's id for the removal; nonzero stops the walk. */
static int prune_collect(struct prune_walk *w, int64_t fileid)
{
	if (w->n == w->cap) {
		size_t ncap = w->cap ? w->cap * 2 : 512;
		int64_t *tmp = realloc(w->gone, ncap * sizeof(*w->gone));

		if (!tmp) {
			eprintf("Out of memory pruning missing files.\n");
			return -1;
		}
		w->gone = tmp;
		w->cap = ncap;
	}
	w->gone[w->n++] = fileid;
	return 0;
}

/*
 * Whether the root away at `path` was a file, and is deleted rather than
 * unmounted: `path` is a files row, so it was no directory, and the directory
 * it was in is still there.
 */
static bool root_file_is_gone(const struct prune_walk *w,
			      const struct prune_keep_root *r, const char *path)
{
	_cleanup_(freep) char *dir = NULL;

	if (strcmp(path, r->path))
		return false;
	dir = gone_ancestor(w->stat_fn, path);
	return !dir;
}

/* One files row: collect its id if the file is gone or rejected. */
static int prune_row(const struct dbfile_path_row *row, void *priv)
{
	struct prune_walk *w = priv;
	const char *fn = row->filename;
	struct prune_keep_root *kept = NULL;
	bool below;

	if (!fn)
		return 0;

	/* First: what is missing or odd below a root that is away proves
	 * nothing, so neither the stat() nor the scan is asked. */
	if (w->report->keep)
		kept = prune_keep_find(w->report->keep, fn);
	if (kept && !root_file_is_gone(w, kept, fn)) {
		kept->rows++;
		return 0;
	}

	/*
	 * Rows come roughly in walk order, so a deleted tree's files are
	 * mostly adjacent. Once its top directory is known to be gone, the
	 * rest of the tree is too: no stat() for each file.
	 */
	below = path_is_below(fn, w->gone_dir, w->gone_dir_len);
	if (!below) {
		char *top;

		if (!path_is_gone(w->stat_fn, fn)) {
			if (!w->ask->reject || !w->ask->reject(row, w->ask->ctx))
				return 0;
			w->report->rejected++;
			return prune_collect(w, row->fileid);
		}
		top = gone_ancestor(w->stat_fn, fn);
		if (top) {
			free(w->gone_dir);
			w->gone_dir = top;
			w->gone_dir_len = strlen(top);
			below = true;
		}
	}

	if (below) {
		w->report->in_gone_dirs++;
		if (!w->report->gone_dir)
			w->report->gone_dir = strdup(w->gone_dir);
	}

	return prune_collect(w, row->fileid);
}

/* prune_missing_files() with the stat() to ask; tests pass their own. */
static int64_t prune_missing(struct dbhandle *db,
			     const struct prune_oracles *ask,
			     prune_stat_fn stat_fn,
			     struct prune_report *report)
{
	struct prune_walk w = { .stat_fn = stat_fn, .ask = ask,
				.report = report };
	int64_t removed = -1;

	/* Collect the ids first, then delete: don't mutate the table
	 * mid-scan. A row the walk already confirmed on disk is passed over
	 * before its name is even read - no stat(). */
	if (dbfile_each_file_path(db, ask->seen, ask->ctx, prune_row, &w) == 0)
		removed = dbfile_remove_file_ids(db, w.gone, w.n);
	free(w.gone_dir);
	free(w.gone);
	return removed;
}

int64_t prune_missing_files(struct dbhandle *db,
			    const struct prune_oracles *ask,
			    struct prune_report *report)
{
	return prune_missing(db, ask, longpath_stat, report);
}
