---
paths:
  - "Makefile"
  - ".github/workflows/**"
  - "scripts/lint-build-flags.py"
  - "src/log.h"
  - "src/ownership.h"
  - "packaging/debian/rules"
---

# Build flags: WERROR must not drop -O2

- A variable with the `override` origin ignores every later ordinary assignment, wherever it sits. `ifdef WERROR` did `override CFLAGS += -Werror`, so `CFLAGS += -O2 $(HARDENING)` vanished and every CI job (`.github/workflows/ci.yml` sets `WERROR: 1`) tested `-O0`. Hence `override CFLAGS += $(OPT) $(HARDENING)`, `OPT ?= -O2`: an override also beats the caller's CFLAGS, so a caller wanting another level passes `OPT=` (the mutation lanes pass `OPT=-O0 HARDENING=`, `mutation-testing.md`). (17 of the then `dbfile.c`'s 1,879 mutants differed between `-O0` and `-O2`: `mutation-testing.md`.)
- A packager's `CFLAGS` (rpm's `%{optflags}`, dpkg-buildflags, makepkg) replace `CFLAGS ?=`, which holds only what a distro may drop: warnings, `-ggdb`. A flag the build needs (`-std=gnu11`, `-MMD -MP`) goes in the `override CFLAGS +=` line; in `CFLAGS ?=` it vanished from every distro build (#439, #440). Packages pass `OPT= HARDENING=` so the distro's `-O` and `_FORTIFY_SOURCE` level stand.
- gcc with `-flto` (Fedora's `%{optflags}`) found a `-Wmaybe-uninitialized` (`fd` in `__scan_file()`) the plain `-O2` build did not; build once with a distro's flags after touching a `_cleanup_` variable. gcc 13 with `-flto` (Ubuntu 24.04's dpkg-buildflags) also reads a callee's NULL test (`pscan_set_file()`) as "may be NULL" and warns `-Wstringop-overflow` on the caller's next store through the pointer (`test_progress.c`, #445): `mu_check()` it non-NULL first.
- `packaging/debian/rules` passes `OPT= HARDENING=` and `VERSION=` to every make call, so `dpkg-buildflags` decide the `-O` and fortify level (`packaging/debian/README.md`); renaming either variable silently brings back `-O2 -D_FORTIFY_SOURCE=2`. `scripts/ppa-upload.sh --no-sign --check` keeps each series' build log and `-dbgsym` package for `DW_AT_producer`.
- `scripts/lint-build-flags.py` compares the `-O` level of `make -Bn` with and without `WERROR`, with `WERROR` scrubbed from env and `MAKEFLAGS` for the plain run (CI exports it). `-Bn`, not `-n`: on a built tree `make -n` prints nothing and passes vacuously. Only `WERROR=1`/`yes`/`true` enable it (`ifdef` matched `WERROR=0`); the lint asserts that too.
- Diagnose from the binary: `readelf --debug-dump=info ./test | grep DW_AT_producer` shows each TU's real flags. Object sizes mislead.
- `src/log.h` macros `dprintf`/`vprintf` shadow libc names that glibc's `bits/stdio2.h` makes macros under `_FORTIFY_SOURCE`, so clang + WERROR + `-O2` fails on `-Wmacro-redefined`. They `#undef` first; renaming them is a tree-wide change for its own commit.
- Gate a build-flag change under both compilers: `CC=clang WERROR=1 make`. The local clang build (sanitizer leg) is `-O1` without hardening.
- `-Wformat-truncation` needs optimization; spell a deliberate truncation's bound in code, not a comment.
- CI's gcc reports `-Wmaybe-uninitialized` where the local Fedora gcc does not: an out-parameter set only on paths it cannot prove are taken (`scan_walk_next()`, #420; the local gates passed). Initialize the variable.
- `-Wmissing-prototypes -Wmissing-variable-declarations`: a symbol no header declares is `static`. Unit tests reach statics by `#include`ing the source (`unit-suite-layout.md`), never by an `extern` in a `.c` file. `suite.h`'s `MU_TEST` declares the test before defining it.
- `make check-headers` (in `lint`) compiles each `src/*.h` alone: a header includes what it uses, so a module can move without its includers' order.
- Optimized, the suite is ~2× faster (soak 221 s → 109 s); ~0.85 s startup is fixed.
- `OANS_OWNERSHIP_CHECKS` (`src/ownership.h`, `dedupe-pipeline.md`) is defined by the Makefile's `OWNERSHIP_CHECKS` for `DEBUG=1`, every `SANITIZE=` build, and always for `tests/unit/*.o`, so the sources the suite `#include`s (`TEST_INLINED`) are checked in every build of it, mutation lanes included. Release objects compile the checks to nothing: compare `objdump -d` per function before and after, with `__LINE__` immediates masked. A check belongs in a source the suite `#include`s, and a struct it touches keeps its layout either way. `make check-headers` compiles every header with and without it.
