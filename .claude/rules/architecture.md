---
paths:
  - "scripts/lint-arch.py"
  - "scripts/test_lint_arch.py"
  - "scripts/layers.txt"
  - "scripts/arch-violations.txt"
  - "scripts/arch-accepted.txt"
  - "scripts/statics.allow"
  - "docs/architecture.md"
  - "Makefile"
  - "src/cli.{c,h}"
  - "src/opt.h"
  - "src/oans.c"
---

# The architecture ratchet (`make lint-arch`)

## Layers

- `scripts/layers.txt` puts every module in one layer: base ← platform ← {model, hashfile} ← engines ← front. Model and hashfile are peers and do not use each other; they meet in engines (`dedupe_load.c` builds the model from the rows `dbfile_each_dupe_*` hand a callback, and writes what the dedupe workers report). A module is a `src/*.c` stem or a header-only `src/*.h`; `minunit.h` and `proptest.h` are excluded.
- Engines report through sinks, not by calling SQL or output code: `hash_sink` (`hash_core.h`), `dedupe_sink_ops` (`dedupe_sink.h`), the log sink. The table comes in as an argument, like `dedupe_io_ops` (`dedupe_io.h`). An allowed edge (`run_dedupe -> dbfile` was one) is not a listed violation, so removing it changes neither list: check the graph with `--verbose`.
- Add a module: put it in a layer in `layers.txt`. A file in no layer fails, and so does a listed module with no file.
- `oans.c` is `main()` and `run()` only (step 5.2). The modes and phases are front modules beside `cli.c`: `report.c` (`-L`, `--stats`, `--history`, `--json`, `--prune-block-hashes`, help, version, the scan summary), `scan_config.c` (storing and replaying the scan config), `hashfile_admin.c` (`-R`, stdin lists), `dedupe_driver.c` (the scan and dedupe phases `run()` calls). `report.c` is the one front module that prints through stdio (`symbol report stdio`, accepted); the others print through `log.h`, which is not stdio, or call it. Output for a new mode goes in `report.c`, not into a new ratchet line.

## The frozen config (step 5.1)

- `cli_parse()` (`src/cli.c`) turns argv into a `struct run_request`: the `struct options`, the mode, the operands, the user's excludes. `main()` (`open_scan()`) applies the replay (`replay_scan_config()`, `scan_config.c`) and `apply_storage_defaults()`, then calls `run()`, which takes it `const`. There is no global `options`.
- Each layer gets a slice built from the frozen config, passed as an argument and kept beside the state it already had (`struct filescan`'s `params`, `search.params`), so no new global:
  - `config_scan_params()` → `filescan_init()` (`struct filescan_params`, whose `hash` is the `struct hash_params` `scan_hash_start()` takes);
  - `config_search_params()` → `extents_search_init()` (`struct search_params`);
  - `cfg->dedupe_threads` → `dedupe_phase_begin()`;
  - `struct dbhandle`'s `inmem`, set at open from the filename.
- Enforced: `opt` is a front module, so an `opt.h` include below front is an include violation; `options.` outside front fails the options check; a new global named `options` fails statics. Inside front the compiler enforces it: `run()` and its callees see `const struct options *`.
- A new option: a field in `struct options`, parsed in `cli_parse()`. A lower layer that reads it gets a field in its slice, filled in `config_*_params()`. `test_cli.c` checks that every slice field comes from the frozen config, not from the command line alone.
- A flag only `main()` reads (`no_color`, `normal_priority`) goes in `struct run_request`, not `struct options`: no layer below sees it, and the stored scan config has nothing to leave out.

## `scripts/lint-arch.py`

- Checks: include edges (comments stripped), link edges (`nm`), cycles (Tarjan, per graph), boundary symbols (`sqlite3_*` only in hashfile; `getenv` only in `test_hooks.c` and `cli.c`; stdio output only in base), `options.` reads outside front (per file), and mutable globals per object (nm `b d B D`, counted per name).
- It is a ratchet: today's violations are in `scripts/arch-violations.txt`, today's globals in `scripts/statics.allow`. A new one fails; a listed one that is gone fails ("fixed: delete this line"); a count that dropped fails until you lower it. The lists only shrink. A counted line without its count is an error, because it would ratchet nothing.
- `scripts/arch-accepted.txt` holds the violations that are no debt, each with a `# reason` on its line (#369): the vendored rbtree headers' include cycle, `report.c`'s stdout. Checked like the debt list (a stale or grown one fails); `--update` never writes it, so `arch-violations.txt` can reach zero. A new accepted line is a decision for the PR's reviewer, not a way to silence the lint.
- Fix a failure by removing the new dependency, global or call; the message says how. A lower layer that needs a figure from a higher one takes it as an argument: `print_mem_stats()` (base) gets the model's counters (`struct alloc_stats`, listed by `model_mem_stats()` in `results-tree.c`, the one model module that links the other two without a cycle) and SQLite's heap figures (`dbfile_memory_usage()`) from its callers, not by calling up (#366). If the change is intended, edit `layers.txt` (a new allowed edge) or run `scripts/lint-arch.py --update` (it keeps each surviving line's `# reason`), and review the diff of both lists in the PR. `--verbose` prints the layer map and both graphs.
- `nm` and not only includes, because a macro hides a dependency: until #366, `memstats.c` called the `show_allocs_*()` that a `memstats.h` macro defined in `filerec.c`, `hash-tree.c` and `results-tree.c`, and included none of them; the `printf` in that macro was also what flagged those three for stdio, not `eprintf()`'s `stderr` (a data symbol the stdio check does not count). Until step 1.1, `eprintf()` in `debug.h` expanded to `progress_printf()`, so `util.c` linked `util -> progress` with no such include: a `progress util` link cycle only `nm` saw.
- `getenv` lives in two objects: `test_hooks.c` (hook mechanics: `test-hooks.md`), and `cli.c`, whose `cli_parse()` reads the user-facing variables (`NO_COLOR`, `DUPEREMOVE_SCAN_STATS`, `DUPEREMOVE_NO_LAYOUT_COPY`, #368) into the config, passed down like an option (`no_color`, `options.scan_stats`, `filescan_params.layout_copy`). An inline `getenv` would land in every caller. A new user-facing variable: read it there, document it in the man page's ENVIRONMENT.
- `scripts/test_lint_arch.py` builds a 6-module fixture with `$CC` and plants each kind of violation. Add a case with every new check.
- `docs/architecture.md` (for contributors) holds the layer graph `--mermaid` prints, between two marker comments. `make lint` fails when it differs (`--check-doc`, sources only, so it runs before `make` as CI's lint step does); `make arch-doc` rewrites it. It is drawn from the include graph, so the full check fails a cross-layer link edge no include matches. Keep the doc's prose true when you move code it names.

## Globals: caller-owned or singleton (#373)

- State one run, scan or phase owns is a struct the caller owns and passes in, never a global: `struct filescan` (`walk`, `hash`, `stats`, `layout`, `lock`, `subvols`; `scan-walk.md`), `struct dedupe_driver` (`main()`), `struct dedupe_phase` (`stream_duplicates()`), the `-R` run (`struct rm_run`). The hashfile handle is an argument (`dedupe_sink_hashfile(db)`); there is no current-handle global. A callback reaches such state through a context argument, not a static.
- What stays in `statics.allow` is process-wide by nature. Each kind, and why:
  - `interrupt`: signal state (`caught_signal`, `reported`, and the `test_signal`, `limit_*`, `tick_*`, `file_raise_done` hook state). A signal handler takes no argument.
  - `term`: the `col_*` escape strings, set once from the terminal and `NO_COLOR`.
  - `log`: `verbose`, `quiet`, `debug`, `log_sink`. Every module prints; a context through every call buys nothing.
  - `progress pstate`, `oans stdbuf`: reasons on their lines.
  - `util timer_start`: the process start time `elapsed_seconds()` measures from.
  - `test_hooks test_hook_values`: the environment, read once (`test-hooks.md`).
  - `threads`: `spawn_fail_hook` (a test hook, read once) and `warned` (a once-per-process warning).
  - `dbfile_core io_mutex` and its `iolock_*` counters: one write lock for every connection the process opens to the hashfile (scan writer, main handle, pool handles, the shared-cache in-memory db), so it cannot belong to one handle. `iolock_mine` is `__thread`, each thread's share of the counters.
  - `dbfile_core subjournal`: `dbfile_init()`'s process-wide SQLite setup, set once in `main()`: the sub-journal setting and the default VFS that splits a sub-journal's writes, which SQLite keeps a pointer to (`hashfile-sqlite.md`).
  - `dbfile_schema hashfile_rebuilt`: set by whichever connection first brands a new file, read by the end-of-run vacuum on another handle.
  - `csum blocksize`: the run's block size, read across the model and the dedupe engine; a slice would touch every reader, not a mechanical move.
  - `dedupe cached`: the one filesystem's block size (one filesystem per run, `roots-and-paths.md`), cached atomically for every worker.
  - `exclude excludes`: built from the command line and the stored config before the scan exists, compiled once, then only read by walkers.
  - `filerec` registry (`filerec_head`, `filerec_by_fileid`, `num_filerecs`, `filerec_fd_mutex`): the model's one table of files, walked by the block-hash search and freed by `filerec_free_unreferenced()`.
  - `find_dupes search`, `search_delay_us`: the partial-mode search, whose pool the dedupe queue's #123 check reads with no context (`extents_search_idle()`). `find_dupes db` is a `__thread` handle, one per worker.
  - `allocs_*` (`filerec`, `hash-tree`, `results-tree`): process-wide allocation counters for `print_mem_stats()`.
  - Per-thread scratch: the `_hs`, `_gu`, `_hd`, `_str` buffers behind `pretty_size()`-style macros, and `dedupe buf`. Each call site owns one `__thread` buffer, so they are not shared state.
- A new global: if it belongs to one run, scan or phase, make it a member of the struct above that owns it. Only a kind in this list gets a `statics.allow` line.

## Which build it reads

- The ratchet is the default build (`TEST_HOOKS=1`, `-O2`, FORTIFY); another links different symbols (no hooks, more statics at `-O0`).
- `make` writes `.build-flags-stamp`: line 1 the compile flags (minus `-Werror` and the version), so changing them rebuilds every object, `tests/unit/*.o` too (without that, a `DEBUG=1` link mixed release unit objects with ASAN `src/` ones); line 2 `default` or the knobs that made another build (`DEBUG`, `SANITIZE`, `C`, `TEST_HOOKS`, or `CFLAGS`/`CPPFLAGS`/`HARDENING` from the caller, read via `$(origin)` before the `override +=`s).
- A target-specific flag on `$(OBJECTS)` is `private`: a prerequisite inherits its parent's target-specific variables, so the stamp recorded `-DOANS_TEST_HOOKS` when a `src/` object reached it first and not when a unit object did, `make` and `make test-build` rewrote it in turn, and each rebuilt everything.
- The script skips a non-default build, saying so, so `make check` works for a packager's `CFLAGS` and after `make SANITIZE=...`. `LINT_ARCH_REQUIRED=1` turns the skip into a failure: CI's step and `verify.sh` set it, so neither can pass by checking nothing.
- It stays in `check`, not CI-only: the stamp makes "is this the default build" a recorded fact, not a guess from the objects, and developers see a new violation before CI does.
- Staleness is per object: each `.o` against its `.c` and every file in its `.d`, so a changed header makes its includers stale ("run make first").

## Compiler independence (checked: gcc 13, 14, 16; clang 18, 23)

- Function-local statics: gcc names them `buf.0`, `_hs.4`; clang `prefetch_range.buf`, `put_details._hs.62`. Numeric suffixes and everything before the last dot are dropped, so both give `buf`, `_hs`. Each stays its own symbol, so the counts agree (`report _hs 16`).
- stdio names differ (gcc turns `printf` into `puts`/`putchar`/`fwrite`, clang's FORTIFY calls `__vprintf_chk`), so a `symbol <obj> stdio` line has no count. `sqlite3_*` and `getenv` counts are distinct names and agree.
- `.L*` assembler labels are skipped (gcc's `.LANCHOR` on s390x). nm type `C` is not counted: common symbols need `-fcommon`.
- PIE vs not (the gcc versions above were all Fedora's, non-PIE): Ubuntu's gcc defaults to `-fPIE`, which puts a `static const char *const t[]` in `.data.rel.ro`, nm type `d`, where Fedora's puts it in `.rodata` (`r`); CI flagged nine such tables as new globals. `relro_symbols()` asks `objdump -t` for the section and skips `.data.rel.ro*`; the self-test builds with `-fPIE`. Check a ratchet change with `CC="gcc -fPIE"` too: `CC` does not make the build non-default.

## Revisiting C (#374)

- The plan kept oans in C; Rust is worth a new look only if the ownership checks (`src/ownership.h`, `OANS_OWNERSHIP_CHECKS`, #360) keep firing in new places.
- When one fires outside a unit test built to trip it (CI, a sanitizer leg, a user report), add a line here: date, rule (L1-L6), module, the bug and its PR.
- Revisit on 2027-06-07 or at the fifth firing, whichever is first; a recorded "no" is a valid outcome. `scripts/layers.txt` would be the module plan for a port.
- Firings so far: none.
