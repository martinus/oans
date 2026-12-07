/*
 * memstats.c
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


#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>

#include "memstats.h"

void print_mem_stats(struct alloc_stats *const *types, size_t n,
		     uint64_t sqlite_used, uint64_t sqlite_highwater)
{
	printf("oans memory usage statistics:\n");
	for (size_t i = 0; i < n; i++) {
		unsigned long size = types[i]->size;
		unsigned long long num = types[i]->num, max = types[i]->max;

		printf("struct %s num: %llu sizeof: %lu total: %llu "
		       "max: %llu max total: %llu\n", types[i]->type,
		       num, size, size * num, max, size * max);
	}
	printf("Sqlite3 used: %"PRIu64"  highwater: %"PRIu64"\n",
	       sqlite_used, sqlite_highwater);
}
