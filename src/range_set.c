/*
 * A set of positions as sorted, disjoint ranges (range_set.h).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <glib.h>

#include "range_set.h"

#define RANGE_LEAF_MAX	256

/* A range's place: leaf[leaf].v[i]. Past the last one, leaf == nr_leaves. */
struct range_pos {
	size_t		leaf;
	unsigned int	i;
};

static bool at_end(const struct range_set *s, struct range_pos p)
{
	return p.leaf == s->nr_leaves;
}

static struct range *range_at(const struct range_set *s, struct range_pos p)
{
	return &s->leaf[p.leaf].v[p.i];
}

/* The first range that ends after `pos`. */
static struct range_pos find_after(const struct range_set *s, uint64_t pos)
{
	struct range_pos p = { 0, 0 };
	size_t lo = 0, hi = s->nr_leaves;
	const struct range_leaf *l;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		l = &s->leaf[mid];
		if (l->v[l->n - 1].end > pos)
			hi = mid;
		else
			lo = mid + 1;
	}
	p.leaf = lo;
	if (at_end(s, p))
		return p;

	l = &s->leaf[p.leaf];
	hi = l->n - 1;	/* the last one does */
	lo = 0;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;

		if (l->v[mid].end > pos)
			hi = mid;
		else
			lo = mid + 1;
	}
	p.i = (unsigned int)lo;
	return p;
}

/* A new, empty leaf before leaf `at`; the caller fills it. */
static struct range_leaf *insert_leaf(struct range_set *s, size_t at)
{
	if (s->nr_leaves == s->cap) {
		s->cap = s->cap ? 2 * s->cap : 1;
		s->leaf = g_renew(struct range_leaf, s->leaf, s->cap);
	}
	memmove(&s->leaf[at + 1], &s->leaf[at],
		(s->nr_leaves - at) * sizeof(*s->leaf));
	s->nr_leaves++;
	s->leaf[at] = (struct range_leaf){ 0 };
	return &s->leaf[at];
}

/* Insert `r` before the range at `p`; the caller keeps the order. */
static void insert_at(struct range_set *s, struct range_pos p, struct range r)
{
	struct range_leaf *l;

	/* Past the end: after the last range. */
	if (at_end(s, p) && s->nr_leaves) {
		p.leaf--;
		p.i = s->leaf[p.leaf].n;
	}
	if (!s->nr_leaves) {
		insert_leaf(s, 0);
	} else if (s->leaf[p.leaf].n == RANGE_LEAF_MAX) {
		/* Half of a full leaf moves on, but nothing where the set grows
		 * at its end: every leaf behind would stay half full. */
		struct range_leaf *next = insert_leaf(s, p.leaf + 1);

		l = &s->leaf[p.leaf];
		if (p.i < RANGE_LEAF_MAX) {
			next->n = next->cap = RANGE_LEAF_MAX / 2;
			next->v = g_new(struct range, next->cap);
			l->n -= next->n;
			memcpy(next->v, &l->v[l->n], next->n * sizeof(*next->v));
		}
		if (p.i > l->n || !next->n) {
			p.leaf++;
			p.i -= l->n;
		}
	}

	l = &s->leaf[p.leaf];
	if (l->n == l->cap) {
		l->cap = MIN(l->cap ? 2 * l->cap : 1, RANGE_LEAF_MAX);
		l->v = g_renew(struct range, l->v, l->cap);
	}
	memmove(&l->v[p.i + 1], &l->v[p.i], (l->n - p.i) * sizeof(*l->v));
	l->v[p.i] = r;
	l->n++;
}

static void delete_at(struct range_set *s, struct range_pos p)
{
	struct range_leaf *l = &s->leaf[p.leaf];

	l->n--;
	memmove(&l->v[p.i], &l->v[p.i + 1], (l->n - p.i) * sizeof(*l->v));
	if (l->n)
		return;
	g_free(l->v);
	s->nr_leaves--;
	memmove(l, l + 1, (s->nr_leaves - p.leaf) * sizeof(*l));
}

uint64_t range_set_add(struct range_set *s, uint64_t start, uint64_t end)
{
	struct range r = { start, end };
	uint64_t had = 0;

	if (start >= end)
		return 0;

	/* Take out every range it overlaps or touches, and put back the union. */
	for (;;) {
		struct range_pos p = find_after(s, start ? start - 1 : 0);
		struct range *o;

		if (at_end(s, p) || range_at(s, p)->start > end) {
			insert_at(s, p, r);
			return end - start - had;
		}
		o = range_at(s, p);
		if (o->start <= start && o->end >= end)
			return 0;
		had += MIN(o->end, end) - MAX(o->start, start);
		r.start = MIN(r.start, o->start);
		r.end = MAX(r.end, o->end);
		delete_at(s, p);
	}
}

uint64_t range_set_remove(struct range_set *s, uint64_t start, uint64_t end)
{
	uint64_t had = 0;

	while (start < end) {
		struct range_pos p = find_after(s, start);
		struct range o;

		if (at_end(s, p) || range_at(s, p)->start >= end)
			break;
		o = *range_at(s, p);
		had += MIN(o.end, end) - MAX(o.start, start);
		delete_at(s, p);
		if (o.start < start)
			insert_at(s, find_after(s, o.start),
				  (struct range){ o.start, start });
		if (o.end > end)
			insert_at(s, find_after(s, end),
				  (struct range){ end, o.end });
	}
	return had;
}

bool range_set_next(const struct range_set *s, uint64_t pos, struct range *out)
{
	struct range_pos p = find_after(s, pos);

	if (at_end(s, p))
		return false;
	*out = *range_at(s, p);
	return true;
}

bool range_set_empty(const struct range_set *s)
{
	return s->nr_leaves == 0;
}

void range_set_free(struct range_set *s)
{
	for (size_t i = 0; i < s->nr_leaves; i++)
		g_free(s->leaf[i].v);
	g_free(s->leaf);
	*s = (struct range_set){ 0 };
}
