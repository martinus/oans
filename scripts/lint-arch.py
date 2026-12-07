#!/usr/bin/env python3
"""Check src/ against the layer map in scripts/layers.txt, as a ratchet.

Every module (src/x.c, or a header-only src/x.h) sits in one layer, and a
layer may use only the layers layers.txt lets it. Checked here:

  include  `#include "y.h"` in src/x.{c,h} is an edge x -> y.
  link     `nm` on the built objects: an undefined symbol in x.o that y.o
           defines is an edge x -> y. This is the graph that does not lie: a
           macro hides a call from the include graph (memstats -> filerec
           goes through a show_allocs_*() macro), the linker sees it.
  cycle    strongly connected components (Tarjan) of either graph.
  symbol   undefined symbols per object that only some layers may reference:
           sqlite3_* (hashfile only), getenv/secure_getenv (test_hooks.c's
           test_hooks_load() and cli.c's cli_parse() only), stdio output
           (base only).
  options  `options.` reads in src/ outside the front layer, per file.
  statics  mutable globals (nm types b, d, B, D) per object, counted by name.

The violations that exist today are listed in scripts/arch-violations.txt
(include .. options) and scripts/statics.allow (statics). A new one fails, and
so does a listed one that no longer occurs, so the lists can only shrink.
`--update` rewrites both from the current tree for an intended change.

scripts/arch-accepted.txt holds the violations that are no debt, each with its
reason as a comment on its line (a vendored header pair that includes itself
by design). They are checked like listed ones, a stale one fails too, but
`--update` never writes them, so arch-violations.txt is debt only and can
reach zero lines.

Needs a fresh build (`make`); `make lint-arch` builds first. The ratchet is
taken from the default build (TEST_HOOKS=1, -O2, FORTIFY), and holds under
both gcc and clang: see `normalise_static()` and STDIO below for the
differences that had to be smoothed over. Any other build, as the Makefile's
.build-flags-stamp records, is skipped with a message, or fails under
LINT_ARCH_REQUIRED=1 (CI, verify.sh).
"""

import argparse
import os
import re
import subprocess
import sys
from collections import Counter, defaultdict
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

# (group, matcher on the normalised name, layers or modules allowed, counted,
# advice). A counted group's count is the number of distinct symbols, which is
# the same under gcc and clang for these two.
BOUNDARY = (
    ("sqlite3_*", lambda s: s.startswith("sqlite3_"), {"hashfile"}, True,
     "only the hashfile layer talks to SQLite: add a dbfile function and "
     "call that"),
    # test_hooks.c is test_hooks_load()'s getenv(), cli.c cli_parse()'s
    # (NO_COLOR and the two always-on DUPEREMOVE_* into struct options).
    ("getenv", lambda s: s in ("getenv", "secure_getenv"),
     {"test_hooks", "cli"}, True, "no new environment reads: a DUPEREMOVE_* "
     "hook goes in OANS_TEST_HOOK_LIST (test_hooks.h), configuration is "
     "read in cli_parse() (cli.c) and passed down"),
    ("stdio", lambda s: s in STDIO, {"base"}, False,
     "print through log.h's macros (eprintf, vprintf, qprintf, dprintf) "
     "or a base-layer function instead"),
)
COUNTED_GROUPS = {g for g, _m, _a, counted, _t in BOUNDARY if counted}

# Defined global symbols (nm -P types), and the mutable-data types. No `C`:
# common symbols need -fcommon, which neither compiler defaults to any more.
# A `d`/`D` in .data.rel.ro is not mutable; see relro_symbols().
DEFINED = set("ABCDGIRSTVW")
UNDEFINED = set("Uvw")
MUTABLE = set("bdBD")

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
# Mutable globals per object, `<object> <name> <count>`: nm types b, d, B, D
# (scripts/lint-arch.py). A name not listed here fails the build, and so does a
# listed one that is gone. Function-local statics count under their own name,
# once per variable: two `static char buf[]` in one object are `buf 2`, each
# util.h human_size() expansion is one more `_hs`. A count may only go down.
# After a deliberate change, regenerate with `scripts/lint-arch.py --update`.
"""


class Fatal(Exception):
    """The tree cannot be checked at all (bad layer map, stale build)."""


class Skip(Exception):
    """Not the default build: nothing to compare. A failure under
    LINT_ARCH_REQUIRED=1, which CI sets, so a skip can never pass it."""


def joined(errors, shown=10):
    """The first few errors: a wrong file format is wrong on every line."""
    more = len(errors) - shown
    return "\n".join(errors[:shown] + ([f"... and {more} more"]
                                       if more > 0 else []))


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
        raise Fatal(joined(errors))
    return layer_of, uses, excluded


def strip_comments(src, keep_strings=False):
    """Blank out comments and string/char literals, keeping line structure.

    With keep_strings, literals stay (an #include's "x.h" is one); they are
    still matched, so a "/*" inside one starts no comment.
    """
    def blank(m):
        if keep_strings and m.group(0)[0] in "\"'":
            return m.group(0)
        return re.sub(r"[^\n]", " ", m.group(0))
    return re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|'
                  r"'(?:\\.|[^'\\\n])*'", blank, src, flags=re.S)


def dependencies(c):
    """The files src/x.o was built from: x.c, plus what -MMD wrote in x.d.

    Its paths are relative to where the compiler ran: the top directory under
    make, src/ itself in the self-test's fixture. A dependency that no longer
    exists is skipped (make's -MP rule treats it the same way).
    """
    deps = [c]
    d = c.with_suffix(".d")
    if not d.exists():
        return deps
    rule = d.read_text().replace("\\\n", " ").split("\n", 1)[0]
    for name in rule.partition(":")[2].split():
        for base in (c.parent.parent, c.parent):
            p = base / name
            if p.exists():
                deps.append(p)
                break
    return deps


def relro_symbols(objs):
    """{(object path, symbol)} for data in .data.rel.ro.

    A `static const char *const t[]` is read-only, but its pointers need
    relocating in a position-independent object, so the compiler puts it in
    .data.rel.ro and nm calls it `d`, exactly like writable data. Whether it
    lands there or in .rodata (`r`) depends on whether the compiler defaults
    to PIE: Ubuntu's gcc does, Fedora's does not. nm cannot tell the two
    sections apart; objdump -t names the section.
    """
    objdump = os.environ.get("OBJDUMP", "objdump")
    out = subprocess.run([objdump, "-t"] + [str(o) for o in objs],
                         capture_output=True, text=True, check=True).stdout
    relro = set()
    path = None
    for line in out.splitlines():
        m = re.match(r"^(\S+):\s+file format", line)
        if m:
            path = m.group(1)
            continue
        # <value> <7 flag columns> <section>\t<size> <name>
        m = re.match(r"^[0-9a-f]+ .{7} (\S+)\s+[0-9a-f]+\s+(\S+)$", line)
        if m and m.group(1).startswith(".data.rel.ro"):
            relro.add((path, m.group(2)))
    return relro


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
    the compiler's. Repeats stay distinct symbols, so counting the symbols per
    normalised name gives the same count under both.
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
            raise Fatal(joined(errors))

        # The Makefile's .build-flags-stamp: line 2 says "default", or which
        # knobs made this build another one. Another build links different
        # symbols (TEST_HOOKS=0 has no getenv, -O0 keeps more statics), so
        # the ratchet would report changes that are not real.
        stamp = src.parent / ".build-flags-stamp"
        if stamp.exists():
            lines = stamp.read_text().splitlines()
            kind = lines[1] if len(lines) > 1 else "unknown"
            if kind != "default":
                raise Skip(f"skipped: objects not built with the default "
                           f"flags (set: {kind}); the ratchet is taken from "
                           f"a plain `make`")

        cfiles = [p for p in files if p.suffix == ".c"]
        stale = []
        for c in cfiles:
            o = c.with_suffix(".o")
            if not o.exists():
                stale.append(f"{o.name} is missing")
                continue
            newer = [d for d in dependencies(c)
                     if d.stat().st_mtime_ns > o.stat().st_mtime_ns]
            if newer:
                stale.append(f"{o.name} is older than {newer[0].name}")
        if stale:
            raise Fatal("the objects are not built from these sources ("
                        + ", ".join(stale) + "): run make first")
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
            for h in INCLUDE_RE.findall(strip_comments(text, keep_strings=True)):
                if h in local and h[:-2] != p.stem:
                    self.include[p.stem][h[:-2]].add(f"{p.name} includes {h}")
            n = len(OPTIONS_RE.findall(strip_comments(text)))
            if n and self.layer_of[p.stem] != "front":
                self.options[p.stem] = self.options.get(p.stem, 0) + n

    def _read_objects(self):
        defined_by = {}
        undefined = {}
        self.statics = defaultdict(Counter)
        objs = [self.src / f"{o}.o" for o in self.objects]
        syms = nm_symbols(objs)
        relro = relro_symbols(objs)
        for o in self.objects:
            undefined[o] = set()
            for typ, name in syms[str(self.src / f"{o}.o")]:
                if typ in UNDEFINED:
                    undefined[o].add(name)
                elif typ in DEFINED:
                    defined_by.setdefault(name, o)
                if typ in MUTABLE and (str(self.src / f"{o}.o"),
                                       name) not in relro:
                    self.statics[o][normalise_static(name)] += 1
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
                if layer in allowed or o in allowed:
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

    def static_counts(self):
        """{"<object> <name>": count}."""
        return {f"{o} {n}": c for o in self.objects
                for n, c in self.statics[o].items()}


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

def read_violations(path, reasons=False):
    """{key: count or None} from arch-violations.txt.

    With reasons (arch-accepted.txt), each line must carry a `# why` comment:
    an exception nobody can explain is debt.
    """
    listed, errors = {}, []
    if not path.exists():
        return listed
    for n, raw in enumerate(path.read_text().splitlines(), 1):
        line, _, why = raw.partition("#")
        line = line.strip()
        if not line:
            continue
        if reasons and not why.strip():
            errors.append(f"{path.name}:{n}: `{line}` needs its reason as a "
                          f"`# ...` comment on the same line")
            continue
        parts = line.split()
        if parts[0] not in KINDS:
            errors.append(f"{path.name}:{n}: unknown kind in `{line}`")
            continue
        # Without its count a counted line would ratchet nothing.
        counted = (parts[0] == "options" or
                   (parts[0] == "symbol" and len(parts) >= 3
                    and parts[2] in COUNTED_GROUPS))
        count = None
        if counted:
            if len(parts) < 3 or not parts[-1].isdigit():
                errors.append(f"{path.name}:{n}: `{line}` needs its count "
                              f"at the end (scripts/lint-arch.py --update "
                              f"writes it)")
                continue
            count = int(parts[-1])
            parts = parts[:-1]
        listed[" ".join(parts)] = count
    if errors:
        raise Fatal(joined(errors))
    return listed


def read_statics(path):
    """{"<object> <name>": count} from statics.allow."""
    listed, errors = {}, []
    if not path.exists():
        return listed
    for n, raw in enumerate(path.read_text().splitlines(), 1):
        parts = raw.split("#", 1)[0].split()
        if not parts:
            continue
        if len(parts) != 3 or not parts[2].isdigit():
            errors.append(f"{path.name}:{n}: `{raw.strip()}` is not "
                          f"`<object> <name> <count>`")
            continue
        listed[f"{parts[0]} {parts[1]}"] = int(parts[2])
    if errors:
        raise Fatal(joined(errors))
    return listed


def format_violation(key, count):
    return key if count is None else f"{key} {count}"


def read_listed(vpath, apath):
    """{key: (count or None, the file listing it)}: debt and accepted."""
    listed = {k: (c, vpath) for k, c in read_violations(vpath).items()}
    both = []
    for k, c in read_violations(apath, reasons=True).items():
        if k in listed:
            both.append(f"`{k}` is in {vpath.name} and in {apath.name}: "
                        f"delete it from {vpath.name}")
        listed[k] = (c, apath)
    if both:
        raise Fatal(joined(both))
    return listed


def check(tree, vpath, spath, apath):
    """Every problem, as a message telling what to do."""
    problems = []
    current = tree.violations()
    listed = read_listed(vpath, apath)
    for key, (count, message) in sorted(current.items()):
        if key not in listed:
            problems.append(f"{message}\n    (not in {vpath.name}: "
                            f"`{format_violation(key, count)}`)")
            continue
        was, where = listed[key]
        if count is None or was is None or count == was:
            continue
        if count > was:
            problems.append(f"{message}\n    (`{format_violation(key, count)}"
                            f"`, but {where.name} allows {was})")
        else:
            problems.append(f"improved: `{key}` is down to {count}: lower it "
                            f"to {count} in {where.name}")
    for key in sorted(set(listed) - set(current)):
        was, where = listed[key]
        problems.append(f"fixed: delete this line from {where.name}: "
                        f"`{format_violation(key, was)}`")

    statics = tree.static_counts()
    allowed = read_statics(spath)
    advice = "make it a parameter, a struct field or const"
    for key, count in sorted(statics.items()):
        obj, name = key.split()
        was = allowed.get(key)
        if was is None:
            problems.append(f"new mutable global `{name}` in {obj}.o: "
                            f"{advice}; if intended, add `{key} {count}` to "
                            f"{spath.name}")
        elif count > was:
            problems.append(f"{count - was} more mutable global(s) named "
                            f"`{name}` in {obj}.o ({count}, {spath.name} "
                            f"allows {was}): {advice}")
        elif count < was:
            problems.append(f"improved: `{key}` is down to {count}: lower it "
                            f"to {count} in {spath.name}")
    for key in sorted(set(allowed) - set(statics)):
        problems.append(f"fixed: delete this line from {spath.name}: "
                        f"`{key} {allowed[key]}`")
    return problems


def line_comments(path, key_words):
    """{key: "\t# why"} for each line of `path` that has a trailing comment,
    the key being its first `key_words` words, so --update keeps the reason
    a line was given when only its count changed."""
    out = {}
    if path.exists():
        for raw in path.read_text().splitlines():
            line, sep, why = raw.partition("#")
            words = line.split()
            if sep and words and why.strip():
                out[" ".join(words[:key_words(words)])] = f"\t# {why.strip()}"
    return out


def update(tree, vpath, spath, apath):
    accepted = read_violations(apath, reasons=True)
    vwhy = line_comments(vpath, lambda w: len(w) - (w[-1].isdigit() and
                                                     w[0] in ("options",
                                                              "symbol")))
    lines = sorted(format_violation(k, c) + vwhy.get(k, "")
                   for k, (c, _m) in tree.violations().items()
                   if k not in accepted)
    vpath.write_text(VIOLATIONS_HEADER + "".join(l + "\n" for l in lines))
    swhy = line_comments(spath, lambda w: 2)
    statics = sorted(f"{k} {c}{swhy.get(k, '')}"
                     for k, c in tree.static_counts().items())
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
        print(f"{o}.o: {sum(tree.statics[o].values())} mutable globals")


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
    ap.add_argument("--accepted", type=Path,
                    default=HERE / "arch-accepted.txt")
    ap.add_argument("--min-seen", type=int, default=MIN_SEEN,
                    help=argparse.SUPPRESS)  # the self-test's tiny tree
    args = ap.parse_args(argv)

    try:
        tree = Tree(args.src, args.layers, args.min_seen)
        if args.verbose:
            report(tree)
        if args.update:
            update(tree, args.violations, args.statics, args.accepted)
            return 0
        problems = check(tree, args.violations, args.statics, args.accepted)
    except Fatal as e:
        print(f"lint-arch: {e}", file=sys.stderr)
        return 1
    except Skip as e:
        required = os.environ.get("LINT_ARCH_REQUIRED", "") not in ("", "0")
        if required or args.update:
            print(f"lint-arch: {e}, and "
                  + ("LINT_ARCH_REQUIRED is set" if required else
                     "--update writes the ratchet from it only")
                  + ": failing", file=sys.stderr)
            return 1
        print(f"lint-arch: {e}")
        return 0

    if problems:
        for p in problems:
            print(f"lint-arch: {p}", file=sys.stderr)
        print(f"\nlint-arch: {len(problems)} problem(s). The layer map is "
              f"scripts/layers.txt; .claude/rules/architecture.md says how to "
              f"fix each kind.", file=sys.stderr)
        return 1
    listed = len(read_violations(args.violations))
    accepted = len(read_violations(args.accepted, reasons=True))
    print(f"lint-arch: {len(tree.modules)} modules, {len(tree.objects)} "
          f"objects; {listed} listed violations, {accepted} accepted, and "
          f"{sum(read_statics(args.statics).values())} globals, nothing new")
    return 0


if __name__ == "__main__":
    sys.exit(main())
