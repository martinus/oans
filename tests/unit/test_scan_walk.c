/*
 * The parallel directory walk (src/scan_walk.c) on a real tree.
 *
 * Compiled as part of tu_interrupt.c, which #includes interrupt.c and
 * scan_walk.c: a walk stopped by Ctrl-C needs the interrupt flag put back
 * afterwards (intr_reset()), and the walk is the first of the loops #201 taught
 * to unwind.
 *
 * What can go wrong here is termination: the walk ends when a counter of
 * queued directories reaches zero, and a stop (an abort, an interrupt, a lost
 * batch) must still let it reach zero, or the consumer blocks on an empty queue
 * for good. A hang fails the test rather than stalling the suite: every walk
 * runs under an alarm whose handler names the test and exits.
 *
 * Every assertion is made after the walk is joined and the tree removed:
 * mu_check() returns from the test, and walkers left running would outlive it.
 */

#include <ftw.h>
#include <sched.h>

/* --------------------------------------------------------------- the tree */

static void wt_touch(const char *dir, const char *name)
{
	char path[PATH_MAX];
	int fd;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0)
		abort();
	close(fd);
}

/*
 * `files` files in `dir`, and below it `fanout` subdirectories built the same
 * way, `depth` levels deep. Returns the number of files made.
 */
static unsigned int wt_fill(const char *dir, unsigned int fanout,
			    unsigned int depth, unsigned int files)
{
	unsigned int made = files;
	char sub[PATH_MAX];

	for (unsigned int i = 0; i < files; i++) {
		char name[32];

		snprintf(name, sizeof(name), "f%u", i);
		wt_touch(dir, name);
	}
	if (!depth)
		return made;
	for (unsigned int i = 0; i < fanout; i++) {
		snprintf(sub, sizeof(sub), "%s/d%u", dir, i);
		if (mkdir(sub, 0755))
			abort();
		made += wt_fill(sub, fanout, depth - 1, files);
	}
	return made;
}

/* A fresh, empty, absolute directory on the suite's scratch filesystem. */
static char *wt_mkroot(void)
{
	char tmpl[PATH_MAX];
	char *root;

	snprintf(tmpl, sizeof(tmpl), "%s/oans-walk-XXXXXX", test_scratch_dir());
	if (!mkdtemp(tmpl))
		abort();
	root = realpath(tmpl, NULL);	/* the walk wants an absolute path */
	if (!root)
		abort();
	return root;
}

static int wt_rm_one(const char *path, const struct stat *st, int type,
		     struct FTW *ftw)
{
	(void)st; (void)type; (void)ftw;
	return remove(path);
}

static void wt_rmroot(char *root)
{
	if (nftw(root, wt_rm_one, 16, FTW_DEPTH | FTW_PHYS))
		abort();
	free(root);
}

/* ------------------------------------------------------- the walk's caller */

static size_t wt_rootlen;
static _Atomic unsigned int wt_admitted_dirs;
/* Where the walkers count what they skip. */
static struct scan_stats wt_stats;
/* The walk every test runs: one at a time, reused as file_scan.c reuses its. */
static struct scan_walk wt_w;
static _Atomic bool wt_gate_open;
static _Atomic bool wt_stop_flag;
/* wt_admit_held(): the regular files admitted, which one to hold, and when. */
static _Atomic unsigned int wt_files_admitted;
static _Atomic unsigned int wt_hold_at;
static _Atomic bool wt_holding;

/* True for a path in a subdirectory of the root, not in the root itself. */
static bool wt_below_root(const char *path)
{
	return strchr(path + wt_rootlen + 1, '/') != NULL;
}

/* Counts the directories it admits in its context, &wt_admitted_dirs. */
static bool wt_admit(const char *path, const struct statx *st, void *ctx)
{
	_Atomic unsigned int *admitted_dirs = ctx;

	(void)path;
	if (S_ISDIR(st->stx_mode))
		atomic_fetch_add(admitted_dirs, 1);
	return true;
}

/*
 * Holds every walker that reaches a file below the root until the test opens
 * the gate, so a stop lands while the walkers are mid-walk, not after.
 */
static bool wt_admit_gated(const char *path, const struct statx *st,
			   void *ctx)
{
	if (S_ISREG(st->stx_mode) && wt_below_root(path))
		while (!atomic_load(&wt_gate_open))
			sched_yield();
	return wt_admit(path, st, ctx);
}

/*
 * Holds the walker at the wt_hold_at-th regular file it admits, before the
 * file joins its chain, until the test opens the gate; wt_holding says the
 * walker got there.
 */
static bool wt_admit_held(const char *path, const struct statx *st,
			  void *ctx)
{
	if (S_ISREG(st->stx_mode) &&
	    atomic_fetch_add(&wt_files_admitted, 1) + 1 ==
	    atomic_load(&wt_hold_at)) {
		atomic_store(&wt_holding, true);
		while (!atomic_load(&wt_gate_open))
			sched_yield();
	}
	return wt_admit(path, st, ctx);
}

static bool wt_stopped(void *ctx)
{
	(void)ctx;
	return atomic_load(&wt_stop_flag);
}

static const struct scan_walk_ops wt_ops = { .admit = wt_admit };
static const struct scan_walk_ops wt_gated_ops = {
	.admit = wt_admit_gated,
	.stopped = wt_stopped,
};
static const struct scan_walk_ops wt_held_ops = { .admit = wt_admit_held };

static void wt_reset(const char *root)
{
	wt_rootlen = root ? strlen(root) : 0;
	atomic_store(&wt_admitted_dirs, 0);
	atomic_store(&wt_gate_open, false);
	atomic_store(&wt_stop_flag, false);
	atomic_store(&wt_files_admitted, 0);
	atomic_store(&wt_hold_at, 0);
	atomic_store(&wt_holding, false);
}

/* Wait until every file of the walk is queued, its end behind them. */
static void wt_wait_for_the_end(void)
{
	bool ended = false;

	while (!ended) {
		g_mutex_lock(&wt_w.fileq.lock);
		ended = wt_w.fileq.ended;
		g_mutex_unlock(&wt_w.fileq.lock);
		if (!ended)
			g_thread_yield();
	}
}

/* What the consumer saw. */
struct wt_seen {
	unsigned int files;	/* items handed over */
	unsigned int dups;	/* of those, paths seen before */
	unsigned int bad;	/* not a regular file under the root */
	unsigned int below;	/* in a subdirectory of the root */
};

static void wt_take(struct wt_seen *seen, GHashTable *paths,
		    const struct scan_item *it, const char *root)
{
	seen->files++;
	if (!g_hash_table_add(paths, g_strdup(it->path)))
		seen->dups++;
	if (!S_ISREG(it->st.mode) ||
	    strncmp(it->path, root, wt_rootlen) != 0 ||
	    it->path[wt_rootlen] != '/')
		seen->bad++;
	else if (wt_below_root(it->path))
		seen->below++;
}

/* Walk `root` to the end with `nthreads` walkers and count what comes out. */
static struct wt_seen wt_walk(const char *root, unsigned int nthreads,
			      bool recurse)
{
	GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal,
						  g_free, NULL);
	struct wt_seen seen = {0};
	const struct scan_item *it;

	wt_reset(root);
	scan_walk_begin(&wt_w, &wt_ops, &wt_admitted_dirs, &wt_stats, nthreads,
			recurse);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	while ((it = scan_walk_next(&wt_w)))
		wt_take(&seen, paths, it, root);
	scan_walk_finish(&wt_w);
	g_hash_table_destroy(paths);
	return seen;
}

/* ------------------------------------------------------------------ tests */

/*
 * A nested tree yields every file exactly once, with one walker or many, and
 * the walk ends. Catches a walk that ends early (the pending count released
 * before a directory's files are queued: the stop overtakes them), one that
 * never ends (a walker without its stop, the seeding token never released),
 * and a lost subdirectory.
 */
MU_TEST(test_walk_lists_every_file_once)
{
	char *root = wt_mkroot();
	/* 1 + 2 + 4 + 8 directories, 2 files in each */
	unsigned int want = wt_fill(root, 2, 3, 2);
	static const unsigned int threads[] = { 1, 4, 16 };
	struct wt_seen seen[3];
	unsigned int dirs[3];

	hang_guard(__func__);
	for (unsigned int i = 0; i < 3; i++) {
		seen[i] = wt_walk(root, threads[i], true);
		dirs[i] = atomic_load(&wt_admitted_dirs);
	}
	hang_unguard();
	wt_rmroot(root);

	mu_check(want == 30);
	for (unsigned int i = 0; i < 3; i++) {
		mu_assert(seen[i].files == want,
			  "the walk did not hand over every file");
		mu_check(seen[i].dups == 0);
		mu_check(seen[i].bad == 0);
		mu_check(dirs[i] == 14);	/* every one below the root */
	}
}

/*
 * Without --recurse only the root is listed: its subdirectories are not even
 * offered to admit(), and nothing below them comes out.
 */
MU_TEST(test_walk_without_recurse_lists_only_the_root)
{
	char *root = wt_mkroot();
	struct wt_seen seen;
	unsigned int dirs;

	wt_fill(root, 2, 1, 3);
	hang_guard(__func__);
	seen = wt_walk(root, 4, false);
	dirs = atomic_load(&wt_admitted_dirs);
	hang_unguard();
	wt_rmroot(root);

	mu_assert(seen.files == 3, "a subdirectory was walked without --recurse");
	mu_check(seen.below == 0);
	mu_check(dirs == 0);
}

/*
 * A directory that became a symlink after it was queued is not followed: the
 * files it leads to are outside the tree. It is counted as skipped.
 */
MU_TEST(test_walk_does_not_follow_a_directory_that_became_a_link)
{
	char *root = wt_mkroot(), *outside = wt_mkroot();
	g_autofree char *link = g_strdup_printf("%s/was_a_dir", root);
	uint64_t before[SCAN_SKIP__COUNT], after[SCAN_SKIP__COUNT];
	struct wt_seen seen;

	wt_touch(outside, "f");
	if (symlink(outside, link))
		abort();
	filescan_get_skips(&wt_stats, before);
	hang_guard(__func__);
	seen = wt_walk(link, 2, true);	/* queued as a directory would be */
	hang_unguard();
	filescan_get_skips(&wt_stats, after);
	wt_rmroot(root);
	wt_rmroot(outside);

	mu_assert(seen.files == 0, "a file outside the tree was listed");
	mu_check(after[SCAN_SKIP_UNREADABLE] ==
		 before[SCAN_SKIP_UNREADABLE] + 1);
}

/*
 * Nothing to hand over still ends the walk: an empty root, a tree of only
 * directories, a walk seeded with nothing, and a directory whose path could
 * not be allocated (#288: the NULL was queued after the pending count went
 * up, so the count never came back down).
 */
MU_TEST(test_walk_of_nothing_ends)
{
	char *empty = wt_mkroot(), *dirs_only = wt_mkroot();
	uint64_t before[SCAN_SKIP__COUNT], after[SCAN_SKIP__COUNT];
	struct wt_seen a, b;
	const struct scan_item *c, *d;
	unsigned int dirs;

	wt_fill(dirs_only, 2, 3, 0);
	hang_guard(__func__);
	a = wt_walk(empty, 4, true);
	b = wt_walk(dirs_only, 4, true);
	dirs = atomic_load(&wt_admitted_dirs);

	wt_reset(NULL);
	scan_walk_begin(&wt_w, &wt_ops, &wt_admitted_dirs, &wt_stats, 4, true);
	scan_walk_start(&wt_w);
	c = scan_walk_next(&wt_w);
	scan_walk_finish(&wt_w);

	filescan_get_skips(&wt_stats, before);
	scan_walk_begin(&wt_w, &wt_ops, &wt_admitted_dirs, &wt_stats, 4, true);
	scan_walk_push_dir(&wt_w, NULL);
	scan_walk_start(&wt_w);
	d = scan_walk_next(&wt_w);
	scan_walk_finish(&wt_w);
	filescan_get_skips(&wt_stats, after);
	hang_unguard();
	wt_rmroot(empty);
	wt_rmroot(dirs_only);

	mu_check(a.files == 0);
	mu_check(b.files == 0);
	mu_check(dirs == 2 + 4 + 8);
	mu_check(c == NULL);
	mu_check(d == NULL);
	mu_assert(after[SCAN_SKIP_UNREADABLE] ==
		  before[SCAN_SKIP_UNREADABLE] + 1,
		  "an unqueued directory was not counted as skipped");
}

/*
 * Files seeded before the walkers start come out first, in the order they
 * were queued - a resumed checkpoint is hashed before anything the walk finds
 * (#159) - and a directory's files follow in readdir() order: which of two
 * hardlinks the consumer meets first decides which name is kept. Enough files
 * for several of a walker's chains, all queued before the consumer takes
 * any: else a queue that put each chain in front of the last would hand them
 * over in order as long as the consumer kept up.
 */
#define WT_ORDER_FILES	(2 * WALK_CHAIN_MAX + 5)

MU_TEST(test_walk_hands_files_over_in_order)
{
	char *root = wt_mkroot();
	char *want[WT_ORDER_FILES], *got[3 + WT_ORDER_FILES + 1] = {0};
	struct statx st = { .stx_mode = S_IFREG | 0644 };
	static const char *const seeds[] = { "/seed/1", "/seed/2", "/seed/3" };
	const struct scan_item *it;
	unsigned int n = 0, nwant = 0;
	struct dirent *e;
	DIR *dir;

	wt_fill(root, 0, 0, WT_ORDER_FILES);
	dir = opendir(root);
	if (!dir)
		abort();
	while ((e = readdir(dir)))
		if (e->d_name[0] != '.' && nwant < WT_ORDER_FILES)
			want[nwant++] = g_strdup_printf("%s/%s", root,
							e->d_name);
	closedir(dir);

	wt_reset(root);
	hang_guard(__func__);
	scan_walk_begin(&wt_w, &wt_ops, &wt_admitted_dirs, &wt_stats, 1, true);
	for (unsigned int i = 0; i < 3; i++)
		scan_walk_push_file(&wt_w, seeds[i], &st);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	wt_wait_for_the_end();
	while ((it = scan_walk_next(&wt_w))) {
		if (n < G_N_ELEMENTS(got))
			got[n] = g_strdup(it->path);
		n++;
	}
	scan_walk_finish(&wt_w);
	hang_unguard();
	wt_rmroot(root);

	bool in_order = nwant == WT_ORDER_FILES && n == 3 + nwant;

	for (unsigned int i = 0; in_order && i < 3; i++)
		in_order = strcmp(got[i], seeds[i]) == 0;
	for (unsigned int i = 0; in_order && i < nwant; i++)
		in_order = strcmp(got[3 + i], want[i]) == 0;
	for (unsigned int i = 0; i < G_N_ELEMENTS(got); i++)
		g_free(got[i]);
	for (unsigned int i = 0; i < nwant; i++)
		g_free(want[i]);
	mu_assert(in_order, "the walk reordered the files it handed over");
}

/*
 * One walker over `root` (files only, no subdirectories), held at the
 * `hold_at`-th file it admits: how many files the consumer can take while it
 * is held. Then the walk runs to its end.
 */
static unsigned int wt_queued_while_held(const char *root,
					 unsigned int hold_at)
{
	const struct scan_item *it;
	unsigned int n = 0;

	wt_reset(root);
	atomic_store(&wt_hold_at, hold_at);
	scan_walk_begin(&wt_w, &wt_held_ops, &wt_admitted_dirs, &wt_stats, 1,
			true);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	while (!atomic_load(&wt_holding))
		sched_yield();
	while (scan_walk_try_next(&wt_w, &it) && it)
		n++;
	atomic_store(&wt_gate_open, true);
	while (scan_walk_next(&wt_w))
		;
	scan_walk_finish(&wt_w);
	return n;
}

/*
 * A walker queues the files it finds in chains of WALK_CHAIN_MAX, the rest
 * of a directory's when it is listed: one take of the file queue's lock per
 * chain, not per file. So a directory's first files are not handed over
 * while the walker still lists it, and a full chain is, before the directory
 * is done: a large directory does not wait for its last file.
 */
MU_TEST(test_walk_queues_files_in_chains)
{
	char *root = wt_mkroot();
	unsigned int few, full;

	wt_fill(root, 0, 0, WALK_CHAIN_MAX + 2);
	hang_guard(__func__);
	few = wt_queued_while_held(root, MIN(3, WALK_CHAIN_MAX));
	full = wt_queued_while_held(root, WALK_CHAIN_MAX + 1);
	hang_unguard();
	wt_rmroot(root);

	mu_assert_int_eq(0, few);
	mu_assert_int_eq(WALK_CHAIN_MAX, full);
}

/*
 * The consumer takes everything queued under one take of the lock and hands
 * it out from its own list, in queue order: per file, it took the lock
 * against every walker pushing. The end still comes after the last file.
 */
MU_TEST(test_walk_the_consumer_takes_everything_queued_at_once)
{
	static const char *const paths[] = { "/q/1", "/q/2", "/q/3" };
	struct statx st = { .stx_mode = S_IFREG | 0644 };
	char *got[4] = {0};
	const struct scan_item *it;
	bool drained, in_order = true;

	wt_reset(NULL);
	hang_guard(__func__);
	scan_walk_begin(&wt_w, &wt_ops, &wt_admitted_dirs, &wt_stats, 1, true);
	for (unsigned int i = 0; i < 3; i++)
		scan_walk_push_file(&wt_w, paths[i], &st);
	it = scan_walk_next(&wt_w);
	got[0] = it ? g_strdup(it->path) : NULL;
	g_mutex_lock(&wt_w.fileq.lock);
	drained = wt_w.fileq.head == NULL;
	g_mutex_unlock(&wt_w.fileq.lock);
	scan_walk_start(&wt_w);			/* no directory: the end */
	for (unsigned int i = 1; i < 4; i++) {
		it = scan_walk_next(&wt_w);
		got[i] = it ? g_strdup(it->path) : NULL;
	}
	scan_walk_finish(&wt_w);
	hang_unguard();

	for (unsigned int i = 0; i < 3; i++) {
		in_order = in_order && got[i] &&
			   strcmp(got[i], paths[i]) == 0;
		g_free(got[i]);
	}
	mu_assert(drained, "a pop left files in the shared queue");
	mu_assert(in_order, "the consumer handed out files out of order");
	mu_check(got[3] == NULL);
}

/* A file the walk should hand over: its path and what its stat says. */
struct wt_want {
	char		*path;
	uint64_t	ino, size;
};

/*
 * `n` files in a new directory `name` under `root`, of sizes 0..n-1 and names
 * of differing lengths, appended to `want` in readdir() order.
 */
static void wt_fill_dir(const char *root, const char *name, unsigned int n,
			GArray *want)
{
	char *dir = g_strdup_printf("%s/%s", root, name);
	struct dirent *e;
	DIR *d;

	if (mkdir(dir, 0755))
		abort();
	for (unsigned int i = 0; i < n; i++) {
		char *path = g_strdup_printf("%s/f%u%.*s", dir, i, (int)(i % 13),
					     "xxxxxxxxxxxxx");
		int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);

		if (fd < 0 || ftruncate(fd, i))
			abort();
		close(fd);
		g_free(path);
	}
	d = opendir(dir);
	if (!d)
		abort();
	while ((e = readdir(d))) {
		struct wt_want w;
		struct stat st;

		if (e->d_name[0] == '.')
			continue;
		w.path = g_strdup_printf("%s/%s", dir, e->d_name);
		if (stat(w.path, &st))
			abort();
		w.ino = st.st_ino;
		w.size = st.st_size;
		g_array_append_val(want, w);
	}
	closedir(d);
	g_free(dir);
}

/*
 * A walker queues a directory's files in blocks of WALK_CHAIN_MAX, packed:
 * the directory once, then each file's stat and name. Directories of one file
 * past a block, two full blocks, and one past those, all queued before the
 * consumer takes any, so it reads across every seam between blocks, of one
 * directory and of two: each file comes out once, in its directory's
 * readdir() order, with its own path, inode and size.
 */
MU_TEST(test_walk_hands_over_directories_across_block_boundaries)
{
	static const unsigned int counts[] = {
		WALK_CHAIN_MAX + 1, 2 * WALK_CHAIN_MAX, 2 * WALK_CHAIN_MAX + 1,
	};
	GArray *want[G_N_ELEMENTS(counts)];
	GArray *got = g_array_new(false, false, sizeof(struct wt_want));
	char *root = wt_mkroot();
	const struct scan_item *it;
	unsigned int total = 0, matched = 0;
	bool in_order = true;

	for (unsigned int i = 0; i < G_N_ELEMENTS(counts); i++) {
		char name[16];

		snprintf(name, sizeof(name), "d%u", counts[i]);
		want[i] = g_array_new(false, false, sizeof(struct wt_want));
		wt_fill_dir(root, name, counts[i], want[i]);
		total += counts[i];
	}

	wt_reset(root);
	hang_guard(__func__);
	scan_walk_begin(&wt_w, &wt_ops, &wt_admitted_dirs, &wt_stats, 1, true);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	wt_wait_for_the_end();
	while ((it = scan_walk_next(&wt_w))) {
		struct wt_want g = { g_strdup(it->path), it->st.ino,
				     it->st.size };

		g_array_append_val(got, g);
	}
	scan_walk_finish(&wt_w);
	hang_unguard();

	/* Each directory's files, picked out of the whole in the order they
	 * came, against its listing. */
	for (unsigned int i = 0; i < G_N_ELEMENTS(counts); i++) {
		const struct wt_want *w0 = &g_array_index(want[i], struct wt_want, 0);
		size_t dirlen = strrchr(w0->path, '/') - w0->path + 1;
		unsigned int k = 0;

		for (unsigned int j = 0; j < got->len; j++) {
			const struct wt_want *g = &g_array_index(got,
							struct wt_want, j);
			const struct wt_want *w;

			if (strncmp(g->path, w0->path, dirlen) ||
			    strchr(g->path + dirlen, '/'))
				continue;
			w = k < want[i]->len ?
			    &g_array_index(want[i], struct wt_want, k) : NULL;
			in_order = in_order && w && !strcmp(g->path, w->path) &&
				   g->ino == w->ino && g->size == w->size;
			k++;
		}
		in_order = in_order && k == want[i]->len;
		matched += k;
	}
	for (unsigned int i = 0; i < G_N_ELEMENTS(counts); i++) {
		for (unsigned int j = 0; j < want[i]->len; j++)
			g_free(g_array_index(want[i], struct wt_want, j).path);
		g_array_free(want[i], true);
	}
	unsigned int ngot = got->len;

	for (unsigned int j = 0; j < got->len; j++)
		g_free(g_array_index(got, struct wt_want, j).path);
	g_array_free(got, true);
	wt_rmroot(root);

	mu_assert_int_eq(total, ngot);
	mu_assert_int_eq(total, matched);
	mu_assert(in_order, "a file came out of its directory's order, or "
		  "with another file's path or stat");
}

/*
 * Whether the consumer's path buffer holds the path it handed out, NUL and
 * all. Its size doubles, so a path one byte short of its room shows only when
 * the length is a power of two, and then only to a sanitizer: asked here.
 */
static bool wt_path_fits(const struct scan_item *it)
{
	return it && wt_w.path_cap > strlen(it->path);
}

/*
 * A seeded file's whole path is its name in its block, and a walker's path
 * may outgrow PATH_MAX (#117): a path twice that long, a power of two, comes
 * through whole and fits its buffer, with every field of its stat the scan
 * reads, and so does the short one queued after it.
 */
MU_TEST(test_walk_hands_over_a_path_longer_than_path_max)
{
	size_t len = 2 * PATH_MAX;
	char *path = malloc(len + 1);
	struct statx st = { .stx_mode = S_IFREG | 0644, .stx_size = 7,
			    .stx_ino = 42, .stx_nlink = 3, .stx_uid = 1234,
			    .stx_dev_major = 8, .stx_dev_minor = 17,
			    .stx_mtime = { .tv_sec = 5, .tv_nsec = 6 } };
	const struct scan_item *it;
	bool long_ok, short_ok, ended;

	if (!path)
		abort();
	for (size_t i = 0; i < len; i++)
		path[i] = i % 64 ? 'a' + i % 26 : '/';
	path[len] = '\0';

	wt_reset(NULL);
	hang_guard(__func__);
	scan_walk_begin(&wt_w, &wt_ops, &wt_admitted_dirs, &wt_stats, 1, true);
	scan_walk_push_file(&wt_w, path, &st);
	st.stx_size = 8;
	scan_walk_push_file(&wt_w, "/short", &st);
	scan_walk_start(&wt_w);			/* no directory: the end */
	it = scan_walk_next(&wt_w);
	long_ok = wt_path_fits(it) && !strcmp(it->path, path) &&
		  it->st.size == 7 &&
		  it->st.ino == 42 && it->st.mode == (S_IFREG | 0644) &&
		  it->st.nlink == 3 && it->st.uid == 1234 &&
		  it->st.dev == makedev(8, 17) &&
		  it->st.mtime == 5 * 1000000000ULL + 6;
	it = scan_walk_next(&wt_w);
	short_ok = it && !strcmp(it->path, "/short") && it->st.size == 8;
	ended = !scan_walk_next(&wt_w);
	scan_walk_finish(&wt_w);
	hang_unguard();
	free(path);

	mu_assert(long_ok, "a path longer than PATH_MAX did not come through");
	mu_check(short_ok);
	mu_check(ended);
}

/* The mtime a listed file with this timestamp is queued with. */
static uint64_t wt_mtime(int64_t sec, uint32_t nsec)
{
	struct statx st = { .stx_mtime = { .tv_sec = sec, .tv_nsec = nsec } };
	struct walk_stat ws;

	walk_stat_of(&ws, &st);
	return ws.mtime;
}

/*
 * A timestamp past 2262 does not fit a signed 64-bit count of nanoseconds. It
 * must not overflow one (UBSan), must stay what older hashfiles stored, the
 * wrapped product, and two such times must stay different, or a changed file
 * looks unchanged. A time before 1970 is the same case with a borrow.
 */
MU_TEST(test_walk_a_far_mtime_is_kept_apart)
{
	const int64_t far = 10000000000;	/* the year 2286 */

	mu_check(wt_mtime(far, 7) == 10000000000000000007ULL);
	mu_check(wt_mtime(far, 7) != wt_mtime(far, 8));
	mu_check(wt_mtime(far, 7) != wt_mtime(far + 1, 7));
	/* Past 64 bits too: 2^64 ns is the year 2554. */
	mu_check(wt_mtime(3 * far, 0) == 11553255926290448384ULL);
	mu_check(wt_mtime(-1, 999999999) == UINT64_MAX);
}

enum wt_stop { WT_ABORT, WT_INTERRUPT, WT_STOPPED };

#define WT_SUBDIRS	16
#define WT_SUBFILES	2

/*
 * Stop a walk while every walker is inside a subdirectory, then let them go.
 *
 * The root holds one file and WT_SUBDIRS directories of WT_SUBFILES files.
 * The gate holds each walker at its first file below the root, so the root's
 * own file is the only one the consumer can get before the stop; after it,
 * each walker finishes the directory it is in and passes over the rest. At
 * most one directory per walker comes out, not all of them.
 */
static void wt_stop_mid_walk(enum wt_stop how, unsigned int nthreads,
			     struct wt_seen *seen, bool *first_was_root_file)
{
	GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal,
						  g_free, NULL);
	char *root = wt_mkroot();
	char sub[PATH_MAX];
	const struct scan_item *it;

	wt_touch(root, "a");
	for (unsigned int i = 0; i < WT_SUBDIRS; i++) {
		snprintf(sub, sizeof(sub), "%s/d%u", root, i);
		if (mkdir(sub, 0755))
			abort();
		wt_fill(sub, 0, 0, WT_SUBFILES);
	}

	wt_reset(root);
	scan_walk_begin(&wt_w, &wt_gated_ops, &wt_admitted_dirs, &wt_stats,
			nthreads, true);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);

	it = scan_walk_next(&wt_w);
	*first_was_root_file = it && !wt_below_root(it->path);

	switch (how) {
	case WT_ABORT:
		scan_walk_abort(&wt_w);
		break;
	case WT_INTERRUPT:
		interrupt_install();
		raise(SIGINT);
		break;
	case WT_STOPPED:
		atomic_store(&wt_stop_flag, true);
		break;
	}
	atomic_store(&wt_gate_open, true);

	*seen = (struct wt_seen){0};
	if (it)
		while ((it = scan_walk_next(&wt_w)))
			wt_take(seen, paths, it, root);
	scan_walk_finish(&wt_w);
	if (how == WT_INTERRUPT)
		intr_reset();
	g_hash_table_destroy(paths);
	wt_rmroot(root);
}

/*
 * The consumer stops the walk (the filesystem turned out to refuse dedupe):
 * the walkers pass over what is still queued, and the walk still ends.
 * Catches a walker that ignores the stop (every directory comes out) and one
 * that skips a directory without counting it done (the walk never ends).
 */
MU_TEST(test_walk_abort_stops_the_walkers)
{
	struct wt_seen seen;
	bool first_ok;

	hang_guard(__func__);
	wt_stop_mid_walk(WT_ABORT, 4, &seen, &first_ok);
	hang_unguard();

	mu_check(first_ok);
	mu_assert(seen.files <= 4 * WT_SUBFILES,
		  "the walkers went on listing after the abort");
	mu_check(seen.files == seen.below);
	mu_check(seen.dups == 0);
}

/* The same for Ctrl-C (#201): interrupted() stops the walkers too. */
MU_TEST(test_walk_interrupt_stops_the_walkers)
{
	struct wt_seen seen;
	bool first_ok;

	hang_guard(__func__);
	wt_stop_mid_walk(WT_INTERRUPT, 4, &seen, &first_ok);
	hang_unguard();

	mu_check(first_ok);
	mu_check(!interrupted());		/* put back for what follows */
	mu_assert(seen.files <= 4 * WT_SUBFILES,
		  "the walkers went on listing after the interrupt");
	mu_check(seen.dups == 0);
}

/* And for the caller's own stop: a write batch lost to a failed write (#274). */
MU_TEST(test_walk_the_callers_stop_stops_the_walkers)
{
	struct wt_seen seen;
	bool first_ok;

	hang_guard(__func__);
	wt_stop_mid_walk(WT_STOPPED, 1, &seen, &first_ok);
	hang_unguard();

	mu_check(first_ok);
	mu_assert(seen.files <= WT_SUBFILES,
		  "the walker went on listing after the caller's stop");
	mu_check(seen.dups == 0);
}

/*
 * A timed wait that runs out is not the end of the walk: the consumer ends the
 * listing read transaction there (#261) and waits again. Taken for the end,
 * every file still to come would be lost.
 */
MU_TEST(test_walk_a_timed_wait_is_not_the_end)
{
	char *root = wt_mkroot();
	GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal,
						  g_free, NULL);
	struct wt_seen seen = {0};
	const struct scan_item *it = NULL;
	bool came, timed_out_first;

	wt_fill(root, 2, 1, 0);			/* nothing in the root */
	for (unsigned int i = 0; i < 2; i++) {
		char sub[PATH_MAX];

		snprintf(sub, sizeof(sub), "%s/d%u", root, i);
		wt_fill(sub, 0, 0, 3);
	}

	wt_reset(root);
	hang_guard(__func__);
	scan_walk_begin(&wt_w, &wt_gated_ops, &wt_admitted_dirs, &wt_stats, 2,
			true);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	/* Every file is behind the gate, so nothing can come in time. */
	came = scan_walk_next_within(&wt_w, 20 * 1000, &it);
	timed_out_first = !came;
	atomic_store(&wt_gate_open, true);
	/* Whatever came instead is taken as the consumer would: a file, or the
	 * end, after which nothing more is asked of the walk. */
	while (!came || it) {
		if (came)
			wt_take(&seen, paths, it, root);
		came = scan_walk_next_within(&wt_w, G_USEC_PER_SEC, &it);
	}
	scan_walk_finish(&wt_w);
	hang_unguard();
	g_hash_table_destroy(paths);
	wt_rmroot(root);

	mu_assert(timed_out_first, "a timed wait with nothing queued returned");
	mu_assert(seen.files == 6, "files were lost after a timed wait");
	mu_check(seen.dups == 0);
}

/*
 * The stats-on consumer pops without waiting first (scan_walk_try_next()) so
 * it can count the waits. That pop says "nothing yet" while the walkers are
 * held, hands over every file once they run, and reports the end as taken
 * with no item, as the timed pop does: else the consumer would wait on, or
 * end before, the files still to come.
 */
MU_TEST(test_walk_a_pop_without_waiting_takes_every_file_and_the_end)
{
	char *root = wt_mkroot();
	GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal,
						  g_free, NULL);
	struct wt_seen seen = {0};
	const struct scan_item *it = (const struct scan_item *)&seen;
	bool empty_first, ended = false;

	wt_fill(root, 2, 1, 0);			/* nothing in the root */
	for (unsigned int i = 0; i < 2; i++) {
		char sub[PATH_MAX];

		snprintf(sub, sizeof(sub), "%s/d%u", root, i);
		wt_fill(sub, 0, 0, 3);
	}

	wt_reset(root);
	hang_guard(__func__);
	scan_walk_begin(&wt_w, &wt_gated_ops, &wt_admitted_dirs, &wt_stats, 2,
			true);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	/* Every file is behind the gate: nothing is queued yet, and an empty
	 * pop leaves `it` alone. */
	empty_first = !scan_walk_try_next(&wt_w, &it) &&
		      it == (const struct scan_item *)&seen;
	atomic_store(&wt_gate_open, true);
	while (!ended) {			/* the guard's alarm bounds it */
		if (!scan_walk_try_next(&wt_w, &it)) {
			g_thread_yield();
			continue;
		}
		if (it)
			wt_take(&seen, paths, it, root);
		else
			ended = true;
	}
	scan_walk_finish(&wt_w);
	hang_unguard();
	g_hash_table_destroy(paths);
	wt_rmroot(root);

	mu_assert(empty_first, "a pop with nothing queued took something");
	mu_assert(seen.files == 6, "a pop without waiting lost files");
	mu_check(seen.dups == 0);
}

/*
 * A consumer may leave without draining the queue: abort, then finish. The
 * walk still ends, what it did not take is freed (the sanitizer build sees a
 * leak otherwise), and the next walk in the same process starts clean - the
 * abort of the last one must not stop it before it begins.
 */
MU_TEST(test_walk_after_an_aborted_walk_lists_everything)
{
	char *root = wt_mkroot();
	unsigned int want = wt_fill(root, 2, 2, 2);
	struct wt_seen again;

	wt_reset(root);
	hang_guard(__func__);
	scan_walk_begin(&wt_w, &wt_gated_ops, &wt_admitted_dirs, &wt_stats, 4,
			true);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	scan_walk_abort(&wt_w);
	atomic_store(&wt_gate_open, true);
	scan_walk_finish(&wt_w);			/* nothing taken */

	again = wt_walk(root, 4, true);
	hang_unguard();
	wt_rmroot(root);

	mu_assert(again.files == want,
		  "a walk after an aborted one did not list everything");
	mu_check(again.dups == 0);
}
