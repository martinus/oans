/*
 * test_hooks.c
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */

#include <stdlib.h>

#include "test_hooks.h"

const char *test_hook_values[HOOK__COUNT];

/*
 * The one getenv() behind every test hook, so that scripts/lint-arch.py can
 * allow it in this object and nowhere else. The names exist only in a build
 * with hooks: without, the strings are never compiled, and CI checks that
 * `strings oans` finds none.
 */
void test_hooks_load(void)
{
#if OANS_TEST_HOOKS
	static const char *const names[HOOK__COUNT] = {
#define TEST_HOOK_NAME(name) [HOOK_##name] = "DUPEREMOVE_" #name,
		OANS_TEST_HOOK_LIST(TEST_HOOK_NAME)
#undef TEST_HOOK_NAME
	};

	for (int i = 0; i < HOOK__COUNT; i++)
		test_hook_values[i] = getenv(names[i]);
#endif
}
