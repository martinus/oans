/*
 * The io-threads and hash-threads heuristics and the line describing them.
 *
 * Compiled as part of tu_plain.c, which #includes no source at all: nothing
 * here reaches a static, so it links against them like any consumer.
 */

MU_TEST(test_storage_recommend_io_threads) {
	struct storage_profile p;

	/* SSD / non-rotational: keep the full CPU-capped default (cap 8). */
	p = (struct storage_profile){ .rotational = false,
		.rotational_known = true, .num_devices = 1 };
	mu_check(storage_recommend_io_threads(&p, 4) == 4);
	mu_check(storage_recommend_io_threads(&p, 32) == 8);	/* capped */

	/* Unknown media falls back to the same default, never fewer. */
	p = (struct storage_profile){ .rotational = false,
		.rotational_known = false, .num_devices = 1 };
	mu_check(storage_recommend_io_threads(&p, 16) == 8);
	mu_check(storage_recommend_io_threads(&p, 2) == 2);

	/* Single spinning disk: few concurrent readers (seek-bound), max 4. */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = true, .num_devices = 1 };
	mu_check(storage_recommend_io_threads(&p, 32) == 4);
	mu_check(storage_recommend_io_threads(&p, 2) == 2);	/* fewer cores wins */

	/* HDD pool: ~2 readers per spindle, still capped at 8 and by cores. */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = true, .num_devices = 2 };
	mu_check(storage_recommend_io_threads(&p, 32) == 4);
	p.num_devices = 4;
	mu_check(storage_recommend_io_threads(&p, 32) == 8);	/* 2*4, capped 8 */
	mu_check(storage_recommend_io_threads(&p, 6) == 6);	/* cores limit */

	/* Degenerate CPU count still yields at least one thread. */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = true, .num_devices = 1 };
	mu_check(storage_recommend_io_threads(&p, 0) == 1);

	/*
	 * A device count of zero takes the single-disk branch too, and this
	 * is the one assertion here that is about a hazard rather than a
	 * preference. storage_detect() seeds num_devices = 1, but a zeroed
	 * profile is what a caller that skipped it holds - and the pool arm
	 * would compute 2 * 0 and recommend *no* reader threads at all, which
	 * sizes three pools. `<= 1` is what keeps that unreachable; `== 1`
	 * reads identically and does not.
	 */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = true, .num_devices = 0 };
	mu_check(storage_recommend_io_threads(&p, 32) == 4);

	/*
	 * Between the clamp and the cap: with three cores the single-disk arm
	 * must yield the cores, not the constant. Every case above sits at
	 * base >= 4 or base <= 2, where `base < 4 ? base : 4` and a clamp of
	 * three agree - so the clamp could be lowered and nothing noticed.
	 */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = true, .num_devices = 1 };
	mu_check(storage_recommend_io_threads(&p, 3) == 3);
}

/*
 * The csum pool's own default. Only known non-rotational storage gets more
 * hashers than the io-threads default: they are read-latency bound, so more
 * of them deepen the SSD's queue, where a spindle would seek between them.
 * Every other profile must answer exactly what storage_recommend_io_threads()
 * does, since nothing more was measured there.
 */
MU_TEST(test_storage_recommend_hash_threads) {
	struct storage_profile p;

	/*
	 * SSD: HASH_THREADS_CAP on any number of cores, since the hashers wait
	 * on reads; few cores gained the most (4 cores: 4 -> 32 hashers, -68%).
	 */
	p = (struct storage_profile){ .rotational = false,
		.rotational_known = true, .num_devices = 1 };
	mu_assert_int_eq(32, storage_recommend_hash_threads(&p, 1));
	mu_assert_int_eq(32, storage_recommend_hash_threads(&p, 4));
	mu_assert_int_eq(32, storage_recommend_hash_threads(&p, 16));
	mu_assert_int_eq(32, storage_recommend_hash_threads(&p, 256));
	mu_assert_int_eq(32, storage_recommend_hash_threads(&p, 0));

	/* An SSD pool: the device count plays no part. */
	p.num_devices = 3;
	mu_assert_int_eq(32, storage_recommend_hash_threads(&p, 2));
	mu_assert_int_eq(32, storage_recommend_hash_threads(&p, 64));

	/*
	 * Unknown media, whatever the stale rotational flag says: the
	 * io-threads default, 8 on a big machine, not 32.
	 */
	p = (struct storage_profile){ .rotational = false,
		.rotational_known = false, .num_devices = 1 };
	mu_assert_int_eq(8, storage_recommend_hash_threads(&p, 64));
	mu_assert_int_eq(3, storage_recommend_hash_threads(&p, 3));
	p.rotational = true;
	mu_assert_int_eq(8, storage_recommend_hash_threads(&p, 64));
	p = (struct storage_profile){0};	/* a failed detect */
	mu_assert_int_eq(8, storage_recommend_hash_threads(&p, 64));

	/* Spinning disks: the seek-bound io-threads answer, single and pool. */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = true, .num_devices = 1 };
	mu_assert_int_eq(4, storage_recommend_hash_threads(&p, 64));
	mu_assert_int_eq(3, storage_recommend_hash_threads(&p, 3));
	p.num_devices = 3;
	mu_assert_int_eq(6, storage_recommend_hash_threads(&p, 64));
	mu_assert_int_eq(1, storage_recommend_hash_threads(&p, 0));
}

/*
 * The walkers' own default, shaped like the csum pool's. Known non-rotational
 * storage gets WALK_THREADS_CAP on any core count: a cold rerun is bound by
 * the walk, whose walkers wait on metadata reads (4 cores: 4 -> 16 walkers
 * halved a 5.4M-file rerun). Every other profile answers exactly what
 * storage_recommend_io_threads() does, since nothing more was measured there.
 */
MU_TEST(test_storage_recommend_walk_threads) {
	struct storage_profile p;

	/* SSD: 16 on any number of cores, never the hashers' 32. */
	p = (struct storage_profile){ .rotational = false,
		.rotational_known = true, .num_devices = 1 };
	mu_assert_int_eq(16, storage_recommend_walk_threads(&p, 1));
	mu_assert_int_eq(16, storage_recommend_walk_threads(&p, 4));
	mu_assert_int_eq(16, storage_recommend_walk_threads(&p, 8));
	mu_assert_int_eq(16, storage_recommend_walk_threads(&p, 256));
	mu_assert_int_eq(16, storage_recommend_walk_threads(&p, 0));

	/* An SSD pool: the device count plays no part. */
	p.num_devices = 3;
	mu_assert_int_eq(16, storage_recommend_walk_threads(&p, 2));
	mu_assert_int_eq(16, storage_recommend_walk_threads(&p, 64));

	/*
	 * Unknown media, whatever the stale rotational flag says: the
	 * io-threads default, 8 on a big machine, not 16.
	 */
	p = (struct storage_profile){ .rotational = false,
		.rotational_known = false, .num_devices = 1 };
	mu_assert_int_eq(8, storage_recommend_walk_threads(&p, 64));
	mu_assert_int_eq(3, storage_recommend_walk_threads(&p, 3));
	p.rotational = true;
	mu_assert_int_eq(8, storage_recommend_walk_threads(&p, 64));
	p = (struct storage_profile){0};	/* a failed detect */
	mu_assert_int_eq(8, storage_recommend_walk_threads(&p, 64));

	/* Spinning disks: the seek-bound io-threads answer, single and pool. */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = true, .num_devices = 1 };
	mu_assert_int_eq(4, storage_recommend_walk_threads(&p, 64));
	mu_assert_int_eq(3, storage_recommend_walk_threads(&p, 3));
	p.num_devices = 3;
	mu_assert_int_eq(6, storage_recommend_walk_threads(&p, 64));
	mu_assert_int_eq(1, storage_recommend_walk_threads(&p, 0));
}

MU_TEST(test_prop_a_recommendation_is_never_zero_and_never_over_the_cap) {
	declare_prop(p, 20000);

	/*
	 * The table above says what each branch should answer. This says what
	 * no branch may answer, and it is deliberately phrased without
	 * reference to the branches: at least one reader thread, and never
	 * more than the CPU cap allows.
	 *
	 * That independence is the point. The floor is the same claim the
	 * `num_devices <= 1` test carries - a zeroed profile reaching the pool
	 * arm computes 2 * 0 - but a table case asserts it at one profile,
	 * where this asserts it at every combination of the three inputs,
	 * including the ones nobody thought to write down. The result sizes
	 * three thread pools, so zero is not a wrong number, it is a hang.
	 */
	while (prop_next(&p)) {
		struct storage_profile sp;
		unsigned int ncpus = (unsigned int)prop_below(&p, 260);
		unsigned int got, hash, walk, ceiling;

		sp.rotational_known = prop_bool(&p);
		sp.rotational = prop_bool(&p);
		/*
		 * Log-uniform over a bounded range, so a pool of 3 and a pool
		 * of a million both come up. The bound is deliberate and is
		 * the one caveat on the claim below: `2 * p->num_devices` is
		 * unsigned int arithmetic, so a count at or above 2^31 wraps
		 * and the pool arm can answer zero by a second route the
		 * `<= 1` guard knows nothing about. num_devices is a btrfs
		 * pool member count read from BTRFS_IOC_FS_INFO, so no such
		 * filesystem exists; widening this generator would report an
		 * unreachable input as a counterexample and say nothing about
		 * the guard the property is here to hold.
		 */
		sp.num_devices = (unsigned int)
			((prop_u64(&p) >> prop_below(&p, 64)) & 0xfffff);

		got = storage_recommend_io_threads(&sp, ncpus);
		ceiling = ncpus < AUTO_THREADS_CAP ? ncpus : AUTO_THREADS_CAP;
		if (ceiling < 1)
			ceiling = 1;

		prop_check(&p, got >= 1);
		prop_check(&p, got <= ceiling);

		/*
		 * The csum pool: never below the io-threads answer (it only
		 * ever adds hashers), never zero, never over its own cap, and
		 * equal to it off known non-rotational media.
		 */
		hash = storage_recommend_hash_threads(&sp, ncpus);
		prop_check(&p, hash >= got);
		prop_check(&p, hash >= 1);
		prop_check(&p, hash <= HASH_THREADS_CAP);
		if (!sp.rotational_known || sp.rotational)
			prop_check(&p, hash == got);

		/* The walkers: the same shape under their own cap. */
		walk = storage_recommend_walk_threads(&sp, ncpus);
		prop_check(&p, walk >= got);
		prop_check(&p, walk >= 1);
		prop_check(&p, walk <= WALK_THREADS_CAP);
		if (!sp.rotational_known || sp.rotational)
			prop_check(&p, walk == got);
	}
}

MU_TEST(test_storage_describe) {
	struct storage_profile p;
	char buf[64];

	/*
	 * The line a run prints for its own storage, and the only place the
	 * profile is rendered rather than acted on. Its device-count test had
	 * no test at all, so every spelling of it - `>= 1`, `> 0`, `> 2` -
	 * described a single disk as a pool or a pool as a single disk with
	 * nothing going red.
	 */
	p = (struct storage_profile){ .rotational = false,
		.rotational_known = true, .num_devices = 1 };
	storage_describe(&p, buf, sizeof(buf));
	mu_assert_string_eq("single device, non-rotational (SSD)", buf);

	/* Two is the boundary: the first count that is a pool. */
	p.num_devices = 2;
	p.rotational = true;
	storage_describe(&p, buf, sizeof(buf));
	mu_assert_string_eq("btrfs pool of 2 devices, rotational (HDD)", buf);

	/* Unknown media outranks the rotational flag, which is then stale. */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = false, .num_devices = 1 };
	storage_describe(&p, buf, sizeof(buf));
	mu_assert_string_eq("single device, unknown media", buf);

	/* Truncation is snprintf's job, but the result must stay a C string:
	 * this is what the caller passes to a %s. */
	p = (struct storage_profile){ .rotational = true,
		.rotational_known = true, .num_devices = 12 };
	memset(buf, 'x', sizeof(buf));
	/*
	 * volatile so the size is not a compile-time constant. storage.c is
	 * #included into this TU, so at -O2 gcc can otherwise see a literal 12
	 * reaching snprintf() and reports the truncation this test exists to
	 * cause - a warning about the test, raised against the product. No
	 * production caller passes a buffer this small.
	 */
	volatile size_t small = 12;

	storage_describe(&p, buf, small);
	mu_assert_string_eq("btrfs pool ", buf);	/* 11 chars + NUL */
	mu_check(buf[12] == 'x');	/* nothing written past the length */
}

/*
 * read_rotational, against a sysfs tree the test builds.
 *
 * The seam is read_rotational_at()'s root parameter, and it is the only one
 * the residue actually needed: everything else that looked unreachable takes
 * an fd or a database handle a test already controls. This builds an absolute
 * path and opens it, so without the parameter there is no way in at all - 29
 * of its 36 mutants survived on that.
 *
 * What is exercised here is real: a real open() of a real file, returning the
 * real errno when it is missing. Nothing is stubbed.
 */
static void rm_rf(const char *path)
{
	char cmd[PATH_MAX + 16];

	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
	if (system(cmd) < 0)
		abort();
}

/* Writes `content` to <root>/dev/block/<maj>:<min>/queue/rotational. */
static void fake_rotational(const char *root, unsigned maj, unsigned min,
			    const char *content)
{
	char dir[PATH_MAX / 2], file[PATH_MAX], cmd[PATH_MAX + 32];
	FILE *f;

	snprintf(dir, sizeof(dir), "%s/dev/block/%u:%u/queue", root, maj, min);
	snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", dir);
	if (system(cmd) < 0)
		abort();
	snprintf(file, sizeof(file), "%s/rotational", dir);
	f = fopen(file, "w");
	if (!f)
		abort();
	fputs(content, f);
	fclose(f);
}

MU_TEST(test_read_rotational_reads_what_sysfs_says) {
	char root[] = "/tmp/oans-sysfs-XXXXXX";
	bool rot = true;

	if (!mkdtemp(root))
		abort();

	/* Absent: neither path form exists, so it must say so rather than
	 * leave `rot` at whatever the caller had. */
	rot = true;
	mu_assert(read_rotational_at(root, makedev(7, 0), &rot) == -ENOENT,
		  "a missing sysfs entry was not reported");

	/* '0' is an SSD, and anything else is a spinner - the test is on the
	 * byte, not on truthiness, which is what `c != '0'` means. */
	fake_rotational(root, 8, 0, "0\n");
	mu_check(read_rotational_at(root, makedev(8, 0), &rot) == 0);
	mu_assert(!rot, "'0' was read as rotational");

	fake_rotational(root, 8, 16, "1\n");
	mu_check(read_rotational_at(root, makedev(8, 16), &rot) == 0);
	mu_assert(rot, "'1' was not read as rotational");

	/*
	 * A partition, which is the whole reason there are two forms.
	 *
	 * In sysfs /sys/dev/block/8:1 is a *symlink* to the partition's real
	 * directory, which has no queue/ of its own - so `..` resolves against
	 * the symlink target and lands on the parent disk, which does. The
	 * fixture has to be that shape or the first form finds the file and
	 * the second is never reached: built the obvious way, with a real
	 * directory holding queue/rotational, deleting the second form outright
	 * left this test green.
	 */
	{
		char cmd[PATH_MAX * 2];

		snprintf(cmd, sizeof(cmd),
			 "mkdir -p '%s/devices/sda/queue' '%s/devices/sda/sda1' && "
			 "printf 1 > '%s/devices/sda/queue/rotational' && "
			 "ln -sfn '%s/devices/sda/sda1' '%s/dev/block/8:1'",
			 root, root, root, root, root);
		if (system(cmd) < 0)
			abort();

		rot = false;
		mu_check(read_rotational_at(root, makedev(8, 1), &rot) == 0);
		mu_assert(rot,
			  "the parent disk's queue/ was not reached, so the\n"
			  "  second path form is doing nothing");
	}

	/* An empty file: the read returns 0 bytes, which is not an answer. */
	fake_rotational(root, 9, 0, "");
	rot = true;
	mu_assert(read_rotational_at(root, makedev(9, 0), &rot) == -ENOENT,
		  "an empty rotational file was treated as an answer");

	rm_rf(root);
}
