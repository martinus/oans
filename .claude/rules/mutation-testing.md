---
paths:
  - "scripts/mutate/**"
  - "tests/unit/**"
  - "tests/lsan.supp"
---

# Mutation testing (the C unit suite)

Per-subject findings: `dedupe-model-tests.md`, `dbfile-tests.md`, `find-dupes.md`, `fiemap-storage-tests.md`, `proptest.md`.

## Method

- Order: write the tests, review them, sweep, open the PR. A review edits tests, so an earlier sweep must be rerun (minutes to an hour).
- Review every test: 7 of 7 iterations found one that could not fail. Ask of each assertion what would make it fail; suspect the fixture before the code. Shapes seen:
  - a fixture whose winner leads on every column (`min(id)` passed the #197 test);
  - an assertion on state with no reader (`is_anchor`, #237);
  - symmetric file layouts, so which side was written is unobservable (47 of 72 mutants);
  - a helper wrapping `list_first_entry()` on a possibly-empty list: never NULL, so `mu_check(t != NULL)` always holds;
  - an idleness check a deleted wait still satisfies;
  - a vacuous empty-file scenario;
  - "a fresh file shares nothing", also true when fiemap maps nothing;
  - every option in one parse: a lost `break` that also sets the next case's field stays invisible (8 survivors in `cli.c`); one option per row, compared against the defaults, kills them;
  - a copy into a destination already holding the expected value (`config_to_stored()` into a zeroed `sc`): start it at the opposite.
- Read survivors per function (`report.py`), never as a total: absent and weak tests give the same total. `src/util.c` at 213/413 was 5-9% survival where tested (`ctrl_seq_len`, `sanitize_ctrl`) and 85-94% in four untested pure functions (`parse_size`, `human_size_snprintf`, `human_duration_snprintf`, `num_digits`); testing those: 94. The escapers and `human_*` are in `src/term.c` now.
  - `parse_size` is a `switch` fallthrough ladder: one missing `mult *= 1024` makes `--max-filesize=10G` mean 10 MB. The integration suite passes only `1K`/`1M`.
- Prove equivalent mutants one at a time: three in `src/util.c` that looked equivalent were not, one wrote past a buffer. Proven: `memcpy(buf, "\\t", 3)` (third byte never read); `u < ARRAY_SIZE(units) - 1` vs `<=` (`v >= 1024.0` fails first, UINT64_MAX is 16 EiB).
- Then stop. Triage, don't fix, residue in an ioctl, a `perror_sqlite` + `goto out` pair, an `exit()` path, or `setrlimit`/`sysconf`/`clock_gettime`/`backtrace` code: it needs a fault-injection seam, not a bigger fixture. (`parse_size` returns an error since #284, so its former `exit()` paths are tested.)
- A block's `caught_by` list stops at the first catch that is a real abort: an ownership check in the code under test ends the run, so the later catching tests go unnamed. run_dedupe.txt's "a batch takes refs it never records" names one test: the next `fk_end()` aborts in `dedupe_phase_end()`'s `filerec_check_unreferenced()`. Removing the named test moves the name to the next, not to nothing; replay before and after removing one. A failed check does not stop the list, since fixtures end in cleanup handlers (`unit-suite-layout.md`).
- A `caught` count is a lower bound on what a test guards: no operator generates a design change, so what a bug file guards is invisible to a sweep (the `src/glob.c` properties moved 0 mutants, the hashfile ones 1, the storage property 0 while catching its bug block).

## `scripts/mutate/mutate.py`

```sh
scripts/mutate/mutate.py --bugs scripts/mutate/bugs/fiemap.txt   # one bug file: seconds
scripts/gates.sh --legs mutation                        # bug files affected vs the base
make mutation-replay                                    # every bug file: under a minute on 32 cores
make mutation-replay MUTATE_SHARD=2/2                   # one CI shard (scripts/mutate/replay.py)
scripts/mutate/replay.py scripts/mutate/bugs/{glob,util}.txt  # several bug files: one call, never a loop
scripts/mutate/sweep.py                                 # sweep every src/*.c the branch changed, survivors only
scripts/mutate/mutate.py --file src/glob.c --diff       # only what is uncommitted, one file
scripts/mutate/mutate.py --file src/util.c --dry-run    # how many, and how long
```

- `sweep.py` keeps each source's result (`~/.cache/oans-sweep`): nothing changed, it prints it again (2:38 -> 0.1 s); only `tests/unit/` changed, it asks about the lines with survivors alone (158 -> 116 s for `dbfile_groups.c`: a survivor costs a run of the whole suite, a caught mutant less); anything else, or `--fresh`, from the start. A mutant caught before is not asked again, so a sweep after weakening a test needs `--fresh`. Pinned by `scripts/mutate/test_sweep.py`.
- Pass `--file`; the default `src/csum.c` is rarely the question.
- `scripts/gates.sh`'s `mutation` leg replays only the bug files whose `# file:` target (or the bug file itself) changed versus the base; `--full-mutation` replays all. CI's `mutation` jobs replay all, two shards of `make mutation-replay MUTATE_SHARD=I/2`.
- `scripts/mutate/replay.py` is the replay: one queue of every block of every bug file (plus one participation probe per target) over one set of lanes, one baseline. Lanes are copied from one built seed tree (`mutate.py seed DIR`, `OANS_MUTATE_SEED`). Verdicts are `mutate_core`'s own (`evaluate`, `baseline`, `report`); only the scheduling is oans's. On 4 pinned cores, 50 blocks went 104 s → 19 s against `mutate.py --bugs` per file.
  - Where the time went, each per `mutate.py --bugs` run: lanes built from nothing (the probe, the baseline, and every other lane's first mutant, at `-j1`), and idle lanes while a file's last mutants ran. `--reuse` cannot help a make tree: the core's `sync_tree` deletes every non-source file in a lane, objects included, since it assumes a separate build directory. The seed carries the `.d` files, so a target `.c` still rebuilds its `tu_*.o`.
  - Lanes default to twice the cores: many caught mutants sleep (a walk waiting out `test_scan_walk.c`'s alarm, a lock never released waiting out the 20 s timeout), and a sleeping lane leaves its core idle. More than 2× bought nothing. Count cores with `os.sched_getaffinity()`, not `os.cpu_count()`, which ignores `taskset` and cgroup cpusets: 64 lanes on 4 pinned cores scored 16 `hang`s instead of 1 and once failed the run. An overloaded suite run outlives the timeout, which can also hide a survivor as `hang`.
  - Keep a test's own hang guard short: every hung mutant waits it out. `WT_ALARM_SECONDS` at 10 made `scan_walk.txt`'s hangs the run's longest jobs.
- `bugs/*.txt` are real oans bugs put back (#147, #159, #186, #187, #191, #202, #218, #280, #317), one block each. Add a block with every fix. A block written for a new test rather than taken from a shipped bug says so in its comment and sits under a `not shipped` heading (`bugs/report.txt`), not under an issue number: 2 of 5 reviews in one session found one labelled as a real bug. A block that stops applying means the code was rewritten: re-derive it, don't repair it.
  - Re-derived: the same bug as the new code would spell it, still caught by a named test. If the old spelling became impossible, spell the nearest one: after step 4.4 every batch closes what it opened, so #218 became "the close belongs to the call, not the batch".
  - The first line names the target (`# file: src/util.c`), never the bug file's name (`escape.txt` needed a CI special case). `make lint` refuses a missing `# file:` line or one naming a nonexistent file.
  - Exactly one `# file:` line per bug file (lint-enforced): the adapter uses the first and silently applies later blocks to it. A `src/util.c` block (`if (base < 1)`) applied to `src/storage.c` was equivalent there and reported `survived`.
- A test that cannot build its fixture prints a skip line (`[fiemap] skipping <test>: why`, `[skipped: why]`) and returns green, so a mutant only it catches reads `survived`: fiemap.txt's "a retry recounts" block survived 3 of 3 full replays that way (#385). `mutate.py`'s `evaluate`/`baseline` wrappers (`install_checks()`; `replay.py` calls them directly) tell chance from cause:
  - A survivor whose run skipped a test the baseline did not is rerun up to twice. A rerun without a new skip, or one that does not survive, gives the verdict. The same skip in all three runs is the mutant's doing (`fiemap_count_extents()` counting high makes "counts this layout right"): `survived`, with a note, since a skip is not a kill. Skips that never stop and never repeat are `error`, and `exit_status()` fails the run (the core exits 0 on `error`).
  - A skip in each of 3 green baseline runs is the environment's (tmpfs, a sanitizer) and needs no rerun. The extra baseline runs must be green and in time, as the core's own; a red or timed-out one fails the baseline.
  - Print a new skip in one of those shapes; `scripts/mutate/test_mutate.py` (in `make lint`) pins the reading and the wiring.
- A bug block scored `compiler` never reached the suite, so `mutate.py --bugs` and `replay.py` fail for one: make it compile (or rerun: a build timeout scores the same). The core counts it as caught and exits 0: when gcc 16 refused the pre-filter's `-MP` without `-MMD`, all 536 blocks scored `compiler` and the replay passed. `check_syntax_filter()` also fails a run whose pre-filter refuses the unmutated source. Sweeps expect invalid mutants and do not fail for them.
- `survived` is about `tests/unit/` only: the integration suite is not in the loop, so for the scan pipeline and progress block a survivor means nothing. Exception since step 4.3: the dedupe workers run on the fake filesystem (`dedupe-pipeline.md`), except the paths named there.
- No sanitizer by default. Rerun a surprising survivor with `--make-arg SANITIZE=address,undefined --make-arg CC=clang`.
  - `tests/lsan.supp` names three GLib functions and nothing wider, for both legs. A `leak:libglib-2.0` line hid every oans leak through GLib containers (`GPtrArray`, `GHashTable`, `GRegex`, `GString`; a deleted `g_free()` in `glob_set_free()` exited 0). `src/glob.c` survivors: plain 64, ASAN broad 64, ASAN narrow 50 (deleted `g_free`/`g_string_free`/`g_regex_unref` or early `return`s).
  - The end-to-end leg leaks nothing with no suppressions (checked on ext4 with `dedupe_probe_fd()` forced to `DEDUPE_SUPPORT_YES`; before #232, `is_fs_supported()` stubbed) across scan, dedupe modes, `--io-threads=16`, `--exclude`, `--progress=json`, in-memory, replay, `--stats`, `--json`. Under `print_suppressions=1` the three never fire; they are insurance against GLib caching more (measured on 2.80), so investigate a match. Unverified: a successful `FIDEDUPERANGE` (ext4 refuses it).
- Keep `make test-build` separate from `make test`: `make test` also runs the suite, so a caught mutant would score `compiler`.
- A source no `tests/unit/tu_*.c` `#include`s is refused, not swept: the tool appends `#error` and builds, and success means the test binary never includes it (`oans.c`, 1,394 mutants, used to come back `survived`). To sweep one, put it in a test TU first. `run_dedupe.c`, `dedupe_plan.c`, `dedupe_queue.c` and `dedupe.c` are in `tu_run_dedupe.c`, each with its `bugs/*.txt`. `oans.c` keeps only `main()` and `run()`; `cli.c`, `report.c`, `scan_config.c`, `hashfile_admin.c`, `dedupe_driver.c` and `dedupe_report.c` each have a `tu_*.c` and a `bugs/*.txt`. `scan_stats.c` is in `tu_scan.c` (`test_scan_stats.c` stays in `tu_plain.c`, through the header).
- Do not edit `mutate_core.py` here: it is vendored from unordered_dense (hermetic suite `scripts/test_mutate.py` there), and nanobench has the same copy. Change it there, run that suite, re-copy into all three, update each `mutate_core.sha256`; `make lint` fails on drift. Only `scripts/mutate/mutate.py` (the ~130-line adapter) is oans's.
- A mutant costs one compile of the `tu_*.c` that includes the source, plus the link (~1 CPU-second without ccache), and a run of the tests (2.2 CPU-seconds for the suite). `replay.py` therefore runs the unit tests a block's comment names first, alone, and the whole suite only when they pass, up to its first failure (`./test --stop [NAME...]`): 120 blocks on 4 cores 117 s → 52 s. So name the catching unit test in each block's comment; "the same test" takes the names of the block before. A named test that is not green alone is reported and not used. `mutate.py` and `sweep.py` run the whole suite.
- `default_syntax_tu()` must map a source to that TU for the `-fsyntax-only` pre-filter; mapping it to the runner makes the filter pass everything.
  - Keep each compile recipe on one line: the pre-filter's command comes from `make --always-make --dry-run`, read as compile_commands.json, and a recipe continued with `\` gives no entry. The filter then borrowed a `src/` line (no `-Isrc`), every test TU failed on `csum.h`, and every bug block in every file scored `compiler` while the baseline was green.
  - Lanes build at `-O0` (`MUTANT_CFLAGS`, plus `OPT=-O0 HARDENING=`): 5.84 → 1.60 s per mutant vs shipping `-O2 -ggdb` plus hardening. The makefile appends `$(OPT) $(HARDENING)` through `override CFLAGS +=` after the caller's CFLAGS, so CFLAGS alone was not enough: from the WERROR fix (`build-flags.md`) until `OPT` existed, every lane compiled `-O0 ... -O2 -D_FORTIFY_SOURCE=2`, the last `-O` winning, and 15 of 301 bug blocks scored `compiler` (FORTIFY) that `-O0` lets a named test catch. Check a lane's flags in the fingerprint's `make variables` and its `.build-flags-stamp`.
  - Lanes also pass `WERROR=` (#416), so a warning stays a warning: CI exports `WERROR=1` and lanes copy the environment, so `-Werror` reached every lane and the pre-filter, and a block leaving a variable, function or label unused (or a ternary with equal branches) scored `compiler` in 0.8 s with no test run. 33 of 505 blocks in one CI run, all caught by a named test in local replays, which run without `WERROR`; 7 had never been checked against one. A bug file's `compiler` count that differs between CI and a local replay means the lanes' flags differ; `test_mutate.py`'s `LaneMakeArgs` pins this one.
  - Mutants run with `RLIMIT_CORE` 1 (`no_crash_reports()` in `mutate.py`), not the core's 0: with a piped `core_pattern` the kernel starts the crash handler for 0 but not for 1, and an afternoon of sweeps gave the desktop 349 crash notices.
  - A lane ignores the checkout's `.build-flags-stamp` and `.test-hooks-stamp` (`root_ignore`): copied in, the checkout's flags differed from the lane's, so every object in every lane was stale on every sync. Only 17 of the then `src/dbfile.c`'s 1,879 verdicts differed (now `src/dbfile_*.c`), all statement deletions (a removed `return ret;`: UB). Only `-Werror=strict-prototypes` in `MUTANT_CFLAGS` still turns a warning into `compiler`.
  - `--make-arg CFLAGS=...` overrides it. `--make-arg SANITIZE=...` gets `-O1 -fsanitize=...` via the makefile's `override CFLAGS +=` regardless.

## `scripts/mutate/report.py`

Reads `mutate.py --json` output.

```sh
scripts/mutate/report.py sweep.json                 # survivors by function
scripts/mutate/report.py before.json after.json     # what a change moved
```

- Kill rate per function is over scored mutants (total minus `compiler`).
- The diff names the mutants killed and any that arrived (a test stopped covering something); a change in the total cannot show that.
- It refuses a per-mutant diff across a changed source: line numbers move, so survivors land on the wrong function (a hand-made mapping once blamed the untouched `extents_search_init`). Same source means identical `(line, name)` multisets; otherwise it falls back to per-function counts and says so.
- `scripts/mutate/test_report.py` is hermetic and runs in `make lint`, because a wrong grouping persuades instead of failing (an early parser filed all 36 `read_rotational` mutants under `parent`, a word from a doc comment). The makefile runs it directly; do not pipe it to `tail`: `sh` returns the last command's status, so the check could never fail.
- Keep it out of `mutate_core.py`: changing the vendored core is a three-repo errand; this reads only the JSON, and only its C function parser is oans-specific. Promote it if unordered_dense and nanobench want it.
