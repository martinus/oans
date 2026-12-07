/*
 * What oans prints on stdout with stdio (report.c): the report modes, the
 * JSON escaping, the history row, the scan summary, --prune-block-hashes.
 * The tests reach fmt_dur(), print_json_str() and print_history_row(), which
 * are static, so the source is #included.
 */
#include "suite.h"

#include "report.c"

#include "test_report.c"
