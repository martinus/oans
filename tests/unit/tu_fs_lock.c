/*
 * The filesystem lock (src/fs_lock.c).
 *
 * Its own translation unit: the tests drive the static lock_root() and
 * same_fs() with a stand-in for probe_fs(), so every transition is reachable
 * without a filesystem, and a mutation of the lock rebuilds only this.
 */
#include "suite.h"

#include "fs_lock.c"

#include "test_fs_lock.c"
