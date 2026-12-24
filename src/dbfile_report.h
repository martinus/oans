#ifndef	__DBFILE_REPORT_H__
#define	__DBFILE_REPORT_H__

/*
 * The queries behind the report modes (--stats, --history, --json, -R). Each
 * hands back plain C data; the caller formats and prints it. All but
 * dbfile_remove_file_checked() only read, so they run on a handle from
 * dbfile_open_handle_ro() and leave the hashfile byte for byte.
 */

#include <stdbool.h>
#include <stdint.h>

struct dbhandle;

/*
 * Each function here answers 0 or, with a message printed, nonzero: a figure
 * that could not be read must not pass for a 0.
 */

/* The SQLite header facts --stats shows next to the stored config. */
struct dbfile_identity {
	uint64_t	app_id;		/* PRAGMA application_id */
	uint64_t	page_size;
	uint64_t	page_count;
	uint64_t	freelist;	/* free pages, reclaimed by a VACUUM */
};
int dbfile_get_identity(struct dbhandle *db, struct dbfile_identity *id);

/*
 * File-size figures for --stats over `files` rows (dbfile_get_stats()'s
 * num_files). One scan reads every size into an array, from which come
 * hashed/logical/largest and (after a C sort) the median. Out of memory, it
 * falls back to one query per figure.
 */
struct dbfile_size_summary {
	uint64_t	hashed;		/* files with a digest */
	uint64_t	logical;	/* sum of sizes */
	uint64_t	largest;
	uint64_t	median;
};
int dbfile_get_size_summary(struct dbhandle *db, uint64_t files,
			    struct dbfile_size_summary *out);

/* --json's two file aggregates: sum of sizes, and files with a digest. */
int dbfile_get_file_totals(struct dbhandle *db, uint64_t *logical,
			   uint64_t *hashed);

/* One whole-file duplicate group; `path` is malloc'd (or NULL) for the caller. */
struct dbfile_dup_group {
	uint64_t	size;
	uint64_t	count;
	uint64_t	waste;
	char		*path;
};

/*
 * One pass over the files table grouped by (digest, size): the whole-file
 * duplicate totals - groups, files in them, and reclaimable logical bytes.
 * When top != NULL it also fills the top `top_cap` groups by reclaimable bytes
 * (example path = the group's shortest filename) and sets *ntop. Callers
 * wanting only the totals pass top = NULL. Shared by --stats and --json. The
 * caller frees the *ntop paths, after a failure too.
 */
int dbfile_dup_summary(struct dbhandle *db, uint64_t *groups,
		       uint64_t *dupfiles, uint64_t *reclaim,
		       struct dbfile_dup_group *top, int top_cap, int *ntop);

/* One run_history row as --history lists it. */
struct dbfile_run_row {
	int64_t		ts;		/* unix seconds */
	uint64_t	reclaimed;
	int64_t		duration_ms;
	uint64_t	files_scanned;
	bool		deduped;
	int64_t		skipped;	/* the four error-skip buckets, summed */
};

/* The `cap` most recent runs, newest first, into `rows`; how many in *n. */
int dbfile_get_recent_runs(struct dbhandle *db, struct dbfile_run_row *rows,
			   int cap, int *n);

/*
 * -R: remove the row of `filename`, spelled as the walk stores it. Returns 1
 * when a row went, 0 when the hashfile had none, -1 on a database error.
 */
int dbfile_remove_file_checked(struct dbhandle *db, const char *filename);

#endif	/* __DBFILE_REPORT_H__ */
