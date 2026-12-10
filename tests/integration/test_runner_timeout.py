"""tests/run.py's per-test timeout: a hung test is a FAIL naming it, the rest
of the suite still runs, and the hung test's processes are gone.

Without it a hang wedged the whole suite: a verify run sat until the Bash
tool's 10-minute limit cut it off, and the FAIL already in its log was read
24 minutes later. This runs tests/run.py on HangFixture with a 2 s timeout.
HangFixture exists only when RunnerTimeoutTest sets FIXTURE_ENV, so the normal
suite never collects it, not even as a skip.
"""

import os
import subprocess
import sys
import time
import unittest

from harness import DuperemoveTest

FIXTURE_ENV = "OANS_RUNNER_HANG_FIXTURE"
RUN_PY = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "run.py")
TIMEOUT = 2

if os.environ.get(FIXTURE_ENV):
    class HangFixture(unittest.TestCase):
        """Run in order by `-j 1`: the hang first, then a test that must
        still run."""

        def test_a_hangs(self):
            # Stands in for a hung oans: a child process the test waits on.
            child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(600)"])
            with open(os.environ[FIXTURE_ENV], "w") as f:
                f.write(str(child.pid))
            child.wait()

        def test_b_passes(self):
            pass


def _alive(pid):
    """True while pid runs; a zombie counts as gone."""
    try:
        with open(f"/proc/{pid}/stat") as f:
            return f.read().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


class RunnerTimeoutTest(DuperemoveTest):
    def test_a_hung_test_fails_and_the_suite_goes_on(self):
        pid_file = os.path.join(self.work, "hung-child.pid")
        env = dict(os.environ, **{FIXTURE_ENV: pid_file})
        env.pop("OANS_TEST_TIMEOUT", None)
        started = time.monotonic()
        proc = subprocess.run([sys.executable, RUN_PY, "-j", "1", "--timeout", str(TIMEOUT),
                               "HangFixture"], env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=60)
        elapsed = time.monotonic() - started
        out = proc.stdout

        self.assertEqual(1, proc.returncode, out)
        self.assertLess(elapsed, 30, out)
        self.assertIn("FAIL: test_a_hangs (test_runner_timeout.HangFixture.test_a_hangs)", out)
        self.assertIn(f"timed out after {TIMEOUT}s", out)
        # faulthandler's dump: the stack shows where the test hung.
        self.assertRegex(out, r'File ".*test_runner_timeout\.py", line \d+ in test_a_hangs')
        self.assertRegex(out, r"test_b_passes .*\.\.\. ok")
        self.assertIn("FAILED (failures=1, errors=0", out)

        with open(pid_file) as f:
            child = int(f.read())
        deadline = time.monotonic() + 5
        while _alive(child) and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertFalse(_alive(child), "the hung test's child process outlived it")


if __name__ == "__main__":
    unittest.main()
