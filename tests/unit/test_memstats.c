/*
 * The --debug memory statistics (#366): model_mem_stats() hands memstats.c
 * the model's counters, which it prints in the order oans always has. A type
 * left out, or its fields printed from the wrong counter, changes the text.
 *
 * Compiled as part of tu_dbfile.c, which #includes results-tree.c and
 * hash-tree.c; filerec.c's counters are linked from tu_filerec.c.
 */

MU_TEST(test_model_mem_stats_prints_every_type_in_order) {
	struct alloc_stats *const types[] = {
		&allocs_file_block, &allocs_dupe_blocks_list,
		&allocs_dupe_extents, &allocs_extent,
		&allocs_filerec, &allocs_filerec_token,
	};
	static const char *const names[] = {
		"file_block", "dupe_blocks_list", "dupe_extents", "extent",
		"filerec", "filerec_token",
	};
	const unsigned long sizes[] = {
		sizeof(struct file_block), sizeof(struct dupe_blocks_list),
		sizeof(struct dupe_extents), sizeof(struct extent),
		sizeof(struct filerec), sizeof(struct filerec_token),
	};
	unsigned long long saved_num[ARRAY_SIZE(types)];
	unsigned long long saved_max[ARRAY_SIZE(types)];
	GString *want = g_string_new("oans memory usage statistics:\n");
	struct capture c;
	char *out, *err;

	/* Distinct values per type and field, so a swap shows. Single-threaded
	 * here; the live counts are put back below. */
	for (size_t i = 0; i < ARRAY_SIZE(types); i++) {
		unsigned long long num = 3 + i, max = 100 + i;

		saved_num[i] = types[i]->num;
		saved_max[i] = types[i]->max;
		types[i]->num = num;
		types[i]->max = max;
		g_string_append_printf(want, "struct %s num: %llu sizeof: %lu "
				       "total: %llu max: %llu max total: %llu\n",
				       names[i], num, sizes[i], sizes[i] * num,
				       max, sizes[i] * max);
	}
	g_string_append(want, "Sqlite3 used: 7  highwater: 11\n");

	capture_start(&c);
	model_mem_stats(7, 11);
	capture_stop(&c, &out, &err);

	for (size_t i = 0; i < ARRAY_SIZE(types); i++) {
		types[i]->num = saved_num[i];
		types[i]->max = saved_max[i];
	}
	mu_assert_string_eq(want->str, out);
	mu_assert_string_eq("", err);
	g_free(out);
	g_free(err);
	g_string_free(want, TRUE);
}
