/*
 * The run's priority (src/priority.c): nice 19 and the idle I/O class.
 *
 * Its own translation unit: the tests set the I/O class with the source's own
 * ioprio constants, and a mutation of it then rebuilds only this.
 */
#include "suite.h"

#include <sys/mman.h>
#include <sys/syscall.h>

#include "priority.c"

#include "test_priority.c"
