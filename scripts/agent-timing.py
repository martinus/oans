#!/usr/bin/env python3
"""Where a Claude Code session's subagents spent their time.

    scripts/agent-timing.py SESSION [--main] [--top N] [--agent ID]

SESSION is a session's transcript directory or its `.jsonl`
(`~/.claude/projects/<project>/<session-id>[.jsonl]`), or a bare session id,
looked up under `~/.claude/projects/*/`. The subagents' transcripts are in
`<session>/subagents/agent-*.jsonl`, each with a `.meta.json` naming its type
and description. `--main` adds the main thread's own transcript.

For each agent it prints:
- wall: first to last timestamp;
- tool: the union of its tool calls' intervals (parallel calls count once);
- idle: gaps after the agent ended a turn, until a notification resumed it
  (a background job it waited on);
- model: the rest, thinking and writing;
- tool time by kind (gates, bench, mutation, build, tests, git/gh, ...);
- failed calls (tool_result is_error), and commands run more than once.

Then the slowest calls over all agents, and totals by kind. Reads only the
transcripts; needs nothing but the standard library. The issues skill runs it
when its loop ends (`.claude/skills/issues/SKILL.md`, When it is over).
"""

import argparse
import collections
import datetime as dt
import glob
import json
import os
import re
import sys

KINDS = [
    ("wait", r"tail --pid|while ! |\buntil\b|pgrep|\bwait\b"),
    ("gates", r"scripts/gates\.sh"),
    ("bench", r"scripts/(bench[-\w]*|rss-trace)\.py|/var/tmp/oans-bench/|heaptrack|/usr/bin/time|perf (record|stat)"),
    ("mutation", r"mutate\.py|mutation-replay|replay\.py"),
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
    cmd = PREFIX.sub("", inp.get("command", ""))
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


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("session")
    ap.add_argument("--main", action="store_true", help="include the main thread")
    ap.add_argument("--top", type=int, default=15, help="slowest calls to list")
    ap.add_argument("--agent", help="only agents whose id or description contains this")
    args = ap.parse_args()

    sdir = session_dir(args.session)
    files = sorted(glob.glob(os.path.join(sdir, "subagents", "agent-*.jsonl")))
    if args.main and os.path.isfile(sdir + ".jsonl"):
        files.insert(0, sdir + ".jsonl")
    rows, allcalls = [], []
    totals = collections.Counter()
    for f in files:
        meta = {}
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


if __name__ == "__main__":
    main()
