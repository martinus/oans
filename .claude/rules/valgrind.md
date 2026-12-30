---
paths:
  - "tests/valgrind*"
  - "scripts/verify.sh"
  - "src/{run_dedupe,dedupe_queue}.c"
  - "src/dedupe.c"
  - "src/memstats.h"
  - "tests/unit/fixtures.h"
---

# Valgrind

`verify.sh` runs a smoke. Manual run:

```sh
valgrind --leak-check=full --track-origins=yes \
    --suppressions=tests/valgrind.supp ./oans -rd --hashfile=/tmp/h.db <tree>
```

- The suppressions cover only GLib/glibc thread TLS ("possibly lost" under `pthread_create`→`_dl_allocate_tls`). `definitely lost`, uninitialised values and invalid access are always real.
- `get_config_text` buffers are raw `memcpy`: zero-initialise anything `strlen`'d (`__dbfile_get_config` read an unterminated UUID).
- `make integration-valgrind` runs every `oans` call of the end-to-end suite through `tests/valgrind-wrap.sh` (`DUPEREMOVE=` it, `OANS_VG_LOGDIR=` for per-pid logs); a non-empty log in `.vglogs/` fails it. ~7× slower, so not in `check`; the CI `valgrind` job runs it on btrfs only (memory behaviour is fs-independent). It runs on every push to a PR, so do not run it here as well.
  - Under 3 minutes on 32 cores: a worker per core (`VG_JOBS`), the 95 `serial` tests too (`tests/run.py --serial-jobs`: side by side, the failures again alone). One at a time they took 9 of 14 minutes. No layout test failed side by side in the first run of all 95; the ordinary suite still runs them alone.
  - It found the `dbfile_prepare` recreate-path UAF (fixed by passing `sqlite3 **`).
- Builds with ownership checks poison what they free (0xdb, `ownership_poison()`, `dedupe-pipeline.md`): filerecs, groups, extents, blocks, tokens, reaped batches. Valgrind, ASAN and TSAN see a freed read anyway (the poison test skips there); the poison is for the plain unit build and `make mutation-replay`, where a stale read would otherwise return the old, plausible fields (valgrind missed the pushed-dext race). Release builds do not poison: a memset per free on the hot frees.
- PCRE2's JIT code reads whole vectors past a subject's NUL: match a zeroed buffer in a test (`char path[64] = ""`), or memcheck reports uninitialised values from symbol-less frames (`test_glob_any_number_of_patterns_works`).
- `OANS_BIN` and `OANS_VG_LOGDIR` are `valgrind-wrap.sh`'s: a test that sets `OANS_BIN` for a child makes the wrapper exec itself forever. Run a new test that starts oans its own way once through the wrapper.
- A forked child runs under memcheck too, and its leak check sets the exit code: it reports what the child inherited and cannot reach (the parent's GLib pool threads' blocks, `setenv()` strings), so a clean `_exit(0)` ends in `--error-exitcode` 42. An `abort()` still ends in SIGABRT, and a self-SIGKILL in SIGKILL, each after the leak report. So `in_child()` (`fixtures.h`) ends a returned body under valgrind with a marker line and `raise(SIGKILL)`; before #360, every legal run of the ownership tests read as failed in all four CI shards. The children's leak reports stay in the log and fail nothing.
  - Valgrind writes its own `vgcore.<pid>` for a guest killed by a signal, ignoring `PR_SET_DUMPABLE`; with `ulimit -c unlimited` the aborting children left 3.5 GB in the tree, which `mutate.py` then copied into its tmpfs lanes until the quota ran out. The child sets `RLIMIT_CORE` to 0.
- A run killed by a signal (SIGPIPE, a second SIGINT) dies with its SQLite handles open, and their page cache is reported as "possibly lost": mark a test that expects such a death `@requires_real_binary` (`harness.py`).
