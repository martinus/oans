/*
 * The prune after a scan (#288, #334): which hashfile rows name files that
 * are gone, or that the scan leaves out (scan_roots.c).
 *
 * Its own translation unit since the tests reach prune_missing(), which is
 * static: the walk with a stand-in for stat(), so every errno and the
 * gone-directory shortcut are observable without a filesystem. The hashfile
 * it reads is tu_dbfile's, linked.
 */
#include "suite.h"

#include "prune.c"
#include "scan_roots.c"

#include "test_prune.c"
#include "test_scan_roots.c"
