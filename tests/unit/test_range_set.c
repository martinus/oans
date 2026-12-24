/*
 * The set of ranges behind the reclaimed storage and a request's data
 * (src/range_set.c). Compiled as part of tu_range_set.c.
 */

/* Every range in the set, in order: no two overlap or touch, no leaf is empty
 * or too large. Returns the bytes covered, UINT64_MAX when that fails. */
static uint64_t rset_total(const struct range_set *s)
{
	uint64_t total = 0, last = 0;
	bool first = true;

	for (size_t l = 0; l < s->nr_leaves; l++) {
		if (!s->leaf[l].n || s->leaf[l].n > RANGE_LEAF_MAX ||
		    s->leaf[l].n > s->leaf[l].cap)
			return UINT64_MAX;
		for (unsigned int i = 0; i < s->leaf[l].n; i++) {
			struct range r = s->leaf[l].v[i];

			if (r.start >= r.end || (!first && r.start <= last))
				return UINT64_MAX;
			first = false;
			last = r.end;
			total += r.end - r.start;
		}
	}
	return total;
}

static size_t rset_count(const struct range_set *s)
{
	size_t n = 0;

	for (size_t l = 0; l < s->nr_leaves; l++)
		n += s->leaf[l].n;
	return n;
}

MU_TEST(test_range_set_counts_each_position_once) {
	_cleanup_(range_set_free) struct range_set s = {0};
	struct range r;

	mu_check(range_set_empty(&s));
	mu_check(!range_set_next(&s, 0, &r));
	mu_check(range_set_add(&s, 100, 200) == 100);
	mu_check(!range_set_empty(&s));
	mu_check(range_set_add(&s, 100, 200) == 0);	/* the same again */
	mu_check(range_set_add(&s, 120, 180) == 0);	/* inside it */
	mu_check(range_set_add(&s, 150, 250) == 50);	/* over its end */
	mu_check(range_set_add(&s, 50, 120) == 50);	/* over its start */
	mu_check(range_set_add(&s, 300, 400) == 100);
	mu_check(range_set_add(&s, 7, 7) == 0);		/* nothing */
	mu_assert_int_eq(2, (int)rset_count(&s));
	mu_check(range_set_add(&s, 250, 300) == 50);	/* the gap: one range */
	mu_assert_int_eq(1, (int)rset_count(&s));
	mu_check(range_set_next(&s, 0, &r) && r.start == 50 && r.end == 400);

	mu_check(range_set_remove(&s, 100, 150) == 50);	/* splits it */
	mu_assert_int_eq(2, (int)rset_count(&s));
	mu_check(range_set_next(&s, 99, &r) && r.start == 50 && r.end == 100);
	mu_check(range_set_next(&s, 100, &r) && r.start == 150 && r.end == 400);
	mu_check(!range_set_next(&s, 400, &r));
	mu_check(range_set_remove(&s, 100, 150) == 0);
	mu_check(range_set_remove(&s, 0, UINT64_MAX) == 300);
	mu_check(range_set_empty(&s));

	/* The ends of the number line. */
	mu_check(range_set_add(&s, 0, 1) == 1);
	mu_check(range_set_add(&s, UINT64_MAX - 1, UINT64_MAX) == 1);
	mu_check(range_set_next(&s, 0, &r) && r.start == 0 && r.end == 1);
	mu_check(range_set_next(&s, 1, &r) && r.end == UINT64_MAX);

	range_set_free(&s);
	mu_check(range_set_empty(&s));
	mu_check(range_set_add(&s, 5, 9) == 4);
}

/*
 * Against a flag per position: what add and remove return, and what next()
 * finds. Runs of adds fill several leaves (the span holds ~4 of them at one
 * range every other position), and removes empty them again.
 */
MU_TEST(test_prop_range_set_is_a_set_of_positions) {
	enum { SPAN = 2048 };
	declare_prop(p, 12);

	while (prop_next(&p)) {
		_cleanup_(range_set_free) struct range_set s = {0};
		static bool in[SPAN];
		uint64_t max = prop_chance(&p, 2) ? 2 : 40;
		uint64_t total = 0;

		memset(in, 0, sizeof(in));
		for (unsigned int op = 0; op < 3000; op++) {
			uint64_t a = prop_below(&p, SPAN);
			uint64_t width = prop_below(&p, max);
			uint64_t b = MIN(a + width, SPAN);
			/* Grows for the first half, shrinks after. */
			bool add = prop_chance(&p, 5) ? op >= 1500 : op < 1500;
			uint64_t want = 0, got;
			struct range r;

			for (uint64_t k = a; k < b; k++) {
				want += in[k] != add;
				in[k] = add;
			}
			got = add ? range_set_add(&s, a, b) :
				    range_set_remove(&s, a, b);
			prop_check(&p, got == want);
			total = add ? total + want : total - want;

			for (a = prop_below(&p, SPAN); a < SPAN && !in[a]; a++)
				;
			prop_check(&p, range_set_next(&s, a, &r) == (a < SPAN));
			if (a < SPAN)
				prop_check(&p, r.start <= a && r.end > a &&
					   (r.end == SPAN || !in[r.end]) &&
					   (!r.start || !in[r.start - 1]));
		}
		prop_check(&p, rset_total(&s) == total);
	}
}

/* Leaves split where they are full, and ranges added in ascending order leave
 * them full: a run's freed storage and a file's data mostly come that way. */
MU_TEST(test_range_set_fills_its_leaves) {
	enum { N = 10 * RANGE_LEAF_MAX };
	_cleanup_(range_set_free) struct range_set up = {0}, down = {0};

	for (uint64_t i = 0; i < N; i++) {
		mu_check(range_set_add(&up, 2 * i, 2 * i + 1) == 1);
		mu_check(range_set_add(&down, 2 * (N - i), 2 * (N - i) + 1) == 1);
	}
	mu_assert_int_eq(10, (int)up.nr_leaves);
	mu_check(rset_total(&up) == N);
	mu_check(rset_total(&down) == N);
	mu_check(down.nr_leaves < 25);

	/* One add takes them all in. */
	mu_check(range_set_add(&up, 0, 2 * N) == N);
	mu_assert_int_eq(1, (int)rset_count(&up));
	mu_assert_int_eq(1, (int)up.nr_leaves);
}
