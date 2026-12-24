---
paths:
  - "tests/unit/**"
  - "Makefile"
  - "scripts/lint-test-registry.py"
---

# The C unit suite's layout

`tests/unit/`: one `test_*.c` per subject, compiled through `tu_*.c` manifests that `#include` the sources they need plus their `test_*.c`. `main.c` is only the runner.

## Translation units

- `#include` a source, don't link it, when a test reaches a `static` (25 of 236 when counted, e.g. `mark_blocks()`, `record_match()`). List it in the `Makefile`'s `TEST_INLINED` so it is not also linked; a mistake fails the link with `multiple definition`.
- A source goes into exactly one TU, so tests reaching each other's statics share one: progress and search tests (`scan_hash`'s work queue, `progress.c`'s counters, the progress renderers) are `tu_scan`; dbfile loader tests (via `find_dupe_extents()`, static in `results-tree.c`) are `tu_dbfile`. Tests needing no static go in `tu_plain`, which includes no source.
- The split exists for mutation testing: `mutate.py` reuses lanes, so a mutant rebuilds one TU (`dbfile` 0.71 s, `fiemap` 0.41 s, `storage` 0.23 s at `-O0`) instead of 1.49 s for all 20,600 lines. A full build is slower (~3 s); break-even is two mutants.
- `filerec.c` is `#include`d by `tu_filerec.c` (it was linked): the unit objects carry the ownership checks (`build-flags.md`), linked ones do not. `dedupe_io.c` is in the same TU so that `bugs/dedupe_io.txt` can be replayed.
- Adding a subject is two edits: the `test_*.c` and its `#include` in the right `tu_*.c` (plus `TEST_INLINED` if it needs a static).

## Registration and shared state

- `minunit.h`'s counters and `proptest.h`'s seed cache are `extern`, defined once in `main.c` beside `blocksize`. As `static`, each TU had its own copy: `MU_REPORT()` printed "0 tests" and exited 0, and each TU got its own `random` seed.
- `suite.h` redefines `MU_TEST` for external linkage so `main.c` owns the run order. Do not regroup the `MU_RUN` list: every `memdb()` handle is the same shared-cache in-memory database, so some dbfile tests must run before any row is stored.
  - `scripts/lint-test-registry.py` checks that the set of `MU_TEST` names equals the set of `MU_RUN` names (not the order). As `static`, an orphan failed the `WERROR=1` build as unused; with external linkage it compiles, links and never runs (a `mu_check(1 == 2)` orphan stayed green).
  - `MU_RUN` declares the test where it runs it, so there is no second list. A hand-written declaration header was tried: a missing entry is only an implicit-declaration warning, and the suite stayed green.

## Seams and fixtures

- To watch or hold a call a test cannot reach, rename it in the manifest: `tu_run_dedupe.c` `#define`s `pool_push` and `pdedupe_add_pushed_work` before `suite.h`, so every declaration and call in the TU names the test's stand-in, then `#undef`s them and declares the real ones for the stand-in to forward to. Nothing in `src/` changes, and only that TU is affected.
  - A name `src/tsan.h` already defines (`g_mutex_lock` and the rest, in the TSAN build) is renamed around one source only, with `#pragma push_macro`/`#undef`/`#define`/`pop_macro` (`tu_dbfile.c`'s lock stand-ins for `results-tree.c`); a plain `#define` redefines the macro and fails `-Werror` in that leg. The stand-ins forward to the restored name, so they keep the TSAN annotations.
- The runner keeps no idle pool threads (`g_thread_pool_set_max_unused_threads(0)`, `main.c`): a search thread's hashfile handle is a thread-local its pool's end closes, and GLib handed the thread to the next test's search pool with it.
- A fixture's end must run when a check fails: `mu_check()` returns from the test, so an end call at the bottom is skipped. A skipped end took the run down: `test_find_dupes.c`'s filerecs made the next `fd_begin()` abort on L4, and a mutation replay named only the first catching test (#423).
  - Declare the fixture with `_cleanup_(<end>)` and begin it before the first check: `fd_end`, `rd_run_cleanup`, `pl_free`, `pl_plan_end`, `sink_fixture_end`, `dedupe_ctxt_end`, `ri_file_end`. A test filling the filerec registry starts with `FILERECS_FREED_ON_RETURN;` (`fixtures.h`) and declares its trees `_cleanup_(free_hash_tree)` or `_cleanup_(free_results_tree)` after it. An end the test also calls itself returns early on a second call.
  - Cleanups run in reverse declaration order, and a handler may read only what was declared before its variable: `test_dbfile_scan.c`'s writer, declared before the stats its close writes, was a stack-use-after-scope under ASAN.
  - A cleanup must not trip a check the failure broke: `rd_run_cleanup()` zeroes leaked refs before the phase end, whose abort would hide the test's name ("exit -6, no assertion failed").
  - Check nothing between `hang_guard()` and `hang_unguard()`: the armed alarm ends the run in a later test.
  - A leak a failed check leaves fails the ASAN leg; `main.c` flushes stdout after the report, so LeakSanitizer's exit no longer swallows the summary line.
  - To check a suite, put a `mu_fail()` before each test's last check and run `./test`, plain and with `SANITIZE=address,undefined CC=clang`: the report must count exactly those failures.
- To test that something aborts, run it in `in_child()` (`fixtures.h`): a fork, stdout and stderr captured, `CHILD_ABORTED` only on SIGABRT with the expected text (an ownership check prints its rule). Assert that the legal variant of the same body returns `CHILD_EXITED` too, or an abort from anywhere passes. The child must start no thread (ThreadSanitizer's `die_after_fork`): start it in the parent, or plant its id. Under valgrind: `valgrind.md`.
- To test what a front module prints, wrap the call in `capture_start()`/`capture_stop()` (`fixtures.h`, step 5.2): it redirects the file descriptors, so `printf()` and the `log.h` macros land alike (the suite installs no log sink). Decide inside, assert after: minunit prints its verdicts on stdout. fd 2 goes to a tmpfile too, so a sanitizer report or an ownership abort inside a captured call is lost with it: to see one, rerun without the capture, or run the call in `in_child()`.
- Files and on-disk hashfiles go in `scratch_make()`'s directory under `test_scratch_dir()`, never `/tmp` (no fiemap there); `scratch_remove()` takes it away. Keep such fixtures small: 20,000 stored blocks doubled the suite's run time (`proptest.md`).
