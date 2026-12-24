#!/usr/bin/env python3
"""What mutation testing means for oans in particular.

`--help` prints the shared manual from mutate_core.py first; this is the part
underneath it. The file mutated by default is `src/csum.c`, the suite is the C
unit binary `./test`, and make builds the lanes.

    scripts/mutate/mutate.py --bugs scripts/mutate/bugs/fiemap.txt
    make mutation-replay                                # every bug file, as CI does
    scripts/mutate/mutate.py --replace 'OLD CODE' 'NEW CODE'
    scripts/mutate/mutate.py --file src/glob.c --diff   # whatever is uncommitted
    scripts/mutate/mutate.py --file src/fiemap.c --lines 120-190

**Lanes build at `-O0`** (see MUTANT_CFLAGS), which is 3.7x faster per mutant
than the makefile's shipping flags and scores the same verdicts. Pass
`--make-arg CFLAGS=...` to override it.

**The target is any C file, and `--file` is how you say which.** oans is not a
single-header library, so unlike the other two projects that vendor this core
there is no one file that is obviously *the* code. The default is only a default;
a run without `--file` is almost always the wrong question.

**What this can and cannot see.** The suite it scores against is `make test` -
`tests/unit/main.c`, which `#include`s the other sources so that it can reach
their static functions, and the per-subject test files beside it. That is the whole of what a mutant is measured by here, and
what it leaves out is the end-to-end Python suite in `tests/`, which needs a
btrfs or XFS scratch directory and drives the `oans` binary rather than linking
its code. So a survivor means "nothing in the C unit tests noticed", which is a
narrower claim than the report's wording, and for anything the integration suite
is the real cover for - the dedupe phase, the scan pipeline, the progress block -
it is the wrong question to have asked. The pure functions are where this earns
its keep: fiemap arithmetic, the glob compiler, `sanitize_ctrl`, the checksum
state, the scan work queue.

A mutant costs one compile of `tests/unit/main.c` and one run of the suite, which is
about five seconds - the suite itself is four milliseconds, so this is a build
harness with a test run attached. There is no incremental build to be had: every
source is `#include`d into that one translation unit, so any mutant rebuilds all
of it. That is also why the `-fsyntax-only` pre-filter is worth having, at about
a tenth of the cost of the build it replaces.

`--make-arg` is how you ask a different question - whether a sanitizer build
catches what the plain one cannot. make remembers nothing between invocations,
so these ride on the build line itself and there is no configured state to get
out of step with them:

    scripts/mutate/mutate.py --file src/fiemap.c --make-arg=SANITIZE=address,undefined --make-arg=CC=clang
"""

import glob
import os
import re
import resource
import sys
import threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import mutate_core  # noqa: E402 - the path above is what makes it importable


#: A bug file's first line names the source it mutates: `# file: src/util.c`.
#: The alternative is deriving it from the file's *name*, which works until a
#: bug file is named after a theme rather than a source - `escape.txt` was, and
#: bought a special case in CI for it. A block that does not apply aborts the
#: run, so a wrong target here is loud rather than a wall of `compiler`.
BUG_FILE_TARGET = re.compile(r"^#\s*file:\s*(\S+)\s*$", re.M)


def bug_file_target(path):
    """The source a bug file mutates, or None if it does not say."""
    with open(path, encoding="utf-8") as f:
        m = BUG_FILE_TARGET.search(f.read())
    return m.group(1) if m else None


#: `# compiler-only: why`, among the comments above a block's fence.
COMPILER_ONLY = re.compile(r"^#\s*compiler-only:\s*\S")


def compiler_only_blocks(path):
    """The names of the blocks that say only the compiler is to refuse them.

    A block the compiler refuses never reached the suite, so it proves nothing
    about the tests. The core counts it as caught; `unmeant_compiler` does not,
    unless the block says so. Names as parse_bug_file reads them: the first
    line of the comment run above the fence."""
    names, name, meant, fenced = set(), None, False, False
    with open(path, encoding="utf-8") as f:
        for line in map(str.strip, f):
            if fenced:
                if line == ">>>":
                    name, meant, fenced = None, False, False
            elif line.split()[:1] == ["<<<"]:
                fenced = True
                if meant:
                    names.add(name)
            elif not line:
                name, meant = None, False
            elif line.startswith("#"):
                name = name or line.lstrip("#").strip()
                meant = meant or bool(COMPILER_ONLY.match(line))
    return names


#: What a lane compiles with, unless the caller says otherwise.
#:
#: A mutant is one compile of `tests/unit/main.c`, which `#include`s 23 sources
#: and 14 test files - some
#: 20,000 lines in a single translation unit, with no incremental build to be had
#: and nothing for ccache to hit, since every mutant is a preprocessed source
#: nothing has ever seen. That compile *is* the run. Measured on this tree,
#: interleaved: `-O2 -ggdb` plus release hardening is 5.6 s and `-O0` without
#: debug info is 1.3 s, while the suite itself goes only 0.24 s -> 0.30 s. So a
#: mutant costs 5.84 s by default and 1.60 s here - 3.7x, or a whole-file sweep
#: in 13 minutes instead of 49.
#:
#: Only `-Werror=strict-prototypes` can fail a lane's build: lanes pass
#: `WERROR=` (`OansMake.setup_args()`), so a mutant that only draws a warning
#: still reaches the suite and gets a verdict about the tests.
MUTANT_CFLAGS = ("-Wall -Wextra -Wno-unused-parameter -std=gnu11 "
                 "-Werror=strict-prototypes -MMD -O0")


class OansMake(mutate_core.MakeBackend):
    """make, told to compile for speed rather than for shipping.

    Only the default changes: `--make-arg CFLAGS=...` still wins, because make
    takes the last assignment on the command line and the caller's arguments
    come after this one. A `--make-arg SANITIZE=...` run is unaffected too - the
    makefile appends its own `-O1 -fsanitize=...` through `override CFLAGS +=`,
    which lands after this and therefore wins.
    """

    def setup_args(self, args):
        # WERROR= in every case: CI exports WERROR=1 and lanes copy the
        # environment, so a mutant leaving a variable, function or label unused
        # failed to build and scored `compiler` without the suite running (33
        # blocks, #416). A command-line variable beats the environment, and the
        # `-fsyntax-only` pre-filter's `make --dry-run` takes this same list.
        # `--make-arg WERROR=1` still wins: it comes later.
        supplied = ["WERROR="] + super().setup_args(args)
        if any(a.startswith("CFLAGS=") for a in supplied):
            return supplied
        # OPT and HARDENING too: the makefile appends `$(OPT) $(HARDENING)`
        # after CFLAGS through `override +=`, so CFLAGS alone ended up as
        # `-O0 ... -O2 -D_FORTIFY_SOURCE=2` and the last -O won.
        return ["CFLAGS=" + MUTANT_CFLAGS, "OPT=-O0", "HARDENING="] + supplied


def no_crash_reports():
    """Keep a crashing mutant from the desktop's crash handler.

    The core sets RLIMIT_CORE to 0, which stops a dump written to a file. A
    `core_pattern` that is a pipe (systemd-coredump, abrt) is still started for
    a limit of 0, once per crash: hundreds of journal entries and desktop
    notices in one afternoon of sweeps. The kernel starts no handler for a
    limit of exactly 1, and a file that small is not written either (core(5)).
    """
    _, hard = resource.getrlimit(resource.RLIMIT_CORE)
    limit = 1 if hard == resource.RLIM_INFINITY else min(1, hard)
    resource.setrlimit(resource.RLIMIT_CORE, (limit, hard))


# Every user of the core gets it: run() and replay.py call it by this name.
mutate_core.drop_core_dumps = no_crash_reports


#: A test that cannot run here prints one line saying so and returns green:
#: `[fiemap] skipping test_x: why` (`tests/unit/`) or `[skipped: why]`. Read as
#: the test's name where the line gives one, so a path in the reason does not
#: make every run's skip look new.
SKIP_LINE = re.compile(r"^\[[^\n]*?\bskip(?:ping|ped)\b[^\n]*$", re.M)
SKIP_NAME = re.compile(r"\bskipping (\w+)")


def skipped_tests(stdout):
    """{key: line} for every skip a suite run printed."""
    out = {}
    for line in SKIP_LINE.findall(stdout or ""):
        m = SKIP_NAME.search(line)
        out.setdefault(m.group(1) if m else line.strip(), line.strip())
    return out


class OansHarness(mutate_core.MinunitHarness):
    """minunit, plus which tests skipped in the run it last read.

    A skipped test returns green, so a mutant only it would catch reads
    `survived` when its fixture could not be built. Under a full replay's load
    `test_fiemap_map_outgrows_a_short_count` skipped 9% of its runs and
    fiemap.txt's "a retry recounts" block survived 3 of 3 replays (#385).
    `evaluate` below turns such a survivor into `error`.
    """

    def __init__(self):
        self.last = threading.local()   # each lane is a thread
        self.expected = {}              # what every baseline run skipped
        self.baseline_runs = None       # [skips] while the baseline runs

    def parse_output(self, proc):
        self.last.skips = skipped_tests(proc.stdout)
        if self.baseline_runs is not None:
            self.baseline_runs.append(self.last.skips)
        return super().parse_output(proc)

    def unexpected_skips(self):
        """{key: line} for the last run's skips the baseline did not have."""
        skips = getattr(self.last, "skips", {})
        return {k: v for k, v in skips.items() if k not in self.expected}


_core_baseline = mutate_core.baseline
_core_evaluate = mutate_core.evaluate
_core_syntax_command = mutate_core.Lane._syntax_command


def syntax_command(lane):
    """mutate_core's pre-filter command, without the makefile's -MP.

    The core drops -MD and -MMD and keeps -MP, which gcc 16 refuses alone
    ("you must specify either '-M' or '-MM'"): the filter failed for every
    mutant, and every bug block scored `compiler` while the run passed."""
    cmd = _core_syntax_command(lane)
    if cmd:
        cmd["argv"] = [a for a in cmd["argv"] if a != "-MP"]
    return cmd


def check_syntax_filter(lane, args):
    """Refuse a pre-filter that rejects the unmutated source: it would reject
    every mutant too, each a `compiler` nothing had tested."""
    if not (getattr(args, "quick_reject", False) and lane.syntax_cmd):
        return
    proc = lane.run_syntax_check(args.build_timeout)
    if proc is None or proc.returncode != 0:
        why = "it timed out" if proc is None else proc.stderr.strip()[-500:]
        raise RuntimeError("the -fsyntax-only pre-filter refuses the unmutated "
                           "%s: %s" % (lane.target, why))

#: Green runs a skip must repeat in to count as the environment's.
BASELINE_SKIP_RUNS = 3
#: Reruns of a survivor whose run skipped a test the baseline ran.
SKIP_RERUNS = 2


def baseline(lane, args, log):
    """mutate_core.baseline, remembering which tests skip in every green run.

    Those skip in every run here (no FIEMAP on tmpfs, a sanitizer that reports
    the read a test makes), so a survivor next to one is still a survivor. A
    skip must repeat in BASELINE_SKIP_RUNS runs: a fixture that was unlucky
    once would otherwise excuse every survivor its test guards. An extra run
    that times out or goes red fails the baseline, as the core's own do."""
    harness = lane.project.harness
    harness.expected, harness.baseline_runs = {}, []
    try:
        slowest = _core_baseline(lane, args, log)
        check_syntax_filter(lane, args)
        runs = harness.baseline_runs
        timeout = args.test_timeout or max(20, int(6 * slowest))
        while runs and runs[-1] and len(runs) < BASELINE_SKIP_RUNS:
            n = len(runs) + 1
            proc = lane.run_tests(timeout)
            if proc is None:
                raise RuntimeError("baseline run %d timed out" % n)
            failing = harness.parse_output(proc)    # appends to runs
            if failing:
                raise RuntimeError(
                    "baseline run %d failed (%s). The suite must be green and "
                    "deterministic before mutants mean anything."
                    % (n, ", ".join(harness.short_name(t) for t in failing)))
            log("baseline: run %d/%d green, rerun for its skips"
                % (n, BASELINE_SKIP_RUNS))
    finally:
        harness.baseline_runs = None
    harness.expected = {k: v for k, v in runs[0].items()
                        if all(k in r for r in runs)} if runs else {}
    for line in harness.expected.values():
        log("baseline: %s" % line)
    return slowest


#: Mutants `evaluate` scored `error` for a skip. The core's main() exits 0 on
#: `error`, so `exit_status` fails the run for these itself.
skipped_survivors = []

#: Bug blocks only the compiler refused and that do not say it is meant.
#: `exit_status` fails the run for these too.
unmeant_compiler = []


def note_compiler(name, verdict, meant):
    """Record a bug block that never reached the suite; True if it did not."""
    unmeant = verdict == "compiler" and name not in meant
    if unmeant:
        unmeant_compiler.append(name)
    return unmeant


def report_compiler():
    """Say which blocks only the compiler refused."""
    if unmeant_compiler:
        n = len(unmeant_compiler)
        print("\nmutate: only the compiler refused %d block%s (or its build "
              "timed out), so no test was asked:\n  %s\nMake each one compile, or give it a "
              "`# compiler-only: why` line."
              % (n, "" if n == 1 else "s", "\n  ".join(unmeant_compiler)))

def evaluate(lane, mutant, args, original):
    """mutate_core.evaluate, telling a skip by chance from one the mutant causes.

    A survivor whose run skipped a test the baseline ran is run again, up to
    SKIP_RERUNS times. A rerun that skips nothing new, or does not survive,
    gives the verdict. A skip in every run is the mutant's doing, and a skip is
    not a kill: `survived`, with a note. Skips that never repeat and never stop
    are `error`: whatever skipped might have caught it."""
    harness = lane.project.harness
    verdict, caught_by = _core_evaluate(lane, mutant, args, original)
    if getattr(args, "bugs", None):     # a sweep's invalid mutants are expected
        note_compiler(mutant.get("name"), verdict,
                      compiler_only_blocks(args.bugs))
    skips = harness.unexpected_skips() if verdict == "survived" else {}
    if not skips:
        return verdict, caught_by
    seen = [skips]
    for _ in range(SKIP_RERUNS):
        verdict, caught_by = _core_evaluate(lane, mutant, args, original)
        skips = harness.unexpected_skips() if verdict == "survived" else {}
        if not skips:
            return verdict, caught_by
        seen.append(skips)
    common = set(seen[0]).intersection(*seen[1:])
    if common:
        print("mutate: %s survived; it makes a test skip in every run: %s"
              % (mutant.get("name"), "; ".join(seen[0][k] for k in sorted(common))),
              flush=True)
        return "survived", []
    skipped_survivors.append(mutant.get("name"))
    lines = sorted({line for s in seen for line in s.values()})
    return "error", ["survived while a test skipped: %s" % "; ".join(lines)]


#: Here and not in install_checks(): replay.py makes lanes without calling it.
mutate_core.Lane._syntax_command = syntax_command


def install_checks():
    """Make the core run `baseline` and `evaluate` above. Its run() calls them
    by their module names and offers no hook; replay.py calls them directly."""
    mutate_core.baseline = baseline
    mutate_core.evaluate = evaluate


def exit_status(code):
    """The core's exit status, failing a run it passed with skip errors or with
    blocks only the compiler refused."""
    report_compiler()
    if code in (0, None) and unmeant_compiler:
        code = 1
    if code in (0, None) and skipped_survivors:
        n = len(skipped_survivors)
        print("\nmutate: %d mutant%s survived while a test skipped; failing "
              "the run" % (n, "" if n == 1 else "s"))
        return 1
    return code


class Oans(mutate_core.Project):
    slug = "oans"
    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

    # There is no single-file library here, so this is a starting point rather
    # than the answer: `src/csum.c` because the hashing path is the one place a
    # wrong result is invisible downstream - nothing can tell a wrong digest
    # from a file that simply had no duplicate.
    target = os.path.join("src", "csum.c")

    # The only translation unit there is. `tests/unit/main.c` includes the
    # sources rather than linking them, which is how the suite reaches their
    # static functions, and the test files beside it for the same reason - so
    # it is both what the pre-filter compiles and what every mutant rebuilds.
    syntax_tu = os.path.join("tests", "unit", "main.c")

    # make builds in the tree, so a lane's build directory is the lane.
    build_dir = "."
    test_binary = "test"
    # `test-build` and not `test`: the latter builds *and runs* the binary, so a
    # mutant the suite caught would exit nonzero at the build step and be scored
    # `compiler` - the compiler credited with protection the tests provided.
    backend = OansMake("test-build")
    harness = OansHarness()

    compiler_env = "CC"
    compiler_probe = "cc"

    # Ignored so a lane copies sources and not artifacts. `oans`, `test` and
    # `.version-stamp` are build outputs at the root; `*.d` are the makefile's
    # own dependency files, which name absolute paths in whatever tree they were
    # generated in and would have make rebuilding against a directory that is
    # not this lane.
    #
    # The flag stamps are build outputs too. Copied in, the checkout's
    # .build-flags-stamp (its own -O2 flags) differed from the lane's on every
    # sync, so sync_tree restamped it and every object in every lane was stale:
    # each bug file cost a full build in every lane, `--reuse` or not.
    ignore = mutate_core.Project.ignore + ("*.d",)
    root_ignore = ("oans", "test", ".version-stamp", ".build-flags-stamp",
                   ".test-hooks-stamp", ".vglogs", ".pandoc",
                   ".itest-scratch", "*.tar.gz")

    # Measured: ~4 MB of sources, ~13 MB once built (one binary with -ggdb).
    lane_bytes = 24 * mutate_core.MIB

    # Measured on this tree with MUTANT_CFLAGS: one mutant is ~1.3 s of
    # compiling and linking `tests/unit/main.c` and 0.3 s to run the suite. Nearly all
    # of it is one serial compile inside one lane, so the lanes divide it and the
    # machine does not - the same shape as nanobench and the opposite of
    # unordered_dense's ~90 translation units. At the makefile's own -O2 this
    # figure is 5.8; pass `--make-arg CFLAGS=...` and --dry-run will read low.
    lane_seconds_per_mutant = 1.6
    overhead_seconds_per_mutant = 0.3
    setup_seconds = 8.0
    setup_seconds_per_lane = 0.2

    def lane_env(self, lane):
        """The suppressions the makefile's own sanitizer legs export.

`make test` wraps the run in `SANITIZE_RUN`, and running the binary
        directly - which is what this tool does, so that a failing suite is not
        a failing build - leaves that behind. Without them a `--make-arg
        SANITIZE=address` lane reports GLib's cached idle pool threads as leaks
        in every single mutant, and a suite that is red before any mutation is
        applied cannot score anything: the baseline refuses first, which is at
        least loud. TSan is worse, because it is not loud - GLib's internals
        come back as races and every mutant reads as `caught`.

        That file names three GLib functions and nothing wider. It used to
        carry a module-wide `leak:libglib-2.0`, which - since oans keeps nearly
        everything in GLib containers - suppressed most of oans's own heap:
        a `SANITIZE=address` sweep of src/glob.c came back with 64 survivors
        under it and 50 without - the same 64 a plain build gives, so the
        sanitizer was buying nothing - and all 14 of the difference are a
        deleted free or unref. If a survivor here is a missing deallocation,
        check what this file is matching before believing it.

        UBSAN_OPTIONS is deliberately not here; the core owns it, and setting it
        would drop the `halt_on_error=1` that makes UBSan fail a run rather than
        print and exit 0.
        """
        return {
            "LSAN_OPTIONS": "suppressions=" + os.path.join(lane.dir, "tests", "lsan.supp"),
            "TSAN_OPTIONS": "suppressions=" + os.path.join(lane.dir, "tests", "tsan.supp")
                            + ":halt_on_error=0:second_deadlock_stack=1",
        }

    def sanitizer(self, setup_args):
        """Which sanitizer a lane builds with, in this makefile's spelling.

        `SANITIZE=` and `DEBUG=1` are oans's own variables rather than anything
        make knows about, so the backend cannot answer this and says "unknown".
        The fingerprint prints "no sanitizer in this build" off the back of it,
        and that sentence is a claim about what the run could observe - a
        survivor read under it is being called a hole in the tests.
        """
        for arg in setup_args:
            if arg.startswith("SANITIZE="):
                return arg.split("=", 1)[1] or "none"
            if arg.startswith("DEBUG=") and not arg.endswith("="):
                return "address"  # what the makefile's DEBUG build turns on
        return "none"

    def default_syntax_tu(self, path):
        """The `tests/unit/tu_*.c` that actually compiles this source.

        The suite is one translation unit per subject, so there is no single TU
        any more: `main.c` is the runner and `#include`s no source at all.
        Returning it regardless - which this did while the suite was one TU -
        makes the pre-filter compile something the mutation cannot reach, so it
        passes every time and quietly stops filtering. That is the failure the
        core documents at its own `default_syntax_tu`, and it costs the whole
        point of the check: an invalid mutant then falls through to a full
        build to be told what a tenth of one would have said.

        A header is asked for by name because several TUs include it and any of
        them would do; a source is matched against the `#include` lines, which
        is the same truth the makefile spells out by hand as TEST_INLINED (drift
        there is a duplicate-symbol link error, so it is loud). Nothing else
        is in a test TU, so nothing else gets a pre-filter.
        """
        if not path.endswith((".c", ".h")):
            return None
        if path.endswith(".h"):
            return self.syntax_tu
        want = '#include "%s"' % os.path.basename(path)
        for tu in sorted(glob.glob(os.path.join("tests", "unit", "tu_*.c"))):
            with open(tu, encoding="utf-8") as f:
                if want in f.read():
                    return tu
        # Compiled as an ordinary object and linked, so it is a TU of its own.
        return path if path.startswith("src" + os.sep) else None

    def resolve_file(self, args):
        """`--file` when given, else the target the bug file names.

        So `mutate.py --bugs scripts/mutate/bugs/glob.txt` needs no second
        argument that has to agree with the first, and nothing outside the bug
        file has to know which source it is about.
        """
        if args.file != self.target or not args.bugs:
            return args.file
        return bug_file_target(args.bugs) or args.file

    def extra_facts(self, args):
        """Whether the reflink scratch directory the *other* suite needs exists.

        Not used by this run, and said anyway: the number this prints is about
        the C unit tests alone, and someone reading a survivor later is owed the
        fact that the end-to-end suite was not part of the question.
        """
        return dict(test_dir=os.environ.get("DUPEREMOVE_TEST_DIR"))

    def extra_fingerprint(self, facts):
        rows = ["suite           tests/unit/ (C unit tests only)"]
        notes = [
            "NOTE: the end-to-end suite in tests/ is not run here. It drives\n"
            "      the oans binary against a btrfs or XFS scratch tree, so a\n"
            "      `survived` means nothing in the C unit tests noticed - not\n"
            "      that nothing in oans would. For the dedupe phase, the scan\n"
            "      pipeline and the progress block, that is the wrong question."]
        return rows, notes


#: A built tree the lanes are copied from, objects and all: `mutate.py seed DIR`
#: makes one, and OANS_MUTATE_SEED=DIR uses it. Without one, every run builds
#: each lane from nothing - the probe, the baseline and each other lane's first
#: mutant - which on a 4-core runner was most of a bug file's ~25 s. `--reuse`
#: cannot help a make tree: the core's sync_tree deletes every file that is not
#: a source, the objects included, since it assumes a separate build directory.
#: The .d files come along, so make still knows a target .c rebuilds its tu_*.o.
SEED_ENV = "OANS_MUTATE_SEED"
SEED_ARGS = ".mutate-seed-args"


def make_args_in(argv):
    """The `--make-arg` values on a command line, as the core will read them."""
    out, it = [], iter(argv)
    for a in it:
        if a == "--make-arg":
            out.append(next(it, ""))
        elif a.startswith("--make-arg="):
            out.append(a.split("=", 1)[1])
    return out


def lane_make_args(argv):
    class Args:
        configure_arg = make_args_in(argv)
    return OansMake("test-build").setup_args(Args)


def build_seed(seed, argv):
    """Copy the working tree as a lane would be, and build it as a lane would."""
    import json
    import shutil
    import subprocess

    shutil.rmtree(seed, ignore_errors=True)
    shutil.copytree(Oans.repo, seed, ignore=mutate_core.lane_ignore_for(Oans()))
    margs = lane_make_args(argv)
    subprocess.run(["make", "-C", seed, "-j", str(len(os.sched_getaffinity(0)))]
                   + margs + ["test-build"], check=True,
                   stdout=subprocess.DEVNULL)
    with open(os.path.join(seed, SEED_ARGS), "w") as f:
        json.dump(margs, f)
    print("seed: %s built with %s" % (seed, " ".join(margs)))


def use_seed(seed, argv):
    """Copy lanes from `seed` if it was built with this run's make arguments."""
    import json

    try:
        with open(os.path.join(seed, SEED_ARGS)) as f:
            built = json.load(f)
    except (OSError, ValueError):
        built = None
    if built != lane_make_args(argv):
        print("seed: %s was not built with this run's make arguments; "
              "building the lanes from the tree" % seed)
        return
    Oans.repo = seed
    # The build outputs are what the seed is for. `oans` stays out: the suite
    # never runs it, and a lane links `test` anyway.
    Oans.ignore = tuple(p for p in Oans.ignore if p not in ("*.o", "*.d"))
    Oans.root_ignore = tuple(p for p in Oans.root_ignore
                             if p not in (".version-stamp", ".build-flags-stamp",
                                          ".test-hooks-stamp", "test"))


if __name__ == "__main__":
    if sys.argv[1:2] == ["seed"]:
        if len(sys.argv) < 3:
            sys.exit("usage: mutate.py seed DIR [--make-arg ARG]...")
        build_seed(os.path.abspath(sys.argv[2]), sys.argv[3:])
        sys.exit(0)
    if os.environ.get(SEED_ENV):
        use_seed(os.path.abspath(os.environ[SEED_ENV]), sys.argv[1:])
    install_checks()
    try:
        mutate_core.run(Oans(), __doc__)
    except SystemExit as e:
        sys.exit(exit_status(e.code))
