/*
 * The hashfile and the in-memory model it loads into.
 *
 * The filerec tests are deliberately *not* here: filerec.c has a TU of its
 * own (tu_filerec.c), so they do not make the largest TU larger - measured,
 * 130 ms of the critical path at -O2.
 *
 * One translation unit because the dedupe-phase loaders (dedupe_load.c) are
 * where the two meet: a loader test asserts on the results tree through
 * find_dupe_extents(), which is static in results-tree.c, and a source can be
 * #included into exactly one TU. Splitting them would mean exiling that test
 * to a file it does not belong in.
 */
/* So few that a test can have more new files. */
#define	ALWAYS_FEW	4

#include "suite.h"

#include "dbfile_core.c"
#include "dbfile_schema.c"
#include "dbfile_store.c"
#include "dbfile_load.c"
#include "dbfile_groups.c"
#include "dbfile_history.c"
#include "dbfile_maint.c"
#include "dbfile_report.c"
#include "dbfile_scan.c"
#include "dedupe_load.c"
#include "hash-tree.c"

/*
 * results-tree.c's g_mutex_lock()/g_mutex_unlock() go through two stand-ins
 * (test_results_tree_lock.c), so a test can check that a tree changes only
 * while its tree_mutex is held. They forward to whatever the names meant
 * before (src/tsan.h's annotated wrappers in a TSAN build), and only for
 * results-tree.c: the macros are restored right after it. Nothing in src/
 * changes.
 */
static void rt_lock(GMutex *m);
static void rt_unlock(GMutex *m);
#pragma push_macro("g_mutex_lock")
#pragma push_macro("g_mutex_unlock")
#undef	g_mutex_lock
#undef	g_mutex_unlock
#define	g_mutex_lock(m)		rt_lock(m)
#define	g_mutex_unlock(m)	rt_unlock(m)
#include "results-tree.c"
#pragma pop_macro("g_mutex_unlock")
#pragma pop_macro("g_mutex_lock")

#include "test_hash_tree.c"
#include "test_results_tree_lock.c"
#include "test_memstats.c"
#include "test_dbfile.c"
#include "test_dbfile_groups.c"
#include "test_dedupe_load.c"
#include "test_dbfile_report.c"
#include "test_dbfile_scan.c"
