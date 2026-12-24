/*
 * The scan's --exclude set.
 *
 * Its own translation unit so that mutate.py reaches exclude.c, whose messages
 * print names somebody else chose (bugs/exclude.txt).
 */
#include "suite.h"

#include "exclude.c"

#include "test_exclude.c"
