/*
 * priority_lower() and priority_describe(), each case in a child
 * (in_child()): a lowered nice value cannot be raised again without
 * CAP_SYS_NICE, so lowering the suite's own process would leave every later
 * test running at nice 19. The child reports through a shared page.
 */

struct prio_probe {
	int	io;		/* in: start at this ioprio; -1 inherits */
	bool	lower;		/* in: call priority_lower() */
	bool	ran;		/* the body got to the end */
	int	io_errno;	/* setting `io` failed with this */
	int	lower_ret;	/* priority_lower()'s */
	int	nice;		/* getpriority() at the end */
	int	io_class;	/* ioprio_get()'s class at the end */
	char	desc[128];	/* priority_describe()'s, at the end */
};

static void prio_body(void *arg)
{
	struct prio_probe *pp = arg;

	if (pp->io >= 0 && syscall(SYS_ioprio_set, OANS_IOPRIO_WHO_PROCESS, 0,
				   pp->io)) {
		pp->io_errno = errno;
		return;
	}
	if (pp->lower)
		pp->lower_ret = priority_lower();
	pp->nice = getpriority(PRIO_PROCESS, 0);
	pp->io_class = (int)syscall(SYS_ioprio_get, OANS_IOPRIO_WHO_PROCESS,
				    0) >> OANS_IOPRIO_CLASS_SHIFT;
	priority_describe(pp->desc, sizeof(pp->desc));
	pp->ran = true;
}

/*
 * Run *p's case in a child and fill in what it saw. False when the child did
 * not get to the end, also when it could not set p->io (p->io_errno says why).
 */
static bool prio_run(struct prio_probe *p)
{
	struct prio_probe *pp = mmap(NULL, sizeof(*pp), PROT_READ | PROT_WRITE,
				     MAP_SHARED | MAP_ANONYMOUS, -1, 0);

	if (pp == MAP_FAILED)
		abort();
	*pp = *p;
	if (in_child(prio_body, pp, NULL) != CHILD_EXITED)
		pp->ran = false;
	*p = *pp;
	munmap(pp, sizeof(*pp));
	return p->ran;
}

/*
 * The run drops to nice 19 and the idle I/O class, from the inherited class
 * and from a best-effort one (which any process may set).
 */
MU_TEST(test_priority_lower_is_nice_19_and_idle_io) {
	static const int start[] = { -1, OANS_IOPRIO_VALUE(PRIORITY_IO_BE, 5) };

	if (getpriority(PRIO_PROCESS, 0) == PRIORITY_LOW_NICE)
		printf("\n[skipped in part: the suite already runs at nice 19, "
		       "so a missed nice is not seen]\n");
	for (size_t i = 0; i < ARRAY_SIZE(start); i++) {
		struct prio_probe p = { .io = start[i], .lower = true };

		mu_check(prio_run(&p));
		mu_assert_int_eq(0, p.lower_ret);
		mu_assert_int_eq(PRIORITY_LOW_NICE, p.nice);
		mu_assert_int_eq(PRIORITY_IO_IDLE, p.io_class);
		mu_assert_string_eq("nice 19, I/O class idle", p.desc);
	}
}

/*
 * The text -v prints: the class, with the level for best-effort. Since Linux
 * 6.5 the bits above the level carry hints (IOPRIO_HINT_SHIFT 3), which are
 * not part of the level; a kernel that does not know hints refuses that
 * value, and the case is skipped there.
 */
MU_TEST(test_priority_describe) {
	static const struct {
		int		io;
		const char	*want;	/* after "nice <n>, I/O class " */
		bool		hint;	/* refused by a kernel before 6.5 */
	} cases[] = {
		{ OANS_IOPRIO_VALUE(PRIORITY_IO_BE, 5), "best-effort 5", false },
		{ OANS_IOPRIO_VALUE(PRIORITY_IO_BE, (1 << 3) | 5),
		  "best-effort 5", true },
		{ OANS_IOPRIO_VALUE(PRIORITY_IO_IDLE, 0), "idle", false },
	};
	char want[128];

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		struct prio_probe p = { .io = cases[i].io };

		if (!prio_run(&p) && p.io_errno == EINVAL && cases[i].hint) {
			printf("\n[skipped: this kernel has no I/O priority "
			       "hints]\n");
			continue;
		}
		mu_check(p.ran);
		snprintf(want, sizeof(want), "nice %d, I/O class %s", p.nice,
			 cases[i].want);
		mu_assert_string_eq(want, p.desc);
	}
}

/* The class names, ionice(1)'s but for "none". */
MU_TEST(test_priority_io_class_names) {
	mu_assert_string_eq("none", io_class_name(PRIORITY_IO_NONE));
	mu_assert_string_eq("realtime", io_class_name(PRIORITY_IO_RT));
	mu_assert_string_eq("best-effort", io_class_name(PRIORITY_IO_BE));
	mu_assert_string_eq("idle", io_class_name(PRIORITY_IO_IDLE));
	mu_assert_string_eq("unknown", io_class_name(4));
}
