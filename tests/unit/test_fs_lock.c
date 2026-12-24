/*
 * The filesystem lock (src/fs_lock.c): its transitions, driven through the
 * static lock_root() and same_fs() with a stand-in probe, so no filesystem is
 * needed and every branch is reachable. Compiled as part of tu_fs_lock.c.
 *
 * Each test starts with fl_begin() (fs_lock_init(), which zeroes the lock) and
 * ends with fl_end() (fs_lock_free()), and reads what it needs into locals
 * before checking, so a failed check leaves no sink installed. fl_restart()
 * starts over on a fresh lock within a test.
 */

#define FL_UUID_A "11111111-2222-3333-4444-555555555555"
#define FL_UUID_B "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"

/* The lock under test, and the counters it counts refusals in. */
static struct fs_lock fl_lock;
static struct scan_stats fl_stats;

/* What the stand-in probe answers, and what it was asked. */
static int fl_ret;
static struct fs_probe fl_answer;
static unsigned int fl_calls;
static bool fl_btrfs_only;
static GString *fl_err;

static int fl_probe(const struct fs_lock *lock, const char *path,
		    struct fs_probe *probe, bool btrfs_only)
{
	(void)lock;
	(void)path;
	fl_calls++;
	fl_btrfs_only = btrfs_only;
	if (fl_ret)
		return fl_ret;
	/* As probe_fs(): asked btrfs only, another fs gives no UUID. */
	probe->is_btrfs = fl_answer.is_btrfs;
	probe->supported = fl_answer.supported;
	if (fl_answer.is_btrfs || !btrfs_only)
		uuid_copy(probe->uuid, fl_answer.uuid);
	return 0;
}

static void fl_answers(const char *uuid, bool is_btrfs, bool supported)
{
	fl_ret = 0;
	if (uuid_parse(uuid, fl_answer.uuid))
		abort();
	fl_answer.is_btrfs = is_btrfs;
	fl_answer.supported = supported;
}

static void fl_sink(FILE *stream, const char *fmt, va_list args)
{
	if (stream == stderr)
		g_string_append_vprintf(fl_err, fmt, args);
}

static void fl_begin(void)
{
	fs_lock_init(&fl_lock, &fl_stats);
	fl_ret = 0;
	fl_calls = 0;
	fl_btrfs_only = false;
	memset(&fl_answer, 0, sizeof(fl_answer));
	fl_err = g_string_new(NULL);
	log_set_sink(fl_sink);
}

/* Ends the test's capture; returns what went to stderr (g_free it). */
static char *fl_end(void)
{
	log_set_sink(NULL);
	fs_lock_free(&fl_lock);
	return g_string_free(fl_err, FALSE);
}

/* A fresh lock in the middle of a test, keeping the capture. */
static void fl_restart(void)
{
	fs_lock_free(&fl_lock);
	fs_lock_init(&fl_lock, &fl_stats);
}

static struct statx fl_dir(unsigned int major, unsigned int minor)
{
	struct statx st = { .stx_mode = S_IFDIR | 0755,
			    .stx_dev_major = major, .stx_dev_minor = minor };
	return st;
}

static bool fl_uuid_is(const uuid_t uuid, const char *want)
{
	uuid_t w;

	if (uuid_parse(want, w))
		abort();
	return uuid_compare(uuid, w) == 0;
}

static uint64_t fl_unsupported_skips(void)
{
	uint64_t skips[SCAN_SKIP__COUNT];

	filescan_get_skips(&fl_stats, skips);
	return skips[SCAN_SKIP_UNSUPPORTED_FS];
}

/*
 * With no hashfile UUID, the first root locks onto its own filesystem, and
 * only one oans knows by name is usable without asking a file.
 */
MU_TEST(test_fs_lock_the_first_root_locks_its_filesystem) {
	struct statx st = fl_dir(8, 1);
	struct locked_fs xfs, other;
	bool pinned_before, taken, taken_other, pinned, asked_btrfs_only;
	unsigned int calls;
	char *err;

	fl_begin();
	pinned_before = fs_lock_pinned(&fl_lock);
	fl_answers(FL_UUID_A, false, true);
	taken = lock_root(&fl_lock, fl_probe, "/a", &st);
	xfs = *fs_lock_get(&fl_lock);
	pinned = fs_lock_pinned(&fl_lock);
	calls = fl_calls;
	asked_btrfs_only = fl_btrfs_only;

	fl_restart();
	st = fl_dir(0, 40);
	fl_answers(FL_UUID_B, true, false);
	taken_other = lock_root(&fl_lock, fl_probe, "/b", &st);
	other = *fs_lock_get(&fl_lock);
	err = fl_end();

	mu_check(!pinned_before);
	mu_check(taken);
	mu_check(pinned);
	mu_check(calls == 1);
	mu_check(!asked_btrfs_only);	/* a root needs the UUID of any fs */
	mu_check(fl_uuid_is(xfs.uuid, FL_UUID_A));
	mu_check(xfs.dev == makedev(8, 1));
	mu_check(!xfs.is_btrfs);
	mu_check(xfs.dedupe == DEDUPE_SUPPORT_YES);

	/* Not on the allowlist: the verdict waits for a file. */
	mu_check(taken_other);
	mu_check(fl_uuid_is(other.uuid, FL_UUID_B));
	mu_check(other.dev == makedev(0, 40));
	mu_check(other.is_btrfs);
	mu_check(other.dedupe == DEDUPE_SUPPORT_UNKNOWN);
	mu_check(err[0] == '\0');
	g_free(err);
}

/*
 * Off btrfs the device decides: a second root on the locked device is taken
 * without asking the filesystem again; a root on another device is a root the
 * run does not cover, said and counted (#282); a directory below a root on
 * another device is a mount, left out quietly.
 */
MU_TEST(test_fs_lock_off_btrfs_the_device_decides) {
	struct statx first = fl_dir(8, 1), other = fl_dir(8, 2);
	bool second, foreign_root, foreign_dir, same_dir;
	unsigned int calls_after_lock, calls, unusable_root, unusable_dir;
	bool seed_failed;
	dev_t dev;
	char *err_root, *err;

	fl_begin();
	fl_answers(FL_UUID_A, false, true);
	if (!lock_root(&fl_lock, fl_probe, "/a", &first))
		abort();
	calls_after_lock = fl_calls;

	second = lock_root(&fl_lock, fl_probe, "/a2", &first);
	same_dir = same_fs(&fl_lock, fl_probe, "/a/dir", &first, false);
	foreign_root = lock_root(&fl_lock, fl_probe, "/b", &other);
	unusable_root = fs_lock_roots_unusable(&fl_lock);
	err_root = g_strdup(fl_err->str);
	foreign_dir = same_fs(&fl_lock, fl_probe, "/a/mnt", &other, false);
	unusable_dir = fs_lock_roots_unusable(&fl_lock);
	calls = fl_calls;
	seed_failed = fs_lock_seed_failed(&fl_lock);
	dev = fs_lock_get(&fl_lock)->dev;
	err = fl_end();

	mu_check(second);
	mu_check(same_dir);
	mu_check(!foreign_root);
	mu_check(!foreign_dir);
	mu_check(calls == calls_after_lock);	/* no probe off btrfs */
	mu_check(unusable_root == 1);
	mu_check(unusable_dir == 1);		/* a mount is not a root */
	/* A root on another fs was locked onto nothing: not a seed failure. */
	mu_check(!seed_failed);
	mu_check(dev == makedev(8, 1));		/* the lock did not move */
	mu_check(strstr(err_root, "Skipping /b: it is on another filesystem "
			"than the first path, and one run scans one "
			"filesystem\n") != NULL);
	mu_check(strcmp(err, err_root) == 0);	/* the mount said nothing */
	g_free(err_root);
	g_free(err);
}

/*
 * On btrfs every subvolume has its own device, so the UUID decides, asked
 * btrfs-only. A device found on the locked fs is remembered; one that is not
 * is asked again next time.
 */
MU_TEST(test_fs_lock_a_btrfs_subvolume_is_verified_by_uuid_once) {
	struct statx root = fl_dir(0, 40), sub = fl_dir(0, 41);
	struct statx foreign = fl_dir(0, 42), plain = fl_dir(0, 43);
	bool sub_first, sub_again, foreign_first, foreign_again, plain_dir;
	bool sub_asked_btrfs_only;
	unsigned int calls_lock, calls_sub, calls_sub_again, calls_foreign;
	unsigned int unusable;
	char *err;

	fl_begin();
	fl_answers(FL_UUID_A, true, true);
	if (!lock_root(&fl_lock, fl_probe, "/vol", &root))
		abort();
	calls_lock = fl_calls;

	sub_first = same_fs(&fl_lock, fl_probe, "/vol/sub", &sub, false);
	calls_sub = fl_calls;
	sub_asked_btrfs_only = fl_btrfs_only;
	sub_again = same_fs(&fl_lock, fl_probe, "/vol/sub/dir", &sub, false);
	calls_sub_again = fl_calls;

	fl_answers(FL_UUID_B, true, true);	/* another btrfs below */
	foreign_first = same_fs(&fl_lock, fl_probe, "/vol/other", &foreign, false);
	foreign_again = same_fs(&fl_lock, fl_probe, "/vol/other/dir", &foreign, false);
	calls_foreign = fl_calls;

	fl_answers(FL_UUID_A, false, true);	/* not btrfs: no UUID given */
	plain_dir = same_fs(&fl_lock, fl_probe, "/vol/loop", &plain, false);
	unusable = fs_lock_roots_unusable(&fl_lock);
	err = fl_end();

	mu_check(sub_first);
	mu_check(calls_sub == calls_lock + 1);
	mu_check(sub_asked_btrfs_only);
	mu_check(sub_again);
	mu_check(calls_sub_again == calls_sub);		/* cached */
	mu_check(!foreign_first);
	mu_check(!foreign_again);
	mu_check(calls_foreign == calls_sub_again + 2);	/* not cached */
	mu_check(!plain_dir);
	mu_check(unusable == 0);
	mu_check(err[0] == '\0');
	g_free(err);
}

/*
 * A root on btrfs once the lock is set: on another btrfs, or one the probe
 * cannot read, is a root the run does not cover.
 */
MU_TEST(test_fs_lock_a_btrfs_root_on_another_filesystem_is_refused) {
	struct statx root = fl_dir(0, 40), other = fl_dir(0, 44);
	struct statx broken = fl_dir(0, 45);
	bool foreign, unreadable, seed_failed;
	unsigned int unusable_foreign, unusable;
	char *err;

	fl_begin();
	fl_answers(FL_UUID_A, true, true);
	if (!lock_root(&fl_lock, fl_probe, "/vol", &root))
		abort();
	fl_answers(FL_UUID_B, true, true);
	foreign = lock_root(&fl_lock, fl_probe, "/other", &other);
	unusable_foreign = fs_lock_roots_unusable(&fl_lock);
	fl_ret = 1;
	unreadable = lock_root(&fl_lock, fl_probe, "/broken", &broken);
	unusable = fs_lock_roots_unusable(&fl_lock);
	seed_failed = fs_lock_seed_failed(&fl_lock);
	err = fl_end();

	mu_check(!foreign);
	mu_check(unusable_foreign == 1);
	mu_check(!unreadable);
	mu_check(unusable == 2);
	mu_check(!seed_failed);
	mu_check(strstr(err, "Skipping /other: it is on another filesystem")
		 != NULL);
	g_free(err);
}

/*
 * A replayed hashfile pins the filesystem it was written on: a root on
 * another one is refused, said with both UUIDs, and counted three ways; the
 * first root on it then locks.
 */
MU_TEST(test_fs_lock_the_hashfile_uuid_pins_the_filesystem) {
	struct statx wrong = fl_dir(8, 5), right = fl_dir(8, 3);
	uuid_t null_uuid = {0}, a;
	bool pinned_by_null, pinned, refused, taken, failed_then, failed_after;
	unsigned int unusable, calls;
	uint64_t skips_before, skips;
	struct locked_fs after_refusal, after_lock;
	bool asked_btrfs_only;
	char *err;

	if (uuid_parse(FL_UUID_A, a))
		abort();
	fl_begin();
	fs_lock_pin(&fl_lock, null_uuid);
	pinned_by_null = fs_lock_pinned(&fl_lock);
	fs_lock_pin(&fl_lock, a);
	pinned = fs_lock_pinned(&fl_lock);

	skips_before = fl_unsupported_skips();
	fl_answers(FL_UUID_B, false, true);
	refused = lock_root(&fl_lock, fl_probe, "/b", &wrong);
	skips = fl_unsupported_skips();
	unusable = fs_lock_roots_unusable(&fl_lock);
	after_refusal = *fs_lock_get(&fl_lock);
	failed_then = fs_lock_seed_failed(&fl_lock);

	fl_answers(FL_UUID_A, false, false);
	taken = lock_root(&fl_lock, fl_probe, "/a", &right);
	calls = fl_calls;
	asked_btrfs_only = fl_btrfs_only;
	after_lock = *fs_lock_get(&fl_lock);
	fs_lock_root_seeded(&fl_lock);
	failed_after = fs_lock_seed_failed(&fl_lock);
	err = fl_end();

	mu_check(!pinned_by_null);
	mu_check(pinned);
	mu_check(!refused);
	mu_check(skips == skips_before + 1);
	mu_check(unusable == 1);
	mu_check(failed_then);
	mu_check(fl_uuid_is(after_refusal.uuid, FL_UUID_A));
	mu_check(after_refusal.dev == 0);
	mu_check(strcmp(err, "/b lives on fs " FL_UUID_B " while the hashfile "
			"is locked on fs " FL_UUID_A ".\n") == 0);

	mu_check(taken);
	mu_check(calls == 2);
	mu_check(!asked_btrfs_only);
	mu_check(fl_uuid_is(after_lock.uuid, FL_UUID_A));
	mu_check(after_lock.dev == makedev(8, 3));
	mu_check(!after_lock.is_btrfs);
	mu_check(after_lock.dedupe == DEDUPE_SUPPORT_UNKNOWN);
	mu_check(!failed_after);
	g_free(err);
}

/*
 * A root whose filesystem cannot be probed is locked onto nothing. With no
 * root seeded that is a seed failure, so the run fails loudly instead of
 * reporting nothing to do. It is also a root the run does not cover: beside
 * one that could be locked, it used to be dropped with exit 0.
 */
MU_TEST(test_fs_lock_a_root_that_cannot_be_probed_locks_nothing) {
	struct statx st = fl_dir(8, 1);
	bool unpinned, pinned_probe, then_ok, failed, failed_pinned, failed_after;
	unsigned int unusable, unusable_pinned, unusable_after;
	bool pinned_after, unlocked_failed, counted;
	uuid_t a;
	char *err;

	if (uuid_parse(FL_UUID_A, a))
		abort();
	fl_begin();
	fl_ret = 1;
	unpinned = lock_root(&fl_lock, fl_probe, "/a", &st);
	failed = fs_lock_seed_failed(&fl_lock);
	unusable = fs_lock_roots_unusable(&fl_lock);
	pinned_after = fs_lock_pinned(&fl_lock);

	fl_restart();
	fs_lock_pin(&fl_lock, a);
	pinned_probe = lock_root(&fl_lock, fl_probe, "/a", &st);
	failed_pinned = fs_lock_seed_failed(&fl_lock);
	unusable_pinned = fs_lock_roots_unusable(&fl_lock);

	fl_answers(FL_UUID_A, false, true);
	then_ok = lock_root(&fl_lock, fl_probe, "/a", &st);
	fs_lock_root_seeded(&fl_lock);
	failed_after = fs_lock_seed_failed(&fl_lock);
	unusable_after = fs_lock_roots_unusable(&fl_lock);

	fl_restart();
	fs_lock_root_unlocked(&fl_lock);
	unlocked_failed = fs_lock_seed_failed(&fl_lock);
	fs_lock_root_unusable(&fl_lock);
	counted = fs_lock_roots_unusable(&fl_lock) == 2;
	err = fl_end();

	mu_check(!unpinned);
	mu_check(failed);
	mu_check(unusable == 1);
	mu_check(!pinned_after);
	mu_check(!pinned_probe);
	mu_check(failed_pinned);
	mu_check(unusable_pinned == 1);
	mu_check(unusable_after == 1);
	mu_check(then_ok);
	mu_check(!failed_after);
	mu_check(unlocked_failed);
	mu_check(counted);
	mu_check(err[0] == '\0');
	g_free(err);
}

/*
 * Whether the run could use none of its roots, which is when it must not store
 * them for a replay: a root failed, and none was seeded. With no root counted
 * (the user's own filters dropped them all) the run did what it was asked.
 */
MU_TEST(test_fs_lock_none_usable_needs_a_root_that_failed) {
	bool none, filtered, one_good;
	char *err;

	fl_begin();
	filtered = fs_lock_none_usable(&fl_lock);
	fs_lock_root_unusable(&fl_lock);
	none = fs_lock_none_usable(&fl_lock);
	fs_lock_root_seeded(&fl_lock);
	one_good = fs_lock_none_usable(&fl_lock);
	err = fl_end();
	g_free(err);

	mu_check(!filtered);
	mu_check(none);
	mu_check(!one_good);
}

/* Lock onto a filesystem oans does not know, as the settle tests need. */
static void fl_lock_unknown(void)
{
	struct statx st = fl_dir(8, 1);

	fl_answers(FL_UUID_A, false, false);
	if (!lock_root(&fl_lock, fl_probe, "/a", &st) ||
	    fs_lock_get(&fl_lock)->dedupe != DEDUPE_SUPPORT_UNKNOWN)
		abort();
}

/*
 * One file's answer settles it: yes is usable at once, no refuses the run
 * (said, and counted as an unsupported filesystem).
 */
MU_TEST(test_fs_lock_a_files_answer_settles_the_filesystem) {
	bool yes, no;
	enum dedupe_support after_yes, after_no;
	uint64_t skips_before, skips_yes, skips_no;
	bool reported_yes;
	unsigned int tries_yes;
	char *err_yes, *err;

	fl_begin();
	fl_lock_unknown();
	skips_before = fl_unsupported_skips();
	yes = fs_lock_settle(&fl_lock, "/a/f", DEDUPE_SUPPORT_YES);
	after_yes = fs_lock_get(&fl_lock)->dedupe;
	tries_yes = fs_lock_get(&fl_lock)->dedupe_probe_tries;
	skips_yes = fl_unsupported_skips();
	reported_yes = fs_lock_report_unusable(&fl_lock);
	err_yes = g_strdup(fl_err->str);

	fl_restart();
	fl_lock_unknown();
	no = fs_lock_settle(&fl_lock, "/a/f", DEDUPE_SUPPORT_NO);
	after_no = fs_lock_get(&fl_lock)->dedupe;
	skips_no = fl_unsupported_skips();
	err = fl_end();

	mu_check(yes);
	mu_check(after_yes == DEDUPE_SUPPORT_YES);
	mu_check(tries_yes == 0);	/* a yes is no inconclusive answer */
	mu_check(skips_yes == skips_before);
	mu_check(!reported_yes);
	mu_check(err_yes[0] == '\0');

	mu_check(!no);
	mu_check(after_no == DEDUPE_SUPPORT_NO);
	mu_check(skips_no == skips_before + 1);
	mu_check(strcmp(err, "Error: this filesystem does not support "
			"FIDEDUPERANGE.\noans needs FIDEDUPERANGE to "
			"deduplicate; it is known to work on btrfs and XFS.\n")
		 == 0);
	g_free(err_yes);
	g_free(err);
}

/*
 * A file that cannot answer costs a try; FS_PROBE_MAX_TRIES of them refuse
 * the run, and the refusal names the count and the stacking-fs shape.
 */
MU_TEST(test_fs_lock_inconclusive_answers_stop_at_the_cap) {
	bool all_went_on = true, last;
	unsigned int tries_before_last, tries;
	enum dedupe_support dedupe;
	char *err_before_last, *err;
	char want[64];

	fl_begin();
	fl_lock_unknown();
	for (unsigned int i = 1; i < FS_PROBE_MAX_TRIES; i++)
		all_went_on &= fs_lock_settle(&fl_lock, "/a/f", DEDUPE_SUPPORT_UNKNOWN);
	tries_before_last = fs_lock_get(&fl_lock)->dedupe_probe_tries;
	err_before_last = g_strdup(fl_err->str);
	last = fs_lock_settle(&fl_lock, "/a/f", DEDUPE_SUPPORT_UNKNOWN);
	tries = fs_lock_get(&fl_lock)->dedupe_probe_tries;
	dedupe = fs_lock_get(&fl_lock)->dedupe;
	err = fl_end();

	snprintf(want, sizeof(want), " - %u file(s) were asked and none",
		 FS_PROBE_MAX_TRIES);
	mu_check(FS_PROBE_MAX_TRIES == 16);
	mu_check(all_went_on);
	mu_check(tries_before_last == FS_PROBE_MAX_TRIES - 1);
	mu_check(err_before_last[0] == '\0');
	mu_check(!last);
	mu_check(tries == FS_PROBE_MAX_TRIES);
	mu_check(dedupe == DEDUPE_SUPPORT_UNKNOWN);
	mu_check(strstr(err, want) != NULL);
	mu_check(strstr(err, "overlayfs") != NULL);
	mu_check(strstr(err, "only if the user") == NULL);
	g_free(err_before_last);
	g_free(err);
}

/*
 * A file that cannot host the probe costs no try, but FS_PROBE_MAX_UNASKED of
 * them refuse the run all the same, with the advice about permissions.
 */
MU_TEST(test_fs_lock_unaskable_files_stop_at_their_own_cap) {
	bool all_went_on = true, last;
	unsigned int unasked_before_last, unasked, tries;
	char *err_before_last, *err;
	char want[96];

	fl_begin();
	fl_lock_unknown();
	for (unsigned int i = 1; i < FS_PROBE_MAX_UNASKED; i++)
		all_went_on &= fs_lock_settle_unasked(&fl_lock, "/a/f", "it is too small");
	unasked_before_last = fs_lock_get(&fl_lock)->dedupe_probe_unasked;
	err_before_last = g_strdup(fl_err->str);
	last = fs_lock_settle_unasked(&fl_lock, "/a/f", "it is too small");
	unasked = fs_lock_get(&fl_lock)->dedupe_probe_unasked;
	tries = fs_lock_get(&fl_lock)->dedupe_probe_tries;
	err = fl_end();

	snprintf(want, sizeof(want), "gave up after %u file(s) that were too "
		 "small", FS_PROBE_MAX_UNASKED);
	mu_check(FS_PROBE_MAX_UNASKED == 1024);
	mu_check(all_went_on);
	mu_check(unasked_before_last == FS_PROBE_MAX_UNASKED - 1);
	mu_check(err_before_last[0] == '\0');
	mu_check(!last);
	mu_check(unasked == FS_PROBE_MAX_UNASKED);
	mu_check(tries == 0);
	mu_check(strstr(err, want) != NULL);
	mu_check(strstr(err, "A file can be asked, and deduplicated, only if "
			"the user running oans may write to it or owns it.\n")
		 != NULL);
	g_free(err_before_last);
	g_free(err);
}

/*
 * A walk that ended with the question open is reported, worded by what was
 * tried; a settled filesystem, or none locked, is not.
 */
MU_TEST(test_fs_lock_an_unsettled_filesystem_is_reported_by_what_was_tried) {
	bool unlocked, none, some_unasked, some_tried;
	char *err_none, *err_unasked, *err;

	fl_begin();
	unlocked = fs_lock_report_unusable(&fl_lock);
	fl_lock_unknown();
	none = fs_lock_report_unusable(&fl_lock);
	err_none = g_strdup(fl_err->str);
	g_string_truncate(fl_err, 0);

	for (int i = 0; i < 3; i++)
		fs_lock_settle_unasked(&fl_lock, "/a/f", "it is not writable");
	some_unasked = fs_lock_report_unusable(&fl_lock);
	err_unasked = g_strdup(fl_err->str);
	g_string_truncate(fl_err, 0);

	fs_lock_settle(&fl_lock, "/a/f", DEDUPE_SUPPORT_UNKNOWN);
	fs_lock_settle(&fl_lock, "/a/f", DEDUPE_SUPPORT_UNKNOWN);
	some_tried = fs_lock_report_unusable(&fl_lock);
	err = fl_end();

	mu_check(!unlocked);
	mu_check(none);
	mu_check(strstr(err_none, "Error: no file was available to test") ==
		 err_none);
	mu_check(strstr(err_none, "only if the user") == NULL);
	mu_check(some_unasked);
	mu_check(strstr(err_unasked, "Error: no file could test whether this "
			"filesystem supports FIDEDUPERANGE - 3 file(s) were "
			"too small") == err_unasked);
	mu_check(strstr(err_unasked, "only if the user") != NULL);
	mu_check(some_tried);
	mu_check(strstr(err, " - 2 file(s) were asked and none could answer")
		 != NULL);
	g_free(err_none);
	g_free(err_unasked);
	g_free(err);
}

/*
 * The walkers' entry point: a directory below a root is never a root, so a
 * mount there is neither said at default verbosity nor counted.
 */
MU_TEST(test_fs_lock_a_walker_never_counts_a_root) {
	struct statx root = fl_dir(8, 1), mount = fl_dir(8, 7);
	bool same, other;
	unsigned int unusable;
	char *err;

	fl_begin();
	fl_answers(FL_UUID_A, false, true);
	if (!lock_root(&fl_lock, fl_probe, "/a", &root))
		abort();
	same = fs_lock_same_fs(&fl_lock, "/a/dir", &root);
	other = fs_lock_same_fs(&fl_lock, "/a/mnt", &mount);
	unusable = fs_lock_roots_unusable(&fl_lock);
	err = fl_end();

	mu_check(same);
	mu_check(!other);
	mu_check(unusable == 0);
	mu_check(err[0] == '\0');
	g_free(err);
}

/*
 * btrfs and XFS are usable by name; anything else is asked. The test hook
 * drops the fast path, so the probe decides for those two as well.
 */
MU_TEST(test_fs_lock_only_btrfs_and_xfs_are_known_by_name) {
	struct statfs btrfs = { .f_type = BTRFS_SUPER_MAGIC };
	struct statfs xfs = { .f_type = XFS_SB_MAGIC };
	struct statfs ext4 = { .f_type = EXT4_SUPER_MAGIC };
	struct fs_lock lock = { .force_probe = false };
	bool b, x, e, forced_b, forced_x;

	b = is_fs_allowlisted(&lock, &btrfs);
	x = is_fs_allowlisted(&lock, &xfs);
	e = is_fs_allowlisted(&lock, &ext4);
	lock.force_probe = true;
	forced_b = is_fs_allowlisted(&lock, &btrfs);
	forced_x = is_fs_allowlisted(&lock, &xfs);

	mu_check(b);
	mu_check(x);
	mu_check(!e);
	mu_check(!forced_b);
	mu_check(!forced_x);
}
