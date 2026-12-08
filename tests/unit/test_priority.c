/*
 * priority_apply(): what main() calls before the first thread starts.
 *
 * Each case runs in a child (in_child()): a lowered nice value cannot be
 * raised again without CAP_SYS_NICE, so lowering the suite's own process
 * would leave every later test running at nice 19. The child reports
 * through a shared page what it read before and after, what priority_apply()
 * said it changed, and the -v line it printed.
 */

struct prio_probe {
	bool			lower;		/* in: --priority=low */
	bool			nice19;		/* in: start at nice 19 */
	int			io;		/* in: start at this ioprio, 0 inherit */
	bool			ran;		/* the body got to the end */
	int			io_errno;	/* setting `io` failed with this */
	int			get_before, get_after;
	struct priority		before, after;
	struct priority_change	change;
	char			out[512];	/* stdout and stderr, -v on */
};

static void prio_body(void *arg)
{
	struct prio_probe *pp = arg;
	struct capture cap;
	char *out, *err;

	if (pp->nice19 && setpriority(PRIO_PROCESS, 0, PRIORITY_LOW_NICE))
		return;
	if (pp->io && syscall(SYS_ioprio_set, OANS_IOPRIO_WHO_PROCESS, 0,
			      pp->io)) {
		pp->io_errno = errno;
		return;
	}
	pp->get_before = priority_get(&pp->before);
	verbose = 1;
	capture_start(&cap);
	pp->change = priority_apply(pp->lower);
	capture_stop(&cap, &out, &err);
	verbose = 0;
	pp->get_after = priority_get(&pp->after);
	snprintf(pp->out, sizeof(pp->out), "%s%s", out, err);
	g_free(out);
	g_free(err);
	pp->ran = true;
}

/* Run one case in a child; the caller munmap()s the result. */
static struct prio_probe *prio_run(bool lower, bool nice19, int io)
{
	struct prio_probe *pp = mmap(NULL, sizeof(*pp), PROT_READ | PROT_WRITE,
				     MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	if (pp == MAP_FAILED)
		abort();
	memset(pp, 0, sizeof(*pp));
	pp->lower = lower;
	pp->nice19 = nice19;
	pp->io = io;
	if (in_child(prio_body, pp, NULL) != CHILD_EXITED)
		pp->ran = false;
	return pp;
}

/*
 * The default drops the run to nice 19 and the idle I/O class, says which of
 * the two it changed, and -v names the result.
 */
MU_TEST(test_priority_low_is_nice_19_and_idle_io) {
	struct prio_probe *pp = prio_run(true, false, 0);
	bool was_low;

	mu_check(pp->ran);
	mu_assert_int_eq(0, pp->get_before);
	mu_assert_int_eq(0, pp->get_after);
	mu_assert_int_eq(PRIORITY_LOW_NICE, pp->after.nice);
	mu_assert_int_eq(PRIORITY_IO_IDLE, pp->after.io_class);
	mu_assert_int_eq(0, pp->change.nice_errno);
	mu_assert_int_eq(0, pp->change.io_errno);
	mu_check(pp->change.nice_lowered ==
		 (pp->before.nice < PRIORITY_LOW_NICE));
	mu_check(pp->change.io_lowered ==
		 (pp->before.io_class != PRIORITY_IO_IDLE));

	was_low = pp->before.nice == PRIORITY_LOW_NICE &&
		  pp->before.io_class == PRIORITY_IO_IDLE;
	if (was_low)
		printf("\n[skipped: the suite already runs at nice 19 and "
		       "the idle I/O class, so nothing is lowered]\n");
	mu_assert_string_eq(was_low ?
		"Priority: nice 19, I/O class idle (as inherited)\n" :
		"Priority: nice 19, I/O class idle (lowered; "
		"--priority=normal keeps the inherited one)\n", pp->out);
	munmap(pp, sizeof(*pp));
}

/*
 * What is already that low stays, and is not reported as lowered: the -v line
 * would otherwise claim a change that did not happen.
 */
MU_TEST(test_priority_low_leaves_what_is_already_low) {
	struct prio_probe *pp = prio_run(true, true, OANS_IOPRIO_VALUE(PRIORITY_IO_IDLE, 0));

	mu_check(pp->ran);
	mu_assert_int_eq(PRIORITY_LOW_NICE, pp->before.nice);
	mu_assert_int_eq(PRIORITY_IO_IDLE, pp->before.io_class);
	mu_assert_int_eq(PRIORITY_LOW_NICE, pp->after.nice);
	mu_assert_int_eq(PRIORITY_IO_IDLE, pp->after.io_class);
	mu_check(!pp->change.nice_lowered);
	mu_check(!pp->change.io_lowered);
	mu_assert_int_eq(0, pp->change.nice_errno);
	mu_assert_int_eq(0, pp->change.io_errno);
	mu_assert_string_eq("Priority: nice 19, I/O class idle "
			    "(as inherited)\n", pp->out);
	munmap(pp, sizeof(*pp));
}

/* --priority=normal changes nothing, and -v prints what was inherited. */
MU_TEST(test_priority_normal_keeps_the_inherited_one) {
	struct prio_probe *pp = prio_run(false, false, 0);
	char want[256];

	mu_check(pp->ran);
	mu_assert_int_eq(0, pp->get_before);
	mu_assert_int_eq(pp->before.nice, pp->after.nice);
	mu_assert_int_eq(pp->before.io_class, pp->after.io_class);
	mu_assert_int_eq(pp->before.io_level, pp->after.io_level);
	mu_check(!pp->change.nice_lowered && !pp->change.io_lowered);
	mu_check(!pp->change.nice_errno && !pp->change.io_errno);

	if (pp->before.io_class == PRIORITY_IO_RT ||
	    pp->before.io_class == PRIORITY_IO_BE)
		snprintf(want, sizeof(want), "Priority: nice %d, I/O class %s "
			 "%d (--priority=normal: as inherited)\n",
			 pp->before.nice,
			 io_class_name(pp->before.io_class),
			 pp->before.io_level);
	else
		snprintf(want, sizeof(want), "Priority: nice %d, I/O class %s "
			 "(--priority=normal: as inherited)\n",
			 pp->before.nice,
			 io_class_name(pp->before.io_class));
	mu_assert_string_eq(want, pp->out);
	munmap(pp, sizeof(*pp));
}

/*
 * A best-effort level is printed with its class. Any process may move its
 * own I/O class between best-effort levels; the suite usually inherits
 * "none", so without this case the level form never printed.
 */
MU_TEST(test_priority_normal_prints_a_best_effort_level) {
	struct prio_probe *pp = prio_run(false, false,
					 OANS_IOPRIO_VALUE(PRIORITY_IO_BE, 5));
	char want[256];

	mu_check(pp->ran);
	mu_assert_int_eq(PRIORITY_IO_BE, pp->after.io_class);
	mu_assert_int_eq(5, pp->after.io_level);
	snprintf(want, sizeof(want), "Priority: nice %d, I/O class "
		 "best-effort 5 (--priority=normal: as inherited)\n",
		 pp->before.nice);
	mu_assert_string_eq(want, pp->out);
	munmap(pp, sizeof(*pp));
}

/*
 * Since Linux 6.5 the bits above the level carry hints (IOPRIO_HINT_SHIFT 3).
 * An inherited hint is not part of the level -v prints. A kernel that does
 * not know hints refuses the value: skipped there.
 */
MU_TEST(test_priority_the_level_leaves_out_hint_bits) {
	struct prio_probe *pp = prio_run(false, false,
					 OANS_IOPRIO_VALUE(PRIORITY_IO_BE,
							   (1 << 3) | 5));

	if (pp->io_errno == EINVAL) {
		printf("\n[skipped: this kernel has no I/O priority hints]\n");
		munmap(pp, sizeof(*pp));
		return;
	}
	mu_check(pp->ran);
	mu_assert_int_eq(PRIORITY_IO_BE, pp->after.io_class);
	mu_assert_int_eq(5, pp->after.io_level);
	mu_check(strstr(pp->out, "best-effort 5 (") != NULL);
	munmap(pp, sizeof(*pp));
}

/*
 * Already at nice 19 but best-effort: only the I/O class is lowered, and -v
 * still says the run was lowered.
 */
MU_TEST(test_priority_low_lowers_the_io_class_alone) {
	struct prio_probe *pp = prio_run(true, true,
					 OANS_IOPRIO_VALUE(PRIORITY_IO_BE, 5));

	mu_check(pp->ran);
	mu_check(!pp->change.nice_lowered);
	mu_check(pp->change.io_lowered);
	mu_assert_int_eq(PRIORITY_IO_IDLE, pp->after.io_class);
	mu_assert_string_eq("Priority: nice 19, I/O class idle (lowered; "
			    "--priority=normal keeps the inherited one)\n",
			    pp->out);
	munmap(pp, sizeof(*pp));
}

/* The class names -v prints, ionice(1)'s but for "none". */
MU_TEST(test_priority_io_class_names) {
	mu_assert_string_eq("none", io_class_name(PRIORITY_IO_NONE));
	mu_assert_string_eq("realtime", io_class_name(PRIORITY_IO_RT));
	mu_assert_string_eq("best-effort", io_class_name(PRIORITY_IO_BE));
	mu_assert_string_eq("idle", io_class_name(PRIORITY_IO_IDLE));
	mu_assert_string_eq("unknown", io_class_name(4));
}
