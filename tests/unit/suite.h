/*
 * What every test file in this directory includes, and the one place the
 * suite's shape is decided.
 *
 * `MU_TEST` is redefined here, deliberately. Upstream minunit expands it to a
 * `static` function, which is right when the suite is one translation unit and
 * wrong now that it is one per subject: the runner in main.c has to name every
 * test, and a static one is invisible to it.
 *
 * Giving the tests external linkage rather than grouping them into per-subject
 * suite functions is not a style choice. Test order is load-bearing here -
 * every memdb() handle opens the *same* shared-cache in-memory database, so
 * "what does this answer against a fresh hashfile" has to be asked before
 * anything has stored a row. Regrouping the run order to match the file layout
 * would quietly reorder those. main.c keeps the original MU_RUN_TEST list, so
 * the suite still runs in exactly the order it always did.
 */
#ifndef OANS_TEST_SUITE_H
#define OANS_TEST_SUITE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/stat.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/falloc.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <signal.h>
#include <sqlite3.h>
#include <glib.h>

/*
 * The oans headers the fixtures and the tests need. They used to arrive by
 * accident: with the whole suite in one translation unit, whatever the first
 * #included source pulled in was visible to everything after it. One TU per
 * subject ends that, so what is needed is named here once rather than
 * rediscovered by each test file.
 */
#include "csum.h"
#include "dbfile.h"
#include "dbfile_int.h"		/* the fixtures reach the SQLite handle */
#include "dbfile_report.h"
#include "dbfile_scan.h"
#include "filerec.h"
#include "hash-tree.h"
#include "results-tree.h"
#include "fiemap.h"
#include "file_scan.h"
#include "hash_core.h"
#include "layout_copy.h"
#include "scan_hash.h"
#include "scan_stats.h"
#include "exclude.h"
#include "fs_lock.h"
#include "u128set.h"
#include "prune.h"
#include "util.h"
#include "term.h"
#include "debug.h"
#include "btrfs-util.h"
#include "dedupe.h"
#include "dedupe_io.h"
#include "dedupe_load.h"
#include "glob.h"
#include "storage.h"
#include "longpath.h"
#include "interrupt.h"
#include "find_dupes.h"
#include "progress.h"
#include "test_hooks.h"

#include "minunit.h"
#include "proptest.h"

/* Declared before it is defined, which -Wmissing-prototypes asks of every
 * function with external linkage. */
#undef MU_TEST
#define MU_TEST(method_name) void method_name(void); void method_name(void)

/*
 * Run a test that lives in another translation unit.
 *
 * A block-scope `extern` is legal C, so the declaration goes where the name is
 * already written and there is no second list to keep. A hand-written header of
 * 111 declarations was tried first and was worse than it looked: leaving a test
 * out of it is only an implicit-declaration *warning*, so a default build still
 * succeeded and the suite still reported green.
 */
#define MU_RUN(test) do {						\
	void test(void);						\
	if (mu_selected(#test))						\
		MU_RUN_TEST(test);					\
} while (0)

/* Whether main()'s arguments ask for this test. */
bool mu_selected(const char *test);

/* Set by main() from argv[0]; test_dbfile.c looks for its fixtures there. */
extern char *exec_path;

#include "fixtures.h"

#endif /* OANS_TEST_SUITE_H */
