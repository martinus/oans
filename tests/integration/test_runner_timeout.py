"""tests/run.py's per-test timeout: a hung test is a FAIL naming it, the rest
of the suite still runs, and the hung test's processes are gone. And
--serial-jobs: a layout test that fails beside others is asked again, alone.

Without it a hang wedged the whole suite: a verify run sat until the Bash
tool's 10-minute limit cut it off, and the FAIL already in its log was read
24 minutes later. This runs tests/run.py on HangFixture with a 2 s timeout,
on one worker (the killed worker's replacement runs the next test) and on two
(the other tests run beside the hang, and a worker that dies fails only its
own test). HangFixture exists only when RunnerTimeoutTest sets FIXTURE_ENV,
so the normal suite never collects it, not even as a skip.
"""

import os
import subprocess
import sys
import tempfile
import time
import unittest

from harness import DuperemoveTest

FIXTURE_ENV = "OANS_RUNNER_HANG_FIXTURE"
SERIAL_ENV = "OANS_RUNNER_SERIAL_FIXTURE"
RUN_PY = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "run.py")
TIMEOUT = 2

if os.environ.get(FIXTURE_ENV):
    class HangFixture(unittest.TestCase):
        """Dispatched in this order: the hang first."""

        def test_a_hangs(self):
            # Stands in for a hung oans: a child process the test waits on.
            child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(600)"])
            with open(os.environ[FIXTURE_ENV], "w") as f:
                f.write(str(child.pid))
            child.wait()

        def test_b_passes(self):
            pass

        def test_c_exits(self):
            os._exit(3)                     # as a crashing test would end

        def test_d_passes(self):
            pass


if os.environ.get(SERIAL_ENV):
    class SerialFixture(unittest.TestCase):
        serial = True

        def times_run(self):
            with open(os.environ[SERIAL_ENV] + self._testMethodName, "a+") as f:
                f.write("x")
                f.seek(0)
                return len(f.read())

        def test_a_fails_beside_others(self):
            self.assertEqual(2, self.times_run())

        def test_b_always_fails(self):
            self.assertEqual(0, self.times_run())

        def test_c_passes(self):
            self.assertEqual(1, self.times_run())


def _alive(pid):
    """True while pid runs; a zombie counts as gone."""
    try:
        with open(f"/proc/{pid}/stat") as f:
            return f.read().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


HANG_FAIL = "FAIL: test_a_hangs (test_runner_timeout.HangFixture.test_a_hangs)"


class RunnerTimeoutTest(DuperemoveTest):
    def run_fixture(self, jobs, *patterns):
        """tests/run.py's output on the HangFixture tests matching patterns,
        after checking the hang failed with its stack and its child is gone."""
        pid_file = os.path.join(self.work, f"hung-child-{jobs}.pid")
        env = dict(os.environ, **{FIXTURE_ENV: pid_file})
        env.pop("OANS_TEST_TIMEOUT", None)
        started = time.monotonic()
        proc = subprocess.run([sys.executable, RUN_PY, "-j", str(jobs), "--timeout", str(TIMEOUT),
                               *patterns], env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=60)
        elapsed = time.monotonic() - started
        out = proc.stdout

        self.assertEqual(1, proc.returncode, out)
        self.assertLess(elapsed, 30, out)
        self.assertIn(HANG_FAIL, out)
        self.assertIn(f"timed out after {TIMEOUT}s", out)
        # faulthandler's dump: the stack shows where the test hung.
        self.assertRegex(out, r'File ".*test_runner_timeout\.py", line \d+ in test_a_hangs')

        with open(pid_file) as f:
            child = int(f.read())
        deadline = time.monotonic() + 5
        while _alive(child) and time.monotonic() < deadline:
            time.sleep(0.1)
        self.assertFalse(_alive(child), "the hung test's child process outlived it")
        return out

    def test_a_hung_test_fails_and_the_suite_goes_on(self):
        out = self.run_fixture(1, "HangFixture.test_a_hangs", "HangFixture.test_b_passes")
        self.assertRegex(out, r"test_b_passes .*\.\.\. ok")
        self.assertIn("FAILED (failures=1, errors=0", out)

    def test_tests_beside_a_hang_run_and_a_dead_worker_fails_only_its_test(self):
        out = self.run_fixture(2, "HangFixture")
        self.assertRegex(out, r"test_c_exits .*\.\.\. ERROR")
        self.assertIn("worker died: exit code 3", out)
        self.assertIn("FAILED (failures=1, errors=1", out)
        # Results print as they land: the others finished while the hang ran.
        hang = out.index("test_a_hangs (test_runner_timeout.HangFixture.test_a_hangs) ... FAIL")
        for name in ("test_b_passes", "test_d_passes"):
            self.assertLess(out.index(f"{name} (test_runner_timeout.HangFixture.{name}) ... ok"),
                            hang, out)

    def run_serial(self, *args):
        env = dict(os.environ, **{SERIAL_ENV: tempfile.mkdtemp(dir=self.work) + "/"})
        proc = subprocess.run([sys.executable, RUN_PY, "-j", "2", *args, "SerialFixture"],
                              env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, timeout=60)
        self.assertEqual(1, proc.returncode, proc.stdout)
        return proc.stdout

    def test_a_layout_test_that_fails_beside_others_is_run_again_alone(self):
        out = self.run_serial("--serial-jobs", "2")
        self.assertIn("2 of 3 extent-layout tests failed side by side, once more alone", out)
        self.assertRegex(out, r"test_a_fails_beside_others .*\.\.\. ok")
        self.assertIn("Ran 3 tests", out)
        self.assertIn("FAILED (failures=1, errors=0", out)
        self.assertIn("FAIL: test_b_always_fails", out)

    def test_an_ordinary_run_asks_once(self):
        out = self.run_serial()
        self.assertNotIn("side by side", out)
        self.assertIn("FAILED (failures=2, errors=0", out)


if __name__ == "__main__":
    unittest.main()
