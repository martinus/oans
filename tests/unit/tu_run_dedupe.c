/*
 * The streaming dedupe phase's bookkeeping: what dedupe_phase_begin() resets
 * and what dedupe_phase_end() reports. The tests read and plant the phase's
 * state (`phase`, a static), so the source is #included here.
 */
#include "suite.h"

#include "run_dedupe.c"

#include "test_run_dedupe.c"
