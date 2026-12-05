#!/usr/bin/env python3
"""Check src/ against the layer map in scripts/layers.txt, as a ratchet.

Every module (src/x.c, or a header-only src/x.h) sits in one layer, and a
layer may use only the layers layers.txt lets it. Checked here:

  include  `#include "y.h"` in src/x.{c,h} is an edge x -> y.
  link     `nm` on the built objects: an undefined symbol in x.o that y.o
           defines is an edge x -> y. This is the graph that does not lie: a
           macro hides a call from the include graph (util -> progress goes
           through eprintf() in debug.h), the linker sees it.
  cycle    strongly connected components (Tarjan) of either graph.
  symbol   undefined symbols per object that only some layers may reference:
           sqlite3_* (hashfile only), getenv/secure_getenv (nobody yet),
           stdio output (base only).
  options  `options.` reads in src/ outside the front layer, per file.
  statics  mutable globals (nm types b, d, B, D) per object, by name.

The violations that exist today are listed in scripts/arch-violations.txt
(include .. options) and scripts/statics.allow (statics). A new one fails, and
so does a listed one that no longer occurs, so the lists can only shrink.
`--update` rewrites both from the current tree for an intended change.

Needs a fresh build (`make`); `make lint-arch` builds first. The ratchet is
taken from the default build (TEST_HOOKS=1, -O2, FORTIFY), and holds under
both gcc and clang: see `normalise_static()` and STDIO below for the
differences that had to be smoothed over.
"""

import argparse
import os
import re
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent

# Fewer than this many modules or objects means the lint is looking at the
# wrong directory, or at a half-built tree, and would pass by checking nothing.
MIN_SEEN = 20

# Output calls, after normalise_stdio(). gcc rewrites printf("x\n") into puts,
# printf("%c") into putchar, fprintf(f, "lit") into fwrite or fputc; clang's
# FORTIFY wrappers route printf through __vprintf_chk. So the *names* differ per
# compiler and only "uses stdio at all" is stable: stdio lines carry no count.
STDIO = {"printf", "vprintf", "fprintf", "vfprintf", "dprintf", "vdprintf",
         "puts", "fputs", "putchar", "putc", "fputc", "fwrite", "perror"}

# (group, matcher on the normalised name, layers allowed, counted, advice).
# A counted group's count is the number of distinct symbols, which is the same
# under gcc and clang for these two.
BOUNDARY = (
    ("sqlite3_*", lambda s: s.startswith("sqlite3_"), {"hashfile"}, True,
     "only the hashfile layer talks to SQLite: add a dbfile function and "
     "call that"),
    ("getenv", lambda s: s in ("getenv", "secure_getenv"), set(), True,
     "no new environment reads: a DUPEREMOVE_* hook goes through "
     "test_hook_env(), configuration through options"),
    ("stdio", lambda s: s in STDIO, {"base"}, False,
     "print through debug.h's macros (eprintf, vprintf, qprintf, dprintf) "
     "or a base-layer function instead"),
)

# Defined global symbols (nm -P types), and the mutable-data types.
DEFINED = set("ABCDGIRSTVW")
UNDEFINED = set("Uvw")
MUTABLE = set("bdBDC")

OPTIONS_RE = re.compile(r"\boptions\.")
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)

KINDS = ("include", "link", "cycle", "symbol", "options")

VIOLATIONS_HEADER = """\
# Architecture violations that exist today (scripts/lint-arch.py).
# A violation not listed here fails the build, and so does a line here that no
# longer occurs: this list only shrinks. A count may only go down, and the lint
# says when to lower it. After a deliberate change, regenerate with
# `scripts/lint-arch.py --update` and review the diff.
"""

STATICS_HEADER = """\
# Mutable globals per object, `<object> <name>`: nm types b, d, B, D
# (scripts/lint-arch.py). A name not listed here fails the build, and so does a
# listed one that is gone. Function-local statics count, under their own name.
# After a deliberate change, regenerate with `scripts/lint-arch.py --update`.
"""


class Fatal(Exception):
    """The tree cannot be checked at all (bad layer map, stale build)."""


# --- inputs -----------------------------------------------------------------

def parse_layers(path):
    """Return (module -> layer, layer -> set of layers it may use, excluded)."""
    layer_of, uses, excluded = {}, {}, set()
    current = None
    errors = []
    for n, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        where = f"{path}:{n}"
        if line.startswith("layer "):
            current = line.split(None, 1)[1].strip()
            if current in uses:
                errors.append(f"{where}: layer {current} defined twice")
            uses[current] = set()
        elif line.startswith("exclude:"):
            excluded.update(line.split(":", 1)[1].split())
        elif line.startswith(("modules:", "uses:")):
            if current is None:
                errors.append(f"{where}: `{line}` outside a layer")
                continue
            key, rest = line.split(":", 1)
            for name in rest.split():
                if key == "uses":
                    uses[current].add(name)
                elif name in layer_of:
                    errors.append(f"{where}: {name} is in layer "
                                  f"{layer_of[name]} already")
                else:
                    layer_of[name] = current
        else:
            errors.append(f"{where}: cannot parse `{line}`")
    for layer, used in uses.items():
        for u in sorted(used - set(uses)):
            errors.append(f"{path}: layer {layer} uses unknown layer {u}")
    if errors:
        raise Fatal("\n".join(errors))
    return layer_of, uses, excluded


def strip_comments(src):
    """Blank out comments and string/char literals, keeping line structure."""
    def blank(m):
        return re.sub(r"[^\n]", " ", m.group(0))
    return re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|'
                  r"'(?:\\.|[^'\\\n])*'", blank, src, flags=re.S)


def nm_symbols(objs):
    """{object path: [(type, name)]}, POSIX format, one nm run for all."""
    nm = os.environ.get("NM", "nm")
    out = subprocess.run([nm, "-P", "-A"] + [str(o) for o in objs],
                         capture_output=True, text=True, check=True).stdout
    syms = {str(o): [] for o in objs}
    for line in out.splitlines():
        path, _, rest = line.partition(": ")
        parts = rest.split()
        # .L* are the assembler's local labels (gcc's section anchors
        # .LANCHOR1 on s390x), no variable of ours.
        if path in syms and len(parts) >= 2 and not parts[0].startswith(".L"):
            syms[path].append((parts[1], parts[0]))
    return syms


def normalise_static(name):
    """The variable's own name, the same under gcc and clang.

    gcc names a function-local static `buf.0` and numbers repeats (`_hs.4`,
    `_hs.5`, one per expansion of util.h's human_size()); clang names it
    `prefetch_range.buf` and `print_detail_line._hs.62`. C identifiers have no
    dot, so everything up to the last dot after dropping numeric suffixes is
    the compiler's.
    """
    return re.sub(r"(\.\d+)+$", "", name).rsplit(".", 1)[-1]


def normalise_stdio(name):
    """`__printf_chk` -> `printf`, `fputs_unlocked` -> `fputs`."""
    name = re.sub(r"^__", "", name)
    name = re.sub(r"_chk$", "", name)
    return re.sub(r"_unlocked$", "", name)


# --- the model ----------------------------------------------------------------

class Tree:
    def __init__(self, src, layers_path, min_seen):
        self.src = src
        self.layer_of, self.uses, excluded = parse_layers(layers_path)
        files = sorted(p for p in src.iterdir()
                       if p.suffix in (".c", ".h") and p.stem not in excluded)
        self.files = files
        self.modules = sorted({p.stem for p in files})

        # BOUNDARY and the options check name these layers.
        errors = [f"{layers_path.name} has no layer {name}, which "
                  f"lint-arch.py's checks name" for name in
                  ("base", "hashfile", "front") if name not in self.uses]
        for m in self.modules:
            if m not in self.layer_of:
                errors.append(f"src/{m} is in no layer: add it to a layer in "
                              f"{layers_path.name}")
        for m in sorted(set(self.layer_of) - set(self.modules)):
            errors.append(f"{layers_path.name} lists {m}, which has no "
                          f"src/{m}.c or src/{m}.h: delete it there")
        if errors:
            raise Fatal("\n".join(errors))

        cfiles = [p for p in files if p.suffix == ".c"]
        stale = []
        for c in cfiles:
            o = c.with_suffix(".o")
            if not o.exists():
                stale.append(f"{o.name} is missing")
            elif o.stat().st_mtime < c.stat().st_mtime:
                stale.append(f"{o.name} is older than {c.name}")
        if stale:
            raise Fatal("the objects are not built from these sources ("
                        + ", ".join(stale) + "): run make first")
        # Without the test hooks there is less to link (no getenv), so the
        # ratchet would report fixes that are not real.
        stamp = src.parent / ".test-hooks-stamp"
        if stamp.exists() and stamp.read_text().strip() != "1":
            raise Fatal("the objects were built with TEST_HOOKS="
                        f"{stamp.read_text().strip()}; the ratchet is taken "
                        "from the default build: run make first")
        self.objects = sorted(c.stem for c in cfiles)

        if len(self.modules) < min_seen or len(self.objects) < min_seen:
            raise Fatal(f"saw {len(self.modules)} modules and "
                        f"{len(self.objects)} objects in {src}, expected at "
                        f"least {min_seen} of each: wrong directory, or not "
                        f"built?")

        self._read_sources()
        self._read_objects()

    def _read_sources(self):
        local = {m + ".h" for m in self.modules}
        self.include = defaultdict(lambda: defaultdict(set))
        self.options = {}
        for p in self.files:
            text = p.read_text()
            for h in INCLUDE_RE.findall(text):
                if h in local and h[:-2] != p.stem:
                    self.include[p.stem][h[:-2]].add(f"{p.name} includes {h}")
            n = len(OPTIONS_RE.findall(strip_comments(text)))
            if n and self.layer_of[p.stem] != "front":
                self.options[p.stem] = self.options.get(p.stem, 0) + n

    def _read_objects(self):
        defined_by = {}
        undefined = {}
        self.statics = defaultdict(set)
        syms = nm_symbols([self.src / f"{o}.o" for o in self.objects])
        for o in self.objects:
            undefined[o] = set()
            for typ, name in syms[str(self.src / f"{o}.o")]:
                if typ in UNDEFINED:
                    undefined[o].add(name)
                elif typ in DEFINED:
                    defined_by.setdefault(name, o)
                if typ in MUTABLE:
                    self.statics[o].add(normalise_static(name))
        self.undefined = undefined

        self.link = defaultdict(lambda: defaultdict(set))
        for o, names in undefined.items():
            for name in names:
                d = defined_by.get(name)  # None: libc, GLib, SQLite...
                if d is not None and d != o:
                    self.link[o][d].add(name)

    def allowed(self, a, b):
        la, lb = self.layer_of[a], self.layer_of[b]
        return la == lb or lb in self.uses[la]

    # --- what the ratchet compares ---------------------------------------

    def violations(self):
        """{line key: (count or None, message)}."""
        out = {}
        for kind, graph in (("include", self.include), ("link", self.link)):
            for a in sorted(graph):
                for b in sorted(graph[a]):
                    if self.allowed(a, b):
                        continue
                    ev = sorted(graph[a][b])
                    via = ", ".join(ev[:3]) + (", ..." if len(ev) > 3 else "")
                    out[f"{kind} {a} -> {b}"] = (None, (
                        f"new dependency {a} -> {b} ({kind}: {via}) breaks "
                        f"the layering: {self.layer_of[a]} may not use "
                        f"{self.layer_of[b]}. Remove it, or if intended, "
                        f"update scripts/layers.txt"))
            for scc in tarjan(self.modules, graph):
                members = " ".join(sorted(scc))
                out[f"cycle {kind}: {members}"] = (None, (
                    f"new {kind} cycle: {members}. Break it; if a listed cycle "
                    f"only changed shape on purpose, run "
                    f"scripts/lint-arch.py --update"))
        for o in self.objects:
            layer = self.layer_of[o]
            for group, match, allowed, counted, advice in BOUNDARY:
                if layer in allowed:
                    continue
                names = self.undefined[o]
                if group == "stdio":
                    names = {normalise_stdio(n) for n in names}
                hits = sorted(n for n in names if match(n))
                if not hits:
                    continue
                shown = ", ".join(hits[:4]) + (", ..." if len(hits) > 4
                                               else "")
                out[f"symbol {o} {group}"] = (
                    len(hits) if counted else None,
                    f"{o} references {group} ({shown}): {advice}")
        for m, n in sorted(self.options.items()):
            out[f"options {m}"] = (n, (
                f"{m} reads the global `options.` {n} times outside the "
                f"front layer: pass the value in as a parameter instead"))
        return out

    def static_lines(self):
        return {f"{o} {n}" for o in self.objects for n in self.statics[o]}


def tarjan(nodes, graph):
    """Strongly connected components with more than one member."""
    index, low, on_stack, stack, sccs = {}, {}, set(), [], []

    def visit(v):
        index[v] = low[v] = len(index)
        stack.append(v)
        on_stack.add(v)
        for w in sorted(graph.get(v, ())):
            if w not in index:
                visit(w)
                low[v] = min(low[v], low[w])
            elif w in on_stack:
                low[v] = min(low[v], index[w])
        if low[v] == index[v]:
            scc = []
            while True:
                w = stack.pop()
                on_stack.discard(w)
                scc.append(w)
                if w == v:
                    break
            if len(scc) > 1:
                sccs.append(scc)

    for v in nodes:
        if v not in index:
            visit(v)
    return sccs


# --- ratchet files --------------------------------------------------------------

def read_violations(path):
    """{key: count or None} from arch-violations.txt."""
    listed, errors = {}, []
    if not path.exists():
        return listed
    for n, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        count = None
        if parts[0] in ("symbol", "options") and parts[-1].isdigit():
            count = int(parts[-1])
            parts = parts[:-1]
        if parts[0] not in KINDS:
            errors.append(f"{path.name}:{n}: unknown kind in `{line}`")
            continue
        listed[" ".join(parts)] = count
    if errors:
        raise Fatal("\n".join(errors))
    return listed


def read_statics(path):
    if not path.exists():
        return set()
    lines = (raw.split("#", 1)[0].split() for raw in
             path.read_text().splitlines())
    return {" ".join(p) for p in lines if p}


def format_violation(key, count):
    return key if count is None else f"{key} {count}"


def check(tree, vpath, spath):
    """Every problem, as (sort key, message)."""
    problems = []
    current = tree.violations()
    listed = read_violations(vpath)
    for key, (count, message) in sorted(current.items()):
        if key not in listed:
            problems.append(f"{message}\n    (not in {vpath.name}: "
                            f"`{format_violation(key, count)}`)")
            continue
        was = listed[key]
        if count is None or was is None or count == was:
            continue
        if count > was:
            problems.append(f"{message}\n    (`{format_violation(key, count)}"
                            f"`, but {vpath.name} allows {was})")
        else:
            problems.append(f"improved: `{key}` is down to {count}: lower it "
                            f"to {count} in {vpath.name}")
    for key in sorted(set(listed) - set(current)):
        problems.append(f"fixed: delete this line from {vpath.name}: "
                        f"`{format_violation(key, listed[key])}`")

    statics = tree.static_lines()
    allowed = read_statics(spath)
    for line in sorted(statics - allowed):
        obj, name = line.split()
        problems.append(f"new mutable global `{name}` in {obj}.o: make it a "
                        f"parameter, a struct field or const; if intended, "
                        f"add `{line}` to {spath.name}")
    for line in sorted(allowed - statics):
        problems.append(f"fixed: delete this line from {spath.name}: "
                        f"`{line}`")
    return problems


def update(tree, vpath, spath):
    lines = sorted(format_violation(k, c)
                   for k, (c, _m) in tree.violations().items())
    vpath.write_text(VIOLATIONS_HEADER + "".join(l + "\n" for l in lines))
    statics = sorted(tree.static_lines())
    spath.write_text(STATICS_HEADER + "".join(l + "\n" for l in statics))
    print(f"lint-arch: wrote {len(lines)} violations to {vpath} and "
          f"{len(statics)} globals to {spath}")


def report(tree):
    for layer in tree.uses:
        mods = [m for m in tree.modules if tree.layer_of[m] == layer]
        print(f"layer {layer} (uses {' '.join(sorted(tree.uses[layer])) or '-'})"
              f": {' '.join(mods)}")
    for kind, graph in (("include", tree.include), ("link", tree.link)):
        edges = sum(len(v) for v in graph.values())
        print(f"{kind} graph: {edges} edges")
        for a in sorted(graph):
            for b in sorted(graph[a]):
                mark = "" if tree.allowed(a, b) else "   VIOLATION"
                print(f"  {a} -> {b}{mark}")
    for o in tree.objects:
        print(f"{o}.o: {len(tree.statics[o])} mutable globals")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--update", action="store_true",
                    help="rewrite the ratchet files from the current tree")
    ap.add_argument("--verbose", "-v", action="store_true",
                    help="print the layer map and both graphs")
    ap.add_argument("--src", type=Path, default=ROOT / "src")
    ap.add_argument("--layers", type=Path, default=HERE / "layers.txt")
    ap.add_argument("--violations", type=Path,
                    default=HERE / "arch-violations.txt")
    ap.add_argument("--statics", type=Path, default=HERE / "statics.allow")
    ap.add_argument("--min-seen", type=int, default=MIN_SEEN,
                    help=argparse.SUPPRESS)  # the self-test's tiny tree
    args = ap.parse_args(argv)

    try:
        tree = Tree(args.src, args.layers, args.min_seen)
        if args.verbose:
            report(tree)
        if args.update:
            update(tree, args.violations, args.statics)
            return 0
        problems = check(tree, args.violations, args.statics)
    except Fatal as e:
        print(f"lint-arch: {e}", file=sys.stderr)
        return 1

    if problems:
        for p in problems:
            print(f"lint-arch: {p}", file=sys.stderr)
        print(f"\nlint-arch: {len(problems)} problem(s). The layer map is "
              f"scripts/layers.txt; .claude/rules/architecture.md says how to "
              f"fix each kind.", file=sys.stderr)
        return 1
    listed = len(read_violations(args.violations))
    print(f"lint-arch: {len(tree.modules)} modules, {len(tree.objects)} "
          f"objects; {listed} listed violations and "
          f"{len(read_statics(args.statics))} globals, nothing new")
    return 0


if __name__ == "__main__":
    sys.exit(main())
