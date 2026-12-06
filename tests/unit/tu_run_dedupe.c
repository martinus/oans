/*
 * The streaming dedupe phase: its bookkeeping (what dedupe_phase_begin()
 * resets, what dedupe_phase_end() reports) and its workers, driven against an
 * in-memory filesystem through struct dedupe_io_ops. The tests read and plant
 * the phase's state (`phase`, a static), so both sources are #included here.
 *
 * Two calls are interposed for this TU only, by renaming them before any
 * header declares them: pool_push(), so a test can hold a pushed work item and
 * poison its group the way a worker freeing it would, and
 * pdedupe_add_pushed_work(), so it can read what the producer credited. Both
 * forward to the real function (test_run_dedupe.c); nothing in src/ changes.
 */
#define	pool_push		rd_pool_push
#define	pdedupe_add_pushed_work	rd_add_pushed_work

#include "suite.h"

#include "dedupe.c"
#include "run_dedupe.c"

#undef	pool_push
#undef	pdedupe_add_pushed_work
/* The real ones, whose header declarations the macros above renamed. */
bool pool_push(GThreadPool *pool, void *item);
void pdedupe_add_pushed_work(uint64_t bytes);

#include "test_run_dedupe.c"
