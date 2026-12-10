"""Command-line edge cases that exited quietly or wrote what nobody asked for.

Each of these came out of a source audit: a mode run with nothing to act on
that said nothing and exited 0, a typo in the hashfile path that left an empty
hashfile behind, a value outside what the code is built for that was
accepted, and --json output that a JSON parser rejects.
"""

import json
import os
import re
import subprocess

from harness import DUPEREMOVE, DuperemoveTest, skip_without_hooks


class CliEdgeCaseTest(DuperemoveTest):
    def _run(self, *args, cwd=None, stdin=None, env=None):
        return subprocess.run([DUPEREMOVE, *args], cwd=cwd, input=stdin,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, env=env)

    def _pools(self, *args, operands=None):
        """The walker and csum pool sizes a scan reports with
        DUPEREMOVE_SCAN_STATS, and the counts its -v Storage line names."""
        env = dict(os.environ, DUPEREMOVE_SCAN_STATS="1")
        if operands is None:
            operands = [self._tree()]
        proc = self._run("-rv", "--hashfile", self.hf, *args, *operands,
                         env=env)
        self.assertEqual(0, proc.returncode, proc.stdout + proc.stderr)

        def stat(prefix):
            lines = [ln for ln in proc.stderr.splitlines()
                     if ln.startswith(prefix)]
            self.assertEqual(1, len(lines), proc.stderr)
            return int(lines[0][len(prefix):].split()[0])

        storage = [ln for ln in proc.stdout.splitlines()
                   if ln.startswith("Storage:")]
        self.assertEqual(1, len(storage), proc.stdout)
        named = re.search(r"; threads: walk (\d+), hash (\d+), "
                          r"dedupe (\d+), search (\d+)$", storage[0])
        self.assertIsNotNone(named, storage[0])
        return {"walk": stat("scan-stats: walk walkers="),
                "hash": stat("scan-stats: csum-queue workers="),
                "named": dict(zip(("walk", "hash", "dedupe", "search"),
                                  map(int, named.groups())))}

    def _tree(self):
        self.mkrand("tree/a.bin", 50000)
        self.sync()
        return self.path("tree")

    def test_remove_with_no_paths_is_an_error(self):
        """-R with nothing to remove did nothing and exited 0."""
        self.dm("-r", self._tree())
        self.assertDmOk()
        self.dm("-R")
        self.assertEqual(1, self.rc, self.out)
        self.assertIn("-R takes the paths", self.out)

    def test_maintenance_on_a_missing_hashfile_creates_nothing(self):
        """Opening a hashfile creates it, so a typo left an empty one behind:
        the same trap #284 closed for the bare replay."""
        typo = os.path.join(self.work, "typo.db")
        for args in (("-R", self.path("x")), ("--prune-block-hashes",)):
            self.dm(*args, "--hashfile", typo, hashfile=False)
            self.assertFalse(os.path.exists(typo), f"{args} created it")
            self.assertEqual(1, self.rc, f"{args}: {self.out}")
            self.assertIn("there is no hashfile", self.out)

    def test_the_block_size_must_be_a_multiple_of_4k(self):
        """5000 was accepted, and a block that straddles filesystem blocks
        can never be deduplicated whole."""
        tree = self._tree()
        for bs in ("5000", "6K", "1028K"):
            self.dm("-r", "-b", bs, tree)
            self.assertEqual(1, self.rc, f"-b {bs}: {self.out}")
            self.assertIn("multiple of 4K", self.out)
        for bs in ("4K", "96K", "1M"):
            self.dm("-r", "-b", bs, tree)
            self.assertDmOk(f"-b {bs}")

    def test_question_mark_is_a_usage_error_that_says_so(self):
        """-? was in the getopt string but fell into the error branch, so it
        exited 1 having printed nothing at all."""
        proc = self._run("-?")
        self.assertEqual(1, proc.returncode)
        self.assertIn("--help", proc.stderr)
        self.assertEqual("", proc.stdout)

    def test_the_pools_get_the_counts_the_storage_line_names(self):
        """Without a thread option each pool has its own default, which the
        -v Storage line names; the harness's fixed --io-threads=4 hides a pool
        sized from another pool's count."""
        p = self._pools()
        self.assertEqual(p["named"]["hash"], p["hash"], p)
        self.assertEqual(p["named"]["walk"], p["walk"], p)

    CONSUMER = re.compile(
        r"^scan-stats: consumer files=(?P<files>\d+) loop=(?P<loop>[\d.]+)s"
        r" walk-wait=(?P<walk>[\d.]+)s \((?P<empty>\d+) empty\)"
        r" describe=(?P<describe>[\d.]+)s row-write=(?P<row>[\d.]+)s"
        r" \((?P<rows>\d+) rows in (?P<batches>\d+) batches,"
        r" lock-wait=(?P<row_wait>[\d.]+)s, contended (?P<row_cont>\d+)"
        r" of (?P<row_acq>\d+)\) handoff=(?P<handoff>[\d.]+)s;"
        r" write-lock acquisitions=(?P<acq>\d+) contended=(?P<cont>\d+)"
        r" lock-wait=(?P<wait>[\d.]+)s, others acquisitions=(?P<o_acq>\d+)"
        r" contended=(?P<o_cont>\d+) lock-wait=(?P<o_wait>[\d.]+)s$")

    TOTALS = re.compile(r"^scan-stats: csum-queue .*; write-lock"
                        r" acquisitions=(\d+) contended=(\d+) ")
    LOOKUPS = re.compile(
        r"^scan-stats: lookups walkers=(?P<w_lookups>\d+)"
        r" \((?P<w_rows>\d+) rows, (?P<w_opens>\d+) subvol-opens,"
        r" (?P<w_snaps>\d+) snapshots, (?P<w_time>[\d.]+)s\)"
        r" consumer=(?P<c_lookups>\d+); flushes=(?P<flushes>\d+)"
        r" \((?P<late>\d+) late, wait=(?P<flush_wait>[\d.]+)s\)$")

    def _consumer(self, tree):
        """The consumer's DUPEREMOVE_SCAN_STATS line of a scan of `tree`,
        with the process-wide lock totals of the csum-queue line as
        `total_acq` and `total_cont`."""
        env = dict(os.environ, DUPEREMOVE_SCAN_STATS="1")
        proc = self._run("-rq", "--hashfile", self.hf, tree, env=env)
        self.assertEqual(0, proc.returncode, proc.stdout + proc.stderr)
        err = proc.stderr.splitlines()
        lines = [m for m in map(self.CONSUMER.match, err) if m]
        totals = [m for m in map(self.TOTALS.match, err) if m]
        lookups = [m for m in map(self.LOOKUPS.match, err) if m]
        self.assertEqual(1, len(lines), proc.stderr)
        self.assertEqual(1, len(totals), proc.stderr)
        self.assertEqual(1, len(lookups), proc.stderr)
        got = lines[0].groupdict()
        got.update(lookups[0].groupdict())
        c = {k: float(v) if "." in v else int(v) for k, v in got.items()}
        c["total_acq"], c["total_cont"] = map(int, totals[0].groups())
        return c

    def test_scan_stats_say_where_the_consumer_spent_its_time(self):
        """The consumer's line counts every file the walk handed it, its
        phases are disjoint parts of its loop, and it writes one row per new
        file, none for a rescan that finds every row up to date. Rows are
        written in batches, one take of the write lock each, so there are
        never more takes than rows."""
        for name in ("a", "b", "c", "sub/d", "sub/e"):
            self.mkrand("tree/" + name, 20000)
        self.sync()
        first = self._consumer(self.path("tree"))
        second = self._consumer(self.path("tree"))
        for c in (first, second):
            self.assertEqual(5, c["files"], c)
            phases = ("walk", "describe", "row", "handoff")
            # One read of the totals: the consumer's share and the others'
            # are its two parts, exactly.
            self.assertEqual(c["total_acq"], c["acq"] + c["o_acq"], c)
            self.assertEqual(c["total_cont"], c["cont"] + c["o_cont"], c)
            # Printed to the millisecond: five roundings of half of one.
            self.assertLessEqual(sum(c[k] for k in phases),
                                 c["loop"] + 0.003, c)
            self.assertLessEqual(c["row_wait"], c["row"] + 0.001, c)
            self.assertLessEqual(c["wait"], c["loop"] + 0.001, c)
            self.assertLessEqual(c["row_cont"], c["row_acq"], c)
            self.assertLessEqual(c["row_acq"], c["acq"], c)
            self.assertLessEqual(c["cont"], c["acq"], c)
            self.assertLessEqual(c["empty"], c["files"] + 1, c)
            self.assertEqual(c["batches"], c["row_acq"], c)
            self.assertLessEqual(c["batches"], c["rows"], c)
        self.assertEqual(5, first["rows"], first)
        self.assertGreaterEqual(first["batches"], 1, first)
        self.assertEqual(0, second["rows"], second)
        self.assertEqual(0, second["row_acq"], second)
        # The walkers look every file up, on their own connections: none
        # has a row on the first run, all five on the second. The consumer
        # looks up none itself, so its describe is zero; the walk's end
        # flushes once at least, with no walker left to wait for.
        for c, rows in ((first, 0), (second, 5)):
            self.assertEqual(5, c["w_lookups"], c)
            self.assertEqual(rows, c["w_rows"], c)
            self.assertEqual(0, c["c_lookups"], c)
            self.assertEqual(0.0, c["describe"], c)
            self.assertGreaterEqual(c["w_snaps"], 1, c)
            self.assertGreaterEqual(c["flushes"], 1, c)
            self.assertEqual(0, c["late"], c)

    HOLDS = re.compile(
        r"^scan-stats: write-lock holds=(?P<holds>\d+)"
        r" total=(?P<total>[\d.]+)s avg=(?P<avg>[\d.]+)us max=(?P<max>[\d.]+)s"
        r" \(<1ms (?P<h0>\d+), <10ms (?P<h1>\d+), <100ms (?P<h2>\d+),"
        r" >=100ms (?P<h3>\d+)\)$")
    WRITER = re.compile(
        r"^scan-stats: scan-writer commits=(?P<commits>\d+)"
        r" total=(?P<c_total>[\d.]+)s max=(?P<c_max>[\d.]+)s;"
        r" checkpoints=(?P<ckpts>\d+) total=[\d.]+s max=[\d.]+s;"
        r" autocheckpoints=(?P<auto>\d+) total=[\d.]+s max=[\d.]+s;"
        r" wal-frames max=\d+; cache-pages written=(?P<written>\d+)"
        r" spilled=\d+; slow-holds=(?P<slow>\d+)$")
    PHASE_NAMES = ("queue", "open", "fiemap", "read", "hash", "lock-wait",
                   "holding")
    PHASES = re.compile(
        r"^scan-stats: csum-phases workers=(?P<workers>\d+)"
        r" wall=(?P<wall>[\d.]+)s"
        + "".join(rf" {n}=(?P<{n.replace('-', '_')}>[\d.]+)s"
                  for n in PHASE_NAMES)
        + r" other=(?P<other>-?[\d.]+)s; sum=(?P<sum>[\d.]+)s of"
          r" (?P<workers2>\d+)x(?P<wall2>[\d.]+)s=(?P<cap>[\d.]+)s$")

    BATCHES = re.compile(
        r"^scan-stats: csum-batches files=(?P<files>\d+)"
        r" batches=(?P<batches>\d+) \(full (?P<full>\d+),"
        r" alone (?P<alone>\d+), wait (?P<wait>\d+), end (?P<end>\d+)\)$")

    @staticmethod
    def _one(regex, lines):
        got = [m for m in map(regex.match, lines) if m]
        return got[0].groupdict() if len(got) == 1 else None

    def _check_max(self, count, total, longest, msg):
        """The longest of @count events lies between their mean and their
        total, and is the total for one. Both printed to the microsecond."""
        slack = 1e-6
        if count == 0:
            self.assertEqual(0, longest, msg)
            return
        self.assertGreater(longest, 0, msg)
        self.assertGreaterEqual(longest, total / count - slack, msg)
        self.assertLessEqual(longest, total + slack, msg)
        if count == 1:
            self.assertAlmostEqual(longest, total, delta=slack, msg=msg)

    def test_scan_stats_say_where_the_csum_workers_spent_their_time(self):
        """The csum workers' phases are disjoint parts of their lives, so
        none is negative, nor is the rest, and together they fit in the
        pool's size times its wall time. Every phase a file goes through was
        timed. Every take of the write lock after the timing started was
        timed once, and the writer committed at least the final batch."""
        names = [f"f{i}" for i in range(6)]
        for name in names:
            self.mkrand("tree/" + name, 2 * 1024 * 1024)
        self.sync()
        env = dict(os.environ, DUPEREMOVE_SCAN_STATS="1")
        proc = self._run("-rq", "--hash-threads=2", "--hashfile", self.hf,
                         self.path("tree"), env=env)
        self.assertEqual(0, proc.returncode, proc.stdout + proc.stderr)
        err = proc.stderr.splitlines()
        p, h, w, b = (self._one(r, err)
                      for r in (self.PHASES, self.HOLDS, self.WRITER,
                                self.BATCHES))
        totals = [m for m in map(self.TOTALS.match, err) if m]
        for got in (p, h, w, b):
            self.assertIsNotNone(got, proc.stderr)
        self.assertEqual(1, len(totals), proc.stderr)
        acquisitions = int(totals[0].group(1))

        p = {k: float(v) if "." in v else int(v) for k, v in p.items()}
        self.assertEqual(2, p["workers"], p)
        self.assertEqual(p["workers"], p["workers2"], p)
        phases = [p[n.replace("-", "_")] for n in self.PHASE_NAMES]
        # The ones each file goes through, each counted.
        for n in ("open", "fiemap", "read", "hash", "holding"):
            self.assertGreater(p[n.replace("-", "_")], 0, (n, p))
        # Nine figures printed to the microsecond: half of one each.
        slack = 5e-6
        self.assertGreaterEqual(p["other"], -slack, p)
        self.assertAlmostEqual(p["sum"], sum(phases) + p["other"],
                               delta=slack, msg=p)
        self.assertLessEqual(p["sum"], p["cap"] + slack, p)
        self.assertAlmostEqual(p["cap"], p["workers"] * p["wall"],
                               delta=slack, msg=p)

        h = {k: float(v) if "." in v else int(v) for k, v in h.items()}
        self.assertEqual(h["holds"],
                         sum(h[f"h{i}"] for i in range(4)), h)
        self.assertGreaterEqual(h["holds"], len(names), h)
        self.assertLessEqual(h["holds"], acquisitions, h)
        self._check_max(h["holds"], h["total"], h["max"], h)

        w = {k: float(v) if "." in v else int(v) for k, v in w.items()}
        self.assertGreaterEqual(w["commits"], 1, w)
        self.assertGreater(w["written"], 0, w)
        self._check_max(w["commits"], w["c_total"], w["c_max"], w)
        slow = [ln for ln in err
                if ln.startswith("scan-stats: write lock held ")]
        self.assertEqual(w["slow"], len(slow), proc.stderr)

        # Each file of 2 MiB goes alone and fills a batch on its own
        # (HASH_BATCH_BYTES), so the write after it finds nothing left.
        b = {k: int(v) for k, v in b.items()}
        self.assertEqual(len(names), b["files"], b)
        self.assertEqual(len(names), b["full"], b)
        self.assertEqual(len(names), b["batches"], b)

    def test_a_small_file_that_goes_alone_is_written_right_after_it(self):
        """A file that may checkpoint goes alone (file_goes_alone()), and
        its worker writes it right after hashing it, though it is far below
        the batch's caps: its final unit keeps its own commit. A lowered
        checkpoint interval makes such files of 512 KiB; one hashing thread
        holds them in turn."""
        names = [f"f{i}" for i in range(3)]
        for name in names:
            self.mkrand("tree/" + name, 512 * 1024)
        self.sync()
        hooks = {"DUPEREMOVE_CHECKPOINT_BYTES": str(256 * 1024)}
        skip_without_hooks(hooks)
        env = dict(os.environ, DUPEREMOVE_SCAN_STATS="1", **hooks)
        proc = self._run("-rq", "--hash-threads=1", "--hashfile", self.hf,
                         self.path("tree"), env=env)
        self.assertEqual(0, proc.returncode, proc.stdout + proc.stderr)
        b = self._one(self.BATCHES, proc.stderr.splitlines())
        self.assertIsNotNone(b, proc.stderr)
        b = {k: int(v) for k, v in b.items()}
        # Held instead, each would go out before the next file (still
        # `alone`) and the last at the worker's exit (`end`).
        self.assertEqual(
            {"files": 3, "batches": 3, "full": 0, "alone": 3, "wait": 0,
             "end": 0}, b)

    def test_new_file_rows_are_written_in_batches(self):
        """File rows go out ROW_BATCH_MAX (16) at a time. Files named on the
        command line are all queued, and the end of the walk behind them,
        before the consumer starts, so it never waits and only a full batch
        or the end of the walk writes one: 40 rows in exactly 3 batches. A
        batch check that writes every row alone passes every other test."""
        names = [f"f{i:02d}" for i in range(40)]
        for name in names:
            self.mkrand("tree/" + name, 4096)
        self.sync()
        env = dict(os.environ, DUPEREMOVE_SCAN_STATS="1")
        proc = self._run("-q", "--hashfile", self.hf,
                         *(self.path("tree", n) for n in names), env=env)
        self.assertEqual(0, proc.returncode, proc.stdout + proc.stderr)
        lines = [m for m in map(self.CONSUMER.match,
                                proc.stderr.splitlines()) if m]
        self.assertEqual(1, len(lines), proc.stderr)
        c = lines[0].groupdict()
        self.assertEqual(("40", "3", "3"),
                         (c["rows"], c["batches"], c["row_acq"]), c)

    def test_an_explicit_io_threads_sizes_the_walkers_and_the_csum_pool(self):
        p = self._pools("--io-threads=3")
        self.assertEqual(3, p["walk"])
        self.assertEqual(3, p["hash"])
        self.assertEqual({"walk": 3, "hash": 3, "dedupe": 3},
                         {k: p["named"][k] for k in ("walk", "hash", "dedupe")})

    def test_hash_threads_alone_sizes_only_the_csum_pool(self):
        auto = self._pools()["walk"]
        p = self._pools("--hash-threads=5")
        self.assertEqual(5, p["hash"])
        self.assertEqual(auto, p["walk"])
        self.assertEqual(p["named"]["walk"], p["walk"])

    def test_walk_threads_alone_sizes_only_the_walkers(self):
        auto = self._pools()["hash"]
        p = self._pools("--walk-threads=2")
        self.assertEqual(2, p["walk"])
        self.assertEqual(auto, p["hash"])

    def test_a_pool_option_beats_io_threads_in_either_order(self):
        for args in (("--io-threads=3", "--hash-threads=5"),
                     ("--hash-threads=5", "--io-threads=3")):
            p = self._pools(*args)
            self.assertEqual((3, 5), (p["walk"], p["hash"]), args)
            self.assertEqual(3, p["named"]["dedupe"], args)

    def test_dedupe_threads_sizes_the_dedupe_pool(self):
        """The dedupe pool is read straight from the config, not through a
        slice the unit suite checks, and DUPEREMOVE_SCAN_STATS does not cover
        it: the pool's own -v line is the one witness. Its count differs from
        every other pool's here, so a pool sized from the wrong option shows."""
        self.mkdup("dup/a.bin", "dup/b.bin", 256 * 1024)
        self.sync()
        cases = ((("--io-threads=5", "--dedupe-threads=3"), 3),
                 (("--dedupe-threads=3", "--io-threads=5"), 3),
                 (("--io-threads=5",), 5),
                 (("--walk-threads=2", "--hash-threads=6"), None))
        for args, want in cases:
            hf = self.path(f"pool-{len(args)}-{want}.db")
            proc = self._run("-rdv", "--hashfile", hf, *args,
                             self.path("dup"))
            self.assertEqual(0, proc.returncode, proc.stdout + proc.stderr)
            used = re.findall(r"^Using (\d+) threads for dedupe phase$",
                              proc.stdout, re.M)
            named = re.search(r"; threads: walk \d+, hash \d+, "
                              r"dedupe (\d+), search \d+$", proc.stdout, re.M)
            self.assertEqual(1, len(used), proc.stdout)
            self.assertIsNotNone(named, proc.stdout)
            if want is None:	# auto: the pool the Storage line names
                want = int(named.group(1))
                self.assertNotIn(int(used[0]), (2, 6), (args, proc.stdout))
            self.assertEqual((want, want), (int(used[0]), int(named.group(1))),
                             (args, proc.stdout))

    def test_a_replay_takes_the_thread_options(self):
        """None is stored in the scan config, so a bare --hashfile replay
        takes them from its own command line, like --io-threads."""
        self._pools()
        p = self._pools("--walk-threads=2", "--hash-threads=5",
                        "--cpu-threads=3", operands=[])
        self.assertEqual((2, 5), (p["walk"], p["hash"]))
        self.assertEqual(3, p["named"]["search"])

    def test_a_file_list_on_stdin_does_not_probe_a_path_named_dash(self):
        """With '-', the first root is the string "-": storage detection
        probed whatever has that name in the current directory."""
        f = self.mkrand("tree/a.bin", 50000)
        self.sync()
        os.mkdir(self.path("-"))     # a real directory, on real storage
        proc = self._run("-v", "--hashfile", self.hf, "-", cwd=self.work,
                         stdin=f + "\n")
        self.assertEqual(0, proc.returncode, proc.stdout + proc.stderr)
        storage = [ln for ln in proc.stdout.splitlines()
                   if ln.startswith("Storage:")]
        self.assertEqual(1, len(storage), proc.stdout)
        self.assertIn("unknown media", storage[0])

    def test_json_stays_valid_for_a_name_that_is_not_utf8(self):
        """A Latin-1 byte went out raw, and json.loads() refused the whole
        object. It now reads as the code point of that byte."""
        hf = os.path.join(os.fsencode(self.work), b"caf\xe9.db")
        self.dm("-r", self._tree(), "--hashfile", os.fsdecode(hf),
                hashfile=False)
        self.assertDmOk()
        out = subprocess.run([DUPEREMOVE, "--json", "--hashfile",
                              os.fsdecode(hf)],
                             stdout=subprocess.PIPE, check=True).stdout
        metrics = json.loads(out.decode("utf-8"))
        self.assertEqual(self.work + "/café.db", metrics["hashfile"])

    def test_json_names_a_missing_scan_config_as_null(self):
        """A run fed from stdin stores no configuration, and the key was then
        left out - a consumer reading it got a KeyError, not an answer."""
        f = self.mkrand("tree/a.bin", 50000)
        self.sync()
        self.dm("-", stdin=f + "\n")
        self.assertDmOk()
        metrics = json.loads(self.dm("--json"))
        self.assertIn("scan_configured_dedupe", metrics)
        self.assertIsNone(metrics["scan_configured_dedupe"])

    def test_report_labels_say_what_they_count(self):
        """--history's lifetime figure is files hashed, not files seen, and
        --stats' unread files include a hash a resume left unfinished."""
        tree = self._tree()
        self.dm("-r", tree)
        self.dm("-r", tree)          # the second run hashes nothing new
        out = self.dm("--history", quiet=False)
        self.assertIn("files hashed", out)
        self.assertNotIn("files seen", out)

        # What an interrupted hash of a large file leaves (#159): a row
        # with no digest yet.
        self.hf_exec("update files set digest = null")
        out = self.dm("--stats", quiet=False)
        self.assertIn("no file digest", out)
