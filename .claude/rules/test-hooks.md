---
paths:
  - "src/**/*.{c,h}"
  - "tests/integration/harness.py"
  - "scripts/lint-test-hooks.py"
---

# Test hooks

- **A new `DUPEREMOVE_*` hook is one line in `OANS_TEST_HOOK_LIST`**
  (`src/test_hooks.h`, #295), read with `test_hook(HOOK_X)`, **never
  `getenv()`**: only those drop out of `make TEST_HOOKS=0`, where
  `test_hook()` is NULL and `test_hooks_load()` compiles no name.
  - `test_hooks_load()` reads them all once, in `main()` before any thread
    (and the unit runner's `main()`). A unit test that `setenv()`s a hook
    calls it again (`test_interrupt.c`).
  - It is the one object `make lint-arch` lets reference `getenv`
    (`architecture.md`).
  - `scripts/lint-test-hooks.py` (in `make lint`) flags a bare `getenv()` of
    a hook, a listed hook nothing reads, and any difference between the list
    and the harness's `TEST_HOOK_VARS` (which skips a test on a hook-less
    binary instead of running it with the hook ignored). Add the name there
    too.
  - CI builds the hook-less binary and fails on any hook name left in it;
    the lint checks its allowlist is the two names below.
  - A hook written through a pointer (`test_hook_uint()`) also needs an
    `#if OANS_TEST_HOOKS` constant, or the code behind it is not provably dead.
- Only `DUPEREMOVE_SCAN_STATS` and `DUPEREMOVE_NO_LAYOUT_COPY` are read in
  every build.
