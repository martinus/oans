#!/usr/bin/env python3
"""Hermetic test of gates.sh's time limits. No build: a throwaway git repo
whose Makefile and verify.sh stand in for the real legs.

A leg with no limit under the Bash tool's 10-minute call is a run the call
cuts off: one session spent 24 minutes on a gates run whose verify log already
held the FAIL. The budget turns a hung leg into a TIMEOUT row, a non-zero exit
and the leg's log path, all well inside one call. This runs gates.sh with a
14-second budget, 10 of them the kill grace, over four legs:

  pie     every target succeeds             -> PASS
  debug   `make test` exits 3 at once       -> FAIL, not TIMEOUT
  clang   `make oans` starts a sleeper and waits on it -> TIMEOUT at the budget
  verify  would hang the same way, but clang left it no time -> TIMEOUT, not started

A leg that does not compile stops the others (the pie leg, with GATES_TEST_BROKEN):
a session waited 3 minutes, twice, for what clang had refused after 15 s.

The first test checks the run ends inside the budget and the sleepers are gone afterwards: `timeout` kills the leg's whole
process group, so a hung oans or test binary under make goes with it.
"""

import io
import itertools
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
# Leaves the parallel legs 3-4 s once the 10 s kill grace is taken off.
BUDGET = 14
KILL_GRACE = 10                     # gates.sh's

MAKEFILE = """\
# Only CC=clang hangs (the clang leg); DEBUG=1 fails (the debug leg).
oans test-build lint-arch:
\t@if [ "$(CC)" = "gcc -fPIE" ] && [ -n "$$GATES_TEST_BROKEN" ]; then \\
\t\tsleep 1; echo "src/a.c:3:1: error: expected"; exit 1; fi
\t@if [ "$(CC)" = clang ]; then sleep 300 & echo $$! >> "$$GATES_TEST_PIDS"; wait; fi
test:
\t@[ -z "$(DEBUG)" ] || { echo 'make test: failing on purpose'; exit 3; }
"""

VERIFY = """\
#!/usr/bin/env bash
sleep 300 & echo $! >> "$GATES_TEST_PIDS"
wait
"""


def alive(pid):
    """True while pid runs; a zombie counts as gone."""
    try:
        with open(f"/proc/{pid}/stat") as f:
            return f.read().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


class GatesBudgetTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="test-gates-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        repo = self.tmp / "repo"
        (repo / "scripts").mkdir(parents=True)
        shutil.copy(HERE / "gates.sh", repo / "scripts" / "gates.sh")
        (repo / "scripts" / "verify.sh").write_text(VERIFY)
        (repo / "scripts" / "verify.sh").chmod(0o755)
        (repo / "Makefile").write_text(MAKEFILE)
        git = ["git", "-C", str(repo), "-c", "user.name=t", "-c", "user.email=t@t"]
        subprocess.run(git[:3] + ["init", "-q"], check=True)
        subprocess.run(git + ["add", "."], check=True)
        subprocess.run(git + ["commit", "-qm", "fixture"], check=True)
        self.repo = repo
        self.pids = self.tmp / "pids"
        self.pids.touch()

    def run_gates(self, *args, **more):
        env = dict(os.environ, OANS_GATES_DIR=str(self.tmp / "gates"),
                   GATES_TEST_PIDS=str(self.pids), **more)
        for name in ("MAKEFLAGS", "CC"):    # CC: the fixture tells the legs apart by it
            env.pop(name, None)
        started = time.monotonic()
        proc = subprocess.run(["bash", "scripts/gates.sh", *args], cwd=self.repo, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, timeout=60)
        return proc.returncode, proc.stdout, time.monotonic() - started

    def test_a_hung_leg_is_a_timeout_row_within_the_budget(self):
        rc, out, elapsed = self.run_gates("--legs", "pie,debug,clang,verify",
                                          "--budget", str(BUDGET))
        self.assertEqual(1, rc, out)
        # Legs that honour TERM end KILL_GRACE before the deadline.
        self.assertLess(elapsed, BUDGET - KILL_GRACE + 2, out)
        rows = self.rows(out)
        self.assertEqual({"pie": "PASS", "debug": "FAIL", "clang": "TIMEOUT",
                          "verify": "TIMEOUT"}, {k: v[0] for k, v in rows.items()}, out)
        for leg, (_, log) in rows.items():
            self.assertTrue(log.endswith(f"/{leg}.log") and os.path.isfile(log), out)
        self.assertRegex(out, r"--- clang: TIMEOUT after \d+s \(limit \d+s\)")
        self.assertIn(f"gates: no time left in the {BUDGET}s budget for verify", out)
        self.assertIn("[Makefile:7: test] Error 3", out)
        self.assertIn("gates: FAIL", out)

        self.assert_no_sleeper_left()

    def rows(self, out):
        return {m[1]: (m[2], m[3]) for m in
                re.finditer(r"^(\w+) +(PASS|FAIL|TIMEOUT|FLAKY|STOPPED) +\d+  (\S+)", out, re.M)}

    def assert_no_sleeper_left(self):
        pids = [int(p) for p in self.pids.read_text().split()]
        self.assertTrue(pids, "the clang leg never started its sleeper")
        deadline = time.monotonic() + 5
        while any(alive(p) for p in pids) and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertEqual([], [p for p in pids if alive(p)],
                         "a timed-out leg left its children running")

    def test_a_tree_that_does_not_build_stops_the_run(self):
        legs = ("--legs", "pie,debug,clang,verify")
        rc, out, elapsed = self.run_gates(*legs, GATES_TEST_BROKEN="1")
        self.assertEqual(1, rc, out)
        self.assertLess(elapsed, 15, out)
        # debug has failed by then, for a reason of its own.
        self.assertEqual({"pie": "FAIL", "debug": "FAIL", "clang": "STOPPED",
                          "verify": "STOPPED"},
                         {k: v[0] for k, v in self.rows(out).items()}, out)
        self.assertIn("src/a.c:3:1: error: expected", out)
        self.assertIn("gates: pie does not build, so the rest was stopped", out)
        self.assert_no_sleeper_left()

        rc, out, _ = self.run_gates(*legs, "--keep-going", "--budget", str(KILL_GRACE + 2),
                                    GATES_TEST_BROKEN="1")
        self.assertEqual(1, rc, out)
        self.assertEqual("TIMEOUT", self.rows(out)["clang"][0], out)

    def test_a_bad_budget_is_refused(self):
        for bad in ("0", "abc", "-5"):
            rc, out, _ = self.run_gates("--legs", "pie", "--budget", bad)
            self.assertEqual(2, rc, out)
            self.assertIn("--budget takes a positive number", out)


if __name__ == "__main__":
    # Quiet on success, like the other self-tests, and a real exit status.
    buf = io.StringIO()
    tests = unittest.TestLoader().loadTestsFromModule(sys.modules[__name__])
    # Side by side: nearly all of their time is waiting, and they share nothing.
    with ThreadPoolExecutor() as pool:
        results = list(pool.map(
            unittest.TextTestRunner(verbosity=2, stream=buf).run, itertools.chain(*tests)))
    if not all(r.wasSuccessful() for r in results):
        sys.stderr.write(buf.getvalue())
        sys.exit(1)
    print(f"gates-selftest: {len(results)} tests, leg time limits on a fixture repo")
