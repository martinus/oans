/*
 * Changing the hashfile without a scan (hashfile_admin.c): -R and the stdin
 * line reader. The tests reset rm_status, a static, so the source is
 * #included.
 */
#include "suite.h"

#include "hashfile_admin.c"

#include "test_hashfile_admin.c"
