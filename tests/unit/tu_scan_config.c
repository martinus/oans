/*
 * The scan config a hashfile stores (scan_config.c): its fields, the replay
 * and its missing roots, the store. The tests reach apply_scan_config() and
 * drop_missing_roots(), which are static, so the source is #included.
 */
#include "suite.h"

#include "scan_config.c"

#include "test_scan_config.c"
