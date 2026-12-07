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
		"\n"
		"x scanning   x hashing   * dedupe   - done\n"
		"dedupe    [########################################]  99%\n"
		"          5 / ~9 groups · batch 2/3 · reclaimed 4.0 KiB\n",
		out);
	mu_assert_string_eq("", err);
	mu_check(ps.term.drawn_lines == 5);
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
