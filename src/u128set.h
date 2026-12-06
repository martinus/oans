#ifndef	__U128SET_H__
#define	__U128SET_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * A set of 128-bit keys, optionally mapping each to an int64_t: the scan's
 * seen-inode set ((ino, subvol), no value) and its layout-copy donor table
 * (a 128-bit layout digest -> file id) are both one of these.
 *
 * Open-addressed with linear probing, keys inline, occupancy in a bitmap
 * rather than a reserved key, so every key - all zeroes included - is a valid
 * member. A GHashTable node plus a malloc per entry is ~50 B where the entry
 * itself is 16 (24 with a value), and the scan keeps one entry per file.
 * Probes compare the full key, so a lookup has no false positives.
 *
 * Not locked: the caller owns that (the seen set has a single consumer, the
 * donor table a mutex).
 */
struct u128 {
	uint64_t	lo;
	uint64_t	hi;
};

struct u128set {
	struct u128	*keys;	/* cap slots; occupancy in used */
	int64_t		*vals;	/* cap values, or NULL for a plain set */
	uint64_t	*used;	/* occupied bitmap, 1 bit per slot */
	size_t		cap;	/* power of two, 0 == not initialised */
	size_t		count;
	/*
	 * When growing fails, refuse an add at the growth point instead of
	 * filling the table. Set it after u128set_init() where losing a member
	 * costs nothing but time (the donor table: a lost donor is hashed the
	 * normal way) and a nearly full table would make every missing-key
	 * lookup walk it under a lock.
	 */
	bool		lossy;
};

/*
 * Allocate `cap` slots (a power of two), with a value per slot when
 * `with_vals`. False on OOM, leaving the set empty and unusable: every add is
 * then refused and every lookup misses.
 */
bool u128set_init(struct u128set *s, size_t cap, bool with_vals);
void u128set_free(struct u128set *s);

/*
 * Whether `key` is in the set; on a hit, and when the set has values and
 * `val` is not NULL, *val is the value it was added with.
 */
bool u128set_find(const struct u128set *s, struct u128 key, int64_t *val);

/*
 * Add `key` (with `val` when the set has values; ignored otherwise). A key
 * already present keeps its first value. Grows at ~70% load; if growth OOMs,
 * the add is refused when the set is `lossy`, and otherwise still goes in
 * while that leaves a free slot, so a probe always ends. True when `key` is
 * in the set afterwards.
 */
bool u128set_add(struct u128set *s, struct u128 key, int64_t val);

#endif	/* __U128SET_H__ */
