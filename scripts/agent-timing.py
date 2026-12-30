#!/usr/bin/env python3
"""Where a Claude Code session's subagents spent their time, and its churn.

    scripts/agent-timing.py SESSION [--main] [--top N] [--agent ID] [--no-churn]

SESSION is a session's transcript directory or its `.jsonl`
(`~/.claude/projects/<project>/<session-id>[.jsonl]`), or a bare session id,
looked up under `~/.claude/projects/*/`. The subagents' transcripts are in
`<session>/subagents/agent-*.jsonl`, each with a `.meta.json` naming its type
and description. `--main` adds the main thread's own transcript.

A T3 delegated task (`mcp__t3-code__delegate_task`) is a session of its own
beside this one. It is found by its brief, which its first message holds word
for word, and counts as an agent: role `implementation` as an implementer,
`review` as a reviewer.

For each agent it prints:
- wall: first to last timestamp;
- tool: the union of its tool calls' intervals (parallel calls count once);
- idle: gaps after the agent ended a turn, until a notification resumed it
  (a background job it waited on);
- model: the rest, thinking and writing;
- tool time by kind (gates, bench, mutation, build, tests, git/gh, ...);
- failed calls (tool_result is_error), and commands run more than once.

Then the slowest calls over all agents, and totals by kind.

Then the churn report (skip it with `--no-churn`), over every transcript of
the session, main thread included, whatever `--main` and `--agent` say:
- agents without a report: an implementer or reviewer whose last turn end
  has no report marker or starts by waiting; and turn ends per agent;
- per branch (from the brief): implementers, reviewers, re-reviews, fix
  rounds (a message to an agent after it finished its first turn) and
  survivor sweeps (`sweep.py`, `mutate.py --diff`) by implementers and
  reviewers;
- gate runs: reruns on an unchanged tree (`gates: tree <hash>`), a FAIL
  followed by a pass with fewer flags and no full rerun, runs over 300 s or
  cut off at the Bash limit, full runs in the main thread;
- long checks (LONG_CHECKS): calls, agents and time, over the session: one
  repeated by each agent in turn shows nowhere else;
- failed calls by cause (FAIL_CAUSES), with one example each;
- main-thread idle by what resumed it (user, agent or background-job notice,
  PR/CI update, T3 delegated task, compaction), and the idle spent after an
  agent ended without a report;
- compactions per transcript, and the files re-read in the 10 calls after;
- repeated reads of one file in one agent (Read, cat, head, sed -n);
- hand-rolled patterns (HAND_ROLLED), calls and agents each: script
  candidates;
- Agent briefs that tell an agent to wait on a background job (BRIEF_WAIT);
- the blind spot: `mcp__t3-code__delegate_task` calls whose transcript was
  not found (another provider or machine).

Reads only the transcripts; needs nothing but the standard library.
`scripts/test_agent_timing.py` (in `make lint`) pins the parsers. The issues
skill runs it when its loop ends (`.claude/skills/issues/SKILL.md`, When it
is over).
"""

import argparse
import collections
import datetime as dt
import glob
import itertools
import json
import os
import re
import shlex
import sys

# The first that matches names the call. A shell `wait` for jobs the same call
# started is not waiting: the jobs name it.
KINDS = [
    ("wait", r"tail --pid|\b(while|until) [^\n]*;?\s*do\b[^\n]*\bsleep\b|"
             r"\bfor [^\n]*;?\s*do\b[^\n]*\bsleep [1-9]\d"),
    ("gates", r"scripts/gates\.sh"),
    ("bench", r"scripts/(bench[-\w]*|rss-trace)\.py|/var/tmp/oans-bench/|heaptrack|/usr/bin/time|perf (record|stat)"),
    ("mutation", r"mutate\.py|mutate/sweep\.py|mutation-replay|replay\.py"),
    # A review's own sweep.py too: 45 minutes of one read as mutation time.
    ("random trees", r"sweep\.py|make fresh-sweep"),
    ("valgrind", r"valgrind"),
    ("tests", r"tests/run\.py|make (check|integration|test)\b|\./test\b|repeat\.py"),
    ("build", r"\bmake\b"),
    ("ci", r"ci-log\.sh|gh (pr checks|run)"),
    ("git/gh", r"^(git|gh)\b"),
    ("edit", r"^(python3 - <<|sed -i|cat >|patch\b)"),
    ("read", r"^(cat|sed -n|grep|rg|head|tail|ls|wc|find|diff)\b"),
]

# A command's own words, without the `cd <worktree> &&`, `S=<scratch>;` and
# devenv prefixes nearly every agent call starts with.
PREFIX = re.compile(r"^\s*(cd \S+\s*(&&|;)\s*|[A-Z_]+=\S*\s*(&&|;)\s*|"
                    r"source scripts/devenv\.sh\s*(>/dev/null\s*)?(2>&1\s*)?(&&|;)\s*)+")


def ts(s):
    return dt.datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp()


def kind_of(name, inp):
    if name != "Bash":
        return name
    cmd = PREFIX.sub("", code_of(inp.get("command", "")))
    for k, rx in KINDS:
        if re.search(rx, cmd):
            return k
    return "bash-other"


def union(intervals):
    total, end = 0.0, None
    for a, b in sorted(intervals):
        if end is None or a > end:
            total += b - a
            end = b
        elif b > end:
            total += b - end
            end = b
    return total


def short(cmd, n=90):
    cmd = PREFIX.sub("", " ".join(cmd.split()))
    return cmd if len(cmd) <= n else cmd[: n - 1] + "…"


def analyze(path):
    uses, events = {}, []
    calls = []          # (start, end, kind, label, error, background)
    for line in open(path, encoding="utf-8"):
        try:
            o = json.loads(line)
        except ValueError:
            continue
        if o.get("type") not in ("assistant", "user") or "timestamp" not in o:
            continue
        t = ts(o["timestamp"])
        content = o.get("message", {}).get("content")
        blocks = content if isinstance(content, list) else []
        has_use = has_result = False
        for b in blocks:
            if b.get("type") == "tool_use":
                has_use = True
                uses[b["id"]] = (t, b.get("name", "?"), b.get("input") or {})
            elif b.get("type") == "tool_result":
                has_result = True
                u = uses.pop(b.get("tool_use_id"), None)
                if u is None:
                    continue
                start, name, inp = u
                label = short(inp.get("command", "")) if name == "Bash" else \
                    short(json.dumps(inp, ensure_ascii=False), 60)
                calls.append((start, t, kind_of(name, inp), label,
                              bool(b.get("is_error")), bool(inp.get("run_in_background")),
                              " ".join(inp.get("command", "").split()) if name == "Bash" else None))
        events.append((t, o["type"], has_use, has_result))
    if not events:
        return None
    events.sort()
    wall = events[-1][0] - events[0][0]
    tool = union([(a, b) for a, b, *_ in calls])
    # A turn ended (assistant message without a tool call) and the next event
    # is a user message that is not a tool result: the agent was resumed by a
    # notification, so the gap was spent waiting, not thinking.
    idle = 0.0
    for (t0, ty0, use0, _), (t1, ty1, _, res1) in zip(events, events[1:]):
        if ty0 == "assistant" and not use0 and ty1 == "user" and not res1:
            idle += t1 - t0
    by_kind = collections.defaultdict(list)
    for a, b, k, *_ in calls:
        by_kind[k].append((a, b))
    full = collections.Counter(c[6] for c in calls if c[6])
    label = {c[6]: c[3] for c in calls if c[6]}
    reps = {label[c]: n for c, n in full.items()}
    return {
        "wall": wall, "tool": tool, "idle": idle,
        "model": max(0.0, wall - tool - idle),
        "kinds": {k: union(v) for k, v in by_kind.items()},
        "ncalls": len(calls),
        "errors": [c for c in calls if c[4]],
        "background": sum(1 for c in calls if c[5]),
        # Exact same Bash command more than once: a rerun on an unchanged
        # tree, or a poll. Re-reading a file after an edit is not counted.
        "repeats": [(n, c) for c, n in reps.items() if n > 1],
        "calls": calls,
    }


def fmt(s):
    s = int(round(s))
    return f"{s // 3600}h{s % 3600 // 60:02d}m" if s >= 3600 else f"{s // 60}m{s % 60:02d}s"


def session_dir(arg):
    if os.path.isdir(arg):
        return arg
    if arg.endswith(".jsonl") and os.path.isfile(arg):
        return arg[: -len(".jsonl")]
    hits = glob.glob(os.path.expanduser(f"~/.claude/projects/*/{arg}"))
    if hits:
        return hits[0]
    sys.exit(f"agent-timing: no session at {arg}")


# T3 Code puts this line above every message from another thread.
T3_SENDER = "[T3 Code: the agent in T3 thread"
ROLES = {"implementation": "implementer", "review": "reviewer"}


def first_prompt(path):
    """The first user message of a transcript, read from its start only."""
    with open(path, encoding="utf-8") as f:
        for line in itertools.islice(f, 50):
            try:
                o = json.loads(line)
            except ValueError:
                continue
            if o.get("type") == "user" and not o.get("isMeta"):
                text = text_of((o.get("message") or {}).get("content"))
                if text:
                    return text
    return ""


def delegates(sdir, main):
    """The transcripts of the session's T3 delegated tasks, as (path, type,
    title), and how many tasks have none."""
    asked = [c for c in main["calls"] if c["name"] == "mcp__t3-code__delegate_task"
             and c["inp"].get("task")] if main else []
    if not asked:
        return [], 0
    # A child writes its transcript after the call, so older files are not it.
    since = min(c["start"] for c in asked)
    prompts = {f: first_prompt(f) for f in sorted(glob.glob(os.path.dirname(sdir) + "/*.jsonl"))
               if f != sdir + ".jsonl" and os.path.getmtime(f) >= since}
    out = []
    for c in asked:
        f = next((f for f, p in prompts.items()
                  if p.startswith(T3_SENDER) and c["inp"]["task"].strip() in p), None)
        if f:
            del prompts[f]
            role = c["inp"].get("role", "general")
            out.append((f, ROLES.get(role, role), c["inp"].get("title", "")))
    return out, len(asked) - len(out)


# ------------------------------------------------------------------- churn
# Rework, stalls and hand-rolled steps, read from every transcript of the
# session (main thread included). Each table answers one question a session
# wrap-up used to dig out of the transcripts by hand.

# An implementer's report names its commits and the gates table; a
# reviewer's, its findings or that it found none (.claude/agents/*.md).
REPORT_MARKS = {
    "implementer": re.compile(r"gates|origin/main\.\.|\b[0-9a-f]{7,40}\b", re.I),
    "reviewer": re.compile(r"finding|\bbugs?\b|severity|\bnits?\b", re.I),
}
# Looked for at the start of the text only: a report may well say "waiting".
NOT_A_REPORT = re.compile(r"waiting|still running|ending the turn", re.I)

# The branch an agent works on, from its brief.
BRANCH = [re.compile(r"branch `([\w./-]{2,})`"),
          re.compile(r"\.claude/worktrees/([\w.-]{2,})"),
          re.compile(r"\bbranch ([\w.-]*[-/][\w./-]*\w)")]

# A failed call's cause, from the head of its result. A Bash result that
# starts with "Exit code" is a plain non-zero exit whatever it printed.
FAIL_CAUSES = [
    ("PR from a detached HEAD", r"detached HEAD"),
    ("unknown task id", r"None of these IDs is running|[Uu]nknown (task|agent|id)\b|"
                        r"[Nn]o (such )?(task|agent) (found|with)"),
    ("cwd gone", r"[Ww]orking directory .* no longer exists"),
    ("no active turn", r"no active turn"),
    ("permission/denied", r"denied|[Pp]ermission|not allowed|needs write access|rejected"),
    ("Read: no such file", r"^File does not exist"),
    ("Read: file too large", r"exceeds maximum allowed tokens"),
    ("timed out", r"timed out|did not complete within"),
    ("other", r""),
]

# Steps agents keep writing by hand: candidates for a script.
HAND_ROLLED = [
    ("mutate --diff in a loop", re.compile(r"\bfor \w+ in .*mutate\.py[^\n]*--diff", re.S)),
    ("mutate --bugs in a loop", re.compile(r"\bfor \w+ in .*mutate\.py[^\n]*--bugs", re.S)),
    ("drop_caches", r"drop_caches"),
    ("/usr/bin/time", r"/usr/bin/time\b"),
    ("DUPEREMOVE_SCAN_STATS", r"DUPEREMOVE_SCAN_STATS"),
    # bench.py --bin build:<ref> builds and caches these.
    ("base/variant binary", r"git (worktree add|archive)\b[^\n;&|]*\b(origin/main|base)\b|"
                            r"\bcp\s+\S*\boans\s+\S*(base|oans-)"),
    ("cp --reflink hashfile", r"\bcp\b[^\n;&|]*--reflink[^\n;&|]*\.(db|sqlite|hash)\b"),
    ("synthetic tree", r"dd if=/dev/u?random|head -c \S+ /dev/u?random|os\.urandom|"
                       r"fallocate -l|truncate -s"),
    ("pty capture", r"\bpty\w*\.py\b|/pty(/|\s|;|$)|\bpty\.(fork|spawn|openpty)|\bscript -q|\bunbuffer\b"),
    ("poll loop", r"tail --pid|while ! |\buntil\b"),
]

# A brief that tells an agent to wait on a background job: its turn then
# ends with no report (#413).
BRIEF_WAIT = re.compile(r"run_in_background|end your turn|completion notice|wait for the", re.I)

# Where a command starts, so that reading a script is not running it.
INVOKED = (r"(?:^|[;&|(\n]|\bthen\b|\bdo\b)\s*"
           r"(?:time\s+|timeout\s+\S+\s+|[A-Z_]+=\S*\s+|python3?\s+)*")
GATES_RUN = re.compile(INVOKED + r"\S*scripts/gates\.sh\b([^;&|\n]*)")
GATES_TREE = re.compile(r"gates: tree ([0-9a-f]{12}) = HEAD")
GATES_DONE = re.compile(r"gates: (PASS|FAIL) \((\d+)s\)")
CUT = re.compile(r"did not complete within|^Exit code 124\b")
BASH_LIMIT = 590     # a foreground Bash call ends at 600 s

# Checks that take minutes, beside the gates (gate_runs()). One final head needs
# each once, and CI does the first of them.
LONG_CHECKS = [(name, re.compile(INVOKED + rx + r"(?![^\n;&|]*--(help|print-build)\b)"))
               for name, rx in (
    ("integration-valgrind", r"make\b[^\n;&|]*\bintegration-valgrind\b"),
    ("mutant sweep", r"\S*(mutate/sweep\.py|mutate\.py\b[^\n;&|]*--diff)\b"),
    ("random trees", r"((?!\S*mutate/)\S*sweep\.py|make\b[^\n;&|]*\bfresh-sweep)\b"),
    ("bench", r"\S*scripts/bench[-\w]*\.py\b"),
)]

READ_CMD = re.compile(r"^(cat|head|sed -n)\b")
NOTIFY_ID = re.compile(r"<task-id>(\w+)</task-id>")


def text_of(content):
    if isinstance(content, str):
        return content
    if isinstance(content, list):
        return "\n".join(b.get("text", "") for b in content if isinstance(b, dict))
    return ""


def code_of(cmd):
    """A command without the prose it carries: heredoc bodies that become a
    Markdown or text file, a PR or a commit, and -m commit messages. A heredoc
    that writes a script stays: what the script does counts."""
    cmd = re.sub(r"^([^\n]*(\.md|\.txt|\bgh |\bgit commit)[^\n]*<<-?\s*['\"]?(\w+)['\"]?[^\n]*\n|"
                 r"[^\n]*<<-?\s*['\"]?(\w+)['\"]?[^\n]*(\.md|\.txt|\bgh |\bgit commit)[^\n]*\n)"
                 r".*?\n(\3|\4)\b", r"\1", cmd, flags=re.S | re.M)
    return re.sub(r"(?<=\s)(-[a-z]*m|--message)\s+(\"(\\.|[^\"\\])*\"|'[^']*')", r"\1 MSG", cmd)


def resume_kind(o, text):
    """What woke the main thread: a user message or one of the notices."""
    if o.get("isCompactSummary") or "<tools-used-before-summary>" in text:
        return "compaction"
    if re.match(r"<(local-command|command-name)", text):
        return "user command"
    if "<task-notification>" in text:
        m = NOTIFY_ID.search(text)
        # Agent ids start with "a", background shell ids with "b".
        return "agent notification" if m and m.group(1).startswith("a") else "background job"
    if text.startswith("Update on pull request"):
        return "PR/CI update"
    if text.startswith("Delegated task"):
        return "T3 delegated task"
    if text.startswith(T3_SENDER):
        return "T3 message"
    return "user"


def load(path):
    def lines():
        for line in open(path, encoding="utf-8"):
            try:
                yield json.loads(line)
            except ValueError:
                pass
    return load_lines(lines())


def load_lines(lines):
    """One transcript, as decoded lines: its tool calls, turn ends, resumes
    and compactions, each tool call and message counted once (a message
    spans several lines)."""
    calls, open_uses = [], {}
    ends, texts = {}, {}
    resumes, events, compactions = [], [], []
    prompt, cwd = None, None
    for o in lines:
        cwd = cwd or o.get("cwd")
        if o.get("subtype") == "compact_boundary" and "timestamp" in o:
            compactions.append((ts(o["timestamp"]), len(calls)))
            continue
        if o.get("type") not in ("assistant", "user") or "timestamp" not in o:
            continue
        t = ts(o["timestamp"])
        msg = o.get("message") or {}
        content = msg.get("content")
        if o["type"] == "assistant":
            mid = msg.get("id") or o.get("uuid")
            for b in content if isinstance(content, list) else []:
                if b.get("type") == "text":
                    texts[mid] = texts.get(mid, "") + b.get("text", "")
                elif b.get("type") == "tool_use" and b.get("id") not in open_uses:
                    c = {"id": b.get("id"), "start": t, "end": None, "name": b.get("name", "?"),
                         "inp": b.get("input") or {}, "err": False, "out": "", "turn": mid}
                    open_uses[c["id"]] = c
                    calls.append(c)
            if msg.get("stop_reason") == "end_turn":
                ends[mid] = (t, texts.get(mid, ""))
            events.append((t, "A", msg.get("stop_reason")))
            continue
        blocks = content if isinstance(content, list) else []
        if any(b.get("type") == "tool_result" for b in blocks):
            for b in blocks:
                c = open_uses.get(b.get("tool_use_id"))
                if b.get("type") == "tool_result" and c is not None and c["end"] is None:
                    c.update(end=t, err=bool(b.get("is_error")), out=text_of(b.get("content")))
            events.append((t, "R", None))
            continue
        text = text_of(content)
        if prompt is None and not o.get("isMeta"):
            prompt = text
        kind = resume_kind(o, text)
        resumes.append((t, kind, text))
        events.append((t, "U", kind))
    events.sort(key=lambda e: e[0])
    return {"calls": calls, "ends": sorted(ends.values()), "resumes": resumes,
            "events": events, "compactions": compactions, "prompt": prompt or "",
            "cwd": cwd or ""}


def branch_of(prompt):
    for rx in BRANCH:
        m = rx.search(prompt)
        if m:
            return m.group(1).rstrip(".")
    return None


def fail_cause(call):
    head = call["out"][:300]
    if call["name"] == "Bash" and head.startswith("Exit code"):
        return "non-zero exit"
    for name, rx in FAIL_CAUSES:
        if re.search(rx, head):
            return name
    return "other"


def gate_runs(calls):
    """Every scripts/gates.sh run in one transcript, in order. A run in the
    background, or one the Bash limit cut off, takes its tree and verdict from
    the next call that prints them (a `tail` of its log)."""
    runs = []
    for c in calls:
        if c["name"] != "Bash":
            continue
        cmd = code_of(c["inp"].get("command", ""))
        out = c["out"]
        tree, done = GATES_TREE.search(out), GATES_DONE.search(out)
        invoked = [m.group(1) for m in GATES_RUN.finditer(cmd)
                   if not re.search(r"--status|--help|(^|\s)-h\b", m.group(1))]
        if not invoked:
            pend = runs[-1] if runs and runs[-1]["late"] else None
            if pend and (tree or done):
                pend["tree"] = pend["tree"] or (tree and tree.group(1))
                if done:
                    pend.update(status=done.group(1), secs=int(done.group(2)), late=False)
            continue
        args = invoked[-1]
        flags = sorted(set(re.findall(r"--(ab|perf|full-mutation)\b", args)))
        legs = re.search(r"--legs[ =](\S+)", args)
        dur = (c["end"] - c["start"]) if c["end"] else 0.0
        cut = bool(CUT.search(out)) or dur >= BASH_LIMIT
        bg = bool(c["inp"].get("run_in_background"))
        runs.append({"t": c["start"], "dur": dur, "flags": flags,
                     "legs": legs.group(1) if legs else None,
                     "tree": tree.group(1) if tree else None,
                     "status": done.group(1) if done else None,
                     "secs": int(done.group(2)) if done else None,
                     "cut": cut, "bg": bg, "late": (bg or cut) and not done})
    return runs


def read_targets(call):
    """Files one call reads: Read's file_path, or the file operands of a
    cat, head or sed -n segment of a Bash command."""
    if call["name"] == "Read":
        p = call["inp"].get("file_path")
        return [p] if p else []
    if call["name"] != "Bash":
        return []
    cmd = call["inp"].get("command", "")
    base = None
    m = re.match(r"\s*cd\s+(\S+)\s*(&&|;)", cmd)
    if m:
        base = m.group(1)
    out = []
    for seg in re.split(r"&&|\|\||[;|\n]", code_of(cmd)):
        seg = seg.strip()
        if not READ_CMD.match(seg):
            continue
        try:
            words = shlex.split(seg)
        except ValueError:
            words = seg.split()
        sed = words[:2] == ["sed", "-n"]
        words = words[2:] if sed else words[1:]
        ops, skip = [], False
        for w in words:
            if skip:
                skip = False
            elif re.match(r"[&\d]?[<>]", w):
                # `> f`, `2> err`, `<<EOF`: the next word is no operand.
                skip = bool(re.match(r"[<>&\d]*$", w))
            elif w in ("-n", "-c", "-e"):
                skip = True
            elif not w.startswith("-"):
                ops.append(w)
        if sed and ops:
            ops = ops[1:]            # the sed script
        for w in ops:
            if w.startswith("/dev/") or not re.search(r"[\w.]", w):
                continue
            if base and not w.startswith(("/", "~", "$")):
                w = os.path.join(base, w)
            out.append(w)
    return out


def short_path(p, cwd):
    p = re.sub(r"^.*/\.claude/worktrees/[^/]+/", "", p)
    if cwd and p.startswith(cwd.rstrip("/") + "/"):
        p = p[len(cwd.rstrip("/")) + 1:]
    return re.sub(r"^/tmp/claude-\d+/[^/]+/[^/]+/scratchpad/", "$scratch/", p)


def main_idle(main, agents):
    """Main-thread gaps between a turn end and what woke it, by kind; and the
    main-thread idle spent after an agent ended without a report, until the
    main thread addressed that agent or a user woke it, whichever came first."""
    gaps = []
    last_end = None
    for t, ty, what in main["events"]:
        if ty == "A":
            last_end = t if what == "end_turn" else None
        elif ty == "U" and last_end is not None:
            gaps.append((last_end, t, what))
            last_end = None
    stalls = []
    for a in agents:
        if not a["no_report"] or not a["ends"]:
            continue
        t_end = a["ends"][-1][0]
        # The next time the main thread addressed this agent.
        touch = [c["start"] for c in main["calls"] if c["start"] > t_end and
                 c["name"] in ("SendMessage", "TaskStop") and
                 a["id"] in json.dumps(c["inp"])]
        until = min(touch) if touch else float("inf")
        idle = []
        for g0, g1, k in gaps:
            if t_end - 5 <= g0 < until:
                idle.append((g0, g1, k))
                if k.startswith("user"):
                    break
        if idle:
            g0, g1, k = max(idle, key=lambda g: g[1] - g[0])
            stalls.append((g1 - g0, a, k, sum(g1 - g0 for g0, g1, _ in idle)))
    return gaps, sorted(stalls, key=lambda s: -s[0])


def table(rows, head):
    """Left-aligned columns, the first header row included."""
    rows = [head] + [[str(x) for x in r] for r in rows]
    w = [max(len(r[i]) for r in rows) for i in range(len(head))]
    for r in rows:
        print("  " + "  ".join(x.ljust(w[i]) for i, x in enumerate(r)).rstrip())


def utc(t):
    return dt.datetime.fromtimestamp(t, dt.timezone.utc).strftime("%m-%d %H:%M:%S")


def section(title):
    print(f"\n== {title}")


def lacks_report(atype, ends):
    """An implementer or reviewer whose last turn end is not its report: no
    turn end at all, no report marker, or a text that starts by waiting."""
    mark = REPORT_MARKS.get(atype)
    if not mark:
        return False
    if not ends:
        return True
    last = ends[-1][1]
    return not mark.search(last) or bool(NOT_A_REPORT.search(last[:200]))


def fix_rounds(main):
    """SendMessage calls per agent id made after that agent's first
    completion notice: each sends finished work back for another round."""
    done, sends = set(), collections.Counter()
    events = [(t, "n", NOTIFY_ID.search(x).group(1)) for t, k, x in main["resumes"]
              if k == "agent notification"]
    events += [(c["start"], "s", c["inp"].get("to")) for c in main["calls"]
               if c["name"] == "SendMessage"]
    for _, what, aid in sorted(events, key=lambda e: e[0]):
        if what == "n":
            done.add(aid)
        elif aid in done:
            sends[aid] += 1
    return sends


def later_rounds(agent):
    """Messages from another T3 thread that reached a delegate after a turn
    of its own had ended. One that reached a running turn only steered it."""
    n, ended = 0, False
    for _, ty, what in agent["events"]:
        if ty == "A":
            ended = what == "end_turn"
        elif ty == "U":
            n += ended and what == "T3 message"
            ended = False
    return n


def weaker_passes(runs):
    """(failed run, next run) pairs of one agent where a FAIL is followed by
    a PASS with fewer flags (or only --legs) and no later full run with at
    least the failed run's flags passed. Rerunning the failed leg and then
    the whole run is the documented way; only a pass that stays weaker
    counts."""
    out = []
    for i, (r0, r1) in enumerate(zip(runs, runs[1:])):
        fewer = set(r0["flags"]) - set(r1["flags"]) or (r1["legs"] and not r0["legs"])
        redone = any(r["status"] == "PASS" and not r["legs"] and
                     set(r0["flags"]) <= set(r["flags"]) for r in runs[i + 2:])
        if r0["status"] == "FAIL" and r1["status"] == "PASS" and fewer and not redone:
            out.append((r0, r1))
    return out


def brief_wait(prompt):
    """The first phrase of a brief that sends its agent to wait on a
    background job; "never end your turn to wait" is the fix, not the fault."""
    for m in BRIEF_WAIT.finditer(prompt):
        if not re.search(r"\b(never|not|don't|no)\b[^.]{0,20}$", prompt[max(0, m.start() - 30): m.start()]):
            return m
    return None


def hand_rolled(cmd):
    code = code_of(cmd)
    return [name for name, rx in HAND_ROLLED if re.search(rx, code)]


def long_checks(calls):
    """{check: [seconds]} of the calls that ran one; a call with two counts in both."""
    out = collections.defaultdict(list)
    for c in calls:
        if c["name"] != "Bash":
            continue
        code = code_of(c["inp"].get("command", ""))
        for name, rx in LONG_CHECKS:
            if rx.search(code):
                out[name].append(c["end"] - c["start"])
    out["gates.sh, all legs"] = [r["dur"] for r in gate_runs(calls) if not r["legs"]]
    return out


def load_session(sdir):
    """The main thread (or None) and every subagent and T3 delegate, each a
    load() dict plus id, type, desc, branch, no_report and rounds (a delegate's
    later rounds); and the number of delegates without a transcript."""
    main = load(sdir + ".jsonl") if os.path.isfile(sdir + ".jsonl") else None
    if main:
        main.update(id="main", type="main", desc="main thread", branch=None, no_report=False)
    agents = []
    for f in sorted(glob.glob(os.path.join(sdir, "subagents", "agent-*.jsonl"))):
        mf = f[: -len(".jsonl")] + ".meta.json"
        meta = json.load(open(mf)) if os.path.isfile(mf) else {}
        a = load(f)
        aid = os.path.basename(f)[len("agent-"): -len(".jsonl")]
        atype = meta.get("agentType", "?")
        a.update(id=aid, type=atype, desc=meta.get("description") or f"{atype} {aid[:8]}",
                 branch=branch_of(a["prompt"]) if atype in ("implementer", "reviewer") else None,
                 no_report=lacks_report(atype, a["ends"]), rounds=0)
        agents.append(a)
    found, missing = delegates(sdir, main)
    for f, atype, title in found:
        a = load(f)
        a.update(id=os.path.basename(f)[: -len(".jsonl")], type=atype, desc=title,
                 branch=branch_of(a["prompt"]) if atype in REPORT_MARKS else None,
                 no_report=lacks_report(atype, a["ends"]), rounds=later_rounds(a))
        agents.append(a)
    return main, agents, missing


def churn(sdir, top):
    """The churn report: one table per question, over the whole session."""
    main, agents, missing = load_session(sdir)
    every = ([main] if main else []) + agents
    print("\n# churn")

    section("agents without a report (implementer/reviewer whose last turn end is not one)")
    table([[a["desc"][:38], a["type"], len(a["ends"]),
            utc(a["ends"][-1][0]) if a["ends"] else "-",
            " ".join((a["ends"][-1][1] if a["ends"] else "(no turn end: still running, or killed)").split())[:60]]
           for a in agents if a["no_report"]], ["agent", "type", "ends", "last end UTC", "last text"])
    many = sorted((a for a in agents if len(a["ends"]) > 2), key=lambda a: -len(a["ends"]))
    print("  turn ends per agent, over 2: " +
          (", ".join(f"{a['desc'][:30]} {len(a['ends'])}" for a in many) or "none"))

    sends = fix_rounds(main) if main else collections.Counter()
    sends.update({a["id"]: a["rounds"] for a in agents if a["rounds"]})
    per = collections.defaultdict(collections.Counter)
    for a in agents:
        b = per[a["branch"] or "(no branch)"]
        if a["type"] == "implementer":
            b["impl"] += 1
        elif a["type"] == "reviewer":
            b["review"] += 1
            b["re-review"] += bool(re.search(r"re-?review", a["desc"], re.I))
        b["fix rounds"] += sends[a["id"]]
        b[f"sweeps {a['type'][:4]}"] += sum(
            1 for c in a["calls"] if c["name"] == "Bash" and
            re.search(r"mutate\.py\b[^\n;&|]*--diff|mutate/sweep\.py", c["inp"].get("command", "")))
    section("per branch: agents, fix rounds (a message after the first completion), "
            "survivor sweeps (sweep.py, mutate.py --diff)")
    cols = ["impl", "review", "re-review", "fix rounds", "sweeps impl", "sweeps revi"]
    table([[b[:30]] + [per[b][k] for k in cols] for b in sorted(per)
           if b != "(no branch)" or any(per[b][k] for k in cols[2:])], ["branch"] + cols)
    print(f"  total: {sum(sends.values())} fix rounds, "
          f"{sum(per[b]['re-review'] for b in per)} re-reviews")

    section("gate runs")
    runs, weaker = [], []
    for a in every:
        mine = [dict(r, who=a["desc"]) for r in gate_runs(a["calls"])]
        runs += mine
        weaker += weaker_passes(mine)
    runs.sort(key=lambda r: r["t"])
    full = [r for r in runs if not r["legs"]]
    by_tree = collections.defaultdict(list)
    for r in full:
        if r["tree"]:
            by_tree[r["tree"]].append(r)

    def label(r):
        return (" ".join("--" + f for f in r["flags"]) or "plain") + \
            (f" --legs {r['legs']}" if r["legs"] else "")

    def verdict(r):
        return (r["status"] or ("cut" if r["cut"] else "bg" if r["bg"] else "?")) + \
            (f" {r['secs']}s" if r["secs"] else f" {fmt(r['dur'])}")
    print(f"  {len(runs)} runs ({len(full)} full, {len(runs) - len(full)} --legs), "
          f"{sum(1 for r in full if not r['tree'])} full runs whose tree line a `tail` cut off")
    reruns = [(t, rs) for t, rs in by_tree.items() if len(rs) > 1]
    print(f"  reruns on an unchanged tree: {sum(len(rs) - 1 for _, rs in reruns)}")
    for t, rs in reruns:
        print(f"    {t}  {rs[0]['who'][:30]:<30}  " + " -> ".join(f"{label(r)} {verdict(r)}" for r in rs))
    print(f"  FAIL then a pass with fewer flags, never rerun in full: {len(weaker)}")
    for r0, r1 in weaker:
        print(f"    {r0['who'][:30]:<30}  {label(r0)} FAIL -> {label(r1)} PASS")
    slow = [r for r in runs if r["cut"] or (r["secs"] or r["dur"]) > 300]
    print(f"  over 300 s or cut off at the Bash limit: {len(slow)}")
    for r in slow[:top]:
        print(f"    {r['who'][:30]:<30}  {label(r)} {verdict(r)}")
    print(f"  full runs in the main thread: {sum(1 for r in full if r['who'] == 'main thread')}")

    section("long checks over the session: calls, agents that ran one, their calls' time")
    took = collections.defaultdict(list)
    for a in every:
        for name, secs in long_checks(a["calls"]).items():
            if secs:
                took[name].append(secs)
    table([[name, sum(map(len, per_agent)), len(per_agent), fmt(sum(map(sum, per_agent)))]
           for name, per_agent in took.items()], ["check", "calls", "agents", "time"])

    section("failed calls by cause")
    causes = collections.defaultdict(list)
    for a in every:
        for c in a["calls"]:
            if c["err"]:
                causes[fail_cause(c)].append((a, c))
    table([[k, len(v), len({a['id'] for a, _ in v}),
            f"{v[0][0]['desc'][:20]}: {v[0][1]['name'].removeprefix('mcp__')[:22]}: "
            + " ".join(v[0][1]["out"].split())[:70]]
           for k, v in sorted(causes.items(), key=lambda kv: -len(kv[1]))],
          ["cause", "calls", "agents", "example"])

    if main:
        gaps, stalls = main_idle(main, agents)
        section("main-thread idle, by what resumed it")
        by = collections.defaultdict(list)
        for g0, g1, k in gaps:
            by[k].append(g1 - g0)
        table([[k, len(v), fmt(sum(v)), fmt(max(v))]
               for k, v in sorted(by.items(), key=lambda kv: -sum(kv[1]))],
              ["resumed by", "gaps", "total", "longest"])
        for d, a, k, tot in stalls[:3]:
            print(f"  waiting on an agent that ended without a report: {a['desc'][:36]}: "
                  f"{fmt(tot)} idle, longest gap {fmt(d)} (ended by {k})")

    section("compactions, and the files re-read in the 10 calls after each")
    for a in every:
        if not a["compactions"]:
            continue
        again = collections.Counter()
        for _, i in a["compactions"]:
            for c in a["calls"][i: i + 10]:
                again.update(short_path(p, a["cwd"]) for p in read_targets(c))
        print(f"  {a['desc'][:36]:<36} {a['type'][:11]:<11} {len(a['compactions'])}x  " +
              (", ".join(f"{p} {n}" if n > 1 else p for p, n in again.most_common(6)) or "-"))

    section(f"repeated reads of one file in one agent (Read, cat, head, sed -n), top {top}")
    reps = []
    for a in every:
        n = collections.Counter(short_path(p, a["cwd"]) for c in a["calls"] for p in read_targets(c))
        reps += [(k, a["desc"], p) for p, k in n.items() if k > 2]
    for k, desc, p in sorted(reps, key=lambda r: -r[0])[:top]:
        print(f"  {k:>3}x  {desc[:30]:<30}  {p}")

    section("hand-rolled patterns (script candidates)")
    hits = collections.defaultdict(list)
    for a in every:
        for c in a["calls"]:
            if c["name"] == "Bash":
                for name in hand_rolled(c["inp"].get("command", "")):
                    hits[name].append(a["id"])
    table([[name, len(hits[name]), len(set(hits[name]))] for name, _ in HAND_ROLLED],
          ["pattern", "calls", "agents"])

    section("briefs that tell an agent to wait on a background job")
    briefs = [(c["inp"].get("description", "?"), c["inp"].get("prompt", ""))
              for a in every for c in a["calls"] if c["name"] == "Agent"]
    briefs = [(d, p, m) for d, p in briefs for m in [brief_wait(p)] if m]
    print(f"  {len(briefs)} Agent prompts match {BRIEF_WAIT.pattern}")
    for desc, p, m in briefs[:top]:
        snip = " ".join(p[max(0, m.start() - 40): m.end() + 40].split())
        print(f"    {desc[:30]:<30}  …{snip}…")

    section("blind spot")
    print(f"  {missing} mcp__t3-code__delegate_task calls without a transcript here: "
          "nothing above covers them")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("session")
    ap.add_argument("--main", action="store_true", help="include the main thread")
    ap.add_argument("--top", type=int, default=15, help="slowest calls to list")
    ap.add_argument("--agent", help="only agents whose id or description contains this")
    ap.add_argument("--no-churn", action="store_true", help="skip the churn report")
    args = ap.parse_args()

    sdir = session_dir(args.session)
    files = sorted(glob.glob(os.path.join(sdir, "subagents", "agent-*.jsonl")))
    if args.main and os.path.isfile(sdir + ".jsonl"):
        files.insert(0, sdir + ".jsonl")
    known = {}
    if os.path.isfile(sdir + ".jsonl"):
        for f, atype, title in delegates(sdir, load(sdir + ".jsonl"))[0]:
            known[f] = {"agentType": atype, "description": title}
    files += known
    rows, allcalls = [], []
    totals = collections.Counter()
    for f in files:
        meta = known.get(f, {})
        mf = f[: -len(".jsonl")] + ".meta.json"
        if os.path.isfile(mf):
            meta = json.load(open(mf))
        aid = os.path.basename(f)[: -len(".jsonl")].removeprefix("agent-")
        desc = meta.get("description", "main thread" if f == sdir + ".jsonl" else "")
        if args.agent and args.agent not in aid and args.agent not in desc:
            continue
        r = analyze(f)
        if r is None:
            continue
        r.update(id=aid, type=meta.get("agentType", "main"), desc=desc)
        rows.append(r)
        for k, v in r["kinds"].items():
            totals[k] += v
        allcalls += [(c[1] - c[0], desc, (c[2], c[3])) for c in r["calls"]]

    rows.sort(key=lambda r: -r["wall"])
    print(f"{'agent':<40} {'type':<12} {'wall':>7} {'tool':>7} {'idle':>7} {'model':>7}  top tool kinds")
    for r in rows:
        top = ", ".join(f"{k} {fmt(v)}" for k, v in sorted(r["kinds"].items(), key=lambda kv: -kv[1])[:3])
        print(f"{r['desc'][:40]:<40} {r['type'][:12]:<12} {fmt(r['wall']):>7} {fmt(r['tool']):>7} "
              f"{fmt(r['idle']):>7} {fmt(r['model']):>7}  {top}")
    tw = sum(r["wall"] for r in rows)
    print(f"\n{len(rows)} agents, {fmt(tw)} wall summed: tool {fmt(sum(r['tool'] for r in rows))}, "
          f"idle {fmt(sum(r['idle'] for r in rows))}, model {fmt(sum(r['model'] for r in rows))}")
    print("tool time by kind: " + ", ".join(f"{k} {fmt(v)}" for k, v in totals.most_common()))

    print(f"\nslowest {args.top} calls:")
    for d, desc, (kind, label) in sorted(allcalls, key=lambda x: -x[0])[: args.top]:
        print(f"  {fmt(d):>7}  {kind:<10} {desc[:28]:<28}  {label}")

    errs = [(r["desc"], c) for r in rows for c in r["errors"]]
    print(f"\nfailed calls: {len(errs)}")
    for desc, c in errs[: args.top]:
        print(f"  {desc[:28]:<28} {c[2]:<10} {c[3]}")
    reps = sorted(((n, r["desc"], c) for r in rows for n, c in r["repeats"]), key=lambda x: -x[0])
    print(f"\ncommands run more than once in one agent: {len(reps)}")
    for n, desc, c in reps[: args.top]:
        print(f"  {n}x  {desc[:28]:<28} {c}")

    if not args.no_churn:
        churn(sdir, args.top)


if __name__ == "__main__":
    main()
