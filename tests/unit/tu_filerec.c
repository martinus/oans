/*
 * The filerec registry. filerec.c is #included rather than linked, so it has
 * the ownership checks (src/ownership.h) as every test TU does, and the tests
 * that trip them can plant the registry's owner (registry_owner, a static).
 * dedupe_io.c comes along for its bug file (scripts/mutate/bugs/dedupe_io.txt).
 */
#include "suite.h"
#include "tsan.h"	/* __has_feature, for GCC too */

#include "dedupe_io.c"
#include "filerec.c"

#include "test_filerec.c"
