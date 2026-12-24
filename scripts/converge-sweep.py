#!/usr/bin/env python3
"""Dedupe random trees twice, the second time with a fresh hashfile, and list
the trees where the second run still had something to do (#471).

    scripts/converge-sweep.py                       # 24 trees, about 20 s
    scripts/converge-sweep.py --oans BIN --seed 7   # another binary, other trees

Each tree is a file of 33 to 100 MiB in stretches of compressible, random and
zero bytes, two or three copies written on their own, and now and then a copy of
part of it. Each copy is flushed at places of its own: a compressed extent starts
where a flush did, and written in one go all start at multiples of 128 KiB, which
a request's 32 MiB is too, so none is ever cut (0 of 24 trees found the bug).
With --inline half of the copies have an inline first block (#477); a tree of
three or more files then gets a run in between, because two copies of an inline
target end with a block each, and a run that elects one of them frees the other.
`chattr +c` makes btrfs compress; it needs a btrfs directory (--dir, default a
new one below $DUPEREMOVE_TEST_DIR or ~/.itest-scratch), which is removed
afterwards.

A tree is reported when the second run dedupes a file, moves storage, or
changes a byte, or when the first left copies on storage of their own.
Exits 1 if any tree is.
"""

import argparse
import hashlib
import os
import random
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tests", "integration"))
KIB = 1 << 10
MIB = 1 << 20
ENCODED = 0x8


def content(rng, size):
    """`size` bytes, block-aligned stretches of 4 KiB to 3 MiB."""
    out = bytearray()
    while len(out) < size:
        n = rng.choice((4 * KIB, 36 * KIB, 200 * KIB, MIB, 3 * MIB))
        n = rng.randint(1, n // (4 * KIB)) * 4 * KIB
        kind = rng.random()
        if kind < 0.7:          # compresses to somewhere between 1/8 and 3/4
            row = rng.randbytes(rng.randint(512, 3072))
            out += (row + bytes(4 * KIB - len(row))) * (n // (4 * KIB))
        elif kind < 0.9:
            out += rng.randbytes(n)
        else:
            out += bytes(n)
    return bytes(out[:size])


def build(rng, tree, inline):
    os.mkdir(tree)
    subprocess.run(["chattr", "+c", tree], check=True)
    data = content(rng, rng.randint(33 * MIB, 100 * MIB))
    if inline:
        data = b"inline text\n" * 341 + b"end\n" + data[4 * KIB:]
    files = {f"copy{i}": data for i in range(rng.randint(2, 3))}
    if rng.random() < 0.3:
        files["part"] = data[rng.randint(0, 200) * 4 * KIB:]
    for name, body in files.items():
        with open(os.path.join(tree, name), "wb") as f:
            at = 0
            while at < len(body):
                n = rng.randint(1, 4096) * 4 * KIB
                if inline and at == 0 and rng.random() < 0.5:
                    n = 4 * KIB
                f.write(body[at:at + n])
                f.flush()
                os.fsync(f.fileno())
                at += n
    subprocess.run(["sync", "-f", tree], check=True)
    return len(files)


def digests(tree):
    out = {}
    for name in sorted(os.listdir(tree)):
        with open(os.path.join(tree, name), "rb") as f:
            out[name] = hashlib.file_digest(f, "blake2b").hexdigest()
    return out


def storage(tree, only="", inline=False):
    """Every distinct place the tree's files are on: the address of a compressed
    extent, each block of any other. With `inline`, not a first block stored
    apart from the rest."""
    from harness import fiemap_extents
    places = set()
    for name in os.listdir(tree):
        if not name.startswith(only):
            continue
        for log, phys, length, flags in fiemap_extents(os.path.join(tree, name)):
            if inline and log == 0 and length == 4 * KIB:
                continue
            if flags & ENCODED:
                places.add((True, phys))
            else:
                places.update((False, phys + i) for i in range(0, length, 4096))
    return places


def shares_all(tree, inline):
    """Whether the whole-file copies are on one copy's storage. A first block
    of their own is right where another copy has it inline."""
    return storage(tree, "copy", inline) == storage(tree, "copy0", inline)


def run(oans, tree, hashfile, extra):
    p = subprocess.run([oans, "-dr", "--hashfile", hashfile, *extra, tree],
                       text=True, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT)
    if p.returncode:
        sys.exit(f"oans exited {p.returncode}:\n{p.stdout}")
    subprocess.run(["sync", "-f", tree], check=True)
    rows = {}
    for line in p.stdout.splitlines():
        for key in ("Files deduped", "Already shared", "Reclaimed"):
            if line.strip().startswith(key):
                rows[key] = " ".join(line.split()[2 if " " in key else 1:])
    return rows


def one_tree(args, work, seed):
    """Build tree `seed`, dedupe it twice; whether it settled, and whether any
    of it is compressed."""
    top = os.path.join(work, str(seed))
    os.mkdir(top)
    tree = os.path.join(top, "t")
    count = build(random.Random(seed), tree, args.inline)
    before, fresh = digests(tree), len(storage(tree))
    first = run(args.oans, tree, os.path.join(top, "h1"), args.extra)
    if args.inline and count > 2:
        run(args.oans, tree, os.path.join(top, "h1b"), args.extra)
    settled = storage(tree)
    again = run(args.oans, tree, os.path.join(top, "h2"), args.extra)

    wrong = []
    if again.get("Files deduped") != "0" or "Already shared" not in again:
        wrong.append("deduped again")
    if storage(tree) != settled:
        wrong.append("storage moved")
    if digests(tree) != before:
        wrong.append("CONTENTS CHANGED")
    if not shares_all(tree, args.inline):
        wrong.append("copies on storage of their own")
    if wrong or args.verbose:
        print(f"{seed}: {count} files, {fresh} -> {len(settled)} places, "
              f"first {first}, again {again}: {', '.join(wrong) or 'ok'}",
              flush=True)
    shutil.rmtree(top)
    return not wrong, any(c for c, _ in settled)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--oans", default=os.path.join(HERE, "..", "oans"))
    ap.add_argument("-n", type=int, default=24, help="trees (default 24)")
    ap.add_argument("--seed", type=int, default=471)
    ap.add_argument("-j", "--jobs", type=int, default=4)
    ap.add_argument("-v", "--verbose", action="store_true",
                    help="a line for each tree, not only for a bad one")
    ap.add_argument("--inline", action="store_true",
                    help="give half of the copies an inline first block")
    ap.add_argument("--dir", help="where to put the trees")
    ap.add_argument("extra", nargs="*", help="oans options, after --")
    args = ap.parse_args()

    top = args.dir or os.environ.get("DUPEREMOVE_TEST_DIR") or \
        os.path.expanduser("~/.itest-scratch")
    work = tempfile.mkdtemp(prefix="converge-", dir=top)
    try:
        with ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(
                lambda i: one_tree(args, work, args.seed * 1000 + i),
                range(args.n)))
    finally:
        shutil.rmtree(work, ignore_errors=True)
    bad = sum(not ok for ok, _ in results)
    compressed = sum(c for _, c in results)
    print(f"{bad} of {args.n} trees did not settle, {compressed} compressed")
    return 1 if bad or not compressed else 0


if __name__ == "__main__":
    sys.exit(main())
