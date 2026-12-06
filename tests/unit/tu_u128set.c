/*
 * The 128-bit key set (src/u128set.c).
 *
 * Its own translation unit: the collision tests pick keys with the static
 * u128_hash(), and a mutation of the set then rebuilds only this.
 */
#include "suite.h"

#include "u128set.c"

#include "test_u128set.c"
