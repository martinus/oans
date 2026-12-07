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
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "ownership.h"

/*
 * Rudimentary tracking of object allocation. Use declare_alloc_tracking(type)
 * within the c file that owns the type, and declare_alloc_tracking_header(type)
 * in its header. print_mem_stats() prints the list of them a caller hands it
 * (model_mem_stats(), results-tree.h): this base module knows no model type.
 *
 * The producer allocates what dedupe workers free, so the counters are
 * atomics. Relaxed: they are statistics and order nothing else.
 *
 * free_<type>() poisons the object with 0xdb first in a build with ownership
 * checks (ownership.h): a filerec, group or extent read after its free then
 * holds garbage rather than its old, plausible fields.
 */
struct alloc_stats {
	const char			*type;	/* the struct's name */
	unsigned long			size;	/* sizeof(struct type) */
	_Atomic unsigned long long	num;	/* live now */
	_Atomic unsigned long long	max;	/* most live at once */
};

static inline void increment_counters(struct alloc_stats *s,
				      unsigned long long count)
{
	unsigned long long now = atomic_fetch_add_explicit(&s->num, count,
						memory_order_relaxed) + count;
	unsigned long long seen = atomic_load_explicit(&s->max,
						memory_order_relaxed);

	while (now > seen &&
	       !atomic_compare_exchange_weak_explicit(&s->max, &seen, now,
						memory_order_relaxed,
						memory_order_relaxed))
		;
}
static inline void decrement_counters(struct alloc_stats *s)
{
	atomic_fetch_sub_explicit(&s->num, 1, memory_order_relaxed);
}

#define declare_alloc_tracking(_type)					\
struct alloc_stats allocs_##_type = {					\
	.type = #_type, .size = sizeof(struct _type),			\
};									\
[[maybe_unused]] static inline struct _type *malloc_##_type(void)	\
{									\
	struct _type *t = malloc(sizeof(struct _type));			\
	if (t)								\
		increment_counters(&allocs_##_type, 1ULL);		\
	return t;							\
}									\
[[maybe_unused]] static inline struct _type *calloc_##_type(int n)	\
{									\
	struct _type *t = calloc(n, sizeof(struct _type));		\
	if (t)								\
		increment_counters(&allocs_##_type, n);			\
	return t;							\
}									\
static inline void free_##_type(struct _type *t)			\
{									\
	if (t) {							\
		decrement_counters(&allocs_##_type);			\
		ownership_poison(t, sizeof(struct _type));		\
		free(t);						\
	}								\
}

#define declare_alloc_tracking_header(_type)				\
extern struct alloc_stats allocs_##_type;

/*
 * Print `n` types' counters, in order, then SQLite's heap figures, which the
 * caller asks the hashfile for (dbfile_memory_usage()): a base module links
 * neither the model nor the hashfile layer.
 */
void print_mem_stats(struct alloc_stats *const *types, size_t n,
		     uint64_t sqlite_used, uint64_t sqlite_highwater);

#endif	/* __MEMSTATS_H__ */
