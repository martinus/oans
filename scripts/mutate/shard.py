#!/usr/bin/env python3
"""Print the bug files of one mutation-replay shard, one per line.

    scripts/mutate/shard.py 2/6           # the files shard 2 of 6 replays
    scripts/mutate/shard.py --list 6      # every shard, with its estimate
    make mutation-replay MUTATE_SHARD=2/6 # what CI's matrix runs

Each `mutate.py --bugs` run costs a fixed ~25 s (the target check, the
baseline build and run) plus ~1 s per block on a 4-core runner (CI, measured
on 32 files: cli.txt, 36 blocks, 61 s; util.txt, 2 blocks, 19 s). Files are
dealt longest first onto the shard with the least estimated work so far, ties
by name, so the split depends only on the bug files: a failure in shard I
reproduces from `I/N` alone.

The partition is checked before anything is printed: every bug file in exactly
one shard. A file left out would never be replayed and nothing would say so.
"""

import argparse
import sys
from pathlib import Path

BUGS = Path(__file__).resolve().parent / "bugs"
FIXED_S = 25    # per mutate.py run
PER_BLOCK_S = 1


def estimate(path):
    blocks = sum(1 for line in path.read_text().splitlines()
                 if line == "<<<")
    return FIXED_S + PER_BLOCK_S * blocks


def partition(files, n):
    """[[file, ...] per shard], longest-processing-time first."""
    shards = [[] for _ in range(n)]
    load = [0] * n
    for cost, f in sorted(((estimate(f), f) for f in files),
                          key=lambda cf: (-cf[0], cf[1].name)):
        k = min(range(n), key=lambda i: (load[i], i))
        shards[k].append(f)
        load[k] += cost
    dealt = sorted(f for s in shards for f in s)
    if dealt != sorted(files):
        raise SystemExit("shard.py: the shards do not cover every bug file "
                         "exactly once")
    return shards, load


def spec(value):
    try:
        i, n = (int(x) for x in value.split("/", 1))
    except ValueError:
        raise argparse.ArgumentTypeError(f"expected I/N, got {value!r}")
    if not 1 <= i <= n:
        raise argparse.ArgumentTypeError(f"shard {i} out of range 1..{n}")
    return i, n


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    group = ap.add_mutually_exclusive_group(required=True)
    group.add_argument("shard", nargs="?", type=spec, metavar="I/N")
    group.add_argument("--list", type=int, metavar="N",
                       help="print every shard of N with its estimate")
    ap.add_argument("--bugs", type=Path, default=BUGS, help=argparse.SUPPRESS)
    args = ap.parse_args(argv)

    files = sorted(args.bugs.glob("*.txt"))
    if not files:
        raise SystemExit(f"shard.py: no bug files in {args.bugs}")
    n = args.list if args.list else args.shard[1]
    if n < 1:
        raise SystemExit("shard.py: N must be at least 1")
    shards, load = partition(files, n)
    if args.list:
        for k, (s, secs) in enumerate(zip(shards, load), 1):
            print(f"{k}/{n} ~{secs} s: " + " ".join(f.name for f in s))
        return 0
    for f in shards[args.shard[0] - 1]:
        print(f.relative_to(Path.cwd()) if f.is_relative_to(Path.cwd())
              else f)
    return 0


if __name__ == "__main__":
    sys.exit(main())
