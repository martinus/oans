#!/usr/bin/env python3
"""Run the oans integration tests.

Thin wrapper over unittest that prints a short banner (which binary, where the
scratch lives, whether reflink works), lets you filter tests by substring, and
spreads the suite over worker processes.

Usage:
  tests/run.py                     run everything
  tests/run.py hardlink dedupe     only tests whose id contains a given string
  tests/run.py -j 8                run on 8 workers
  tests/run.py -j 1                one worker, i.e. strictly sequential
  tests/run.py --durations[=N]     also list the N slowest tests (default 20)
  tests/run.py --timeout 30        fail a test after 30 s (default 120, 0 = none)
  tests/run.py --serial-jobs 32    the extent-layout tests side by side too, and
                                   those that fail once more, alone
  DUPEREMOVE=/path tests/run.py            test a specific binary
  DUPEREMOVE_TEST_DIR=/mnt/btrfs tests/run.py   choose the scratch filesystem
  OANS_TEST_TIMEOUT=300 tests/run.py       the --timeout default

Workers are *processes*, not threads: test_long_path chdir()s and cwd is
process-global. Tests need no cooperation to be split up - harness.setUp already
gives each one its own mkdtemp scratch and its own hashfile inside it - but a
test that reaches outside that will flake in parallel. The exception is tests
asserting on the *physical* extent layout, which concurrent I/O perturbs no
matter how isolated their files are; those set DuperemoveTest.serial and run one
at a time once the pool has drained. --serial-jobs runs those side by side as
well and only the failures alone. That is for valgrind, which looks for memory
errors in every call and leaves the layouts to the ordinary run: one at a time
they were 9 of its 14 minutes. A test whose layout was disturbed may pass without
reaching what it is about, so the ordinary run does not use it.

A test past --timeout is hung: faulthandler dumps its Python stack, the runner
SIGKILLs its worker and every process below it (a hung oans too), reports a
FAIL naming the test with that stack, starts a fresh worker and runs on. The
slowest test takes ~6 s, so 120 s is a hang (~65 s under CI's valgrind leg,
which allows 300 s). The hung test's scratch dir stays: its tearDown never ran. A
process that left the tree before the kill (double-forked, re-parented to init
or a subreaper) escapes it. A worker that dies (a test's os._exit, a segfault)
fails only the test it ran; Ctrl+C ends every worker quietly.
test_runner_timeout.py proves all this on a fixture that hangs.

Results are collected as they land and replayed into a real unittest result, so
the output is unittest's own in every mode, `-j 1` included.

Exit status is non-zero if any test fails.
"""

import argparse
import collections
import ctypes
import faulthandler
import math
import multiprocessing
import multiprocessing.connection
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
INTEGRATION_DIR = os.path.join(HERE, "integration")
sys.path.insert(0, INTEGRATION_DIR)

import harness  # noqa: E402  (needs the sys.path insert above)

# The suite is I/O-bound, not CPU-bound: workers sit in subprocess.run() and
# sync(), so total CPU is flat across job counts and nproc alone
# under-subscribes badly. Measured on a 4-core box over XFS: j=4 6.9s,
# j=8 4.4s, j=12 3.6s, j=16 3.6s. Hence 2x nproc, and a ceiling because a worker
# is not always a plain oans - under valgrind or ASAN each one costs far more
# memory, and the scratch filesystem is shared. 8 is a deliberate compromise
# short of the ~12 plateau, not a measured optimum.
MAX_AUTO_JOBS = 8

# A test running longer than this is hung (--timeout, OANS_TEST_TIMEOUT).
DEFAULT_TIMEOUT = 120.0
# How long after faulthandler's dump the test process is killed: time to write.
_KILL_GRACE = 1.0
_PR_SET_PDEATHSIG = 1               # <linux/prctl.h>

# What a worker ships back per test, and the result method that replays it.
# addUnexpectedSuccess takes no detail argument; the rest take one.
_REPLAY = {
    "failures": "addFailure",
    "errors": "addError",
    "skipped": "addSkip",
    "expectedFailures": "addExpectedFailure",
    "unexpectedSuccesses": "addUnexpectedSuccess",
}


def _shard(value):
    """Parse an "I/N" shard spec into a 1-based (i, n) pair."""
    try:
        i, n = (int(x) for x in value.split("/", 1))
    except ValueError:
        raise argparse.ArgumentTypeError(f"expected I/N, got {value!r}")
    if not 1 <= i <= n:
        raise argparse.ArgumentTypeError(f"shard {i} out of range 1..{n}")
    return i, n


def _deal(ids, i, n):
    """Every n-th id starting at i-1, over a stable ordering.

    Sorted first so the split does not depend on discovery order: a given test
    lands in the same shard on every machine and every run, which keeps a
    failure reproducible from the shard number alone.
    """
    return sorted(ids)[i - 1::n]


def _matches(test_id, patterns):
    return not patterns or any(p in test_id for p in patterns)


def _tsan_note():
    """Describe the binary's ThreadSanitizer state, if it has one.

    `make integration` exports TSAN_OPTIONS (suppressions=tests/tsan.supp,
    halt_on_error=0). Running this script directly - which the usage above
    invites - silently drops them, and without tsan.supp GLib's thread-pool
    malloc/free pair reports as a data race: ~85 tests fail with reports that
    look damning and are entirely artefacts of the missing options. Warn instead
    of failing, since running the suite by hand is legitimate.

    Returns None for a non-TSAN build; detection reads the binary rather than
    guessing from the environment, because the build flags are not visible here.
    """
    try:
        with open(harness.DUPEREMOVE, "rb") as f:
            tsan_build = b"__tsan_init" in f.read()
    except OSError:
        return None
    if not tsan_build:
        return None
    if "suppressions=" in os.environ.get("TSAN_OPTIONS", ""):
        return "thread (suppressions active)"
    return ("thread, but TSAN_OPTIONS has no suppressions= -- expect a wall of "
            "false races from GLib internals.\n"
            "           Use `make integration SANITIZE=thread` instead, which "
            "sets them.")


def _jobs(value):
    """Parse -j: a positive count, or 'auto'. argparse reports int()'s ValueError."""
    if value == "auto":
        return min(2 * (os.cpu_count() or 1), MAX_AUTO_JOBS)
    jobs = int(value)
    if jobs < 1:
        raise argparse.ArgumentTypeError("must be >= 1 or 'auto'")
    return jobs


def _timeout(value):
    """Parse --timeout: seconds, 0 for none."""
    seconds = float(value)
    if not math.isfinite(seconds) or seconds < 0:
        raise argparse.ArgumentTypeError("must be a finite number >= 0")
    return seconds


def _positive(value):
    """Parse a count that must be at least 1."""
    n = int(value)
    if n < 1:
        raise argparse.ArgumentTypeError("must be >= 1")
    return n


class _Stream:
    """The writeln()-capable stream unittest's result object expects."""

    def write(self, text):
        sys.stdout.write(text)

    def writeln(self, text=""):
        sys.stdout.write(text + "\n")

    def flush(self):
        sys.stdout.flush()


class _WorkerTest:
    """Stands in for a test that ran in a worker, for display purposes only."""

    def __init__(self, test_id):
        self.test_id = test_id

    def __str__(self):
        return f"{self.test_id.rsplit('.', 1)[-1]} ({self.test_id})"

    def shortDescription(self):
        return None


class _ReplayResult(unittest.TextTestResult):
    """Collects worker outcomes; tracebacks arrive already formatted."""

    def _exc_info_to_string(self, err, test):
        return err


def _run_one(test_id):
    """Run one test in this worker and return a picklable summary of it.

    Dispatch is per test rather than per class, so setUpClass runs once per test
    (120x rather than 33x). That is free today - harness's is a stat and a
    makedirs - but a real class fixture would have to be dispatched as a unit.
    """
    result = unittest.TestResult()
    started = time.monotonic()
    unittest.defaultTestLoader.loadTestsFromName(test_id).run(result)
    elapsed = time.monotonic() - started

    outcomes = [(kind, detail)
                for kind in ("failures", "errors", "skipped", "expectedFailures")
                for _test, detail in getattr(result, kind)]
    outcomes += [("unexpectedSuccesses", None)
                 for _test in result.unexpectedSuccesses]
    return elapsed, outcomes


def _worker(conn, dump, timeout):
    """A worker process: run the test ids `conn` brings until it brings None.

    None, not EOF: every worker forked later holds a copy of this one's
    parent end, so closing it would not reach this worker.

    faulthandler writes every thread's stack to `dump` once a test has run
    `timeout` seconds, for the parent to attach to the FAIL it reports. The
    exit skips interpreter shutdown: multiprocessing's would join any thread a
    test left running, and a worker that never exits hangs the run's end.
    Every way out is an os._exit for that reason: Ctrl+C exits 130 without a
    traceback per worker (not SIG_IGN, which a test's oans would inherit).
    """
    # Die with the runner: a SIGKILLed parent sends no None.
    ctypes.CDLL(None, use_errno=True).prctl(_PR_SET_PDEATHSIG, signal.SIGKILL)
    try:
        while True:
            test_id = conn.recv()
            if test_id is None:
                break
            dump.seek(0)
            dump.truncate()
            if timeout:
                faulthandler.dump_traceback_later(timeout, file=dump)
            summary = _run_one(test_id)
            faulthandler.cancel_dump_traceback_later()
            conn.send(summary)
    except BaseException:
        os._exit(130)
    sys.stdout.flush()
    sys.stderr.flush()
    os._exit(0)


def _descendants(pid):
    """Every process below pid, from /proc's parent links."""
    children = collections.defaultdict(list)
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open(f"/proc/{entry}/stat") as f:
                # comm may hold spaces and parens; the fields after the last
                # ')' are state, ppid, ...
                ppid = int(f.read().rsplit(")", 1)[1].split()[1])
        except (OSError, ValueError, IndexError):
            continue                        # gone since listdir
        children[ppid].append(int(entry))
    found, todo = [], [pid]
    while todo:
        for child in children.get(todo.pop(), ()):
            found.append(child)
            todo.append(child)
    return found


def _kill_tree(pid):
    """SIGKILL pid and every process below it.

    Walked through /proc rather than a process group: a pty test's child is a
    session leader of its own, outside any group the runner could name.
    Everything is stopped first, until a walk finds nothing new, so no process
    forks or is orphaned to init between the walk and the kill.
    """
    stopped = []
    tree = [pid]
    while tree:
        for p in tree:
            try:
                os.kill(p, signal.SIGSTOP)
            except ProcessLookupError:
                pass
        stopped += tree
        tree = [p for p in _descendants(pid) if p not in stopped]
    for p in stopped:
        try:
            os.kill(p, signal.SIGKILL)
        except ProcessLookupError:
            pass


class _Worker:
    """A worker process and the test it is running, if any.

    Workers are reused, since a fresh fork pays its copy-on-write faults inside
    the test (~25 ms a test, +20% on the serial phase), and replaced only when
    one dies or is killed.
    """

    def __init__(self, context, timeout):
        self.dump = tempfile.TemporaryFile()
        self.conn, child_end = context.Pipe()
        self.proc = context.Process(target=_worker, args=(child_end, self.dump, timeout))
        self.proc.start()
        child_end.close()       # so EOF means the worker is gone
        self.test_id = None
        self.started = None

    def start(self, test_id):
        """Hand the worker test_id; False if it died while idle."""
        self.test_id = test_id
        self.started = time.monotonic()
        try:
            self.conn.send(test_id)
            return True
        except OSError:                     # BrokenPipeError
            return False

    def finish(self):
        """The test's summary, or an error if the worker died running it
        (segfault, OOM, a test's os._exit); then self.proc is not alive."""
        try:
            return self.conn.recv()
        except (EOFError, OSError):         # OSError: died mid-message
            return self.died()

    def died(self):
        """The error outcome of a worker that is gone."""
        self.proc.join()
        return (time.monotonic() - self.started,
                [("errors", f"worker died: exit code {self.proc.exitcode}\n")])

    def kill(self, timeout):
        """Kill a hung test's worker and every process below it; a FAIL with
        the stack faulthandler dumped."""
        _kill_tree(self.proc.pid)
        self.dump.seek(0)
        stack = self.dump.read().decode(errors="replace")
        self.proc.join()
        return (time.monotonic() - self.started,
                [("failures", f"timed out after {timeout:g}s (--timeout, OANS_TEST_TIMEOUT); "
                              f"killed it and every process below it. Its stack then:\n{stack}")])

    def close(self):
        """Let an idle worker exit, or reap a dead or killed one."""
        if self.proc.is_alive():
            try:
                self.conn.send(None)
            except OSError:                 # died since is_alive()
                pass
        self.conn.close()
        self.proc.join()
        self.dump.close()


def _dispatch(test_ids, jobs, record, times, timeout):
    """Run test_ids across `jobs` workers, record(test_id, outcomes) for each.

    Appends (elapsed, test_id) for each test to `times`, a timed-out one too.
    """
    # Pin fork: workers inherit the parent's already-imported test modules, so
    # loadTestsFromName costs ~0.2ms. Python 3.14 defaults Linux to forkserver,
    # under which every worker would re-import harness - whose module level
    # probes reflink support and the scratch fstype - at ~0.15s each.
    context = multiprocessing.get_context("fork")
    todo = collections.deque(test_ids)
    idle = [_Worker(context, timeout) for _ in range(min(jobs, len(todo)))]
    busy = {}
    try:
        while todo or busy:
            ended = []                      # (worker, summary)
            while todo and idle:
                worker = idle.pop()
                if worker.start(todo.popleft()):
                    busy[worker.conn] = worker
                else:
                    ended.append((worker, worker.died()))
            if busy:
                wait = None
                if timeout:
                    due = min(w.started for w in busy.values()) + timeout + _KILL_GRACE
                    wait = max(0.0, due - time.monotonic())
                for conn in multiprocessing.connection.wait(list(busy), wait):
                    worker = busy.pop(conn)
                    ended.append((worker, worker.finish()))
            now = time.monotonic()
            for conn, worker in list(busy.items()):
                if timeout and now - worker.started >= timeout + _KILL_GRACE:
                    del busy[conn]
                    ended.append((worker, worker.kill(timeout)))
            for worker, (elapsed, outcomes) in ended:
                times.append((elapsed, worker.test_id))
                record(worker.test_id, outcomes)
                if worker.proc.is_alive():
                    idle.append(worker)
                    continue
                worker.close()              # died or killed: replace it
                if todo:
                    idle.append(_Worker(context, timeout))
    finally:                                # Ctrl+C, or a bug here
        for worker in busy.values():
            _kill_tree(worker.proc.pid)
            worker.proc.join()
        for worker in idle + list(busy.values()):
            worker.close()


def _record(result, test_id, outcomes):
    """Replay one test's outcomes into the real unittest result."""
    test = _WorkerTest(test_id)
    result.startTest(test)
    if not outcomes:
        result.addSuccess(test)
    for kind, detail in outcomes:
        add = getattr(result, _REPLAY[kind])
        add(test) if detail is None else add(test, detail)
    result.stopTest(test)


def _print_durations(n, phases):
    """Each phase's wall time, then the n slowest tests of the run.

    phases: (name, wall seconds, [(elapsed, test_id)]) per phase that ran. A
    test's time is its own worker's, setUp and tearDown included; the parallel
    phase's wall is set by its slowest tests, the serial one's by their sum.
    """
    print("\nPhases:")
    for name, wall, times in phases:
        print(f"  {wall:7.2f}s  {name:8} {len(times)} tests, "
              f"{sum(t for t, _ in times):.2f}s summed")
    ranked = sorted(((t, name, tid) for name, _, times in phases
                     for t, tid in times), reverse=True)
    print(f"\nSlowest {min(n, len(ranked))} tests:")
    for t, name, tid in ranked[:n]:
        print(f"  {t:7.2f}s  {name:8} {tid}")
    print(flush=True)


def _run_suite(parallel_ids, serial_ids, jobs, timeout, verbosity=2, durations=None,
               serial_jobs=1):
    result = _ReplayResult(_Stream(), True, verbosity)
    started = time.monotonic()
    again = []                              # the ones that failed side by side

    def record(test_id, outcomes):
        _record(result, test_id, outcomes)

    def record_unless_failed(test_id, outcomes):
        if any(kind in ("failures", "errors") for kind, _ in outcomes):
            again.append(test_id)
        else:
            record(test_id, outcomes)

    phases = [("parallel", parallel_ids, jobs, record)]
    # DuperemoveTest.serial tests want the box to themselves: their setup builds
    # a specific physical extent layout, which concurrent I/O disturbs. Held to
    # the end so they don't serialise the rest of the run either.
    if serial_ids and serial_jobs > 1:
        phases.append(("layout", serial_ids, serial_jobs, record_unless_failed))
        phases.append(("serial", again, 1, record))
    elif serial_ids:
        phases.append(("serial", serial_ids, 1, record))
    timed = []
    for name, ids, workers, how in phases:
        if ids is again and again:
            print(f"{len(again)} of {len(serial_ids)} extent-layout tests failed side "
                  f"by side, once more alone: {' '.join(again)}", flush=True)
        times = []
        phase_started = time.monotonic()
        _dispatch(ids, workers, how, times, timeout)
        timed.append((name, time.monotonic() - phase_started, times))

    if durations:
        _print_durations(durations, timed)
    result.printErrors()
    tail = f" (+{len(serial_ids)} serial)" if serial_ids else ""
    result.stream.writeln(result.separator2)
    result.stream.writeln(f"Ran {result.testsRun} tests in "
                          f"{time.monotonic() - started:.2f}s on {jobs} workers{tail}")
    result.stream.writeln()
    if result.wasSuccessful():
        result.stream.writeln(f"OK (skipped={len(result.skipped)})")
        return 0
    result.stream.writeln(f"FAILED (failures={len(result.failures)}, "
                          f"errors={len(result.errors)}, "
                          f"skipped={len(result.skipped)})")
    return 1


def main(argv):
    parser = argparse.ArgumentParser(
        description="Run the oans integration tests.",
        formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    parser.add_argument("-j", "--jobs", type=_jobs, default="auto",
                        help="worker processes, or 'auto' (default: auto)")
    parser.add_argument("--serial-jobs", type=_positive, default=1, metavar="N",
                        help="run the extent-layout tests on N workers, and those "
                             "that fail again alone (default: 1, all alone)")
    parser.add_argument("--shard", type=_shard, default=None, metavar="I/N",
                        help="run only shard I of N (1-based), for splitting a "
                             "slow leg across CI jobs")
    parser.add_argument("--durations", type=_positive, nargs="?", const=20,
                        default=None, metavar="N",
                        help="print each phase's wall time and the N slowest "
                             "tests (default N: 20); write --durations=N "
                             "before test patterns")
    parser.add_argument("--timeout", type=_timeout, metavar="SECS",
                        default=os.environ.get("OANS_TEST_TIMEOUT", DEFAULT_TIMEOUT),
                        help="fail and kill a test running longer than this "
                             f"(default: $OANS_TEST_TIMEOUT or {DEFAULT_TIMEOUT:g}; 0 = none)")
    parser.add_argument("patterns", nargs="*",
                        help="only run tests whose id contains one of these")
    args = parser.parse_args(argv[1:])

    version = subprocess.run([harness.DUPEREMOVE, "--version"],
                             capture_output=True, text=True).stdout.strip()
    print("oans integration tests")
    print(f"  binary : {harness.DUPEREMOVE} ({version})")
    print(f"  scratch: {harness.TEST_ROOT} ({harness.scratch_fstype()})")
    print(f"  reflink: {'yes' if harness.REFLINK else 'no (dedupe tests will skip)'}")
    print(f"  jobs   : {args.jobs}")
    print(f"  timeout: {f'{args.timeout:g}s per test' if args.timeout else 'none'}")
    tsan = _tsan_note()
    if tsan:
        print(f"  sanitize: {tsan}")
    print(flush=True)

    loader = unittest.TestLoader()
    discovered = loader.discover(start_dir=INTEGRATION_DIR, pattern="test_*.py")
    tests = [t for t in _iter_tests(discovered) if _matches(t.id(), args.patterns)]
    serial = [t.id() for t in tests if getattr(t, "serial", False)]
    parallel = [t.id() for t in tests if not getattr(t, "serial", False)]
    if args.shard:
        i, n = args.shard
        # Deal round-robin over each group separately rather than cutting the
        # list in two. Contiguous slices would put whole classes in one shard,
        # and neighbouring tests in a class cost about the same, so the halves
        # come out lopsided. Sharding the serial group too matters most: it runs
        # one-at-a-time, so a shard that got all of it would still pay the full
        # sequential floor and cap the whole split.
        serial = _deal(serial, i, n)
        parallel = _deal(parallel, i, n)
        print(f"  shard  : {i} of {n}\n", file=sys.stderr)
    if serial:
        print(f"  serial : {len(serial)} extent-layout tests held to the end\n",
              flush=True)
    return _run_suite(parallel, serial, args.jobs, args.timeout, durations=args.durations,
                      serial_jobs=args.serial_jobs)


def _iter_tests(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from _iter_tests(item)
        else:
            yield item


if __name__ == "__main__":
    sys.exit(main(sys.argv))
