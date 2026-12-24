#!/usr/bin/env python3
"""Replay every bug file through one pool of lanes, as one queue.

    scripts/mutate/replay.py                         # every bug file
    scripts/mutate/replay.py --shard 2/2             # CI's matrix: half the blocks
    scripts/mutate/replay.py scripts/mutate/bugs/glob.txt scripts/mutate/bugs/util.txt
    make mutation-replay [MUTATE_SHARD=I/N]          # the same, from make

`mutate.py --bugs` takes one bug file per run, and each run paid for itself:
a lane setup, a probe build, a baseline, and lanes that sat idle while the
file's last mutants finished (one file had 1 block for 4 lanes). Run in a row
over 32 files on a 4-core CI runner that was ~21 min. Here the lanes are made
once, copied from one built seed tree (mutate.py's `seed`), the baseline runs
once, and the queue holds every block of every file plus one participation
probe per target: a lane takes the next job as soon as it is free, so the
cores stay busy until the queue is empty. A lane prefers a job on the file it
already has built, which saves the restore's rebuild.

Verdicts are mutate_core's own (`evaluate`, `baseline`, `report`), through
mutate.py's wrappers: a survivor whose run skipped a test the baseline ran is
rerun, and `error` if it never runs without a skip that comes and goes. Only
the scheduling is oans's. The run fails when a block survives, when the tool
could not score one (`error`), when only the compiler refused one that has no
`# compiler-only: why` line, or when a target is not compiled into ./test.

Lanes default to twice the cores: a caught mutant often sleeps rather than
computes (a walk that never ends waits out its test's alarm, a lock never
released waits out the tool's timeout), and a sleeping lane leaves its core
idle. On 4 cores, 50 blocks: 4 lanes 24 s, 8 lanes 19 s, 12 and 16 no better.

`--shard I/N` deals the blocks, sorted by file and position, round robin: a
shard number alone reproduces a failure, and a new bug file needs no CI edit.

Measured on 4 pinned cores, the 301 blocks of 32 bug files: `mutate.py --bugs`
per file took ~5 min for a fifth of them; this takes 96 s for all of them.
"""

import argparse
import concurrent.futures
import copy
import os
import shutil
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import mutate  # noqa: E402 - the adapter: Oans, the seed
import mutate_core  # noqa: E402

BUGS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "bugs")


def spec(value):
    try:
        i, n = (int(x) for x in value.split("/", 1))
    except ValueError:
        raise argparse.ArgumentTypeError("expected I/N, got %r" % value)
    if not 1 <= i <= n:
        raise argparse.ArgumentTypeError("shard %d out of range 1..%d" % (i, n))
    return i, n


def load_jobs(project, files, shard):
    """[(bug file, target, original, mutant)] for this shard, in a fixed order."""
    jobs = []
    for path in sorted(files):
        target = mutate.bug_file_target(path)
        if not target:
            raise RuntimeError("%s names no `# file:` target" % path)
        with open(os.path.join(project.repo, target), encoding="utf-8") as f:
            original = f.read()
        bugs = mutate_core.parse_bug_file(path)
        for mutant in mutate_core.bug_mutants(bugs, original):
            jobs.append((path, target, original, mutant))
    if shard:
        i, n = shard
        jobs = jobs[i - 1::n]
    return jobs


class LaneState:
    """Which target a lane last built, and the pre-filter for each target."""

    def __init__(self, lane):
        self.lane = lane
        self.current = None
        self.syntax = {}

    def point_at(self, project, target):
        lane = self.lane
        lane.target = os.path.join(lane.dir, target)
        if target not in self.syntax:
            lane.syntax_file = project.default_syntax_tu(target)
            self.syntax[target] = (lane._syntax_command()
                                   if lane.syntax_file else None)
        lane.syntax_cmd = self.syntax[target]
        self.current = target


def usable_cores():
    """The cores this process may run on: os.cpu_count() ignores taskset and
    cgroup cpusets, and 64 lanes on 4 cores turned 16 mutants into `hang`
    (a loaded suite run outlives the timeout, which can also hide a survivor)."""
    try:
        return len(os.sched_getaffinity(0))
    except AttributeError:
        return os.cpu_count() or 4


def probe(lane, args):
    """mutate_core.check_target_is_built, for whichever target the lane holds,
    and the pre-filter's own check."""
    try:
        mutate.check_syntax_filter(lane, args)
    except RuntimeError as e:
        return str(e)
    with open(lane.target, encoding="utf-8") as f:
        original = f.read()
    lane.write_target("%s\n#error %s\n" % (original, mutate_core.PROBE_MARKER))
    try:
        proc = lane.run_build(args.build_timeout)
    finally:
        lane.write_target(original)
    if proc is not None and proc.returncode == 0:
        return "not compiled into ./test: the build passed with an #error in it"
    return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("files", nargs="*", help="bug files (default: all)")
    ap.add_argument("--shard", type=spec, metavar="I/N")
    ap.add_argument("--lanes", type=int, default=2 * usable_cores(),
                    help="parallel lanes (default: twice the cores this "
                    "process may run on)")
    ap.add_argument("--make-arg", action="append", default=[],
                    help="passed to every build, as mutate.py's")
    ap.add_argument("--workdir", help="where the seed and lanes go "
                    "(default: a temporary directory, removed afterwards)")
    opts = ap.parse_args(argv)

    os.chdir(mutate.Oans.repo)
    files = opts.files or sorted(
        os.path.join("scripts", "mutate", "bugs", f)
        for f in os.listdir(BUGS) if f.endswith(".txt"))
    make_argv = []
    for a in opts.make_arg:
        make_argv += ["--make-arg", a]

    # The core's own defaults for everything this does not decide, so a lane
    # here builds and tests exactly as one of `mutate.py --bugs` does.
    project = mutate.Oans()
    args = mutate_core.build_parser(project, "").parse_args(
        ["--baseline-runs", "1", "--lanes", str(opts.lanes)] + make_argv)
    jobs = load_jobs(project, files, opts.shard)
    if not jobs:
        print("replay: no blocks in this shard")
        return 1
    targets = sorted({t for _, t, _, _ in jobs})
    args.file = targets[0]
    mutate_core.plan(args, len(jobs) + len(targets))

    workdir = opts.workdir or tempfile.mkdtemp(prefix="oans-replay-")
    started = time.time()
    try:
        seed = os.path.join(workdir, "seed")
        mutate.build_seed(seed, make_argv)
        mutate.use_seed(seed, make_argv)
        project = mutate.Oans()
        if project.repo != seed:
            raise RuntimeError("the seed was not usable")
        mutate_core.drop_core_dumps()
        print("replay: %d blocks from %d bug files over %d targets, %d lanes, "
              "%d job%s each%s"
              % (len(jobs), len({p for p, _, _, _ in jobs}), len(targets),
                 args.lanes, args.jobs, "" if args.jobs == 1 else "s",
                 ", shard %d/%d" % opts.shard if opts.shard else ""),
              flush=True)

        lanes = [mutate_core.Lane(workdir, i, args, project)
                 for i in range(args.lanes)]
        with concurrent.futures.ThreadPoolExecutor(len(lanes)) as pool:
            list(pool.map(lambda lane: lane.setup(), lanes))
        states = [LaneState(lane) for lane in lanes]
        for s in states:
            s.point_at(project, targets[0])

        # Once, for the whole run. It also probes targets[0].
        green = mutate.baseline(lanes[0], args, print)
        args.test_timeout = max(20, int(6 * green))
        print("replay: baseline green in %.1fs, test timeout %ds, %.0fs so far"
              % (green, args.test_timeout, time.time() - started), flush=True)

        # The queue: one probe per remaining target first, so a target outside
        # the binary fails early, then every block.
        pending = [("probe", t, None, None) for t in targets[1:]]
        # Round robin across bug files: one file's slow blocks (a hang waits
        # out its test's alarm) spread over the run instead of ending it.
        by_file = {}
        for k, (path, t, original, m) in enumerate(jobs):
            by_file.setdefault(path, []).append(
                ("mutant", t, (k, path, original), m))
        rows = list(by_file.values())
        pending += [row[i] for i in range(max(map(len, rows)))
                    for row in rows if i < len(row)]
        lock = threading.Lock()
        results, problems = [], []

        def take(state):
            with lock:
                if not pending:
                    return None
                for k, job in enumerate(pending):
                    if job[1] == state.current:
                        return pending.pop(k)
                return pending.pop(0)

        def worker(state):
            lane = state.lane
            while True:
                job = take(state)
                if job is None:
                    return
                kind, target, where, mutant = job
                state.point_at(project, target)
                if kind == "probe":
                    trouble = probe(lane, args)
                    if trouble:
                        with lock:
                            problems.append("%s: %s" % (target, trouble))
                    continue
                k, path, original = where
                began = time.time()
                try:
                    verdict, caught_by = mutate.evaluate(lane, mutant,
                                                         args, original)
                except Exception as e:  # noqa: BLE001 - as run_mutants does
                    verdict, caught_by = "error", ["%s: %s"
                                                   % (type(e).__name__, e)]
                finally:
                    lane.write_target(original)
                with lock:
                    results.append(dict(k=k, path=path, target=target,
                                        name=mutant["name"], verdict=verdict,
                                        caught_by=caught_by))
                    print("[%d/%d] %5.1fs %-22s %-40s %s"
                          % (len(results), len(jobs), time.time() - began,
                             os.path.basename(path)[:22],
                             mutant["name"][:40], verdict), flush=True)

        with concurrent.futures.ThreadPoolExecutor(len(states)) as pool:
            list(pool.map(worker, states))
    finally:
        if not opts.workdir:
            shutil.rmtree(workdir, ignore_errors=True)

    # Per bug file, in the core's own words.
    failed = bool(problems)
    harness = project.harness
    meant = {p: mutate.compiler_only_blocks(p) for p, _, _, _ in jobs}
    for r in sorted(results, key=lambda r: r["k"]):
        failed |= mutate.note_compiler(r["name"], r["verdict"], meant[r["path"]])
    for path in sorted({r["path"] for r in results}):
        mine = sorted((r for r in results if r["path"] == path),
                      key=lambda r: r["k"])
        a = copy.copy(args)
        a.file = mine[0]["target"]
        original = next(o for p, _, o, _ in jobs if p == path)
        print("\n=== %s ===" % path, end="")
        counts = mutate_core.report(mine, a, original, harness)
        failed |= bool(counts["survived"] or counts["error"])
    mutate.report_compiler()
    for p in problems:
        print("\nreplay: %s" % p)
    print("\nreplay: %d blocks in %.0fs%s"
          % (len(results), time.time() - started,
             "" if not failed else ", FAILED"))
    return 1 if failed else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except RuntimeError as e:
        print("\nreplay: %s" % e, file=sys.stderr)
        sys.exit(2)
