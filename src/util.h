/*
 * util.h
 *
 * Copyright (C) 2016 SUSE.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * Authors: Mark Fasheh <mfasheh@suse.de>
 */

#ifndef	__UTIL_H__
#define	__UTIL_H__

#include <stdlib.h>
#include <stdbool.h>
#include <dirent.h>
#include <stdint.h>
#include <sys/time.h>
#include <unistd.h>
#include <uuid/uuid.h>

/*
 * A file's time in nanoseconds, as the hashfile stores an mtime. Computed
 * unsigned and may wrap: a time past 2262 or before 1677 does not fit a signed
 * 64-bit count, and clamping would give every such file one mtime and hide its
 * changes. So a stored one is compared for equality only.
 */
static inline uint64_t time_ns(int64_t sec, uint32_t nsec)
{
	return (uint64_t)sec * 1000000000 + nsec;
}

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

/*
 * Code for parsing and printing human readable numbers is taken from
 * btrfs-progs/util.c and modified locally to suit my purposes.
 */
/*
 * A size with an optional one-letter binary suffix (k, m, g, t, p, e, or b for
 * bytes), into *out. Returns 0, or -1 having said what is wrong; the caller's
 * exit status is then 1, like any other bad option (#284: it used to exit 50 or
 * 51 by itself, and wrap on overflow).
 */
int parse_size(const char *s, uint64_t *out);

/*
 * `path` spelled the way the walk stores paths: absolute, with symlinks
 * resolved. realpath() when it exists; otherwise its resolved directory plus
 * the last component (a file already gone from disk); otherwise the path made
 * absolute against the current directory, lexically. So a relative --hashfile
 * or `-R` argument names the same string the hashfile holds (#282). Free with
 * free(); NULL only when out of memory.
 */
char *absolute_path(const char *path);

/*
 * Whether `path` is `dir` or lies below it, and not merely shares its prefix
 * ("/data" and "/database"). `dir` has no trailing slash, except for "/".
 */
bool path_at_or_below(const char *path, const char *dir);

/* Monotonic seconds since the process recorded its start (see start_timer). */
void start_timer(void);
double elapsed_seconds(void);

/* Monotonic wall-clock nanoseconds, for ad-hoc interval timing. */
uint64_t mono_ns(void);

int num_digits(unsigned long long num);

/* Online logical CPU count (at least 1). */
unsigned int get_num_cpus(void);

/* Bump up maximum open file limit. */
int increase_limits(void);

/* qsort/bsearch over a plain uint64_t array. */
static inline int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

#define _cleanup_(x) __attribute__((cleanup(x)))
static inline void freep(void *p)
{
	free(*(void**) p);
}

static inline void closedirectory(DIR **p)
{
	if (*p)
		closedir(*p);
}

static inline void closefd(int *fd)
{
	if (*fd >= 0)
		close(*fd);
}

#endif	/* __UTIL_H__ */
