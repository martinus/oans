"""A file the dedupe failed on is tried again by the next run.

A run stores how far it got as a generation (dedupe_seq), and the next one loads
only what is newer. A file that would not open, or that the kernel refused, was
passed like any other, so nothing looked at it again until its contents
changed: made readable again, it stayed a full copy for good. Such files now get
a generation above the watermark at the end of the run.

What must not change with it: a run over an unchanged tree reclaims nothing, and
after a run without failures the next one has nothing to do.
"""

import os
import signal
import subprocess
import time
from harness import (DUPEREMOVE, DuperemoveTest, files_share,
                     requires_btrfs, requires_real_binary, requires_reflink,
                     skip_without_hooks)

KiB = 1 << 10
MiB = 1 << 20

# Two files per generation, one generation per window.
WINDOWS = {"DUPEREMOVE_FILES_PER_PASS": "2"}


class RetryTest(DuperemoveTest):
    def dedupe_tree(self, *extra, env=None):
        self.dm("-rd", *extra, self.path("tree"), quiet=False, env=env)

    def seqs(self):
        return dict(self.hf_query("select filename, dedupe_seq from files"))

    def watermark(self):
        return int(self.hf_scalar("select keyval from config "
                                  "where keyname='dedupe_sequence'") or 0)

    def assertAllShared(self, paths):
        for p in paths[1:]:
            self.assertShared(paths[0], p)

    def assertNothingLeft(self):
        """The last run left nothing to try again, and the next finds no work."""
        seqs = self.seqs()
        self.assertLessEqual(max(seqs.values()), self.watermark(),
                             "a file is still waiting for a run")
        self.dedupe_tree()
        self.assertDmOk()
        self.assertReclaimedNothing()
        self.assertNotIn("Already shared", self.out,
                         "a run with nothing new loaded a group")
        self.assertEqual(seqs, self.seqs())


@requires_reflink
class RetryFailedTest(RetryTest):

    def setUp(self):
        super().setUp()
        if os.geteuid() == 0:
            self.skipTest("root opens a mode-000 file anyway")

    def copies(self, n):
        data = os.urandom(MiB)
        return [self.write(f"tree/f{i}", data) for i in range(n)]

    def scan_tree(self, *extra, env=None):
        self.dm("-r", *extra, self.path("tree"), env=env)
        self.assertDmOk()

    def target(self):
        """The copy every window elects."""
        return self.hf_scalar(
            "select filename from files order by nr_extents, id limit 1")

    def fail_on(self, path, *extra, env=None):
        """One dedupe with `path` unreadable, which it reports."""
        os.chmod(path, 0)
        self.dedupe_tree(*extra, env=env)
        os.chmod(path, 0o644)
        self.assertIn(" failed", self.out)

    def test_a_member_is_deduped_once_it_opens(self):
        files = self.copies(3)
        self.scan_tree()
        bad = next(f for f in files if f != self.target())
        self.fail_on(bad)
        self.assertEqual(self.watermark() + 1, self.seqs()[bad])
        self.assertAllShared([f for f in files if f != bad])

        self.dedupe_tree()
        self.assertDmOk()
        self.assertAllShared(files)
        self.assertNothingLeft()

    def test_a_target_that_did_not_open_leaves_no_second_cluster(self):
        files = self.copies(3)
        self.scan_tree()
        bad = self.target()
        self.fail_on(bad)

        self.dedupe_tree()
        self.assertDmOk()
        self.assertAllShared(files)
        self.assertNothingLeft()

    def test_nor_do_the_windows_it_was_elected_in(self):
        """Each window elects the same target, and without it one of its own."""
        files = self.copies(8)
        opts = ("-B", "1")
        self.scan_tree(*opts, env=WINDOWS)
        self.assertGreater(len(set(self.seqs().values())), 2,
                           "one window only, so the test proves nothing")
        bad = self.target()
        self.fail_on(bad, *opts, env=WINDOWS)

        self.dedupe_tree(*opts, env=WINDOWS)
        self.assertDmOk()
        self.assertAllShared(files)
        self.assertNothingLeft()

    def test_many_failures_do_not_become_one_window(self):
        """The next run loads them a few at a time, a pair always together."""
        pairs = [self.mkdup(f"tree/a{i}", f"tree/b{i}", 128 * KiB)
                 for i in range(6)]
        files = [f for pair in pairs for f in pair]
        opts = ("-B", "2")
        self.scan_tree(*opts)
        for f in files:
            os.chmod(f, 0)
        self.dedupe_tree(*opts)
        for f in files:
            os.chmod(f, 0o644)
        seqs, first = self.seqs(), self.watermark() + 1
        self.assertEqual(sorted(2 * list(range(first, first + 6))),
                         sorted(seqs.values()))
        for a, b in pairs:
            self.assertEqual(seqs[a], seqs[b])

        # The scan hands out the same generations to what is new.
        with open(pairs[0][0], "rb") as f:
            new = self.write("tree/new", f.read())
        self.dedupe_tree(*opts, env=WINDOWS)
        self.assertDmOk()
        self.assertAllShared([*pairs[0], new])
        for a, b in pairs:
            self.assertShared(a, b)
        self.assertNothingLeft()

    def test_a_shared_extent_is_tried_again_too(self):
        """An extent group: three different heads before one common tail."""
        tail = os.urandom(MiB)
        files = [self.make_sparse(f"tree/f{i}", os.urandom(256 * KiB),
                                  256 * KiB, tail) for i in range(3)]
        self.scan_tree()
        self.fail_on(files[2])
        self.assertEqual(self.watermark() + 1, self.seqs()[files[2]])

        self.dedupe_tree()
        self.assertDmOk()
        self.assertReclaimed()
        self.assertNothingLeft()

    def assertReclaimed(self):
        summary = self.reclaimed_summary()
        self.assertTrue(summary and summary[0] != "0 B", self.out)

    def test_a_run_cut_short_forgets_no_failure(self):
        """Ctrl+C after the window with the failure: that file goes above the
        watermark, and the windows not reached stay above it anyway."""
        for i in range(12):
            self.mkdup(f"tree/a{i}", f"tree/b{i}", 128 * KiB)
        opts = ("-B", "1")
        self.scan_tree(*opts, env=WINDOWS)
        bad = self.hf_scalar("select max(filename) from files where "
                             "dedupe_seq = (select min(dedupe_seq) from files)")
        # At most two batches are in flight, so the first one is through by the
        # sixth; the signal would skip its group if it were still queued.
        self.fail_on(bad, *opts, env=dict(
            WINDOWS, DUPEREMOVE_INTERRUPT_AFTER_BATCHES="6"))
        self.assertEqual(130, self.rc, self.out)
        self.assertGreater(self.seqs()[bad], self.watermark())

        self.dedupe_tree()
        self.assertDmOk()
        for i in range(12):
            self.assertShared(self.path(f"tree/a{i}"), self.path(f"tree/b{i}"))
        self.assertNothingLeft()

    @requires_real_binary       # the kill must reach oans, not a wrapper
    def test_a_killed_run_forgets_no_failure(self):
        """No end of the phase, so no generation for the failed file: the
        watermark must have stayed below it."""
        pairs = 6
        for i in range(pairs):
            self.mkdup(f"tree/a{i}", f"tree/b{i}", 128 * KiB)
        opts = ("-B", "1")
        self.scan_tree(*opts, env=WINDOWS)
        first = self.hf_query("select filename from files "
                              "order by dedupe_seq, filename")
        last = self.hf_query("select digest, min(filename), max(filename) "
                             "from files group by digest "
                             "order by min(dedupe_seq) desc")
        bad = first[1][0]

        env = dict(os.environ, DUPEREMOVE_DEDUPE_DELAY_MS="200", **WINDOWS)
        skip_without_hooks(env)
        os.chmod(bad, 0)
        p = subprocess.Popen(
            [DUPEREMOVE, "-q", "--io-threads=1", "--hashfile", self.hf,
             "-rd", *opts, self.path("tree")],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        try:
            # The last pair but one: every window before it was reaped, and
            # the last one keeps the run alive for 200 ms more.
            deadline = time.monotonic() + 60
            while not files_share(last[1][1], last[1][2]):
                self.assertIsNone(p.poll(), "the run ended before the kill")
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.005)
        finally:
            p.send_signal(signal.SIGKILL)
            p.wait()
            os.chmod(bad, 0o644)
        self.assertEqual(-signal.SIGKILL, p.returncode)
        self.assertLess(self.watermark(), self.seqs()[bad])

        self.dedupe_tree()
        self.assertDmOk()
        for i in range(pairs):
            self.assertShared(self.path(f"tree/a{i}"), self.path(f"tree/b{i}"))
        self.assertNothingLeft()

    def test_a_failed_file_the_scan_meets_again(self):
        """Touched before the next run, it is hashed again and deduped once."""
        files = self.copies(3)
        self.scan_tree()
        bad = next(f for f in files if f != self.target())
        self.fail_on(bad)

        os.utime(bad)
        self.dedupe_tree()
        self.assertDmOk()
        self.assertEqual(3, self.hf_count("files"))
        self.assertAllShared(files)
        self.assertNothingLeft()


@requires_reflink
class ChangedTargetTest(RetryTest):
    """The target every window elects is not the file it was any more.

    Each window then settles on a target of its own, like for one that will not
    open. The runs here scan none of the tree, so no scan rehashes the changed
    file and takes it out of the group: the dedupe has to.
    """

    def dedupe_as_recorded(self, env=None):
        os.makedirs(self.path("empty"), exist_ok=True)
        self.dm("-rd", "-B", "1", self.path("empty"), quiet=False, env=env)
        self.assertDmOk()

    def check(self, change):
        data = os.urandom(MiB)
        files = [self.write(f"tree/f{i}", data) for i in range(8)]
        self.dm("-r", "-B", "1", self.path("tree"), env=WINDOWS)
        self.assertDmOk()
        self.assertGreater(len(set(self.seqs().values())), 2)
        target = self.hf_scalar(
            "select filename from files order by nr_extents, id limit 1")
        change(target)
        rest = [f for f in files if f != target]

        # Loads run ahead of the group's work, so both windows meet it.
        self.dedupe_as_recorded(
            env=dict(WINDOWS, DUPEREMOVE_DEDUPE_DELAY_MS="100"))
        self.assertIn("changed since scan", self.out)
        self.assertNotIn(target, self.seqs())
        self.dedupe_as_recorded(env=WINDOWS)
        self.assertAllShared(rest)

        # Out of the group, it is no reason to load that ever again.
        seqs = self.seqs()
        self.assertLessEqual(max(seqs.values()), self.watermark())
        self.dedupe_as_recorded()
        self.assertReclaimedNothing()
        self.assertNotIn("Already shared", self.out)
        self.assertEqual(seqs, self.seqs())

    def test_another_size(self):
        def change(path):
            with open(path, "wb") as f:
                f.write(b"short")
        self.check(change)

    def test_another_file(self):
        def change(path):
            new = self.write("new", os.urandom(MiB))
            os.rename(new, path)
        self.check(change)


@requires_btrfs
class RefusedMembersTest(RetryTest):
    """The kernel shares nothing between a NOCOW file and a normal one."""

    def nocow(self, relpath, data):
        path = self.write(relpath, b"")
        if subprocess.run(["chattr", "+C", path],
                          stderr=subprocess.DEVNULL).returncode:
            self.skipTest("chattr +C is not supported here")
        with open(path, "wb") as f:
            f.write(data)
        return path

    def refused(self):
        """Files the next run asks about before it reads them."""
        return [f for f, in self.hf_query(
            "select filename from files where flags & 32")]

    def test_each_kind_is_deduped_among_itself(self):
        data = os.urandom(MiB)
        target = self.nocow("tree/a", data)
        self.dm("-r", self.path("tree"))    # the lowest id: the target
        self.assertDmOk()
        normal = [self.write(f"tree/{n}", data) for n in "bcd"]
        self.dedupe_tree()
        if files_share(target, normal[0]):
            self.skipTest("mounted without data checksums")
        self.assertDmOk()
        self.assertAllShared(normal)
        self.assertNotIn("Not deduped", self.out,
                         "a member deduped in the end counts as failed")
        self.assertEqual("2.0 MiB", self.reclaimed_summary()[0])
        self.assertEqual(sorted(normal), sorted(self.refused()))
        for _ in range(2):
            self.dedupe_tree()
            self.assertDmOk()
            self.assertReclaimedNothing()

        # A later copy of either kind meets its own.
        normal.append(self.write("tree/e", data))
        self.dedupe_tree()
        self.assertDmOk()
        self.assertAllShared(normal)
        self.assertEqual("1.0 MiB", self.reclaimed_summary()[0])

        other = self.nocow("tree/f", data)
        self.dedupe_tree()
        self.assertDmOk()
        self.assertShared(target, other)
        self.assertEqual("1.0 MiB", self.reclaimed_summary()[0])
        for _ in range(2):
            self.dedupe_tree()
            self.assertDmOk()
            self.assertReclaimedNothing()
        self.assertAllShared(normal)
