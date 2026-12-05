---
paths:
  - "scripts/lint-arch.py"
  - "scripts/test_lint_arch.py"
  - "scripts/layers.txt"
  - "scripts/arch-violations.txt"
  - "scripts/statics.allow"
  - "Makefile"
---

# The architecture ratchet (`make lint-arch`)

- **`scripts/layers.txt` puts every module in one layer**: base ← platform ←
  {model, hashfile} ← engines ← front. Model and hashfile are peers and must
  not use each other. A module is a `src/*.c` stem, or a header-only
  `src/*.h`; `minunit.h` and `proptest.h` are excluded.
- **`scripts/lint-arch.py` checks**: include edges, link edges (`nm`), cycles
  (Tarjan, per graph), boundary symbols (`sqlite3_*` only in hashfile;
  `getenv` nowhere; stdio output only in base), `options.` reads outside
  front (per file), and mutable globals per object (nm `b d B D`).
- **It is a ratchet.** Today's violations are in `scripts/arch-violations.txt`,
  today's globals in `scripts/statics.allow`. A new one fails; a listed one
  that is gone fails too ("fixed: delete this line"); a count that dropped
  fails until you lower it. The lists only shrink.
- **Add a module**: put it in a layer in `layers.txt`. A file in no layer
  fails, and so does a listed module with no file.
- **Fix a failure**: remove the new dependency, global or call; the message
  says how. If the change is intended, edit `layers.txt` (a new allowed
  edge) or run `scripts/lint-arch.py --update` and review the diff of both
  lists in the PR. `--verbose` prints the layer map and both graphs.
- **Why `nm` and not only includes**: a macro hides a dependency.
  `eprintf()` in `debug.h` expands to `progress_printf()`, so `util.c`'s
  include edge is `util -> debug` but it links `util -> progress` (the
  `progress util` link cycle). `memstats.c` calls the `show_allocs_*()`
  that a `memstats.h` macro defines in `filerec.c`, `hash-tree.c` and
  `results-tree.c`, and includes none of them. `blocksize`, defined in
  `oans.c`, links `dbfile`, `file_scan` and `find_dupes` up to front: the
  big link cycle.
- **The ratchet is the default build** (`TEST_HOOKS=1`, `-O2`, FORTIFY):
  the hook-less build drops `getenv` and ~20 globals, so the script refuses
  a `TEST_HOOKS=0` tree (`.test-hooks-stamp`), and `make lint-arch` skips
  under `DEBUG`, `SANITIZE` or `TEST_HOOKS=0`. CI runs it right after
  "Build", for gcc and clang, never on the sanitizer legs.
- **Compiler independence** (checked: gcc 13, 14, 16; clang 18, 23):
  - Function-local statics: gcc names them `buf.0`, `_hs.4`; clang
    `prefetch_range.buf`, `print_detail_line._hs.62`. Numeric suffixes and
    everything before the last dot are dropped, so both give `buf`, `_hs`.
  - stdio names differ (gcc turns `printf` into `puts`/`putchar`/`fwrite`,
    clang's FORTIFY calls `__vprintf_chk`), so a `symbol <obj> stdio` line
    has no count. `sqlite3_*` and `getenv` counts are distinct names and
    agree.
  - `.L*` assembler labels are skipped (gcc's `.LANCHOR` on s390x).
- `scripts/test_lint_arch.py` builds a 4-module fixture with `$CC` and plants
  each kind of violation. Add a case with every new check.
