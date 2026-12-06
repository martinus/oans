/*
 * dedupe_report_print(): the end-of-dedupe summary the front end prints from
 * what dedupe_phase_end() returned. Byte for byte what run_dedupe.c printed
 * before step 4.1, now through the log sink.
 *
 * Compiled as part of tu_plain.c: dedupe_report.c is linked, and colours are
 * off in the suite (term.c's col_* stay "").
 */
#include "dedupe_report.h"
#include "log.h"

static GString *dr_out, *dr_err;

static void dr_sink(FILE *stream, const char *fmt, va_list args)
{
	g_string_append_vprintf(stream == stdout ? dr_out : dr_err, fmt, args);
}

/* Print `r` as `-q` (or not) would; returns stdout's text (g_free it). */
static char *dr_print(const struct dedupe_report *r, int q, int v)
{
	int saved_quiet = quiet, saved_verbose = verbose;

	dr_out = g_string_new(NULL);
	dr_err = g_string_new(NULL);
	quiet = q;
	verbose = v;
	log_set_sink(dr_sink);
	dedupe_report_print(r, 2.25);
	log_set_sink(NULL);
	quiet = saved_quiet;
	verbose = saved_verbose;
	/* The summary is all stdout: anything on stderr fails the compare. */
	if (dr_err->len)
		g_string_append_printf(dr_out, "<stderr: %s>", dr_err->str);
	g_string_free(dr_err, TRUE);
	return g_string_free(dr_out, FALSE);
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

MU_TEST(test_dedupe_report_full_block) {
	struct dedupe_report r = { 0 };

	mu_check(dr_is(dr_print(&r, 0, 0), "Nothing to deduplicate.\n"));

	r.dest_already_shared = 1;
	mu_check(dr_is(dr_print(&r, 0, 0),
		       "Nothing to deduplicate.\n"
		       "  Already shared 1 file skipped (no work needed)\n"));

	r.groups = 3;
	r.reclaimed = 3ULL << 20;
	r.dest_differs = 4;
	r.dest_already_shared = 2;
	mu_check(dr_is(dr_print(&r, 0, 0),
		       "Summary\n"
		       "  Reclaimed      3.0 MiB across 3 groups\n"
		       "  Elapsed        2.2s\n"
		       "  Not deduped    4 content mismatch "
		       "(rerun with -v for detail)\n"
		       "  Already shared 2 files skipped (no work needed)\n"));

	r.dest_differs = 0;
	r.dest_already_shared = 0;
	r.groups = 1;
	r.net_shared_measured = true;
	r.net_shared = 0;	/* measured 0 still prints */
	mu_check(dr_is(dr_print(&r, 0, 0),
		       "Summary\n"
		       "  Reclaimed      3.0 MiB across 1 group\n"
		       "  Elapsed        2.2s\n"
		       "Comparison of extent info shows a net change in "
		       "shared extents of: 0\n"));
}

/* The lone-member count is a -v line, printed before the summary. */
MU_TEST(test_dedupe_report_lone_groups_under_verbose) {
	struct dedupe_report r = { .single_groups_skipped = 6 };

	mu_check(dr_is(dr_print(&r, 1, 0), "Nothing to deduplicate (2.2s)\n"));
	mu_check(dr_is(dr_print(&r, 1, 1),
		       "6 groups skipped: fewer than two members loaded\n"
		       "Nothing to deduplicate (2.2s)\n"));
}
