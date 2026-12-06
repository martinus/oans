/*
 * A set of 128-bit keys with an optional int64_t per key (u128set.h).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include "u128set.h"

static inline size_t u128_hash(struct u128 key)
{
	/* splitmix64-style mix of both words into a slot index */
	uint64_t x = (key.lo * 0x9E3779B97F4A7C15ULL) ^
		     (key.hi + 0x9E3779B97F4A7C15ULL);

	x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
	x ^= x >> 27; x *= 0x94D049BB133111EBULL;
	return (size_t)(x ^ (x >> 31));
}

static inline bool slot_used(const uint64_t *used, size_t i)
{
	return (used[i >> 6] >> (i & 63)) & 1;
}

static inline bool u128_eq(struct u128 a, struct u128 b)
{
	return a.lo == b.lo && a.hi == b.hi;
}

/* Allocate the arrays for `cap` slots; false (nothing allocated) on OOM. */
static bool alloc_slots(struct u128set *s, size_t cap, bool with_vals)
{
	struct u128 *keys = calloc(cap, sizeof(*keys));
	uint64_t *used = calloc((cap + 63) / 64, sizeof(*used));
	int64_t *vals = with_vals ? calloc(cap, sizeof(*vals)) : NULL;

	if (!keys || !used || (with_vals && !vals)) {
		free(keys);
		free(used);
		free(vals);
		return false;
	}
	s->keys = keys;
	s->used = used;
	s->vals = vals;
	s->cap = cap;
	s->count = 0;
	return true;
}

bool u128set_init(struct u128set *s, size_t cap, bool with_vals)
{
	*s = (struct u128set){ 0 };
	return alloc_slots(s, cap, with_vals);
}

void u128set_free(struct u128set *s)
{
	free(s->keys);
	free(s->vals);
	free(s->used);
	*s = (struct u128set){ 0 };
}

bool u128set_find(const struct u128set *s, struct u128 key, int64_t *val)
{
	size_t mask, i;

	if (!s->cap)
		return false;
	mask = s->cap - 1;
	for (i = u128_hash(key) & mask; slot_used(s->used, i); i = (i + 1) & mask)
		if (u128_eq(s->keys[i], key)) {
			if (val && s->vals)
				*val = s->vals[i];
			return true;
		}
	return false;
}

/* Insert into a table known to have a free slot (caller ensures capacity). */
static void insert(struct u128set *s, struct u128 key, int64_t val)
{
	size_t mask = s->cap - 1;
	size_t i;

	for (i = u128_hash(key) & mask; slot_used(s->used, i); i = (i + 1) & mask)
		if (u128_eq(s->keys[i], key))
			return;			/* already present: first wins */
	s->keys[i] = key;
	if (s->vals)
		s->vals[i] = val;
	s->used[i >> 6] |= (uint64_t)1 << (i & 63);
	s->count++;
}

/* Double the table, rehashing; returns false (old table intact) on OOM. */
static bool grow(struct u128set *s)
{
	struct u128set old = *s;
	size_t i;

	if (!alloc_slots(s, old.cap * 2, old.vals != NULL))
		return false;
	for (i = 0; i < old.cap; i++)
		if (slot_used(old.used, i))
			insert(s, old.keys[i], old.vals ? old.vals[i] : 0);
	u128set_free(&old);
	return true;
}

bool u128set_add(struct u128set *s, struct u128 key, int64_t val)
{
	if (!s->cap)
		return false;
	/* Grow at ~70% load to keep probes short. If growth OOMs and the table
	 * would otherwise fill completely, skip the insert rather than risk a
	 * full-table probe loop. */
	if ((s->count + 1) * 10 >= s->cap * 7) {
		if (!grow(s) && s->count + 1 >= s->cap)
			return u128set_find(s, key, NULL);
	}
	insert(s, key, val);
	return true;
}
