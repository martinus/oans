/*
 * dedupe_report_print(): the end-of-dedupe summary the front end prints from
 * what dedupe_phase_end() returned and what the scan covered: -q's one line
 * (byte for byte what run_dedupe.c printed before step 4.1), or the table.
 *
 * Compiled as part of tu_dedupe_report.c, which #includes dedupe_report.c.
 * Colours are off in the suite (term.c's col_* stay ""), but for the test that
 * sets them to markers.
 */
#include "log.h"

static GString *dr_out, *dr_err;

static void dr_sink(FILE *stream, const char *fmt, va_list args)
{
	g_string_append_vprintf(stream == stdout ? dr_out : dr_err, fmt, args);
}

/*
 * Print `r` and `scan` as `-q` (or not) would after `elapsed` seconds;
 * returns stdout's text (g_free it).
 */
static char *dr_print_at(const struct dedupe_report *r,
			 const struct scan_totals *scan, int q, int v,
			 double elapsed)
{
	int saved_quiet = quiet, saved_verbose = verbose;

	dr_out = g_string_new(NULL);
	dr_err = g_string_new(NULL);
	quiet = q;
	verbose = v;
	log_set_sink(dr_sink);
	dedupe_report_print(r, scan, elapsed);
	log_set_sink(NULL);
	quiet = saved_quiet;
	verbose = saved_verbose;
	/* The summary is all stdout: anything on stderr fails the compare. */
	if (dr_err->len)
		g_string_append_printf(dr_out, "<stderr: %s>", dr_err->str);
	g_string_free(dr_err, TRUE);
	return g_string_free(dr_out, FALSE);
}

static char *dr_print(const struct dedupe_report *r, int q, int v)
{
	static const struct scan_totals none;

	return dr_print_at(r, &none, q, v, 2.25);
}

static bool dr_is(char *got, const char *want)
{
	bool same = strcmp(got, want) == 0;

	if (!same)
		fprintf(stderr, "got:\n%s\nwant:\n%s\n", got, want);
	g_free(got);
	return same;
}

MU_TEST(test_dedupe_report_quiet_lines) {
	struct dedupe_report r = { 0 };

	mu_check(dr_is(dr_print(&r, 1, 0), "Nothing to deduplicate (2.2s)\n"));

	r.groups = 1;
	r.reclaimed = 1536;
	mu_check(dr_is(dr_print(&r, 1, 0),
		       "Reclaimed 1.5 KiB across 1 group in 2.2s\n"));

	/* Only the causes that occurred, in a fixed order; -q prints it too. */
	r.groups = 2;
	r.dest_changed = 2;
	r.dest_errors = 1;
	r.dest_already_shared = 9;	/* not a -q line */
	mu_check(dr_is(dr_print(&r, 1, 0),
		       "Reclaimed 1.5 KiB across 2 groups in 2.2s\n"
		       "Not deduped: 2 changed since scan, 1 failed "
		       "(rerun with -v for detail)\n"));

	/* The machine-readable line: on whether it was measured, not on -q. */
	r.dest_changed = r.dest_errors = 0;
	r.net_shared_measured = true;
	r.net_shared = 8192;
	mu_check(dr_is(dr_print(&r, 1, 0),
		       "Reclaimed 1.5 KiB across 2 groups in 2.2s\n"
		       "Comparison of extent info shows a net change in "
		       "shared extents of: 8192\n"));
}

/*
 * A run that changed nothing prints the same table as one that did, zeros
 * included: no "Nothing to deduplicate." in its place, and the scan's figures
 * still there.
 */
MU_TEST(test_dedupe_report_a_run_that_changed_nothing_prints_zeros) {
	struct dedupe_report r = { 0 };
	struct scan_totals scan = { .files = 1234, .bytes = 5ULL << 20 };

	mu_check(dr_is(dr_print_at(&r, &scan, 0, 0, 1.25),
		       "Summary\n"
		       "  Files scanned           1,234     5.0 MiB\n"
		       "  Files hashed                0         0 B\n"
		       "  Files deduped               0\n"
		       "  Duplicate groups            0\n"
		       "  Reclaimed                             0 B\n"
		       "  Elapsed                             1.2 s\n"));
}

/*
 * Each row's figure from its own field, a count with thousands separators
 * and a size, each right-aligned in a column of fixed least width, so this
 * run's table lines up with the zero run's above. A wider value widens its
 * column.
 */
MU_TEST(test_dedupe_report_rows_take_their_own_figures_right_aligned) {
	struct dedupe_report r = {
		.groups = 16359, .reclaimed = 974651392, .dest_deduped = 20070,
	};
	struct scan_totals scan = {
		.files = 421670, .bytes = 15032385536ULL,
		.hashed_files = 421631, .hashed_bytes = 14817637171ULL,
	};

	mu_check(dr_is(dr_print_at(&r, &scan, 0, 0, 10.125),
		       "Summary\n"
		       "  Files scanned         421,670    14.0 GiB\n"
		       "  Files hashed          421,631    13.8 GiB\n"
		       "  Files deduped          20,070\n"
		       "  Duplicate groups       16,359\n"
		       "  Reclaimed                       929.5 MiB\n"
		       "  Elapsed                            10.1 s\n"));

	r = (struct dedupe_report){ 0 };
	scan = (struct scan_totals){ .files = 1234567890,
				     .bytes = 1073636966ULL };
	mu_check(dr_is(dr_print_at(&r, &scan, 0, 0, 1234567.8),
		       "Summary\n"
		       "  Files scanned     1,234,567,890   1023.9 MiB\n"
		       "  Files hashed                  0          0 B\n"
		       "  Files deduped                 0\n"
		       "  Duplicate groups              0\n"
		       "  Reclaimed                                0 B\n"
		       "  Elapsed                          1234567.8 s\n"));
}

/*
 * Why destinations were left alone: rows of the same table, the count in the
 * count column. One cause is named alone; several each keep their count.
 */
MU_TEST(test_dedupe_report_not_deduped_and_already_shared_are_rows) {
	struct dedupe_report r = { 0 };

	r.dest_already_shared = 1;
	mu_check(dr_is(dr_print(&r, 0, 0),
		       "Summary\n"
		       "  Files scanned               0         0 B\n"
		       "  Files hashed                0         0 B\n"
		       "  Files deduped               0\n"
		       "  Duplicate groups            0\n"
		       "  Reclaimed                             0 B\n"
		       "  Elapsed                             2.2 s\n"
		       "  Already shared              1  "
		       "file skipped (no work needed)\n"));

	r.groups = 3;
	r.reclaimed = 3ULL << 20;
	r.dest_deduped = 5;
	r.dest_differs = 4;
	r.dest_already_shared = 2;
	mu_check(dr_is(dr_print(&r, 0, 0),
		       "Summary\n"
		       "  Files scanned               0         0 B\n"
		       "  Files hashed                0         0 B\n"
		       "  Files deduped               5\n"
		       "  Duplicate groups            3\n"
		       "  Reclaimed                         3.0 MiB\n"
		       "  Elapsed                             2.2 s\n"
		       "  Not deduped                 4  content mismatch "
		       "(rerun with -v for detail)\n"
		       "  Already shared              2  "
		       "files skipped (no work needed)\n"));

	r.dest_changed = 12;
	r.dest_errors = 1;
	r.dest_already_shared = 0;
	mu_check(dr_is(dr_print(&r, 0, 0),
		       "Summary\n"
		       "  Files scanned               0         0 B\n"
		       "  Files hashed                0         0 B\n"
		       "  Files deduped               5\n"
		       "  Duplicate groups            3\n"
		       "  Reclaimed                         3.0 MiB\n"
		       "  Elapsed                             2.2 s\n"
		       "  Not deduped                17  "
		       "12 changed since scan, 4 content mismatch, 1 failed "
		       "(rerun with -v for detail)\n"));
}

/* The machine-readable line follows the table, on whether it was measured. */
MU_TEST(test_dedupe_report_net_change_line_follows_the_table) {
	struct dedupe_report r = {
		.groups = 1, .reclaimed = 3ULL << 20,
		.net_shared_measured = true,
		.net_shared = 0,	/* measured 0 still prints */
	};

	mu_check(dr_is(dr_print(&r, 0, 0),
		       "Summary\n"
		       "  Files scanned               0         0 B\n"
		       "  Files hashed                0         0 B\n"
		       "  Files deduped               0\n"
		       "  Duplicate groups            1\n"
		       "  Reclaimed                         3.0 MiB\n"
		       "  Elapsed                             2.2 s\n"
		       "Comparison of extent info shows a net change in "
		       "shared extents of: 0\n"));
}

/*
 * Colours: the heading bold blue, each label dim, Reclaimed's size green and
 * no other figure coloured, the -v hint dim. Markers stand in for the escapes.
 */
MU_TEST(test_dedupe_report_colours_only_labels_reclaimed_and_the_hint) {
	const char *saved[6] = { col_reset, col_bold, col_dim, col_blue,
				 col_green, col_red };
	struct dedupe_report r = { .groups = 1, .reclaimed = 1024,
				   .dest_errors = 2 };
	char *got;

	col_reset = "</>"; col_bold = "<b>"; col_dim = "<d>";
	col_blue = "<u>"; col_green = "<g>"; col_red = "<r>";
	got = dr_print(&r, 0, 0);
	col_reset = saved[0]; col_bold = saved[1]; col_dim = saved[2];
	col_blue = saved[3]; col_green = saved[4]; col_red = saved[5];

	mu_check(dr_is(got,
		       "<b><u>Summary</>\n"
		       "  <d>Files scanned</>               0         0 B\n"
		       "  <d>Files hashed</>                0         0 B\n"
		       "  <d>Files deduped</>               0\n"
		       "  <d>Duplicate groups</>            1\n"
		       "  <d>Reclaimed</>                      "
		       "<g>   1.0 KiB</>\n"
		       "  <d>Elapsed</>                             2.2 s\n"
		       "  <d>Not deduped</>                 2  failed "
		       "<d>(rerun with -v for detail)</>\n"));
}

/* The lone-member count is a -v line, printed before the summary. */
MU_TEST(test_dedupe_report_lone_groups_under_verbose) {
	struct dedupe_report r = { .single_groups_skipped = 6 };

	mu_check(dr_is(dr_print(&r, 1, 0), "Nothing to deduplicate (2.2s)\n"));
	mu_check(dr_is(dr_print(&r, 1, 1),
		       "6 groups skipped: fewer than two members loaded\n"
		       "Nothing to deduplicate (2.2s)\n"));
}
