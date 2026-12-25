/*
 * The rules for a file's row (src/row_state.c), over every combination of flags:
 * there are 4096. Compiled as part of tu_row_state.c. That the SQL does the same
 * is in test_dbfile.c.
 */

#define ROW_FLAGS_END	(FILE_EXTENTS_KEPT << 1)

static unsigned int after(unsigned int flags, enum row_event event)
{
	struct row_change c = row_change(event);

	return (flags | c.set) & ~c.clear;
}

/* The table, spelled out: the other tests ask what follows from it. */
MU_TEST(test_row_state_each_event_changes_these_bits) {
	static const struct row_change want[] = {
		[ROW_EXTENTS_DROPPED]	= { 0, 0x0840 },
		[ROW_EXTENTS_KEPT]	= { 0x0840, 0 },
		[ROW_COPIES_GONE]	= { 0, 0x0800 },
		[ROW_BLOCKS_DROPPED]	= { 0, 0x0080 },
		[ROW_REFUSED]		= { 0x0020, 0 },
		[ROW_ACCEPTED]		= { 0, 0x0020 },
		[ROW_GOT_HOLE]		= { 0x0400, 0 },
		[ROW_LOST_HOLES]	= { 0, 0x0400 },
	};

	mu_assert_int_eq(ROW_EVENTS, (int)ARRAY_SIZE(want));
	for (unsigned int ev = 0; ev < ROW_EVENTS; ev++) {
		mu_assert_int_eq((int)want[ev].set, (int)row_change(ev).set);
		mu_assert_int_eq((int)want[ev].clear, (int)row_change(ev).clear);
	}
}

/* What the scan found out about the file is its to change, no event's. */
MU_TEST(test_row_state_events_leave_the_scans_findings) {
	const unsigned int findings = FILE_INLINED | FILE_RO_SUBVOL |
				      FILE_SCAN_CHECKED | FILE_HASH_KINDS_KNOWN;

	for (unsigned int ev = 0; ev < ROW_EVENTS; ev++) {
		struct row_change c = row_change(ev);

		mu_check(c.set | c.clear);
		mu_check(!(c.set & c.clear));
		mu_check(!((c.set | c.clear) & findings));
		mu_check((c.set | c.clear) < ROW_FLAGS_END);
	}
}

/* Rows that are kept are there: no event leaves the one bit without the other. */
MU_TEST(test_row_state_no_event_keeps_rows_the_file_has_not) {
	unsigned int bad = 0;

	for (unsigned int f = 0; f < ROW_FLAGS_END; f++) {
		if (f & FILE_EXTENTS_KEPT && !(f & FILE_EXTENT_HASHES))
			continue;
		for (unsigned int ev = 0; ev < ROW_EVENTS; ev++) {
			unsigned int g = after(f, ev);

			bad += g & FILE_EXTENTS_KEPT &&
			       !(g & FILE_EXTENT_HASHES);
		}
	}
	mu_check(bad == 0);
}

/*
 * A hashed file through a dedupe and the loss of its copies. Moved or not, it is
 * left to rehash_lone_files() and not hashed for the extents it lacks. One whose
 * rows stayed has them for the next extent pass, without being hashed.
 */
MU_TEST(test_row_state_a_deduped_file_waits_for_its_copies_to_go) {
	const unsigned int need = FILE_HASH_KINDS_KNOWN | FILE_EXTENT_HASHES;
	unsigned int bad = 0;

	for (unsigned int f = 0; f < ROW_FLAGS_END; f++) {
		unsigned int moved = after(f, ROW_EXTENTS_DROPPED);
		unsigned int kept = after(f, ROW_EXTENTS_KEPT);
		unsigned int lone = after(kept, ROW_COPIES_GONE);

		if (f & FILE_INLINED || !(f & FILE_HASH_KINDS_KNOWN))
			continue;
		bad += !row_was_deduped(moved, true);
		bad += !row_was_deduped(kept, true);
		bad += !row_has_hashes(moved, true, need);
		bad += !row_has_hashes(kept, true, need);
		bad += row_can_resume(moved, need);

		bad += row_was_deduped(lone, true);
		bad += !row_has_hashes(lone, true, need);
		bad += !(lone & FILE_EXTENT_HASHES);
	}
	mu_check(bad == 0);
}

/* Only the extent hashes can be missing without the file being hashed again, and
 * only from a file with a digest that is not inlined. */
MU_TEST(test_row_state_a_file_is_hashed_for_a_kind_it_lacks) {
	const unsigned int kinds[] = { 0, FILE_EXTENT_HASHES, FILE_BLOCK_HASHES,
				       FILE_EXTENT_HASHES | FILE_BLOCK_HASHES };
	unsigned int bad = 0;

	for (unsigned int f = 0; f < 2 * ROW_FLAGS_END; f++) {
		unsigned int flags = f / 2;
		bool digest = f & 1;

		for (unsigned int k = 0; k < ARRAY_SIZE(kinds); k++) {
			unsigned int need = FILE_HASH_KINDS_KNOWN | kinds[k];
			bool all = (flags & need) == need;
			bool dropped = digest && !(flags & FILE_INLINED) &&
				(flags | FILE_EXTENT_HASHES) == (flags | need);

			bad += row_can_resume(flags, need) != all;
			bad += row_has_hashes(flags, digest, need) !=
			       (all || dropped);
		}
		bad += row_was_deduped(flags, digest) && !digest;
		bad += row_was_deduped(flags, digest) && flags & FILE_INLINED;
	}
	mu_check(bad == 0);
	mu_check(!row_has_hashes(after(ROW_FLAGS_END - 1, ROW_BLOCKS_DROPPED),
				 true, FILE_BLOCK_HASHES));
}

/* The bits that only advise the next dedupe decide nothing about hashing. */
MU_TEST(test_row_state_a_refusal_or_a_hole_costs_no_hashing) {
	const enum row_event events[] = { ROW_REFUSED, ROW_ACCEPTED,
					  ROW_GOT_HOLE, ROW_LOST_HOLES };
	const unsigned int need = FILE_HASH_KINDS_KNOWN | FILE_EXTENT_HASHES;
	unsigned int bad = 0;

	for (unsigned int f = 0; f < ROW_FLAGS_END; f++) {
		for (unsigned int i = 0; i < ARRAY_SIZE(events); i++) {
			unsigned int g = after(f, events[i]);

			bad += row_was_deduped(f, true) !=
			       row_was_deduped(g, true);
			bad += row_has_hashes(f, true, need) !=
			       row_has_hashes(g, true, need);
			bad += row_may_keep_extents(f) !=
			       row_may_keep_extents(g);
		}
	}
	mu_check(bad == 0);
	mu_assert_int_eq(FILE_DEDUPE_REFUSED, after(0, ROW_REFUSED));
	mu_assert_int_eq(0, after(FILE_DEDUPE_REFUSED, ROW_ACCEPTED));
	mu_assert_int_eq(FILE_HAS_HOLE, after(0, ROW_GOT_HOLE));
	mu_assert_int_eq(0, after(FILE_HAS_HOLE, ROW_LOST_HOLES));
}

MU_TEST(test_row_state_a_snapshot_keeps_no_extent_rows) {
	const unsigned int known = FILE_HASH_KINDS_KNOWN;

	mu_check(row_may_keep_extents(known | FILE_EXTENT_HASHES));
	mu_check(!row_may_keep_extents(known | FILE_EXTENT_HASHES |
				       FILE_RO_SUBVOL));
	mu_check(!row_may_keep_extents(known));
	/* An older binary's row does not say. */
	mu_check(row_may_keep_extents(0));
	mu_check(!row_may_keep_extents(FILE_RO_SUBVOL));
}
