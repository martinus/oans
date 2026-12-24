/*
 * Changing the hashfile without a scan (hashfile_admin.c): -R, the
 * missing-hashfile check, and the stdin line reader -R and the stdin scan
 * share.
 *
 * Compiled as part of tu_hashfile_admin.c, which #includes the source.
 */
#include <stdio_ext.h>

/* Point stdin at `text`; answers the saved descriptor for ha_stdin_restore(). */
static int ha_stdin_from(const char *text)
{
	FILE *f = tmpfile();
	int saved = dup(STDIN_FILENO);

	if (!f || saved < 0 || fputs(text, f) < 0 || fflush(f) ||
	    fseek(f, 0, SEEK_SET) || dup2(fileno(f), STDIN_FILENO) < 0)
		abort();
	fclose(f);
	__fpurge(stdin);
	clearerr(stdin);
	return saved;
}

static void ha_stdin_restore(int saved)
{
	if (dup2(saved, STDIN_FILENO) < 0)
		abort();
	close(saved);
	__fpurge(stdin);
	clearerr(stdin);
}

/* A hashfile in `dir` holding rows for the files `names` (made on disk too),
 * spelled as the walk stores them: absolute, symlinks resolved. */
static char *ha_hashfile(const char *dir, const char *const *names, int n)
{
	char *path = g_strdup_printf("%s/h.db", dir);
	struct dbhandle *db;

	db = dbfile_open_handle(path);
	if (!db)
		abort();
	for (int i = 0; i < n; i++) {
		char file[PATH_MAX];

		scratch_file(dir, names[i], 10, 'x', file);
		put_row(db, file, 100 + (uint64_t)i, 0, 10, 1);
	}
	dbfile_close_handle(db);
	return path;
}

static uint64_t ha_count(char *path, const char *name)
{
	struct dbhandle *db = dbfile_open_handle(path);
	char *sql = name ?
		sqlite3_mprintf("select count(*) from files where filename = %Q",
				name) :
		sqlite3_mprintf("select count(*) from files");
	uint64_t n;

	if (!db || !sql)
		abort();
	n = dbfile_query_u64(db->db, sql);
	sqlite3_free(sql);
	dbfile_close_handle(db);
	return n;
}

MU_TEST(test_hashfile_admin_exists_names_what_is_missing) {
	char dir[PATH_MAX], file[PATH_MAX], *path, *want;
	char *out[2], *err[2];
	struct capture c;
	bool there[2];

	scratch_make(dir, "admin");
	path = g_strdup_printf("%s/none.db", dir);
	capture_start(&c);
	there[0] = hashfile_exists(path, "nothing to remove");
	capture_stop(&c, &out[0], &err[0]);
	scratch_file(dir, "none.db", 0, 0, file);
	capture_start(&c);
	there[1] = hashfile_exists(path, "nothing to remove");
	capture_stop(&c, &out[1], &err[1]);
	scratch_remove(dir);

	want = g_strdup_printf("Error: nothing to remove, and there is no "
			       "hashfile %s: %s\n", path, strerror(ENOENT));
	mu_check(!there[0]);
	mu_assert_string_eq("", out[0]);
	mu_assert_string_eq(want, err[0]);
	mu_check(there[1]);
	mu_assert_string_eq("", out[1]);
	mu_assert_string_eq("", err[1]);
	g_free(want);
	g_free(path);
	for (int i = 0; i < 2; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

/*
 * -R resolves a relative name to the absolute one the walk stored (#282): it
 * used to look the name up as typed, say "Removed" and remove nothing. A name
 * with no row is said and makes the status 1; the others still go. The status
 * is the call's: a second -R in the process starts from 0.
 */
MU_TEST(test_hashfile_admin_rm_resolves_relative_names_and_reports_misses) {
	static const char *const names[] = { "f1", "f2", "f3" };
	char dir[PATH_MAX], cwd[PATH_MAX], *path, *f3, *want_err, *want_out;
	char *files[] = { "f1", "nothere", "./f2" };
	char *files_v[] = { "f3" };
	int saved_v = verbose, ret[2];
	uint64_t left, left_f3, left_v;
	char *out[2], *err[2];
	struct capture c;

	scratch_make(dir, "admin");
	path = ha_hashfile(dir, names, 3);
	f3 = g_strdup_printf("%s/f3", dir);
	want_err = g_strdup_printf("\"%s/nothere\" is not in the hashfile\n",
				   dir);
	want_out = g_strdup_printf("Removed \"%s\" from hashfile.\n", f3);
	if (!getcwd(cwd, sizeof(cwd)) || chdir(dir))
		abort();

	capture_start(&c);
	ret[0] = rm_db_files(path, false, 3, files);
	capture_stop(&c, &out[0], &err[0]);
	left = ha_count(path, NULL);
	left_f3 = ha_count(path, f3);

	verbose = 1;
	capture_start(&c);
	ret[1] = rm_db_files(path, false, 1, files_v);
	capture_stop(&c, &out[1], &err[1]);
	verbose = saved_v;
	left_v = ha_count(path, NULL);
	if (chdir(cwd))
		abort();
	scratch_remove(dir);

	mu_assert_int_eq(1, ret[0]);
	mu_assert_string_eq("", out[0]);
	mu_assert_string_eq(want_err, err[0]);
	mu_check(left == 1);
	mu_check(left_f3 == 1);

	mu_assert_int_eq(0, ret[1]);
	mu_assert_string_eq(want_out, out[1]);
	mu_assert_string_eq("", err[1]);
	mu_check(left_v == 0);
	g_free(want_err);
	g_free(want_out);
	g_free(f3);
	g_free(path);
	for (int i = 0; i < 2; i++) {
		g_free(out[i]);
		g_free(err[i]);
	}
}

struct ha_lines {
	GPtrArray	*lines;
	unsigned int	stop_after;	/* answer 7 on this line (1-based), 0: never */
};

static int ha_collect(char *line, void *arg)
{
	struct ha_lines *l = arg;

	g_ptr_array_add(l->lines, g_strdup(line));
	return l->lines->len == l->stop_after ? 7 : 0;
}

/* `-R -` reads the names from stdin, the last line without its newline too. */
MU_TEST(test_hashfile_admin_rm_reads_names_from_stdin) {
	static const char *const names[] = { "a", "b", "c" };
	char dir[PATH_MAX], *path, *list;
	char *files[] = { "-" };
	char *out, *err;
	struct capture c;
	uint64_t left;
	int saved, ret;

	scratch_make(dir, "admin");
	path = ha_hashfile(dir, names, 3);
	list = g_strdup_printf("%s/a\n%s/b", dir, dir);

	saved = ha_stdin_from(list);
	capture_start(&c);
	ret = rm_db_files(path, true, 1, files);
	capture_stop(&c, &out, &err);
	ha_stdin_restore(saved);
	left = ha_count(path, NULL);
	scratch_remove(dir);

	mu_assert_int_eq(0, ret);
	mu_assert_string_eq("", out);
	mu_assert_string_eq("", err);
	mu_check(left == 1);
	g_free(list);
	g_free(path);
	g_free(out);
	g_free(err);
}

/*
 * Without stdin_list "-" is a file called that, as the man page says of one
 * beside other names: a list on stdin is not touched. It used to be removed too.
 */
MU_TEST(test_hashfile_admin_rm_a_dash_among_names_is_a_file) {
	static const char *const names[] = { "a", "b", "-" };
	char dir[PATH_MAX], cwd[PATH_MAX], *path, *list, *b;
	char *files[] = { "a", "-" };
	char *out, *err;
	struct capture c;
	uint64_t left, left_b;
	int saved, ret;

	scratch_make(dir, "admin");
	path = ha_hashfile(dir, names, 3);
	b = g_strdup_printf("%s/b", dir);
	list = g_strdup_printf("%s\n", b);
	if (!getcwd(cwd, sizeof(cwd)) || chdir(dir))
		abort();

	saved = ha_stdin_from(list);
	capture_start(&c);
	ret = rm_db_files(path, false, 2, files);
	capture_stop(&c, &out, &err);
	ha_stdin_restore(saved);
	left = ha_count(path, NULL);
	left_b = ha_count(path, b);
	if (chdir(cwd))
		abort();
	scratch_remove(dir);

	mu_assert_int_eq(0, ret);
	mu_assert_string_eq("", err);
	mu_check(left == 1);
	mu_check(left_b == 1);
	g_free(list);
	g_free(b);
	g_free(path);
	g_free(out);
	g_free(err);
}

/*
 * A list that cannot be read is an error, for -R and for the scan that shares
 * the reader: it read as an empty list, and `-R -` exited 0 having removed
 * nothing. A directory on stdin fails the read itself.
 */
MU_TEST(test_hashfile_admin_an_unreadable_list_is_an_error) {
	static const char *const names[] = { "a" };
	char dir[PATH_MAX], *path, *want;
	char *files[] = { "-" };
	char *out, *err;
	struct capture c;
	struct ha_lines l = { g_ptr_array_new_with_free_func(g_free), 0 };
	int saved, fd, ret_lines, ret_rm;

	scratch_make(dir, "admin");
	path = ha_hashfile(dir, names, 1);
	saved = ha_stdin_from("");
	fd = open(dir, O_RDONLY | O_DIRECTORY);
	if (fd < 0 || dup2(fd, STDIN_FILENO) < 0)
		abort();
	close(fd);
	capture_start(&c);
	ret_lines = for_each_stdin_line(ha_collect, &l);
	clearerr(stdin);
	ret_rm = rm_db_files(path, true, 1, files);
	capture_stop(&c, &out, &err);
	ha_stdin_restore(saved);
	scratch_remove(dir);

	want = g_strdup_printf("Error: cannot read the list on standard input: "
			       "%1$s\nError: cannot read the list on standard "
			       "input: %1$s\n", strerror(EISDIR));
	mu_assert_int_eq(-1, ret_lines);
	mu_assert_int_eq(0, (int)l.lines->len);
	mu_assert_int_eq(-1, ret_rm);
	mu_assert_string_eq("", out);
	mu_assert_string_eq(want, err);
	g_ptr_array_free(l.lines, TRUE);
	g_free(want);
	g_free(path);
	g_free(out);
	g_free(err);
}

/* -R on a hashfile that is not there creates none (#284) and fails. */
MU_TEST(test_hashfile_admin_rm_on_a_missing_hashfile_creates_none) {
	char dir[PATH_MAX], *path, *want;
	char *files[] = { "/x" };
	char *out, *err;
	struct capture c;
	struct stat st;
	bool created;
	int ret;

	scratch_make(dir, "admin");
	path = g_strdup_printf("%s/typo.db", dir);
	capture_start(&c);
	ret = rm_db_files(path, false, 1, files);
	capture_stop(&c, &out, &err);
	created = stat(path, &st) == 0;
	scratch_remove(dir);

	want = g_strdup_printf("Error: nothing to remove, and there is no "
			       "hashfile %s: %s\n", path, strerror(ENOENT));
	mu_assert_int_eq(-1, ret);
	mu_check(!created);
	mu_assert_string_eq("", out);
	mu_assert_string_eq(want, err);
	g_free(want);
	g_free(path);
	g_free(out);
	g_free(err);
}

/*
 * Each stdin line reaches the callback whole, without its newline, however
 * long: whether a path is too long is the consumer's business, and a bound
 * here meant `oans -L | oans -R -` silently kept exactly the deep files #117
 * made storable. A nonzero answer stops the loop and is passed through.
 */
MU_TEST(test_hashfile_admin_stdin_lines_have_no_length_limit) {
	char *deep = g_malloc(3 * PATH_MAX + 1);
	char *text;
	struct ha_lines all = { g_ptr_array_new_with_free_func(g_free), 0 };
	struct ha_lines two = { g_ptr_array_new_with_free_func(g_free), 2 };
	int saved, ret_all, ret_two;

	memset(deep, 'd', 3 * PATH_MAX);
	deep[0] = '/';
	deep[3 * PATH_MAX] = '\0';
	text = g_strdup_printf("%s\nshort\n\nlast", deep);

	saved = ha_stdin_from(text);
	ret_all = for_each_stdin_line(ha_collect, &all);
	ha_stdin_restore(saved);
	saved = ha_stdin_from(text);
	ret_two = for_each_stdin_line(ha_collect, &two);
	ha_stdin_restore(saved);

	mu_assert_int_eq(0, ret_all);
	mu_assert_int_eq(4, (int)all.lines->len);
	mu_assert_string_eq(deep, g_ptr_array_index(all.lines, 0));
	mu_assert_string_eq("short", g_ptr_array_index(all.lines, 1));
	mu_assert_string_eq("", g_ptr_array_index(all.lines, 2));
	mu_assert_string_eq("last", g_ptr_array_index(all.lines, 3));
	mu_assert_int_eq(7, ret_two);
	mu_assert_int_eq(2, (int)two.lines->len);
	g_ptr_array_free(all.lines, TRUE);
	g_ptr_array_free(two.lines, TRUE);
	g_free(text);
	g_free(deep);
}
