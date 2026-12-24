#!/usr/bin/env python3
"""The survivor sweep over every source a branch changed, as one short report.

    scripts/mutate/sweep.py [BASE] [--file SRC ...] [--budget S] [-- MUTATE_ARGS]

Runs `mutate.py --diff BASE` for each `src/*.c` that differs from the merge base
with BASE (default origin/main), uncommitted edits included, and prints what no
test noticed: file:line, the change, the source line. One file after the other,
each on all lanes: agents that started a sweep per file at once overloaded the
machine and read the timeouts as hangs.

A Bash call ends at 10 minutes, so no file starts after --budget seconds
(default 540) and one that runs then is stopped; the files left are named, for
`--file`. `hang` is a mutant that ran into the test timeout.

Exit status 0 when every file was swept, whatever survived (some always do: an
error path, a free, a statistic); 1 when one could not be or was left out.
"""

import argparse
import json
import os
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))


def changed_sources(base):
    git = ["git", "-C", REPO]
    fork = subprocess.run(git + ["merge-base", base, "HEAD"], check=True,
                          capture_output=True, text=True).stdout.strip()
    names = subprocess.run(git + ["diff", "--name-only", "--diff-filter=d", fork, "--", "src/*.c"],
                           check=True, capture_output=True, text=True).stdout
    return names.split()


def survivors(src, results):
    """One line per mutant that no test caught."""
    lines = open(os.path.join(REPO, src), encoding="utf-8").read().split("\n")
    out = []
    for r in results:
        if r["verdict"] in ("survived", "hang"):
            text = lines[r["line"] - 1].strip() if r.get("line") else ""
            out.append(f"  {src}:{r.get('line')}  {r['verdict']}  {r['name']}  | {text[:90]}")
    return out


def sweep(src, base, limit, extra):
    """(message, survivor lines, whether the sweep finished)"""
    with tempfile.TemporaryDirectory(prefix="oans-sweep-") as tmp:
        out = os.path.join(tmp, "r.json")
        cmd = [sys.executable, os.path.join(HERE, "mutate.py"), "--file", src,
               "--diff", base, "--json", out] + extra
        p = subprocess.Popen(cmd, cwd=REPO, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, start_new_session=True)
        try:
            log, _ = p.communicate(timeout=limit)
        except (subprocess.TimeoutExpired, KeyboardInterrupt) as e:
            # An interrupt removes the lanes in /tmp, a SIGTERM leaves them; to
            # the group, for the builds and tests that run.
            os.killpg(p.pid, signal.SIGINT)
            p.communicate()
            if isinstance(e, KeyboardInterrupt):
                raise
            return "stopped at the budget", [], False
        if not os.path.exists(out):
            tail = log.strip().split("\n")[-6:]
            nothing = p.returncode == 0
            return ("nothing to change" if nothing else "FAILED\n    " + "\n    ".join(tail)), [], nothing
        results = json.load(open(out))["results"]
    left = survivors(src, results)
    return f"{len(results)} mutants, {len(left)} not noticed", left, True


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("base", nargs="?", default="origin/main")
    ap.add_argument("--file", action="append", help="only this source; repeatable")
    ap.add_argument("--budget", type=int, default=540)
    argv, extra = sys.argv[1:], []
    if "--" in argv:
        at = argv.index("--")
        argv, extra = argv[:at], argv[at + 1:]
    args = ap.parse_args(argv)

    todo = args.file or changed_sources(args.base)
    if not todo:
        print(f"sweep: no src/*.c differs from {args.base}")
        return 0
    start, bad = time.monotonic(), []
    for src in todo:
        t = time.monotonic()
        left = args.budget - (t - start)
        if left < 20:
            bad.append(src)
            continue
        what, lines, ok = sweep(src, args.base, left, extra)
        print(f"{src}: {what} ({time.monotonic() - t:.0f} s)", flush=True)
        for line in lines:
            print(line, flush=True)
        if not ok:
            bad.append(src)
    if bad:
        print("sweep: not done: " + " ".join("--file " + f for f in bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
