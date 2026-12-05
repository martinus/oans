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

/*
 * The one getenv() behind every test hook, so that scripts/lint-arch.py can
 * allow it in this object and nowhere else. Defined in every build; a
 * TEST_HOOKS=0 build just never calls it, since test_hook_env() answers NULL
 * there without touching the name.
 */
const char *test_hook_getenv(const char *name)
{
	return getenv(name);
}
