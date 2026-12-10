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

/*
 * A healthy walk here takes milliseconds, even under a sanitizer or valgrind.
 * Below the mutation tool's own timeout (20 s at least), so a hung mutant is
 * scored as a failed test that names itself, not as `hang`. And short: every
 * hung mutant waits it out, and at 10 s the bug file's hangs were the longest
 * jobs of a whole mutation replay.
 */
#define WT_ALARM_SECONDS	3

static const char *wt_running;

static void wt_hung(int sig)
{
	(void)sig;
	/* "<test> failed:" on its own line is what the mutation harness reads. */
	if (write(STDOUT_FILENO, "\n", 1) < 0 ||
	    write(STDOUT_FILENO, wt_running, strlen(wt_running)) < 0 ||
	    write(STDOUT_FILENO, " failed:\n\tthe walk did not end\n", 31) < 0)
		_exit(3);
	_exit(1);
}

static void wt_guard(const char *test)
{
	wt_running = test;
	signal(SIGALRM, wt_hung);
	alarm(WT_ALARM_SECONDS);
}

static void wt_unguard(void)
{
	alarm(0);
	signal(SIGALRM, SIG_DFL);
}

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

static void wt_reset(const char *root)
{
	wt_rootlen = root ? strlen(root) : 0;
	atomic_store(&wt_admitted_dirs, 0);
	atomic_store(&wt_gate_open, false);
	atomic_store(&wt_stop_flag, false);
}

/* What the consumer saw. */
struct wt_seen {
	unsigned int files;	/* items handed over */
	unsigned int dups;	/* of those, paths seen before */
	unsigned int bad;	/* not a regular file under the root */
	unsigned int below;	/* in a subdirectory of the root */
};

static void wt_take(struct wt_seen *seen, GHashTable *paths,
		    struct scan_item *it, const char *root)
{
	seen->files++;
	if (!g_hash_table_add(paths, g_strdup(it->path)))
		seen->dups++;
	if (!S_ISREG(it->st.stx_mode) ||
	    strncmp(it->path, root, wt_rootlen) != 0 ||
	    it->path[wt_rootlen] != '/')
		seen->bad++;
	else if (wt_below_root(it->path))
		seen->below++;
	free(it);
}

/* Walk `root` to the end with `nthreads` walkers and count what comes out. */
static struct wt_seen wt_walk(const char *root, unsigned int nthreads,
			      bool recurse)
{
	GHashTable *paths = g_hash_table_new_full(g_str_hash, g_str_equal,
						  g_free, NULL);
	struct wt_seen seen = {0};
	struct scan_item *it;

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

	wt_guard(__func__);
	for (unsigned int i = 0; i < 3; i++) {
		seen[i] = wt_walk(root, threads[i], true);
		dirs[i] = atomic_load(&wt_admitted_dirs);
	}
	wt_unguard();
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
	wt_guard(__func__);
	seen = wt_walk(root, 4, false);
	dirs = atomic_load(&wt_admitted_dirs);
	wt_unguard();
	wt_rmroot(root);

	mu_assert(seen.files == 3, "a subdirectory was walked without --recurse");
	mu_check(seen.below == 0);
	mu_check(dirs == 0);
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
	struct scan_item *c, *d;
	unsigned int dirs;

	wt_fill(dirs_only, 2, 3, 0);
	wt_guard(__func__);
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
	wt_unguard();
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
 * hardlinks the consumer meets first decides which name is kept. The
 * directory fills several of a walker's chains (WALK_BATCH_MAX), and the
 * consumer starts only once the walk is over, so every chain is queued before
 * the first is taken.
 */
#define WT_ORDER_FILES	(2 * WALK_BATCH_MAX + 3)

MU_TEST(test_walk_hands_files_over_in_order)
{
	char *root = wt_mkroot();
	char *want[WT_ORDER_FILES], *got[3 + WT_ORDER_FILES + 1] = {0};
	struct statx st = { .stx_mode = S_IFREG | 0644 };
	static const char *const seeds[] = { "/seed/1", "/seed/2", "/seed/3" };
	struct scan_item *it;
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
	wt_guard(__func__);
	scan_walk_begin(&wt_w, &wt_ops, &wt_admitted_dirs, &wt_stats, 1, true);
	for (unsigned int i = 0; i < 3; i++)
		scan_walk_push_file(&wt_w, seeds[i], &st);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	while (g_atomic_int_get(&wt_w.dir_pending))
		g_usleep(1000);
	while ((it = scan_walk_next(&wt_w))) {
		if (n < G_N_ELEMENTS(got))
			got[n] = g_strdup(it->path);
		n++;
		free(it);
	}
	scan_walk_finish(&wt_w);
	wt_unguard();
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
	struct scan_item *it;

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
	free(it);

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

	wt_guard(__func__);
	wt_stop_mid_walk(WT_ABORT, 4, &seen, &first_ok);
	wt_unguard();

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

	wt_guard(__func__);
	wt_stop_mid_walk(WT_INTERRUPT, 4, &seen, &first_ok);
	wt_unguard();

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

	wt_guard(__func__);
	wt_stop_mid_walk(WT_STOPPED, 1, &seen, &first_ok);
	wt_unguard();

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
	struct scan_item *it = NULL;
	bool came, timed_out_first;

	wt_fill(root, 2, 1, 0);			/* nothing in the root */
	for (unsigned int i = 0; i < 2; i++) {
		char sub[PATH_MAX];

		snprintf(sub, sizeof(sub), "%s/d%u", root, i);
		wt_fill(sub, 0, 0, 3);
	}

	wt_reset(root);
	wt_guard(__func__);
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
	wt_unguard();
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
	struct scan_item *it = (struct scan_item *)&seen;
	bool empty_first, ended = false;

	wt_fill(root, 2, 1, 0);			/* nothing in the root */
	for (unsigned int i = 0; i < 2; i++) {
		char sub[PATH_MAX];

		snprintf(sub, sizeof(sub), "%s/d%u", root, i);
		wt_fill(sub, 0, 0, 3);
	}

	wt_reset(root);
	wt_guard(__func__);
	scan_walk_begin(&wt_w, &wt_gated_ops, &wt_admitted_dirs, &wt_stats, 2,
			true);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	/* Every file is behind the gate: nothing is queued yet, and an empty
	 * pop leaves `it` alone. */
	empty_first = !scan_walk_try_next(&wt_w, &it) &&
		      it == (struct scan_item *)&seen;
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
	wt_unguard();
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
	wt_guard(__func__);
	scan_walk_begin(&wt_w, &wt_gated_ops, &wt_admitted_dirs, &wt_stats, 4,
			true);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	scan_walk_abort(&wt_w);
	atomic_store(&wt_gate_open, true);
	scan_walk_finish(&wt_w);			/* nothing taken */

	again = wt_walk(root, 4, true);
	wt_unguard();
	wt_rmroot(root);

	mu_assert(again.files == want,
		  "a walk after an aborted one did not list everything");
	mu_check(again.dups == 0);
}

/* ------------------------------------------------- notes and walker state */

/* What wt_describe() writes: the file's inode, and which walker's state. */
struct wt_note {
	uint64_t ino;
	void *wctx;
};

static _Atomic unsigned int wt_begins, wt_ends, wt_idles;
/* The walkers' states: a slot each, still there when the consumer reads. */
static char wt_walker_slots[16];

static void *wt_walker_begin(void *ctx)
{
	unsigned int i = atomic_fetch_add(&wt_begins, 1);

	(void)ctx;
	return i < sizeof(wt_walker_slots) ? &wt_walker_slots[i] : NULL;
}

static void wt_walker_end(void *ctx, void *wctx)
{
	(void)ctx;
	if ((char *)wctx >= wt_walker_slots &&
	    (char *)wctx < wt_walker_slots + sizeof(wt_walker_slots))
		atomic_fetch_add(&wt_ends, 1);
}

static void wt_walker_idle(void *ctx, void *wctx)
{
	(void)ctx; (void)wctx;
	atomic_fetch_add(&wt_idles, 1);
}

/* Declines the file named f0, so a walk can show an item without a note. */
static bool wt_describe(const char *path, const struct statx *st, void *note,
			void *ctx, void *wctx)
{
	struct wt_note *n = note;
	const char *base = strrchr(path, '/');

	(void)ctx;
	if (base && strcmp(base, "/f0") == 0)
		return false;
	n->ino = st->stx_ino;
	n->wctx = wctx;
	return true;
}

static const struct scan_walk_ops wt_note_ops = {
	.admit = wt_admit,
	.walker_begin = wt_walker_begin,
	.walker_end = wt_walker_end,
	.walker_idle = wt_walker_idle,
	.describe = wt_describe,
	.note_size = sizeof(struct wt_note),
};

/*
 * Each walker gets its own state, made once on its thread and handed back
 * once when it ends, and describes the files it finds with it: the item comes
 * with the note, in the same allocation. A file it declines, and a file seeded
 * with scan_walk_push_file(), come without one.
 */
MU_TEST(test_walk_hands_each_file_over_with_its_walkers_note)
{
	char *root = wt_mkroot();
	unsigned int want = wt_fill(root, 2, 2, 3);
	struct statx seeded = { .stx_mode = S_IFREG | 0644, .stx_ino = 4242 };
	unsigned int files = 0, noted = 0, declined = 0, wrong = 0;
	bool seeded_bare = false;
	struct scan_item *it;

	wt_reset(root);
	atomic_store(&wt_begins, 0);
	atomic_store(&wt_ends, 0);
	wt_guard(__func__);
	scan_walk_begin(&wt_w, &wt_note_ops, &wt_admitted_dirs, &wt_stats, 4,
			true);
	scan_walk_push_file(&wt_w, "/seeded", &seeded);
	scan_walk_push_dir(&wt_w, strdup(root));
	scan_walk_start(&wt_w);
	while ((it = scan_walk_next(&wt_w))) {
		struct wt_note *n = it->note;
		const char *base = strrchr(it->path, '/');

		if (strcmp(it->path, "/seeded") == 0) {
			seeded_bare = n == NULL;
		} else if (strcmp(base, "/f0") == 0) {
			files++;
			declined += n == NULL;
		} else {
			files++;
			noted += n != NULL;
			if (n && (n->ino != it->st.stx_ino ||
				  (char *)n->wctx < wt_walker_slots ||
				  (char *)n->wctx >= wt_walker_slots + 4 ||
				  (char *)n <= it->path + strlen(it->path)))
				wrong++;
		}
		free(it);
	}
	scan_walk_finish(&wt_w);
	wt_unguard();
	wt_rmroot(root);

	mu_check(want == 21);
	mu_check(files == want);
	mu_assert_int_eq(7, declined);		/* one f0 per directory */
	mu_assert_int_eq(want - 7, noted);
	mu_assert_int_eq(0, wrong);
	mu_check(seeded_bare);
	mu_assert_int_eq(4, atomic_load(&wt_begins));
	mu_assert_int_eq(4, atomic_load(&wt_ends));
}

/* Holds the walker listing the root in admit() until a walker idles. */
static bool wt_admit_until_idle(const char *path, const struct statx *st,
				void *ctx)
{
	while (S_ISREG(st->stx_mode) && !atomic_load(&wt_idles))
		sched_yield();
	return wt_admit(path, st, ctx);
}

static const struct scan_walk_ops wt_idle_ops = {
	.admit = wt_admit_until_idle,
	.walker_idle = wt_walker_idle,
};

/*
 * A walker that finds no directory queued says so before it waits: the root
 * is the only directory, and the walker listing it is held until another one
 * has idled. Without the call, the walk hangs and the alarm names the test.
 */
MU_TEST(test_walk_a_walker_without_work_idles_first)
{
	char *root = wt_mkroot();
	struct wt_seen seen;

	wt_fill(root, 0, 0, 2);
	atomic_store(&wt_idles, 0);
	wt_guard(__func__);
	{
		GHashTable *paths = g_hash_table_new_full(g_str_hash,
							  g_str_equal, g_free,
							  NULL);
		struct scan_item *it;

		memset(&seen, 0, sizeof(seen));
		wt_reset(root);
		scan_walk_begin(&wt_w, &wt_idle_ops, &wt_admitted_dirs,
				&wt_stats, 2, true);
		scan_walk_push_dir(&wt_w, strdup(root));
		scan_walk_start(&wt_w);
		while ((it = scan_walk_next(&wt_w)))
			wt_take(&seen, paths, it, root);
		scan_walk_finish(&wt_w);
		g_hash_table_destroy(paths);
	}
	wt_unguard();
	wt_rmroot(root);

	mu_check(seen.files == 2);
	mu_check(atomic_load(&wt_idles) >= 1);
}
