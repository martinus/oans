#!/usr/bin/env python3
"""Hermetic tests for agent-timing.py's churn parsers. No session, no build.

A churn table that miscounts reads exactly like a session that went well: a
gate run it does not recognise is no rerun, a report it misreads is an agent
that finished. Each case below is a shape seen in a real session's
transcripts (27410886: 9 fix rounds, 2 re-reviews, an implementer that ended
with "Still running; ending the turn until the background job notifies me").
"""

import contextlib
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("agent_timing", HERE / "agent-timing.py")
at = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(at)

T0 = 1_765_000_000


def stamp(t):
    return at.dt.datetime.fromtimestamp(T0 + t, at.dt.timezone.utc).isoformat().replace("+00:00", "Z")


def user(t, text, **kw):
    return dict(type="user", timestamp=stamp(t), message={"role": "user", "content": text}, **kw)


def use(t, uid, name, mid=None, **inp):
    return dict(type="assistant", timestamp=stamp(t),
                message={"id": mid or "m" + uid, "content": [
                    {"type": "tool_use", "id": uid, "name": name, "input": inp}]})


def result(t, uid, text, err=False):
    return dict(type="user", timestamp=stamp(t), message={"content": [
        {"type": "tool_result", "tool_use_id": uid, "content": text, "is_error": err}]})


def say(t, mid, text, stop="end_turn"):
    return dict(type="assistant", timestamp=stamp(t),
                message={"id": mid, "stop_reason": stop, "content": [{"type": "text", "text": text}]})


def bash(t, uid, cmd, out, err=False, end=None, **kw):
    return [use(t, uid, "Bash", command=cmd, **kw), result(end if end is not None else t + 1, uid, out, err)]


def write(path, lines):
    with open(path, "w") as f:
        for o in lines:
            f.write(json.dumps(o) + "\n")


def call(name="Bash", out="", **inp):
    return {"name": name, "inp": inp, "out": out, "err": True, "start": 0.0, "end": 1.0}


class Parsers(unittest.TestCase):
    def test_branch_from_each_brief_shape(self):
        self.assertEqual("feat-a", at.branch_of("Worktree /w, branch `feat-a` (from origin/main)."))
        self.assertEqual("scan-trims", at.branch_of("cd /r/.claude/worktrees/scan-trims && make"))
        self.assertEqual("fix/thing", at.branch_of("Review branch fix/thing."))
        # A one-letter placeholder and a plain word are no branch.
        self.assertIsNone(at.branch_of("the branch `x` and the branch is green"))

    def test_report_markers(self):
        report = "Two commits are pushed (head `1a2b3c4`); scripts/gates.sh passes."
        self.assertFalse(at.lacks_report("implementer", [(1, report)]))
        self.assertTrue(at.lacks_report("implementer", [(1, report), (2, "Still running; "
                                         "ending the turn until the background job notifies me.")]))
        self.assertTrue(at.lacks_report("implementer", []))
        self.assertTrue(at.lacks_report("implementer", [(1, "Done.")]))
        self.assertFalse(at.lacks_report("reviewer", [(1, "I found no bugs on `x`.")]))
        # "waiting" deep inside a long report is part of the report.
        self.assertFalse(at.lacks_report("reviewer", [(1, "I found one bug. " + "x" * 300 + " waiting")]))
        self.assertTrue(at.lacks_report("reviewer", [(1, "Waiting for the A/B run; no bug so far.")]))
        self.assertFalse(at.lacks_report("general-purpose", []))

    def test_kinds(self):
        k = lambda cmd: at.kind_of("Bash", {"command": cmd})
        self.assertEqual("mutation", k("(scripts/mutate/mutate.py --bugs a) & scripts/mutate/mutate.py --bugs b & wait"))
        self.assertEqual("git/gh", k("git commit -m 'Do not wait until the lock is free'"))
        self.assertEqual("wait", k("until grep -q done log; do sleep 5; done"))
        self.assertEqual("wait", k("for i in $(seq 50); do grep -q done log && break; sleep 10; done"))
        self.assertEqual("wait", k("tail --pid=123 -f /dev/null"))
        self.assertEqual("mutation", k("scripts/mutate/sweep.py"))
        self.assertEqual("random trees", k("timeout 590 python3 sweep.py --bins new,fix -n 900"))
        self.assertEqual("random trees", k("scripts/fresh-sweep.py -n 1500 --partial"))
        self.assertEqual("valgrind", k("make integration-valgrind 2>&1 | tail"))
        self.assertIn("mutate --diff in a loop",
                      at.hand_rolled("for f in a b; do\n python3 scripts/mutate/mutate.py --file src/$f.c --diff; done"))

    def test_long_checks(self):
        ran = lambda cmd: sorted(k for k, v in at.long_checks([call(command=cmd)]).items() if v)
        self.assertEqual(["gates.sh, all legs"], ran("scripts/gates.sh --ab 2>&1 | tail"))
        self.assertEqual([], ran("scripts/gates.sh --legs clang; scripts/gates.sh --status"))
        self.assertEqual([], ran("sed -n 1,60p scripts/gates.sh; grep x scripts/bench.py; "
                                 "git diff -- scripts/mutate/sweep.py; scripts/fresh-sweep.py --help"))
        self.assertEqual(["mutant sweep"], ran("python3 scripts/mutate/sweep.py --file src/a.c"))
        self.assertEqual(["random trees"], ran("source x\ntimeout 90 scripts/fresh-sweep.py --grow"))
        self.assertEqual(["random trees"], ran("python3 sweep.py --bins new -n 900 -j 30"))
        self.assertEqual(["gates.sh, all legs", "integration-valgrind"],
                         ran("scripts/gates.sh && make integration-valgrind"))
        self.assertIn("mutate --bugs in a loop", at.hand_rolled(
            "for f in a b; do\n scripts/mutate/mutate.py --bugs $f.txt; done"))

    def test_fail_causes(self):
        cases = {
            "PR from a detached HEAD": call("mcp__t3-code__pull_request_create",
                                            "Git manager failed in runPrStep: Cannot create a pull request from detached HEAD."),
            "unknown task id": call("mcp__t3-code__t3_background_wait",
                                    '{"message":"None of these IDs is running background work"}'),
            "cwd gone": call(out='Working directory "/r/.claude/worktrees/gone" no longer exists, so this command was not run'),
            "no active turn": call(out="Claude V2 adapter has no active turn for this tool request."),
            "permission/denied": call(out="Claude Code's removal safety check denied this command"),
            "Read: no such file": call("Read", "File does not exist. Note: your current working directory is /r."),
            "timed out": call(out="Command did not complete within its 600s timeout and was moved to the background"),
            "other": call("mcp__t3-code__html_preview", "frames.html is not a readable HTML file"),
            # Whatever a failing command printed, it is a plain non-zero exit.
            "non-zero exit": call(out="Exit code 1\ncp: permission denied"),
        }
        for want, c in cases.items():
            self.assertEqual(want, at.fail_cause(c), c["out"])

    def test_resume_kinds(self):
        k = lambda text, **o: at.resume_kind(o, text)
        self.assertEqual("agent notification", k("<task-notification>\n<task-id>a1b2c3</task-id>"))
        self.assertEqual("background job", k("<task-notification>\n<task-id>blijoajju</task-id>"))
        self.assertEqual("PR/CI update", k("Update on pull request #12 (https://github.com/o/r/pull/12)"))
        self.assertEqual("T3 delegated task", k("Delegated task node:delegated-task:command finished"))
        self.assertEqual("compaction", k("This session is being continued", isCompactSummary=True))
        self.assertEqual("user command", k("<command-name>/compact</command-name>"))
        self.assertEqual("user", k("merge it"))

    def test_code_of_drops_prose_and_keeps_scripts(self):
        self.assertNotIn("until", at.code_of("cat > $S/pr.md <<'EOF'\nwait until green\nEOF\ngh pr create"))
        self.assertNotIn("until", at.code_of("gh pr create --body-file - <<EOF\nuntil\nEOF\n"))
        self.assertNotIn("until", at.code_of('git commit -qm "poll until done" && make'))
        self.assertIn("drop_caches", at.code_of("cat > $S/run.sh <<'EOF'\necho 3 > /proc/sys/vm/drop_caches\nEOF"))

    def test_hand_rolled(self):
        self.assertEqual(["drop_caches"], at.hand_rolled("sync; echo 3 | sudo tee /proc/sys/vm/drop_caches"))
        self.assertEqual(["poll loop"], at.hand_rolled("while ! test -f done; do sleep 5; done"))
        self.assertEqual(["base/variant binary"],
                         at.hand_rolled("git worktree add -q --detach $S/base origin/main && make -C $S/base"))
        self.assertEqual(["cp --reflink hashfile"], at.hand_rolled("cp --reflink=always h.db snap.db"))
        self.assertEqual(["pty capture"], at.hand_rolled("python3 $S/ptyrun.py 140 ./oans -d"))
        self.assertEqual([], at.hand_rolled('git commit -m "until the scan ends" && make'))

    def test_brief_wait(self):
        self.assertTrue(at.brief_wait("run long ones with run_in_background and end your turn to be woken"))
        self.assertTrue(at.brief_wait("and wait for the completion notice"))
        self.assertIsNone(at.brief_wait("never end your turn to wait for a background job"))
        self.assertIsNone(at.brief_wait("Run everything in the foreground."))

    def test_read_targets(self):
        r = lambda cmd: at.read_targets({"name": "Bash", "inp": {"command": cmd}})
        self.assertEqual(["a", "b"], r("cat a b 2>/dev/null | head -5"))
        self.assertEqual(["src/a.c", "src/b.c"], r("sed -n '1,20p' src/a.c; head -n 30 src/b.c"))
        self.assertEqual(["/w/src/x.c"], r("cd /w && cat src/x.c"))
        self.assertEqual(["a"], r("cat a > b"))
        self.assertEqual(["a", "c"], r("cat a 2> err c"))
        self.assertEqual([], r("cat > x.md <<'EOF'\nhi\nEOF"))
        self.assertEqual([], r("head -c 100 /dev/urandom > f"))
        self.assertEqual(["/f"], at.read_targets({"name": "Read", "inp": {"file_path": "/f"}}))

    def test_gate_runs(self):
        calls = at.load_lines([
            *bash(0, "g0", "grep -n stamp scripts/gates.sh", "87:stamp=..."),
            *bash(1, "g1", "scripts/gates.sh --status", "gates: tree aaaaaaaaaaaa has no passing run"),
            *bash(2, "g2", "cd /w && source scripts/devenv.sh && timeout 598 scripts/gates.sh --ab 2>&1 | tail -30",
                  "gates: tree aaaaaaaaaaaa = HEAD 1234567, base 7654321\ngates: FAIL (190s)", end=192),
            *bash(200, "g3", "scripts/gates.sh --legs asan 2>&1 | tail -5", "gates: PASS (9s)"),
            *bash(210, "g4", "scripts/gates.sh > $S/g.log 2>&1", "Command running in background with ID: b1",
                  run_in_background=True),
            *bash(400, "g5", "tail -3 $S/g.log", "gates: tree bbbbbbbbbbbb = HEAD 1\ngates: PASS (180s)"),
            # A Bash timeout the agent set, and one of its own.
            *bash(500, "g6", "scripts/gates.sh", "Command did not complete within its 400s timeout", end=900),
            *bash(900, "g7", "timeout 300 scripts/gates.sh", "Exit code 124", end=1200),
        ])["calls"]
        runs = at.gate_runs(calls)
        self.assertEqual(5, len(runs))
        ab, legs, bg, cut, cut2 = runs
        self.assertTrue(cut2["cut"])
        self.assertEqual((["ab"], None, "aaaaaaaaaaaa", "FAIL", 190), (ab["flags"], ab["legs"], ab["tree"], ab["status"], ab["secs"]))
        self.assertEqual(("asan", "PASS"), (legs["legs"], legs["status"]))
        self.assertEqual(("bbbbbbbbbbbb", "PASS", 180), (bg["tree"], bg["status"], bg["secs"]))
        self.assertTrue(cut["cut"])
        self.assertFalse(ab["cut"])

    def test_weaker_passes(self):
        run = lambda flags, status, legs=None: {"flags": flags, "status": status, "legs": legs}
        fail, plain = run(["ab"], "FAIL"), run([], "PASS")
        self.assertEqual([(fail, plain)], at.weaker_passes([fail, plain]))
        # The failed leg alone, then the whole run again: the documented way.
        self.assertEqual([], at.weaker_passes([fail, run([], "PASS", "asan"), run(["ab"], "PASS")]))
        self.assertEqual([], at.weaker_passes([fail, run(["ab", "perf"], "PASS")]))

    def test_load_counts_a_split_message_once(self):
        # One message spans several lines; each may carry its stop_reason.
        t = at.load_lines([say(1, "m1", "Two commits ", stop=None), say(2, "m1", "are pushed."),
                           say(2, "m1", "")])
        self.assertEqual([(T0 + 2, "Two commits are pushed.")], t["ends"])


class Session(unittest.TestCase):
    """A whole session: a main thread, an implementer that ends without a
    report and a re-reviewer, through churn() and the command line."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        s = os.path.join(cls.tmp.name, "sess")
        os.makedirs(os.path.join(s, "subagents"))
        cls.sdir = s
        brief = "Worktree /r/.claude/worktrees/feat-a, branch `feat-a`. Use run_in_background and end your turn."
        write(s + ".jsonl", [
            user(0, "do the issues"),
            use(1, "u1", "Agent", description="Implement feat", prompt=brief),
            result(1, "u1", "agentId: aimpl"),
            use(1, "u0", "SendMessage", to="aimpl", message="also do Y"),  # before it finished
            result(1, "u0", "queued"),
            say(2, "m2", "Launched."),
            user(100, "<task-notification>\n<task-id>aimpl</task-id>\n<status>completed</status>"),
            use(101, "u2", "SendMessage", to="aimpl", message="fix the nit"),
            result(101, "u2", "queued"),
            *bash(102, "u3", "scripts/gates.sh --ab 2>&1 | tail", "gates: tree aaaaaaaaaaaa = HEAD 1\ngates: FAIL (190s)", end=300),
            *bash(301, "u4", "scripts/gates.sh 2>&1 | tail", "gates: tree aaaaaaaaaaaa = HEAD 1\ngates: PASS (90s)", end=400),
            use(401, "u8", "SendMessage", to="aidle", message="also Y"),  # before it ended
            result(401, "u8", "queued"),
            use(402, "u5", "mcp__t3-code__pull_request_create", title="x"),
            result(403, "u5", "Git manager failed in runPrStep: Cannot create a pull request from detached HEAD.", err=True),
            use(404, "u6", "mcp__t3-code__delegate_task", title="Fix c", role="implementation",
                task="Worktree /r/.claude/worktrees/feat-c. Fix c."),
            use(404, "u9", "mcp__t3-code__delegate_task", title="elsewhere", task="Fix d."),
            result(405, "u6", "started"),
            say(410, "m10", "Waiting."),
            {"type": "system", "subtype": "compact_boundary", "timestamp": stamp(450)},
            user(460, "This session is being continued", isCompactSummary=True),
            use(461, "u7", "Read", file_path="/r/src/a.c"),
            result(461, "u7", "..."),
            say(462, "m12", "Read it."),
            user(500, "Update on pull request #1 (https://github.com/o/r/pull/1)"),
            say(501, "m13", "CI is green."),
            user(1000, "merge it"),
            say(1001, "m14", "Merged."),
            user(2000, "next"),     # after a user stepped in: no longer waiting on it
        ])
        write(os.path.join(s, "subagents", "agent-aimpl.jsonl"), [
            user(1, brief),
            *bash(2, "s1", "python3 scripts/mutate/mutate.py --file src/a.c --diff origin/main", "3 survived"),
            *bash(4, "s2", "cat src/a.c", "x"), *bash(6, "s3", "cat src/a.c", "x"), *bash(8, "s4", "cat src/a.c", "x"),
            *bash(10, "s5", "echo 3 | sudo tee /proc/sys/vm/drop_caches", "3"),
            # Two runs whose tree line `tail` cut off: no rerun on a known tree.
            *bash(20, "s6", "scripts/gates.sh 2>&1 | tail -1", "gates: PASS (80s)", end=100),
            *bash(30, "s7", "scripts/gates.sh 2>&1 | tail -1", "gates: PASS (80s)", end=110),
            say(99, "e1", "Still running; ending the turn until the background job notifies me."),
            user(102, "The coordinator sent a message while you were working: fix the nit"),
        ])
        json.dump({"agentType": "implementer", "description": "Implement feat"},
                  open(os.path.join(s, "subagents", "agent-aimpl.meta.json"), "w"))
        write(os.path.join(s, "subagents", "agent-arev.jsonl"), [
            user(200, "Review branch `feat-a` again."),
            *bash(201, "r1", "python3 scripts/mutate/mutate.py --file src/a.c --diff", "0 survived"),
            say(250, "e2", "I found no bugs on `feat-a`."),
        ])
        json.dump({"agentType": "reviewer", "description": "Re-review feat-a"},
                  open(os.path.join(s, "subagents", "agent-arev.meta.json"), "w"))
        # Ends waiting while the main thread idles, and nobody asks after it.
        write(os.path.join(s, "subagents", "agent-aidle.jsonl"), [
            user(300, "Worktree /r/.claude/worktrees/feat-b."),
            say(405, "e3", "Waiting for the bench run to finish."),
        ])
        json.dump({"agentType": "implementer", "description": "Implement idle"},
                  open(os.path.join(s, "subagents", "agent-aidle.meta.json"), "w"))
        sender = at.T3_SENDER + ' "1" sent this message, not the user.]\n\n'
        write(os.path.join(cls.tmp.name, "child.jsonl"), [
            {"type": "queue-operation"},
            user(406, sender + "Act as the implementation sub-agent.\n\n"
                 "Worktree /r/.claude/worktrees/feat-c. Fix c."),
            *bash(407, "c1", "scripts/mutate/sweep.py", "0 not noticed"),
            user(410, sender + "Also z."),              # steered a running turn
            say(420, "c2", "Pushed 1a2b3c4d; gates pass."),
            user(500, sender + "The review found a bug."),
            say(540, "c3", "Pushed 2a2b3c4d; gates pass."),
            user(550, "This session is being continued", isCompactSummary=True),
        ])
        # A session that only quotes the brief is not the child.
        write(os.path.join(cls.tmp.name, "a-quote.jsonl"), [
            user(600, "Why did you write: Worktree /r/.claude/worktrees/feat-c. Fix c.")])
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            at.churn(s, 15)
        cls.out = buf.getvalue()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def section(self, title):
        part = self.out.split("== " + title, 1)[1]
        return part.split("\n== ", 1)[0]

    def test_agent_without_report(self):
        s = self.section("agents without a report")
        self.assertIn("Implement feat", s)
        self.assertIn("Still running", s)
        self.assertIn("Implement idle", s)
        self.assertNotIn("Re-review", s)

    def test_per_branch(self):
        row = [l.split() for l in self.section("per branch").splitlines() if l.strip().startswith("feat-a")]
        # impl, review, re-review, fix rounds, sweeps by implementers, by reviewers
        self.assertEqual([["feat-a", "1", "1", "1", "1", "1", "1"]], row)
        self.assertIn("2 fix rounds, 1 re-reviews", self.out)

    def test_t3_delegate_is_an_agent(self):
        row = [l.split() for l in self.section("per branch").splitlines() if l.strip().startswith("feat-c")]
        self.assertEqual([["feat-c", "1", "0", "0", "1", "1", "0"]], row)
        self.assertNotIn("Fix c", self.section("agents without a report"))

    def test_gates(self):
        s = self.section("gate runs")
        self.assertIn("reruns on an unchanged tree: 1", s)
        self.assertIn("aaaaaaaaaaaa", s)
        self.assertIn("never rerun in full: 1", s)
        self.assertIn("--ab FAIL -> plain PASS", s)
        self.assertIn("full runs in the main thread: 2", s)
        self.assertIn("2 full runs whose tree line a `tail` cut off", s)

    def test_failed_calls(self):
        s = self.section("failed calls")
        self.assertRegex(s, r"PR from a detached HEAD\s+1\s+1")
        self.assertEqual(3, len(s.strip().splitlines()), s)   # title, header, one cause

    def test_main_idle(self):
        s = self.section("main-thread idle")
        self.assertRegex(s, r"user\s+2\s+24m58s")             # 501 -> 1000, 1001 -> 2000
        self.assertRegex(s, r"agent notification\s+1\s+1m38s")  # 2 -> 100
        self.assertRegex(s, r"PR/CI update\s+1\s+0m38s")
        self.assertRegex(s, r"compaction\s+1\s+0m50s")
        # 410 -> 460, 462 -> 500 and 501 -> 1000, all after it ended at 405.
        self.assertIn("ended without a report: Implement idle: 9m47s idle, longest gap 8m19s (ended by user)", s)
        # The SendMessage at 101 answered the one that ended at 99.
        self.assertNotIn("Implement feat:", s)

    def test_compactions_and_reads(self):
        self.assertRegex(self.section("compactions"), r"main thread\s+main\s+1x\s+/r/src/a.c")
        self.assertRegex(self.section("repeated reads"), r"3x\s+Implement feat\s+src/a.c")

    def test_long_checks_over_all_agents(self):
        self.assertRegex(self.section("long checks"), r"gates.sh, all legs +4 +2 +7m")

    def test_hand_rolled_briefs_blind_spot(self):
        self.assertRegex(self.section("hand-rolled"), r"drop_caches\s+1\s+1")
        self.assertIn("1 Agent prompts match", self.section("briefs"))
        self.assertIn("1 mcp__t3-code__delegate_task calls without", self.section("blind spot"))

    def test_command_line(self):
        run = lambda *a: subprocess.run([sys.executable, str(HERE / "agent-timing.py"), self.sdir, *a],
                                        capture_output=True, text=True, check=True).stdout
        self.assertIn("# churn", run())
        self.assertRegex(run(), r"(?m)^Fix c +implementer +2m24s")
        plain = run("--no-churn")
        self.assertNotIn("# churn", plain)
        self.assertIn("slowest 15 calls:", plain)


if __name__ == "__main__":
    # Quiet on success, like the other self-tests, and a real exit status.
    buf = io.StringIO()
    tests = unittest.TestLoader().loadTestsFromModule(sys.modules[__name__])
    result_ = unittest.TextTestRunner(verbosity=2, stream=buf).run(tests)
    if not result_.wasSuccessful():
        sys.stderr.write(buf.getvalue())
        sys.exit(1)
    print(f"agent-timing-selftest: {result_.testsRun} tests, churn parsers on a fixture session")
