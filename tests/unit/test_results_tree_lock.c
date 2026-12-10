/*
 * A results tree's one lock policy (results-tree.h): tree_mutex guards the
 * tree's structure and counters for every change, insert and remove alike.
 *
 * Compiled as part of tu_dbfile.c, which routes results-tree.c's lock calls
 * through rt_lock()/rt_unlock() below.
 *
 * Two tests. The first is single-threaded and deterministic: the stand-ins
 * record the tree's shape at every unlock of its tree_mutex, and check at
 * every lock that nothing changed in between, so a removal, a cascade or a
 * counter moved outside the lock shows as a changed shape - no sanitizer and
 * no lucky interleaving needed, which is what lets the bug blocks in
 * scripts/mutate/bugs/results-tree.txt be caught by `make mutation-replay`.
 * The second runs inserters and removers on one tree at once, for the TSAN
 * leg, and checks the counts and the tree's order at the end.
 */

/* What tree_mutex guards, as seen from outside: the counters and the groups
 * actually linked into root. */
struct rt_shape {
	unsigned int		num_dupes;
	unsigned int		groups;
	unsigned long long	num_extents;
};

/* The tree under watch; NULL outside the first test. Other tests' trees (the
 * dedupe workers' among them) take the same stand-ins and only forward. */
static struct results_tree *_Atomic rt_watched;
/* Written and read with the watched tree's tree_mutex held. */
static struct rt_shape rt_at_unlock;
static unsigned int rt_locks;
static unsigned int rt_changed_unlocked;

static struct rt_shape rt_shape_of(const struct results_tree *res)
{
	struct rt_shape s = {
		.num_dupes	= res->num_dupes,
		.num_extents	= res->num_extents,
	};

	for (struct rb_node *n = rb_first(&res->root); n; n = rb_next(n))
		s.groups++;
	return s;
}

static bool rt_same(struct rt_shape a, struct rt_shape b)
{
	return a.num_dupes == b.num_dupes && a.groups == b.groups &&
	       a.num_extents == b.num_extents;
}

static struct results_tree *rt_watching(GMutex *m)
{
	struct results_tree *w = atomic_load_explicit(&rt_watched,
						      memory_order_relaxed);

	return w && m == &w->tree_mutex ? w : NULL;
}

static void rt_lock(GMutex *m)
{
	struct results_tree *w;

	g_mutex_lock(m);
	w = rt_watching(m);
	if (w) {
		rt_locks++;
		if (!rt_same(rt_shape_of(w), rt_at_unlock))
			rt_changed_unlocked++;
	}
}

static void rt_unlock(GMutex *m)
{
	struct results_tree *w = rt_watching(m);

	if (w)
		rt_at_unlock = rt_shape_of(w);
	g_mutex_unlock(m);
}

static void rt_watch(struct results_tree *res)
{
	rt_at_unlock = rt_shape_of(res);
	rt_locks = 0;
	rt_changed_unlocked = 0;
	atomic_store_explicit(&rt_watched, res, memory_order_relaxed);
}

/*
 * The watched tree's cleanup handler: stops the watch, then frees the tree. A
 * failed check returned from the test with rt_watched still pointing at its
 * stack, which every later lock of any results tree would read.
 */
static void rt_watch_end(struct results_tree *res)
{
	atomic_store_explicit(&rt_watched, NULL, memory_order_relaxed);
	free_results_tree(res);
}

/*
 * The call since the last rt_mark() took the tree's lock, and changed nothing
 * the lock guards while it was not held: not between two of its critical
 * sections, and not after the last one.
 */
static bool rt_only_under_lock(struct results_tree *res)
{
	return rt_locks > 0 && rt_changed_unlocked == 0 &&
	       rt_same(rt_shape_of(res), rt_at_unlock);
}

static void rt_mark(void)
{
	rt_locks = 0;
	rt_changed_unlocked = 0;
}

/* More distinct digests than digest_of()'s 256. */
static void rt_digest(unsigned char *out, unsigned int n)
{
	memset(out, 0xa5, DIGEST_LEN);
	memcpy(out, &n, sizeof(n));
}

static struct dupe_extents *rt_group(struct results_tree *res, unsigned int n)
{
	unsigned char d[DIGEST_LEN];

	rt_digest(d, n);
	return find_dupe_extents(res, d, PROP_LEN);
}

static struct extent *rt_first(struct dupe_extents *dext)
{
	return list_first_entry(&dext->de_extents, struct extent, e_list);
}

/*
 * Every change a results tree's counters and root see happens with its
 * tree_mutex held, and the remove side takes that lock itself: a member out
 * of a surviving group, the cascade that frees a pair's group, a whole group,
 * and both insert entry points for comparison. Before step 4.6 the removes
 * took no lock at all and relied on their callers holding a different,
 * process-wide one.
 */
MU_TEST(test_a_results_tree_changes_only_under_its_own_lock) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(rt_watch_end) struct results_tree res = {0};
	struct filerec *f[4];
	unsigned char d[DIGEST_LEN];
	struct filerec *recs[2];
	uint64_t soff[2] = { PROP_LEN * 8, PROP_LEN * 8 };
	uint64_t eoff[2] = { PROP_LEN * 9 - 1, PROP_LEN * 9 - 1 };

	free_all_filerecs();
	init_results_tree(&res);
	for (unsigned int i = 0; i < 4; i++)
		f[i] = mkfilerec((int64_t)i + 1);

	/* Group 1 of three, group 2 a pair, group 3 of three. */
	for (unsigned int g = 1; g <= 3; g++) {
		rt_digest(d, g);
		for (unsigned int i = 0; i < (g == 2 ? 2u : 3u); i++)
			mu_check(insert_one_result(&res, d, f[i], 0, PROP_LEN,
						   0) == 0);
	}
	mu_check(res.num_dupes == 3 && res.num_extents == 8);

	rt_watch(&res);

	/* An insert into a group that exists. */
	rt_mark();
	rt_digest(d, 1);
	mu_check(insert_one_result(&res, d, f[3], 0, PROP_LEN, 0) == 0);
	mu_check(rt_only_under_lock(&res));
	mu_check(res.num_dupes == 3 && res.num_extents == 9);

	/* A pair that makes a group of its own. */
	rt_mark();
	rt_digest(d, 4);
	recs[0] = f[0];
	recs[1] = f[1];
	mu_check(insert_result(&res, d, recs, soff, eoff) == 0);
	mu_check(rt_only_under_lock(&res));
	mu_check(res.num_dupes == 4 && res.num_extents == 11);

	/* A member out of a group that survives it. */
	rt_mark();
	mu_check(results_tree_remove_extent(&res, rt_first(rt_group(&res, 1)))
		 == 3);
	mu_check(rt_only_under_lock(&res));
	mu_check(res.num_dupes == 4 && res.num_extents == 10);

	/* A member out of a pair: the cascade takes the other and the group. */
	rt_mark();
	mu_check(results_tree_remove_extent(&res, rt_first(rt_group(&res, 2)))
		 == 0);
	mu_check(rt_only_under_lock(&res));
	mu_check(res.num_dupes == 3 && res.num_extents == 8);
	mu_check(rt_group(&res, 2) == NULL);

	/* A whole group, the way a worker drops one it finished. */
	rt_mark();
	results_tree_free_group(&res, rt_group(&res, 3));
	mu_check(rt_only_under_lock(&res));
	mu_check(res.num_dupes == 2 && res.num_extents == 5);
	mu_check(rt_group(&res, 3) == NULL);

	/* And the teardown. */
	rt_mark();
	free_results_tree(&res);
	mu_check(rt_only_under_lock(&res));
	mu_check(res.num_dupes == 0 && res.num_extents == 0);
	mu_check(RB_EMPTY_ROOT(&res.root));
}

#define RT_THREADS	3	/* inserters, and as many removers */
#define RT_GROUPS	300	/* groups each remover owns */
#define RT_NEW		400	/* groups the inserters build together */

struct rt_thread {
	struct results_tree	*res;
	struct filerec		**files;
	struct dupe_extents	**own;	/* a remover's groups */
	unsigned int		id;
	_Atomic bool		*go;
};

static void rt_wait(_Atomic bool *go)
{
	while (!atomic_load(go))
		g_thread_yield();
}

/*
 * Every inserter adds its own file to every new group, so the groups are
 * created by whichever thread gets there first (find_alloc_dext()'s second
 * look) and filled by all of them under de_mutex: the partial-mode search's
 * shape.
 */
static gpointer rt_inserter(gpointer arg)
{
	struct rt_thread *t = arg;
	unsigned char d[DIGEST_LEN];

	rt_wait(t->go);
	for (unsigned int g = 0; g < RT_NEW; g++) {
		rt_digest(d, 100000 + g);
		if (g % 2) {
			struct filerec *recs[2] = { t->files[t->id],
						    t->files[t->id] };
			uint64_t soff[2] = { 0, PROP_LEN * 2 };
			uint64_t eoff[2] = { PROP_LEN - 1, PROP_LEN * 3 - 1 };

			if (insert_result(t->res, d, recs, soff, eoff))
				abort();
		} else {
			if (insert_one_result(t->res, d, t->files[t->id], 0,
					      PROP_LEN, 0) ||
			    insert_one_result(t->res, d, t->files[t->id],
					      PROP_LEN * 2, PROP_LEN, 0))
				abort();
		}
	}
	return NULL;
}

/* A worker's two removals: member by member (the cull) or the whole group
 * (the end of a group's dedupe), each on groups only this thread owns. */
static gpointer rt_remover(gpointer arg)
{
	struct rt_thread *t = arg;

	rt_wait(t->go);
	for (unsigned int g = 0; g < RT_GROUPS; g++) {
		struct dupe_extents *dext = t->own[g];

		if (g % 2) {
			results_tree_free_group(t->res, dext);
			continue;
		}
		if (results_tree_remove_extent(t->res, rt_first(dext)) != 2 ||
		    results_tree_remove_extent(t->res, rt_first(dext)) != 0)
			abort();
	}
	return NULL;
}

/*
 * Inserts and removes on one tree from several threads at once. The dedupe
 * phase never does this today - a tree is filled before any of its groups is
 * pushed - but the lock policy is what makes it safe, and the TSAN leg
 * reports a race here when a remove skips tree_mutex. Without TSAN a missing
 * lock shows as a count or the tree's order going wrong, sometimes; the
 * deterministic check is the test above.
 */
MU_TEST(test_results_tree_inserts_and_removes_run_concurrently) {
	FILERECS_FREED_ON_RETURN;
	_cleanup_(free_results_tree) struct results_tree res = {0};
	struct filerec *files[RT_THREADS];
	static struct dupe_extents *own[RT_THREADS][RT_GROUPS];
	struct rt_thread t[2 * RT_THREADS];
	GThread *th[2 * RT_THREADS];
	_Atomic bool go = false;
	unsigned char d[DIGEST_LEN], prev[DIGEST_LEN];
	unsigned int groups = 0;
	unsigned long long members = 0;

	free_all_filerecs();
	init_results_tree(&res);
	for (unsigned int i = 0; i < RT_THREADS; i++)
		files[i] = mkfilerec((int64_t)i + 1);

	/* The removers' groups, three members each, loaded up front. */
	for (unsigned int r = 0; r < RT_THREADS; r++) {
		for (unsigned int g = 0; g < RT_GROUPS; g++) {
			rt_digest(d, r * RT_GROUPS + g);
			for (unsigned int i = 0; i < 3; i++)
				mu_check(insert_one_result(&res, d, files[i],
							   PROP_LEN * 4, PROP_LEN,
							   0) == 0);
			own[r][g] = find_dupe_extents(&res, d, PROP_LEN);
			mu_check(own[r][g] != NULL);
		}
	}
	mu_check(res.num_dupes == RT_THREADS * RT_GROUPS);

	for (unsigned int i = 0; i < 2 * RT_THREADS; i++) {
		t[i] = (struct rt_thread){
			.res	= &res,
			.files	= files,
			.own	= own[i % RT_THREADS],
			.id	= i % RT_THREADS,
			.go	= &go,
		};
		th[i] = g_thread_new("rt", i < RT_THREADS ? rt_inserter
							  : rt_remover, &t[i]);
	}
	atomic_store(&go, true);
	for (unsigned int i = 0; i < 2 * RT_THREADS; i++)
		g_thread_join(th[i]);

	/* Only the inserters' groups are left, each with two members per
	 * inserter. */
	mu_assert_int_eq(RT_NEW, res.num_dupes);
	mu_check(res.num_extents == (unsigned long long)RT_NEW * RT_THREADS * 2);

	/* The tree is intact: in key order, every node counted, and every
	 * group's three views of its members agree. */
	for (struct rb_node *n = rb_first(&res.root); n; n = rb_next(n)) {
		struct dupe_extents *g = rb_entry(n, struct dupe_extents,
						  de_node);
		struct extent *e;
		unsigned int listed = 0, in_tree = 0;

		mu_check(g->de_len == PROP_LEN);
		if (groups)
			mu_check(memcmp(prev, g->de_hash, DIGEST_LEN) < 0);
		memcpy(prev, g->de_hash, DIGEST_LEN);
		list_for_each_entry(e, &g->de_extents, e_list)
			listed++;
		for (struct rb_node *m = rb_first(&g->de_extents_root); m;
		     m = rb_next(m))
			in_tree++;
		mu_check(listed == g->de_num_dupes && in_tree == listed);
		mu_check(g->de_num_dupes == RT_THREADS * 2);
		groups++;
		members += g->de_num_dupes;
	}
	mu_assert_int_eq(RT_NEW, groups);
	mu_check(members == res.num_extents);
	for (unsigned int g = 0; g < RT_THREADS * RT_GROUPS; g++)
		mu_check(rt_group(&res, g) == NULL);
}
