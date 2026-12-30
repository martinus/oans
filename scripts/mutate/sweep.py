#!/usr/bin/env python3
"""The survivor sweep over every source a branch changed, as one short report.

    scripts/mutate/sweep.py [BASE] [--file SRC ...] [--budget S] [--fresh] [-- MUTATE_ARGS]

Runs `mutate.py --diff BASE` for each `src/*.c` that differs from the merge base
with BASE (default origin/main), uncommitted edits included, and prints what no
test noticed: file:line, the change, the source line. One file after the other,
each on all lanes: agents that started a sweep per file at once overloaded the
machine and read the timeouts as hangs.

Each finished sweep is kept in ~/.cache/oans-sweep/<worktree>. The next one of the
same source prints it again when nothing under src/, tests/unit/ or the Makefile
changed, so a second look at the list costs nothing. When only the tests changed
it asks about the survivors alone: a mutant that was caught stays caught, unless a
test was weakened. Anything else, and --fresh, sweeps the source from the start.

A Bash call ends at 10 minutes, so no file starts after --budget seconds
(default 540) and one that runs then is stopped; the files left are named, for
`--file`. `hang` is a mutant that ran into the test timeout.

Exit status 0 when every file was swept, whatever survived (some always do: an
error path, a free, a statistic); 1 when one could not be or was left out.
"""

import argparse
import hashlib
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


def digest(*paths):
    """Of the content of every file git would take under paths, as it is now."""
    names = subprocess.run(["git", "-C", REPO, "ls-files", "-z", "-co", "--exclude-standard",
                            "--", *paths], check=True, capture_output=True, text=True).stdout
    h = hashlib.sha256()
    for name in sorted(set(names.split("\0")) - {""}):
        try:
            with open(os.path.join(REPO, name), "rb") as f:
                h.update(name.encode() + b"\0" + hashlib.sha256(f.read()).digest())
        except FileNotFoundError:           # deleted, not yet staged
            pass
    return h.hexdigest()


def cache_path(src):
    root = os.environ.get("OANS_SWEEP_DIR") or os.path.expanduser("~/.cache/oans-sweep")
    key = os.path.basename(REPO) + "-" + hashlib.sha1(REPO.encode()).hexdigest()[:8]
    return os.path.join(root, key, os.path.basename(src) + ".json")


def left_over(results):
    return [r for r in results if r["verdict"] in ("survived", "hang", "error")]


def lines_to_ask(old, now):
    """What the sweep `old` leaves to do under `now`: None for all of it, else the
    lines of the mutants to ask about again."""
    if not old or old["key"]["code"] != now["code"] or old["key"]["how"] != now["how"]:
        return None
    if old["key"]["tests"] == now["tests"]:
        return []
    lines = {r.get("line") for r in left_over(old["results"])}
    return None if None in lines else sorted(lines)


def merge(old, new, asked):
    """The results of `old`, but for the lines `new` asked about. Whole lines: two
    mutants of one may have the same name."""
    kept = [r for r in old if r.get("line") not in asked]
    return sorted(kept + new, key=lambda r: r.get("line") or 0)


def survivors(src, results):
    """One line per mutant that no test caught."""
    with open(os.path.join(REPO, src), encoding="utf-8") as f:
        lines = f.read().split("\n")
    out = []
    for r in results:
        if r["verdict"] in ("survived", "hang"):
            text = lines[r["line"] - 1].strip() if r.get("line") else ""
            out.append(f"  {src}:{r.get('line')}  {r['verdict']}  {r['name']}  | {text[:90]}")
    return out


def sweep(src, base, limit, extra, fresh=False):
    """(message, survivor lines, whether the sweep finished)"""
    now = {"code": digest("src", "Makefile", "scripts/mutate/*.py"),
           "tests": digest("tests/unit"),
           "how": [subprocess.run(["git", "-C", REPO, "merge-base", base, "HEAD"], check=True,
                                  capture_output=True, text=True).stdout.strip(), *extra]}
    cache, old = cache_path(src), None
    try:
        with open(cache, encoding="utf-8") as f:
            old = json.load(f)
    except (OSError, ValueError):
        pass
    ask = None if fresh else lines_to_ask(old, now)
    note = ""
    if ask is None:
        what = ["--diff", base]
    elif ask:
        what = ["--lines", ",".join(map(str, ask))]
        note = f", {len(left_over(old['results']))} of an earlier sweep asked again"
    else:
        left = survivors(src, old["results"])
        why = "as before, nothing changed" if old["key"] == now else "as before, none was left"
        return f"{len(old['results'])} mutants, {len(left)} not noticed ({why})", left, True
    with tempfile.TemporaryDirectory(prefix="oans-sweep-") as tmp:
        out = os.path.join(tmp, "r.json")
        cmd = [sys.executable, os.path.join(HERE, "mutate.py"), "--file", src,
               *what, "--json", out] + extra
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
        with open(out, encoding="utf-8") as f:
            results = json.load(f)["results"]
    if ask:
        results = merge(old["results"], results, set(ask))
    os.makedirs(os.path.dirname(cache), exist_ok=True)
    with open(cache + ".new", "w", encoding="utf-8") as f:
        json.dump({"key": now, "results": results}, f)
    os.replace(cache + ".new", cache)
    left = survivors(src, results)
    return f"{len(results)} mutants, {len(left)} not noticed{note}", left, True


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("base", nargs="?", default="origin/main")
    ap.add_argument("--file", action="append", help="only this source; repeatable")
    ap.add_argument("--budget", type=int, default=540)
    ap.add_argument("--fresh", action="store_true", help="forget the last sweep")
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
        what, lines, ok = sweep(src, args.base, left, extra, args.fresh)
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
