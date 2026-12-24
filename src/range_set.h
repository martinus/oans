#ifndef	__RANGE_SET_H__
#define	__RANGE_SET_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * A set of 64-bit positions, stored as sorted ranges that neither overlap nor
 * touch. The dedupe phase keeps two kinds: the storage a run has freed
 * (struct dedupe_env), which can reach millions of ranges, and where one request has
 * data (struct dedupe_ctxt), mostly a single range.
 *
 * The ranges sit in sorted arrays of at most RANGE_LEAF_MAX, so a change moves
 * at most 4 KiB, and a range costs 16 bytes plus the arrays' slack: about 23
 * MB per million ranges added in random order, 16 MB in ascending order. A
 * tree node per range is 48.
 *
 * All zeroes is an empty set. Not locked: the caller owns that. Running out of
 * memory ends the program (g_malloc()).
 */
struct range {
	uint64_t	start;
	uint64_t	end;	/* exclusive */
};

struct range_leaf {
	struct range	*v;
	unsigned int	n;	/* never 0 */
	unsigned int	cap;
};

struct range_set {
	struct range_leaf	*leaf;
	size_t			nr_leaves;
	size_t			cap;
};

/* Add [start, end); returns how much of it was not in the set. */
uint64_t range_set_add(struct range_set *s, uint64_t start, uint64_t end);

/* Remove [start, end); returns how much of it was in the set. */
uint64_t range_set_remove(struct range_set *s, uint64_t start, uint64_t end);

/*
 * The first range that ends after `pos`: the one that holds it, or the next
 * one. False when there is none.
 */
bool range_set_next(const struct range_set *s, uint64_t pos, struct range *out);

bool range_set_empty(const struct range_set *s);
/* Empties the set, which can be used again. */
void range_set_free(struct range_set *s);

#endif	/* __RANGE_SET_H__ */
