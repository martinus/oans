/*
 * The scan's seen-sets (src/scan_seen.c): the inodes it wrote a row for, and
 * the file ids it confirmed on disk.
 *
 * Compiled as part of tu_plain.c: scan_seen.c is linked, so only its public
 * API is reached.
 */
MU_TEST(test_seen_inode) {
	struct scan_seen s = {0};

	/*
	 * The scan skips a dirent whose (ino, subvol) was already written this
	 * scan (a further hardlink to one inode), which is how the batched
	 * writer avoids re-storing - and corrupting - a pending filerec. The
	 * match must be exact on both fields: a hash collision that reported a
	 * distinct inode as "seen" would silently drop a real file.
	 */
	scan_seen_init(&s);
	mu_check(s.inodes.keys != NULL);

	mu_check(scan_seen_inode(&s, 42, 7) == false);
	scan_seen_mark_inode(&s, 42, 7);
	mu_check(scan_seen_inode(&s, 42, 7) == true);	/* the hardlink is skipped */

	/* Same ino in another subvol, another ino here, or the two fields
	 * swapped, is a different file and must not be reported as seen. */
	mu_check(scan_seen_inode(&s, 42, 8) == false);
	mu_check(scan_seen_inode(&s, 43, 7) == false);
	mu_check(scan_seen_inode(&s, 7, 42) == false);

	scan_seen_free_inodes(&s);
}

/*
 * The file set the prune reads: a set bit means the walk confirmed that row's
 * file on disk, so a bit set for the wrong id would keep a deleted file's row
 * for good. Marking an id twice keeps it marked (two hardlinks to an
 * up-to-date file mark one row twice). It grows past its first 1024 words
 * keeping what it had, also for an id exactly at a doubled capacity, ignores
 * an id that is no rowid, and is empty again once freed.
 */
MU_TEST(test_seen_files) {
	struct scan_seen s = {0};
	const int64_t far = 1024 * 64 * 3 + 5;
	const int64_t edge = 1024 * 64 * 2;	/* the first bit of word 2048 */

	mu_check(!scan_seen_file(&s, 1));	/* empty: nothing seen */
	scan_seen_mark_file(&s, 40);
	scan_seen_mark_file(&s, 40);		/* a second hardlink */
	scan_seen_mark_file(&s, -1);
	mu_check(scan_seen_file(&s, 40));
	mu_check(!scan_seen_file(&s, 8));
	mu_check(!scan_seen_file(&s, 41));
	mu_check(!scan_seen_file(&s, -1));

	scan_seen_mark_file(&s, edge);
	mu_check(scan_seen_file(&s, edge));
	mu_check(!scan_seen_file(&s, edge - 1));

	scan_seen_mark_file(&s, far);
	mu_check(scan_seen_file(&s, far));
	mu_check(scan_seen_file(&s, 40));
	mu_check(!scan_seen_file(&s, far - 1));
	mu_check(!scan_seen_file(&s, far * 4));	/* past the set */

	scan_seen_free_files(&s);
	mu_check(!scan_seen_file(&s, 40));
	scan_seen_free_files(&s);		/* twice is safe */
}

static unsigned char *seen_digest(unsigned int n)
{
	static unsigned char d[DIGEST_LEN];

	memset(d, 0, sizeof(d));
	memcpy(d, &n, sizeof(n));
	return d;
}

/*
 * What is left of the deduped files the walk visits are those it saw no copy
 * of. The same file twice (below two roots) is no copy, one with its number in
 * another subvolume is. A file that is hashed again anyway is never left, and
 * makes its copy no lone one. All of it again past the first allocation.
 */
MU_TEST(test_seen_deduped_files_without_a_copy) {
	struct scan_seen s = {0};
	uint64_t ino[4] = {0}, subvol[4] = {0}, sum = 0;
	unsigned int n = 0, many = 0;
	size_t pos = 0;

	scan_seen_deduped(&s, seen_digest(1), 11, 5, true);
	scan_seen_deduped(&s, seen_digest(2), 12, 5, true);	/* a pair */
	scan_seen_deduped(&s, seen_digest(3), 13, 5, true);	/* twice */
	scan_seen_deduped(&s, seen_digest(2), 14, 5, true);
	scan_seen_deduped(&s, seen_digest(3), 13, 5, true);
	scan_seen_deduped(&s, seen_digest(4), 15, 5, true);	/* a pair */
	scan_seen_deduped(&s, seen_digest(4), 15, 6, true);
	scan_seen_deduped(&s, seen_digest(5), 16, 5, false);	/* changed */
	scan_seen_deduped(&s, seen_digest(6), 17, 5, false);	/* and its copy */
	scan_seen_deduped(&s, seen_digest(6), 18, 5, true);
	scan_seen_deduped(&s, seen_digest(7), 19, 5, true);	/* or before it */
	scan_seen_deduped(&s, seen_digest(7), 20, 5, false);
	while (n < 4 && scan_seen_next_lone(&s, &pos, &ino[n], &subvol[n]))
		n++;
	scan_seen_free_copies(&s);
	pos = 0;
	mu_check(!scan_seen_next_lone(&s, &pos, &ino[3], &subvol[3]));

	for (unsigned int i = 1; i <= 5000; i++)
		scan_seen_deduped(&s, seen_digest(i), i, 0, true);
	for (unsigned int i = 2; i <= 5000; i += 2)
		scan_seen_deduped(&s, seen_digest(i), 10000 + i, 0, true);
	pos = 0;
	while (scan_seen_next_lone(&s, &pos, &ino[3], &subvol[3])) {
		many++;
		sum += ino[3];
	}
	scan_seen_free_inodes(&s);

	mu_assert_int_eq(2, (int)n);
	mu_check(ino[0] == 11 && subvol[0] == 5);
	mu_check(ino[1] == 13 && subvol[1] == 5);
	mu_assert_int_eq(2500, (int)many);
	mu_check(sum == 2500 * 2500);
}
