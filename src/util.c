/*
 * util.c
 *
 * Copyright (C) 2014 SUSE except where noted.  All rights reserved.
 *
 * Code taken from btrfs-progs/util.c is:
 * Copyright (C) 2007 Oracle.  All rights reserved.
 * Copyright (C) 2008 Morey Roof.  All rights reserved.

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
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <inttypes.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/types.h>
#include <regex.h>
#include <dirent.h>
#include <unistd.h>
#include <limits.h>
#include <errno.h>

#include <glib.h>

#include "debug.h"
#include "util.h"

static struct timespec timer_start;

void start_timer(void)
{
	clock_gettime(CLOCK_MONOTONIC, &timer_start);
}

double elapsed_seconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - timer_start.tv_sec) +
	       (now.tv_nsec - timer_start.tv_nsec) / 1e9;
}

uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

int parse_size(const char *s, uint64_t *out)
{
	int i;
	char c;
	uint64_t mult = 1, v;

	for (i = 0; s && s[i] && isdigit(s[i]); i++) ;
	if (!i) {
		eprintf("Error: a size needs a number, \"%s\" found\n",
			s ? s : "");
		return -1;
	}

	if (s[i]) {
		c = tolower(s[i]);
		switch (c) {
		case 'e':
			mult *= 1024;
			/* fallthrough */
		case 'p':
			mult *= 1024;
			/* fallthrough */
		case 't':
			mult *= 1024;
			/* fallthrough */
		case 'g':
			mult *= 1024;
			/* fallthrough */
		case 'm':
			mult *= 1024;
			/* fallthrough */
		case 'k':
			mult *= 1024;
			/* fallthrough */
		case 'b':
			break;
		default:
			eprintf("Error: unknown size suffix '%c' in \"%s\"\n",
				s[i], s);
			return -1;
		}
	}
	if (s[i] && s[i+1]) {
		eprintf("Error: a size takes one suffix letter, \"%s\" found\n",
			s);
		return -1;
	}

	/*
	 * Neither the number nor the product may wrap (#284): `16E` used to
	 * come out as 0 and `20E` as 4 EiB.
	 */
	errno = 0;
	v = strtoull(s, NULL, 10);
	if (errno == ERANGE || v > UINT64_MAX / mult) {
		eprintf("Error: size \"%s\" does not fit in 64 bits\n", s);
		return -1;
	}
	*out = v * mult;
	return 0;
}

int num_digits(unsigned long long num)
{
	unsigned int digits = 0;

	while (num) {
		num /= 10;
		digits++;
	}
	return digits;
}

unsigned int get_num_cpus(void)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);

	if (n < 1)
		n = 1;
	dprintf("Detected %ld cpus.\n", n);
	return n;
}

int increase_limits(void) {
	struct rlimit cur_r;
	struct rlimit new_r;
	int ret;

	ret = getrlimit(RLIMIT_NOFILE, &cur_r);
	if (ret < 0)
		return -errno;

	new_r.rlim_cur = cur_r.rlim_max;
	new_r.rlim_max = cur_r.rlim_max;
	ret = setrlimit(RLIMIT_NOFILE, &new_r);

	if (ret < 0)
		return -errno;

	vprintf("Increased open file limit from %llu to %llu.\n",
		(unsigned long long)cur_r.rlim_cur,
		(unsigned long long)new_r.rlim_cur);
	return 0;
}

bool path_at_or_below(const char *path, const char *dir)
{
	size_t len = strlen(dir);

	return strncmp(path, dir, len) == 0 &&
	       (path[len] == '\0' || path[len] == '/' || !strcmp(dir, "/"));
}

char *absolute_path(const char *path)
{
	/* longpath-ok: an argument the user typed, never a walked name. */
	char *out = realpath(path, NULL);
	gchar *dir, *base, *lexical;
	char *rdir;

	if (out)
		return out;

	dir = g_path_get_dirname(path);
	base = g_path_get_basename(path);
	rdir = realpath(dir, NULL);	/* longpath-ok: as above. */
	if (rdir) {
		size_t n = strlen(rdir);

		if (asprintf(&out, "%s%s%s", rdir,
			     n && rdir[n - 1] == '/' ? "" : "/", base) < 0)
			out = NULL;
	} else {
		lexical = g_canonicalize_filename(path, NULL);
		out = strdup(lexical);
		g_free(lexical);
	}
	free(rdir);
	g_free(dir);
	g_free(base);
	return out;
}
