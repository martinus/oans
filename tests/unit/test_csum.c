/*
 * Running-checksum save and restore (#159).
 *
 * Compiled as part of tu_csum.c, which is where the sources these tests reach
 * into are #included.
 */

/*
 * A state saved by a binary that hashed holes another way still restores, and
 * says which binary: the scan refuses it only where the file has such a hole
 * before the checkpoint, so it has to be able to tell.
 */
MU_TEST(test_running_checksum_state_version) {
	size_t len = running_checksum_state_size();
	_cleanup_(freep) unsigned char *blob = malloc(len);
	unsigned char data[1000], want[DIGEST_LEN], got[DIGEST_LEN];
	struct running_checksum *c = start_running_checksum();
	/* The magic's last character is its low byte. */
	unsigned char *gen = blob + (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__ ? 7 : 0);

	for (unsigned int i = 0; i < sizeof(data); i++)
		data[i] = (unsigned char)(i * 13 + 5);
	add_to_running_checksum(c, data, sizeof(data));
	mu_check(running_checksum_save(c, blob, len) == 0);
	finish_running_checksum(c, want);
	mu_check(running_checksum_state_version(blob, len) ==
		 CSUM_STATE_VERSION);

	/* "OANSCSM4" is version 3; the older ones differ in the magic only. */
	mu_check(*gen == '4');
	for (unsigned int v = 1; v < CSUM_STATE_VERSION; v++) {
		*gen = '0' + v;
		mu_check(running_checksum_state_version(blob, len) == v);
		c = running_checksum_restore(blob, len);
		mu_check(c != NULL);
		finish_running_checksum(c, got);
		mu_check(memcmp(want, got, DIGEST_LEN) == 0);
	}

	mu_check(running_checksum_state_version(blob, len - 1) == 0);
	*gen = '3';
	mu_check(running_checksum_state_version(blob, len) == 0);
	mu_check(running_checksum_restore(blob, len) == NULL);
}

/*
 * DUPEREMOVE_OLD_HOLE_DIGESTS picks the version a state is saved as, and the
 * hashing that goes with it (hash_params.old_digests).
 */
MU_TEST(test_running_checksum_saves_the_hooks_version) {
	const char *vals[] = { "2", "1", NULL };
	const unsigned int old[] = { 2, 1, 0 };
	const unsigned int version[] = { 2, 1, CSUM_STATE_VERSION };
	size_t len = running_checksum_state_size();
	_cleanup_(freep) unsigned char *blob = malloc(len);
	unsigned int got_old[3], got_version[3];
	struct running_checksum c;

	running_checksum_init(&c);
	for (unsigned int i = 0; i < 3; i++) {
		if (vals[i])
			setenv("DUPEREMOVE_OLD_HOLE_DIGESTS", vals[i], 1);
		else
			unsetenv("DUPEREMOVE_OLD_HOLE_DIGESTS");
		test_hooks_load();
		got_old[i] = running_checksum_old_version();
		if (running_checksum_save(&c, blob, len))
			abort();
		got_version[i] = running_checksum_state_version(blob, len);
	}
	for (unsigned int i = 0; i < 3; i++) {
		mu_assert_int_eq(old[i], got_old[i]);
		mu_assert_int_eq(version[i], got_version[i]);
	}
}

/*
 * A restored state must not follow the pointer it was saved with.
 * XXH3_state_t holds one to the library's static secret, whose address is
 * whatever this process's loader chose - so the saved copy is meaningless in
 * the process that reads it back, and every checkpoint is read back by a
 * different process than wrote it. Nothing in-process can notice: the two
 * addresses are the same one until the blob crosses a process boundary, which
 * is why the saved pointer is scribbled on here rather than trusted to differ.
 */
MU_TEST(test_running_checksum_repoints_the_secret_on_restore) {
	unsigned char data[512];
	unsigned char whole[DIGEST_LEN], resumed[DIGEST_LEN];
	size_t len = running_checksum_state_size();
	_cleanup_(freep) unsigned char *blob = malloc(len);
	struct running_checksum *c;

	for (unsigned int i = 0; i < sizeof(data); i++)
		data[i] = (unsigned char)(i * 7);

	c = start_running_checksum();
	add_to_running_checksum(c, data, sizeof(data));
	finish_running_checksum(c, whole);

	c = start_running_checksum();
	add_to_running_checksum(c, data, 300);
	mu_check(running_checksum_save(c, blob, len) == 0);
	finish_running_checksum(c, NULL);

	/* What another process's copy of the same state looks like from here. */
	memset(blob + sizeof(struct csum_state_hdr) +
	       offsetof(XXH3_state_t, extSecret), 0xa5, sizeof(void *));

	c = running_checksum_restore(blob, len);
	mu_check(c != NULL);
	add_to_running_checksum(c, data + 300, sizeof(data) - 300);
	finish_running_checksum(c, resumed);
	mu_check(memcmp(whole, resumed, DIGEST_LEN) == 0);
}

/*
 * A state with a field XXH3 never writes is refused: a buffer fill or a stripe
 * count past its bound makes the next update read or write past an end.
 */
MU_TEST(test_running_checksum_refuses_a_damaged_state) {
	size_t len = running_checksum_state_size();
	_cleanup_(freep) unsigned char *good = malloc(len);
	_cleanup_(freep) unsigned char *bad = malloc(len);
	unsigned char data[3000];
	struct running_checksum *c = start_running_checksum();
	XXH3_state_t s;
	bool taken[10];
	unsigned int n = 0;

	memset(data, 'x', sizeof(data));
	add_to_running_checksum(c, data, sizeof(data));
	if (running_checksum_save(c, good, len))
		abort();
	finish_running_checksum(c, NULL);

	/* Each on its own: the first two are the ones that read past an end. */
#define TRY(change) do {						\
	struct running_checksum *r;					\
									\
	memcpy(&s, good + sizeof(struct csum_state_hdr), sizeof(s));	\
	change;								\
	memcpy(bad, good, len);						\
	memcpy(bad + sizeof(struct csum_state_hdr), &s, sizeof(s));	\
	r = running_checksum_restore(bad, len);				\
	taken[n++] = r != NULL;						\
	if (r)								\
		finish_running_checksum(r, NULL);			\
} while (0)
	TRY(s.bufferedSize = XXH3_INTERNALBUFFER_SIZE + 1);
	TRY(s.nbStripesSoFar = s.nbStripesPerBlock);
	TRY(s.nbStripesPerBlock++);
	TRY(s.secretLimit++);
	TRY(s.useSeed = !s.useSeed);
	TRY(s.seed++);
	/* The bounds themselves are states XXH3 gets into. */
	TRY((void)0);
	TRY(s.bufferedSize = XXH3_INTERNALBUFFER_SIZE);
	TRY(s.nbStripesSoFar = s.nbStripesPerBlock - 1);
#undef TRY
	mu_assert_int_eq(9, (int)n);
	for (unsigned int i = 0; i < n; i++)
		mu_check(taken[i] == (i >= 6));
}

/*
 * A buffer that cannot hold the state is refused and left alone. The caller is
 * the checkpoint writer, and a short buffer there would otherwise be a write
 * past whatever it had allocated.
 */
MU_TEST(test_running_checksum_save_refuses_a_short_buffer) {
	size_t len = running_checksum_state_size();
	_cleanup_(freep) unsigned char *buf = malloc(len);
	struct running_checksum *c = start_running_checksum();

	memset(buf, 0x5a, len);
	mu_check(running_checksum_save(c, buf, len - 1) != 0);
	for (size_t i = 0; i < len; i++)
		mu_check(buf[i] == 0x5a);	/* nothing was written */

	/* The control: one byte more and it is written in full. */
	mu_check(running_checksum_save(c, buf, len) == 0);
	mu_check(buf[0] != 0x5a || buf[1] != 0x5a);
	finish_running_checksum(c, NULL);
}

/*
 * A state is reused from extent to extent and from file to file (#413), and a
 * checkpoint saves it verbatim. Init must clear what the last use left in it:
 * a reset sets only the fields it uses, so the internal buffer's tail would
 * carry the previous bytes into the hashfile, and two checkpoints of the same
 * bytes would differ.
 */
MU_TEST(test_a_reused_running_checksum_saves_what_a_fresh_one_does) {
	size_t len = running_checksum_state_size();
	_cleanup_(freep) unsigned char *a = malloc(len);
	_cleanup_(freep) unsigned char *b = malloc(len);
	struct running_checksum used, fresh;
	unsigned char data[1000], want[DIGEST_LEN], got[DIGEST_LEN];

	for (unsigned int i = 0; i < sizeof(data); i++)
		data[i] = (unsigned char)(i * 11 + 3);

	/* Leftovers of another file's hash, buffer tail included. */
	memset(&used, 0xa5, sizeof(used));
	running_checksum_init(&used);
	add_to_running_checksum(&used, data, sizeof(data));
	running_checksum_digest(&used, got);

	running_checksum_init(&used);
	add_to_running_checksum(&used, data, 10);
	mu_check(running_checksum_save(&used, a, len) == 0);
	running_checksum_digest(&used, got);

	memset(&fresh, 0x5a, sizeof(fresh));
	running_checksum_init(&fresh);
	add_to_running_checksum(&fresh, data, 10);
	mu_check(running_checksum_save(&fresh, b, len) == 0);
	running_checksum_digest(&fresh, want);

	mu_check(memcmp(want, got, DIGEST_LEN) == 0);
	mu_check(memcmp(a, b, len) == 0);
}

/*
 * A hash interrupted anywhere, any number of times, resumes to the digest of
 * the whole: the splits include the ones that leave bytes in XXH3's buffer.
 */
MU_TEST(test_prop_checksum_resumes_at_any_split) {
	declare_prop(p, 2000);
	unsigned char data[4096];
	size_t blob_len = running_checksum_state_size();
	_cleanup_(freep) void *blob = malloc(blob_len);

	/* Filled once: this property is about *where* a hash was interrupted,
	 * not about content, and drawing 4 KiB per case cost ten times the
	 * hashing it was there to exercise. */
	prop_bytes(&p, data, sizeof(data));

	while (prop_next(&p)) {
		unsigned char whole[DIGEST_LEN], resumed[DIGEST_LEN];
		size_t len = (size_t)prop_below(&p, sizeof(data) + 1);
		unsigned int splits = (unsigned int)prop_below(&p, 4);
		struct running_checksum *c;
		size_t at = 0;

		c = start_running_checksum();
		add_to_running_checksum(c, data, len);
		finish_running_checksum(c, whole);

		c = start_running_checksum();
		for (unsigned int s = 0; s < splits; s++) {
			/* Biased to the offsets that are awkward for a
			 * buffered hash: nothing yet, one byte, and either
			 * side of XXH3's 256-byte block. */
			size_t next;

			switch (prop_below(&p, 4)) {
			case 0: next = at; break;
			case 1: next = at + 1; break;
			case 2: next = (at + 256) & ~(size_t)255; break;
			default: next = (size_t)prop_range(&p, at, len); break;
			}
			if (next > len)
				next = len;
			add_to_running_checksum(c, data + at, next - at);
			at = next;

			prop_check(&p, running_checksum_save(c, blob, blob_len) == 0);
			finish_running_checksum(c, NULL);
			c = running_checksum_restore(blob, blob_len);
			prop_check(&p, c != NULL);
		}
		add_to_running_checksum(c, data + at, len - at);
		finish_running_checksum(c, resumed);

		prop_check(&p, memcmp(whole, resumed, DIGEST_LEN) == 0);
	}
}

/*
 * A checkpoint this binary cannot vouch for has to be refused rather than
 * reinterpreted: restoring a state a different xxhash wrote yields a digest of
 * bytes that never existed, and nothing downstream could tell that from a file
 * with no duplicate. Every bit of the header is part of that promise, so every
 * bit is flipped.
 */
MU_TEST(test_prop_checksum_refuses_any_damaged_header) {
	declare_prop(p, 4000);
	size_t blob_len = running_checksum_state_size();
	size_t hdr_len = sizeof(struct csum_state_hdr);
	_cleanup_(freep) unsigned char *blob = malloc(blob_len);

	while (prop_next(&p)) {
		struct running_checksum *c = start_running_checksum();
		size_t byte = (size_t)prop_below(&p, hdr_len);
		unsigned char bit = (unsigned char)(1u << prop_below(&p, 8));
		unsigned char fed[] = "some bytes";

		add_to_running_checksum(c, fed, sizeof(fed));
		prop_check(&p, running_checksum_save(c, blob, blob_len) == 0);
		finish_running_checksum(c, NULL);

		/* The control: untouched, this one has to be accepted, or the
		 * assertion below would hold for a blob that was never valid. */
		c = running_checksum_restore(blob, blob_len);
		prop_check(&p, c != NULL);
		finish_running_checksum(c, NULL);

		blob[byte] ^= bit;
		prop_check(&p, running_checksum_restore(blob, blob_len) == NULL);
		blob[byte] ^= bit;

		/* A length that is not exactly right is refused too - a short
		 * read of a checkpoint row must not be reinterpreted. */
		prop_check(&p, running_checksum_restore(blob, blob_len - 1) == NULL);
		prop_check(&p, running_checksum_restore(blob, blob_len + 1) == NULL);
	}
}

/* The short id the -v dedupe lines and the dupes table print. */
MU_TEST(test_digest_to_hex) {
	unsigned char d[DIGEST_LEN] = { 0x00, 0x0f, 0xa5, 0xff, 0x12 };
	char out[2 * DIGEST_LEN + 1];

	memset(out, 'x', sizeof(out));
	digest_to_hex(out, d, DIGEST_SHORT_LEN);
	mu_check(strcmp(out, "000fa5ff") == 0);
	digest_to_hex(out, d, 0);
	mu_check(out[0] == '\0');
	digest_to_hex(out, d, DIGEST_LEN);
	mu_check(strcmp(out, "000fa5ff12" "0000000000000000000000") == 0);
}
