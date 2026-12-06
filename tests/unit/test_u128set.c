/*
 * The 128-bit key set behind the scan's seen-inode set and its layout-copy
 * donor table (src/u128set.c).
 *
 * Compiled as part of tu_u128set.c, which #includes the source: the collision
 * tests pick their keys with the static u128_hash().
 */

static struct u128 k128(uint64_t lo, uint64_t hi)
{
	return (struct u128){ .lo = lo, .hi = hi };
}

/*
 * `n` distinct keys whose hash has all of the low 16 bits set: they share the
 * last slot of every table up to 65536 slots, so each one probes past the
 * others and wraps around to slot 0, at every capacity the grow test reaches.
 */
static void colliding_keys(struct u128 *out, size_t n)
{
	uint64_t lo = 1;

	for (size_t i = 0; i < n; lo++) {
		struct u128 k = k128(lo, 0x5eed);

		if ((u128_hash(k) & 0xffff) == 0xffff)
			out[i++] = k;
	}
}

MU_TEST(test_u128set_finds_what_was_added_and_nothing_else) {
	struct u128set s;

	mu_check(u128set_init(&s, 1024, false));
	mu_check(s.cap == 1024 && s.count == 0 && s.vals == NULL);

	mu_check(!u128set_find(&s, k128(42, 7), NULL));
	mu_check(u128set_add(&s, k128(42, 7), 0));
	mu_check(u128set_find(&s, k128(42, 7), NULL));
	mu_check(s.count == 1);

	/* A second add of the same key is no new member. */
	mu_check(u128set_add(&s, k128(42, 7), 0));
	mu_check(s.count == 1);

	/* Both words decide: one equal word is not a match, nor are the words
	 * swapped. */
	mu_check(!u128set_find(&s, k128(42, 8), NULL));
	mu_check(!u128set_find(&s, k128(43, 7), NULL));
	mu_check(!u128set_find(&s, k128(7, 42), NULL));

	/* Occupancy is a bitmap, not a reserved key: all zeroes and all ones
	 * are members like any other, and absent until added. */
	mu_check(!u128set_find(&s, k128(0, 0), NULL));
	mu_check(u128set_add(&s, k128(0, 0), 0));
	mu_check(u128set_find(&s, k128(0, 0), NULL));
	mu_check(!u128set_find(&s, k128(UINT64_MAX, UINT64_MAX), NULL));
	mu_check(u128set_add(&s, k128(UINT64_MAX, UINT64_MAX), 0));
	mu_check(u128set_find(&s, k128(UINT64_MAX, UINT64_MAX), NULL));
	mu_check(s.count == 3);

	u128set_free(&s);
	mu_check(s.keys == NULL && s.used == NULL && s.cap == 0);
}

MU_TEST(test_u128set_an_uninitialised_set_holds_nothing) {
	/* What the seen set is outside a scan: zeroed, so an add is refused
	 * and a lookup misses rather than probing a table that is not there. */
	struct u128set s = { 0 };
	int64_t v = -1;

	mu_check(!u128set_add(&s, k128(1, 2), 5));
	mu_check(!u128set_find(&s, k128(1, 2), &v));
	mu_check(v == -1);
	mu_check(s.count == 0);
	u128set_free(&s);		/* and freeing it is harmless */
}

MU_TEST(test_u128set_keeps_the_first_value) {
	/* The donor table: the first file registered for a layout is the one
	 * every later match copies from. */
	struct u128set s;
	int64_t v = -1;

	mu_check(u128set_init(&s, 1024, true));
	mu_check(s.vals != NULL);

	mu_check(u128set_add(&s, k128(9, 9), 5));
	mu_check(u128set_add(&s, k128(9, 9), 7));
	mu_check(u128set_find(&s, k128(9, 9), &v));
	mu_check(v == 5);
	mu_check(s.count == 1);

	/* A miss leaves the value alone; a hit with no place to put it is
	 * still a hit. */
	v = -1;
	mu_check(!u128set_find(&s, k128(9, 8), &v));
	mu_check(v == -1);
	mu_check(u128set_find(&s, k128(9, 9), NULL));

	/* The zero key carries a value like any other. */
	mu_check(u128set_add(&s, k128(0, 0), 11));
	mu_check(u128set_find(&s, k128(0, 0), &v));
	mu_check(v == 11);

	u128set_free(&s);
}

/*
 * The grow path: from 8 slots, past the 70% threshold eight times over, with a
 * cluster of keys that all want the same slot - the last one, so their probes
 * wrap. Every key must survive every rehash with its value, the load must stay
 * under the threshold, and keys never added must still miss.
 */
MU_TEST(test_u128set_survives_growing_with_colliding_keys) {
	enum { NCOLL = 24, NSPREAD = 1500 };
	struct u128 coll[NCOLL];
	struct u128set s;
	size_t added = 0;
	int64_t v;

	colliding_keys(coll, NCOLL);
	mu_check(u128set_init(&s, 8, true));

	for (size_t i = 0; i < NSPREAD; i++) {
		if (i < NCOLL) {
			mu_check(u128set_add(&s, coll[i], 100000 + (int64_t)i));
			added++;
		}
		mu_check(u128set_add(&s, k128(i, i & 3), (int64_t)i));
		added++;
		/* Grown before it passes 70%, only ever doubled, and not
		 * before half the size had reached 70%. */
		mu_check(s.count == added);
		mu_check(s.count * 10 < s.cap * 7);
		mu_check((s.cap & (s.cap - 1)) == 0);
		mu_check(s.cap == 8 || s.count * 10 >= s.cap / 2 * 7);
	}
	mu_check(s.cap >= 2048);

	for (size_t i = 0; i < NCOLL; i++) {
		v = -1;
		mu_check(u128set_find(&s, coll[i], &v));
		mu_check(v == 100000 + (int64_t)i);
	}
	for (size_t i = 0; i < NSPREAD; i++) {
		v = -1;
		mu_check(u128set_find(&s, k128(i, i & 3), &v));
		mu_check(v == (int64_t)i);
	}

	/* Never added: past the range, another subvolume, and a key that
	 * collides with the cluster without being in it. */
	struct u128 more[NCOLL + 1];

	colliding_keys(more, NCOLL + 1);
	mu_check(!u128set_find(&s, more[NCOLL], NULL));
	mu_check(!u128set_find(&s, k128(NSPREAD, NSPREAD & 3), NULL));
	mu_check(!u128set_find(&s, k128(5, 4), NULL));

	/* Duplicates after growing are still no new members. */
	mu_check(u128set_add(&s, coll[0], 1));
	mu_check(u128set_add(&s, k128(7, 3), 1));
	mu_check(s.count == added);
	mu_check(u128set_find(&s, coll[0], &v) && v == 100000);

	u128set_free(&s);
}
