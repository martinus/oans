/*
 * The scan phase and its prune (scan_phase.c). The tests reach files_done(),
 * which is static, so the source is #included.
 */
#include "suite.h"

#include "driver_fixtures.h"

#include "scan_phase.c"

#include "test_scan_phase.c"
