/*
 * dedupe_phase_begin()/dedupe_phase_end() (run_dedupe.c, step 4.1).
 *
 * Compiled as part of tu_run_dedupe.c, which #includes run_dedupe.c: the
 * tests plant counts in `phase` that only real dedupe workers would produce.
 */

#define	RD_MAX_SEQS	8

static unsigned int rd_seqs[RD_MAX_SEQS];
static unsigned int rd_nseqs;

static void rd_on_complete(unsigned int seq_hi)
{
	if (rd_nseqs < RD_MAX_SEQS)
		rd_seqs[rd_nseqs] = seq_hi;
	rd_nseqs++;
}

/*
 * Open a phase as a quiet, one-thread run: quiet keeps pdedupe_begin() from
 * starting a printer when the suite runs on a terminal, and resets the
 * progress counters the report's groups and reclaimed come from.
 */
static void rd_begin(int *saved_threads, int *saved_quiet)
{
	*saved_threads = options.io_threads;
	*saved_quiet = quiet;
	options.io_threads = 1;
	quiet = 1;
	rd_nseqs = 0;
	pdedupe_begin(0);
	dedupe_phase_begin(rd_on_complete, &dedupe_io_sys);
}

static struct dedupe_report rd_end(int saved_threads, int saved_quiet)
{
	struct dedupe_report r = dedupe_phase_end();

	options.io_threads = saved_threads;
	quiet = saved_quiet;
	return r;
}

/*
 * The dedupe_dest_* counters were never reset: a second phase in one process
 * reported the first one's failures as its own. Every count the report takes
 * from the phase starts from zero again.
 */
MU_TEST(test_dedupe_phase_begin_resets_the_counts) {
	int threads, q;
	struct dedupe_report r;

	rd_begin(&threads, &q);
	phase.dedupe_dest_changed = 3;
	phase.dedupe_dest_differs = 5;
	phase.dedupe_dest_errors = 7;
	phase.dedupe_dest_already_shared = 11;
	phase.single_groups_skipped = 13;
	r = rd_end(threads, q);
	/* Each field from its own counter: distinct values catch a swap. */
	mu_check(r.dest_changed == 3);
	mu_check(r.dest_differs == 5);
	mu_check(r.dest_errors == 7);
	mu_check(r.dest_already_shared == 11);
	mu_check(r.single_groups_skipped == 13);
	mu_check(r.net_shared_measured == !isatty(STDOUT_FILENO));

	rd_begin(&threads, &q);
	r = rd_end(threads, q);
	mu_check(r.dest_changed == 0);
	mu_check(r.dest_differs == 0);
	mu_check(r.dest_errors == 0);
	mu_check(r.dest_already_shared == 0);
	mu_check(r.single_groups_skipped == 0);
	mu_check(r.groups == 0);
	mu_check(r.reclaimed == 0);
}

/*
 * A group that loaded with one member is counted, not pushed, and its filerec
 * is held until the batch is reaped. Empty and single-only batches still move
 * the watermark, in order.
 */
MU_TEST(test_dedupe_phase_counts_a_lone_member_and_reaps_in_order) {
	int threads, q;
	unsigned char digest[DIGEST_LEN] = { 0x5a };
	struct dedupe_batch *b;
	struct filerec *f;
	struct dedupe_report r;

	rd_begin(&threads, &q);

	b = dedupe_begin_batch(4);
	f = filerec_new("/rd/lone", 4242, 8192);
	mu_check(f != NULL);
	mu_check(insert_one_result(dedupe_batch_files(b), digest, f, 0, 8192,
				   0) == 0);
	dedupe_push(b, true);
	dedupe_push(b, false);
	mu_check(f->refs == 1);		/* the batch's ref */
	dedupe_seal_batch(b);		/* nothing in flight: reaped at once */
	mu_check(filerec_find(4242) == NULL);	/* ref dropped, filerec freed */

	b = dedupe_begin_batch(9);
	dedupe_seal_batch(b);

	r = rd_end(threads, q);
	mu_check(r.single_groups_skipped == 1);
	mu_check(r.groups == 0);
	mu_check(rd_nseqs == 2);
	mu_check(rd_seqs[0] == 4);
	mu_check(rd_seqs[1] == 9);
}

/*
 * A batch cut short by a signal freezes the watermark for the rest of the
 * phase - and only that phase: the next one moves it again.
 */
MU_TEST(test_dedupe_phase_begin_unfreezes_the_watermark) {
	int threads, q;
	struct dedupe_batch *b;

	rd_begin(&threads, &q);
	b = dedupe_begin_batch(3);
	b->cut_short = true;	/* as a worker skipping a group on SIGINT */
	dedupe_seal_batch(b);
	b = dedupe_begin_batch(5);
	dedupe_seal_batch(b);
	rd_end(threads, q);
	mu_check(rd_nseqs == 0);

	rd_begin(&threads, &q);
	b = dedupe_begin_batch(7);
	dedupe_seal_batch(b);
	rd_end(threads, q);
	mu_check(rd_nseqs == 1);
	mu_check(rd_seqs[0] == 7);
}
