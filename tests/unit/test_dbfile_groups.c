/*
 * The dedupe phase's whole-file pass (dbfile_groups.c): which groups it finds,
 * and what of each goes into which chunk. groups_open() and the order of one
 * group's rows are in test_dbfile.c.
 *
 * Compiled as part of tu_dbfile.c.
 */

/* The files of a random hashfile, and what the pass has to make of them. */
#define	GP_FILES	300
#define	GP_MAX_SEQ	6

/* A pass for generation 2, after a run that did 1. */
static const struct file_pass gp_two = { .lo = 1, .hi = 2 };

struct gp_file {
	int64_t			id;
	struct file_group_key	key;
	bool			digest;		/* or it has none */
	unsigned int		seq, flags, nr;
};

/* The election of FILES_TARGET_ORDER. */
static int gp_cmp_rank(const struct gp_file *a, const struct gp_file *b)
{
	const unsigned int first[] = { FILE_RO_SUBVOL, FILE_HAS_HOLE };

	for (unsigned int i = 0; i < ARRAY_SIZE(first); i++)
		if ((a->flags ^ b->flags) & first[i])
			return a->flags & first[i] ? -1 : 1;
	if (a->nr != b->nr)
		return a->nr < b->nr ? -1 : 1;
	return a->id < b->id ? -1 : 1;
}

static int gp_cmp_key(const void *a, const void *b)
{
	const struct file_group_key *x = a, *y = b;
	int d = memcmp(x->digest, y->digest, sizeof(x->digest));

	return d ? d : (x->size > y->size) - (x->size < y->size);
}

static void gp_fill(struct dbhandle *db, struct gp_file *f)
{
	uint64_t rnd = 1;

	for (unsigned int i = 0; i < GP_FILES; i++) {
		unsigned int r[7];
		char name[32];

		for (unsigned int k = 0; k < ARRAY_SIZE(r); k++) {
			rnd = rnd * 6364136223846793005ULL + 1442695040888963407ULL;
			r[k] = (unsigned int)(rnd >> 40);
		}
		f[i] = (struct gp_file){
			/* Large groups and small ones. */
			.key.size = r[1] % 3 ? 4096 : 8192,
			.digest = r[2] % 20 != 0,
			.seq = 1 + r[3] % GP_MAX_SEQ,
			.flags = (r[4] % 4 ? 0 : FILE_INLINED) |
				 (r[5] % 9 ? 0 : FILE_RO_SUBVOL) |
				 (r[5] % 7 ? 0 : FILE_HAS_HOLE),
			.nr = 1 + r[6] % 4,
		};
		snprintf(name, sizeof(name), "/gp/%u", i);
		if (f[i].digest) {
			unsigned int dg = r[0] % 2 ? r[0] / 2 % 4 : r[0] / 2 % 90;

			digest_of(f[i].key.digest, dg);
			f[i].id = put_dupe(db, name, 1 + i, dg, f[i].key.size,
					   f[i].seq, f[i].flags, f[i].nr);
		} else {
			f[i].id = put_row(db, name, 1 + i, 1, f[i].key.size,
					  f[i].seq);
		}
	}
}

static bool gp_in(const struct gp_file *f, const struct file_group_key *key)
{
	return f->digest && !(f->flags & FILE_INLINED) &&
	       file_group_key_eq(&f->key, key);
}

/*
 * The groups of a pass as "size target:member,member ..." in the order of their
 * keys, each once, from the array. How many they are, and what they cost, is
 * added to *groups and *bytes.
 */
static GString *gp_want(const struct gp_file *f, const struct file_pass *fp,
			uint64_t *groups, uint64_t *bytes)
{
	const unsigned int lo = fp->lo, hi = fp->hi;
	GString *out = g_string_new(NULL);
	struct file_group_key keys[GP_FILES];
	unsigned int nkeys = 0;

	for (unsigned int i = 0; i < GP_FILES; i++)
		if (f[i].digest)
			keys[nkeys++] = f[i].key;
	qsort(keys, nkeys, sizeof(keys[0]), gp_cmp_key);
	for (unsigned int k = 0; k < nkeys; k++) {
		const struct gp_file *target = NULL;
		unsigned int n = 0;
		bool move, any = false;

		if ((k && file_group_key_eq(&keys[k], &keys[k - 1])) ||
		    gp_cmp_key(&keys[k], &fp->after) <= 0)
			continue;
		for (unsigned int i = 0; i < GP_FILES; i++)
			if (gp_in(&f[i], &keys[k]) &&
			    (!target || gp_cmp_rank(&f[i], target) < 0))
				target = &f[i];
		if (!target)
			continue;
		for (unsigned int i = 0; i < GP_FILES; i++)
			any |= gp_in(&f[i], &keys[k]) && f[i].seq > lo &&
			       f[i].seq <= hi;
		if (!any)
			continue;
		/* A new target takes the older ones along (#272), also one that
		 * the pass itself does not cover. */
		move = target->seq > lo;
		for (unsigned int i = 0; i < GP_FILES; i++) {
			if (!gp_in(&f[i], &keys[k]) || &f[i] == target ||
			    f[i].seq > hi || (f[i].seq <= lo && !move))
				continue;
			if (!n++)
				g_string_append_printf(out, " %lld %lld:",
					(long long)keys[k].size,
					(long long)target->id);
			g_string_append_printf(out, "%s%lld", n > 1 ? "," : "",
					       (long long)f[i].id);
			*bytes += keys[k].size;
		}
		*groups += n > 0;
	}
	return out;
}

/* The same of what the pass hands over, a group's parts joined. */
struct gp_got {
	GString			*out;
	struct file_group_key	key;
	int64_t			target;
	unsigned int		rows;		/* of this chunk */
	unsigned int		chunks, largest;
};

static int gp_row(const struct dbfile_file_row *row, void *priv)
{
	struct gp_got *g = priv;
	struct file_group_key key = { .size = row->size };

	memcpy(key.digest, row->digest, sizeof(key.digest));
	if (!g->rows++ || !file_group_key_eq(&key, &g->key)) {
		/* A group, or one more part of the last: the target first. */
		if (g->target != row->fileid ||
		    !file_group_key_eq(&key, &g->key))
			g_string_append_printf(g->out, " %lld %lld:",
					       (long long)row->size,
					       (long long)row->fileid);
		g->key = key;
		g->target = row->fileid;
		return 0;
	}
	/* The next part of the same group in the same chunk. */
	if (row->fileid == g->target)
		return 0;
	g_string_append_printf(g->out, "%s%lld",
			       g->out->str[g->out->len - 1] == ':' ? "" : ",",
			       (long long)row->fileid);
	return 0;
}

static void gp_run(struct dbhandle *db, const struct file_pass *fp,
		   unsigned int max, bool few, struct gp_got *g)
{
	struct dbfile_file_pass *p = groups_open(db, fp, max, few);
	bool more = true;

	*g = (struct gp_got){ .out = g_string_new(NULL) };
	while (more) {
		g->rows = 0;
		if (dbfile_file_pass_next(p, gp_row, g, &more))
			abort();
		/* One that never ends is as wrong as one that ends early. */
		if (++g->chunks > 2 * GP_FILES)
			break;
		g->largest = MAX(g->largest, g->rows);
	}
	dbfile_file_pass_end(p);
}

/*
 * From the new files or from the walk, in one chunk or in many: every group with
 * a new file comes once, whole, with its target and in the order of its key, and
 * the work is what dbfile_count_dupe_work() counted.
 *
 * With the indexes of a real run: without them SQLite sorts, so the walk has
 * read all rows before the first one is asked for.
 */
MU_TEST(test_file_groups_every_way_loads_each_group_once) {
	static const struct file_pass pass[] = {
		{ .lo = 0, .hi = GP_MAX_SEQ }, { .lo = 2, .hi = GP_MAX_SEQ },
		{ .lo = GP_MAX_SEQ - 1, .hi = GP_MAX_SEQ },
		{ .lo = 1, .hi = 3 },
		{ .lo = GP_MAX_SEQ, .hi = GP_MAX_SEQ + 1 },
	};
	static const unsigned int max[] = { 1, 2, 7, 1000 };
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct gp_file f[GP_FILES];

	mu_check(dbfile_create_search_indexes(db) == 0);
	gp_fill(db, f);
	for (unsigned int i = 0; i < ARRAY_SIZE(pass); i++) {
		uint64_t groups, bytes = 0, n_groups = 0, counted;
		g_autoptr(GString) want = gp_want(f, &pass[i], &n_groups, &bytes);

		mu_check((want->len > 200) == (pass[i].lo < GP_MAX_SEQ));
		if (pass[i].hi >= GP_MAX_SEQ) {
			dbfile_count_dupe_work(db, &pass[i], 1, 0, true,
					       &groups, &counted);
			mu_check(counted == bytes);
			mu_check(groups == n_groups);
		}
		for (unsigned int m = 0; m < 2 * ARRAY_SIZE(max); m++) {
			unsigned int n = max[m / 2];
			g_autoptr(GString) out = NULL;
			struct gp_got got;

			gp_run(db, &pass[i], n, m % 2, &got);
			out = got.out;
			mu_assert_string_eq(want->str, out->str);
			/* The last one can start just below the limit. */
			mu_check(got.largest <= 2 * n);
			mu_check(n < 1000 || got.chunks == 1);
		}
	}
	exec(db, "delete from files");
	mu_check(dbfile_exec(db->db, DROP_SEARCH_INDEXES) == 0);
}

/*
 * A pass that was stopped after any of its groups: the rest of it has the groups
 * behind that one, as if the ones before were not there, and the pass after it
 * all that have a file scanned since. The estimate counts what the two hand over,
 * and a group that has work in both twice.
 */
MU_TEST(test_file_groups_the_rest_of_a_pass) {
	static const struct { unsigned int lo, hi; } gens[] = {
		{ 0, 4 }, { 2, 4 }, { 3, GP_MAX_SEQ }, { 0, GP_MAX_SEQ + 1 },
	};
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	struct gp_file f[GP_FILES];
	unsigned int none = 0;

	mu_check(dbfile_create_search_indexes(db) == 0);
	gp_fill(db, f);
	for (unsigned int i = 0; i < ARRAY_SIZE(gens) * GP_FILES; i += 3) {
		/* As file_passes() gives them, which is static in another
		 * translation unit. */
		const struct file_pass pass[2] = {
			{ .lo = gens[i % ARRAY_SIZE(gens)].lo,
			  .hi = gens[i % ARRAY_SIZE(gens)].hi,
			  .after = f[i / ARRAY_SIZE(gens)].key },
			{ .lo = gens[i % ARRAY_SIZE(gens)].hi,
			  .hi = GP_MAX_SEQ },
		};
		uint64_t groups = 0, bytes = 0, counted[2];
		g_autoptr(GString) want = gp_want(f, &pass[0], &groups, &bytes);
		g_autoptr(GString) after = gp_want(f, &pass[1], &groups, &bytes);

		dbfile_count_dupe_work(db, pass, 2, 0, true, &counted[0],
				       &counted[1]);
		mu_check(counted[0] == groups);
		mu_check(counted[1] == bytes);
		none += !want->len;
		for (unsigned int m = 0; m < 4; m++) {
			g_autoptr(GString) out = NULL;
			struct gp_got got;

			gp_run(db, &pass[0], m / 2 ? 1000 : 3, m % 2, &got);
			out = got.out;
			mu_assert_string_eq(want->str, out->str);
		}
	}
	mu_check(none > 0 && none < GP_FILES / 4);
	exec(db, "delete from files");
	mu_check(dbfile_exec(db->db, DROP_SEARCH_INDEXES) == 0);
}

/* A chunk's rows, and the last group that is done ("-": none) after it. */
static const char *gp_chunk(struct dbfile_file_pass *p, bool *more)
{
	static struct row_log log;
	struct file_group_key done;

	memset(&log, 0, sizeof(log));
	if (dbfile_file_pass_next(p, log_file_row, &log, more))
		abort();
	if (dbfile_file_pass_done(p, &done))
		snprintf(log.buf + log.len, sizeof(log.buf) - log.len, "|%llu",
			 (unsigned long long)done.size);
	else
		snprintf(log.buf + log.len, sizeof(log.buf) - log.len, "|-");
	return log.buf;
}

/*
 * A group of more members than a chunk may have comes in several, the target
 * first in each, and is done with the last of them. The one behind it follows
 * once, from the walk too, which has to find its place again in every chunk.
 */
MU_TEST(test_file_groups_a_split_group_keeps_its_target) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	char want[4][128];
	int64_t id[7];

	for (unsigned int i = 0; i < 5; i++) {
		g_autofree char *name = g_strdup_printf("%u", i);

		id[i] = put_dupe(db, name, 1 + i, 7, 4096, 2, 0, i == 3 ? 1 : 2);
	}
	id[5] = put_dupe(db, "5", 6, 7, 8192, 2, 0, 1);
	id[6] = put_dupe(db, "6", 7, 7, 8192, 2, 0, 1);

	/* 2 others and the target, 2 more, then the group behind it. */
	snprintf(want[0], sizeof(want[0]),
		 "%lld:4096=3+ %lld:4096=0+ %lld:4096=1+|-",
		 (long long)id[3], (long long)id[0], (long long)id[1]);
	snprintf(want[1], sizeof(want[1]),
		 "%lld:4096=3+ %lld:4096=2+ %lld:4096=4+|4096",
		 (long long)id[3], (long long)id[2], (long long)id[4]);
	snprintf(want[2], sizeof(want[2]), "%lld:8192=5+ %lld:8192=6+|8192",
		 (long long)id[5], (long long)id[6]);
	snprintf(want[3], sizeof(want[3]), "|8192");
	for (int few = 0; few < 2; few++) {
		_cleanup_(groups_end) struct dbfile_file_pass *p =
			groups_open(db, &gp_two, 2, few);

		for (unsigned int i = 0; i < ARRAY_SIZE(want); i++) {
			bool more;

			mu_assert_string_eq(want[i], gp_chunk(p, &more));
			mu_check(more == (i < 3));
		}
	}

	/* A group that just fits is not split, and one member alone is no
	 * group. */
	exec(db, "delete from files where filename = '6'");
	snprintf(want[0], sizeof(want[0]), "%lld:4096=3+ %lld:4096=0+ "
		 "%lld:4096=1+ %lld:4096=2+ %lld:4096=4+|4096",
		 (long long)id[3], (long long)id[0], (long long)id[1],
		 (long long)id[2], (long long)id[4]);
	for (int few = 0; few < 2; few++) {
		_cleanup_(groups_end) struct dbfile_file_pass *p =
			groups_open(db, &gp_two, 4, few);
		bool more;

		mu_assert_string_eq(want[0], gp_chunk(p, &more));
		mu_check(!p->split && p->ids->len == 0 && more);
		mu_assert_string_eq("|4096", gp_chunk(p, &more));
		mu_check(!more);
	}

	/* Nor does a large old group with one new member need parts. */
	exec(db, "update files set dedupe_seq = 1 where filename <> '4'");
	snprintf(want[0], sizeof(want[0]), "%lld:4096=3+ %lld:4096=4+|4096",
		 (long long)id[3], (long long)id[4]);
	for (int few = 0; few < 2; few++) {
		_cleanup_(groups_end) struct dbfile_file_pass *p =
			groups_open(db, &gp_two, 1, few);
		bool more;

		mu_assert_string_eq(want[0], gp_chunk(p, &more));
	}
}

/*
 * The dedupe of one part can find the target deleted, and drops its row. The
 * rest of the group then goes to the target it elects now, and so do the files
 * of that part: on a stand-in per part they would stay apart for good.
 */
MU_TEST(test_file_groups_a_split_group_starts_over_without_its_target) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(groups_end) struct dbfile_file_pass *p = NULL;
	char want[256];
	int64_t id[5];
	bool more;

	for (unsigned int i = 0; i < 5; i++) {
		g_autofree char *name = g_strdup_printf("%u", i);

		id[i] = put_dupe(db, name, 1 + i, 7, 4096, 2, 0, 5 - i);
	}
	p = groups_open(db, &gp_two, 2, false);
	snprintf(want, sizeof(want), "%lld:4096=4+ %lld:4096=0+ %lld:4096=1+|-",
		 (long long)id[4], (long long)id[0], (long long)id[1]);
	mu_assert_string_eq(want, gp_chunk(p, &more));

	exec(db, "delete from files where filename = '4'");
	snprintf(want, sizeof(want), "%lld:4096=3+ %lld:4096=0+ %lld:4096=1+|-",
		 (long long)id[3], (long long)id[0], (long long)id[1]);
	mu_assert_string_eq(want, gp_chunk(p, &more));

	/* A member that goes only leaves a gap. */
	exec(db, "delete from files where filename = '2'");
	mu_check(p->split != 0);
	mu_assert_string_eq("|4096", gp_chunk(p, &more));
	mu_check(!more);

	/* It starts over for two, and not with nobody left. */
	dbfile_file_pass_end(p);
	p = groups_open(db, &gp_two, 1, false);
	mu_check(strstr(gp_chunk(p, &more), "=3+ ") != NULL && more);
	exec(db, "delete from files where filename = '3'");
	snprintf(want, sizeof(want), "%lld:4096=1+ %lld:4096=0+|4096",
		 (long long)id[1], (long long)id[0]);
	mu_assert_string_eq(want, gp_chunk(p, &more));
	dbfile_file_pass_end(p);
	put_dupe(db, "3", 4, 7, 4096, 2, 0, 2);
	p = groups_open(db, &gp_two, 1, false);
	mu_check(strstr(gp_chunk(p, &more), "=3+ ") != NULL && more);
	exec(db, "delete from files where filename <> '1'");
	mu_assert_string_eq("|4096", gp_chunk(p, &more));
	mu_check(!more);
	dbfile_file_pass_end(p);
	for (unsigned int i = 2; i < 4; i++)
		put_dupe(db, i == 2 ? "2" : "3", 1 + i, 7, 4096, 2, 0, 2);
	p = groups_open(db, &gp_two, 1, false);
	gp_chunk(p, &more);
	mu_check(p->split != 0);
	exec(db, "delete from files");
	mu_assert_string_eq("|4096", gp_chunk(p, &more));
	mu_check(!more);
}

/*
 * Nor do the older members stay behind, which moved because the first target was
 * new (#272): some of them are on its storage and the others still on that of
 * the target before it. The one elected next is old, or new too, and all are
 * below the watermark, so this pass is the last to see them. The group after it
 * is old too, and only its new member moves.
 */
MU_TEST(test_file_groups_the_older_members_follow_a_target_that_went) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

	for (int n = 0; n < 4; n++) {
		_cleanup_(groups_end) struct dbfile_file_pass *p = NULL;
		char want[4][256];
		int64_t id[8];
		bool few = n & 1, more;

		/* The new file 4 is the target, then the 3, old or new. */
		for (unsigned int i = 0; i < ARRAY_SIZE(id); i++) {
			g_autofree char *name = g_strdup_printf("%d/%u", n, i);

			id[i] = put_dupe(db, name, 10 * n + i, 7 + i / 5, 4096,
					 i == 4 || i == 7 ||
					 (i == 3 && n > 1) ? 2 : 1, 0,
					 i == 7 ? 9 : 9 - i);
		}
		p = groups_open(db, &gp_two, 2, few);
		snprintf(want[0], sizeof(want[0]), "%lld:4096=%d/4+ "
			 "%lld:4096=%d/0+ %lld:4096=%d/1+|-",
			 (long long)id[4], n, (long long)id[0], n,
			 (long long)id[1], n);
		mu_assert_string_eq(want[0], gp_chunk(p, &more));
		exec(db, "delete from files where dedupe_seq = 2 and nr_extents = 5");

		snprintf(want[1], sizeof(want[1]), "%lld:4096=%d/3+ "
			 "%lld:4096=%d/0+ %lld:4096=%d/1+|-",
			 (long long)id[3], n, (long long)id[0], n,
			 (long long)id[1], n);
		mu_assert_string_eq(want[1], gp_chunk(p, &more));
		snprintf(want[2], sizeof(want[2]), "%lld:4096=%d/3+ "
			 "%lld:4096=%d/2+|4096",
			 (long long)id[3], n, (long long)id[2], n);
		mu_assert_string_eq(want[2], gp_chunk(p, &more));
		snprintf(want[3], sizeof(want[3]), "%lld:4096=%d/6+ "
			 "%lld:4096=%d/7+|4096",
			 (long long)id[6], n, (long long)id[7], n);
		mu_assert_string_eq(want[3], gp_chunk(p, &more));
		exec(db, "delete from files");
	}
}

/*
 * No snapshot is held from one chunk to the next: a reader's keeps every page
 * written since in the WAL (#261). Neither by a transaction nor by a statement
 * that was not reset.
 */
MU_TEST(test_file_groups_nothing_is_open_between_two_chunks) {
	char dir[PATH_MAX], *path;
	bool more[2], idle[2], busy[2];

	scratch_make(dir, "groups");
	path = g_strdup_printf("%s/h.db", dir);
	for (int few = 0; few < 2; few++) {
		struct dbhandle *w = dbfile_open_handle(path);
		struct dbhandle *r = dbfile_open_handle(path);
		struct dbfile_file_pass *p;
		int log, copied;

		if (!w || !r)
			abort();
		for (unsigned int i = 0; i < 8; i++) {
			g_autofree char *name = g_strdup_printf("%d/%u", few, i);

			put_dupe(w, name, 10 * few + i, i / 2 + 10 * few, 4096,
				 2, 0, 1);
		}
		p = groups_open(r, &gp_two, 2, few);
		gp_chunk(p, &more[few]);
		idle[few] = sqlite3_get_autocommit(r->db);
		for (sqlite3_stmt *s = sqlite3_next_stmt(r->db, NULL); s;
		     s = sqlite3_next_stmt(r->db, s))
			idle[few] &= !sqlite3_stmt_busy(s);
		put_row(w, few ? "more" : "one", 100 + few, 1, 4096, 2);
		if (sqlite3_wal_checkpoint_v2(w->db, NULL,
					      SQLITE_CHECKPOINT_PASSIVE, &log,
					      &copied))
			abort();
		busy[few] = log <= 0 || copied != log;
		dbfile_file_pass_end(p);
		dbfile_close_handle(r);
		dbfile_close_handle(w);
	}
	scratch_remove(dir);
	g_free(path);
	for (int few = 0; few < 2; few++)
		mu_check(more[few] && idle[few] && !busy[few]);
}

/*
 * The index of the groups does not say which files are inlined. The walk knows
 * without looking at their rows, or a tree of small files would cost a lookup
 * for each. An id beyond the bitmap costs that lookup and no memory. Nor does it
 * ask for a group without a new file, whatever was new before it.
 */
MU_TEST(test_file_groups_only_groups_with_work_cost_a_lookup) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	_cleanup_(groups_end) struct dbfile_file_pass *p = NULL;
	bool more;

	for (unsigned int i = 0; i < 200; i++) {
		g_autofree char *name = g_strdup_printf("%u", i);

		put_dupe(db, name, 1 + i, i / 4, 100, 2, FILE_INLINED, 1);
	}
	put_dupe(db, "alone", 300, 0, 200, 2, 0, 1);
	for (unsigned int i = 0; i < 20; i++) {
		g_autofree char *name = g_strdup_printf("old %u", i);

		put_dupe(db, name, 400 + i, i / 4, 300, 1, 0, 1);
	}
	/* The bitmap grows over a gap in the ids. */
	exec(db, "update files set id = id + 10000 where id > "
		 "(select min(id) + 100 from files)");
	p = groups_open(db, &gp_two, 1000, true);
	mu_assert_int_eq(0, (int)p->new_groups->len);
	dbfile_file_pass_end(p);
	p = groups_open(db, &gp_two, 1000, false);
	mu_assert_string_eq("|-", gp_chunk(p, &more));
	mu_assert_int_eq(0, sqlite3_stmt_status(p->target,
						SQLITE_STMTSTATUS_VM_STEP, 0));
	dbfile_file_pass_end(p);

	exec(db, "update files set id = id + 268435456");
	mu_check(MAX_INLINED_ID == 268435456);
	p = groups_open(db, &gp_two, 1000, false);
	mu_assert_int_eq(0, (int)p->inlined->len);
	mu_assert_string_eq("|100", gp_chunk(p, &more));
	mu_check(sqlite3_stmt_status(p->target, SQLITE_STMTSTATUS_VM_STEP, 0));
}

/* What a run costs that finds one new file in a group. */
struct gp_cost {
	int	pages;		/* asked of SQLite in all */
	int	election;	/* steps to the target */
	int	estimate[2];	/* pages: of the pass, and of its rest */
};

static int gp_pages(struct dbhandle *db)
{
	int hits, high;

	sqlite3_db_status(db->db, SQLITE_DBSTATUS_CACHE_HIT, &hits, &high, 1);
	return hits;
}

/* For a group of @members older ones, all with @flags. Zeros if it did not load
 * that file and the target. */
static struct gp_cost gp_cost(struct dbhandle *db, unsigned int group,
			      unsigned int members, unsigned int flags)
{
	_cleanup_(groups_end) struct dbfile_file_pass *p = NULL;
	struct file_pass fp = { .lo = group - 1, .hi = group };
	struct row_log log = {0};
	struct gp_cost cost;
	uint64_t groups, bytes;
	bool more;

	for (unsigned int i = 0; i < members; i++) {
		g_autofree char *name = g_strdup_printf("%u/%u", group, i);

		/* The last one stored is the target, the first one is new. The
		 * others are not in the order of the index, or one page would
		 * lead to the next. */
		put_dupe(db, name, group * 10000 + i, group, 12288,
			 i ? 3400 : group, flags,
			 i + 1 == members ? 1 : 2 + i * 7919 % 1009);
	}
	p = dbfile_file_pass_begin(db, &fp, 1024);
	if (!p || !p->new_groups)
		return (struct gp_cost){0};
	gp_pages(db);
	if (dbfile_file_pass_next(p, log_file_row, &log, &more) || log.n != 2)
		return (struct gp_cost){0};
	cost.pages = gp_pages(db);
	cost.election = sqlite3_stmt_status(p->target,
					    SQLITE_STMTSTATUS_VM_STEP, 0);
	for (unsigned int i = 0; i < 2; i++) {
		fp.after.size = i;		/* before any group */
		dbfile_count_dupe_work(db, &fp, 1, 0, true, &groups, &bytes);
		cost.estimate[i] = gp_pages(db);
		if (groups != 1 || bytes != 12288)
			return (struct gp_cost){0};
	}
	return cost;
}

/*
 * A new file of a large old group costs its own row and the target's. The others
 * are read from the index only, 1000 of them on some 30 pages: a million rows
 * all over the table took longer than the rest of a small rerun. Nor does the
 * estimate read them, which counts them only for a target that is new. Read-only
 * members are elected through an index of their own.
 */
MU_TEST(test_file_groups_a_new_file_reads_no_rows_of_its_old_group) {
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();
	static const unsigned int flags[] = { 0, FILE_RO_SUBVOL };

	mu_check(dbfile_create_search_indexes(db) == 0);
	for (unsigned int i = 0; i < ARRAY_SIZE(flags); i++) {
		struct gp_cost small = gp_cost(db, 3401 + 2 * i, 10, flags[i]);
		struct gp_cost large = gp_cost(db, 3402 + 2 * i, 1000, flags[i]);

		mu_check(small.pages > 0 && small.election > 0);
		mu_check(large.pages > 0);
		if (large.pages > small.pages + 200 ||
		    large.election > small.election + 100)
			printf("a new file of 10 members: %d pages, %d steps to "
			       "the target; of 1000: %d, %d; flags %u\n",
			       small.pages, small.election, large.pages,
			       large.election, flags[i]);
		for (unsigned int k = 0; k < 2; k++) {
			mu_check(small.estimate[k] > 0);
			if (large.estimate[k] > small.estimate[k] + 100)
				printf("its estimate: %d pages, not %d\n",
				       large.estimate[k], small.estimate[k]);
			mu_check(large.estimate[k] <= small.estimate[k] + 100);
		}
		mu_check(large.pages <= small.pages + 200);
		mu_check(large.election <= small.election + 100);
	}

	exec(db, "delete from files");
	mu_check(dbfile_exec(db->db, DROP_SEARCH_INDEXES) == 0);
}

/* A walk of the index costs its length, a lookup its new file. */
MU_TEST(test_file_groups_start_from_the_new_files_when_they_are_few) {
	static const struct { uint64_t new_files, files; bool few; } t[] = {
		{ 0, 0, true },
		{ ALWAYS_FEW, 0, true },	/* nobody counted the others */
		{ ALWAYS_FEW + 1, 16 * (ALWAYS_FEW + 1), true },
		{ ALWAYS_FEW + 1, 1000 * (ALWAYS_FEW + 1), true },
		{ ALWAYS_FEW + 1, 16 * (ALWAYS_FEW + 1) - 1, false },
		{ MAX_NEW_KEYS, 16 * MAX_NEW_KEYS, true },
		{ MAX_NEW_KEYS + 1, 100 * MAX_NEW_KEYS, false },
	};
	_cleanup_(dbfile_close_cleanup) struct dbhandle *db = memdb();

	for (unsigned int i = 0; i < ARRAY_SIZE(t); i++)
		mu_check(few_new_files(t[i].new_files, t[i].files) == t[i].few);

	put_dupe(db, "a", 1, 1, 4096, 1, 0, 1);
	/* In a first run every file is new. */
	for (unsigned int lo = 0; lo < 2; lo++) {
		struct dbfile_file_pass *p =
			dbfile_file_pass_begin(db, &(struct file_pass){
				.lo = lo, .hi = 2 }, 1000);
		bool few = p && p->new_groups;

		mu_check(p != NULL);
		dbfile_file_pass_end(p);
		mu_check(few == (lo > 0));
	}

	/* And with the counts of the hashfile. */
	for (unsigned int i = 2; i <= 16 * (ALWAYS_FEW + 1); i++) {
		g_autofree char *name = g_strdup_printf("%u", i);
		struct dbfile_file_pass *p;
		bool few;

		put_row(db, name, i, 1, 4096, i <= ALWAYS_FEW + 2 ? 2 : 1);
		if (i < 16 * (ALWAYS_FEW + 1) - 1)
			continue;
		p = dbfile_file_pass_begin(db, &gp_two, 1000);
		few = p && p->new_groups;
		mu_check(p != NULL);
		dbfile_file_pass_end(p);
		mu_check(few == (i == 16 * (ALWAYS_FEW + 1)));
	}
}

/* Aborts the statement running at the gp_fail_at-th step from here, once. */
static int gp_fail_at;

static int gp_fail_cb(void *unused [[maybe_unused]])
{
	return gp_fail_at > 0 && --gp_fail_at == 0;
}

/* All that a pass hands over, in chunks of 2, or false if it failed. */
static bool gp_all(struct dbhandle *db, struct row_log *log)
{
	struct dbfile_file_pass *p = dbfile_file_pass_begin(db, &gp_two, 2);
	bool more = p != NULL, ok = more;

	memset(log, 0, sizeof(*log));
	while (ok && more)
		ok = dbfile_file_pass_next(p, log_file_row, log, &more) == 0;
	if (!ok && more)		/* it says so only after a success */
		abort();
	dbfile_file_pass_end(p);
	return ok;
}

/*
 * A query that fails, whichever and wherever, is a failed pass, never one that
 * found less: the watermark would go past what is missing.
 */
MU_TEST(test_file_groups_a_failed_query_fails_the_pass) {
	bool swallowed = false, same = true;
	int steps[2] = {0};
	char *out, *err;
	struct capture c;

	capture_start(&c);
	for (int few = 0; few < 2; few++) {
		struct dbhandle *db = memdb();
		struct row_log want, got;

		/* Groups of 5, one member older in each; ALWAYS_FEW new files,
		 * or more. */
		for (unsigned int i = 0; i < (few ? 5 : 15); i++) {
			g_autofree char *name = g_strdup_printf("%u", i);

			put_dupe(db, name, 1 + i, i / 5, 4096, i % 5 ? 2 : 1,
				 i == 7 ? FILE_INLINED : 0, 2 - i % 2);
		}
		same &= gp_all(db, &want) && want.n > 4;
		sqlite3_progress_handler(db->db, 1, gp_fail_cb, NULL);
		do {
			bool ok;

			gp_fail_at = ++steps[few];
			ok = gp_all(db, &got);
			swallowed |= ok && !gp_fail_at;
		} while (!gp_fail_at);
		db_allow_queries(db);
		same &= !strcmp(want.buf, got.buf);
		dbfile_close_handle(db);
	}
	capture_stop(&c, &out, &err);
	g_free(out);
	g_free(err);

	mu_check(same);
	mu_check(!swallowed);
	mu_check(steps[0] > 100 && steps[1] > 100);
}
