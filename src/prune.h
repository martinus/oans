#ifndef	__PRUNE_H__
#define	__PRUNE_H__

#include <stdbool.h>
#include <stdint.h>

struct dbhandle;

/*
 * What a prune removed whose directory is gone as well (#288): the shape an
 * unmounted filesystem leaves in a hashfile shared between trees. Its rows go
 * like any deleted file's, which costs a rehash once it is back, so the run
 * says so. `gone_dir` is one such directory; free it.
 */
struct prune_report {
	int64_t	in_gone_dirs;
	char	*gone_dir;
};

/*
 * Drop the hashfile rows of files that no longer exist on disk (deleted since
 * they were scanned). Runs after a scan. It is stat-based, not "delete
 * everything not walked this run": a row goes only when its path resolves to
 * ENOENT or ENOTDIR, so scanning a subset of the tree (or sharing one hashfile
 * across several trees) never prunes files that are merely out of scope.
 *
 * seen(id, seen_ctx) is an optional "this row's file was confirmed on disk this
 * run" oracle (the scan's seen-set): rows it accepts are skipped without a stat(),
 * so the common nothing-deleted case does no stat()s at all. NULL stat()s
 * every row. report may be NULL.
 *
 * Returns the number of files pruned, or -1 on error.
 */
int64_t prune_missing_files(struct dbhandle *db,
			    bool (*seen)(int64_t id, void *ctx), void *seen_ctx,
			    struct prune_report *report);

#endif	/* __PRUNE_H__ */
