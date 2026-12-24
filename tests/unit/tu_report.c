/*
 * What oans prints on stdout with stdio (report.c): the report modes, the
 * JSON escaping, the history row, the scan summary, --prune-block-hashes.
 * The tests reach fmt_dur(), print_json_str() and print_history_row(), which
 * are static, so the source is #included.
 *
 * dbfile_close_handle() is renamed for this TU, before any header declares it:
 * the stand-in notes how much was printed by then and forwards.
 */
#define dbfile_close_handle rp_close_handle

#include "suite.h"

#include "report.c"

#undef dbfile_close_handle
void dbfile_close_handle(struct dbhandle *db);

#include "test_report.c"
