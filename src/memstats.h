/*
 * memstats.h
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
 */

#ifndef	__MEMSTATS_H__
#define	__MEMSTATS_H__

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "ownership.h"

/*
 * Rudimentary tracking of object allocation. Use this within a c file
 * to declare the tracking variable and the print function body.
 *
 * In addition, memstats.h needs to declare an extern and function
 * prototype (see below) and print_mem_stats() in memstats.c needs an
 * update.
 *
 * The producer allocates what dedupe workers free, so the counters are
 * atomics. Relaxed: they are statistics and order nothing else.
 *
 * free_<type>() poisons the object with 0xdb first in a build with ownership
 * checks (ownership.h): a filerec, group or extent read after its free then
 * holds garbage rather than its old, plausible fields.
 */
static inline void increment_counters(_Atomic unsigned long long *num_type,
				      _Atomic unsigned long long *max_type,
				      unsigned long long count)
{
	unsigned long long now = atomic_fetch_add_explicit(num_type, count,
						memory_order_relaxed) + count;
	unsigned long long seen = atomic_load_explicit(max_type,
						memory_order_relaxed);

	while (now > seen &&
	       !atomic_compare_exchange_weak_explicit(max_type, &seen, now,
						memory_order_relaxed,
						memory_order_relaxed))
		;
}
static inline void decrement_counters(_Atomic unsigned long long *num_type)
{
	atomic_fetch_sub_explicit(num_type, 1, memory_order_relaxed);
}

#define declare_alloc_tracking(_type)					\
_Atomic unsigned long long num_##_type = 0;				\
_Atomic unsigned long long max_##_type = 0;				\
[[maybe_unused]] static inline struct _type *malloc_##_type(void)	\
{									\
	struct _type *t = malloc(sizeof(struct _type));			\
	if (t)								\
		increment_counters(&num_##_type, &max_##_type, 1ULL);	\
	return t;							\
}									\
[[maybe_unused]] static inline struct _type *calloc_##_type(int n)	\
{									\
	struct _type *t = calloc(n, sizeof(struct _type));		\
	if (t)								\
		increment_counters(&num_##_type, &max_##_type, n);	\
	return t;							\
}									\
static inline void free_##_type(struct _type *t)			\
{									\
	if (t) {							\
		decrement_counters(&num_##_type);			\
		ownership_poison(t, sizeof(struct _type));		\
		free(t);						\
	}								\
}									\
void show_allocs_##_type(void)						\
{									\
	long size = sizeof(struct _type);				\
	unsigned long long num = num_##_type, max = max_##_type;	\
	printf("struct " #_type " num: %llu sizeof: %lu total: %llu "	\
	       "max: %llu max total: %llu\n",				\
	       num, size, size * num, max, size * max);			\
}

#define declare_alloc_tracking_header(_type)				\
extern _Atomic unsigned long long num_##_type;				\
extern _Atomic unsigned long long max_##_type;				\
void show_allocs_##_type(void);

declare_alloc_tracking_header(file_block);
declare_alloc_tracking_header(dupe_blocks_list);
declare_alloc_tracking_header(dupe_extents);
declare_alloc_tracking_header(extent);
declare_alloc_tracking_header(filerec);
declare_alloc_tracking_header(filerec_token);
/*
 * Can be called anywhere we want to dump the above statistics. SQLite's heap
 * figures come from the caller (dbfile_memory_usage()), so this base module
 * needs no link to the hashfile layer.
 */
void print_mem_stats(uint64_t sqlite_used, uint64_t sqlite_highwater);

#endif	/* __MEMSTATS_H__ */
