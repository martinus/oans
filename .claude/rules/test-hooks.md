---
paths:
  - "src/**/*.{c,h}"
  - "tests/integration/harness.py"
  - "scripts/lint-test-hooks.py"
---

# Test hooks

- A new `DUPEREMOVE_*` hook is one line in `OANS_TEST_HOOK_LIST` (`src/test_hooks.h`, #295), read with `test_hook(HOOK_X)`, not `getenv()`: only those drop out of `make TEST_HOOKS=0`, where `test_hook()` is NULL and `test_hooks_load()` compiles no name.
- `test_hooks_load()` reads them all once, in `main()` before any thread (and in the unit runner's `main()`). A unit test that `setenv()`s a hook calls it again (`test_interrupt.c`). It is the one object `make lint-arch` lets reference `getenv` (`architecture.md`).
- Add the name to the harness's `TEST_HOOK_VARS` too, which skips a test on a hook-less binary instead of running it with the hook ignored. `scripts/lint-test-hooks.py` (in `make lint`) flags a bare `getenv()` of a hook, a listed hook nothing reads, and any difference between the list and `TEST_HOOK_VARS`.
- CI builds the hook-less binary and fails on any hook name left in it; the lint checks that its allowlist is the two always-read names: only `DUPEREMOVE_SCAN_STATS` and `DUPEREMOVE_NO_LAYOUT_COPY` are read in every build. They are not hooks but user-facing (man page ENVIRONMENT, #368), read by `cli_parse()` into `struct options`; a new diagnostic or kill switch for users goes there, one only the suites set is a hook.
- A hook a user would want is an option, not a hook: `DUPEREMOVE_WALK_THREADS` became `--walk-threads`. Retiring one takes it out of `OANS_TEST_HOOK_LIST` and `TEST_HOOK_VARS` together; a script that must also drive older binaries (`ab-compare.py`, `bench.py`) reads their `--help` and falls back to the variable.
- A hook written through a pointer (`test_hook_uint()`) also needs an `#if OANS_TEST_HOOKS` constant, or the code behind it is not provably dead.
