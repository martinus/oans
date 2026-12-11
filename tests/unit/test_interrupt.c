/*
 * SIGINT and SIGTERM flushing the open batch (#201).
 *
 * Compiled as part of tu_interrupt.c, which is where interrupt.c is #included.
 *
 * One test with ordered scenarios, because the state is global *and* one-shot:
 * SA_RESETHAND puts the default action back on delivery, so a raise with no
 * handler installed would kill the suite rather than fail it. Every scenario
 * below re-installs before it raises, and puts the flag back afterwards.
 * tu_interrupt.c #includes interrupt.c, so the statics are reachable to do
 * that - without it none of this would be testable at all.
 */

static struct sigaction intr_disposition(int signo)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	if (sigaction(signo, NULL, &sa))
		abort();
	return sa;
}

/* Back to a clean slate between scenarios. */
static void intr_reset(void)
{
	atomic_store(&caught_signal, 0);
	atomic_store(&reported, false);
	atomic_store(&tick_files, 0);
	atomic_store(&file_raise_done, false);
	tick_batches = 0;
	limit_files = 0;
	limit_batches = 0;
	hold_mid_file = false;
	atomic_store(&hold_gave_up, false);
	test_signal = SIGINT;
	unsetenv("DUPEREMOVE_INTERRUPT_AFTER");
	unsetenv("DUPEREMOVE_INTERRUPT_AFTER_BATCHES");
	unsetenv("DUPEREMOVE_INTERRUPT_HOLD");
	unsetenv("DUPEREMOVE_INTERRUPT_SIGNAL");
	test_hooks_load();
	/*
	 * And the dispositions, which nothing else here would restore: leaving
	 * the handler installed means a SIGTERM aimed at a hung ./test is
	 * swallowed once and appears to do nothing.
	 */
	signal(SIGINT, SIG_DFL);
	signal(SIGTERM, SIG_DFL);
}

MU_TEST(test_the_interrupt_flag_and_its_test_hooks) {
	struct sigaction sa;

	intr_reset();
	mu_check(!interrupted());
	mu_assert(interrupt_signo() == 0, "a signal was recorded before any arrived");

	/*
	 * Both flags matter and neither is decoration. SA_RESTART keeps a
	 * walker blocked in read() from failing with EINTR, so no error path
	 * has to learn about signals; SA_RESETHAND is what makes the second
	 * Ctrl-C kill at once, which is what a user hammering it expects.
	 * Both signals get the same treatment - `systemctl stop` sends TERM.
	 */
	interrupt_install();
	for (int signo = 0; signo < 2; signo++) {
		int s = signo ? SIGTERM : SIGINT;

		sa = intr_disposition(s);
		mu_check(sa.sa_handler == interrupt_handler);
		mu_check((sa.sa_flags & SA_RESTART) != 0);
		mu_check((sa.sa_flags & SA_RESETHAND) != 0);
	}

	/*
	 * The file hook raises at exactly the Nth tick. Counting files that
	 * have *finished hashing* rather than queued ones is what makes the
	 * durability assertion in the integration suite exact, so the count
	 * being off by one is not cosmetic.
	 */
	intr_reset();
	setenv("DUPEREMOVE_INTERRUPT_AFTER", "3", 1);
	test_hooks_load();
	interrupt_install();			/* re-reads the hooks */
	mu_assert(limit_files == 3, "the file limit was not read from the environment");

	interrupt_test_file_tick();
	interrupt_test_file_tick();
	mu_assert(!interrupted(), "the hook raised before its limit");
	interrupt_test_file_tick();
	mu_assert(interrupted(), "the hook did not raise at its limit");
	mu_check(interrupt_signo() == SIGINT);

	/* SA_RESETHAND really did put the default back, which is why the
	 * second signal kills rather than running the handler again. */
	sa = intr_disposition(SIGINT);
	mu_assert(sa.sa_handler == SIG_DFL,
		  "the handler was not reset on delivery");

	/*
	 * Once the flag is up the hook stops counting entirely, which is the
	 * other half of `!limit_files || interrupted()`. On the file side that
	 * cannot raise a second time - the comparison is `==` against a counter
	 * that only grows - so what the guard saves is an atomic increment per
	 * file after shutdown has begun. It is the *batch* hook, comparing with
	 * `>=`, where losing this guard raises again and kills.
	 */
	{
		unsigned long at_raise = atomic_load(&tick_files);

		mu_check(interrupted());	/* still set, deliberately */
		interrupt_test_file_tick();
		interrupt_test_file_tick();
		mu_assert(atomic_load(&tick_files) == at_raise,
			  "the hook kept counting after the run was interrupted");
	}

	/*
	 * And now the reason the comparison is `==` rather than `>=`: with the
	 * counter already past the limit, further ticks must not raise. Under
	 * `>=` every later tick would, and with the disposition back to the
	 * default the second one kills the process - the very thing this hook
	 * exists to test against. The `interrupted()` early return is not what
	 * saves it here, because the flag is cleared first.
	 */
	atomic_store(&caught_signal, 0);
	interrupt_install();			/* re-arm, so a raise would not kill */
	for (int i = 0; i < 4; i++)
		interrupt_test_file_tick();
	mu_assert(!interrupted(), "a tick past the limit raised again");

	/*
	 * The batch hook counts generation batches instead, and TERM selects
	 * the other signal - `systemctl stop oans@...` is the scheduled case
	 * this whole feature was written for.
	 */
	intr_reset();
	setenv("DUPEREMOVE_INTERRUPT_AFTER_BATCHES", "2", 1);
	setenv("DUPEREMOVE_INTERRUPT_SIGNAL", "TERM", 1);
	test_hooks_load();
	interrupt_install();
	mu_assert(limit_batches == 2, "the batch limit was not read");
	mu_assert(test_signal == SIGTERM, "TERM did not select SIGTERM");

	interrupt_test_batch_tick();
	mu_assert(!interrupted(), "the batch hook raised before its limit");
	interrupt_test_batch_tick();
	mu_assert(interrupted(), "the batch hook did not raise at its limit");
	mu_assert(interrupt_signo() == SIGTERM,
		  "the run was stopped by the wrong signal");

	/* Unset means off: a hook that ticked without a limit would raise on
	 * the first file of every ordinary run. */
	intr_reset();
	interrupt_install();
	/*
	 * Bounded by !interrupted(), which is not caution about the test but
	 * about the suite: the batch hook compares with >=, so deleting its
	 * `!limit_batches || interrupted()` guard makes 1 >= 0 true on every
	 * call. The first raise is handled and SA_RESETHAND puts the default
	 * back; a second would terminate the process, and every test after
	 * this one would simply never run. Stopping at the first raise turns
	 * that mutant into a clean failure below.
	 */
	for (int i = 0; i < 8 && !interrupted(); i++) {
		interrupt_test_file_tick();
		interrupt_test_batch_tick();
	}
	mu_assert(!interrupted(), "a hook fired with no limit set");

	intr_reset();
}

/*
 * A worker that counts past the file limit waits until the raise has returned
 * (#267). The raising worker increments first and raises second, and a loaded
 * CI runner once paused it in between: the other workers then hashed every
 * file that was left, and the run was not cut short at all.
 *
 * The fixture is that pause: the counter already at the limit, the raise not
 * done yet. A second thread ticks and must still be waiting a little later.
 * The check can only fail in one direction - a slow runner that has not
 * started the thread yet reads as "still waiting", never as "went on".
 */
static void *intr_tick_thread(void *returned)
{
	interrupt_test_file_tick();
	atomic_store((_Atomic bool *)returned, true);
	return NULL;
}

MU_TEST(test_a_worker_past_the_limit_waits_for_the_raise) {
	_Atomic bool returned = false;
	bool went_on_early;
	pthread_t t;

	intr_reset();
	setenv("DUPEREMOVE_INTERRUPT_AFTER", "1", 1);
	test_hooks_load();
	interrupt_install();
	atomic_store(&tick_files, 1);		/* file 1 counted, not raised */

	if (pthread_create(&t, NULL, intr_tick_thread, &returned))
		abort();
	usleep(20000);
	went_on_early = atomic_load(&returned);

	/* Let it go before asserting: mu_assert returns, and a thread still
	 * spinning would outlive the test. */
	atomic_store(&file_raise_done, true);
	pthread_join(t, NULL);
	intr_reset();

	mu_assert(!went_on_early,
		  "a worker past the limit went on before the raise was done");
	mu_check(atomic_load(&returned));
}

/*
 * DUPEREMOVE_INTERRUPT_HOLD keeps a worker mid-file until the signal has
 * landed, so a test's large file is stopped mid-read by the small file's tick
 * however the workers are scheduled (the xfs CI flake of
 * test_ctrl_c_stops_a_large_file_within_a_buffer). Five cases, each a way the
 * hold could be wrong: it lets go before the flag, it holds past it, it holds
 * with the hook unset, it never lets go when no signal comes, or it waits out
 * the bound again at every later read.
 *
 * Like the tick wait above, "still waiting" is the one reading a slow runner
 * cannot fake: a thread not yet started has not returned either.
 */
static void *intr_hold_thread(void *returned)
{
	interrupt_test_hold();
	atomic_store((_Atomic bool *)returned, true);
	return NULL;
}

MU_TEST(test_a_held_worker_waits_for_the_interrupt) {
	_Atomic bool returned = false;
	struct capture cap;
	char *out, *unset_err, *flag_err, *bound_err, *again_err;
	bool went_on_early, read, unset_quiet, flag_quiet, bound_said;
	bool again_quiet;
	gint64 again_us;
	pthread_t t;

	intr_reset();
	setenv("DUPEREMOVE_INTERRUPT_HOLD", "1", 1);
	test_hooks_load();
	interrupt_install();
	read = hold_mid_file;

	if (pthread_create(&t, NULL, intr_hold_thread, &returned))
		abort();
	usleep(20000);
	went_on_early = atomic_load(&returned);
	/* The handler's store, without a raise: let it go before asserting. */
	atomic_store(&caught_signal, SIGINT);
	pthread_join(t, NULL);

	/*
	 * The bounded calls below are what the hook would have done at its
	 * full 10 s; 50 naps keep a mutant that waits them out cheap. Each says
	 * on stderr whether it hit the bound.
	 */
	capture_start(&cap);			/* flag up: no wait at all */
	hold_until_interrupted(50);
	capture_stop(&cap, &out, &flag_err);
	g_free(out);

	atomic_store(&caught_signal, 0);
	capture_start(&cap);			/* no signal comes: the bound */
	hold_until_interrupted(50);
	capture_stop(&cap, &out, &bound_err);
	g_free(out);

	/* Once given up, the next read goes on at once and says nothing. */
	capture_start(&cap);
	again_us = g_get_monotonic_time();
	hold_until_interrupted(2000);
	again_us = g_get_monotonic_time() - again_us;
	capture_stop(&cap, &out, &again_err);
	g_free(out);

	intr_reset();
	interrupt_install();
	capture_start(&cap);			/* hook unset: an ordinary run */
	hold_until_interrupted(50);
	capture_stop(&cap, &out, &unset_err);
	g_free(out);
	intr_reset();

	flag_quiet = flag_err[0] == '\0';
	bound_said = strstr(bound_err, "no interrupt within 50 ms") != NULL;
	unset_quiet = unset_err[0] == '\0';
	again_quiet = again_err[0] == '\0';
	g_free(again_err);
	g_free(flag_err);
	g_free(bound_err);
	g_free(unset_err);

	mu_assert(read, "DUPEREMOVE_INTERRUPT_HOLD was not read");
	mu_assert(!went_on_early,
		  "a held worker went on before the interrupt");
	mu_check(atomic_load(&returned));
	mu_assert(flag_quiet, "a held worker waited with the flag already up");
	mu_assert(bound_said,
		  "a hold with no signal did not end at its bound and say so");
	mu_assert(unset_quiet, "a worker held with the hook unset");
	mu_assert(again_quiet && again_us < 1000000,
		  "a hold that gave up held again at the next read");
}

/*
 * The wind-down notice is said once, and only once there is something to say.
 *
 * Every loop that notices the flag may call this, and several do - the point
 * of it is that the pause between the signal and the exit does not look like a
 * hang, and a line repeated once per worker would look like something worse.
 * The `reported` latch is function-local, so what is observable is the output
 * itself; eprintf() reaches stderr, which is capturable.
 */
MU_TEST(test_the_wind_down_notice_is_said_once) {
	struct capture cap;
	char *before, *after, *out;
	unsigned int seen = 0;
	bool quiet_before, names_it;

	intr_reset();

	/* Nothing has happened yet, so there is nothing to announce. */
	capture_start(&cap);
	interrupt_report();
	capture_stop(&cap, &out, &before);
	g_free(out);

	/* Now there is - and saying it twice would be the bug. */
	atomic_store(&caught_signal, SIGINT);
	capture_start(&cap);
	interrupt_report();
	interrupt_report();
	capture_stop(&cap, &out, &after);
	g_free(out);
	intr_reset();

	for (const char *p = after; (p = strstr(p, "Interrupted by")); p++)
		seen++;
	quiet_before = before[0] == '\0';
	/* And it names the signal, since SIGTERM is the scheduled-stop case. */
	names_it = strstr(after, "SIGINT") != NULL;
	g_free(before);
	g_free(after);

	mu_assert(quiet_before,
		  "the notice was printed before any signal arrived");
	mu_assert(seen == 1, "the wind-down notice was not said exactly once");
	mu_check(names_it);
}

/*
 * ---------------------------------------------------------------------------
 * fiemap against a real file
 *
 * The pure half of fiemap.c is already well covered - fiemap_maps_share() is
 * at 87% killed, phys_set_merge() 84% - because synthetic records beat
 * coaxing a filesystem into a layout. What was at 0% is everything that takes
 * a *file descriptor*: every function here that issues FS_IOC_FIEMAP.
 *
 * Those need no reflink filesystem, only FIEMAP - but not every filesystem
 * has it. tmpfs installs no ->fiemap at all, so the ioctl fails with
 * EOPNOTSUPP before the filesystem is consulted, and CLAUDE.md notes that /tmp
 * is tmpfs on the usual dev box. So fm_open() asks first and says so when the
 * answer is no, rather than failing an assertion that has nothing to do with
 * the code under test. DUPEREMOVE_TEST_DIR is preferred when set, since CI
 * guarantees btrfs or XFS there.
 *
 * What these must not do is assert a particular extent count: how a
 * filesystem lays out a write is its business. Everything below is an
 * invariant that holds whatever the layout turns out to be.
 * ---------------------------------------------------------------------------
 */
