/*
 * The filerec registry. filerec.c is #included rather than linked, so it has
 * the ownership checks (src/ownership.h) as every test TU does, and the tests
 * that trip them can plant the registry's owner (registry_owner, a static).
 */
#include "suite.h"
#include "tsan.h"	/* __has_feature, for GCC too */

#include "filerec.c"

#include "test_filerec.c"
