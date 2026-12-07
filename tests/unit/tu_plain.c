/*
 * The subjects that need no static: pure functions reached through their
 * own headers, so this TU links against the sources like any consumer.
 */
#include "suite.h"

#include "test_util.c"

#include "test_btrfs_util.c"
#include "test_dedupe.c"

/* exclude.c, scan_stats.c and scan_seen.c are linked: their public API only. */
#include "test_exclude.c"
#include "test_scan_stats.c"
#include "test_scan_seen.c"

/* dedupe_report.c is linked: the front end's summary printer. */
#include "test_dedupe_report.c"
