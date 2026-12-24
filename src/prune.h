#ifndef	__PRUNE_H__
#define	__PRUNE_H__

#include <stdbool.h>
#include <stdint.h>

struct dbhandle;

/*
 * The stored roots a replay found missing, or present as an empty directory:
 * what an unmounted filesystem leaves behind. Nobody named them for this run,
 * so nothing says their files were deleted, and the run keeps their rows. The
 * exception is a root that was a single file, with its directory still there.
 */
struct prune_keep {
	struct prune_keep_root {
		char	*path;		/* absolute, no trailing '/' */
		bool	missing;	/* gone, not just empty */
		int64_t	rows;		/* what the prune kept of it */
	}	*roots;
	int	n;
	int	missing;	/* how many of them are gone */
};

void prune_keep_add(struct prune_keep *k, const char *path, bool missing);
void prune_keep_free(struct prune_keep *k);
/* The root `path` is, or is below; NULL when there is none. */
struct prune_keep_root *prune_keep_find(const struct prune_keep *k,
					const char *path);
/* Whether the prune kept any row: some root had files, and they are away. */
bool prune_keep_any(const struct prune_keep *k);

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
	/* In: the roots whose rows stay, each row counted; may be NULL. */
	const struct prune_keep *keep;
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
 * never prunes files that are merely out of scope. A row of a root in
 * report->keep stays before either is asked.
 *
 * Returns the number of files pruned, or -1 on error.
 */
int64_t prune_missing_files(struct dbhandle *db,
			    const struct prune_oracles *ask,
			    struct prune_report *report);

#endif	/* __PRUNE_H__ */
