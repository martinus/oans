/*
 * The scan pipeline: the walk, the live progress block (its state, renderers
 * and printer thread), and the extent search.
 *
 * These three share a translation unit because their tests reach into each
 * other's statics - a progress test drives file_scan's work queue, and the
 * search test asserts on progress.c's counters - and a source can be
 * #included into exactly one TU.
 */
#include "suite.h"

#include "file_scan.c"
/* The scan's counters, #included so scripts/mutate/bugs/scan_stats.txt can
 * replay; test_scan_stats.c (tu_plain.c) reaches them through the header. */
#include "scan_stats.c"
/* Likewise, for scripts/mutate/bugs/layout_copy.txt. */
#include "layout_copy.c"

/*
 * Seams for test_scan_hash.c: scan_hash.c's calls of these name the test's
 * stand-ins, which watch a csum worker's batch at that moment, write to the
 * file it hashes or hold the clock still, and otherwise call the real ones
 * (file_scan.c above keeps the real names).
 */
bool scan_hash_test_interrupted(void);
int scan_hash_test_open(const char *path, bool *not_regular);
struct fiemap *scan_hash_test_fiemap(int fd);
int scan_hash_test_clock(clockid_t clock, struct timespec *now);
#define interrupted scan_hash_test_interrupted
#define open_listed_file scan_hash_test_open
#define do_fiemap scan_hash_test_fiemap
#define clock_gettime scan_hash_test_clock
#include "scan_hash.c"
#undef interrupted
#undef open_listed_file
#undef do_fiemap
#undef clock_gettime
#include "progress.c"
#include "progress_tty.c"
#include "progress_json.c"
#include "progress_printer.c"
#include "find_dupes.c"

/*
 * find_dupes before progress: a progress test drives the extent search
 * through that file's fixtures, and C wants them declared first.
 */
#include "test_file_scan.c"
#include "test_scan_hash.c"
#include "test_find_dupes.c"
#include "test_progress.c"
