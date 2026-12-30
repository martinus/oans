#!/usr/bin/env python3
"""bench-upstream.py: oans against upstream duperemove on a real tree, cold.

    scripts/bench-upstream.py --tree DIR [--fresh N] [--rerun N] [--out DIR]
    scripts/bench-upstream.py --dedupe SRC [--rounds N] [--out DIR]

`scripts/bench.py` times `-rq`, which oans answers without building the
duplicate report and duperemove answers with it, so it cannot compare the two.
This harness runs what a user runs without `-d`: `<bin> -r --hashfile=HF TREE`,
report on stdout (saved), cold (`drop_caches`) before every timed run.

  * fresh   no hashfile: walk, hash everything, find duplicates, print them.
  * rerun   from a reflink copy of that binary's own fresh hashfile, nothing
            changed: walk, stat, find duplicates, print them.

`--dedupe SRC` times `-dr` instead, never on SRC itself: every round copies SRC
(`cp -a --reflink=never`) under ~/.itest-scratch, runs a fresh `-dr`, then a
cold `-dr` rerun, and records `btrfs filesystem du` of the copy after each.

Each run goes through scripts/rss-trace.py (wall, user, sys, peak RSS, block
I/O, an RSS timeline). Per run it also records what the report lists (see
report_summary(): both tools print an extent group once per window, and
duperemove a whole-file one too, so groups are also counted once by id; the summary's group columns are those) and stderr
grouped by message with paths and numbers masked. duperemove prints its scan
errors on stdout, inside the report: grep the .out for them. A dedupe round
waits for idle disks after each copy and delete (settle()). Results:
OUT/runs.jsonl, a summary table (medians) on stdout, OUT/<run>.{out,err,tsv};
`--summary` reprints it, re-reading the reports.

Binaries: `--bin LABEL=PATH`, `LABEL=build:REF` (oans from git, cached like
bench.py's), or `LABEL=upstream:TAG` (duperemove TAG from GitHub, built once into
~/.cache/oans-bins/duperemove-TAG). Default: oans=build:origin/main and
duperemove=upstream:v0.15.2. Each binary runs with its own defaults (threads,
block size), which is what a user gets.

Examples (docs/benchmarks.md, "oans vs duperemove 0.15.2 on a real home directory")
  # A 5.4M-file home snapshot: one fresh run and 3 reruns each (~1.5 h).
  scripts/bench-upstream.py --tree SNAPSHOT/martinus --fresh 1 --rerun 3

  # More reruns from the hashfiles that run left, without a fresh run.
  scripts/bench-upstream.py --tree SNAPSHOT/martinus --fresh 0 --rerun 2 \
      --seed oans=OUT/oans.hash --seed duperemove=OUT/duperemove.hash --out OUT2

  # A smaller real tree.
  scripts/bench-upstream.py --tree ~/gra --fresh 3 --rerun 5

  # Dedupe on unshared copies of ~/gra (SRC is only read).
  scripts/bench-upstream.py --dedupe ~/gra --rounds 3
"""
from __future__ import annotations

import argparse
import json
import os
import random
import re
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bench import BIN_CACHE, build_ref, cold_supported, drop_caches, fs_type  # noqa: E402

HERE = Path(__file__).resolve().parent
SCRATCH = Path.home() / ".itest-scratch"
UPSTREAM = "https://github.com/markfasheh/duperemove.git"
SHOWING = re.compile(rb"Showing (\d+) identical (files|extents) of length (\d+) with id ([0-9a-f]+)")
MEMBER = re.compile(rb'^(\d+)\t"(.*)"$')
TRACE = re.compile(r"(\w+)=(-?\d[\d.]*)")


def build_upstream(tag: str) -> str:
    """duperemove TAG, cloned and built once into BIN_CACHE/duperemove-TAG."""
    dest = BIN_CACHE / f"duperemove-{tag}"
    binary = dest / "duperemove"
    if binary.exists():
        return str(binary)
    src = BIN_CACHE / "src" / f"duperemove-{tag}"
    if not src.exists():
        src.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "clone", "-q", "--depth", "1", "--branch", tag, UPSTREAM, str(src)],
                       check=True)
    subprocess.run(["make", "-C", str(src), f"-j{os.cpu_count()}", "duperemove"], check=True,
                   stdout=subprocess.DEVNULL)
    dest.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src / "duperemove", binary)
    return str(binary)


def resolve_bin(spec: str) -> tuple[str, str]:
    label, _, what = spec.partition("=")
    if not what:
        sys.exit(f"--bin {spec}: want LABEL=PATH|build:REF|upstream:TAG")
    if what.startswith("build:"):
        return label, build_ref(what[len("build:"):])
    if what.startswith("upstream:"):
        return label, build_upstream(what[len("upstream:"):])
    path = Path(what).expanduser().resolve()
    if not os.access(path, os.X_OK):
        sys.exit(f"--bin {spec}: {path} is not executable")
    return label, str(path)


def version(binary: str) -> str:
    r = subprocess.run([binary, "--version"], capture_output=True, text=True)
    return (r.stdout or r.stderr).strip().splitlines()[0] if (r.stdout or r.stderr) else "?"


def rm_hashfile(hf: Path) -> None:
    for suffix in ("", "-wal", "-shm", "-journal"):
        Path(str(hf) + suffix).unlink(missing_ok=True)


def report_summary(out: Path) -> dict:
    """What a run's report lists, per kind ("identical files" / "identical
    extents"), two ways:

      * as printed: groups, and the bytes a dedupe could free, sum of
        (n-1) x length. duperemove prints a group once per window (batch of
        1024 scanned files) it has members in, up to 410 times on a 5.4M-file
        tree, and so does oans with extent groups (up to 1.16.1 with all), so
        these sums count bytes many times over.
      * once (`*_once`): groups by (kind, id, length), each member (offset,
        file) once, then (members-1) x length. Compare tools on these.

    Also `ext_members_in_whole`: how many extent-group members are files the
    report also lists as whole-file duplicates (duperemove: 96 %, oans: 0)."""
    printed = {k: [0, 0] for k in ("files", "extents")}
    once: dict[tuple, set[int]] = {}
    whole: set[bytes] = set()
    ext_files: list[bytes] = []
    cur = None
    with open(out, "rb") as f:  # line by line: duperemove's report can be 6 GB
        for line in f:
            if line.startswith(b"Showing "):
                m = SHOWING.match(line)
                if not m:
                    cur = None
                    continue
                n, kind, length = int(m[1]), m[2].decode(), int(m[3])
                printed[kind][0] += 1
                printed[kind][1] += (n - 1) * length
                cur = (kind, m[4], length)
                once.setdefault(cur, set())
                continue
            if cur is None:
                continue
            m = MEMBER.match(line)
            if not m:
                if not line.startswith(b"Start"):
                    cur = None
                continue
            once[cur].add(hash((m[1], m[2])))
            if cur[0] == "files":
                whole.add(m[2])
            else:
                ext_files.append(m[2])
    rep = {}
    for kind, (groups, savable) in printed.items():
        k = kind[:-1]
        rep[f"{k}_groups"], rep[f"savable_{kind}"] = groups, savable
        sets = [(length, mem) for (kd, _id, length), mem in once.items() if kd == kind]
        rep[f"{k}_groups_once"] = len(sets)
        rep[f"{k}_members_once"] = sum(len(mem) for _l, mem in sets)
        rep[f"savable_{kind}_once"] = sum((len(mem) - 1) * length for length, mem in sets)
    rep["groups"] = rep["file_groups"] + rep["extent_groups"]
    rep["savable"] = rep["savable_files"] + rep["savable_extents"]
    rep["ext_members_in_whole"] = sum(1 for fn in ext_files if fn in whole)
    rep["ext_members"] = len(ext_files)
    return rep


_MASK = [(re.compile(r'"[^"]*"|/\S+'), "PATH"), (re.compile(r"\b\d+\b"), "N")]


def error_kinds(err: Path) -> dict[str, int]:
    """stderr lines grouped by message, paths and numbers masked; progress and
    timing lines (rss-trace's own, `time`'s) are not errors."""
    kinds: dict[str, int] = {}
    for line in err.read_text(errors="replace").splitlines():
        line = line.strip()
        if not line:
            continue
        for rx, sub in _MASK:
            line = rx.sub(sub, line)
        kinds[line[:120]] = kinds.get(line[:120], 0) + 1
    return dict(sorted(kinds.items(), key=lambda kv: -kv[1]))


def btrfs_du(path: Path) -> dict:
    r = subprocess.run(["btrfs", "filesystem", "du", "-s", "--raw", str(path)],
                       capture_output=True, text=True, check=True)
    total, excl, shared = (int(x) for x in r.stdout.splitlines()[-1].split()[:3])
    return {"total": total, "exclusive": excl, "shared": shared}


def _disk_writes() -> int:
    """Sectors written by all whole disks (nvme*n*, sd*, vd*), from /proc/diskstats."""
    total = 0
    for line in open("/proc/diskstats"):
        f = line.split()
        if re.fullmatch(r"nvme\d+n\d+|[sv]d[a-z]+", f[2]):
            total += int(f[9])
    return total


def settle(quiet_s: float = 3.0, limit_s: float = 300.0) -> None:
    """Wait until no disk has written for `quiet_s`: btrfs frees a deleted
    tree and writes back a fresh copy in the background, and a run timed over
    that (one dedupe run went 3.9 -> 12.1 s) measures the cleaner."""
    subprocess.run(["sync"])
    t0 = time.monotonic()
    last, still = _disk_writes(), time.monotonic()
    while time.monotonic() - t0 < limit_s:
        time.sleep(0.5)
        now = _disk_writes()
        if now != last:
            last, still = now, time.monotonic()
        elif time.monotonic() - still >= quiet_s:
            return


def timed(label: str, cmd: list[str], out_dir: Path, name: str) -> dict:
    """One cold run under rss-trace.py; returns its record."""
    drop_caches()
    out, err, tsv = (out_dir / f"{name}.{ext}" for ext in ("out", "err", "tsv"))
    t0 = time.strftime("%H:%M:%S")
    r = subprocess.run([sys.executable, str(HERE / "rss-trace.py"), "-i", "1", "-o", str(tsv),
                        "--stdout", str(out), "--stderr", str(err), "--", *cmd],
                       capture_output=True, text=True)
    line = next((ln for ln in r.stdout.splitlines() if ln.startswith("TRACE")), "")
    vals = {k: float(v) for k, v in TRACE.findall(line)}
    rec = {"name": name, "bin": label, "start": t0, "cmd": cmd, "rc": int(vals.get("rc", -1)),
           "wall": vals.get("wall"), "user": vals.get("user"), "sys": vals.get("sys"),
           "rss_mib": vals.get("maxrss_mb"), "read_mib": vals.get("read_mb"),
           "write_mib": vals.get("write_mb"), "report": report_summary(out),
           "errors": error_kinds(err)}
    print(f"  {name:<28} rc={rec['rc']} wall={rec['wall']:8.1f}s user={rec['user']:8.1f}s "
          f"sys={rec['sys']:7.1f}s rss={rec['rss_mib']:7.0f} MiB groups={rec['report']['groups']} "
          f"err-lines={sum(rec['errors'].values())}", flush=True)
    return rec


def scan_bench(a, bins: dict[str, str], out_dir: Path, log) -> None:
    tree = Path(a.tree).expanduser().resolve()
    if fs_type(tree) not in ("btrfs", "xfs"):
        sys.exit(f"{tree}: not btrfs or xfs; both tools refuse or no-op there")
    seed: dict[str, Path] = {}
    for spec in a.seed or []:
        label, _, hf = spec.partition("=")
        if label not in bins or not Path(hf).is_file():
            sys.exit(f"--seed {spec}: want LABEL=HASHFILE for a --bin label")
        seed[label] = Path(hf).expanduser().resolve()
    for r in range(a.fresh):
        for label in random.sample(list(bins), len(bins)):
            hf = out_dir / f"{label}.hash"
            rm_hashfile(hf)
            rec = timed(label, [bins[label], "-r", f"--hashfile={hf}", str(tree)], out_dir,
                        f"fresh-{label}-{r + 1}")
            log(dict(rec, phase="fresh", round=r + 1))
            seed[label] = hf
    for r in range(a.rerun):
        for label in random.sample(list(bins), len(bins)):
            if label not in seed:
                sys.exit(f"--rerun: no hashfile for {label}: --fresh 1 or --seed")
            hf = out_dir / f"{label}.rerun.hash"
            rm_hashfile(hf)
            subprocess.run(["cp", "--reflink=always", str(seed[label]), str(hf)], check=True)
            rec = timed(label, [bins[label], "-r", f"--hashfile={hf}", str(tree)], out_dir,
                        f"rerun-{label}-{r + 1}")
            log(dict(rec, phase="rerun", round=r + 1))
            rm_hashfile(hf)


def dedupe_bench(a, bins: dict[str, str], out_dir: Path, log) -> None:
    src = Path(a.dedupe).expanduser().resolve()
    base = SCRATCH / "bench-upstream"
    if fs_type(SCRATCH) != "btrfs":
        sys.exit(f"{SCRATCH}: --dedupe needs btrfs (it reads `btrfs filesystem du`)")
    base.mkdir(parents=True, exist_ok=True)
    for r in range(a.rounds):
        for label in random.sample(list(bins), len(bins)):
            copy = base / label
            if copy.exists():
                shutil.rmtree(copy)
            subprocess.run(["cp", "-a", "--reflink=never", str(src), str(copy)], check=True)
            settle()
            before = btrfs_du(copy)
            hf = out_dir / f"{label}.dedupe.hash"
            rm_hashfile(hf)
            for phase in ("fresh", "rerun"):
                rec = timed(label, [bins[label], "-dr", f"--hashfile={hf}", str(copy)], out_dir,
                            f"dedupe-{phase}-{label}-{r + 1}")
                rec["du_before"], rec["du_after"] = before, btrfs_du(copy)
                log(dict(rec, phase=f"dedupe-{phase}", round=r + 1))
                before = rec["du_after"]
            rm_hashfile(hf)
            shutil.rmtree(copy)
            settle()


def summary(records: list[dict]) -> None:
    def med(xs):
        return statistics.median(xs) if xs else float("nan")

    cells: dict[tuple[str, str], list[dict]] = {}
    for rec in records:
        cells.setdefault((rec["phase"], rec["bin"]), []).append(rec)
    print(f"\n{'phase':<14} {'bin':<12} {'n':>2} {'wall s':>9} {'user s':>9} {'sys s':>8} "
          f"{'RSS MiB':>8} {'read GiB':>8} {'wrote GiB':>9} {'file grp':>9} {'files GiB':>9} "
          f"{'ext grp':>9} {'ext GiB':>8} {'err lines':>9}")
    for (phase, label), recs in sorted(cells.items()):
        print(f"{phase:<14} {label:<12} {len(recs):>2} {med([x['wall'] for x in recs]):9.1f} "
              f"{med([x['user'] for x in recs]):9.1f} {med([x['sys'] for x in recs]):8.1f} "
              f"{med([x['rss_mib'] for x in recs]):8.0f} "
              f"{med([x.get('read_mib') or 0 for x in recs]) / 1024:8.1f} "
              f"{med([x.get('write_mib') or 0 for x in recs]) / 1024:9.1f} "
              f"{med([x['report']['file_groups_once'] for x in recs]):9.0f} "
              f"{med([x['report']['savable_files_once'] for x in recs]) / 2**30:9.2f} "
              f"{med([x['report']['extent_groups_once'] for x in recs]):9.0f} "
              f"{med([x['report']['savable_extents_once'] for x in recs]) / 2**30:8.2f} "
              f"{med([sum(x['errors'].values()) for x in recs]):9.0f}")
    for rec in records:
        if "du_after" in rec:
            freed = rec["du_before"]["exclusive"] - rec["du_after"]["exclusive"]
            print(f"  {rec['name']:<28} exclusive {rec['du_before']['exclusive'] / 2**30:7.2f} -> "
                  f"{rec['du_after']['exclusive'] / 2**30:7.2f} GiB (freed {freed / 2**30:.2f} GiB)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter, epilog="")
    ap.add_argument("--tree", help="tree to scan (never deduped)")
    ap.add_argument("--dedupe", metavar="SRC", help="time -dr on fresh copies of SRC instead")
    ap.add_argument("--bin", action="append", help="LABEL=PATH|build:REF|upstream:TAG")
    ap.add_argument("--fresh", type=int, default=1, help="fresh runs per binary (default 1)")
    ap.add_argument("--rerun", type=int, default=3, help="reruns per binary (default 3)")
    ap.add_argument("--seed", action="append", metavar="LABEL=HASHFILE",
                    help="start LABEL's reruns from a reflink copy of HASHFILE (only read), "
                         "e.g. an earlier fresh run's; then --fresh 0 is allowed")
    ap.add_argument("--rounds", type=int, default=1, help="--dedupe rounds per binary (default 1)")
    ap.add_argument("--out", default="/var/tmp/oans-bench/upstream", help="results directory")
    ap.add_argument("--summary", action="store_true", help="only print OUT/runs.jsonl's summary")
    a = ap.parse_args()
    out_dir = Path(a.out).expanduser()
    jsonl = out_dir / "runs.jsonl"
    if a.summary:
        records = [json.loads(ln) for ln in jsonl.read_text().splitlines()]
        for rec in records:  # re-read with this version's parsers
            rec["report"] = report_summary(out_dir / f"{rec['name']}.out")
            rec["errors"] = error_kinds(out_dir / f"{rec['name']}.err")
        summary(records)
        return
    if bool(a.tree) == bool(a.dedupe):
        sys.exit("give exactly one of --tree or --dedupe")
    if not cold_supported():
        sys.exit("cold runs need `sudo -n tee /proc/sys/vm/drop_caches` (check `sudo -n -l`)")
    out_dir.mkdir(parents=True, exist_ok=True)
    if fs_type(out_dir) == "tmpfs":
        sys.exit(f"{out_dir}: tmpfs; put results on disk")
    bins = dict(resolve_bin(s) for s in (a.bin or ["oans=build:origin/main",
                                                    "duperemove=upstream:v0.15.2"]))
    for label, path in bins.items():
        print(f"{label}: {path} ({version(path)})")
    records: list[dict] = []

    def log(rec: dict) -> None:
        records.append(rec)
        with open(jsonl, "a") as f:
            f.write(json.dumps(rec) + "\n")

    (dedupe_bench if a.dedupe else scan_bench)(a, bins, out_dir, log)
    summary(records)


if __name__ == "__main__":
    main()
