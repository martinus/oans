#!/usr/bin/env python3
"""Change random trees between runs with one hashfile, then run once with a fresh
one, and list the trees where that still frees something: what the many runs
lost, a single one finds (#469).

    scripts/fresh-sweep.py                        # 200 trees, about 10 s
    scripts/fresh-sweep.py --base BIN             # is a loss new? asks BIN too
    scripts/fresh-sweep.py --partial --seed 7     # block search, other trees

A tree is up to eight small files. Each has one to three extents, out of six
kinds, with holes between them, so files share single extents, or everything.
Before each of seven runs up to four of them are written, replaced by rename(),
reflinked from each other or deleted. Batch and window sizes are random, so
groups span both. Three more runs settle the tree; a fourth must free nothing and
leave the rows alone, and then the fresh hashfile must have nothing to free
either. After each run no content may have more than two sets of kept extent rows,
and no file extent rows it does not claim.

With --base another binary gets each bad tree with the same changes, and what it
makes of it is printed too: an older bug, or a new one. (oans up to 1.16.1 loses
something in 13% of the trees.) Partial mode loses something in about 1.5%, limits
of the block search (find-dupes.md): compare it with a base. Needs a filesystem with
reflinks (--dir, default a new directory below $DUPEREMOVE_TEST_DIR or
~/.itest-scratch, removed afterwards). Exits 1 if a tree is bad.
"""

import argparse
import collections
import os
import random
import shutil
import sqlite3
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
KIB = 1 << 10
STEPS, SETTLE = 7, 3
EXTENT_HASHES, KEPT = 0x40, 0x800


class Bad(Exception):
    pass


def write(path, pieces):
    """Each piece preallocated, so that it is one extent, with a hole behind."""
    fd = os.open(path, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o644)
    try:
        at = 0
        for data in pieces:
            os.posix_fallocate(fd, at, len(data))
            os.pwrite(fd, data, at)
            at += len(data) + 64 * KIB
        os.fsync(fd)
    finally:
        os.close(fd)


class Tree:
    """One binary's tree. The seed decides everything, so two are the same."""

    def __init__(self, args, oans, top, seed):
        self.args, self.oans, self.top = args, oans, top
        self.rng = random.Random(seed)
        self.dir = os.path.join(top, "t")
        self.hashfile = os.path.join(top, "h.db")
        os.makedirs(self.dir)
        self.pool = [self.rng.randbytes(64 * KIB) for _ in range(6)]
        self.files, self.log = {}, []

    def path(self, name):
        return os.path.join(self.dir, name)

    def put(self, name):
        rng, known = self.rng, list(self.files.values())
        if known and rng.random() < 0.6:
            kinds = rng.choice(known)
        else:
            kinds = tuple(rng.randrange(6) for _ in range(rng.randint(1, 3)))
        pieces = [self.pool[k] for k in kinds]
        if name in self.files and rng.random() < 0.5:
            write(self.path("tmp"), pieces)
            os.rename(self.path("tmp"), self.path(name))
            self.log.append(f"replace {name} {kinds}")
        else:
            write(self.path(name), pieces)
            self.log.append(f"write {name} {kinds}")
        self.files[name] = kinds

    def change(self):
        rng = self.rng
        name, what = str(rng.randrange(8)), rng.random()
        if what < 0.45 or not self.files:
            self.put(name)
        elif what < 0.8:
            name = rng.choice(sorted(self.files))
            os.unlink(self.path(name))
            del self.files[name]
            self.log.append(f"rm {name}")
        else:
            src = rng.choice(sorted(self.files))
            if src != name:
                subprocess.run(["cp", "--reflink=always", self.path(src),
                                self.path(name)], check=True)
                self.files[name] = self.files[src]
                self.log.append(f"clone {src} {name}")

    def run(self, hashfile=None):
        """Dedupe; the bytes it freed, as the summary prints them."""
        batch = self.rng.choice((1, 2, 1024))
        window = self.rng.choice((1, 3, 65536))
        opts = ["--dedupe-options=partial", "-b", "16K"] \
            if self.args.partial else []
        p = subprocess.run(
            [self.oans, "-dr", "--hashfile", hashfile or self.hashfile,
             "-B", str(batch), "--dedupe-threads=2", *opts, self.dir],
            env=dict(os.environ, DUPEREMOVE_FILES_PER_PASS=str(window)),
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if p.returncode:
            raise Bad(f"oans exited {p.returncode}: {p.stdout[-300:]}")
        self.log.append("run")
        for line in p.stdout.splitlines():
            if line.split()[:1] == ["Reclaimed"]:
                return " ".join(line.split()[1:3])
        raise Bad("no 'Reclaimed' line")

    def query(self, sql):
        db = sqlite3.connect(self.hashfile)
        try:
            return db.execute(sql).fetchall()
        finally:
            db.close()

    def check_rows(self):
        sets = collections.Counter()
        for name, flags, digest, size, rows in self.query(
                "select filename, flags, digest, size, exists (select 1 from "
                "extents where fileid = files.id) from files"):
            if rows and not flags & EXTENT_HASHES:
                raise Bad(f"{name} has extent rows it does not claim")
            if flags & KEPT:
                sets[digest, size] += 1
        if sets and max(sets.values()) > 2:
            raise Bad(f"{max(sets.values())} sets of kept rows")

    def check(self):
        for _ in range(5):
            self.put(str(self.rng.randrange(8)))
        for _ in range(STEPS):
            for _ in range(self.rng.randint(0, 4)):
                self.change()
            if not self.files:
                self.put("0")
            self.run()
            self.check_rows()
        for _ in range(SETTLE):
            self.run()
        rows = "select id, filename, dedupe_seq, flags from files order by id"
        before = self.query(rows)
        freed = self.run()
        if freed != "0 B" or self.query(rows) != before:
            raise Bad(f"not settled after {SETTLE} runs, freed {freed}")
        self.check_rows()
        freed = self.run(os.path.join(self.top, "fresh.db"))
        if freed != "0 B":
            raise Bad(f"LOST: a fresh hashfile frees {freed}")


def outcome(args, oans, work, seed, tag):
    """What is wrong with tree `seed` under `oans`, None if nothing; its log."""
    top = os.path.join(work, f"{seed}-{tag}")
    tree = Tree(args, oans, top, seed)
    try:
        tree.check()
        return None, tree.log
    except Bad as e:
        return str(e), tree.log
    finally:
        shutil.rmtree(top)


def one_tree(args, work, seed):
    bad, log = outcome(args, args.oans, work, seed, "new")
    if not bad:
        return False, False
    base = args.base and outcome(args, args.base, work, seed, "base")[0]
    print(f"{seed}: {bad}{f' (base: {base or "ok"})' if args.base else ''}\n"
          f"    {'; '.join(log)}", flush=True)
    return True, bool(base)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--oans", default=os.path.join(HERE, "..", "oans"))
    ap.add_argument("--base", metavar="BIN",
                    help="another binary, asked about each bad tree")
    ap.add_argument("-n", type=int, default=200, help="trees (default 200)")
    ap.add_argument("--seed", type=int, default=469)
    ap.add_argument("-j", "--jobs", type=int, default=8)
    ap.add_argument("--partial", action="store_true",
                    help="with --dedupe-options=partial")
    ap.add_argument("--dir", help="where to put the trees")
    args = ap.parse_args()

    top = args.dir or os.environ.get("DUPEREMOVE_TEST_DIR") or \
        os.path.expanduser("~/.itest-scratch")
    work = tempfile.mkdtemp(prefix="fresh-", dir=top)
    try:
        with ThreadPoolExecutor(args.jobs) as pool:
            got = list(pool.map(
                lambda i: one_tree(args, work, args.seed * 100000 + i),
                range(args.n)))
    finally:
        shutil.rmtree(work, ignore_errors=True)
    bad, both = sum(b for b, _ in got), sum(b for _, b in got)
    print(f"{bad} of {args.n} trees bad" +
          (f", {both} of them with the base too" if args.base else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
