/*
 * The run's phases (dedupe_driver.c): the dedupe watermark and the report
 * path. The tests read and plant the watermark's static state, so the source
 * is #included.
 */
#include "suite.h"

/* No signal: test_dedupe_driver_an_interrupt_ends_the_loads tells the loads at
 * the dd_interrupt_in-th time they ask, and from then on. */
static int dd_interrupt_in;

static bool dd_interrupted(void)
{
	if (dd_interrupt_in > 1) {
		dd_interrupt_in--;
		return false;
	}
	return dd_interrupt_in == 1;
}

#define interrupted dd_interrupted
#include "dedupe_driver.c"
#undef interrupted

#include "test_dedupe_driver.c"
