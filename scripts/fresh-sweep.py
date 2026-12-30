#!/usr/bin/env python3
"""Change random trees between runs with one hashfile, then run once with a fresh
one, and list the trees where that still frees something: what the many runs
lost, a single one finds (#469).

    scripts/fresh-sweep.py                        # 200 trees, a few seconds
    make fresh-sweep                              # as the gates and CI run it
    scripts/fresh-sweep.py --base BIN             # is a loss new? asks BIN too
    scripts/fresh-sweep.py --seed 7 -n 5000       # other trees
    scripts/fresh-sweep.py --tree 46900012        # one tree again
    scripts/fresh-sweep.py --grow                 # nearly every run is stopped

A tree is up to eight small files. Each has one to three extents, out of six
kinds, with holes between them, so files share single extents, or everything.
Before each of seven runs up to four times something is written, replaced by
rename(), renamed (or two files swapped, or three rotated), reflinked or deleted.
Batch and window sizes are random, so groups span both. A third of the runs are
unlike the others: without -d, with other --dedupe-options, with a file excluded
or below the minimum size, stopped in the scan or the dedupe, or both (needs a
build with test hooks). Three ordinary runs settle the tree; a fourth must free
nothing and leave the rows alone, and then the fresh hashfile must have nothing
to free either. After each run no content may have more than two sets of kept
extent rows (but for a group the next run loads, Tree.pending()), and no file
extent rows it does not claim.

With --grow a tree is 18 contents, and each step adds up to 17 more copies of
them, in larger extents each time, and deletes a few: nothing is overwritten, and
each time the target of a group is a new file. After the first run most are
stopped within a few batches, so groups collect members of several stopped runs.
That is what a bug in the place or the watermark of a stopped pass needs
(numbers: hashfile-schema.md).

With --base another binary gets each bad tree with the same changes, and what it
makes of it is printed too: an older bug, or a new one.

With --partial the block search runs too, and its limits (find-dupes.md) lose
something in about 1.5% of the trees, not the same ones each time. --lost-ok PCT
is for that: so many trees may lose something, but none may fail in another way.

Needs a filesystem with reflinks (--dir, default a new directory below
$DUPEREMOVE_TEST_DIR or ~/.itest-scratch, removed afterwards). Exits 1 if a tree
is bad.
"""

import argparse
import collections
import os
import random
import shutil
import signal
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


class Lost(Bad):
    pass


def write(path, pieces, size=64 * KIB):
    """Each piece preallocated, with a hole behind, so that it is one extent; or
    in extents of `size`: every second one first, then those between them."""
    fd = os.open(path, os.O_CREAT | os.O_TRUNC | os.O_WRONLY, 0o644)
    try:
        at = 0
        for data in pieces:
            for first in (0, size):
                for off in range(first, len(data), 2 * size):
                    os.posix_fallocate(fd, at + off, min(size, len(data) - off))
            os.pwrite(fd, data, at)
            at += len(data) + 64 * KIB
        os.fsync(fd)
    finally:
        os.close(fd)


class Tree:
    """One binary's tree. The seed decides everything, so two are the same."""
    WINDOWS = (1, 3, 65536)

    def __init__(self, args, oans, top, seed):
        self.args, self.oans, self.top = args, oans, top
        self.rng = random.Random(seed)
        self.dir = os.path.join(top, "t")
        self.hashfile = os.path.join(top, "h.db")
        os.makedirs(self.dir)
        self.pool = [self.rng.randbytes(64 * KIB) for _ in range(6)]
        self.files, self.log = {}, []
        # Runs. `placed`: stopped in a whole-file pass the next one goes on with.
        self.stopped = self.freed = self.placed = 0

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

    def remove(self, name):
        os.unlink(self.path(name))
        del self.files[name]
        self.log.append(f"rm {name}")

    def change(self):
        rng = self.rng
        name, what = str(rng.randrange(8)), rng.random()
        if what < 0.4 or not self.files:
            self.put(name)
        elif what < 0.55:
            self.rename()
        elif what < 0.85:
            self.remove(rng.choice(sorted(self.files)))
        else:
            src = rng.choice(sorted(self.files))
            if src != name:
                subprocess.run(["cp", "--reflink=always", self.path(src),
                                self.path(name)], check=True)
                self.files[name] = self.files[src]
                self.log.append(f"clone {src} {name}")

    def rename(self):
        """One file to a new name, two files swapped, or a log rotated."""
        rng = self.rng
        names = rng.sample(sorted(self.files), min(len(self.files),
                                                   rng.randint(1, 3)))
        if len(names) == 1 or rng.random() < 0.4:
            # The last one goes to a name that may be somebody's.
            names.append(rng.choice([n for n in map(str, range(8))
                                     if n not in names]))
        else:
            names.append(names[0])
        move = list(zip(names, names[1:]))
        for old, _ in move:
            os.rename(self.path(old), self.path(old + ".old"))
        for old, new in move:
            os.rename(self.path(old + ".old"), self.path(new))
        kinds = [self.files.pop(old) for old, _ in move]
        self.files.update(zip((new for _, new in move), kinds))
        self.log.append("rename " + " ".join(f"{a}>{b}" for a, b in move))

    def one_off(self):
        """A run unlike the others: options of one that stores less or sees less,
        or one that is stopped halfway, or both."""
        rng = self.rng
        # Under --partial a run without it is the odd one.
        less = "ordinary" if self.args.partial else "whole files"
        what = rng.choice(("scan only", "partial", less, "exclude", "min size",
                           "run", "run", "run"))
        env = {}
        if what == "run" or rng.random() < 0.4:
            env = {rng.choice(("DUPEREMOVE_INTERRUPT_AFTER",
                               "DUPEREMOVE_INTERRUPT_AFTER_BATCHES")):
                   str(rng.randint(1, 3))}
        return what, {
            "partial": ["--dedupe-options=partial"],
            "whole files": ["--dedupe-options=only_whole_files"],
            "exclude": ["--exclude", rng.choice(sorted(self.files) or ["0"])],
            "min size": ["-m", "100K"],
        }.get(what, []), env

    def run(self, hashfile=None, odd=False):
        """Dedupe; the bytes it freed, as the summary prints them."""
        batch = self.rng.choice((1, 2, 1024))
        window = self.rng.choice(self.WINDOWS)
        # The block size belongs to the hashfile, so it is the same in all runs.
        opts = ["-b", "16K"]
        what, more, env = self.one_off() if odd else ("run", [], {})
        # A batch per group, or a run hardly ever stops between two of them.
        if "DUPEREMOVE_INTERRUPT_AFTER_BATCHES" in env:
            window = min(self.WINDOWS)
        if self.args.partial and what not in ("partial", "ordinary"):
            opts.append("--dedupe-options=partial")
        p = subprocess.run(
            [self.oans, "-r" if what == "scan only" else "-dr",
             "--hashfile", hashfile or self.hashfile,
             "-B", str(batch), "--dedupe-threads=2", *opts, *more, self.dir],
            env=dict(os.environ, DUPEREMOVE_FILES_PER_PASS=str(window), **env),
            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        # A run with less to do than its hook counts to ends as any other.
        if p.returncode and not (env and p.returncode == 130):
            raise Bad(f"{what} exited {p.returncode}: {p.stdout[-300:]}")
        if p.returncode == 130:
            self.stopped += 1
            self.placed += bool(self.query(
                "select 1 from config where keyname = 'file_pass_sequence'"))
        self.log.append(" ".join([what, *more, *(
            f"{k.replace('DUPEREMOVE_', '')}={v}"
            for k, v in env.items())]) + (f" = {p.returncode}" if env else ""))
        if odd:
            return None
        for line in p.stdout.splitlines():
            if line.split()[:1] == ["Reclaimed"]:
                freed = " ".join(line.split()[1:3])
                self.freed += freed != "0 B"
                return freed
        raise Bad("no 'Reclaimed' line")

    def query(self, sql):
        db = sqlite3.connect(self.hashfile)
        try:
            return db.execute(sql).fetchall()
        finally:
            db.close()

    def pending(self):
        """The groups the next run will load: with a file above what the
        whole-file passes are done with, or behind the place of a stopped one.
        Between the two passes of a run (dedupe-seq.md) such a group can have a
        set too many: the first gives it a target scanned since, but does not
        load the other files scanned since, which can have rows a stopped run
        kept. The second drops them."""
        config = dict(self.query("select keyname, keyval from config"))
        done = config["dedupe_sequence"]
        top = config.get("file_pass_sequence", done)
        place = config.get("file_pass_digest"), config.get("file_pass_size")
        return {(digest, size) for digest, size, newest in self.query(
            "select digest, size, max(dedupe_seq) from files where digest is "
            f"not null and dedupe_seq > {done} group by digest, size")
            if newest > top or (digest, size) > place}

    def check_rows(self):
        sets = collections.Counter()
        for name, flags, digest, size, rows in self.query(
                # A stopped scan leaves rows it has not hashed, flags NULL.
                "select filename, coalesce(flags, 0), digest, size, exists "
                "(select 1 from extents where fileid = files.id) from files"):
            if rows and not flags & EXTENT_HASHES:
                raise Bad(f"{name} has extent rows it does not claim")
            if flags & KEPT:
                sets[digest, size] += 1
        if sets and max(sets.values()) > 2:
            pending = self.pending()
            most = max((n for group, n in sets.items() if group not in pending),
                       default=0)
            if most > 2:
                raise Bad(f"{most} sets of kept rows")

    def steps(self):
        for _ in range(5):
            self.put(str(self.rng.randrange(8)))
        for _ in range(STEPS):
            for _ in range(self.rng.randint(0, 4)):
                self.change()
            if not self.files:
                self.put("0")
            self.run(odd=self.rng.random() < 0.35)
            self.check_rows()

    def grow_steps(self):
        rng, some = self.rng, GROW_CONTENTS
        self.pool = [rng.randbytes(64 * KIB) for _ in range(some)]
        self.contents = [(i,) for i in range(some)]
        self.grow(some, 0)
        self.grow(some // 2, 0)
        self.run()
        for step in range(1, GROW_STEPS + 1):
            self.grow(rng.randint(1, some - 1), step)
            if rng.random() < 0.6:
                self.shrink(rng.randint(1, 6))
            self.run(odd=rng.random() < 0.75)
            self.check_rows()

    def check(self):
        self.steps()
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
            raise Lost(f"LOST: a fresh hashfile frees {freed}")


class GrowTree(Tree):
    """--grow: more files, none ever overwritten, and most runs stopped."""
    WINDOWS = (9,)
    CONTENTS, STEPS = 18, 5

    def grow(self, count, step):
        """A new copy of each of `count` contents, in larger extents than the ones
        of the steps before: the least fragmented one is the target, so theirs
        is no longer."""
        size = 4 * KIB << step
        for k in self.rng.sample(range(self.CONTENTS), count):
            name = f"n{len(self.log)}"
            write(self.path(name), [self.pool[k]], size)
            self.files[name] = (k,)
            self.log.append(f"write {name} {k} in {size // KIB}K")

    def one_off(self):
        return "run", [], {"DUPEREMOVE_INTERRUPT_AFTER_BATCHES":
                           str(self.rng.randint(1, 5))}

    def steps(self):
        rng = self.rng
        self.pool = [rng.randbytes(64 * KIB) for _ in range(self.CONTENTS)]
        self.grow(self.CONTENTS, 0)
        self.grow(self.CONTENTS // 2, 0)
        self.run()
        for step in range(1, self.STEPS + 1):
            self.grow(rng.randint(1, self.CONTENTS - 1), step)
            if rng.random() < 0.6:
                for name in rng.sample(sorted(self.files), rng.randint(1, 6)):
                    self.remove(name)
            self.run(odd=rng.random() < 0.75)
            self.check_rows()


def outcome(args, oans, work, seed, tag):
    """What is wrong with tree `seed` under `oans`, a Bad or None; the Tree."""
    top = tempfile.mkdtemp(prefix=f"{seed}-{tag}-", dir=work)
    tree = (GrowTree if args.grow else Tree)(args, oans, top, seed)
    try:
        tree.check()
        return None, tree
    except Bad as e:
        return e, tree
    finally:
        shutil.rmtree(top)


def one_tree(args, work, seed):
    """What is wrong with it, whether the base has it too, and how many runs
    freed something, were stopped, and left a place. Not the Tree: it holds its
    contents."""
    bad, tree = outcome(args, args.oans, work, seed, "new")
    if not bad:
        return None, False, tree.freed, tree.stopped, tree.placed
    base = args.base and outcome(args, args.base, work, seed, "base")[0]
    print(f"{seed}: {bad}{f' (base: {base or "ok"})' if args.base else ''}\n"
          f"    {'; '.join(tree.log)}", flush=True)
    return bad, bool(base), tree.freed, tree.stopped, tree.placed


def stop(*_):
    """End, once: timeout(1) signals its child and then the group it is in, and
    the second TERM would break off the clean-up the first one began."""
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    sys.exit(143)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--oans", default=os.path.join(HERE, "..", "oans"))
    ap.add_argument("--base", metavar="BIN",
                    help="another binary, asked about each bad tree")
    ap.add_argument("-n", type=int, default=200, help="trees (default 200)")
    ap.add_argument("--seed", type=int, default=469)
    ap.add_argument("--tree", type=int, metavar="T", action="append",
                    help="only this tree, by the number a bad one is listed "
                    "with; may be repeated")
    ap.add_argument("-j", "--jobs", type=int, default=max(8, (os.cpu_count() or 1) // 2))
    ap.add_argument("--grow", action="store_true",
                    help="larger trees that only gain and lose files, with "
                    "most runs stopped")
    ap.add_argument("--partial", action="store_true",
                    help="with --dedupe-options=partial")
    ap.add_argument("--lost-ok", type=float, default=0, metavar="PCT",
                    help="exit 0 when no more than this share of the trees "
                    "lost something and nothing else is wrong (--partial)")
    ap.add_argument("--dir", help="where to put the trees")
    args = ap.parse_args()
    trees = args.tree or range(args.seed * 100000, args.seed * 100000 + args.n)

    top = args.dir or os.environ.get("DUPEREMOVE_TEST_DIR") or \
        os.path.expanduser("~/.itest-scratch")
    work = tempfile.mkdtemp(prefix="fresh-", dir=top)
    # A gate that runs out of time ends this with TERM: leave no trees behind.
    signal.signal(signal.SIGTERM, stop)
    pool = ThreadPoolExecutor(args.jobs)
    try:
        got = list(pool.map(lambda seed: one_tree(args, work, seed), trees))
    finally:
        pool.shutdown(cancel_futures=True)
        shutil.rmtree(work, ignore_errors=True)
    bad, both = [g[0] for g in got if g[0]], sum(g[1] for g in got)
    freed, stopped, placed = (sum(g[i] for g in got) for i in (2, 3, 4))
    lost = sum(isinstance(b, Lost) for b in bad)
    print(f"{len(bad)} of {len(trees)} trees bad" +
          (f", {both} of them with the base too" if args.base else "") +
          (f"; {args.lost_ok:g}% may lose something" if args.lost_ok else ""))
    print(f"{freed} runs freed something, {stopped} were interrupted, {placed} "
          "of them inside the whole-file pass")
    # A few trees can do without any.
    if len(trees) >= 50 and not (freed and stopped and placed):
        print("nothing deduped, or nothing interrupted or not where the next run "
              "goes on: this checked nothing (a build without test hooks?)")
        return 1
    return int(len(bad) > lost or lost * 100 > args.lost_ok * len(trees))


if __name__ == "__main__":
    sys.exit(main())
