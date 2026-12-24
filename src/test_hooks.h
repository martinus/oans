/*
 * test_hooks.h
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

#ifndef __TEST_HOOKS_H__
#define __TEST_HOOKS_H__

#include <stdlib.h>

/*
 * Test hooks (#295): the DUPEREMOVE_* environment variables the test suites use
 * to steer a run - interrupt it at a named point, fail a write, hold a worker
 * back, shrink an interval. They are listed once, in OANS_TEST_HOOK_LIST below,
 * read once by test_hooks_load(), and read in the code through test_hook().
 *
 * `make TEST_HOOKS=0` builds oans without them: test_hook() is then NULL,
 * so none can be set from outside, and the compiler drops the names and the
 * code that only a hook reaches. The default keeps them, since the integration
 * suite needs them; it skips what it cannot run on a binary built without
 * (`oans --version` says so). The unit suite always has them - it #includes the
 * sources and never sees the flag, so the default below applies.
 *
 * Not hooks, and in every build: DUPEREMOVE_SCAN_STATS (a diagnostic) and
 * DUPEREMOVE_NO_LAYOUT_COPY (the layout copy's kill switch), user-facing (the
 * man page's ENVIRONMENT), read by cli_parse() into struct options.
 */
#ifndef OANS_TEST_HOOKS
#define OANS_TEST_HOOKS 1
#endif

/*
 * Every hook, once. The name is DUPEREMOVE_ plus the entry, the id HOOK_ plus
 * it. scripts/lint-test-hooks.py checks this list against the integration
 * harness's TEST_HOOK_VARS, so a hook the suite sets but oans no longer reads
 * (or the reverse) fails `make lint`.
 */
#define OANS_TEST_HOOK_LIST(X)						\
	X(BLOCK_BATCH)							\
	X(CHECKPOINT_BYTES)						\
	X(CHECKPOINT_PAUSE)						\
	X(CHECKPOINT_STOP)						\
	X(DEDUPE_DELAY_MS)						\
	X(FIEMAP_UNSTABLE)						\
	X(FILES_PER_PASS)						\
	X(FORCE_FS_PROBE)						\
	X(HASH_AWAIT_FRAME)						\
	X(INTERRUPT_AFTER)						\
	X(INTERRUPT_AFTER_BATCHES)					\
	X(INTERRUPT_HOLD)						\
	X(INTERRUPT_SIGNAL)						\
	X(LISTING_REFRESH)						\
	X(OLD_HOLE_DIGESTS)						\
	X(POOL_SPAWN_FAIL)						\
	X(SEARCH_DELAY_MS)						\
	X(WRITE_FAIL_AT)						\
	X(WRITE_FAIL_LOSES_BATCH)

enum test_hook_id {
#define TEST_HOOK_ID(name) HOOK_##name,
	OANS_TEST_HOOK_LIST(TEST_HOOK_ID)
#undef TEST_HOOK_ID
	HOOK__COUNT
};

/*
 * Read every hook from the environment. main() calls it before any thread
 * starts, so the values are written once and then only read. A unit test that
 * sets a hook calls it again after setenv(). In a TEST_HOOKS=0 build it reads
 * nothing, and holds no hook name.
 */
void test_hooks_load(void);

/* The values test_hooks_load() read; use test_hook(), not this. */
extern const char *test_hook_values[HOOK__COUNT];

/* A hook's value as test_hooks_load() found it, or NULL when unset. */
static inline const char *test_hook(enum test_hook_id id)
{
#if OANS_TEST_HOOKS
	return test_hook_values[id];
#else
	(void)id;
	return NULL;
#endif
}

/*
 * Set *out from a hook that holds a number in [1, max]; leave it otherwise. A
 * hook written through a pointer like this also needs an `#if OANS_TEST_HOOKS`
 * constant for the code behind it to be provably dead without hooks.
 */
static inline void test_hook_uint(enum test_hook_id id, unsigned long max,
				  unsigned int *out)
{
	const char *env = test_hook(id);
	unsigned long v;

	if (!env)
		return;
	v = strtoul(env, NULL, 10);
	if (v > 0 && v <= max)
		*out = (unsigned int)v;
}

#endif	/* __TEST_HOOKS_H__ */
