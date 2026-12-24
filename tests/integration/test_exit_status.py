"""A run that could not cover what it was given must say so in $? (#146).

oans exited 0 when a path named on the command line could not be resolved, and
when a replayed scan config had lost a root. For the scheduled deployment that
is the difference between a monitored job and an unmonitored one: systemd marks
the unit SUCCESS, OnFailure= never fires, and `if oans ...; then` takes the
happy path. The shipped oans@.service is Type=oneshot with no OnFailure=, so
there was no configuration of it that could notice.

Exit 2 means "completed, but covered less than asked", leaving 1 for a real
failure so a wrapper can tell degraded from broken without parsing --json.
A replay that lost one root (2) or every root (1) is in test_self_describing.py.

Deliberately NOT covered by exit 2: skips the user asked for (--exclude,
--min-filesize, a non-regular file), and files met mid-walk that could not be
read -- a real NAS tree routinely contains a handful of those, and failing
every run over one unreadable lock file is the wrong default. That is the
broader --strict question, left open on the issue.
"""

import os
import signal
import stat
import subprocess
import unittest

from harness import (DUPEREMOVE, REPO_DIR, DuperemoveTest,
                     requires_real_binary, requires_reflink)

EXIT_INCOMPLETE = 2


class ExitStatusTest(DuperemoveTest):
    def tearDown(self):
        for root, dirs, _files in os.walk(self.work):
            for d in dirs:
                try:
                    os.chmod(os.path.join(root, d), stat.S_IRWXU)
                except OSError:
                    pass
        super().tearDown()

    def _tree(self):
        self.mkdup("tree/a.bin", "tree/b.bin", 100000)
        self.sync()
        return self.path("tree")

    # -- the cases that must fail ------------------------------------------

    def test_nonexistent_root_exits_incomplete(self):
        self._tree()
        self.dm("-r", self.path("nope"))
        self.assertEqual(EXIT_INCOMPLETE, self.rc)

    def test_one_bad_root_among_good_ones_still_scans_the_good_ones(self):
        """Degraded, not aborted: the rest of the tree is still processed."""
        tree = self._tree()
        self.dm("-r", tree, self.path("nope"))
        self.assertEqual(EXIT_INCOMPLETE, self.rc)
        self.assertEqual(2, self.hf_count("files"),
                         "a bad root stopped the good one being scanned")

    def test_quoted_glob_exits_incomplete(self):
        """The issue's reproduction: an accidentally-quoted shell glob."""
        tree = self._tree()
        self.dm("-r", os.path.join(tree, "*"))
        self.assertEqual(EXIT_INCOMPLETE, self.rc)

    def test_a_bad_option_value_exits_one(self):
        """#284: each of these crashed, ran with a value nobody asked for, or
        exited with a status the man page does not list."""
        tree = self._tree()
        for args in (("-B", "0"),              # SIGFPE after the scan
                     ("-B", "4G"),             # narrowed to 0: the same
                     ("--io-threads=-1",),     # 4294967295 workers, abort
                     ("--io-threads=8x",),     # taken as 8
                     ("--cpu-threads=0",),
                     ("-m", "10KB"),           # exit 51
                     ("-m", ""),               # exit 50
                     ("--max-filesize=16E",),  # wrapped to 0
                     ("-b", "4194308K")):      # 2^32 + 4K, taken as 4K
            self.dm("-r", *args, tree)
            self.assertEqual(1, self.rc, f"{args}: {self.out}")

    def test_a_report_on_a_hashfile_that_cannot_be_opened_exits_one(self):
        for mode in ("--stats", "--history", "--json", "-L"):
            self.dm(mode, "--hashfile", "/nonexistent/dir/x.db",
                    hashfile=False)
            self.assertEqual(1, self.rc, f"{mode}: {self.out}")

    def test_an_interrupted_replay_that_lost_a_root_says_interrupted(self):
        """#284: the signal's status wins over "incomplete", as it does over
        success - a wrapper has to see that the run was stopped."""
        for i in range(4):
            self.mkrand(f"r1/x{i}.bin", 50000)
        self.mkrand("r2/y.bin", 50000)
        self.sync()
        self.dm("-r", self.path("r1"), self.path("r2"))
        self.assertDmOk()
        import shutil
        shutil.rmtree(self.path("r2"))
        for i in range(4):                     # something left to hash
            os.utime(self.path(f"r1/x{i}.bin"), (1, 1))
        self.dm(env={"DUPEREMOVE_INTERRUPT_AFTER": "1"})
        self.assertEqual(130, self.rc, self.out)

    def _printing(self, *args, **kw):
        """Run oans with stdout as `kw` says; (exit status, stderr)."""
        p = subprocess.run([DUPEREMOVE, "--hashfile", self.hf, *args],
                           stderr=subprocess.PIPE, text=True, **kw)
        self.assertNoSanitizerReport(p.stderr)
        return p.returncode, p.stderr

    PRINTING = (("--stats",), ("--history",), ("--json",), ("-L",))

    def test_output_that_could_not_be_written_exits_one(self):
        """A report that went to a full disk is lost, and `oans --json >f ||
        alarm` has to hear of it: every one of these exited 0 in silence."""
        tree = self._tree()
        self.scan(tree)
        self.assertDmOk()
        for args in (*self.PRINTING, ("-r", tree)):
            with open("/dev/full", "w") as full:
                rc, err = self._printing(*args, stdout=full)
            self.assertEqual(1, rc, f"{args}: {err}")
            self.assertIn("writing to standard output failed", err)

    def test_a_closed_stdout_exits_one_if_anything_was_printed(self):
        tree = self._tree()
        self.scan(tree)
        self.assertDmOk()
        for want, *args in ((1, "--json"), (1, "-r", tree),
                            (0, "-rq", tree)):  # -q: nothing to print
            p = subprocess.run(
                ["sh", "-c", 'exec "$@" >&-', "sh", DUPEREMOVE, "--hashfile",
                 self.hf, *args], stderr=subprocess.PIPE, text=True)
            self.assertEqual(want, p.returncode, f"{args}: {p.stderr}")

    @requires_reflink
    def test_a_closed_descriptor_leaves_the_scanned_files_alone(self):
        """With 0, 1 or 2 closed a scanned file could take the number and what
        is printed: the probe and the dedupe open files for writing. In memory,
        so no hashfile takes it first."""
        data = os.urandom(200_000)
        want = {self.write(f"t/{n}", data) for n in "abc"}
        self.sync()
        for shut in ("<&-", ">&-", "2>&-", "<&- >&- 2>&-"):
            subprocess.run(
                ["sh", "-c", f'exec "$@" {shut}', "sh", DUPEREMOVE, "-rdv",
                 "--progress=json", self.path("t")],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            for name in want:
                with open(name, "rb") as f:
                    self.assertEqual(data, f.read(), f"{shut}: {name}")

    def _into_a_closed_pipe(self, *args, **kw):
        r, w = os.pipe()
        os.close(r)
        try:
            return self._printing(*args, stdout=w, **kw)
        finally:
            os.close(w)

    def _every_printing_run(self):
        tree = self._tree()
        self.scan(tree)
        self.assertDmOk()
        return (*self.PRINTING, ("-r", tree))

    @requires_real_binary   # killed with its handles open: valgrind sees leaks
    def test_a_reader_that_went_away_ends_oans_like_any_filter(self):
        """`oans ... | head`: killed by SIGPIPE, without a word."""
        for args in self._every_printing_run():
            self.assertEqual((-signal.SIGPIPE, ""),
                             self._into_a_closed_pipe(*args), args)

    def test_a_reader_that_went_away_is_no_error_where_sigpipe_is_ignored(self):
        """In a systemd unit, say: the run ends as if it were read."""
        for args in self._every_printing_run():
            # restore_signals puts back SIG_DFL, which Python itself ignores.
            self.assertEqual(
                (0, ""),
                self._into_a_closed_pipe(*args, restore_signals=False), args)

    # -- the cases that must NOT fail --------------------------------------

    def test_excluded_root_exits_zero(self):
        """The user asked for this skip; it is not a failure."""
        tree = self._tree()
        self.dm("-r", tree, "--exclude", "tree/")
        self.assertEqual(0, self.rc)

    def test_root_below_min_filesize_exits_zero(self):
        self.write("tiny.bin", b"x" * 10)
        self.sync()
        self.dm("-r", self.path("tiny.bin"), "--min-filesize=1M")
        self.assertEqual(0, self.rc)

    def test_non_regular_root_exits_zero(self):
        os.symlink("/dev/null", self.path("link"))
        self.dm("-r", self.path("link"))
        self.assertEqual(0, self.rc)

    def test_unreadable_directory_mid_walk_still_exits_zero(self):
        """Out of scope on purpose: that is the broader --strict question.

        A NAS tree routinely holds a few files the scanner cannot open, so
        failing the whole run over one is the wrong default. #145's counters
        already make these visible; only the exit status is left alone.
        """
        self.mkrand("tree2/ok.bin", 1000)
        self.mkrand("tree2/locked/x.bin", 1000)
        os.chmod(self.path("tree2/locked"), 0o000)
        self.sync()
        self.dm("-r", self.path("tree2"))
        self.assertEqual(0, self.rc)
        # ...but it is still reported, per #145.
        self.assertIn("Skipped", self.out)


class UnitExitStatusTest(unittest.TestCase):
    """The shipped unit must read the statuses above the way they are meant.

    A stop or reboot mid-run exits 128 plus the signal; without those in
    SuccessExitStatus= systemd marked the unit failed and fired OnFailure= on
    every `systemctl stop`. Exit 2 must stay out of it, or a lost root would
    look healthy again.
    """

    def test_a_stop_is_success_and_a_lost_root_is_not(self):
        unit = os.path.join(REPO_DIR, "systemd", "oans@.service")
        codes = set()
        with open(unit) as f:
            for line in f:
                key, _, value = line.strip().partition("=")
                if key == "SuccessExitStatus":
                    codes.update(value.split())
        self.assertEqual({"130", "143"}, codes)
        self.assertNotIn(str(EXIT_INCOMPLETE), codes)


if __name__ == "__main__":
    unittest.main()
