#!/usr/bin/env python3
"""ab-compare.py - is a refactor behaviour-identical? Runs a base and a new oans
over a fixed CLI matrix (every mode, bad options, hashfile sequences) on fresh
trees and compares exit status, stdout, stderr (timings, versions, thread ids
masked) and a path-keyed dump of every hashfile table.

    scripts/ab-compare.py                        # base origin/master vs ./oans
    scripts/ab-compare.py --base build:HEAD~1    # or a path to a binary
    scripts/ab-compare.py seq-main rd-partial    # only these cases
    scripts/ab-compare.py --list

Each case runs A, B, A again on a freshly built tree at the same path. A
difference counts only where A agrees with itself; where A disagrees with
itself the case is compared order-free (thread interleaving). Exit 1 if any
step differs. Trees live under $DUPEREMOVE_TEST_DIR (reflink fs; never /tmp).
A change meant to alter output shows up here as DIFF: read each one.
"""
import argparse, difflib, os, random, re, shutil, sqlite3, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bench import build_ref  # noqa: E402

ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
ap.add_argument("--base", default="build:origin/master", help="PATH or build:REF")
ap.add_argument("--new", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "oans"))
ap.add_argument("--list", action="store_true")
ap.add_argument("cases", nargs="*")
args = ap.parse_args()
scratch = os.environ.get("DUPEREMOVE_TEST_DIR") or os.path.expanduser("~/.itest-scratch")
ROOT = os.path.join(scratch, f"ab-compare-{os.getpid()}")


def paths(case):
    d = os.path.join(ROOT, case)
    return {"BASE": d, "T": d + "/t", "T2": d + "/t2", "H": d + "/h.db", "H2": d + "/h2.db",
            "M": d + "/missing"}
MTIME = 1_700_000_000


def rnd(seed, n):
    return random.Random(seed).randbytes(n)


def build(root, seed=1):
    os.makedirs(root + "/sub/deep")
    a, b, c = rnd(seed, 256 << 10), rnd(seed + 1, 1 << 20), rnd(seed + 2, 200 << 10)
    y = rnd(seed + 3, 512 << 10)
    big = rnd(seed + 4, 3 << 20)
    files = {
        "a1": a, "a2": a, "sub/a3": a,
        "b1": b, "b2": b, "b3": b, "sub/deep/b4": b,
        "c": c, "ctl\x1bname": c, "x.tmp": a,
        "e1": rnd(seed + 5, 128 << 10) + y, "e2": rnd(seed + 6, 256 << 10) + y,
        "z1": bytes(512 << 10), "z2": bytes(512 << 10),
        "empty": b"", "s1": b"x" * 100, "s2": b"x" * 100,
        "big1": big, "big2": big,
    }
    for name, data in files.items():
        p = os.path.join(root, name)
        with open(p, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.utime(p, (MTIME, MTIME))


def fresh(P):
    shutil.rmtree(P["BASE"], ignore_errors=True)
    os.makedirs(P["BASE"])
    build(P["T"])
    build(P["T2"], seed=100)


TIME_RES = [
    (re.compile(r"v\d+\.\d+\.\d+(-\d+-g[0-9a-f]+)?(-dirty)?"), "<VER>"),
    (re.compile(r"\d{4}-\d{2}-\d{2}[ T]\d{2}:\d{2}(:\d{2})?( [A-Z]{2,5}|[+-]\d{4})?"), "<DATE>"),
    (re.compile(r'"(\w*(?:_ms|time|duration|elapsed|_ts|rate)\w*|ts|last_run|first_run)":\s*[^,}\n]+'), r'"\1":<T>'),
    (re.compile(r"\b\d+(\.\d+)?\s?(ms|s|us|µs|min|h|m)\b"), "<DUR>"),
    (re.compile(r"\b\d+(\.\d+)?\s?[KMGT]?i?B/s\b"), "<RATE>"),
    (re.compile(r"(?m)\t\d+\t(\d+)$"), r"\t<INO>\t\1"),
    (re.compile(r"\[0x[0-9a-f]+\]"), "[<TID>]"),
    (re.compile(r"\bfd: \d+"), "fd: <FD>"),
    (re.compile(r"\(\d+/(\d+)\) Try to dedupe"), r"(<i>/\1) Try to dedupe"),
    (re.compile(r"(?m)(at offset \d+) \(\d+\)$"), r"\1 (<N>)"),
    (re.compile(r"\b\d+h\d+m\b|\b\d+m\d+s\b|\b\d+:\d{2}(:\d{2})?\b"), "<DUR>"),
]


# --progress=json ticks taken before any work is counted: which activity a
# tick catches depends on timing alone.
IDLE_TICK = re.compile(r'(?m)^\{"phase":"\w+","elapsed_sec":<T>,'
                       r'(?:"files_examined":0,"files_to_hash":0|"groups":0,[^\n]*)\}\n?')


def mask(s):
    for r, rep in TIME_RES:
        s = r.sub(rep, s)
    return IDLE_TICK.sub("", s)


def dump(path):
    if not os.path.exists(path):
        return "<no hashfile>"
    db = sqlite3.connect(f"file:{path}?mode=ro", uri=True)
    out = []
    q = lambda sql: [repr(r) for r in db.execute(sql)]
    tables = {r[0] for r in db.execute("select name from sqlite_master where type='table'")}
    out.append("tables " + " ".join(sorted(tables)))
    if "config" in tables:
        out += q("select keyname, keyval from config order by keyname")
    if "files" in tables:
        out += q("select filename, size, mtime, dedupe_seq, hex(digest), flags, nr_extents from files order by filename")
    if "extents" in tables:
        out += q("select f.filename, hex(e.digest), e.loff, e.len from extents e join files f on f.id = e.fileid order by 1, 3, 4")
        out.append("extents orphan %d" % db.execute("select count(*) from extents where fileid not in (select id from files)").fetchone())
    if "blocks" in tables:
        out += q("select f.filename, hex(b.digest), b.loff from blocks b join files f on f.id = b.fileid order by 1, 3")
        out.append("blocks orphan %d" % db.execute("select count(*) from blocks where fileid not in (select id from files)").fetchone())
    for t in ("scan_roots", "scan_excludes"):
        if t in tables:
            out += q(f"select * from {t} order by 1")
    if "scan_checkpoints" in tables:
        out += q("select f.filename, c.loff, c.size, c.ext_loff, c.ext_len from scan_checkpoints c join files f on f.id = c.fileid order by 1")
    if "run_history" in tables:
        cols = [r[1] for r in db.execute("pragma table_info(run_history)") if r[1] not in ("ts", "duration_ms")]
        out += q(f"select {', '.join(cols)} from run_history order by rowid")
    db.close()
    return "\n".join(out)


def sub(s, P):
    for k in ("T2", "H2", "T", "H", "M"):
        s = s.replace("{%s}" % k, P[k])
    return s


def run_case(binary, steps, P):
    fresh(P)
    res = []
    for step in steps:
        if isinstance(step, tuple) and step[0] == "sh":
            subprocess.run(sub(step[1], P), shell=True, check=True)
            continue
        argv, stdin = step if isinstance(step, tuple) else (step, None)
        p = subprocess.run(["oans"] + [sub(a, P) for a in argv], executable=binary,
                           input=None if stdin is None else sub(stdin, P).encode(),
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=P["BASE"],
                           env=dict(os.environ, TZ="UTC", LC_ALL="C"))
        res.append((" ".join(argv), p.returncode,
                    mask(p.stdout.decode("utf-8", "surrogateescape")),
                    mask(p.stderr.decode("utf-8", "surrogateescape")),
                    dump(P["H"]) + "\n--h2--\n" + dump(P["H2"])))
    return res


def sortedlines(r):
    return tuple(r[:2]) + tuple("\n".join(sorted(x.splitlines())) for x in r[2:])


S = lambda *a: list(a)
CASES = {
    # no tree needed
    "noargs": [[]], "h": [["-h"]], "help": [["--help"]], "version": [["--version"]],
    "bogus-long": [["--bogus"]], "bogus-short": [["-Z"]], "d-alone": [["-d"]],
    "replay-missing-hashfile": [["--hashfile={H}"]],
    "L-no-hashfile": [["-L"]], "stats-no-hashfile": [["--stats"]],
    "b-3k": [["-b", "3k", "{T}"]], "b-2M": [["-b", "2M", "{T}"]],
    "B-0": [["-B", "0", "{T}"]], "io-threads-bad": [["--io-threads=x", "{T}"]],
    "dedupe-options-bad": [["--dedupe-options=bogus", "{T}"]],
    "stats-json": [["--stats", "--json", "--hashfile={H}"]],
    "L-missing": [["-L", "--hashfile={H}"]], "R-missing": [["-R", "{T}/a1", "--hashfile={H}"]],
    "prune-missing": [["--prune-block-hashes", "--hashfile={H}"]],
    "history-missing": [["--history", "--hashfile={H}"]], "json-missing": [["--json", "--hashfile={H}"]],
    "m-bad": [["-m", "1x", "{T}"]], "progress-bad": [["--progress=foo", "{T}"]],
    "R-no-hashfile": [["-R", "{T}/a1"]], "L-with-roots": [["-L", "--hashfile={H}", "{T}"]],
    "stdin-and-roots": [(["-", "{T}"], "{T}/a1\n")],
    # scans
    "scan-flat": [["{T}"]], "scan-r": [["-r", "{T}"]], "rd": [["-rd", "{T}"]],
    "rdq": [["-rdq", "{T}"]], "rdv": [["-rdv", "{T}"]],
    "r-partial": [["-r", "--dedupe-options=partial", "{T}"]],
    "rd-partial": [["-rd", "--dedupe-options=partial", "{T}"]],
    "rd-skip-zeroes": [["-rd", "--skip-zeroes", "{T}"]], "rd-b4k": [["-rd", "-b", "4k", "{T}"]],
    "rd-nosame": [["-rd", "--dedupe-options=nosame", "{T}"]],
    "rd-whole": [["-rd", "--dedupe-options=only_whole_files", "{T}"]],
    "rd-exclude": [["-rd", "--exclude=b*", "{T}"]],
    "rd-size-bounds": [["-rd", "-m", "300k", "--max-filesize=2M", "{T}"]],
    "r-missing-root": [["-r", "{M}"]], "r-one-missing": [["-rd", "{T}", "{M}"]],
    "stdin-d": [(["-d", "-"], "{T}/a1\n{T}/a2\n{T}/b1\n{T}/b2\n{T}/c\n")],
    "files-d": [["-d", "{T}/a1", "{T}/a2"]], "debug": [["-rd", "--debug", "{T}"]],
    "progress-json": [["-rd", "--progress=json", "{T}"]],
    "two-roots": [["-rd", "{T}", "{T2}"]],
    # hashfile sequences
    "seq-main": [
        ["-rd", "--hashfile={H}", "{T}"], ["-rd", "--hashfile={H}", "{T}"],
        ["-L", "--hashfile={H}"], ["-L", "-v", "--hashfile={H}"],
        ["--stats", "--hashfile={H}"], ["--json", "--hashfile={H}"],
        ["--history", "--hashfile={H}"], ["--hashfile={H}"],
        ["-R", "{T}/a1", "--hashfile={H}"], ["-R", "{T}/nonexistent", "--hashfile={H}"],
        (["-R", "-", "--hashfile={H}"], "{T}/a2\n{T}/sub/a3\n"),
        ["-R", "--hashfile={H}"],
        ["-L", "--hashfile={H}"], ["--prune-block-hashes", "--hashfile={H}"],
        ["--stats", "--hashfile={H}"]],
    "seq-no-d-replay": [
        ["-r", "--hashfile={H}", "{T}"], ["--hashfile={H}"], ["--hashfile={H}", "-q"],
        ["-rd", "--dedupe-options=partial", "--hashfile={H}", "{T}"],
        ["--stats", "--hashfile={H}"], ["--prune-block-hashes", "--hashfile={H}"],
        ["--stats", "--hashfile={H}"], ["--json", "--hashfile={H}"]],
    "seq-missing-roots": [
        ["-rd", "--hashfile={H}", "{T}", "{T2}"], ("sh", "rm -rf {T2}"),
        ["--hashfile={H}"], ["--history", "--hashfile={H}"], ("sh", "rm -rf {T}"),
        ["--hashfile={H}"], ["-L", "--hashfile={H}"]],
    "seq-stored-settings": [
        ["-r", "--exclude=*.tmp", "--skip-zeroes", "-b", "64k", "-m", "2k",
         "--dedupe-options=nosame", "--hashfile={H}", "{T}"],
        ["--hashfile={H}"], ["--hashfile={H}", "--exclude=b*", "-v"],
        ["--stats", "--hashfile={H}"], ["--json", "--hashfile={H}"]],
    "seq-change": [
        ["-rdq", "--hashfile={H}", "{T}"],
        ("sh", "head -c 70000 {T}/c >> {T}/a1; touch -d @1700000500 {T}/a1; rm {T}/b3"),
        ["-rdq", "--hashfile={H}", "{T}"], ["--history", "--hashfile={H}"],
        ["--json", "--hashfile={H}"], ["-L", "--hashfile={H}"]],
    "seq-batches": [["-rd", "-B", "2", "--hashfile={H}", "{T}"],
                    ["--history", "--hashfile={H}"], ["--json", "--hashfile={H}"]],
    "seq-two-hashfiles": [["-r", "--hashfile={H}", "{T}"],
                          ["-L", "--hashfile={H}", "--hashfile={H2}"],
                          ["-r", "--hashfile={H2}", "--hashfile={H}", "{T2}"],
                          ["-L", "--hashfile={H}"]],
    "seq-stdin-store": [(["-d", "--hashfile={H}", "-"], "{T}/a1\n{T}/a2\n{T}/b1\n{T}/b2\n"),
                        ["--hashfile={H}"], ["-L", "--hashfile={H}"]],
    "seq-inmem-flag": [["-rd", "--hashfile=:memory:", "{T}"]],
    "seq-ctl-names": [["-rd", "--hashfile={H}", "{T}"], ["-L", "--hashfile={H}"],
                      ["-R", "{T}/ctl\x1bname", "--hashfile={H}"], ["--stats", "--hashfile={H}"]],
    "seq-relative-R": [["-r", "--hashfile=h.db", "t"], ["-R", "t/b1", "--hashfile=h.db"],
                       ["-L", "--hashfile=h.db"], ["--hashfile=h.db"]],
    "seq-partial-then-full": [["-rd", "--dedupe-options=partial", "--hashfile={H}", "{T}"],
                              ["-rd", "--dedupe-options=partial", "--hashfile={H}", "{T}"],
                              ["-rd", "--hashfile={H}", "{T}"], ["--history", "--hashfile={H}"]],
    "seq-mode-conflicts": [["-r", "--hashfile={H}", "{T}"], ["-L", "--stats", "--hashfile={H}"],
                           ["--history", "--json", "--hashfile={H}"], ["-R", "{T}/a1", "-L", "--hashfile={H}"]],
}

if args.list:
    print("\n".join(CASES))
    sys.exit(0)
A = build_ref(args.base[len("build:"):]) if args.base.startswith("build:") else os.path.abspath(args.base)
B = os.path.abspath(args.new)
os.makedirs(scratch, exist_ok=True)
if subprocess.run(["stat", "-f", "-c", "%T", scratch], capture_output=True, text=True).stdout.strip() == "tmpfs":
    sys.exit(f"ab-compare: {scratch} is tmpfs; set DUPEREMOVE_TEST_DIR to a btrfs/xfs dir")
only = args.cases
unknown = [c for c in only if c not in CASES]
if unknown:
    sys.exit(f"ab-compare: unknown case(s) {' '.join(unknown)}; --list shows them")
steps_total = same = noisy_same = differ = 0
report = []
def triple(name):
    P = paths(name)
    try:
        return run_case(A, CASES[name], P), run_case(B, CASES[name], P), run_case(A, CASES[name], P)
    finally:
        shutil.rmtree(P["BASE"], ignore_errors=True)


from concurrent.futures import ThreadPoolExecutor  # noqa: E402
names = [n for n in CASES if not only or n in only]
with ThreadPoolExecutor(max_workers=8) as pool:
    results = dict(zip(names, pool.map(triple, names)))
for name in names:
    ra, rb, ra2 = results[name]
    for i, (x, y, x2) in enumerate(zip(ra, rb, ra2)):
        steps_total += 1
        if x == y:
            same += 1
        elif x != x2 and sortedlines(x) == sortedlines(y):
            noisy_same += 1
            report.append(f"NOISY-ORDER {name}[{i}] {x[0]}")
        else:
            differ += 1
            report.append(f"DIFF {name}[{i}] {x[0]} (A vs A' {'same' if x == x2 else 'differs'})")
            for k, label in ((1, "exit"), (2, "stdout"), (3, "stderr"), (4, "dump")):
                if x[k] != y[k]:
                    d = difflib.unified_diff(str(x[k]).splitlines(), str(y[k]).splitlines(), "A", "B", lineterm="", n=1)
                    report.append(f"  {label}:\n" + "\n".join(list(d)[:40]))
                    d = difflib.unified_diff(sorted(str(x[k]).splitlines()), sorted(str(y[k]).splitlines()), "A-sorted", "B-sorted", lineterm="", n=0)
                    report.append("  sorted:\n" + "\n".join(list(d)[:30]))
                    if x[k] != x2[k]:
                        d = difflib.unified_diff(str(x[k]).splitlines(), str(x2[k]).splitlines(), "A", "A'", lineterm="", n=1)
                        report.append("  A vs A':\n" + "\n".join(list(d)[:20]))
shutil.rmtree(ROOT, ignore_errors=True)
print(f"ab-compare: A={A} B={B}\ncases {len(only) or len(CASES)} steps {steps_total} identical {same} "
      f"order-only-noise {noisy_same} differ {differ}")
print("\n".join(report))
sys.exit(1 if differ else 0)
