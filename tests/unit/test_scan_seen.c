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

	/* Same ino in another subvol, or another ino here, is a different file
	 * and must not be reported as seen. */
	mu_check(scan_seen_inode(&s, 42, 8) == false);
	mu_check(scan_seen_inode(&s, 43, 7) == false);

	/* Values whose 64-bit fields are swapped must not alias each other. */
	scan_seen_mark_inode(&s, 7, 42);
	mu_check(scan_seen_inode(&s, 7, 42) == true);
	mu_check(scan_seen_inode(&s, 42, 7) == true);

	/* Stress the grow/rehash path (initial capacity is 1024): insert many
	 * distinct keys, then verify exact membership survives the resizes. */
	for (uint64_t n = 0; n < 5000; n++)
		scan_seen_mark_inode(&s, 1000 + n, n & 3);
	for (uint64_t n = 0; n < 5000; n++)
		mu_check(scan_seen_inode(&s, 1000 + n, n & 3) == true);
	mu_check(scan_seen_inode(&s, 1000 + 5000, 0) == false);	/* never inserted */
	mu_check(scan_seen_inode(&s, 999, 0) == false);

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
