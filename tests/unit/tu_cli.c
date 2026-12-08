/*
 * The command line and the run's config: cli_parse(), the stored-config
 * fields, the storage defaults and the slices each layer gets.
 *
 * Its own translation unit so a mutation of src/cli.c rebuilds only this, and
 * a source must be #included to be swept. The one static the tests reach is
 * resolve_thread_defaults(), the storage defaults minus storage_detect().
 */
#include "suite.h"

#include "cli.c"
#include "scan_config.h"	/* the replay the slices are taken after */

#include "test_cli.c"
