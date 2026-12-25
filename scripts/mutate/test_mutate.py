#!/usr/bin/env python3
"""Hermetic tests for mutate.py's skip check, lane make arguments and
pre-filter, and for what a bug block only the compiler refused does to a run. No
compiler, no build, no run.

    python3 scripts/mutate/test_mutate.py

A unit test that cannot build its fixture prints a skip line and returns green,
so a mutant only it would catch reads `survived`. Under a full replay's load
fiemap.txt's "a retry recounts" block survived 3 of 3 replays that way (#385).
mutate.py reruns such a survivor: a skip by chance gives way to a clean run's
verdict, a skip the mutant causes stays `survived`, and skips that never stop
and never repeat are `error`. A skip every baseline run had is the
environment's (no FIEMAP on tmpfs) and excuses nothing.
"""

import contextlib
import inspect
import io
import json
import os
import resource
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mutate  # noqa: E402
import mutate_core  # noqa: E402
import replay  # noqa: E402

GREEN = "....\n337 tests, 1353748 assertions, 0 failures\n"
RED = "F\ntest_x failed:\n  at x.c:1\n337 tests, 1 assertions, 1 failures\n"
ADJ = ("\n[fiemap] skipping test_fiemap_map_outgrows_a_short_count: "
       "no two donor chunks were allocated back to back\n")
NO_FIEMAP = ("\n[fiemap] skipping test_fiemap_range: "
             "/dev/shm/oans-fiemap-%s has no FIEMAP\n")
FREED = "\n[skipped: freed memory is not readable here]\n"


def proc(stdout):
    return types.SimpleNamespace(stdout=stdout, stderr="",
                                 returncode=1 if "failed:" in stdout else 0)


class Lane:
    """What the wrappers touch: the harness, and suite runs' output in turn
    (None is a run that timed out)."""

    def __init__(self, outputs=()):
        self.project = types.SimpleNamespace(harness=mutate.OansHarness())
        self.outputs = list(outputs)

    def run_tests(self, timeout):
        out = self.outputs.pop(0)
        return None if out is None else proc(out)


class Core:
    """Stand-ins for the core's baseline and evaluate. Each evaluate is one
    suite run; its output goes through the harness as the core's does."""

    def __init__(self, baseline_output, mutant_outputs):
        self.baseline_output = baseline_output
        self.mutant_outputs = list(mutant_outputs)
        self.evaluated = 0

    def baseline(self, lane, args, log):
        lane.project.harness.parse_output(proc(self.baseline_output))
        return 0.3

    def evaluate(self, lane, mutant, args, original):
        self.evaluated += 1
        failing = lane.project.harness.parse_output(
            proc(self.mutant_outputs.pop(0)))
        return ("caught", failing) if failing else ("survived", [])


class Patched(unittest.TestCase):
    def setUp(self):
        saved = (mutate._core_baseline, mutate._core_evaluate,
                 mutate_core.baseline, mutate_core.evaluate,
                 list(mutate.skipped_survivors), list(mutate.compiler_blocks))

        def restore():
            (mutate._core_baseline, mutate._core_evaluate,
             mutate_core.baseline, mutate_core.evaluate) = saved[:4]
            mutate.skipped_survivors[:] = saved[4]
            mutate.compiler_blocks[:] = saved[5]
        self.addCleanup(restore)
        mutate.skipped_survivors.clear()
        mutate.compiler_blocks.clear()
        self.args = types.SimpleNamespace(test_timeout=20)
        # The notes the wrappers print would read as real ones in make lint.
        quiet = contextlib.redirect_stdout(io.StringIO())
        quiet.__enter__()
        self.addCleanup(quiet.__exit__, None, None, None)

    def run_one(self, baseline_outputs, mutant_outputs):
        """baseline_outputs: the core's run, then any reruns for skips."""
        core = Core(baseline_outputs[0], mutant_outputs)
        mutate._core_baseline, mutate._core_evaluate = core.baseline, core.evaluate
        lane = Lane(baseline_outputs[1:])
        mutate.baseline(lane, self.args, lambda line: None)
        verdict, why = mutate.evaluate(lane, {"name": "m"}, self.args, "")
        return verdict, why, core.evaluated


class SkippedTests(unittest.TestCase):
    def test_each_shape_is_read(self):
        got = mutate.skipped_tests(ADJ + NO_FIEMAP % "a" + FREED + GREEN)
        self.assertEqual(sorted(got), sorted([
            "test_fiemap_map_outgrows_a_short_count", "test_fiemap_range",
            "[skipped: freed memory is not readable here]"]))

    def test_a_path_in_the_reason_keeps_the_key(self):
        self.assertEqual(mutate.skipped_tests(NO_FIEMAP % "a").keys(),
                         mutate.skipped_tests(NO_FIEMAP % "b").keys())

    def test_other_output_is_not_a_skip(self):
        # The suite prints this one itself, from the scan walker's tests.
        out = "Out of memory queueing a directory; skipping it\n" + GREEN
        self.assertEqual(mutate.skipped_tests(out), {})


class Verdicts(Patched):
    def test_a_survivor_without_a_skip_is_not_rerun(self):
        self.assertEqual(self.run_one([GREEN], [GREEN]), ("survived", [], 1))

    def test_a_chance_skip_gives_way_to_a_clean_rerun(self):
        self.assertEqual(self.run_one([GREEN], [ADJ + GREEN, GREEN]),
                         ("survived", [], 2))

    def test_a_rerun_that_catches_it_says_caught(self):
        verdict, _, runs = self.run_one([GREEN], [ADJ + GREEN, ADJ + RED])
        self.assertEqual((verdict, runs), ("caught", 2))

    def test_a_skip_the_mutant_causes_is_a_survivor(self):
        # fiemap_count_extents() counting high: "counts this layout right".
        verdict, _, runs = self.run_one([GREEN], [ADJ + GREEN] * 3)
        self.assertEqual((verdict, runs), ("survived", 3))
        self.assertEqual(mutate.skipped_survivors, [])

    def test_skips_that_never_stop_and_never_repeat_are_an_error(self):
        verdict, why, runs = self.run_one(
            [GREEN], [ADJ + GREEN, NO_FIEMAP % "x" + GREEN, FREED + GREEN])
        self.assertEqual((verdict, runs), ("error", 3))
        self.assertIn("test_fiemap_map_outgrows_a_short_count", why[0])
        self.assertEqual(mutate.skipped_survivors, ["m"])

    def test_a_caught_mutant_is_not_rerun(self):
        verdict, _, runs = self.run_one([GREEN], [ADJ + RED])
        self.assertEqual((verdict, runs), ("caught", 1))


class Baseline(Patched):
    def test_a_skip_every_baseline_run_had_excuses_nothing(self):
        out = NO_FIEMAP % "x" + GREEN
        verdict, _, runs = self.run_one([out, out, out], [NO_FIEMAP % "y" + GREEN])
        self.assertEqual((verdict, runs), ("survived", 1))

    def test_a_skip_the_baseline_had_once_still_counts(self):
        # The baseline's fixture was unlucky in its first run only.
        verdict, _, _ = self.run_one(
            [ADJ + GREEN, GREEN], [ADJ + GREEN, NO_FIEMAP % "x" + GREEN, FREED + GREEN])
        self.assertEqual(verdict, "error")

    def test_an_extra_run_that_times_out_fails_the_baseline(self):
        with self.assertRaisesRegex(RuntimeError, "baseline run 2 timed out"):
            self.run_one([ADJ + GREEN, None], [GREEN])

    def test_an_extra_run_that_goes_red_fails_the_baseline(self):
        with self.assertRaisesRegex(RuntimeError, "baseline run 3 failed"):
            self.run_one([ADJ + GREEN, ADJ + GREEN, ADJ + RED], [GREEN])


class Wiring(Patched):
    def test_the_core_dispatches_to_the_wrappers(self):
        mutate.install_checks()
        self.assertIs(mutate_core.baseline, mutate.baseline)
        self.assertIs(mutate_core.evaluate, mutate.evaluate)
        # run_mutants looks `evaluate` up when it calls it: a chance skip that
        # never stops reaches its results as `error`.
        core = Core(GREEN, [ADJ + GREEN, NO_FIEMAP % "x" + GREEN, FREED + GREEN])
        mutate._core_evaluate = core.evaluate
        lane = Lane()
        results = mutate_core.run_mutants([lane], [{"name": "m"}], self.args,
                                          lambda line: None, "")
        self.assertEqual(results[0]["verdict"], "error")
        # lanes_for needs real lanes; that it names `baseline` as a global,
        # not a default argument or a local, is what makes the swap reach it.
        code = inspect.unwrap(mutate_core.lanes_for).__code__
        self.assertIn("baseline", code.co_names)

    def test_a_skip_error_fails_a_run_the_core_passed(self):
        self.assertEqual(mutate.exit_status(0), 0)
        mutate.skipped_survivors.append("m")
        self.assertEqual(mutate.exit_status(0), 1)
        self.assertEqual(mutate.exit_status(None), 1)
        self.assertEqual(mutate.exit_status(2), 2)


class CompilerOnly(Patched):
    """Every bug block once scored `compiler` (gcc 16 refused the pre-filter's
    -MP) and the replay passed without having run a test."""

    def evaluate(self, bugs):
        mutate._core_evaluate = lambda *a: ("compiler", [])
        self.args.bugs = bugs
        return mutate.evaluate(Lane(), {"name": "m"}, self.args, "")[0]

    def test_a_block_only_the_compiler_refused_fails_the_run(self):
        self.assertEqual(self.evaluate("bugs.txt"), "compiler")
        self.assertEqual(mutate.compiler_blocks, ["m"])
        self.assertEqual(mutate.exit_status(0), 1)
        self.assertEqual(mutate.exit_status(2), 2)

    def test_a_sweep_expects_invalid_mutants(self):
        self.evaluate(None)
        self.assertEqual(mutate.exit_status(0), 0)


class SyntaxFilter(unittest.TestCase):
    def test_no_dependency_flag_is_left_without_mmd(self):
        with tempfile.TemporaryDirectory() as d:
            entry = {"directory": d, "file": "x.c",
                     "command": "cc -Isrc -MMD -MP -MF x.d -c x.c -o x.o"}
            with open(os.path.join(d, "compile_commands.json"), "w") as f:
                json.dump([entry], f)
            lane = mutate_core.Lane.__new__(mutate_core.Lane)
            lane.syntax_file, lane.build, lane.dir = "x.c", d, d
            self.assertEqual(lane._syntax_command()["argv"],
                             ["cc", "-fsyntax-only", "-Isrc", "x.c"])

    def test_a_filter_that_refuses_the_unmutated_source_is_an_error(self):
        lane = types.SimpleNamespace(
            syntax_cmd={}, target="x.c", run_syntax_check=lambda t:
            types.SimpleNamespace(returncode=1, stderr="cc1: error: -MP\n"))
        args = types.SimpleNamespace(quick_reject=True, build_timeout=1)
        mutate.check_syntax_filter(lane, args)      # no filter, nothing to ask
        lane.syntax_cmd = {"argv": []}
        with self.assertRaisesRegex(RuntimeError, "cc1: error: -MP"):
            mutate.check_syntax_filter(lane, args)
        args.quick_reject = False
        mutate.check_syntax_filter(lane, args)


class LaneMakeArgs(unittest.TestCase):
    """CI exports WERROR=1 and lanes copy the environment: a mutant leaving a
    variable unused scored `compiler` with no test run (33 blocks, #416)."""

    def werror(self, argv):
        return [a for a in mutate.lane_make_args(argv)
                if a.startswith("WERROR=")]

    def test_lanes_clear_werror(self):
        self.assertEqual(self.werror([]), ["WERROR="])

    def test_a_caller_cflags_still_clears_werror(self):
        self.assertEqual(self.werror(["--make-arg", "CFLAGS=-O1"]), ["WERROR="])

    def test_a_caller_werror_comes_later_and_wins(self):
        self.assertEqual(self.werror(["--make-arg=WERROR=1"]),
                         ["WERROR=", "WERROR=1"])


class NamedTestsFirst(unittest.TestCase):
    """replay.py: the tests a block names, then the suite if they pass."""

    BUGS = ("# file: src/x.c\n\n"
            "# one\n# Caught by test_a and test_b.\n<<<\nold\n===\n>>>\n\n"
            "# two\n# Caught by the same test.\n<<<\n# test_c\n===\nnew\n>>>\n\n"
            "# three\n<<< additive\nold\n===\nold test_d\n>>>\n")

    def test_the_names_come_from_the_comment_of_the_block(self):
        with tempfile.NamedTemporaryFile("w", suffix=".txt") as f:
            f.write(self.BUGS)
            f.flush()
            self.assertEqual(replay.named_tests(f.name),
                             [["test_a", "test_b"], ["test_a", "test_b"], []])
            self.assertEqual(len(mutate_core.parse_bug_file(f.name)), 3)

    def runs(self, first, results):
        """The arguments of each run of ./test, and what the lane answers."""
        lane = replay.Lane.__new__(replay.Lane)
        lane.first, asked, results = first, [], list(results)

        def run(self, timeout):
            asked.append(self.test_args)
            return results.pop(0)
        with mock.patch.object(mutate_core.Lane, "run_tests", run):
            return asked, lane.run_tests(20)

    def test_the_suite_is_asked_only_when_they_pass(self):
        green, red = proc(GREEN), proc(RED)
        self.assertEqual(self.runs(("test_a",), [red]),
                         ([["--stop", "test_a"]], red))
        self.assertEqual(self.runs(("test_a",), [None]),
                         ([["--stop", "test_a"]], None))
        for last in (green, red):
            self.assertEqual(self.runs(("test_a",), [green, last]),
                             ([["--stop", "test_a"], ["--stop"]], last))
        self.assertEqual(self.runs((), [green]), ([["--stop"]], green))


class CrashReports(unittest.TestCase):
    def test_a_mutant_runs_with_the_limit_that_starts_no_crash_handler(self):
        # In a child: the limit would stay lowered for the other tests. Asked
        # through the core's name, as run() and replay.py do.
        code = ("import resource, mutate_core, mutate; "
                "mutate_core.drop_core_dumps(); "
                "print(resource.getrlimit(resource.RLIMIT_CORE)[0])")
        here = os.path.dirname(os.path.abspath(mutate.__file__))
        out = subprocess.run([sys.executable, "-c", code], cwd=here, text=True,
                             stdout=subprocess.PIPE, check=True).stdout
        hard = resource.getrlimit(resource.RLIMIT_CORE)[1]
        self.assertEqual(int(out), 0 if hard == 0 else 1)


if __name__ == "__main__":
    unittest.main(verbosity=0)
