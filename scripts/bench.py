#!/usr/bin/env python3
"""oans benchmark harness — the single entry point for scan/hash/dedupe timing.

This subsumes the older bench-*.sh scripts (bench-scan, bench-scan-cold,
bench-ram): one tool that generates reproducible trees, runs a MATRIX of
binaries x thread-settings x env-variants over one or more workload profiles,
cold or warm, interleaved across rounds, and prints wall / user / sys / peak-RSS
with mean/median/min/max.

    scripts/bench.py --help

Design (so future needs extend it without a rewrite):
  * PROFILES  — declarative workload definitions (tree shape + what it stresses).
                Add a key; nothing else changes. Sizes target ~10 s cold on NVMe.
  * a "cell"  — one point in the run matrix = (binary, io-threads, walk-threads,
                hash-threads, env-variant). The matrix is the cartesian product of whatever you
                pass; the label shows only the dimensions that actually vary.
  * metrics   — parsed from `/usr/bin/time -f`, so adding a metric is one token.
  * cold      — `sudo tee /proc/sys/vm/drop_caches` before every timed run (the
                dev box enables exactly this via sudoers); auto-falls back to warm.

Everything is non-destructive: runs use `-rq` (scan, no -d), so a tree is
generated once and reused across every run and binary. `--args=-d` is the one
exception: allowed only on a generated profile tree or a `--tree` strictly
inside ~/.itest-scratch, so the user's own data is never deduped, and only for
a matrix of exactly one timed run (every later run would dedupe nothing; time
dedupe with scripts/bench-dedupe.py). A generated tree loses its manifest
before that run, so the next invocation regenerates it.

The flags below replace loops agents kept writing by hand: `--stats` the
`for i ..; rm hash*; drop_caches; DUPEREMOVE_SCAN_STATS=1 ./oans | grep
scan-stats` loop, `--hashfile` the `cp --reflink` hashfile snapshots, `--tree`
a hand-timed directory, `--host` an ssh run with a remote `git archive` build.

Examples
  # Default: the 'realistic' profile, current ./oans, cold, 5 rounds.
  scripts/bench.py

  # A/B two binaries on two profiles; build:REF builds and caches the base.
  scripts/bench.py -p mixed,bigfile --bin base=build:origin/main --bin new=./oans

  # Sweep walker threads (decoupled from the hashing pool) on a real tree.
  scripts/bench.py -p git --walk-threads 4,8,16,32

  # Sweep the hashing pool with the walkers held at 8.
  scripts/bench.py -p many --walk-threads 8 --hash-threads 8,16,32,48

  # Sweep io-threads and also capture peak RSS.
  scripts/bench.py -p many --io-threads 2,4,8,16 --rss

  # Without --io-threads every cell runs the binary's own storage-derived
  # thread counts, what a user gets. Sweep them against fixed counts (N passes
  # --io-threads=N --cpu-threads=N); --walk-threads still pins the walkers.
  # Compare with numbers from before the default was auto: --io-threads 8.
  scripts/bench.py -p many --io-threads auto,8,32 --walk-threads 8

  # Print each cell's command line and environment; time nothing.
  scripts/bench.py -p many --io-threads auto,8 --dry-run

  # Compare an env-gated code experiment against the baseline.
  scripts/bench.py -p git --variant pipe: --variant sep:DUPEREMOVE_SEPARATE_PHASES=1

  # Time reruns with an up-to-date hashfile (walk-bound) instead of first scans.
  scripts/bench.py -p many,git --walk-threads 8,16 --rerun

  # The scan-stats counters per cell (median), those that differ most first;
  # --stats=REGEX prints every counter whose key matches instead.
  scripts/bench.py -p many --bin base=build:origin/main --bin new=./oans --stats
  scripts/bench.py -p many --stats='consumer|csum-phases'

  # Any directory as a profile (not tmpfs: oans cannot scan it).
  scripts/bench.py --tree ~/.itest-scratch/mytree --warm -r 3

  # Warm reruns of a huge tree from a hashfile already built for it: every run
  # starts from a reflink copy in the workdir; the original is never written.
  scripts/bench.py --tree /home/.oans-bench/p --rerun --warm -r 3 \
      --hashfile /var/tmp/oans-bench/413/p413.hash --stats=consumer

  # Extra oans options for every run. -d only on a generated tree or a --tree
  # inside ~/.itest-scratch, and for one timed run (bench-dedupe.py times dedupe).
  scripts/bench.py -p many --args=-d -r 1

  # A base binary for a check of your own, built once per commit.
  BASE=$(scripts/bench.py --print-build origin/main)

  # The same matrix on another machine (build:REF binaries only, built there).
  scripts/bench.py --host podfather@speichi -p big -r 1 --bin new=build:HEAD
"""
from __future__ import annotations

import argparse
import filecmp
import hashlib
import json
import math
import os
import random
import re
import shlex
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path

AUTO = None          # an io-threads cell that passes no thread flags (the default)
DROP_CACHES = "echo 3 | sudo -n tee /proc/sys/vm/drop_caches"


# --------------------------------------------------------------------------- #
# Workload profiles. Each is a tree shape; sizes target ~10 s cold on NVMe.
# `git` is special: it benchmarks an existing real tree (default ~/git) instead
# of generating one — the canonical 174k-file case.
# --------------------------------------------------------------------------- #
@dataclass
class Profile:
    note: str
    unique: int = 0          # unique files (hashed, never deduped)
    dup_groups: int = 0      # duplicated groups (the dedupe/find_dupes work)
    copies: int = 3          # files per duplicated group (incl. original)
    mean_kb: int = 1024      # exponential mean file size
    min_kb: int = 16
    max_kb: int = 65536
    big_mb: int = 0          # if >0, add one deliberately huge file of this size
    frag_stride_kb: int = 0  # if >0, fragment every file on this stride (see _fragment)
    external: str | None = None   # benchmark this existing path, don't generate


PROFILES: dict[str, Profile] = {
    # The everyday regression profile: many unique files + a slice of duplicates,
    # so BOTH the hashing and the find_dupes/dedupe phases run. High file count
    # makes it btrfs-metadata-walk-bound, like a real source/data tree.
    "realistic": Profile(
        note="~65k files, exp sizes, 2k dup groups — hashing + find_dupes, walk-bound",
        unique=60000, dup_groups=2000, copies=3, mean_kb=128, min_kb=8, max_kb=131072),
    # Pure hashing, many-small-few-large, no duplicates. Data-bandwidth bound.
    "mixed": Profile(
        note="~8k files, exp sizes up to 512 MiB, no dups — pure hashing, bandwidth-bound",
        unique=8000, dup_groups=0, mean_kb=4096, min_kb=64, max_kb=524288),
    # Adversarial idle-tail: a mixed background plus one huge file. Largest-first
    # scheduling matters here; try --io-threads 2 to make any tail visible.
    "bigfile": Profile(
        note="mixed background + one 10 GiB file — largest-first idle-tail case",
        unique=2000, dup_groups=0, mean_kb=1024, min_kb=16, max_kb=131072, big_mb=10240),
    # Lots of tiny dup-heavy files: stresses the find_dupes search pool + walk.
    "many": Profile(
        note="~250k tiny dup-heavy files — find_dupes pool + metadata walk",
        unique=50000, dup_groups=50000, copies=4, mean_kb=8, min_kb=4, max_kb=64),
    # A few large files: stresses the per-thread read buffers (RSS profile).
    "big": Profile(
        note="~48 x 40 MiB files — per-thread read buffers; pair with --rss",
        unique=48, dup_groups=1, copies=2, mean_kb=40000, min_kb=40000, max_kb=40000),
    # Few large files, each shredded into tens of thousands of extents. Every
    # other profile here generates ~1 extent/file (as does a real source tree:
    # ~/git/linux measures 1.17 mean, p99 2), which hides all per-file
    # extent-list cost. This is the shape a long-lived dedupe target actually
    # degrades into - dedupe fragments what it shares - and the only profile
    # where the get_extent() resume cursor (#134) is measurable: it was 49% of
    # all CPU before that fix, and nothing here would have caught a regression.
    # This is a CPU-cost detector, so run it --warm: a cold run buries the signal
    # under 4 GiB of read I/O. `user` always shows it; for it to show in *wall*
    # too, pair with --io-threads 2, since 8 files across 8 threads is one file
    # per thread and the extra CPU just overlaps (measured: at 8 threads wall is
    # 2.51 vs 2.50 while user is 3.05 vs 1.05; at 2 threads wall is 3.32 vs 2.51).
    "fragmented": Profile(
        note="8 x 512 MiB, ~32k extents each — per-file extent-list cost; --warm, pair with --io-threads 2",
        unique=8, dup_groups=0, mean_kb=524288, min_kb=524288, max_kb=524288,
        frag_stride_kb=32),
    # Not generated: an existing real tree (override with --external PATH).
    "git": Profile(note="existing real tree (default ~/git)", external="~/git"),
}


# --------------------------------------------------------------------------- #
# Tree generation. Plans (path,size) in Python (exponential sizes, seeded ->
# reproducible), fills content in parallel via demo/gen.py workers, then makes
# duplicate copies with `cp --reflink=never`. A manifest records the params so a
# tree is regenerated only when its shape changes.
# --------------------------------------------------------------------------- #
HERE = Path(__file__).resolve().parent
GEN_PY = HERE / "demo" / "gen.py"


def _exp_size_kb(rng: random.Random, mean: int, lo: int, hi: int) -> int:
    u = max(rng.random(), 1e-9)
    s = int(-mean * math.log(u))
    s = max(lo, min(hi, s))
    return max(4, (s // 4) * 4)


def _fragment(tree: Path, stride_kb: int) -> None:
    """Shred every file into extents by rewriting one block per stride, randomly.

    On btrfs a rewrite is copy-on-write, so each one lands as its own extent:
    512 MiB at stride 32 comes back as ~16k extents. Random order matters - in
    ascending order the allocator can merge neighbours back together and the
    file stays nearly contiguous.

    Must run *after* the `cp` pass: cp writes its destination sequentially, so
    copying a fragmented original yields a contiguous copy.

    Content varies per write (a rotating pool of random blocks) so the rewrites
    do not turn into a tree full of identical blocks, which would be a different
    workload than intended under --dedupe-options=partial.
    """
    stride = stride_kb * 1024
    block = stride // 2
    rng = random.Random(20260725)
    pool = [os.urandom(block) for _ in range(64)]

    # Commit the freshly written content first. Without this the rewrites below
    # land on pages that are still dirty, so they replace them in place, no
    # copy-on-write happens, and writeback lays the file out contiguously - the
    # tree comes back at ~6k extents instead of ~30k and the profile measures
    # nothing. Same trap as forgetting `sync` between rm and cp in bench-dedupe.
    subprocess.run(["sync"], check=True)

    for p in sorted(q for q in tree.rglob("*") if q.is_file()):
        size = p.stat().st_size
        offs = list(range(0, max(0, size - block), stride))
        if not offs:
            continue                      # smaller than one stride: nothing to do
        rng.shuffle(offs)
        fd = os.open(p, os.O_WRONLY)
        try:
            for i, off in enumerate(offs):
                os.pwrite(fd, pool[i % len(pool)], off)
            os.fsync(fd)                  # per file, so the next file's rewrites
        finally:                          # cannot be merged with this one's
            os.close(fd)
    subprocess.run(["sync"], check=True)


def _mean_extents(tree: Path, sample: int = 8) -> float:
    """Mean extents/file over a sample, so a profile can prove it fragmented.

    A silently-contiguous tree would make a fragmentation benchmark measure
    nothing at all, the same way scanning tmpfs silently stores zero files.
    """
    files = [p for p in sorted(tree.rglob("*")) if p.is_file()][:sample]
    if not files:
        return 0.0
    out = subprocess.run(["filefrag", *map(str, files)],
                         capture_output=True, text=True).stdout
    counts = [int(w) for line in out.splitlines()
              for w in [line.rsplit(":", 1)[-1].split()[0]] if w.isdigit()]
    return sum(counts) / len(counts) if counts else 0.0


def fs_type(path: Path) -> str:
    return subprocess.check_output(["stat", "-f", "-c", "%T", str(path)]).decode().strip()


# Memory-backed filesystems: no FIDEDUPERANGE, so oans refuses to scan them
# (`.claude/rules/fs-probe.md`); /tmp is one.
MEMORY_FS = ("tmpfs", "ramfs")


def require_scannable(path: Path, fstype: str | None = None) -> None:
    """Refuse an existing tree oans would refuse, before timing anything. Only
    tmpfs is named here: any other filesystem oans asks itself whether it
    dedupes (btrfs/XFS are only its fast path), and a refusal then fails the
    first run with oans's own message."""
    fstype = fstype or fs_type(path)
    if fstype in MEMORY_FS:
        sys.exit(f"error: {path} is on {fstype}, which has no FIDEDUPERANGE; oans "
                 "refuses to scan it. Use a btrfs/XFS directory (~/.itest-scratch).")


def _require_reflink_fs(path: Path) -> None:
    fstype = fs_type(path)
    if fstype not in ("btrfs", "xfs"):
        sys.exit(f"error: {path} is on '{fstype}'; oans needs btrfs or xfs (reflink), "
                 "else dedupe is a silent no-op and timings are meaningless.")


# Marks a profile directory bench.py made, so only such a one is ever removed.
TREE_MARK = ".bench-tree"


def tree_key(prof: Profile, seed: int) -> dict:
    """What a generated tree's manifest records: it is regenerated when this changes."""
    key = {k: getattr(prof, k) for k in
           ("unique", "dup_groups", "copies", "mean_kb", "min_kb", "max_kb", "big_mb",
            "frag_stride_kb")}
    key["seed"] = seed
    return key


def ensure_tree(name: str, prof: Profile, workdir: Path, seed: int = 1) -> Path:
    """Return the tree dir for a profile, generating it if missing/stale."""
    if prof.external:
        tree = Path(os.path.expanduser(prof.external)).resolve()
        if not tree.is_dir():
            sys.exit(f"error: external tree {tree} does not exist")
        require_scannable(tree)
        return tree

    key = tree_key(prof, seed)
    root = workdir / name
    tree = root / "tree"
    manifest = root / "manifest.json"
    if tree.is_dir() and manifest.is_file() and json.loads(manifest.read_text()) == key:
        return tree
    if root.exists():
        # Only a directory this function made: --workdir may be ~, and
        # `--workdir ~ -p many` would otherwise delete ~/many.
        if not (manifest.exists() or (root / TREE_MARK).exists()):
            sys.exit(f"error: {root} exists and bench.py did not generate it; "
                     "pick another --workdir")
        shutil.rmtree(root)

    root.mkdir(parents=True)
    (root / TREE_MARK).touch()     # before the tree, so a half-built one is ours too
    _require_reflink_fs(root)
    print(f"generating '{name}' tree ...", file=sys.stderr)

    rng = random.Random(seed)
    gen_jobs: list[tuple[int, str]] = []      # (bytes, path)
    copy_jobs: list[tuple[str, str]] = []     # (src, dst)
    for i in range(prof.unique):
        s = _exp_size_kb(rng, prof.mean_kb, prof.min_kb, prof.max_kb)
        gen_jobs.append((s * 1024, str(tree / "data" / f"set_{i // 300:04d}" / f"u_{i:06d}.bin")))
    for g in range(prof.dup_groups):
        s = _exp_size_kb(rng, prof.mean_kb, prof.min_kb, prof.max_kb)
        orig = tree / "dup" / f"group_{g:05d}" / "original.bin"
        gen_jobs.append((s * 1024, str(orig)))
        for c in range(1, prof.copies):
            copy_jobs.append((str(orig), str(orig.parent / f"copy_{c:02d}.bin")))
    if prof.big_mb:
        gen_jobs.append((prof.big_mb * 1024 * 1024, str(tree / "huge.bin")))

    # One mkdir per distinct directory (copies land in their group's dir, which
    # its original's gen_job already created — no separate pass needed).
    for d in {Path(p).parent for _, p in gen_jobs}:
        d.mkdir(parents=True, exist_ok=True)

    # Fill content in parallel: split the job list into nproc chunks; each chunk
    # goes to a gen.py worker (seeded per chunk filename -> independent streams).
    nworkers = os.cpu_count() or 4
    procs = []
    for ci in range(nworkers):
        chunk = gen_jobs[ci::nworkers]
        if not chunk:
            continue
        cf = root / f".chunk_{ci:02d}"
        cf.write_text("".join(f"{b}\t{p}\n" for b, p in chunk))
        procs.append(subprocess.Popen([sys.executable, str(GEN_PY), str(cf)]))
    failed = [pr.args for pr in procs if pr.wait() != 0]
    for cf in root.glob(".chunk_*"):
        cf.unlink()
    # A generator that died leaves short or missing files, and the manifest
    # below would then mark that tree as built, for every later run.
    if failed:
        sys.exit(f"tree generation failed: {failed}")

    # Duplicate copies. --reflink=never is essential: on btrfs cp reflinks by
    # default, leaving oans nothing to reclaim.
    if copy_jobs:
        payload = "".join(f"{s}\0{d}\0" for s, d in copy_jobs).encode()
        subprocess.run(["xargs", "-0", "-n2", f"-P{nworkers}", "cp", "--reflink=never"],
                       input=payload, check=True)

    # After the copies, never before: cp writes sequentially and would undo it.
    frag = ""
    if prof.frag_stride_kb:
        print(f"  fragmenting on a {prof.frag_stride_kb} KiB stride ...", file=sys.stderr)
        _fragment(tree, prof.frag_stride_kb)
        frag = f", {_mean_extents(tree):.0f} extents/file"

    manifest.write_text(json.dumps(key))
    du = subprocess.check_output(["du", "-sh", str(tree)]).split()[0].decode()
    print(f"  {name}: {du} in {len(gen_jobs) + len(copy_jobs)} files{frag}",
          file=sys.stderr)
    return tree


def count_files(tree: Path) -> int:
    # find, not rglob: a 5.4M-file tree takes seconds, not minutes.
    out = subprocess.run(["find", str(tree), "-type", "f", "-printf", "."],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
    return len(out)


def tree_path(name: str, prof: Profile, workdir: Path) -> Path:
    """Where a profile's tree is, without generating it."""
    if prof.external:
        return Path(os.path.expanduser(prof.external)).resolve()
    return (workdir / name / "tree").resolve()


SCRATCH = Path("~/.itest-scratch").expanduser()

# oans's command line (src/cli.c): getopt_long's short string, and each long
# option with whether it takes a value. --args is checked against these.
OANS_SHORT = "b:vdrhLRqB:m:"
OANS_LONG = {
    "debug": False, "help": False, "version": False, "hashfile": True,
    "io-threads": True, "walk-threads": True, "hash-threads": True,
    "dedupe-threads": True, "search-threads": True, "cpu-threads": True,
    "skip-zeroes": False, "skip-readonly-subvols": False,
    "no-skip-readonly-subvols": False, "dedupe-options": True, "quiet": False,
    "exclude": True, "batchsize": True, "no-color": False, "min-filesize": True,
    "max-filesize": True, "stats": False, "prune-block-hashes": False,
    "history": False, "json": False, "progress": True, "priority": True,
}


def oans_options(extra: list[str]) -> list[str]:
    """The options in `extra` (`-d`, `--exclude`, ...), walked as oans's
    getopt_long would. Exits on anything else: a word that is no option's
    value is one more root to scan, and with -d to dedupe (`--args="-d ~"`);
    `--` would make every later word one; an unknown or abbreviated option
    could swallow the next word or not."""
    out: list[str] = []
    it = iter(extra)
    for a in it:
        if a.startswith("--"):
            name, eq, _ = a[2:].partition("=")
            if name not in OANS_LONG:
                sys.exit(f"--args: {a!r} is not an oans option bench.py knows"
                         if name else "--args: no `--`: every word after it is a root")
            if OANS_LONG[name] and not eq and next(it, None) is None:
                sys.exit(f"--args: {a} needs a value")
            out.append("--" + name)
        elif a.startswith("-") and a != "-":
            for i, ch in enumerate(a[1:], 1):
                j = OANS_SHORT.find(ch)
                if ch == ":" or j < 0:
                    sys.exit(f"--args: -{ch} (in {a!r}) is not an oans option")
                out.append("-" + ch)
                if OANS_SHORT[j + 1:j + 2] == ":":
                    if i == len(a) - 1 and next(it, None) is None:
                        sys.exit(f"--args: -{ch} needs a value")
                    break          # the rest of the word, or the next, is its value
        else:
            sys.exit(f"--args: {a!r} is not an option: bench.py passes the tree "
                     "itself, and any other path would be scanned (and deduped) too")
    return out


def dedupes(extra: list[str]) -> bool:
    """Whether oans arguments ask for dedupe (`-d`, also in a cluster like
    `-rd`)."""
    return "-d" in oans_options(extra)


def dedupe_allowed(prof: Profile) -> bool:
    """A tree `-d` may change: one bench generated, or one strictly inside test
    scratch. Never the user's own data (`CLAUDE.md`), whatever --workdir says,
    and not ~/.itest-scratch itself: it is DUPEREMOVE_TEST_DIR, where other
    runs' integration trees live."""
    if not prof.external:
        return True
    tree = Path(os.path.expanduser(prof.external)).resolve()
    scratch = SCRATCH.expanduser().resolve()
    return tree != scratch and tree.is_relative_to(scratch)


def matrix_runs(args, profiles: int) -> int:
    """Timed runs the command line asks for, counted without building a binary."""
    def n(spec: str | None) -> int:
        return len(spec.split(",")) if spec else 1
    return (profiles * args.rounds * len(args.bin or [""]) * len(args.variant or [""])
            * n(args.io_threads) * n(args.walk_threads) * n(args.hash_threads))


def forget_tree(tree: Path) -> None:
    """A generated tree about to be deduped: drop its manifest first, so the
    next invocation regenerates it even if this one fails or is interrupted."""
    (tree.parent / "manifest.json").unlink(missing_ok=True)


# --------------------------------------------------------------------------- #
# Running one command under /usr/bin/time; cold-cache handling.
# --------------------------------------------------------------------------- #
_COLD_OK: bool | None = None


def cold_supported() -> bool:
    global _COLD_OK
    if _COLD_OK is None:
        subprocess.run(["sync"])
        r = subprocess.run(DROP_CACHES, shell=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        _COLD_OK = r.returncode == 0
    return _COLD_OK


def drop_caches() -> None:
    subprocess.run(["sync"])
    subprocess.run(DROP_CACHES, shell=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL, check=True)


@dataclass
class Sample:
    wall: float
    user: float
    sys: float
    rss_mib: float
    stats: dict[str, tuple[float, str]] = field(default_factory=dict)  # --stats


def run_once(cmd: list[str], env: dict[str, str], cold: bool) -> Sample:
    if cold:
        drop_caches()
    # %e wall(s) %U user(s) %S sys(s) %M max-RSS(KiB) — one line, no parsing.
    r = subprocess.run(["/usr/bin/time", "-f", "%e %U %S %M"] + cmd,
                       env={**os.environ, **env},
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    err = r.stderr.decode(errors="replace")
    if r.returncode != 0:
        sys.exit(f"run failed ({r.returncode}):\n{err}")
    line = [ln for ln in err.splitlines() if ln.strip()][-1]
    wall, user, sysc, rss_kib = (float(x) for x in line.split())
    return Sample(wall, user, sysc, rss_kib / 1024.0, parse_scan_stats(err))


# --------------------------------------------------------------------------- #
# --stats: the `scan-stats:` lines DUPEREMOVE_SCAN_STATS=1 prints (src/report.c,
# src/dbfile_scan.c, src/dedupe_driver.c), read generically so a new counter
# needs no change here. Each number gets a dotted key: the line's first word,
# the segment's leading words after a `;` or `,` (or its first field), the field
# before a `(`, then the field's name or, for a bare number, the word next to it:
#   consumer files=9 loop=1.7s (...) row-write=1.5s (250000 rows in 15625
#   batches, contended 5020 of 15625); write-lock acquisitions=15625
# -> consumer.files, consumer.loop, consumer.row-write.rows,
#    consumer.row-write.batches, consumer.row-write.contended,
#    consumer.row-write.contended-of, consumer.write-lock.acquisitions
# --------------------------------------------------------------------------- #
_STATS_PREFIX = "scan-stats: "
_TOKEN = re.compile(r"[();,]|[^\s();,]+")
_FIELD = re.compile(r"^([A-Za-z][\w<>-]*)=(.*)$")
_NUMBER = re.compile(r"^(-?\d+(?:\.\d+)?)(s|ms|us|%)?$")
_NO_LABEL = {"%": "pct", "s": "time", "ms": "time", "us": "time", "": "n"}


def _is_word(tok: str) -> bool:
    return not (tok in "();," or _FIELD.match(tok) or _NUMBER.match(tok))


def parse_scan_stats(text: str) -> dict[str, tuple[float, str]]:
    """{key: (value, unit)} for every number on the `scan-stats:` lines of a
    run's stderr. The per-hold `write lock held` lines are skipped: how many
    there are varies, and `scan-writer ... slow-holds=` counts them."""
    out: dict[str, tuple[float, str]] = {}
    for line in text.splitlines():
        if not line.startswith(_STATS_PREFIX):
            continue
        toks = _TOKEN.findall(line[len(_STATS_PREFIX):])
        if not toks or toks[0] == "write" or not _is_word(toks[0]):
            continue
        _parse_stats_line(toks[0], toks[1:], out)
    return out


def _parse_stats_line(kind: str, toks: list[str], out: dict) -> None:
    qual = ""            # the top-level segment's qualifier
    parents: list[str] = []   # the field before each open `(`
    last = ""            # the latest field name at this level
    new_seg = False      # the phrase follows a top-level `;` or `,`
    phrase: list[str] = []

    def put(label: str, value: float, unit: str) -> None:
        # A histogram bucket (`<1ms 31265`) names itself; anything else
        # inside parentheses belongs to the field before them.
        ctx = [] if label[:1] in "<>" else parents
        key = ".".join(x for x in (kind, qual, *ctx, label) if x)
        k, n = key, 1
        while k in out:
            n += 1
            k = f"{key}#{n}"
        out[k] = (value, unit)

    def flush() -> None:
        nonlocal qual, last, new_seg
        if new_seg and phrase:
            lead = []
            for t in phrase:
                if not _is_word(t):
                    break
                lead.append(t)
            if lead:
                qual = "-".join(lead)
            else:
                m = _FIELD.match(phrase[0])
                qual = m.group(1) if m else ""
        new_seg = False
        prev_label = ""
        for i, t in enumerate(phrase):
            m = _FIELD.match(t)
            if m:
                name, val = m.groups()
                last = name
                v = _NUMBER.match(val)
                if v:
                    put("" if name == qual else name, float(v.group(1)), v.group(2) or "")
                continue
            v = _NUMBER.match(t)
            if not v:
                continue
            nxt = phrase[i + 1] if i + 1 < len(phrase) else ""
            prv = phrase[i - 1] if i > 0 else ""
            if nxt and _is_word(nxt) and nxt not in ("of", "in", "by"):
                label = nxt
            elif nxt == "by" and i + 2 < len(phrase) and _is_word(phrase[i + 2]):
                label = "by-" + phrase[i + 2]
            elif prv == "of" and prev_label:
                label = prev_label + "-of"
            elif prv and _is_word(prv) and prv not in ("of", "in", "by"):
                label = prv
            else:
                label = _NO_LABEL[v.group(2) or ""]
            prev_label = label
            put(label, float(v.group(1)), v.group(2) or "")
        phrase.clear()

    for t in toks:
        if t in ";,":
            flush()
            if not parents:
                new_seg = True
        elif t == "(":
            flush()
            parents.append(last)
        elif t == ")":
            flush()
            if parents:
                parents.pop()
        else:
            phrase.append(t)
    flush()


def _fmt_stat(value: float | None, unit: str) -> str:
    if value is None:
        return "-"
    if unit == "%":
        return f"{value:.1f}%"
    if unit == "s":
        return f"{value:.3f}s"
    if unit:
        return f"{value:.1f}{unit}"
    return f"{value:.0f}" if value == int(value) else f"{value:.1f}"


# Below these a counter's difference is noise, not a lead: 0 vs 1 batch is
# +100% but says nothing (seconds, ms, us, percent, counts).
_STATS_FLOOR = {"s": 0.005, "ms": 5.0, "us": 5.0, "%": 1.0, "": 10.0}
STATS_TOP = 20


def stats_rows(cells: list, pattern: str) -> tuple[list[tuple[str, str, list]], int]:
    """The rows of the --stats table: (key, unit, per-cell medians), the
    counters whose medians differ most across the cells first (line order on
    ties, so one cell prints in the binary's order); only keys matching
    `pattern`, or the top STATS_TOP when it is empty. Also how many were cut."""
    keys: dict[str, str] = {}
    for c in cells:
        for s in c.samples:
            for k, (_v, unit) in s.stats.items():
                keys.setdefault(k, unit)
    rx = re.compile(pattern) if pattern else None
    rows = []
    for k, unit in keys.items():
        if rx and not rx.search(k):
            continue
        meds = []
        for c in cells:
            vals = [s.stats[k][0] for s in c.samples if k in s.stats]
            meds.append(statistics.median(vals) if vals else None)
        rows.append((k, unit, meds))

    def spread(row) -> float:
        _k, unit, meds = row
        if any(m is None for m in meds):
            return -1.0    # a counter one binary lacks: last, not a lead
        top = max(abs(m) for m in meds)
        return (max(meds) - min(meds)) / (top + _STATS_FLOOR.get(unit, 0.0))

    rows.sort(key=spread, reverse=True)   # stable: line order on ties
    if rx:
        return rows, 0
    return rows[:STATS_TOP], max(0, len(rows) - STATS_TOP)


def print_stats(cells: list, pattern: str) -> None:
    rows, cut = stats_rows(cells, pattern)
    if not rows:
        print("\nscan-stats: no counter" + (f" matches /{pattern}/" if pattern else
                                          " (a binary without DUPEREMOVE_SCAN_STATS?)"))
        return
    kw = max(len("scan-stats (median)"), *(len(k) for k, _u, _m in rows))
    cw = [max(9, len(c.label)) for c in cells]
    hdr = f"{'scan-stats (median)':<{kw}}" + "".join(
        f" {c.label:>{w}}" for c, w in zip(cells, cw))
    if len(cells) == 2:
        hdr += f" {'delta':>7}"
    print("\n" + hdr)
    print("-" * len(hdr))
    for k, unit, meds in rows:
        row = f"{k:<{kw}}" + "".join(f" {_fmt_stat(m, unit):>{w}}"
                                     for m, w in zip(meds, cw))
        if len(cells) == 2:
            a, b = meds
            row += (f" {100 * (b - a) / abs(a):>+6.1f}%" if a and b is not None
                    else f" {'-':>7}")
        print(row)
    if cut:
        print(f"({cut} more counters; --stats=REGEX picks by key)")


# A hashfile and its WAL sidecars (-wal, -shm).
_SIDECARS = ("", "-wal", "-shm")


def remove_hashfile(db: str) -> None:
    for suffix in _SIDECARS:
        Path(db + suffix).unlink(missing_ok=True)


def copy_hashfile(src: str, dst: str) -> None:
    """dst becomes a copy of src, sidecars included; a reflink where the
    filesystem has them, so a 2 GB hashfile costs nothing per run. src is
    only read."""
    remove_hashfile(dst)
    for suffix in _SIDECARS:
        if Path(src + suffix).exists():
            subprocess.run(["cp", "--reflink=auto", src + suffix, dst + suffix], check=True)
            # cp keeps the mode: a read-only original gives a copy oans
            # could not open for writing.
            os.chmod(dst + suffix, os.stat(dst + suffix).st_mode | 0o200)


# --------------------------------------------------------------------------- #
# The run matrix: a "cell" is one binary+threads+env combination; its label
# shows only the dimensions that vary across the requested matrix.
# --------------------------------------------------------------------------- #
@dataclass
class Cell:
    label: str
    binary: str
    io_threads: int | None   # AUTO: the binary picks every thread count
    env: dict[str, str] = field(default_factory=dict)
    samples: list[Sample] = field(default_factory=list)
    walk_threads: int | None = None   # --walk-threads, over io_threads
    hash_threads: int | None = None   # --hash-threads, over io_threads
    extra: list[str] = field(default_factory=list)   # --args

    def cmd(self, tree: Path, db: str) -> list[str]:
        threads = ([] if self.io_threads is AUTO else
                   [f"--io-threads={self.io_threads}", f"--cpu-threads={self.io_threads}"])
        if self.walk_threads is not None:
            threads.append(f"--walk-threads={self.walk_threads}")
        if self.hash_threads is not None:
            threads.append(f"--hash-threads={self.hash_threads}")
        return [self.binary, "-rq", *threads, *self.extra, f"--hashfile={db}", str(tree)]


_HELP: dict[str, str] = {}


def has_option(binary: str, opt: str) -> bool:
    """Whether `binary`'s --help names `opt`: a build:REF base may predate it."""
    if binary not in _HELP:
        _HELP[binary] = subprocess.run([binary, "--help"], capture_output=True,
                                       text=True).stdout
    return opt in _HELP[binary]


REPO = Path(__file__).resolve().parent.parent
BIN_CACHE = Path(os.environ.get("OANS_BIN_CACHE", "~/.cache/oans-bins")).expanduser()


# The caller's build settings, which a cached default build must not take.
BUILD_ENV_DROP = ("CC", "CFLAGS", "CPPFLAGS", "LDFLAGS", "SANITIZE", "DEBUG",
                  "WERROR", "TEST_HOOKS", "HARDENING", "MAKEFLAGS")


def ref_commit(ref: str) -> tuple[str, str]:
    """REF's commit SHA, and the version string `make` would derive from it, so
    output-comparing tools (ab-compare.py) mask it like any other build's."""
    sha = subprocess.run(["git", "rev-parse", "--verify", f"{ref}^{{commit}}"], cwd=REPO,
                         capture_output=True, text=True).stdout.strip()
    if not sha:
        sys.exit(f"build:{ref}: not a commit")
    version = subprocess.run(["git", "describe", "--abbrev=4", "--always", "--tags", sha],
                             cwd=REPO, capture_output=True, text=True).stdout.strip()
    return sha, version


def build_ref(ref: str, names: tuple[str, ...] = ("oans",)) -> str:
    """The binary built from git REF, cached per commit SHA (a moving ref such
    as origin/main never serves a stale build). Built from `git archive` in a
    private directory renamed into place, so concurrent callers never see a
    half-built tree and no worktree is registered. The build ignores the
    caller's CC/CFLAGS/SANITIZE/DEBUG, so the cache always holds the default
    build. Needs the build toolchain (devenv on the dev box)."""
    sha, version = ref_commit(ref)
    dest = BIN_CACHE / sha[:12]

    def binary(d: Path):
        return next((d / n for n in names if (d / n).exists()), None)

    if binary(dest) is None:
        BIN_CACHE.mkdir(parents=True, exist_ok=True)
        tmp = Path(tempfile.mkdtemp(prefix=f".{sha[:12]}-", dir=BIN_CACHE))
        archive = subprocess.Popen(["git", "archive", sha], cwd=REPO, stdout=subprocess.PIPE)
        subprocess.run(["tar", "-x", "-C", str(tmp)], stdin=archive.stdout, check=True)
        if archive.wait():
            sys.exit(f"build:{ref}: git archive failed")
        env = {k: v for k, v in os.environ.items() if k not in BUILD_ENV_DROP}
        print(f"building {ref} ({sha[:12]}) in {dest}", file=sys.stderr)
        if subprocess.run(["make", f"-j{os.cpu_count() or 4}", f"VERSION={version}"],
                          cwd=tmp, env=env, stdout=subprocess.DEVNULL).returncode or binary(tmp) is None:
            shutil.rmtree(tmp, ignore_errors=True)
            sys.exit(f"build:{ref}: make failed")
        try:
            tmp.rename(dest)
        except OSError:  # another caller finished first; theirs is identical
            shutil.rmtree(tmp, ignore_errors=True)
    return str(binary(dest))


def parse_bins(specs: list[str]) -> list[tuple[str, str]]:
    """LABEL=PATH, PATH, or LABEL=build:REF (see build_ref)."""
    out = []
    for s in specs:
        label, path = s.split("=", 1) if "=" in s else (Path(s).name, s)
        if path.startswith("build:"):
            out.append((label, build_ref(path[len("build:"):])))
        else:
            out.append((label, str(Path(path).resolve())))
    if len(out) == 2 and filecmp.cmp(out[0][1], out[1][1], shallow=False):
        print("note: both binaries are byte-identical; an A/B measures noise", file=sys.stderr)
    return out


# --------------------------------------------------------------------------- #
# --host: the same matrix on another machine. Each build:REF is built there
# from `git archive` (cached per SHA in its ~/.cache/oans-bins, as here), this
# script and gen.py are copied over, and the remote bench.py runs the command
# line with --host dropped and --bin pointing at the remote builds; its table
# prints here as it comes.
# --------------------------------------------------------------------------- #
def _ssh(host: str, script: str, tty: bool = False, **kw) -> subprocess.CompletedProcess:
    # ssh hands its arguments to the remote login shell as one string. A tty
    # (-tt, even when ours is not one) carries Ctrl+C to the remote bench.py,
    # which cleans its workdir, and its hangup ends it if the link drops.
    return subprocess.run(["ssh", "-o", "BatchMode=yes", *(["-tt", "-q"] if tty else []), host,
                           "sh -c " + shlex.quote(script)], **kw)


def remote_build(host: str, ref: str) -> str:
    """The path on HOST of the binary built from REF."""
    sha, version = ref_commit(ref)
    dest = f"$HOME/.cache/oans-bins/{sha[:12]}"
    found = _ssh(host, f'test -x "{dest}/oans" && echo "{dest}/oans"',
                 capture_output=True, text=True).stdout.strip()
    if found:
        return found
    print(f"building {ref} ({sha[:12]}) on {host}", file=sys.stderr)
    # The default build, whatever the host's environment holds (as build_ref).
    script = f"""set -e
unset {' '.join(BUILD_ENV_DROP)}
c=$HOME/.cache/oans-bins; mkdir -p "$c"
t=$(mktemp -d "$c/.{sha[:12]}-XXXXXX")
trap 'rm -rf "$t"' EXIT
trap 'exit 130' INT HUP TERM
tar -x -C "$t"
make -C "$t" -j"$(nproc)" VERSION={shlex.quote(version)} >/dev/null
[ -x "$t/oans" ]
mv -T "$t" "{dest}" 2>/dev/null || true
echo "{dest}/oans"
"""
    archive = subprocess.Popen(["git", "archive", sha], cwd=REPO, stdout=subprocess.PIPE)
    r = _ssh(host, script, stdin=archive.stdout, stdout=subprocess.PIPE, text=True)
    if archive.wait() or r.returncode:
        sys.exit(f"build:{ref}: building on {host} failed")
    return r.stdout.strip().splitlines()[-1]


def strip_options(argv: list[str], drop: tuple[str, ...]) -> list[str]:
    """argv without the options in `drop` (each `--opt V` or `--opt=V`)."""
    out, skip = [], False
    for a in argv:
        if skip:
            skip = False
        elif a in drop:
            skip = True
        elif not a.startswith(tuple(d + "=" for d in drop)):
            out.append(a)
    return out


def run_remote(args, argv: list[str]) -> int:
    bins = []
    for spec in args.bin or ["new=build:HEAD"]:
        label, path = spec.split("=", 1) if "=" in spec else (spec, spec)
        if not path.startswith("build:"):
            sys.exit(f"--host: --bin {spec}: only build:REF binaries can run on another host")
        bins.append((label, remote_build(args.host, path[len("build:"):])))
    # This script and its tree generator, in a directory named after their
    # content, so two versions never overwrite each other's copy.
    files = [Path(__file__).resolve(), GEN_PY]
    tag = subprocess.run(["sha256sum", *map(str, files)], capture_output=True,
                         text=True, check=True).stdout
    rdir = f"$HOME/.cache/oans-bench-py/{hashlib.sha256(tag.encode()).hexdigest()[:12]}"
    tar = subprocess.Popen(["tar", "-c", "-C", str(HERE), "bench.py", "demo/gen.py"],
                           stdout=subprocess.PIPE)
    r = _ssh(args.host, f'mkdir -p "{rdir}" && tar -x -C "{rdir}"', stdin=tar.stdout)
    if tar.wait() or r.returncode:
        sys.exit(f"--host: copying bench.py to {args.host} failed")
    fwd = strip_options(argv, ("--host", "--bin"))
    for label, path in bins:    # path: remote_build's echo, $HOME expanded
        fwd.append(f"--bin={label}={path}")
    # stty: no CR before every LF of the table on the remote tty.
    cmd = (f'stty -onlcr 2>/dev/null; exec python3 "{rdir}/bench.py" '
           + " ".join(shlex.quote(a) for a in fwd))
    print(f"on {args.host}: bench.py {shlex.join(fwd)}", file=sys.stderr)
    return _ssh(args.host, cmd, tty=True).returncode


def parse_variants(specs: list[str]) -> list[tuple[str, dict[str, str]]]:
    out = []
    for s in specs:
        label, _, envstr = s.partition(":")
        env = {}
        for kv in filter(None, envstr.split(",")):
            k, _, v = kv.partition("=")
            env[k] = v
        out.append((label, env))
    return out


def parse_io_threads(spec: str | None) -> list[int | None]:
    """Comma-separated counts, each a positive integer or `auto` (AUTO)."""
    if not spec:
        return [AUTO]
    out = []
    for x in (x.strip() for x in spec.split(",")):
        if x == "auto":
            out.append(AUTO)
        elif x.isdigit() and int(x) > 0:
            out.append(int(x))
        else:
            sys.exit(f"--io-threads: '{x}' is neither a positive count nor 'auto'")
    return out


def parse_counts(name: str, spec: str | None) -> list[int | None]:
    """Comma-separated positive counts; [None] (do not pass it) when absent."""
    if not spec:
        return [None]
    out = []
    for x in (x.strip() for x in spec.split(",")):
        if not (x.isdigit() and int(x) > 0):
            sys.exit(f"{name}: '{x}' is not a positive count")
        out.append(int(x))
    return out


def build_cells(args) -> list[Cell]:
    bins = parse_bins(args.bin or ["./oans"])
    ios = parse_io_threads(args.io_threads)
    walks = parse_counts("--walk-threads", args.walk_threads)
    hashes = parse_counts("--hash-threads", args.hash_threads)
    variants = parse_variants(args.variant) if args.variant else [("", {})]
    extra = shlex.split(args.args or "")

    multi = {"bin": len(bins) > 1, "io": len(ios) > 1, "walk": len(walks) > 1,
             "hash": len(hashes) > 1, "var": len(variants) > 1}
    cells = []
    for blabel, bpath in bins:
        # A binary from before the per-pool options: the walkers through the
        # test hook it had then; the csum pool had no way to be set alone.
        walk_flag = has_option(bpath, "--walk-threads")
        if hashes != [None] and not has_option(bpath, "--hash-threads"):
            sys.exit(f"--hash-threads: {blabel} ({bpath}) has no --hash-threads")
        for io in ios:
            for wk in walks:
                for hs in hashes:
                    for vlabel, venv in variants:
                        env = dict(venv)
                        if args.stats is not None:
                            env["DUPEREMOVE_SCAN_STATS"] = "1"
                        if wk is not None and not walk_flag:
                            env["DUPEREMOVE_WALK_THREADS"] = str(wk)
                        parts = ([blabel] if multi["bin"] else [])
                        if multi["var"] and vlabel:
                            parts.append(vlabel)
                        if multi["io"]:
                            parts.append(f"io={'auto' if io is AUTO else io}")
                        if multi["walk"]:
                            parts.append(f"walk={wk}")
                        if multi["hash"]:
                            parts.append(f"hash={hs}")
                        cells.append(Cell(" ".join(parts) or blabel, bpath, io, env,
                                          walk_threads=wk if walk_flag else None,
                                          hash_threads=hs, extra=extra))
    return cells


# --------------------------------------------------------------------------- #
def run_profile(name: str, prof: Profile, cells: list[Cell], args) -> None:
    tree = ensure_tree(name, prof, Path(args.workdir).expanduser())
    cold = args.cold and cold_supported()
    if args.cold and not cold:
        print("note: cold requested but `sudo -n tee drop_caches` failed; running WARM",
              file=sys.stderr)
    workdir = Path(args.workdir).expanduser()
    # Named after this process: two runs may share the workdir.
    scratch = f".bench.{os.getpid()}"
    db = str(workdir / f"{scratch}.db")
    for c in cells:
        c.samples.clear()

    nfiles = count_files(tree)
    print(f"\n=== profile '{name}': {prof.note}", file=sys.stderr)
    print(f"    tree={tree} files={nfiles} mode={'COLD' if cold else 'warm'}"
          f"{' rerun' if args.rerun else ''}"
          f"{' from ' + args.hashfile if args.hashfile else ''} rounds={args.rounds}",
          file=sys.stderr)
    if not nfiles:     # an empty tree times oans refusing it, nothing else
        sys.exit(f"error: {tree} holds no regular file")

    # --rerun: each cell's own untimed first scan, copied before every timed
    # run, so each run is a rerun of an up-to-date hashfile its binary wrote.
    # --hashfile: every cell starts from one given hashfile, seeded into the
    # workdir once (the original is only read, never scanned into).
    primes = [str(workdir / f"{scratch}.prime{i}.db") for i in range(len(cells))]
    if dedupes(cells[0].extra) and not prof.external:
        forget_tree(tree)
    try:
        _run_matrix(tree, cells, args, cold, db, primes)
    finally:   # also on Ctrl+C: no stray copies of a 2 GB hashfile
        for f in [db, *primes]:
            remove_hashfile(f)
    _report(cells, args)


def _run_matrix(tree: Path, cells: list[Cell], args, cold: bool, db: str,
                primes: list[str]) -> None:
    if args.hashfile:
        copy_hashfile(args.hashfile, primes[0])
        primes[:] = [primes[0]] * len(cells)
        if not cold:   # one untimed rerun puts the tree's metadata in the cache
            copy_hashfile(primes[0], db)
            run_once(cells[0].cmd(tree, db), cells[0].env, cold=False)
    elif args.rerun:   # the first scans warm what a rerun reads
        for c, prime in zip(cells, primes):
            remove_hashfile(prime)
            run_once(c.cmd(tree, prime), c.env, cold=False)
    elif not cold:  # prime cache once so the first warm run isn't a cold outlier
        # No shell: the tree path is the user's --workdir, and may hold
        # spaces or anything else.
        subprocess.run(["find", str(tree), "-type", "f", "-exec", "cat", "{}", "+"],
                       stdout=subprocess.DEVNULL, check=True)

    order = list(range(len(cells)))
    for r in range(1, args.rounds + 1):
        random.shuffle(order)  # randomize within-round order to spread drift/noise
        for idx in order:
            c = cells[idx]
            remove_hashfile(db)
            if args.rerun:
                copy_hashfile(primes[idx], db)
            c.samples.append(run_once(c.cmd(tree, db), c.env, cold))
        print(f"    round {r}/{args.rounds} done", file=sys.stderr)


def _report(cells: list[Cell], args) -> None:
    # Report. Median is the headline (robust to the odd cold/swap outlier).
    w = max(len(c.label) for c in cells)
    hdr = f"{'cell':<{w}} {'wall_med':>9} {'wall_mean':>9} {'min':>7} {'max':>7} {'user':>7} {'sys':>7}"
    if args.rss:
        hdr += f" {'rssMiB':>8}"
    print("\n" + hdr)
    print("-" * len(hdr))
    for c in cells:
        wl = [s.wall for s in c.samples]
        row = (f"{c.label:<{w}} {statistics.median(wl):>9.2f} {statistics.mean(wl):>9.2f} "
               f"{min(wl):>7.2f} {max(wl):>7.2f} "
               f"{statistics.mean(s.user for s in c.samples):>7.2f} "
               f"{statistics.mean(s.sys for s in c.samples):>7.2f}")
        if args.rss:
            row += f" {max(s.rss_mib for s in c.samples):>8.0f}"
        print(row)
    if len(cells) == 2:
        a, b = (statistics.median(s.wall for s in c.samples) for c in cells)
        spread = max(max(s.wall for s in c.samples) - min(s.wall for s in c.samples)
                     for c in cells)
        print(f"delta {cells[1].label} vs {cells[0].label}: {100 * (b - a) / abs(a):+.1f}% "
              f"median wall (largest min-max spread {spread:.2f}s; a delta inside it is noise)")
    if args.stats is not None:
        print_stats(cells, args.stats)


def main() -> None:
    # No abbreviations: --host forwards the command line, and must find
    # every option by its full name.
    ap = argparse.ArgumentParser(
        description="oans benchmark harness (subsumes bench-scan/bench-ram/bench-scan-cold).",
        formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__,
        allow_abbrev=False)
    ap.add_argument("-p", "--profile",
                    help="comma-separated profiles (default realistic, or none with "
                         f"--tree). choices: {', '.join(PROFILES)}")
    ap.add_argument("--tree", action="append", default=[],
                    help="also benchmark this existing directory as a profile "
                         "(repeatable; refused on tmpfs, which oans cannot scan)")
    ap.add_argument("--print-build", metavar="REF",
                    help="build git REF (cached per commit), print its binary's path and end")
    ap.add_argument("--bin", action="append",
                    help="binary as LABEL=PATH, PATH or LABEL=build:REF (built once per "
                         "commit, cached in ~/.cache/oans-bins; repeatable; default ./oans)")
    ap.add_argument("--variant", action="append",
                    help="env variant LABEL:VAR=val,VAR2=val (repeatable), "
                         "e.g. sep:DUPEREMOVE_SEPARATE_PHASES=1")
    ap.add_argument("--io-threads",
                    help=f"comma-separated io-threads to sweep, each N or 'auto' (pass no "
                         f"--io-threads/--cpu-threads: the binary's storage defaults); "
                         f"N also sets --cpu-threads (default auto)")
    ap.add_argument("--walk-threads",
                    help="comma-separated --walk-threads to sweep (walkers alone; a binary "
                         "older than the option gets DUPEREMOVE_WALK_THREADS)")
    ap.add_argument("--hash-threads",
                    help="comma-separated --hash-threads to sweep (the csum pool alone)")
    ap.add_argument("-r", "--rounds", type=int, default=5, help="rounds (default 5)")
    ap.add_argument("--warm", dest="cold", action="store_false", help="run warm (default: cold if available)")
    ap.add_argument("--rss", action="store_true", help="also report peak RSS (MiB)")
    ap.add_argument("--rerun", action="store_true",
                    help="time reruns: each cell first scans into its own hashfile "
                         "(untimed), and every timed run starts from a copy of it")
    ap.add_argument("--hashfile", metavar="F",
                    help="with --rerun: every timed run starts from a reflink copy of "
                         "hashfile F (one profile; F is never scanned into) instead of "
                         "a first scan; F must be readable by every binary")
    ap.add_argument("--stats", nargs="?", const="", metavar="REGEX",
                    help="run with DUPEREMOVE_SCAN_STATS=1 and print each scan-stats "
                         "counter's median per cell, the most different first (top "
                         f"{STATS_TOP}); =REGEX prints every counter whose key matches")
    ap.add_argument("--args", metavar="ARGS",
                    help="extra oans options for every run, one shell-quoted string "
                         "(--args=-d: with = when it starts with -); no paths. -d only on "
                         "a generated profile or a --tree inside ~/.itest-scratch, and "
                         "only for one timed run")
    ap.add_argument("--host", metavar="USER@HOST",
                    help="run the same matrix on HOST over ssh: build:REF binaries are "
                         "built there from git archive (every --bin must be build:REF; "
                         "default new=build:HEAD) and paths are HOST's")
    ap.add_argument("--workdir", default="~/.oans-bench", help="where trees + hashfile live")
    ap.add_argument("--external", help="path for the 'git' profile's external tree (default ~/git)")
    ap.add_argument("--list", action="store_true", help="list profiles and exit")
    ap.add_argument("--dry-run", action="store_true",
                    help="print each cell's environment and command line, time "
                         "nothing (build:REF binaries are still built)")
    ap.set_defaults(cold=True)
    args = ap.parse_args()
    if args.print_build:
        print(build_ref(args.print_build))
        return

    if args.list:
        for n, p in PROFILES.items():
            print(f"  {n:<10} {p.note}")
        return
    if args.host:
        sys.exit(run_remote(args, sys.argv[1:]))
    # A hangup or kill ends the run through the same cleanup as Ctrl+C.
    for sig in (signal.SIGHUP, signal.SIGTERM):
        signal.signal(sig, lambda signum, _frame: sys.exit(128 + signum))
    if args.external:
        PROFILES["git"].external = args.external

    names = (args.profile or ("" if args.tree else "realistic")).split(",")
    names = [n for n in names if n]
    for n in names:
        if n not in PROFILES:
            sys.exit(f"unknown profile '{n}' (choices: {', '.join(PROFILES)})")
    for t in args.tree:
        path = Path(t).expanduser().resolve()
        name = f"tree:{path.name}"
        while name in PROFILES:
            name += "'"
        PROFILES[name] = Profile(note=f"existing tree {path}", external=str(path))
        names.append(name)
    if not names:
        sys.exit("no profile to run")

    # The -d checks first: a refusal must not depend on the tree existing.
    extra = shlex.split(args.args or "")
    opts = oans_options(extra)
    if "--hashfile" in opts:
        sys.exit("--args: pass the hashfile with bench.py's own --hashfile")
    workdir = Path(args.workdir).expanduser()
    if "-d" in opts:
        for n in names:
            if not dedupe_allowed(PROFILES[n]):
                sys.exit(f"--args: refusing -d on {tree_path(n, PROFILES[n], workdir)}: "
                         f"only a generated profile tree or a --tree strictly inside "
                         f"{SCRATCH} may be deduped")
        if args.rerun or matrix_runs(args, len(names)) != 1:
            sys.exit("--args: -d needs a matrix of exactly one timed run and no --rerun: "
                     "after the first, every run dedupes nothing. Time dedupe with "
                     "scripts/bench-dedupe.py")
    for t in args.tree:
        path = Path(t).expanduser().resolve()
        if not path.is_dir():
            sys.exit(f"--tree: {path} is not a directory")
        require_scannable(path)
    if args.hashfile:
        # Resolved first: its sidecars sit beside the real file, and a link
        # must not hide that it is bench.py's own copy.
        hf = Path(args.hashfile).expanduser().resolve()
        args.hashfile = str(hf)
        if not args.rerun:
            sys.exit("--hashfile needs --rerun (it times reruns from that hashfile)")
        if not hf.is_file():
            sys.exit(f"--hashfile: {hf} is not a file")
        if hf.parent == workdir.resolve() and hf.name.startswith(".bench."):
            sys.exit(f"--hashfile: {hf} is bench.py's own scratch copy")
        if len(names) != 1:
            sys.exit("--hashfile: one profile only; a hashfile belongs to one tree")
    if args.dry_run:
        for c in build_cells(args):
            env = " ".join(f"{k}={v}" for k, v in c.env.items())
            print(f"{c.label}: {env + ' ' if env else ''}"
                  f"{' '.join(c.cmd(Path('TREE'), 'HASHFILE'))}")
        return
    Path(args.workdir).expanduser().mkdir(parents=True, exist_ok=True)
    t0 = time.time()
    for n in names:
        run_profile(n, PROFILES[n], build_cells(args), args)
    print(f"\ntotal {time.time() - t0:.0f}s", file=sys.stderr)


if __name__ == "__main__":
    main()
