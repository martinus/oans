/*
 * Graceful shutdown (#201), and the directory walk it has to stop.
 *
 * The walk tests stop a walk with a real SIGINT and put the flag back after,
 * which takes interrupt.c's statics (intr_reset() in test_interrupt.c).
 */
#include "suite.h"

#include <pthread.h>

#include "interrupt.c"
#include "scan_walk.c"

#include "test_interrupt.c"
#include "test_scan_walk.c"
