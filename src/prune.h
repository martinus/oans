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
	/* Removed though the path exists: prune_oracles.reject accepted them. */
	int64_t	rejected;
};

struct dbfile_path_row;

/*
 * What the scan before the prune knows about a row. Either may be NULL; `ctx`
 * goes to both.
 */
struct prune_oracles {
	/*
	 * This row's file was confirmed on disk this run: the row is skipped
	 * without a stat(), so the common nothing-deleted case does none.
	 */
	bool	(*seen)(int64_t id, void *ctx);
	/*
	 * The scan leaves this row's file out, though it may exist: it is
	 * excluded, say, or a FIFO by now. Asked only about a row that is not
	 * seen and not gone.
	 */
	bool	(*reject)(const struct dbfile_path_row *row, void *ctx);
	void	*ctx;
};

/*
 * Drop the hashfile rows of files that no longer exist on disk (deleted since
 * they were scanned), and of those the scan now leaves out. Runs after a scan.
 * It is stat-based, not "delete everything not walked this run": a row goes only
 * when its path resolves to ENOENT or ENOTDIR or the scan rejects it, so
 * scanning a subset of the tree (or sharing one hashfile across several trees)
 * never prunes files that are merely out of scope.
 *
 * Returns the number of files pruned, or -1 on error.
 */
int64_t prune_missing_files(struct dbhandle *db,
			    const struct prune_oracles *ask,
			    struct prune_report *report);

#endif	/* __PRUNE_H__ */
