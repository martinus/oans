#!/usr/bin/env python3
"""Run one command many times, several at once, and count the outcomes.

    scripts/repeat.py -n 300 -j 8 -- ./test test_interior_slash_matches_any_depth
    scripts/repeat.py -n 50 --match 'LeakSanitizer' -- ./test
    scripts/repeat.py -n 20 -j 1 -- scripts/ab-compare.py --base ./oans

For a flake or a race: how often does it fail, before and after a fix. Each
run's outcome is "exit N", or "match" when --match's regex is in its output
(a sanitizer report in a run that still exits 0). Prints the tally, the
seconds per run, and the output of the first run of each non-zero outcome;
--keep DIR saves every failing run's output there.

--budget (default 480 s) stops starting runs once it is spent, so the loop
ends inside the Bash tool's 10-minute limit; the tally says how many ran.
Exit status: 0 when every run exited 0 without a match, 1 otherwise.
"""
import argparse
import collections
import concurrent.futures as cf
import os
import re
import subprocess
import sys
import threading
import time


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("-n", type=int, required=True, help="runs")
    ap.add_argument("-j", type=int, default=len(os.sched_getaffinity(0)),
                    help="runs at once (default: usable cores)")
    ap.add_argument("--match", help="regex; a run whose output matches counts as a failure")
    ap.add_argument("--budget", type=float, default=480, help="seconds; no run starts after it")
    ap.add_argument("--keep", help="directory for every failing run's output")
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    cmd = a.cmd[1:] if a.cmd[:1] == ["--"] else a.cmd
    if not cmd:
        ap.error("no command after --")
    rx = re.compile(a.match) if a.match else None
    if a.keep:
        os.makedirs(a.keep, exist_ok=True)

    start = time.monotonic()
    lock = threading.Lock()
    tally = collections.Counter()
    first = {}
    durations = []
    skipped = 0

    def one(i):
        nonlocal skipped
        if time.monotonic() - start > a.budget:
            with lock:
                skipped += 1
            return
        t = time.monotonic()
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                           errors="replace")
        outcome = "match" if rx and rx.search(p.stdout) else f"exit {p.returncode}"
        with lock:
            durations.append(time.monotonic() - t)
            tally[outcome] += 1
            if outcome != "exit 0":
                first.setdefault(outcome, p.stdout)
                if a.keep:
                    with open(os.path.join(a.keep, f"run-{i}.log"), "w") as f:
                        f.write(p.stdout)

    with cf.ThreadPoolExecutor(a.j) as ex:
        list(ex.map(one, range(a.n)))

    for outcome, text in first.items():
        print(f"--- first '{outcome}' output (last 40 lines):")
        print("\n".join(text.splitlines()[-40:]))
    ran = sum(tally.values())
    print(f"--- {ran} of {a.n} runs" + (f" ({skipped} not started: budget)" if skipped else ""))
    for outcome, n in sorted(tally.items()):
        print(f"{outcome:>10}: {n}")
    if durations:
        durations.sort()
        print(f"seconds per run: median {durations[len(durations) // 2]:.2f}, "
              f"max {durations[-1]:.2f}; wall {time.monotonic() - start:.0f}")
    return 0 if set(tally) <= {"exit 0"} else 1


if __name__ == "__main__":
    sys.exit(main())
