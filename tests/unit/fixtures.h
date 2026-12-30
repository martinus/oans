/*
 * Fixture builders shared by more than one subject.
 *
 * A helper earns a place here by being wanted by more than one test file;
 * anything a single subject uses lives beside that subject instead. The order
 * is the order they were written in, which is what keeps each one declared
 * before whatever uses it.
 *
 * `[[maybe_unused]] static` because each translation unit that includes this
 * gets its own copy of the ones it calls: without it a TU using half of them
 * reports the other half under -Wunused-function, which -Werror then turns
 * into a broken build. Same spelling src/memstats.h uses for the same reason.
 */

#ifndef OANS_TEST_FIXTURES_H
#define OANS_TEST_FIXTURES_H

#include <ftw.h>


struct fm_rec { uint64_t log, phys, len; uint32_t flags; };

[[maybe_unused]] static struct fiemap *mkmap(const struct fm_rec *recs, unsigned int n)
{
	struct fiemap *fm = calloc(1, sizeof(*fm) +
				   n * sizeof(struct fiemap_extent));

	fm->fm_mapped_extents = n;
	for (unsigned int i = 0; i < n; i++) {
		fm->fm_extents[i].fe_logical = recs[i].log;
		fm->fm_extents[i].fe_physical = recs[i].phys;
		fm->fm_extents[i].fe_length = recs[i].len;
		fm->fm_extents[i].fe_flags = recs[i].flags;
	}
	return fm;
}

[[maybe_unused]] static bool share(const struct fm_rec *ra, unsigned int na, uint64_t off_a,
		  const struct fm_rec *rb, unsigned int nb, uint64_t off_b,
		  uint64_t len)
{
	struct fiemap *a = mkmap(ra, na), *b = mkmap(rb, nb);
	bool shared = fiemap_maps_share(a, off_a, b, off_b, len);

	free(a);
	free(b);
	return shared;
}

/*
 * fiemap_maps_share() decides whether deduping one range against another would
 * be a no-op. It has to answer "yes" for storage that is genuinely shared but
 * described with different record boundaries, or the same file is resubmitted
 * to the kernel on every run (#186) - and "no" whenever it cannot prove it.
 */
/* Same records, same size -> same key; anything that changes the bytes doesn't. */
[[maybe_unused]] static bool key_of_version(const struct fm_rec *recs, unsigned int n,
		   uint64_t size, struct file_version v, unsigned char *out)
{
	struct fiemap *fm = mkmap(recs, n);
	bool ok = fiemap_layout_key(fm, size, &v, out);

	free(fm);
	return ok;
}

/* On a filesystem that knows no birth time, so of no known version. */
[[maybe_unused]] static bool key_of(const struct fm_rec *recs, unsigned int n, uint64_t size,
		   unsigned char *out)
{
	return key_of_version(recs, n, size, (struct file_version){
			      .ino = 257, .ctime = 7 }, out);
}

[[maybe_unused]] static bool near(double got, double want, double eps)
{
	double e = got - want;
	return e < eps && e > -eps;
}

/*
 * A fresh in-memory hashfile: `dbfile_open_handle(NULL)`, the path a run
 * without `--hashfile` takes, so it is no test-only seam.
 *
 * Nothing is cleared, because there is nothing to clear: a shared-cache
 * in-memory database exists only while a connection is open, so the moment the
 * last handle closes SQLite frees it, tables and all. Callers take the handle
 * with `_cleanup_(dbfile_close_cleanup)`, which keeps that true when an
 * assertion fails partway: `mu_check()` expands to a bare `return`, so a
 * hand-written close is skipped exactly when a test goes red. A shared handle
 * with a `delete from` list would go stale the first time the schema grows a
 * table.
 *
 * Costs one schema build and 30 prepared statements per test, measured at
 * 1.6 ms: 5% of the suite and 0.07% of the mutation tool's hang timeout. A
 * shared handle would buy about 13 ms back.
 */
[[maybe_unused]] static struct dbhandle *memdb(void)
{
	struct dbhandle *db = dbfile_open_handle(NULL);

	if (!db)
		abort();	/* the test cannot run at all, not a finding */
	return db;
}

/*
 * A statement whose only job is to set the fixture up. It aborts rather than
 * mu_check()s: a mistyped column name makes sqlite3_exec() a no-op, and a
 * fixture that quietly did nothing is a test that quietly proves nothing -
 * which is how the wrong-length-blob case below first passed against a column
 * that does not exist.
 */
[[maybe_unused]] static void exec(struct dbhandle *db, const char *sql)
{
	char *err = NULL;

	if (sqlite3_exec(db->db, sql, NULL, NULL, &err) != SQLITE_OK)
		abort();
	sqlite3_free(err);
}

/*
 * An authorizer that fails the queries calling the SQL function `arg`. "min" is
 * dbfile_next_dedupe_seq()'s and "max" dbfile_max_dedupe_seq()'s: setting one
 * has SQLite prepare the open's statements again at their next step.
 */
[[maybe_unused]] static int deny_function(void *arg, int action, const char *a,
					  const char *fn, const char *c,
					  const char *d)
{
	(void)a, (void)c, (void)d;
	return action == SQLITE_FUNCTION && !strcmp(fn, arg) ? SQLITE_DENY
							     : SQLITE_OK;
}

/*
 * Make this connection refuse writes.
 *
 * src/dbfile_*.c have 82 `perror_sqlite` + `goto out` pairs and no unit test
 * could reach one: they guard a bind or a step failing, which a healthy
 * in-memory database never does. That was triaged as "the next honest move is a
 * fault-injection seam" - and the seam turns out to be sqlite's own, needing
 * no change to the product at all.
 *
 * `query_only` is a *connection* setting, so poisoning one handle leaves the
 * shared in-memory database every other test uses untouched. Writes then fail
 * at step with SQLITE_READONLY, which is exactly the shape those pairs handle.
 *
 * What this pins is the invariant that matters for a cache nothing downstream
 * validates: a write that failed must be *reported*, not swallowed into a run
 * that exits 0 and looks like a correct one.
 */
[[maybe_unused]] static void db_refuse_writes(struct dbhandle *db)
{
	exec(db, "PRAGMA query_only = ON");
}

static int abort_query_cb(void *unused [[maybe_unused]])
{
	return 1;			/* non-zero: abort the running statement */
}

/*
 * Make the next query on this connection fail partway, after roughly `ops`
 * VDBE instructions.
 *
 * `PRAGMA query_only` only refuses writes, so it cannot reach a *loader's*
 * error path. A progress handler answering non-zero makes sqlite3_step()
 * return SQLITE_INTERRUPT instead, which is the one way to fail a SELECT from
 * outside without dropping a table - and every memdb() handle shares one
 * in-memory database, so a schema change here would break whichever tests run
 * after this one. The handler is per-connection, so it stays inside the test.
 *
 * `ops` is the whole point rather than a detail: it decides whether the
 * failure lands before any row was read or after several, and a loader that
 * accumulates into a growing buffer is only interesting in the second case.
 * Too small and the statement dies before it returns anything, which is a
 * vacuous test that no assertion can tell apart from a good one - so a test
 * relying on this must be checked by putting the bug back.
 */
[[maybe_unused]] static void db_abort_queries_after(struct dbhandle *db, int ops)
{
	sqlite3_progress_handler(db->db, ops, abort_query_cb, NULL);
}

[[maybe_unused]] static void db_allow_queries(struct dbhandle *db)
{
	sqlite3_progress_handler(db->db, 0, NULL, NULL);
}

static int abort_nth_cb(void *left)
{
	int *n = left;

	return *n > 0 && --*n == 0;
}

/* Aborts the statement running at the `*left`th step from here, and none after
 * it. The test counts on until *left stays above 0: then nothing was aborted. */
[[maybe_unused]] static void db_abort_nth_step(struct dbhandle *db, int *left)
{
	sqlite3_progress_handler(db->db, 1, abort_nth_cb, left);
}

/* The place of an unfinished whole-file pass; the digest is `digest` in each
 * byte. */
[[maybe_unused]] static struct dbfile_unfinished place_of(unsigned int hi, int digest,
							  uint64_t size)
{
	struct dbfile_unfinished u = { .hi = hi, .last.size = size };

	memset(u.last.digest, digest, sizeof(u.last.digest));
	return u;
}

[[maybe_unused]] static bool same_place(const struct dbfile_unfinished *a,
					const struct dbfile_unfinished *b)
{
	return a->hi == b->hi && file_group_key_eq(&a->last, &b->last);
}

/*
 * Row count for the tables no shipped API reports. `files`, `blocks` and
 * `extents` deliberately go through dbfile_get_stats() instead - that is what
 * `--stats` and `--json` print, so asserting through it covers the production
 * counters as well as the tables.
 */
[[maybe_unused]] static uint64_t rows(struct dbhandle *db, const char *table)
{
	char sql[64];

	snprintf(sql, sizeof(sql), "select count(*) from %s", table);
	return dbfile_query_u64(db->db, sql);
}

[[maybe_unused]] static void digest_of(unsigned char *out, unsigned int n)
{
	for (unsigned int i = 0; i < DIGEST_LEN; i++)
		out[i] = (unsigned char)(n * 7 + i * 31);
}
/* The one row builder. Everything below adds columns to it rather than
 * repeating the build - two near-identical copies differing by an inert line
 * is what this replaced. */
[[maybe_unused]] static int64_t put_row(struct dbhandle *db, const char *name, uint64_t ino,
		       uint64_t subvol, uint64_t size, unsigned int seq)
{
	_cleanup_(file_cleanup) struct file f = {0};
	int64_t id;

	if (file_set_filename(&f, name))
		abort();
	f.ino = ino;
	f.subvol = subvol;
	f.size = size;
	f.mtime = 1000;
	f.dedupe_seq = seq;
	id = dbfile_store_file_info(db, &f);
	if (id <= 0)
		abort();
	return id;
}
[[maybe_unused]] static int64_t put_unscanned_file(struct dbhandle *db, const char *name,
				  uint64_t ino, uint64_t subvol)
{
	return put_row(db, name, ino, subvol, 4096, 1);
}

/* ... and the same row finished, the way a completed hash leaves it. */
[[maybe_unused]] static int64_t put_file(struct dbhandle *db, const char *name, uint64_t ino,
			uint64_t subvol)
{
	int64_t id = put_unscanned_file(db, name, ino, subvol);
	unsigned char digest[DIGEST_LEN];

	digest_of(digest, (unsigned int)ino);
	if (dbfile_update_scanned_file(db, id, digest, 0, 1))
		abort();
	return id;
}

/* Build the map, ask, free - the shape share() and key_of() above have. */
[[maybe_unused]] static int layout_matches(struct dbhandle *db, int64_t fileid,
			  const struct fm_rec *recs, unsigned int n)
{
	struct fiemap *fm = mkmap(recs, n);
	int ret = dbfile_layout_matches(db, fileid, fm);

	free(fm);
	return ret;
}

/*
 * `files` is unique on the *pair* (ino, subvol), and both halves matter: a
 * subvolume id and an inode number are each 64 bits and two different files can
 * share either one alone. Conflating them is the same trap seen_inode() has, so
 * it is pinned here as a property of the schema.
 *
 * What this deliberately does *not* assert is that a second link destroys the
 * first row. That is true today - storing one is an INSERT OR REPLACE - but it
 * is the hazard, not the contract: the protection is the scan's in-memory
 * seen-inode set (scan_seen.c), pinned end-to-end by tests/integration/test_hardlinks.py.
 * A test demanding the destructive behaviour would go red on the day someone
 * makes the write safe, and read as a regression while the tests that actually
 * guard it stayed green. If that day comes, delete this comment rather than
 * repairing anything.
 */
#define PROP_BLOCK	4096

/*
 * A plausible extent layout: ascending, block-aligned, sometimes with a hole
 * before a record, addresses drawn from a small pool so that two layouts
 * genuinely collide rather than never doing so. NO_PHYS records appear about
 * one map in eight, because "cannot prove it" is a case with its own rules and
 * a generator that never produced one would leave them to the fixed tests.
 */
[[maybe_unused]] static int64_t prop_donor(struct dbhandle *db, struct prop *p)
{
	char name[64];

	snprintf(name, sizeof(name), "/snap/%u", p->iteration);
	return put_file(db, name, 100000 + p->iteration, 1);
}

/* The fiemap records, as the rows a scan would have stored for them. */
#define PROP_FILES	4
#define PROP_BLOCKS	24

/*
 * Offsets and extent lengths use their own constant rather than the global
 * `blocksize`, which an earlier test sets to 100 and never restores. Nothing
 * here depends on the value, only on it being fixed.
 */
#define PROP_LEN	4096

/* Takes the fileid it will actually have: the tests look filerecs up by id,
 * so a helper that invented its own numbering had to be bypassed by the one
 * property that chooses ids. */
[[maybe_unused]] static struct filerec *mkfilerec(int64_t fileid)
{
	char name[64];
	struct filerec *f;

	snprintf(name, sizeof(name), "/tree/f%lld", (long long)fileid);
	f = filerec_new(name, fileid, PROP_LEN * (uint64_t)fileid);
	if (!f)
		abort();
	return f;
}

[[maybe_unused]] static void prop_shuffle_u64(struct prop *p, uint64_t *a, unsigned int n)
{
	for (unsigned int i = n; i > 1; i--) {
		unsigned int j = (unsigned int)prop_below(p, i);
		uint64_t t = a[i - 1];

		a[i - 1] = a[j];
		a[j] = t;
	}
}

[[maybe_unused]] static int64_t put_dupe(struct dbhandle *db, const char *name, uint64_t ino,
			unsigned int dg, uint64_t size, unsigned int seq,
			unsigned int flags, unsigned int nr_extents)
{
	int64_t id = put_row(db, name, ino, 1, size, seq);
	unsigned char digest[DIGEST_LEN];

	digest_of(digest, dg);
	if (dbfile_update_scanned_file(db, id, digest, flags, nr_extents))
		abort();
	return id;
}

/*
 * The sole group in a results tree. abort()s rather than returning NULL when
 * there is not exactly one: that means the fixture is broken, and a test that
 * quietly took the first of two groups would pass while the loader split them.
 */
[[maybe_unused]] static struct dupe_extents *only_group(struct results_tree *res)
{
	if (res->num_dupes != 1 || RB_EMPTY_ROOT(&res->root))
		abort();
	return rb_entry(rb_first(&res->root), struct dupe_extents, de_node);
}

/*
 * The group's dedupe target: the loader orders it first, and
 * dedupe_extent_list() always dedupes against list_first_entry().
 *
 * abort()s on an empty member list, because list_first_entry() on one returns
 * a pointer derived from the list head rather than NULL - so a NULL check at
 * the call site would pass while dereferencing nothing.
 */
#define FM_CHUNK	(256 * 1024)

/* A real file to map. fd is -1 when this filesystem has no FIEMAP, which the
 * callers treat as a skip rather than as a failure. */
struct fm_file {
	int fd;
	char path[PATH_MAX];
	uint64_t size;
};

/*
 * Where a test puts a real file: the integration suite's scratch, so both
 * suites run on the same filesystem - DUPEREMOVE_TEST_DIR, else .itest-scratch
 * in the repo (`./test` runs from there). Not /tmp: it is tmpfs on most
 * distributions, which has no FIEMAP, so every test that needs one skipped
 * and the suite still went green.
 */
[[maybe_unused]] static const char *test_scratch_dir(void)
{
	const char *dir = getenv("DUPEREMOVE_TEST_DIR");

	if (dir && *dir)
		return dir;
	if (mkdir(".itest-scratch", 0777) < 0 && errno != EEXIST)
		abort();
	return ".itest-scratch";
}

[[maybe_unused]] static struct fm_file fm_open(const char *name, unsigned int chunks, bool sparse)
{
	struct fm_file f = { .fd = -1 };
	_cleanup_(freep) char *buf = malloc(FM_CHUNK);
	struct fiemap probe = { .fm_length = ~0ULL };
	int fd;

	if (!buf)
		abort();
	memset(buf, 0xa5, FM_CHUNK);
	if ((size_t)snprintf(f.path, sizeof(f.path), "%s/oans-fiemap-XXXXXX",
			     test_scratch_dir()) >= sizeof(f.path))
		abort();
	fd = mkstemp(f.path);
	if (fd < 0)
		abort();

	/* Ask before relying on it. tmpfs answers EOPNOTSUPP here, and a bare
	 * assertion failure would say nothing about why. */
	if (ioctl(fd, FS_IOC_FIEMAP, &probe) < 0 &&
	    (errno == EOPNOTSUPP || errno == ENOTTY)) {
		printf("\n[fiemap] skipping %s: %s has no FIEMAP\n", name, f.path);
		close(fd);
		unlink(f.path);
		f.path[0] = '\0';
		return f;			/* fd stays -1 */
	}

	for (unsigned int i = 0; i < chunks; i++) {
		/* A gap of one chunk between each, so a sparse file really has
		 * holes rather than a filesystem's idea of a contiguous run. */
		off_t at = (off_t)i * FM_CHUNK * (sparse ? 2 : 1);

		if (pwrite(fd, buf, FM_CHUNK, at) != FM_CHUNK) {
			unlink(f.path);
			abort();
		}
		f.size = (uint64_t)at + FM_CHUNK;
	}
	/*
	 * Punch the gaps rather than assuming a skipped write leaves one. XFS
	 * reserves post-EOF blocks on a buffered extending write - for a file
	 * this size, about the size of the gap - and reports the reservation as
	 * a DELALLOC record, so the "hole" would come back mapped. Truncating
	 * to the written size drops anything left past the end.
	 */
	if (sparse) {
		for (unsigned int i = 1; i < chunks; i++)
			(void)fallocate(fd, FALLOC_FL_PUNCH_HOLE |
					FALLOC_FL_KEEP_SIZE,
					(off_t)(2 * i - 1) * FM_CHUNK, FM_CHUNK);
	}
	if (ftruncate(fd, (off_t)f.size)) {
		unlink(f.path);
		abort();
	}
	/* Without this the data can still be in delalloc, where fiemap reports
	 * it with no stable physical address - or not at all. */
	if (fsync(fd)) {
		unlink(f.path);
		abort();
	}
	f.fd = fd;
	return f;
}

/*
 * The count pass and the mapping pass agree with each other and with the file.
 *
 * do_fiemap() is two ioctls - count, then map that many - so the interesting
 * failure is them disagreeing: a map sized from a stale count either truncates
 * the extent list or leaves uninitialised records at the end, and every caller
 * walks fm_mapped_extents believing it.
 */

/*
 * Run body(arg) in a forked child and say how it ended: it returned
 * (CHILD_EXITED), it died of SIGABRT having written `needle` (NULL: anything)
 * to stdout or stderr (CHILD_ABORTED), or anything else (CHILD_OTHER: another
 * signal, an abort without the needle, a hang the alarm ended). An ownership
 * check (src/ownership.h) names its rule on stderr before abort_at(); stdout
 * is made unbuffered so abort_at()'s own "ERROR: file:line" line is kept too.
 * A test asserts both sides: the broken call aborts naming its rule, and the
 * same body with the call made legal exits, so the abort is that check's.
 * The first 8191 bytes of the child's output are kept and searched; the rest
 * is read and dropped, so a chatty child cannot block on a full pipe.
 *
 * The child must start no thread: ThreadSanitizer kills a child of a
 * multithreaded parent that does (die_after_fork), and the suite's parent has
 * GLib's idle pool threads. A check about "another thread" plants that
 * thread's id instead (registry_owner, test_filerec.c). Under ASAN and LSAN
 * the child's abort() skips the leak check, as _exit() does.
 *
 * Under valgrind (the CI leg runs ./test in it) the child runs under memcheck
 * too, whose leak check at the child's exit finds what the child inherited and
 * cannot reach: the blocks of the parent's GLib pool threads, which the child
 * does not have, and environment strings. A clean _exit(0) then becomes
 * --error-exitcode, 42, so every legal run read as CHILD_OTHER. An abort still
 * ends in SIGABRT there (memcheck reports the leaks and dies of the signal).
 * So under valgrind a returned body writes IN_CHILD_RETURNED and kills itself:
 * memcheck still prints its leak report, then dies of the SIGKILL, and the
 * parent takes SIGKILL with that line as CHILD_EXITED. Memcheck's findings in
 * a child stay in its log, without failing the run; the ASAN leg runs the
 * same bodies with its leak check on.
 */
enum child_end { CHILD_EXITED, CHILD_ABORTED, CHILD_OTHER };

#define IN_CHILD_RETURNED	"\n[in_child: the body returned]\n"

/* Whether this process runs under valgrind (the CI leg runs ./test in it). */
[[maybe_unused]] static bool under_valgrind(void)
{
	const char *preload = getenv("LD_PRELOAD");

	return preload && strstr(preload, "vgpreload");
}


[[maybe_unused]] static enum child_end in_child(void (*body)(void *),
						void *arg, const char *needle)
{
	char out[8192], scratch[512];
	size_t len = 0;
	int pipefd[2], status;
	pid_t pid;
	ssize_t n;
	bool vg = under_valgrind();

	if (pipe(pipefd))
		return CHILD_OTHER;
	fflush(NULL);
	pid = fork();
	if (pid < 0)
		return CHILD_OTHER;
	if (pid == 0) {
		close(pipefd[0]);
		prctl(PR_SET_DUMPABLE, 0);	/* no core file */
		/* nor valgrind's vgcore.<pid>, which ignores the above */
		setrlimit(RLIMIT_CORE, &(struct rlimit){ 0, 0 });
		dup2(pipefd[1], STDOUT_FILENO);
		dup2(pipefd[1], STDERR_FILENO);
		setvbuf(stdout, NULL, _IONBF, 0);
		log_set_sink(NULL);
		alarm(10);
		body(arg);
		if (vg) {
			fputs(IN_CHILD_RETURNED, stdout);	/* unbuffered */
			raise(SIGKILL);
		}
		_exit(0);
	}
	close(pipefd[1]);
	for (;;) {
		bool full = len == sizeof(out) - 1;

		n = read(pipefd[0], full ? scratch : out + len,
			 full ? sizeof(scratch) : sizeof(out) - 1 - len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (!full)
			len += (size_t)n;
	}
	out[len] = '\0';
	close(pipefd[0]);
	while ((n = waitpid(pid, &status, 0)) < 0 && errno == EINTR)
		;
	if (n != pid)
		return CHILD_OTHER;
	if (vg ? WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL &&
		 strstr(out, IN_CHILD_RETURNED) :
		 WIFEXITED(status) && WEXITSTATUS(status) == 0)
		return CHILD_EXITED;
	if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT &&
	    (!needle || strstr(out, needle)))
		return CHILD_ABORTED;
	if (WIFEXITED(status))
		printf("\nchild exited with %d", WEXITSTATUS(status));
	else if (WIFSIGNALED(status))
		printf("\nchild died of signal %d", WTERMSIG(status));
	else
		printf("\nchild ended with status %#x", status);
	printf("%s%s%s, its output:\n%s\n", vg ? " under valgrind" : "",
	       needle ? ", expected text: " : "", needle ? needle : "", out);
	return CHILD_OTHER;
}

/*
 * Capture what a call prints, at the file descriptors: printf(), the log.h
 * macros (the suite installs no sink, so they print straight to the stream)
 * and every other write alike. Decide between capture_start() and
 * capture_stop() and assert after: minunit prints its verdicts on stdout.
 */
struct capture {
	FILE	*out, *err;
	int	saved_out, saved_err;
};

[[maybe_unused]] static void capture_start(struct capture *c)
{
	c->out = tmpfile();
	c->err = tmpfile();
	if (!c->out || !c->err)
		abort();
	fflush(stdout);
	fflush(stderr);
	c->saved_out = dup(STDOUT_FILENO);
	c->saved_err = dup(STDERR_FILENO);
	if (c->saved_out < 0 || c->saved_err < 0 ||
	    dup2(fileno(c->out), STDOUT_FILENO) < 0 ||
	    dup2(fileno(c->err), STDERR_FILENO) < 0)
		abort();
}

[[maybe_unused]] static char *capture_slurp(FILE *f)
{
	long len;
	char *buf;

	if (fseek(f, 0, SEEK_END) || (len = ftell(f)) < 0)
		abort();
	rewind(f);
	buf = g_malloc((size_t)len + 1);
	if (fread(buf, 1, (size_t)len, f) != (size_t)len)
		abort();
	buf[len] = '\0';
	fclose(f);
	return buf;
}

/* What was printed since capture_start(); g_free() both. */
[[maybe_unused]] static void capture_stop(struct capture *c, char **out,
					  char **err)
{
	fflush(stdout);
	fflush(stderr);
	if (dup2(c->saved_out, STDOUT_FILENO) < 0 ||
	    dup2(c->saved_err, STDERR_FILENO) < 0)
		abort();
	close(c->saved_out);
	close(c->saved_err);
	*out = capture_slurp(c->out);
	*err = capture_slurp(c->err);
}

/*
 * A fresh, empty directory under test_scratch_dir() for a test's hashfiles
 * and files, into `dir` (PATH_MAX). scratch_remove() takes it and everything
 * in it away again.
 */
[[maybe_unused]] static void scratch_make(char *dir, const char *tag)
{
	char tmpl[PATH_MAX];

	if ((size_t)snprintf(tmpl, sizeof(tmpl), "%s/oans-%s-XXXXXX",
			     test_scratch_dir(), tag) >= sizeof(tmpl) ||
	    !mkdtemp(tmpl) || !realpath(tmpl, dir))
		abort();
}

[[maybe_unused]] static int scratch_remove_one(const char *path,
			      const struct stat *sb [[maybe_unused]],
			      int flag [[maybe_unused]],
			      struct FTW *ftw [[maybe_unused]])
{
	return remove(path);
}

[[maybe_unused]] static void scratch_remove(const char *dir)
{
	if (nftw(dir, scratch_remove_one, 16, FTW_DEPTH | FTW_PHYS))
		abort();
}

/* Create `name` in `dir` with `len` bytes of `fill`; its path into `path`. */
[[maybe_unused]] static void scratch_file(const char *dir, const char *name,
					  size_t len, int fill, char *path)
{
	char *buf = g_malloc(len ? len : 1);
	int fd;

	memset(buf, fill, len);
	if ((size_t)snprintf(path, PATH_MAX, "%s/%s", dir, name) >= PATH_MAX)
		abort();
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write(fd, buf, len) != (ssize_t)len || close(fd))
		abort();
	g_free(buf);
}

/*
 * A test that starts threads which could wait on each other forever (walkers,
 * a consumer) runs under an alarm: a healthy one takes milliseconds, even
 * under a sanitizer or valgrind. Below the mutation tool's own timeout (20 s at
 * least), so a hung mutant is scored as a failed test that names itself, not
 * as `hang`. And short: every hung mutant waits it out, and at 10 s the walk's
 * bug file's hangs were the longest jobs of a whole mutation replay.
 *
 * Check nothing between hang_guard() and hang_unguard(): a failed check
 * returns with the alarm armed, and it ends the run in whichever test is
 * running three seconds later (under valgrind, test_file_scan.c's did).
 */
#define HANG_ALARM_SECONDS	3

static const char *hang_running;

[[maybe_unused]] static void hang_hung(int sig)
{
	static const char msg[] = " failed:\n\tit did not finish within the alarm\n";

	(void)sig;
	/* "<test> failed:" on its own line is what the mutation harness reads. */
	if (write(STDOUT_FILENO, "\n", 1) < 0 ||
	    write(STDOUT_FILENO, hang_running, strlen(hang_running)) < 0 ||
	    write(STDOUT_FILENO, msg, sizeof(msg) - 1) < 0)
		_exit(3);
	_exit(1);
}

[[maybe_unused]] static void hang_guard(const char *test)
{
	hang_running = test;
	signal(SIGALRM, hang_hung);
	alarm(HANG_ALARM_SECONDS);
}

[[maybe_unused]] static void hang_unguard(void)
{
	alarm(0);
	signal(SIGALRM, SIG_DFL);
}

/*
 * The model's in-memory state under cleanup handlers, so a failed check, which
 * returns from the test, still tears it down (#423). A hash tree left holding
 * blocks made the next free_all_filerecs() abort the run on L4; a filerec left
 * registered meets the next test's of the same id.
 *
 *	FILERECS_FREED_ON_RETURN;
 *	_cleanup_(free_hash_tree) struct hash_tree tree = {0};
 *
 * The guard comes first: cleanups run in reverse order, so the trees, which
 * point into the filerecs, go before them. free_hash_tree() and
 * free_results_tree() are handlers as they are, safe on a zeroed or emptied
 * tree, so a test may still call them itself.
 */
[[maybe_unused]] static void
filerecs_free_on_return(void *guard [[maybe_unused]])
{
	free_all_filerecs();
}

#define FILERECS_FREED_ON_RETURN					\
	__attribute__((unused, cleanup(filerecs_free_on_return)))	\
	char filerecs_guard_ = 0

#endif /* OANS_TEST_FIXTURES_H */
