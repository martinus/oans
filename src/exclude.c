/*
 * The scan's --exclude set (exclude.h).
 */

#include <stdbool.h>

#include <glib.h>

#include "debug.h"
#include "term.h"
#include "glob.h"
#include "exclude.h"

/*
 * --exclude patterns, gitignore-style (see glob.h). Built up by
 * add_exclude_pattern() during option parsing and hashfile replay, compiled
 * once in filescan_init() before any walker thread exists, then read-only for
 * the rest of the run.
 */
static struct glob_set *excludes;

int is_excluded(const char *name, bool is_dir)
{
	const char *which = NULL;

	if (!excludes || !glob_set_match(excludes, name, is_dir, &which))
		return 0;

	if (verbose) {
		declare_display_path(disp, name);

		vprintf("Excluding: %s (matches %s)\n", disp, which);
	}
	return 1;
}

static struct glob_set *excludes_get(void)
{
	if (!excludes)
		excludes = glob_set_new();
	return excludes;
}

/*
 * A pattern is only ever matched against a path string -- never handed to a
 * syscall -- so nothing here is bounded by PATH_MAX; a pattern may name a
 * subtree deeper than that (#117).
 *
 * Patterns are NOT resolved against the cwd. A relative pattern matches at any
 * depth, which is the whole point of the gitignore syntax: `--exclude @eaDir`
 * means "any directory called @eaDir", not "$PWD/@eaDir".
 */
int add_exclude_pattern(const char *pattern)
{
	char *err = NULL;

	if (glob_set_add(excludes_get(), pattern, &err)) {
		eprintf("Error: %s\n", err);
		g_free(err);
		return 1;
	}

	vprintf("Adding exclude pattern: %s\n", pattern);
	return 0;
}

/*
 * A path oans excludes on the user's behalf (the hashfile and its WAL
 * sidecars). Matched literally, so a '*' or '[' in the hashfile's own path
 * cannot turn into a wildcard and silently drop unrelated files.
 */
void add_exclude_path(const char *path)
{
	glob_set_add_literal(excludes_get(), path);
}

/*
 * Warn about patterns that matched nothing -- almost always a typo or the wrong
 * syntax, and silent until now (#147). Called by the caller once the walk has
 * finished, not from filescan_free(): after a walk that failed outright every
 * pattern would trivially have matched nothing, and saying so would bury the
 * real error.
 */
void filescan_report_excludes(void)
{
	const char *pattern;
	bool matched;

	if (!excludes)
		return;

	for (unsigned int i = 0; glob_set_stat(excludes, i, &pattern, &matched); i++) {
		if (matched)
			continue;
		eprintf("WARNING: --exclude pattern \"%s\" matched nothing.\n",
			pattern);
	}
}

/*
 * Compile the set once every pattern is in. Aborts on a pattern glob.c
 * refuses to compile.
 */
void exclude_compile(void)
{
	if (excludes) {
		char *err = NULL;

		if (glob_set_compile(excludes, &err)) {
			eprintf("Error: %s\n", err);
			g_free(err);
			abort_on(1);
		}
	}
}

void exclude_free(void)
{
	g_clear_pointer(&excludes, glob_set_free);
}
