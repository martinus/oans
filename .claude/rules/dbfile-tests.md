---
paths:
  - "src/dbfile.h"
  - "src/dbfile_*.c"
  - "tests/unit/test_dbfile.c"
  - "tests/unit/test_dbfile_groups.c"
  - "tests/unit/test_dbfile_report.c"
  - "tests/unit/test_dbfile_scan.c"
  - "tests/unit/test_dedupe_load.c"
  - "src/dedupe_load.{c,h}"
  - "tests/unit/tu_dbfile.c"
---

# Fixtures and handles

- `dbfile_open_handle(NULL)` opens the shared-cache in-memory SQLite a run without `--hashfile` uses, so the `src/dbfile_*.c` need no filesystem or scan.
- All `memdb()` handles share one database; a second `dbfile_open_handle(NULL)` is not empty. Ask what a fresh hashfile answers before the test stores anything (run order: `unit-suite-layout.md`).
- An assertion on a SQLite build detail checks the linked library first: Ubuntu 22.04's SQLite 3.37.2 hands out no lookaside memory at all, so `test_dbfile_a_lookup_runs_in_the_handles_lookaside` failed the PPA's jammy build of 1.16.0 (local and CI SQLite are newer). It prints a `[skipped: ...]` line there.
- Fixtures need distinct values. `dbfile_get_run_summary` reads five error buckets by adjacent column index, so equal (0) buckets hide a dropped read. `dbfile_load_scan_config` reads both size limits through one scratch variable: delete only the additive key, or deleting `mfs = 0` (`max` silently becoming `min`) survives.
- A `perror_sqlite` + `goto out` pair (e.g. all of `dbfile_describe_file`'s survivors) is residue; the next step is a fault-injection seam.
- A read that must not turn a failed step into a default (`read_config()`): stop each step in turn with `sqlite3_progress_handler(db, 1, ...)` and allow an error or the right value (`test_dbfile_a_config_that_cannot_be_read_is_an_error`). The authorizer (`deny_each_step()`) is asked at prepare only, so it misses a statement prepared once and stepped per key.
- Test what fails silently (a vanished row, a digest from the wrong donor, a replay adopting a dead default: all exit 0). `bugs/dbfile_*.txt` put them back.
- `dbfile_store_file_info()` writes no digest, `dbfile_update_scanned_file()` does; the startup prune deletes a digest-less row. `dbfile_load_scan_config()` returns 1 when a config was stored, 0 for none (`== 0` reads success as failure). `dbfile_load_checkpoint()` copies into caller-owned buffers; a zeroed `struct scan_checkpoint` writes through NULL.
- `mu_check` (`src/minunit.h`, like `prop_check`) expands to a bare `return;`: never use it in a helper returning a value (clang refuses), and an `x && ...` guard after `mu_check(x != NULL)` is dead. Fixture-broken helpers `abort()` (`gs_hit()`, `exec()`). `mu_assert_string_eq` prints the actual value.
- `dbfile_report.c`'s size summary has two paths (sizes buffer, or one query per figure) that agree on an odd row count, so only a stale `files` count tells them apart: more rows than counted must read `files` of them (the `n < files` bound guards the buffer; a report runs beside a writer), fewer a median of 0. Sweep residue (6): `-1` -> `-2` nByte, `>`/`>=` on the largest, the `_Static_assert`, the leak of a deleted `free(sizes)`.
- "One transaction" is a count of commits: `sqlite3_commit_hook()` on the test's handle (per connection) counts one per explicit transaction and one per autocommitted statement. "After the lock" is `dbfile_get_lock_stats()`'s total moving by one, "before `BEGIN`" is `sqlite3_get_autocommit()` (`test_dedupe_sink_hashfile_*`). The sink's batching is counted the same way: zero commits before `flush()`, one after; a rollback SQLite did by itself is `exec(db, "rollback")`.
  - A sink call that kept the write lock hangs every later test that writes (`test_dbfile_*` run after these): check with `sink_lock_released()`, which frees it, so the bug block reads `caught`, not `hang`.
  - The sink tests share one static `sink_hs` (`sink_start()`, `sink_stop()`): the sink's timer thread reads it, and a test that fails returns early from `mu_check`, so a stack sink left a running timer reading a dead frame (two mutants read `hang`). `sink_start()` ends the previous sink first.
- Scan writer tests (`test_dbfile_scan.c`) read only after `scanw_close()`, through a reader opened before the writer. The memdb dies with its last handle; while a batch is open, shared cache answers other connections `SQLITE_LOCKED`, which `dbfile_query_u64()` reads as 0, so "the row is gone" would pass vacuously.

# Dedupe-phase loaders

Two levels: `test_dbfile.c`'s `*_rows_come_*` tests log the bare row stream of the loaders (no model), with fixtures where ids, generations, rowids and offsets disagree so every weaker `order by` fails. The tree-building tests are in `test_dedupe_load.c`; they need `memdb()` and `mkfilerec()`/`free_all_filerecs()` together.

- `test_dbfile_groups.c` holds the whole-file pass against a model in C on a random hashfile, from both sources of groups (`groups_open(..., few)`) and with several chunk sizes; create the search indexes, or the walk is a sort and its bugs hide (`hashfile-sqlite.md`). A lookup saved shows in no row: count `SQLITE_STMTSTATUS_VM_STEP` of the statement, or the cache hits (`gp_cost()`).
- The whole-file pass elects the target by `FILES_TARGET_ORDER` (#197, `dedupe-seq.md`), from scan-time columns so every run elects the same target. Members load at `poff = 0` and skip `plan_cull_by_poff()` (#186).
- The winner must be one only the real ranking picks. A lowest-id, tidiest, oldest winner also passes a pre-#197 `min(id)` election; in the tie-break case, names, inos and ids ascending together pass a comparator with no tie-break.
- Row order is the election: the target, then the others by id (`read_group()`), `insert_extent_list_free()` appends, `dedupe_extent_list()` takes `list_first_entry()`. Guard that, not a marker: `de_anchored` was written, never read, and removed (#237); a reader for it would restore the per-pass re-election #197 removed. `test_whole_file_dupes_load_at_poff_zero` and `test_the_whole_file_target_prefers_readonly_then_fewest_extents` catch a lost order.
- String literals are not mutated, so `GET_DUPLICATE_*` SQL is guarded only by `bugs/dbfile_schema.txt` (`open_handle()` prepares every statement) and `bugs/dbfile_int.txt` (the shared `EXTENTS_OLDER_COPY` and `FILES_TARGET_ORDER`). Dropping the anchor-first `n` from `GET_DUPLICATE_BLOCKS`' `order by` was caught by no test until the row test.
- A helper must be able to fail: `target_of()` wrapped `list_first_entry()`, which never returns NULL (an empty list gives a head-derived pointer), so `mu_check(t != NULL)` held whatever the loader did.
