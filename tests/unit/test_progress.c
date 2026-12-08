/*
 * The live progress block.
 *
 * Compiled as part of tu_scan.c, which is where the sources these tests reach
 * into are #included.
 */
MU_TEST(test_progress_copy_path) {
	char buf[32];

	/* Fits: copied verbatim. */
	progress_copy_path(buf, sizeof(buf), "abc");
	mu_check(strcmp(buf, "abc") == 0);

	/* Exactly filling the buffer (len == cap) must still elide. */
	progress_copy_path(buf, 4, "abcd");
	mu_check(strlen(buf) < 4);

	/*
	 * Too long: elided with the renderer's single "…", keeping the real
	 * head and the basename so both ends stay readable.
	 */
	progress_copy_path(buf, sizeof(buf),
			   "/a/very/long/directory/path/basename.txt");
	mu_check(strlen(buf) < sizeof(buf));
	mu_check(strstr(buf, "…") != NULL);
	mu_check(buf[0] == '/');                       /* real head kept */
	mu_check(strstr(buf, "name.txt") != NULL);     /* basename kept */

	/* Degenerate caps must stay in bounds and NUL-terminated. */
	for (size_t cap = 1; cap <= sizeof(buf); cap++) {
		memset(buf, 'X', sizeof(buf));
		progress_copy_path(buf, cap, "/some/quite/long/path/name.txt");
		mu_check(strlen(buf) < cap);
		mu_check(buf[cap - 1] == '\0' || buf[cap - 1] == 'X');
	}

	/* cap 0 writes nothing at all. */
	memset(buf, 'X', sizeof(buf));
	progress_copy_path(buf, 0, "abcdef");
	mu_check(buf[0] == 'X');
}

/*
 * A path is shortened twice on its way to the screen: once into the worker
 * slot's fixed buffer, then again to the terminal width. Both stages use
 * ellipsize_path(), so the drawn line carries exactly one "…" -- not one
 * marker per stage -- and still shows the real head and the real basename.
 */
MU_TEST(test_progress_path_two_stage_render) {
	char deep[9000];
	char slot[PATH_MAX + 1];
	char drawn[PATH_MAX + 4];
	size_t n = 0;
	const char *p;
	int markers = 0;

	n += snprintf(deep + n, sizeof(deep) - n, "/head-marker");
	while (n < sizeof(deep) - 300)
		n += snprintf(deep + n, sizeof(deep) - n, "/%0*d", 200, 7);
	snprintf(deep + n, sizeof(deep) - n, "/basename.txt");
	mu_check(strlen(deep) > PATH_MAX);

	progress_copy_path(slot, sizeof(slot), deep);
	ellipsize_path(slot, drawn, sizeof(drawn), 100);

	for (p = drawn; (p = strstr(p, "…")); p += strlen("…"))
		markers++;
	mu_check(markers == 1);
	mu_check(strstr(drawn, "/head-marker") == drawn);
	mu_check(strstr(drawn, "basename.txt") != NULL);
}

/* Does the renderer draw this slot as idle right now? */
static bool slot_is_idle(struct pscan_thread *t)
{
	struct slot_view v;

	view_slot(&v, t, 1, g_get_monotonic_time());
	return v.status == thread_idle;
}

struct pop_one {
	struct scan_workq *q;
	struct file_to_scan *got;
};

static gpointer pop_one(gpointer arg)
{
	struct pop_one *p = arg;

	p->got = scan_workq_pop(p->q);
	return NULL;
}

MU_TEST(test_starved_worker_line_reads_idle) {
	/*
	 * A csum worker holds its display line across files, so the status the
	 * last file left behind ("commit") is what a starved queue would keep
	 * showing - for the whole rest of a walk-bound run. The worker publishes
	 * how long it has been waiting for its next file and the renderer draws
	 * a long enough wait as idle; a short one (the gap between two small
	 * files) must still show the file's real status, or the line flickers.
	 */
	struct scan_workq q = {0};
	struct file_to_scan file = { .filesize = 4096, .file_position = 1 };
	struct pop_one pop = { .q = &q };
	struct pscan_thread *slot = pscan_claim_slot(4242, thread_committing);
	GThread *popper;

	/* On the stack: GLib needs no init only for a zeroed static. */
	g_mutex_init(&q.lock);
	g_cond_init(&q.cond);
	/* Waiting on an empty queue: the worker blocks in the pop. */
	popper = g_thread_new("pop", pop_one, &pop);

	pscan_slot_waiting(slot, true);
	mu_check(!slot_is_idle(slot));			/* just started waiting */
	slot->waiting_since -= IDLE_AFTER_US + 1;	/* ... a while ago */
	mu_check(slot_is_idle(slot));

	/* Still claimed while it waits, so no sibling takes over its line. */
	mu_check(pscan_claim_slot(4243, thread_scanning) != slot);

	/* Back to work: the line shows the file again, not idle. */
	scan_workq_push(&q, &file);
	g_thread_join(popper);
	pscan_slot_waiting(slot, false);
	mu_check(pop.got == &file);
	mu_check(!slot_is_idle(slot));
	g_cond_clear(&q.cond);
	g_mutex_clear(&q.lock);

	pscan_free_threads(&pstate);
}

/* Within eps of expected. */
MU_TEST(test_scan_eta) {
	const uint64_t GiB = 1ull << 30, W = 1ull << 30;   /* 1 GiB per-file weight */

	/* Weighted progress: work = bytes + W*files, ETA = elapsed*(total-done)/done. */

	/* Nothing scanned yet -> no estimate. */
	mu_check(scan_eta_seconds(0, 0, 4 * GiB, 0, W, 10.0) < 0.0);

	/* Pure files (weight is what counts): 1 of 4 files done in 10 s -> 30 s left.
	 * done_work = W, total_work = 4*W, eta = 10*(4-1)/1. */
	mu_check(near(scan_eta_seconds(0, 1, 0, 4, W, 10.0), 30.0, 1e-6));

	/* Pure bytes: 2 of 8 GiB in 12 s -> 36 s. */
	mu_check(near(scan_eta_seconds(2 * GiB, 0, 8 * GiB, 0, W, 12.0), 36.0, 1e-6));

	/* Mixed, weight ties them together: done_work = 1 GiB + W*1 = 2 GiB,
	 * total_work = 1 GiB + W*5 = 6 GiB, eta = 10*(6-2)/2 = 20 s. */
	mu_check(near(scan_eta_seconds(GiB, 1, GiB, 5, W, 10.0), 20.0, 1e-6));

	/* A larger weight up-weights the remaining files, raising the estimate:
	 * done_work = 1 GiB + 2 GiB*1 = 3 GiB, total = 1 GiB + 2 GiB*5 = 11 GiB,
	 * eta = 10*(11-3)/3. */
	mu_check(near(scan_eta_seconds(GiB, 1, GiB, 5, 2 * GiB, 10.0),
		      10.0 * 8.0 / 3.0, 1e-6));

	/* Done >= total -> 0, never negative or a fallback signal. */
	mu_check(near(scan_eta_seconds(4 * GiB, 4, 4 * GiB, 4, W, 10.0), 0.0, 1e-6));
}

/*
 * #286: a narrow terminal asks for fewer than eight columns, where the tail of a
 * path shorter than eight started before the path; and a cut inside a UTF-8
 * character put half of it on screen.
 */
MU_TEST(test_ellipsize_path_stays_inside_the_path) {
	char out[64];

	ellipsize_path("abc", out, sizeof(out), 2);
	mu_assert_string_eq("abc", out);

	/* Ten two-byte characters in 20 bytes, cut to 12 columns. */
	ellipsize_path("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9"
		       "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9",
		       out, sizeof(out), 12);
	mu_check(g_utf8_validate(out, -1, NULL));
	mu_check(strstr(out, "\xe2\x80\xa6") != NULL);	/* the ellipsis */
}


/*
 * The renderers read the state they are handed (#371), so a fixed state pins
 * what they print, with no terminal and no printer thread. The phase starts
 * now, so no ETA (and no time-dependent field) is drawn.
 */
static void dedupe_state(struct progress_state *ps, struct pscan_thread **slots,
			 struct pscan_thread *slot)
{
	memset(ps, 0, sizeof(*ps));
	memset(slot, 0, sizeof(*slot));
	ps->dd.phase = true;
	ps->dd.start_us = g_get_monotonic_time();
	ps->dd.done = 5;
	ps->dd.queued = 7;
	ps->dd.estimate = 9;		/* groups_total: max(estimate, queued) */
	ps->dd.work_done_bytes = 300;
	ps->dd.work_total_bytes = 200;
	ps->dd.pushed_bytes = 300;	/* clamps the total up to 300 */
	ps->dd.reclaimed = 4096;
	ps->dd.batch = 2;
	ps->dd.batches = 3;
	ps->dd.activity = "deduping";
	ps->stages[STAGE_SCAN] = ST_DONE;
	ps->stages[STAGE_HASH] = ST_DONE;
	ps->stages[STAGE_DEDUPE] = ST_RUNNING;
	ps->term.w_col = ps->term.w_row = UINT_MAX;

	slot->status = thread_deduping;
	slot->file_scanned_bytes = 512;
	slot->file_total_bytes = 1024;
	strcpy(slot->file_path, "/tree/a");
	slots[0] = slot;
	ps->scan.threads = slots;
	ps->scan.thread_count = 1;
}

MU_TEST(test_progress_json_dedupe_record_from_a_fixed_state) {
	struct progress_state ps;
	struct pscan_thread slot, *slots[1];
	struct capture cap;
	char *out, *err;

	dedupe_state(&ps, slots, &slot);
	capture_start(&cap);
	progress_json_emit(&ps, progress_json_phase(&ps));
	capture_stop(&cap, &out, &err);

	mu_assert_string_eq("", out);
	mu_check(g_str_has_prefix(err, "{\"phase\":\"dedupe\",\"elapsed_sec\":"));
	mu_check(g_str_has_suffix(err,
		",\"groups\":5,\"groups_total\":9,\"work_done_bytes\":300,"
		"\"work_total_bytes\":300,\"reclaimed_bytes\":4096,"
		"\"activity\":\"deduping\"}\n"));
	mu_check(strchr(err, '\n') == err + strlen(err) - 1);	/* one record */
	g_free(out);
	g_free(err);
}

MU_TEST(test_progress_tty_dedupe_block_from_a_fixed_state) {
	struct progress_state ps;
	struct pscan_thread slot, *slots[1];
	struct capture cap;
	char *out, *err;

	/*
	 * Not a tty: no escapes, the plain bar. Work done equals the clamped
	 * total, yet the bar reads 99% while the phase runs.
	 */
	dedupe_state(&ps, slots, &slot);
	capture_start(&cap);
	progress_tty_render(&ps);
	capture_stop(&cap, &out, &err);

	mu_assert_string_eq(
		"  1  deduping   /tree/a  512 B/1.0 KiB (50.00%)\n"
		"all  +  1 deduping · 512 B left\n"
		"\n"
		"x scanning   x hashing   * dedupe   - done\n"
		"dedupe    [########################################]  99%\n"
		"          5 / ~9 groups · batch 2/3 · reclaimed 4.0 KiB\n",
		out);
	mu_assert_string_eq("", err);
	mu_check(ps.term.drawn_lines == 6);
	mu_check(ps.dd.shown_pct == 99);
	g_free(out);
	g_free(err);
}

/*
 * #353 on the fixed-state path: a file name is untrusted, so a control byte in
 * a worker's path reaches the block escaped, never raw. An ESC here would let
 * whoever named the file clear the screen or rewrite the summary.
 */
MU_TEST(test_progress_tty_worker_row_escapes_a_crafted_name) {
	struct progress_state ps;
	struct pscan_thread slot, *slots[1];
	struct capture cap;
	char *out, *err;

	dedupe_state(&ps, slots, &slot);
	strcpy(slot.file_path, "/tree/\x1b[2Jx");
	capture_start(&cap);
	progress_tty_render(&ps);
	capture_stop(&cap, &out, &err);

	mu_check(strchr(out, '\x1b') == NULL);
	mu_check(g_str_has_prefix(out,
		"  1  deduping   /tree/\\x1b[2Jx  512 B/1.0 KiB (50.00%)\n"));
	g_free(out);
	g_free(err);
}

/*
 * A scanning record (the listing still running), field names and values. A
 * --progress=json run prints it only when the printer ticks mid-walk, so
 * scripts/ab-compare.py drops it with the other timing-bound records and this
 * test is what pins its shape.
 */
MU_TEST(test_progress_json_scanning_record_from_a_fixed_state) {
	struct progress_state ps;
	struct capture cap;
	char *out, *err;

	memset(&ps, 0, sizeof(ps));
	ps.scan.files_examined = 7;
	ps.scan.total_files_count = 3;
	capture_start(&cap);
	progress_json_emit(&ps, progress_json_phase(&ps));
	capture_stop(&cap, &out, &err);

	mu_assert_string_eq("", out);
	mu_check(g_str_has_prefix(err, "{\"phase\":\"scanning\",\"elapsed_sec\":"));
	mu_check(g_str_has_suffix(err,
		",\"files_examined\":7,\"files_to_hash\":3}\n"));
	g_free(out);
	g_free(err);
}

/*
 * A hashing record before the first byte is hashed: no rate and no ETA, not a
 * rate of 0 B/s. The unit suite never calls start_timer(), so elapsed is the
 * system's uptime here, well past the one-second guard on the rate.
 */
MU_TEST(test_progress_json_hash_record_before_the_first_byte) {
	struct progress_state ps;
	struct capture cap;
	char *out, *err;

	memset(&ps, 0, sizeof(ps));
	ps.scan.listing_completed = true;
	ps.scan.total_files_count = 4;
	ps.scan.total_bytes_count = 4096;
	ps.eta_file_weight = 32 << 10;
	capture_start(&cap);
	progress_json_emit(&ps, progress_json_phase(&ps));
	capture_stop(&cap, &out, &err);

	mu_assert_string_eq("", out);
	mu_check(g_str_has_prefix(err, "{\"phase\":\"hashing\",\"elapsed_sec\":"));
	mu_check(g_str_has_suffix(err,
		",\"files\":0,\"files_total\":4,\"bytes\":0,"
		"\"bytes_total\":4096}\n"));
	g_free(out);
	g_free(err);
}

/*
 * The worker area: at most WORKER_ROWS_MAX rows, most bytes left first, idle
 * last, ties by slot; then one summary line over every slot. A fixed hashing
 * state with the listing done and nothing hashed yet, so no rate and no ETA.
 */
struct slot_spec {
	enum pscan_thread_status	status;
	uint64_t			done, total;	/* KiB */
	bool				stalled;	/* reads idle */
};

#define SPEC(st, d, t) ((struct slot_spec){ .status = (st), .done = (d), .total = (t) })

static void slots_state(struct progress_state *ps, struct pscan_thread **slots,
			struct pscan_thread *store, const struct slot_spec *spec,
			unsigned int n)
{
	memset(ps, 0, sizeof(*ps));
	ps->stages[STAGE_SCAN] = ST_DONE;
	ps->stages[STAGE_HASH] = ST_RUNNING;
	ps->scan.listing_completed = true;
	ps->term.w_col = ps->term.w_row = UINT_MAX;
	for (unsigned int i = 0; i < n; i++) {
		memset(&store[i], 0, sizeof(store[i]));
		store[i].status = spec[i].status;
		store[i].file_scanned_bytes = spec[i].done << 10;
		store[i].file_total_bytes = spec[i].total << 10;
		if (spec[i].stalled)
			store[i].waiting_since =
				g_get_monotonic_time() - IDLE_AFTER_US - 1;
		snprintf(store[i].file_path, sizeof(store[i].file_path),
			 "/tree/f%u", i + 1);
		slots[i] = &store[i];
	}
	ps->scan.threads = slots;
	ps->scan.thread_count = n;
}

/*
 * 32 slots: 24 hashing, one each mapping, wait lock and commit, four idle
 * slots with stale sizes (which count for nothing) and a stalled commit that
 * reads idle. The 24 hashing files are the same size, so the rows go to the
 * lowest 8 of them by slot (1, 2, 4..8, 10), in slot order. Slot 31's commit
 * has nothing left yet is busy, so it sorts before every idle slot in the
 * strip.
 */
static void thirty_two(struct slot_spec *spec)
{
	for (unsigned int s = 1; s <= 32; s++)
		spec[s - 1] = SPEC(thread_scanning, (s * 29 % 32) * 32, 1024);
	spec[2 - 1].done = spec[5 - 1].done = 320;
	spec[3 - 1] = spec[9 - 1] = spec[17 - 1] = spec[26 - 1] =
		SPEC(thread_idle, 100, 900);
	spec[30 - 1] = SPEC(thread_committing, 64, 64);
	spec[30 - 1].stalled = true;
	spec[31 - 1] = SPEC(thread_committing, 64, 64);
	spec[12 - 1] = SPEC(thread_mapping, 0, 300);
	spec[20 - 1] = SPEC(thread_waiting_lock, 50, 200);
}

/* `s` without its CSI escape sequences; g_free() it. */
static char *visible(const char *s)
{
	GString *v = g_string_new(NULL);

	while (*s) {
		if (s[0] == '\33' && s[1] == '[') {
			s += 2;
			while (*s && !(*s >= 0x40 && *s <= 0x7e))
				s++;
			if (*s)
				s++;
			continue;
		}
		g_string_append_c(v, *s++);
	}
	return g_string_free(v, FALSE);
}

/* Render `ps`; return the visible lines (g_strfreev()) and the raw bytes. */
static char **render_lines(struct progress_state *ps, char **raw)
{
	struct capture cap;
	char *out, *err, *vis, **lines;

	capture_start(&cap);
	progress_tty_render(ps);
	capture_stop(&cap, &out, &err);
	g_free(err);
	vis = visible(out);
	lines = g_strsplit(vis, "\n", -1);
	g_free(vis);
	if (raw)
		*raw = out;
	else
		g_free(out);
	return lines;
}

/* The slot number a worker row starts with, 0 for any other line. */
static unsigned int row_slot(const char *line)
{
	unsigned int slot = 0;

	return sscanf(line, "%3u  ", &slot) == 1 ? slot : 0;
}

/* Glyphs (UTF-8 characters) in `s`. */
static unsigned int glyphs(const char *s)
{
	return (unsigned int)g_utf8_strlen(s, -1);
}

MU_TEST(test_progress_tty_32_slots_draw_8_rows_and_a_summary) {
	static const unsigned int busiest[] = { 1, 2, 4, 5, 6, 7, 8, 10 };
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	char **l;

	thirty_two(spec);
	slots_state(&ps, slots, store, spec, 32);
	l = render_lines(&ps, NULL);

	for (unsigned int i = 0; i < ARRAY_SIZE(busiest); i++)
		mu_check(row_slot(l[i]) == busiest[i]);
	mu_check(strstr(l[0], "hashing    /tree/f1  928.0 KiB/1.0 MiB ("));
	/*
	 * Off a tty the strip is ASCII: the ramp by share done, '-' for idle.
	 * By size, as the rows: the 24 hashing files by slot, slot 12 (mapping
	 * 300 KiB, nothing read) '.', slot 20 (wait lock 200 KiB) ';', slot 31
	 * (commit 64 KiB, done) '#', then the five idle slots; 13,090 KiB left
	 * over the busy ones.
	 */
	mu_assert_string_eq("all  %;+;=;;.#**++;;.#%**==;..;#-----  "
			    "24 hashing · 1 mapping · 1 wait lock · 1 commit · "
			    "5 idle · 12.8 MiB left", l[8]);
	mu_assert_string_eq("", l[9]);	/* the spacer */
	mu_check(ps.term.drawn_lines == 8 + 1 + 1 + 3);
	g_strfreev(l);
}

/*
 * The rows are the 8 biggest files in progress, biggest first. Slot 1's
 * 100 MiB file is nearly read (1 MiB left) and keeps the top row; slot 9's
 * 20 MiB file has more left than that but is only the ninth biggest, so it is
 * in the strip only, as is slot 10, idle with a stale 500 MiB. Ranking by
 * bytes left would put slot 9 in and slot 1 at the bottom or out.
 */
MU_TEST(test_progress_tty_rows_are_the_biggest_files) {
	static const unsigned int rows[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	struct slot_spec spec[10];
	struct pscan_thread store[10], *slots[10];
	struct progress_state ps;
	char **l;

	spec[0] = SPEC(thread_scanning, 99 * 1024, 100 * 1024);
	for (unsigned int s = 2; s <= 8; s++)	/* 90, 80, ... 30 MiB, unread */
		spec[s - 1] = SPEC(thread_scanning, 0, (100 - 10 * (s - 1)) * 1024);
	spec[8] = SPEC(thread_scanning, 0, 20 * 1024);
	spec[9] = SPEC(thread_idle, 0, 500 * 1024);
	slots_state(&ps, slots, store, spec, 10);
	l = render_lines(&ps, NULL);

	for (unsigned int i = 0; i < ARRAY_SIZE(rows); i++)
		mu_check(row_slot(l[i]) == rows[i]);
	mu_assert_string_eq("  1  hashing    /tree/f1  "
			    "99.0 MiB/100.0 MiB (99.00%)", l[0]);
	/* The strip: the rows' order, then slot 9, then idle slot 10. */
	mu_assert_string_eq("all  #........-  9 hashing · 1 idle · "
			    "441.0 MiB left", l[8]);
	g_strfreev(l);
}

/*
 * Eight or fewer slots (a spinning disk, the dedupe phase): every slot gets a
 * row, sorted, and the summary is there all the same.
 */
MU_TEST(test_progress_tty_few_slots_all_rows_sorted_and_a_summary) {
	static const struct slot_spec spec[] = {
		SPEC(thread_idle, 0, 0),
		SPEC(thread_scanning, 100, 400),	/* 300 KiB left */
		SPEC(thread_committing, 64, 64),	/* busy, 0 left */
		SPEC(thread_mapping, 0, 512),		/* 512 KiB left */
	};
	struct pscan_thread store[4], *slots[4];
	struct progress_state ps;
	char **l;

	slots_state(&ps, slots, store, spec, 4);
	l = render_lines(&ps, NULL);

	mu_assert_string_eq("  4  mapping    /tree/f4  (size: 512.0 KiB)", l[0]);
	mu_assert_string_eq("  2  hashing    /tree/f2  "
			    "100.0 KiB/400.0 KiB (25.00%)", l[1]);
	mu_assert_string_eq("  3  commit     /tree/f3  (size: 64.0 KiB)", l[2]);
	mu_assert_string_eq("  1  idle", l[3]);
	mu_assert_string_eq("all  .;#-  1 hashing · 1 mapping · 1 commit · "
			    "1 idle · 812.0 KiB left", l[4]);
	mu_assert_string_eq("", l[5]);
	mu_check(ps.term.drawn_lines == 4 + 1 + 1 + 3);
	g_strfreev(l);
}

/*
 * #286 on a short terminal: the summary always takes a row and the worker rows
 * get the rest. It still counts every slot, so a row that does not fit is not
 * lost; nothing says "N more". The block is never taller than the terminal.
 */
MU_TEST(test_progress_tty_short_terminal_keeps_the_summary_over_all) {
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	char **l;

	thirty_two(spec);
	for (unsigned int rows = 4; rows <= 16; rows++) {
		unsigned int want = rows > 6 ? rows - 6 : 0, i;

		if (want > 8)
			want = 8;
		slots_state(&ps, slots, store, spec, 32);
		ps.term.tty = true;
		ps.term.w_row = rows;
		l = render_lines(&ps, NULL);

		for (i = 0; row_slot(l[i]); i++)
			;
		mu_check(i == want);
		mu_check(g_str_has_prefix(l[i], "all  "));
		mu_check(strstr(l[i], "24 hashing · 1 mapping") != NULL);
		mu_check(strstr(l[i], "more") == NULL);
		mu_check(ps.term.drawn_lines == want + 5);
		if (rows > 6)
			mu_check(ps.term.drawn_lines < rows);
		g_strfreev(l);
	}
}

/*
 * On a tty the strip is braille, one glyph per slot in the rows' order, each
 * in its state's color; with colors off (NO_COLOR) the same glyphs and no
 * color at all, so the levels and the counts still read.
 */
#define R "\33[0m"
#define D "\33[2m"
#define B "\33[34m"
#define C "\33[36m"
#define Y "\33[33m"
#define M "\33[35m"

MU_TEST(test_progress_tty_summary_strip_colors_on_and_off) {
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	const char *saved[] = { col_reset, col_bold, col_dim, col_blue, col_cyan,
				col_yellow, col_magenta };
	char *raw, **l, *strip;

	thirty_two(spec);
	slots_state(&ps, slots, store, spec, 32);
	ps.term.tty = true;
	l = render_lines(&ps, &raw);
	strip = l[8] + strlen("all  ");
	mu_check(g_str_has_prefix(strip,
		"⣷⡆⣇⡆⡇⡆⡆⡀⣿⣧⣧⣇⣇⡆⡆⡀⣿⣷⣧⣧⡇⡇⡆⡀⡀⡆⣿·····  24 hashing"));
	/* A tty that reports no width gets the worker rows' 80. */
	mu_assert_string_eq("1 mapping · 1 wait lock", strstr(l[8], "1 mapping"));
	mu_check(strstr(raw, "\33[3") == NULL && strstr(raw, "\33[1m") == NULL &&
		 strstr(raw, "\33[2m") == NULL);	/* no SGR */
	g_strfreev(l);
	g_free(raw);

	col_reset = R; col_bold = "\33[1m"; col_dim = D; col_blue = B;
	col_cyan = C; col_yellow = Y; col_magenta = M;
	slots_state(&ps, slots, store, spec, 32);
	ps.term.tty = true;
	ps.term.w_col = 120;
	l = render_lines(&ps, &raw);
	col_reset = saved[0]; col_bold = saved[1]; col_dim = saved[2];
	col_blue = saved[3]; col_cyan = saved[4]; col_yellow = saved[5];
	col_magenta = saved[6];
	g_strfreev(l);
	l = g_strsplit(raw, "\n", -1);

	/* Mapping in blue, wait lock yellow, commit magenta, idle dots dim. */
	mu_check(g_str_has_prefix(l[8], "\33[K" D "all" R "  "
				  C "⣷" R C "⡆" R C "⣇" R));
	mu_check(strstr(l[8], C "⡀" R B "⡀" R Y "⡆" R M "⣿" R
			      D "·" R D "·" R D "·" R D "·" R D "·" R "  ")
		 != NULL);
	mu_check(g_str_has_suffix(l[8], C "24 hashing" R " " D "·" R " "
			      B "1 mapping" R " " D "·" R " " Y "1 wait lock" R
			      " " D "·" R " " M "1 commit" R " " D "·" R " "
			      D "5 idle" R " " D "·" R " "
			      "\33[1m12.8" R " " D "MiB left" R));
	g_strfreev(l);
	g_free(raw);
}

#undef R
#undef D
#undef B
#undef C
#undef Y
#undef M

/*
 * #286 on a narrow terminal: every line fits the width. The summary drops whole
 * fields from its end (bytes left first, the strip last), so no count is cut
 * in half; only a strip wider than the terminal is cut mid-way.
 */
MU_TEST(test_progress_tty_narrow_terminal_drops_summary_fields_from_the_end) {
	static const unsigned int widths[] = { 20, 36, 37, 38, 48, 49, 80, 86,
					       110, 111, 140 };
	/* The summary at 140 columns, cut after each field. */
	static const char *const fields[] = {
		"  24 hashing", " · 1 mapping", " · 1 wait lock", " · 1 commit",
		" · 5 idle", " · 12.8 MiB left",
	};
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	char **l;

	thirty_two(spec);
	for (unsigned int c = 0; c < ARRAY_SIZE(widths); c++) {
		unsigned int cols = widths[c];
		GString *want = g_string_new("all  ");

		slots_state(&ps, slots, store, spec, 32);
		ps.term.tty = true;
		ps.term.w_col = cols;
		l = render_lines(&ps, NULL);
		for (char **p = l; *p; p++)
			mu_check(glyphs(*p) <= cols);

		/* 37 columns of "all" and the strip, then whatever fits whole. */
		g_string_append(want, "⣷⡆⣇⡆⡇⡆⡆⡀⣿⣧⣧⣇⣇⡆⡆⡀⣿⣷⣧⣧⡇⡇⡆⡀⡀⡆⣿·····");
		for (unsigned int f = 0; f < ARRAY_SIZE(fields) &&
		     glyphs(want->str) + glyphs(fields[f]) <= cols; f++)
			g_string_append(want, fields[f]);
		if (cols < 37)
			mu_check(g_str_has_prefix(want->str, l[8]) &&
				 glyphs(l[8]) == cols);
		else
			mu_assert_string_eq(want->str, l[8]);
		g_string_free(want, TRUE);
		g_strfreev(l);
	}
}

/*
 * A file that grew while it was hashed has read more than its listed size: it
 * has nothing left, not 2^64 bytes less a few, which would have won it the
 * top row and printed an exabyte figure.
 */
MU_TEST(test_progress_tty_a_grown_file_has_nothing_left) {
	static const struct slot_spec spec[] = {
		SPEC(thread_scanning, 2048, 1024),
		SPEC(thread_scanning, 0, 512),
	};
	struct pscan_thread store[2], *slots[2];
	struct progress_state ps;
	char **l;

	slots_state(&ps, slots, store, spec, 2);
	l = render_lines(&ps, NULL);
	mu_assert_string_eq("all  #.  2 hashing · 512.0 KiB left", l[2]);
	g_strfreev(l);
}

/*
 * The strip's cap counts in the width: 64 glyphs and the "…" are 65 columns,
 * so after "all  " and "  70 hashing" the counts need exactly 82. At 81 they
 * are left out whole, not cut to "70 hashin".
 */
MU_TEST(test_progress_tty_capped_strip_counts_in_the_width) {
	enum { N = STRIP_MAX + 6 };
	struct pscan_thread *store = g_new0(struct pscan_thread, N), *slots[N];
	struct slot_spec spec[N];
	struct progress_state ps;
	char **l;

	for (unsigned int i = 0; i < N; i++)
		spec[i] = SPEC(thread_scanning, 0, 1024);
	for (unsigned int cols = 81; cols <= 82; cols++) {
		slots_state(&ps, slots, store, spec, N);
		ps.term.tty = true;
		ps.term.w_col = cols;
		l = render_lines(&ps, NULL);
		if (cols == 81)
			mu_check(g_str_has_suffix(l[8], "…"));
		else
			mu_check(g_str_has_suffix(l[8], "…  70 hashing"));
		mu_check(glyphs(l[8]) <= cols);
		g_strfreev(l);
	}
	g_free(store);
}

/* More slots than the strip holds: the first STRIP_MAX glyphs, then "…". */
MU_TEST(test_progress_tty_strip_beyond_its_cap_says_so) {
	enum { N = STRIP_MAX + 6 };
	struct pscan_thread *store = g_new0(struct pscan_thread, N), *slots[N];
	struct slot_spec spec[N];
	struct progress_state ps;
	char **l, *strip, *end;

	for (unsigned int i = 0; i < N; i++)
		spec[i] = SPEC(thread_scanning, 0, 1024);
	slots_state(&ps, slots, store, spec, N);
	l = render_lines(&ps, NULL);

	strip = l[8] + strlen("all  ");
	end = strstr(strip, "…  ");
	mu_check(end != NULL);
	mu_check(end - strip == STRIP_MAX);
	mu_check(strstr(end, "70 hashing · 70.0 MiB left") != NULL);
	g_strfreev(l);
	g_free(store);
}
