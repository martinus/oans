---
paths:
  - "scripts/lint-arch.py"
  - "scripts/test_lint_arch.py"
  - "scripts/layers.txt"
  - "scripts/arch-violations.txt"
  - "scripts/statics.allow"
  - "Makefile"
  - "src/cli.{c,h}"
  - "src/opt.h"
  - "src/oans.c"
---

# The architecture ratchet (`make lint-arch`)

- **`scripts/layers.txt` puts every module in one layer**: base ← platform ←
  {model, hashfile} ← engines ← front. Model and hashfile are peers and must
  not use each other; they meet in engines (`dedupe_load.c` builds the
  model from the rows `dbfile_each_dupe_*` hand a callback, and writes what
  the dedupe workers report). A module is a `src/*.c` stem, or a header-only
  `src/*.h`; `minunit.h` and `proptest.h` are excluded.
- **Engines report through sinks, not by calling SQL or output code**:
  `hash_sink` (`hash_core.h`), `dedupe_sink_ops` (`run_dedupe.h`), the log
  sink. The table comes in as an argument, like `dedupe_io_ops`. An allowed
  edge (`run_dedupe -> dbfile` was one) is not a listed violation, so
  removing it changes neither list: check the graph with `--verbose`.
- **The config is frozen in front, and each layer gets a slice** (step 5.1).
  `cli_parse()` (`src/cli.c`) turns argv into a `struct run_request`: the
  `struct options`, the mode, the operands, the user's excludes. `main()`
  (`open_scan()`) applies the replay (`replay_scan_config()`, `scan_config.c`)
  and `apply_storage_defaults()` to it and then calls `run()`, which takes
  it `const`. There is no global `options`. The slices are built from the frozen config and passed as
  arguments:
  - `config_scan_params()` → `filescan_init()` (`struct filescan_params`,
    whose `hash` is the `struct hash_params` `scan_hash_start()` takes);
  - `config_search_params()` → `extents_search_init()`
    (`struct search_params`);
  - `cfg->io_threads` → `dedupe_phase_begin()`;
  - `struct dbhandle`'s `inmem`, set at open from the filename.
  A layer keeps its slice beside the state it already had (`scan.params`,
  `search.params`), so no new global.
  - **Enforced**: `opt` is a front module, so an `opt.h` include below front
    is an include violation. `options.` outside front fails the options
    check, and a new global named `options` fails statics. Inside front the
    compiler enforces it: `run()` and its callees see `const struct options *`.
  - **A new option**: a field in `struct options`, parsed in `cli_parse()`.
    A lower layer that reads it gets a field in its slice, filled in
    `config_*_params()`. `test_cli.c` checks that every slice field comes
    from the frozen config, not from the command line alone.
- **`scripts/lint-arch.py` checks**: include edges (comments stripped), link
  edges (`nm`), cycles (Tarjan, per graph), boundary symbols (`sqlite3_*`
  only in hashfile; `getenv` only in `test_hooks.c`; stdio output only in
  base), `options.` reads outside front (per file), and mutable globals per
  object (nm `b d B D`, counted per name).
- **It is a ratchet.** Today's violations are in `scripts/arch-violations.txt`,
  today's globals in `scripts/statics.allow`. A new one fails; a listed one
  that is gone fails too ("fixed: delete this line"); a count that dropped
  fails until you lower it. The lists only shrink. A counted line without its
  count is an error: it would ratchet nothing.
- **Add a module**: put it in a layer in `layers.txt`. A file in no layer
  fails, and so does a listed module with no file.
- **`oans.c` is `main()` and `run()` only** (step 5.2): the modes and phases
  are front modules beside `cli.c`: `report.c` (`-L`, `--stats`,
  `--history`, `--json`, `--prune-block-hashes`, help, version, the scan
  summary), `scan_config.c` (storing and replaying the scan config),
  `hashfile_admin.c` (`-R`, stdin lists) and `dedupe_driver.c` (the scan and
  dedupe phases `run()` calls). `report.c` is the one front module that
  prints through stdio (`symbol report stdio`); the others print through
  `log.h`, which is not stdio, or call it. Output for a new mode goes there,
  not into a new ratchet line.
- **Fix a failure**: remove the new dependency, global or call; the message
  says how. A lower layer that needs a figure from a higher one takes it as
  an argument: `print_mem_stats()` (base) gets SQLite's heap figures from
  its callers via `dbfile_memory_usage()`, not by calling up. If the change is intended, edit `layers.txt` (a new allowed
  edge) or run `scripts/lint-arch.py --update` and review the diff of both
  lists in the PR. `--verbose` prints the layer map and both graphs.
- **Why `nm` and not only includes**: a macro hides a dependency.
  `memstats.c` calls the `show_allocs_*()` that a `memstats.h` macro
  defines in `filerec.c`, `hash-tree.c` and `results-tree.c`, and includes
  none of them. Until step 1.1, `eprintf()` in `debug.h` expanded to
  `progress_printf()`, so `util.c` linked `util -> progress` with no such
  include: a `progress util` link cycle that only `nm` saw.
- **`getenv` lives in one object**: `test_hooks_load()` in `test_hooks.c`
  reads every hook once; callers get the value from the inline
  `test_hook()`. An inline `getenv` would land in every caller, and every new
  hook would fail this lint. The bare `getenv()`s left (`NO_COLOR`, the two
  always-on `DUPEREMOVE_*`) are ratchet lines.
- **The ratchet is the default build** (`TEST_HOOKS=1`, `-O2`, FORTIFY);
  another links different symbols (no hooks, more statics at `-O0`).
  - `make` writes `.build-flags-stamp`: the compile flags (minus `-Werror` and
    the version), so changing them rebuilds every object (the unit suite's
    `tests/unit/*.o` too: without it a `DEBUG=1` link mixed release unit
    objects with ASAN `src/` ones), and on line 2
    `default` or the knobs that made it another build (`DEBUG`, `SANITIZE`,
    `C`, `TEST_HOOKS`, or `CFLAGS`/`CPPFLAGS`/`HARDENING` from the caller,
    read via `$(origin)` before the `override +=`s).
  - **A target-specific flag on `$(OBJECTS)` is `private`.** A prerequisite
    inherits its parent's target-specific variables, so the stamp recorded
    `-DOANS_TEST_HOOKS` when a `src/` object reached it first and not when a
    unit object did: `make` and `make test-build` rewrote it in turn, and
    each rebuilt everything.
  - The script skips a non-default build, saying so, so `make check` works
    for a packager's `CFLAGS` and after `make SANITIZE=...`.
    **`LINT_ARCH_REQUIRED=1` turns the skip into a failure**: CI's step and
    `verify.sh` set it, so neither can pass by checking nothing.
  - Kept in `check` rather than CI-only: the stamp makes "is this the default
    build" a recorded fact, not a guess from the objects, and developers see
    a new violation before CI does.
  - Staleness is per object: each `.o` against its `.c` and every file in its
    `.d`, so a changed header makes its includers stale ("run make first").
- **Compiler independence** (checked: gcc 13, 14, 16; clang 18, 23):
  - Function-local statics: gcc names them `buf.0`, `_hs.4`; clang
    `prefetch_range.buf`, `print_detail_line._hs.62`. Numeric suffixes and
    everything before the last dot are dropped, so both give `buf`, `_hs`.
    Each stays its own symbol, so the counts agree (`report _hs 16`).
  - stdio names differ (gcc turns `printf` into `puts`/`putchar`/`fwrite`,
    clang's FORTIFY calls `__vprintf_chk`), so a `symbol <obj> stdio` line
    has no count. `sqlite3_*` and `getenv` counts are distinct names and
    agree.
  - `.L*` assembler labels are skipped (gcc's `.LANCHOR` on s390x). nm type
    `C` is not counted: common symbols need `-fcommon`.
  - **PIE vs not** (the gcc versions above were all Fedora's, non-PIE):
    Ubuntu's gcc defaults to `-fPIE`, which puts a `static const char *const
    t[]` in `.data.rel.ro`, nm type `d`, where Fedora's puts it in `.rodata`
    (`r`). CI flagged nine such tables as new globals. `relro_symbols()` asks
    `objdump -t` for the section and skips `.data.rel.ro*`; the self-test
    builds with `-fPIE`. Check a ratchet change with `CC="gcc -fPIE"` too:
    `CC` does not make the build non-default.
- `scripts/test_lint_arch.py` builds a 5-module fixture with `$CC` and plants
  each kind of violation. Add a case with every new check.
