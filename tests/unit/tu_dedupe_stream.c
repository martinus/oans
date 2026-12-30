/*
 * The two ways to go over the duplicates, the dedupe phase's producer
 * (dedupe_stream.c) and the report without -d (dupes_list.c). One translation
 * unit, because tests compare the two and call the passes of both, which are
 * static, so both sources are #included.
 */
#include "suite.h"

#include "driver_fixtures.h"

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
#include "dupes_list.c"
#include "dedupe_stream.c"
#undef interrupted

#include "test_dupes_list.c"
#include "test_dedupe_stream.c"
