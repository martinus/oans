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

/*
 * A dedupe worker's claim points its row at the group in the same step that
 * marks it deduping, on a reused slot and on a new one: claimed first and
 * pointed after, a frame in between drew "dedupe" with no path and the last
 * group's bytes.
 */
MU_TEST(test_claim_for_points_the_slot_at_its_work) {
	struct pscan_thread *old = pscan_claim_slot(4242, thread_deduping);
	struct pscan_thread *reused, *fresh;

	/*
	 * Never NULL (a claim aborts rather), but gcc 13 with -flto reads
	 * pscan_set_file()'s NULL test as "old may be NULL" and warns about
	 * the store below (-Wstringop-overflow, #445). The check tells it.
	 */
	mu_check(old != NULL);
	pscan_set_file(old, "/tree/last", 4096);
	old->file_scanned_bytes = 4096;
	pscan_slot_idle(old);			/* parked, its bytes left over */

	reused = pscan_claim_slot_for(4243, thread_deduping, "/tree/next", 512);
	mu_check(reused == old);
	mu_check(strcmp(reused->file_path, "/tree/next") == 0);
	mu_check(reused->file_total_bytes == 512);
	mu_check(reused->file_scanned_bytes == 0);
	mu_check(reused->status == thread_deduping);

	fresh = pscan_claim_slot_for(4244, thread_deduping, "/tree/new", 64);
	mu_check(fresh != reused);
	mu_check(strcmp(fresh->file_path, "/tree/new") == 0);
	mu_check(fresh->file_total_bytes == 64);
	pscan_free_threads(&pstate);
}

/* How many frames a capture holds: each ends with the stage line's last stage. */
static unsigned int frames_in(const char *out)
{
	unsigned int n = 0;

	for (const char *p = out; (p = strstr(p, "done\n")); p++)
		n++;
	return n;
}

/*
 * Stopping the printer ends its pause between frames: into a file it draws
 * once per REDRAW_LOG_MS, and a stop that waited out the pause kept a piped
 * run's main thread in the join for most of a second (591 ms measured). The
 * pause itself keeps its length: the thread draws its first frame before it
 * pauses (and before it looks at the flag), so 50 ms in there is exactly one.
 */
MU_TEST(test_printer_stop_ends_the_pause) {
	struct capture c;
	char *out, *err;
	gint64 t0, waited_ms;

	capture_start(&c);	/* stdout is a file: one frame per REDRAW_LOG_MS */
	pscan_run();
	g_usleep(50 * 1000);	/* the first frame is drawn, the pause begun */
	t0 = g_get_monotonic_time();
	pscan_join(false);
	waited_ms = (g_get_monotonic_time() - t0) / 1000;
	capture_stop(&c, &out, &err);

	mu_check(pstate.printer.thread == NULL);
	mu_assert(waited_ms < REDRAW_LOG_MS / 2, "the stop waited out the pause");
	mu_assert_int_eq(1, (int)frames_in(out));
	g_free(out);
	g_free(err);
}

static gint drawer_stop;

/*
 * Draws a frame every 20 ms until told to stop, like the printer: one frame
 * after a fixed sleep raced the waiter, which missed it if it read the count
 * after the frame (a descheduled runner) and then waited out its timeout.
 */
static gpointer draw_frames(gpointer p)
{
	struct progress_state *ps = p;

	while (!g_atomic_int_get(&drawer_stop)) {
		g_usleep(20 * 1000);
		g_mutex_lock(&ps->scan.mutex);
		frame_drawn(ps);
		g_mutex_unlock(&ps->scan.mutex);
	}
	return NULL;
}

/*
 * The DUPEREMOVE_HASH_AWAIT_FRAME hook's wait (pscan_await_frame()) ends at
 * the next frame, not at its timeout, and only once a frame is drawn; with no
 * printer drawing frames it does not wait at all. A hand-built state with a
 * thread in the printer's place: the real one draws once per REDRAW_LOG_MS
 * into a file, a second per run of the suite.
 */
MU_TEST(test_a_frame_wait_ends_at_the_next_frame) {
	static struct progress_state ps;	/* static: GMutex/GCond zeroed */
	const unsigned int timeout_ms = 1000;
	GThread *drawer;
	gint64 t0, waited_ms;
	bool drawn;

	/* No printer (-q), then a printer that draws no frames (JSON). */
	for (int json = 0; json <= 1; json++) {
		ps.printer.running = json;
		ps.json = json;
		t0 = g_get_monotonic_time();
		drawn = frame_wait(&ps, timeout_ms);
		waited_ms = (g_get_monotonic_time() - t0) / 1000;
		mu_check(!drawn);
		mu_assert(waited_ms < timeout_ms / 2, "waited for no printer");
	}

	ps.printer.running = true;
	ps.json = false;
	g_atomic_int_set(&drawer_stop, 0);
	drawer = g_thread_new("drawer", draw_frames, &ps);
	t0 = g_get_monotonic_time();
	drawn = frame_wait(&ps, timeout_ms);
	waited_ms = (g_get_monotonic_time() - t0) / 1000;
	g_atomic_int_set(&drawer_stop, 1);
	g_thread_join(drawer);

	mu_check(drawn);
	mu_check(ps.term.frames >= 1);
	mu_assert(waited_ms < timeout_ms / 2, "the wait ran to its timeout");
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

	/* Where the run is, then what the threads do; one slot, so "thread". */
	mu_assert_string_eq(
		"\n"
		"x scanning -> x hashing -> * dedupe -> - done\n"
		"[########################################]  99% · "
		"5 / ~9 groups · batch 2/3 · reclaimed 4.0 KiB\n"
		"\n"
		"1 thread: 1 dedupe -> 0 lock -> 0 commit · 0 idle\n"
		"  dedupe   50.00%     1.0 KiB  /tree/a\n",
		out);
	mu_assert_string_eq("", err);
	mu_check(ps.term.drawn_lines == 6);
	mu_check(ps.dd.shown_pct == 99);
	g_free(out);
	g_free(err);

	/* The whole-file pass has no window, and one alone is no count. */
	for (int i = 0; i < 3; i++) {
		static const struct { unsigned int batch, of; } b[] = {
			{ 0, 3 }, { 1, 1 }, { 1, 2 },
		};

		dedupe_state(&ps, slots, &slot);
		ps.dd.batch = b[i].batch;
		ps.dd.batches = b[i].of;
		capture_start(&cap);
		progress_tty_render(&ps);
		capture_stop(&cap, &out, &err);
		mu_check(strstr(out, i < 2 ?
				"5 / ~9 groups · reclaimed 4.0 KiB\n" :
				"5 / ~9 groups · batch 1/2 · reclaimed"));
		g_free(out);
		g_free(err);
	}
}

/*
 * #353 on the fixed-state path: a file name is untrusted, so a control byte in
 * a worker's path reaches the block escaped, never raw. An ESC here would let
 * whoever named the file clear the screen or rewrite the thread header.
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
	mu_check(strstr(out,
		"\n  dedupe   50.00%     1.0 KiB  /tree/\\x1b[2Jx\n") != NULL);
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
 * The threads' section: one thread header over every slot, then at most
 * WORKER_ROWS_MAX rows, biggest file first, idle last, ties by slot. A fixed hashing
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
 * lowest 8 of them by slot (1, 2, 4..8, 10), in slot order.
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

/*
 * The slot a worker row draws, from its file's name (slots_state() names
 * slot N's file /tree/fN); 0 for any other line.
 */
static unsigned int row_slot(const char *line)
{
	const char *f = strstr(line, "  /tree/f");
	unsigned int slot = 0;

	return g_str_has_prefix(line, "  ") && f &&
	       sscanf(f, "  /tree/f%u", &slot) == 1 ? slot : 0;
}

/*
 * Lines of a rendered block: the spacer, the stage line and the stage's bar
 * line (BAR), a blank line, the thread header (HEADER) and the rows from
 * ROW0.
 */
enum { BAR = 2, HEADER = 4, ROW0 = 5 };

/* Glyphs (UTF-8 characters) in `s`. */
static unsigned int glyphs(const char *s)
{
	return (unsigned int)g_utf8_strlen(s, -1);
}

MU_TEST(test_progress_tty_32_slots_draw_a_header_and_8_rows) {
	static const unsigned int busiest[] = { 1, 2, 4, 5, 6, 7, 8, 10 };
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	char **l;

	thirty_two(spec);
	slots_state(&ps, slots, store, spec, 32);
	l = render_lines(&ps, NULL);

	mu_assert_string_eq("", l[0]);	/* the spacer, above the stage line */
	mu_check(g_str_has_prefix(l[1], "x scanning -> * hashing"));
	mu_check(g_str_has_prefix(l[BAR], "[#"));
	mu_assert_string_eq("", l[BAR + 1]);	/* the sections apart */
	/* Every slot by state: the stalled commit reads idle with the four. */
	mu_assert_string_eq("32 threads:  1 map -> 24 hash ->  1 lock -> "
			    " 1 commit ·  5 idle", l[HEADER]);
	for (unsigned int i = 0; i < ARRAY_SIZE(busiest); i++)
		mu_check(row_slot(l[ROW0 + i]) == busiest[i]);
	mu_check(g_str_has_prefix(l[ROW0], "  hash     90.6"));
	mu_check(g_str_has_suffix(l[ROW0], "%     1.0 MiB  /tree/f1"));
	mu_check(l[ROW0 + 8] && !*l[ROW0 + 8] && !l[ROW0 + 9]);	/* the end */
	mu_check(ps.term.drawn_lines == 1 + 1 + 1 + 1 + 1 + 8);
	g_strfreev(l);
}

/*
 * The rows are the 8 biggest files in progress, biggest first. Slot 1's
 * 100 MiB file is nearly read (1 MiB left) and keeps the top row; slot 9's
 * 20 MiB file has more left than that but is only the ninth biggest, so it
 * has no row, nor has slot 10, idle with a stale 500 MiB. Ranking by bytes
 * left would put slot 9 in and slot 1 at the bottom or out.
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
		mu_check(row_slot(l[ROW0 + i]) == rows[i]);
	mu_assert_string_eq("  hash     99.00%   100.0 MiB  /tree/f1", l[ROW0]);
	/* Nothing read yet: "0.00%", not "00.00%". */
	mu_assert_string_eq("  hash      0.00%    90.0 MiB  /tree/f2",
			    l[ROW0 + 1]);
	mu_assert_string_eq("10 threads:  0 map ->  9 hash ->  0 lock -> "
			    " 0 commit ·  1 idle", l[HEADER]);
	g_strfreev(l);
}

/*
 * Eight or fewer slots (a spinning disk, the dedupe phase): every slot gets a
 * row, sorted, and the thread header is there all the same.
 */
MU_TEST(test_progress_tty_few_slots_all_rows_sorted_under_the_header) {
	static const struct slot_spec spec[] = {
		SPEC(thread_idle, 0, 0),
		SPEC(thread_scanning, 100, 400),
		SPEC(thread_committing, 64, 64),
		SPEC(thread_mapping, 0, 512),
	};
	struct pscan_thread store[4], *slots[4];
	struct progress_state ps;
	char **l;

	slots_state(&ps, slots, store, spec, 4);
	l = render_lines(&ps, NULL);

	/* The rows' words are the header's, indented under it, in a column as
	 * wide as the widest; no slot number. The percent and the size come
	 * before the path, right-aligned, so their digits line up; the states
	 * that read nothing leave the percent blank. */
	mu_assert_string_eq("4 threads: 1 map -> 1 hash -> 0 lock -> 1 commit · "
			    "1 idle", l[HEADER]);
	mu_assert_string_eq("  map               512.0 KiB  /tree/f4", l[ROW0]);
	mu_assert_string_eq("  hash     25.00%   400.0 KiB  /tree/f2",
			    l[ROW0 + 1]);
	mu_assert_string_eq("  commit             64.0 KiB  /tree/f3",
			    l[ROW0 + 2]);
	mu_assert_string_eq("  idle", l[ROW0 + 3]);
	mu_check(g_str_has_prefix(l[BAR], "[#"));
	mu_check(ps.term.drawn_lines == 1 + 1 + 1 + 1 + 1 + 4);
	g_strfreev(l);
}

/*
 * #286 on a short terminal: the progress lines and the thread header always
 * take their rows, the blank lines too, and the worker rows get the rest. The
 * header still counts every slot, so a row that does not fit is not lost;
 * nothing says "N more". The block is never taller than the terminal: at 6
 * rows or fewer, where no row fits beside the blank lines, they go first.
 */
MU_TEST(test_progress_tty_short_terminal_shrinks_the_rows_only) {
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	char **l;

	thirty_two(spec);
	for (unsigned int rows = 4; rows <= 16; rows++) {
		bool tight = rows <= 6;		/* no blank lines */
		unsigned int want = tight ? rows - 4 : rows - 6, i;
		unsigned int skip = tight ? 2 : 0;	/* lines moved up */

		if (want > 8)
			want = 8;
		slots_state(&ps, slots, store, spec, 32);
		ps.term.tty = true;
		ps.term.w_row = rows;
		l = render_lines(&ps, NULL);

		mu_check(g_str_has_prefix(l[1 - tight], "✔ scanning"));
		mu_check(g_str_has_prefix(l[BAR - tight], "["));
		mu_check(g_str_has_prefix(l[HEADER - skip],
					  "32 threads:  1 map → 24 hash"));
		mu_check(strstr(l[HEADER - skip], "more") == NULL);
		for (i = ROW0 - skip; row_slot(l[i]); i++)
			;
		mu_check(i == ROW0 - skip + want);
		mu_check(ps.term.drawn_lines == want + 5 - skip);
		mu_check(ps.term.drawn_lines < rows);
		g_strfreev(l);
	}
}

/*
 * On a tty every line of the block starts by erasing to the end of the
 * line: a redraw writes over the last frame, and a line shorter than the
 * one under it left that one's tail on screen ("analyzing
 * duplicatesxesles/ 5,267,164 files", seen when the bar line lost its stage
 * name and with it the erase that came first).
 */
MU_TEST(test_progress_tty_every_line_erases_its_tail) {
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	char *raw, **l, **lines;
	unsigned int n = 0;

	thirty_two(spec);
	slots_state(&ps, slots, store, spec, 32);
	ps.term.tty = true;
	l = render_lines(&ps, &raw);
	lines = g_strsplit(raw, "\n", -1);
	for (char **p = lines; p[0] && p[1]; p++, n++)	/* not past the last \n */
		mu_check(g_str_has_prefix(*p, "\33[K"));
	mu_check(n == ps.term.drawn_lines);
	g_strfreev(lines);
	g_strfreev(l);
	g_free(raw);
}

/*
 * Before the first worker claims a slot the scan has no threads to show:
 * the block is the spacer, the stage line and the bar line, with no
 * "0 threads:" header over nothing.
 */
MU_TEST(test_progress_tty_no_slots_draw_no_thread_section) {
	struct pscan_thread *slots[1];
	struct progress_state ps;
	char **l;

	slots_state(&ps, slots, NULL, NULL, 0);
	l = render_lines(&ps, NULL);
	mu_assert_string_eq("", l[0]);
	mu_check(g_str_has_prefix(l[1], "x scanning"));	/* off a tty */
	mu_check(g_str_has_prefix(l[BAR], "["));
	mu_assert_string_eq("", l[BAR + 1]);	/* the final newline */
	mu_check(l[BAR + 2] == NULL);
	mu_check(ps.term.drawn_lines == 3);
	g_strfreev(l);
}

/*
 * The thread header names each state by its word, colors on or off; with
 * colors (not NO_COLOR) each count also takes its state's color, the
 * separators dim. At 80 columns all five counts of 32 slots fit.
 */
#define R "\33[0m"
#define D "\33[2m"
#define B "\33[34m"
#define C "\33[36m"
#define Y "\33[33m"
#define M "\33[35m"

#define HEADER32 "32 threads:  1 map → 24 hash →  1 lock →  1 commit ·  5 idle"

MU_TEST(test_progress_tty_header_colors_on_and_off) {
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	const char *saved[] = { col_reset, col_bold, col_dim, col_blue, col_cyan,
				col_yellow, col_magenta };
	char *raw, **l;

	thirty_two(spec);
	slots_state(&ps, slots, store, spec, 32);
	ps.term.tty = true;
	/* A tty that reports no width gets the worker rows' 80. */
	l = render_lines(&ps, &raw);
	mu_assert_string_eq(HEADER32, l[HEADER]);
	mu_check(strstr(raw, "\33[3") == NULL && strstr(raw, "\33[1m") == NULL &&
		 strstr(raw, "\33[2m") == NULL);	/* no SGR */
	g_strfreev(l);
	g_free(raw);

	col_reset = R; col_bold = "\33[1m"; col_dim = D; col_blue = B;
	col_cyan = C; col_yellow = Y; col_magenta = M;
	slots_state(&ps, slots, store, spec, 32);
	ps.term.tty = true;
	l = render_lines(&ps, &raw);
	col_reset = saved[0]; col_bold = saved[1]; col_dim = saved[2];
	col_blue = saved[3]; col_cyan = saved[4]; col_yellow = saved[5];
	col_magenta = saved[6];
	mu_assert_string_eq(HEADER32, l[HEADER]);	/* the escapes fit too */
	g_strfreev(l);
	l = g_strsplit(raw, "\n", -1);

	mu_assert_string_eq("\33[K32 threads: " B " 1 map" R " " D "→" R " "
			    C "24 hash" R " " D "→" R " " Y " 1 lock" R " "
			    D "→" R " " M " 1 commit" R " " D "·" R " "
			    D " 5 idle" R, l[HEADER]);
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
 * #286 on a narrow terminal: every line fits the width. The thread header
 * drops whole fields from its end (the last count first), so no count is cut
 * in half; only a terminal narrower than "32 threads:" cuts that. The same
 * with colors on: the escapes take no columns, and a width counted in bytes
 * dropped fields a real terminal had room for.
 */
MU_TEST(test_progress_tty_narrow_terminal_drops_header_fields_from_the_end) {
	static const unsigned int widths[] = { 8, 10, 11, 18, 19, 27, 28, 37,
					       38, 49, 50, 59, 60, 140 };
	/* The header at 140 columns, cut after each field. */
	static const char *const fields[] = {
		"  1 map", " → 24 hash", " →  1 lock", " →  1 commit",
		" ·  5 idle",
	};
	const char *saved[] = { col_reset, col_bold, col_dim, col_blue, col_cyan,
				col_yellow, col_magenta };
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	char **l;

	thirty_two(spec);
	for (unsigned int c = 0; c < 2 * ARRAY_SIZE(widths); c++) {
		unsigned int cols = widths[c % ARRAY_SIZE(widths)];
		GString *want = g_string_new("32 threads:");

		slots_state(&ps, slots, store, spec, 32);
		ps.term.tty = true;
		ps.term.w_col = cols;
		if (c >= ARRAY_SIZE(widths)) {	/* the second round in color */
			col_reset = "\33[0m"; col_bold = "\33[1m";
			col_dim = "\33[2m"; col_blue = "\33[34m";
			col_cyan = "\33[36m"; col_yellow = "\33[33m";
			col_magenta = "\33[35m";
		}
		l = render_lines(&ps, NULL);
		col_reset = saved[0]; col_bold = saved[1]; col_dim = saved[2];
		col_blue = saved[3]; col_cyan = saved[4]; col_yellow = saved[5];
		col_magenta = saved[6];
		for (char **p = l; *p; p++)
			mu_check(glyphs(*p) <= cols);

		/* "32 threads:", then whatever fits whole. */
		for (unsigned int f = 0; f < ARRAY_SIZE(fields) &&
		     glyphs(want->str) + glyphs(fields[f]) <= cols; f++)
			g_string_append(want, fields[f]);
		if (cols < 11)
			mu_check(g_str_has_prefix(want->str, l[HEADER]) &&
				 glyphs(l[HEADER]) == cols);
		else
			mu_assert_string_eq(want->str, l[HEADER]);
		g_string_free(want, TRUE);
		g_strfreev(l);
	}
}

/*
 * A row is indented under the header, and its path is shortened by the
 * indent and the number columns before it: the row ends at the terminal's
 * last column with the file's own name, which a row cut to the width by
 * put_fitted() would lose.
 */
MU_TEST(test_progress_tty_a_long_path_row_fits_with_its_indent) {
	struct pscan_thread slot, *slots[1];
	struct progress_state ps;
	char **l;

	dedupe_state(&ps, slots, &slot);
	ps.term.tty = true;
	ps.term.w_col = 80;
	memset(slot.file_path, 'x', 200);
	slot.file_path[0] = '/';
	strcpy(slot.file_path + 200, "/name.bin");
	l = render_lines(&ps, NULL);
	mu_check(g_str_has_prefix(l[ROW0], "  dedupe   50.00%     1.0 KiB  /xxx"));
	mu_check(g_str_has_suffix(l[ROW0], "x/name.bin"));
	mu_check(glyphs(l[ROW0]) == 80);
	g_strfreev(l);
}

/*
 * The stage's numbers sit on its bar line, after the percent and the ETA,
 * and a narrow terminal drops them whole from the end, as the thread header
 * does:
 * put_fitted() alone cut "· reclaimed 4.0 KiB" to "· recl".
 */
MU_TEST(test_progress_tty_bar_line_drops_whole_fields_from_the_end) {
	/* The widest first: it gives the bar. */
	static const unsigned int widths[] = { 140, 30, 42, 46, 47, 62, 63, 74,
					       75, 94, 95 };
	static const char *const fields[] = {
		"  99%", " · 5 / ~9 groups", " · batch 2/3",
		" · reclaimed 4.0 KiB",
	};
	struct progress_state ps;
	struct pscan_thread slot, *slots[1];
	char **l, *head = NULL;

	for (unsigned int c = 0; c < ARRAY_SIZE(widths); c++) {
		unsigned int cols = widths[c];
		GString *want;
		char *bar;

		dedupe_state(&ps, slots, &slot);
		ps.term.tty = true;
		ps.term.w_col = cols;
		l = render_lines(&ps, NULL);
		bar = l[BAR];
		for (char **p = l; *p; p++)
			mu_check(glyphs(*p) <= cols);
		if (!head)	/* the bar, 42 columns, from the line's start */
			head = g_strndup(bar, strstr(bar, "]") + 1 - bar);
		mu_check(glyphs(head) == 42 && g_str_has_prefix(head, "["));
		want = g_string_new(head);
		for (unsigned int f = 0; f < ARRAY_SIZE(fields) &&
		     glyphs(want->str) + glyphs(fields[f]) <= cols; f++)
			g_string_append(want, fields[f]);
		if (cols < 42)
			mu_check(g_str_has_prefix(want->str, bar) &&
				 glyphs(bar) == cols);
		else
			mu_assert_string_eq(want->str, bar);
		g_string_free(want, TRUE);
		g_strfreev(l);
	}
	g_free(head);
}

/*
 * The dedupe phase keeps the scan's slots, 32 on a known SSD, but its pool
 * runs 8 workers: the header and the rows cover those 8, not 24 slots idle
 * for the whole phase. A pool whose slots are not
 * all registered yet (no scan came first) is still 8.
 */
MU_TEST(test_progress_tty_dedupe_covers_the_pool_not_the_scan_slots) {
	static const struct { unsigned int slots, busy; const char *header; } c[] = {
		{ 32, 3, "8 threads: 3 dedupe -> 0 lock -> 0 commit · 5 idle" },
		{ 2, 2, "8 threads: 2 dedupe -> 0 lock -> 0 commit · 6 idle" },
	};
	struct pscan_thread store[32], *slots[32];
	struct slot_spec spec[32];
	struct progress_state ps;
	char **l;

	for (unsigned int i = 0; i < ARRAY_SIZE(c); i++) {
		for (unsigned int s = 0; s < c[i].slots; s++)
			spec[s] = SPEC(s < c[i].busy ? thread_deduping : thread_idle,
				       0, 1024);
		slots_state(&ps, slots, store, spec, c[i].slots);
		ps.stages[STAGE_HASH] = ST_DONE;
		ps.stages[STAGE_DEDUPE] = ST_RUNNING;
		ps.dd.phase = true;
		ps.dd.start_us = g_get_monotonic_time();
		ps.dd.workers = 8;
		l = render_lines(&ps, NULL);

		for (unsigned int r = 0; r < 8; r++)
			if (r < c[i].busy)
				mu_check(row_slot(l[ROW0 + r]) == r + 1);
			else
				mu_assert_string_eq("  idle", l[ROW0 + r]);
		mu_assert_string_eq(c[i].header, l[HEADER]);
		mu_check(g_str_has_prefix(l[BAR], "["));
		mu_check(ps.term.drawn_lines == 1 + 1 + 1 + 1 + 1 + 8);
		g_strfreev(l);
	}
}

/* The header's states, as struct summary_ema indexes them. */
enum { SM, SH, SD, SW, SC, SI };

/* Prime a fresh average with `count` over `n` slots at `t`. */
static void ema_prime(struct summary_ema *e, const unsigned int *count,
		      unsigned int n, gint64 t)
{
	memset(e, 0, sizeof(*e));
	summary_ema_step(e, count, n, t);
}

/*
 * The first frame shows its own counts, not a ramp up from zero; after one
 * time constant a step from all mapping to all hashing has moved 1 - 1/e,
 * about 63%, of the way.
 */
MU_TEST(test_summary_ema_starts_at_the_counts_and_moves_63pct_in_tau) {
	static const unsigned int first[SUMMARY_STATES] = { 3, 0, 2, 1, 0, 4 };
	static const unsigned int map[SUMMARY_STATES] = { [SM] = 10 };
	static const unsigned int busy[SUMMARY_STATES] = { [SH] = 10 };
	struct summary_ema e;
	gint64 t = 1000 * G_TIME_SPAN_SECOND;

	ema_prime(&e, first, 10, t);
	for (unsigned int i = 0; i < SUMMARY_STATES; i++)
		mu_check(e.s[i] == first[i]);

	ema_prime(&e, map, 10, t);
	summary_ema_step(&e, busy, 10, t + SUMMARY_TAU_US);
	mu_check(e.s[SH] > 6.2 && e.s[SH] < 6.4);
	mu_check(e.s[SM] > 3.6 && e.s[SM] < 3.8);
	/* A frame at the same instant moves nothing. */
	summary_ema_step(&e, map, 10, t + SUMMARY_TAU_US);
	mu_check(e.s[SH] > 6.2 && e.s[SH] < 6.4);
}

/*
 * Renders come at uneven times (a routed message redraws between the
 * printer's ticks), and the average is the same however the time was cut:
 * four uneven frames over one second equal one frame a second later, and ten
 * frames 100 ms apart.
 */
MU_TEST(test_summary_ema_irregular_frames_equal_the_same_time_in_one) {
	static const unsigned int start[SUMMARY_STATES] = { [SC] = 1, [SI] = 7 };
	static const unsigned int mixed[SUMMARY_STATES] = {
		[SH] = 5, [SM] = 1, [SW] = 1, [SI] = 1 };
	static const gint64 uneven[] = { 30000, 170000, 50000, 750000 };
	struct summary_ema one, cut, even;
	gint64 t = 1000 * G_TIME_SPAN_SECOND, at = t;

	ema_prime(&one, start, 8, t);
	ema_prime(&cut, start, 8, t);
	ema_prime(&even, start, 8, t);
	summary_ema_step(&one, mixed, 8, t + G_TIME_SPAN_SECOND);
	for (unsigned int i = 0; i < ARRAY_SIZE(uneven); i++)
		summary_ema_step(&cut, mixed, 8, at += uneven[i]);
	for (unsigned int i = 1; i <= 10; i++)
		summary_ema_step(&even, mixed, 8, t + i * 100000);
	for (unsigned int i = 0; i < SUMMARY_STATES; i++) {
		mu_check(fabs(one.s[i] - cut.s[i]) < 1e-9);
		mu_check(fabs(one.s[i] - even.s[i]) < 1e-9);
	}
	/* And it moved: neither the counts of the first frame nor the last. */
	mu_check(one.s[SH] > 3.0 && one.s[SH] < 3.3);
}

/*
 * The average starts over at the raw counts when the slot count changes, and
 * after progress_tty_summary_reset() (the dedupe phase taking over the scan's
 * block), with no ramp from what came before. Frames with every slot idle
 * show their counts but do not start it: the dedupe phase draws them before
 * its workers start, and the first busy frame is the one to start from.
 */
MU_TEST(test_summary_ema_restarts_on_a_new_slot_count_and_a_reset) {
	static const unsigned int hash8[SUMMARY_STATES] = { [SH] = 8 };
	static const unsigned int idle8[SUMMARY_STATES] = { [SI] = 8 };
	static const unsigned int idle9[SUMMARY_STATES] = { [SI] = 9 };
	static const unsigned int dedupe8[SUMMARY_STATES] = {
		[SD] = 6, [SC] = 1, [SI] = 1 };
	struct progress_state ps;
	gint64 t = 1000 * G_TIME_SPAN_SECOND;

	memset(&ps, 0, sizeof(ps));
	g_mutex_init(&ps.scan.mutex);
	summary_ema_step(&ps.term.summary, hash8, 8, t);
	summary_ema_step(&ps.term.summary, idle8, 8, t + 100000);
	mu_check(ps.term.summary.s[SH] > 7.0);		/* still mostly hashing */

	summary_ema_step(&ps.term.summary, idle9, 9, t + 200000);
	mu_check(ps.term.summary.s[SH] == 0 && ps.term.summary.s[SI] == 9);

	summary_ema_step(&ps.term.summary, hash8, 8, t + 300000);
	progress_tty_summary_reset(&ps);
	summary_ema_step(&ps.term.summary, idle8, 8, t + 400000);
	mu_check(ps.term.summary.s[SH] == 0 && ps.term.summary.s[SI] == 8);
	summary_ema_step(&ps.term.summary, idle8, 8, t + 500000);
	summary_ema_step(&ps.term.summary, dedupe8, 8, t + 600000);
	mu_check(ps.term.summary.s[SD] == 6 && ps.term.summary.s[SC] == 1 &&
		 ps.term.summary.s[SI] == 1);
	/* Now started: the next frame moves only part of the way. */
	summary_ema_step(&ps.term.summary, idle8, 8, t + 700000);
	mu_check(ps.term.summary.s[SD] > 5.0);
	g_mutex_clear(&ps.scan.mutex);
}

/*
 * Apportionment by hand: the floors, then the largest remainders; equal
 * remainders go to the earlier state, and a sum a rounding error off still
 * gives exactly the total.
 */
MU_TEST(test_summary_apportion_by_largest_remainder) {
	static const struct {
		double s[SUMMARY_STATES];
		unsigned int total, want[SUMMARY_STATES];
	} c[] = {
		{ { [SH] = 3.679, [SI] = 6.321 }, 10, { [SH] = 4, [SI] = 6 } },
		{ { [SH] = 1.5, [SM] = 1.5, [SI] = 1 }, 4,
		  { [SM] = 2, [SH] = 1, [SI] = 1 } },
		{ { [SM] = 0.5, [SI] = 0.5 }, 1, { [SM] = 1 } },
		{ { [SH] = 2.4, [SW] = 2.3, [SC] = 0.3 }, 5,
		  { [SH] = 3, [SW] = 2 } },
		{ { [SH] = 2.3, [SC] = 2.3, [SI] = 0.4 }, 5,
		  { [SH] = 2, [SC] = 2, [SI] = 1 } },
		{ { [SH] = 1.0 / 3, [SD] = 1.0 / 3, [SM] = 1.0 / 3 }, 1,
		  { [SM] = 1 } },
		{ { [SH] = 24, [SM] = 1, [SW] = 1, [SC] = 1, [SI] = 5 }, 32,
		  { [SH] = 24, [SM] = 1, [SW] = 1, [SC] = 1, [SI] = 5 } },
		{ { 0 }, 3, { [SI] = 3 } },		/* nothing: all idle */
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(c); i++) {
		unsigned int out[SUMMARY_STATES];

		apportion(c[i].s, c[i].total, out);
		for (unsigned int k = 0; k < SUMMARY_STATES; k++)
			mu_check(out[k] == c[i].want[k]);
	}
}

/*
 * Any shares summing to n: the cells sum to n, each is the share rounded
 * down or up (within 1 of it), every share rounded up has a remainder at
 * least as large as every one rounded down, and of two equal remainders the
 * earlier state is the one rounded up. Half the cases are quarters, which are
 * exact in binary, so remainders tie often.
 */
MU_TEST(test_prop_summary_apportion_sums_to_n_by_largest_remainder) {
	declare_prop(p, 20000);

	while (prop_next(&p)) {
		unsigned int n = (unsigned int)prop_range(&p, 1, 200);
		double s[SUMMARY_STATES], sum = 0.0, frac[SUMMARY_STATES];
		unsigned int out[SUMMARY_STATES], total = 0;
		bool up[SUMMARY_STATES], exact = prop_bool(&p);

		if (exact) {		/* quarters: cut 4n at five points */
			unsigned int cut[SUMMARY_STATES + 1] = { 0 };

			for (unsigned int i = 1; i < SUMMARY_STATES; i++)
				cut[i] = (unsigned int)prop_range(&p, 0, 4 * n);
			cut[SUMMARY_STATES] = 4 * n;
			for (unsigned int i = 1; i < SUMMARY_STATES; i++)
				for (unsigned int j = i + 1; j < SUMMARY_STATES; j++)
					if (cut[j] < cut[i]) {
						unsigned int x = cut[i];

						cut[i] = cut[j];
						cut[j] = x;
					}
			for (unsigned int i = 0; i < SUMMARY_STATES; i++)
				s[i] = (cut[i + 1] - cut[i]) / 4.0;
		} else {		/* any weights, scaled to n */
			for (unsigned int i = 0; i < SUMMARY_STATES; i++) {
				s[i] = prop_chance(&p, 4) ? 0.0 :
				       (double)(prop_u64(&p) >> 11) / 9007199254740992.0;
				sum += s[i];
			}
			if (sum == 0.0)
				s[SI] = sum = 1.0;
			for (unsigned int i = 0; i < SUMMARY_STATES; i++)
				s[i] = s[i] * n / sum;
		}

		apportion(s, n, out);
		for (unsigned int i = 0; i < SUMMARY_STATES; i++) {
			total += out[i];
			prop_check(&p, fabs(out[i] - s[i]) < 1.0 + 1e-9);
			up[i] = out[i] > s[i] + 1e-9;
			frac[i] = s[i] - floor(s[i] + 1e-9);
		}
		prop_check(&p, total == n);
		for (unsigned int i = 0; i < SUMMARY_STATES; i++)
			for (unsigned int j = 0; j < SUMMARY_STATES; j++) {
				if (!up[i] || up[j] || frac[j] < 1e-9)
					continue;
				/* i rounded up, j had a remainder and did not */
				prop_check(&p, frac[i] >= frac[j] - 1e-9);
				if (exact && frac[i] == frac[j])
					prop_check(&p, i < j);
			}
	}
}

/*
 * Over frames the thread header shows the average, not the last frame: 10
 * slots hashing, then one second (one time constant) later all idle. The
 * average is 10/e = 3.68 hashing and 6.32 idle, which rounds to 4 and 6
 * (they must add up to 10). The raw frame would say 10 idle.
 */
MU_TEST(test_progress_tty_header_shows_the_average_over_frames) {
	static const struct slot_spec hash = SPEC(thread_scanning, 0, 1024);
	static const struct slot_spec idle = SPEC(thread_idle, 0, 1024);
	struct pscan_thread store[10], *slots[10];
	struct slot_spec spec[10];
	struct progress_state ps;
	struct capture cap;
	gint64 t = g_get_monotonic_time();
	char *out, *err, **l;

	for (unsigned int i = 0; i < 10; i++)
		spec[i] = hash;
	slots_state(&ps, slots, store, spec, 10);
	capture_start(&cap);
	render_at(&ps, t);
	for (unsigned int i = 0; i < 10; i++)
		store[i].status = idle.status;
	render_at(&ps, t + SUMMARY_TAU_US);
	capture_stop(&cap, &out, &err);

	l = g_strsplit(out, "\n", -1);
	/* Two frames of spacer, stage line, bar line, blank, header and 8
	 * rows. */
	mu_assert_string_eq("10 threads:  0 map -> 10 hash ->  0 lock -> "
			    " 0 commit ·  0 idle", l[HEADER]);
	mu_assert_string_eq("10 threads:  0 map ->  4 hash ->  0 lock -> "
			    " 0 commit ·  6 idle", l[HEADER + 13]);
	g_strfreev(l);
	g_free(out);
	g_free(err);
}

/* Visible column (glyph offset) where each field of a thread header starts,
 * after "N threads:"; `out` gets at most `max`. */
static unsigned int field_columns(const char *line, unsigned int *out,
				  unsigned int max)
{
	const char *p = strstr(line, "threads: "), *sep;
	unsigned int k = 0;

	if (!p)
		return 0;
	p += strlen("threads: ");
	out[k++] = glyphs(line) - glyphs(p);
	/* Fields are joined by " → " (the pipeline) or " · " (idle). */
	while (k < max) {
		const char *dot = strstr(p, " · "), *arrow = strstr(p, " → ");

		sep = !dot ? arrow : !arrow ? dot : dot < arrow ? dot : arrow;
		if (!sep)
			break;
		p = sep + (sep == dot ? strlen(" · ") : strlen(" → "));
		out[k++] = glyphs(line) - glyphs(p);
	}
	return k;
}

/*
 * Every field of the thread header keeps its column from frame to frame: 100
 * slots (counts three digits wide), hashing going 9 -> 10, mapping and
 * commit 0 -> 1 and idle 1 -> 0. On a tty with colors, so a zero is a dim
 * field and the columns are counted past the escapes; and at a width that
 * drops the last fields, where the ones that fit stay put.
 */
MU_TEST(test_progress_tty_header_fields_keep_their_columns) {
	enum { N = 100 };
	static const struct { unsigned int hash, map, wait, commit, idle; } f[] = {
		{ 9, 0, 90, 0, 1 },
		{ 10, 1, 88, 1, 0 },
		{ 10, 0, 90, 0, 0 },
	};
	const char *saved[] = { col_reset, col_bold, col_dim, col_blue, col_cyan,
				col_yellow, col_magenta };
	struct pscan_thread *store = g_new0(struct pscan_thread, N), *slots[N];
	struct slot_spec spec[N];
	struct progress_state ps;
	unsigned int want[8], got[8], nwant = 0;

	col_reset = "\33[0m"; col_bold = "\33[1m"; col_dim = "\33[2m";
	col_blue = "\33[34m"; col_cyan = "\33[36m"; col_yellow = "\33[33m";
	col_magenta = "\33[35m";
	for (unsigned int cols = 50; cols <= 200; cols += 150)
		for (unsigned int i = 0; i < ARRAY_SIZE(f); i++) {
			unsigned int k = 0, n;
			char **l, *vis;

			for (unsigned int j = 0; j < f[i].hash; j++)
				spec[k++] = SPEC(thread_scanning, 0, 1024);
			for (unsigned int j = 0; j < f[i].map; j++)
				spec[k++] = SPEC(thread_mapping, 0, 1024);
			for (unsigned int j = 0; j < f[i].wait; j++)
				spec[k++] = SPEC(thread_waiting_lock, 0, 1024);
			for (unsigned int j = 0; j < f[i].commit; j++)
				spec[k++] = SPEC(thread_committing, 0, 1024);
			for (unsigned int j = 0; j < f[i].idle; j++)
				spec[k++] = SPEC(thread_idle, 0, 1024);
			mu_check(k == N);
			slots_state(&ps, slots, store, spec, N);
			ps.term.tty = true;
			ps.term.w_col = cols;
			l = render_lines(&ps, NULL);
			vis = l[HEADER];
			n = field_columns(vis, got, ARRAY_SIZE(got));
			/* 200 columns: five counts; 50: three fit. */
			mu_check(n == (cols == 200 ? 5 : 3));
			if (i == 0) {
				nwant = n;
				memcpy(want, got, sizeof(got));
			}
			mu_check(n == nwant);
			for (unsigned int c = 0; c < n && c < nwant; c++)
				mu_check(got[c] == want[c]);
			g_strfreev(l);
		}
	col_reset = saved[0]; col_bold = saved[1]; col_dim = saved[2];
	col_blue = saved[3]; col_cyan = saved[4]; col_yellow = saved[5];
	col_magenta = saved[6];
	g_free(store);
}

/*
 * The scan ends its --progress=json stream with the settled totals: the
 * printer's own records come about once a second, so on a fast run the last
 * one was mid-scan and a consumer never saw bytes reach bytes_total. Here the
 * listing ends during the printer's pause, after its one scanning record.
 */
MU_TEST(test_progress_json_scan_ends_with_its_settled_totals) {
	uint64_t files = pstate.scan.total_files_count;
	uint64_t bytes = pstate.scan.total_bytes_count;
	bool listed = pstate.scan.listing_completed;
	struct pscan_thread *slot;
	struct capture c;
	char *out, *err, *last;

	pstate.scan.total_files_count = 1;
	pstate.scan.total_bytes_count = 4096;
	pstate.scan.listing_completed = false;
	pstate.json = true;
	capture_start(&c);
	pscan_run();
	g_usleep(20 * 1000);		/* the scanning record is out */
	slot = pscan_claim_slot(1, thread_scanning);
	pscan_set_file(slot, "/x", 4096);
	pscan_finish_file(&slot);
	pscan_join(false);
	capture_stop(&c, &out, &err);
	pstate.json = false;
	pstate.scan.total_files_count = files;
	pstate.scan.total_bytes_count = bytes;
	pstate.scan.listing_completed = listed;

	last = strstr(err, "{\"phase\":\"hashing\"");
	mu_assert_string_eq("", out);
	mu_check(last != NULL);
	mu_check(strstr(last, "\"files\":1,\"files_total\":1,"
			      "\"bytes\":4096,\"bytes_total\":4096"));
	mu_check(pstate.scan.threads == NULL);
	g_free(out);
	g_free(err);
}

/* The done record's fields, and nothing at all without --progress=json. */
MU_TEST(test_progress_json_done_record_carries_the_exit_status) {
	struct progress_state ps;
	struct capture c;
	char *out, *err;

	memset(&ps, 0, sizeof(ps));
	capture_start(&c);
	progress_json_done(&ps, 1, 2, 3, 4);
	ps.json = true;
	progress_json_done(&ps, 7, 5, 4096, 130);
	capture_stop(&c, &out, &err);

	mu_assert_string_eq("", out);
	mu_check(g_str_has_prefix(err, "{\"event\":\"done\",\"elapsed_sec\":"));
	mu_check(g_str_has_suffix(err,
		",\"files_scanned\":7,\"groups_deduped\":5,"
		"\"reclaimed_bytes\":4096,\"exit_status\":130}\n"));
	mu_check(strchr(err, '\n') == err + strlen(err) - 1);
	g_free(out);
	g_free(err);
}
