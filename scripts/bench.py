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

Everything is non-destructive: runs use `-rq` (scan + find_dupes, no -d), so a
tree is generated once and reused across every run and binary.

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
"""
from __future__ import annotations

import argparse
import filecmp
import json
import math
import os
import random
import shutil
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


def _require_reflink_fs(path: Path) -> None:
    fstype = subprocess.check_output(["stat", "-f", "-c", "%T", str(path)]).decode().strip()
    if fstype not in ("btrfs", "xfs"):
        sys.exit(f"error: {path} is on '{fstype}'; oans needs btrfs or xfs (reflink), "
                 "else dedupe is a silent no-op and timings are meaningless.")


def ensure_tree(name: str, prof: Profile, workdir: Path, seed: int = 1) -> Path:
    """Return the tree dir for a profile, generating it if missing/stale."""
    if prof.external:
        tree = Path(os.path.expanduser(prof.external)).resolve()
        if not tree.is_dir():
            sys.exit(f"error: external tree {tree} does not exist")
        _require_reflink_fs(tree)
        return tree

    key = {k: getattr(prof, k) for k in
           ("unique", "dup_groups", "copies", "mean_kb", "min_kb", "max_kb", "big_mb",
            "frag_stride_kb")}
    key["seed"] = seed
    root = workdir / name
    tree = root / "tree"
    manifest = root / "manifest.json"
    if tree.is_dir() and manifest.is_file() and json.loads(manifest.read_text()) == key:
        return tree
    if root.exists():
        shutil.rmtree(root)

    root.mkdir(parents=True)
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
    return sum(1 for p in tree.rglob("*") if p.is_file())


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


def run_once(cmd: list[str], env: dict[str, str], cold: bool) -> Sample:
    if cold:
        drop_caches()
    # %e wall(s) %U user(s) %S sys(s) %M max-RSS(KiB) — one line, no parsing.
    r = subprocess.run(["/usr/bin/time", "-f", "%e %U %S %M"] + cmd,
                       env={**os.environ, **env},
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    if r.returncode != 0:
        sys.exit(f"run failed ({r.returncode}):\n{r.stderr.decode()}")
    line = [ln for ln in r.stderr.decode().splitlines() if ln.strip()][-1]
    wall, user, sysc, rss_kib = (float(x) for x in line.split())
    return Sample(wall, user, sysc, rss_kib / 1024.0)


# A hashfile and its WAL sidecars (-wal, -shm).
_SIDECARS = ("", "-wal", "-shm")


def remove_hashfile(db: str) -> None:
    for suffix in _SIDECARS:
        Path(db + suffix).unlink(missing_ok=True)


def copy_hashfile(src: str, dst: str) -> None:
    for suffix in _SIDECARS:
        if Path(src + suffix).exists():
            shutil.copyfile(src + suffix, dst + suffix)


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

    def cmd(self, tree: Path, db: str) -> list[str]:
        threads = ([] if self.io_threads is AUTO else
                   [f"--io-threads={self.io_threads}", f"--cpu-threads={self.io_threads}"])
        if self.walk_threads is not None:
            threads.append(f"--walk-threads={self.walk_threads}")
        if self.hash_threads is not None:
            threads.append(f"--hash-threads={self.hash_threads}")
        return [self.binary, "-rq", *threads, f"--hashfile={db}", str(tree)]


_HELP: dict[str, str] = {}


def has_option(binary: str, opt: str) -> bool:
    """Whether `binary`'s --help names `opt`: a build:REF base may predate it."""
    if binary not in _HELP:
        _HELP[binary] = subprocess.run([binary, "--help"], capture_output=True,
                                       text=True).stdout
    return opt in _HELP[binary]


REPO = Path(__file__).resolve().parent.parent
BIN_CACHE = Path(os.environ.get("OANS_BIN_CACHE", "~/.cache/oans-bins")).expanduser()


def build_ref(ref: str, names: tuple[str, ...] = ("oans",)) -> str:
    """The binary built from git REF, cached per commit SHA (a moving ref such
    as origin/main never serves a stale build). Built from `git archive` in a
    private directory renamed into place, so concurrent callers never see a
    half-built tree and no worktree is registered. The build ignores the
    caller's CC/CFLAGS/SANITIZE/DEBUG, so the cache always holds the default
    build. Needs the build toolchain (devenv on the dev box)."""
    sha = subprocess.run(["git", "rev-parse", "--verify", f"{ref}^{{commit}}"], cwd=REPO,
                         capture_output=True, text=True).stdout.strip()
    if not sha:
        sys.exit(f"build:{ref}: not a commit")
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
        # The version string `make` would derive, so output-comparing tools
        # (ab-compare.py) mask it like any other build's.
        version = subprocess.run(["git", "describe", "--abbrev=4", "--always", "--tags", sha],
                                 cwd=REPO, capture_output=True, text=True).stdout.strip()
        env = {k: v for k, v in os.environ.items()
               if k not in ("CC", "CFLAGS", "CPPFLAGS", "LDFLAGS", "SANITIZE", "DEBUG",
                            "WERROR", "TEST_HOOKS", "HARDENING", "MAKEFLAGS")}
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
                                          hash_threads=hs))
    return cells


# --------------------------------------------------------------------------- #
def run_profile(name: str, prof: Profile, cells: list[Cell], args) -> None:
    tree = ensure_tree(name, prof, Path(args.workdir).expanduser())
    cold = args.cold and cold_supported()
    if args.cold and not cold:
        print("note: cold requested but `sudo -n tee drop_caches` failed; running WARM",
              file=sys.stderr)
    db = str(Path(args.workdir).expanduser() / ".bench.db")
    for c in cells:
        c.samples.clear()

    print(f"\n=== profile '{name}': {prof.note}", file=sys.stderr)
    print(f"    tree={tree} files={count_files(tree)} mode={'COLD' if cold else 'warm'}"
          f"{' rerun' if args.rerun else ''} rounds={args.rounds}", file=sys.stderr)

    if not cold:  # prime cache once so the first warm run isn't a cold outlier
        # No shell: the tree path is the user's --workdir, and may hold
        # spaces or anything else.
        subprocess.run(["find", str(tree), "-type", "f", "-exec", "cat", "{}", "+"],
                       stdout=subprocess.DEVNULL, check=True)

    # --rerun: each cell's own untimed first scan, copied before every timed
    # run, so each run is a rerun of an up-to-date hashfile its binary wrote.
    primes = [str(Path(db).parent / f".bench.prime{i}.db") for i in range(len(cells))]
    if args.rerun:
        for c, prime in zip(cells, primes):
            remove_hashfile(prime)
            run_once(c.cmd(tree, prime), c.env, cold=False)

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
    for f in [db, *primes]:
        remove_hashfile(f)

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
        print(f"delta {cells[1].label} vs {cells[0].label}: {100 * (b - a) / a:+.1f}% "
              f"median wall (largest min-max spread {spread:.2f}s; a delta inside it is noise)")


def main() -> None:
    ap = argparse.ArgumentParser(
        description="oans benchmark harness (subsumes bench-scan/bench-ram/bench-scan-cold).",
        formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    ap.add_argument("-p", "--profile", default="realistic",
                    help="comma-separated profiles (default realistic). "
                         f"choices: {', '.join(PROFILES)}")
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
    ap.add_argument("--workdir", default="~/.oans-bench", help="where trees + hashfile live")
    ap.add_argument("--external", help="path for the 'git' profile's external tree (default ~/git)")
    ap.add_argument("--list", action="store_true", help="list profiles and exit")
    ap.add_argument("--dry-run", action="store_true",
                    help="print each cell's environment and command line, time "
                         "nothing (build:REF binaries are still built)")
    ap.set_defaults(cold=True)
    args = ap.parse_args()

    if args.list:
        for n, p in PROFILES.items():
            print(f"  {n:<10} {p.note}")
        return
    if args.external:
        PROFILES["git"].external = args.external

    names = args.profile.split(",")
    for n in names:
        if n not in PROFILES:
            sys.exit(f"unknown profile '{n}' (choices: {', '.join(PROFILES)})")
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
