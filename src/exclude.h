#ifndef	__EXCLUDE_H__
#define	__EXCLUDE_H__

#include <stdbool.h>

/*
 * The scan's --exclude set, gitignore-style (see glob.h). Patterns are added
 * during option parsing and hashfile replay, compiled once by
 * exclude_compile() before any walker thread exists, then only read.
 */
int add_exclude_pattern(const char *pattern);
/* An exact path to skip, matched literally (the hashfile and its sidecars). */
void add_exclude_path(const char *path);
void exclude_compile(void);
void exclude_free(void);

/* Whether `name` is excluded; says why under -v. Safe on any thread. */
int is_excluded(const char *name, bool is_dir);

/* Warn about --exclude patterns that matched nothing; call after the walk. */
void filescan_report_excludes(void);

#endif	/* __EXCLUDE_H__ */
