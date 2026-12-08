---
paths:
  - "src/dbfile*.{c,h}"
  - "src/dedupe_load.{c,h}"
  - "src/file_scan.c"
  - "src/scan_seen.c"
  - "src/scan_hash.c"
  - "src/layout_copy.c"
  - "src/prune.{c,h}"
  - "tests/unit/test_prune.c"
  - "src/tsan.h"
  - "scripts/bench-queries.py"
  - "tests/integration/test_wal_checkpoint.py"
  - "tests/integration/test_write_failure.py"
  - "tests/integration/test_hardlinks.py"
---

# Layer boundary

- Only `src/dbfile*.c` speak SQL. `struct dbhandle` is opaque in `dbfile.h`; its `sqlite3 *`, `struct stmts` and the raw-handle helpers (`dbfile_query_u64`, `dbfile_begin_trans`, `sqlite3_stmt_cleanup`) are in `dbfile_int.h`. Callers get functions on `struct dbhandle *` (`dbfile_get_config`, `dbfile_group_begin`/`_commit`, `dbfile_memory_usage`). Report queries are in `dbfile_report.c` (returns plain data, never prints); the scan writer is `dbfile_scan.c`.
  - The unit suite's `suite.h` includes `dbfile_int.h`: fixtures run raw SQL.
- One file per subject, `dbfile_core.c` at the bottom:
  - `_core`: the process-wide write lock, transactions, `dbfile_query_u64`, close; calls no other `dbfile_*.c`.
  - `_schema`: opening a handle (identify, pragmas, tables, check) and `open_handle()`'s statement table, SQL included. `open_handle()` in `_core` made `_core` <-> `_schema` a `lint-arch` link cycle (`dbfile_query_u64`).
  - `_store`: one file's rows. `_load`: pass loaders and the work estimate. `_history`: `config` table, scan config, `run_history`. `_maint`: search indexes, removing files' rows, `VACUUM`.
  - A static two files need loses `static` and is declared in `dbfile_int.h` (`read_config`, `load_string_rows`, `hashfile_rebuilt`), as are shared SQL fragments (`FILEDUP_MEMBER`, `EXTENTS_OLDER_COPY`; bug blocks in `bugs/dbfile_int.txt`).
  - All are `#include`d into `tu_dbfile.c` (and listed in `TEST_INLINED`): one TU, so two files' statics must not share a name.
- Pass loaders hand over rows, not model objects. `dbfile_each_dupe_file`/`_extent`/`_block` and `dbfile_get_file_row` pass plain `struct dbfile_*_row`s to a callback in the query's order (pointers valid during the call only; a nonzero return stops the walk and is returned). `dedupe_load.c` (engines) builds filerecs and trees from them, so no `dbfile_*.c` includes a model header (step 2.3; `lint-arch`). It also holds the dedupe workers' write side, `dedupe_sink_hashfile` (`dedupe-pipeline.md`). An indirect call per row measured within noise of the inlined loop.
  - `struct block_csum`/`extent_csum` (stored hash rows) are in `csum.h`, shared by hashing core and store: `dbfile.c` including `file_scan.h` for them was the `dbfile dbfile_scan file_scan` include cycle.

# Connections

- `cache_size = -65536` (64 MB, `DB_CACHE_KB_DEFAULT`) on every connection (listing, writer, dedupe loader; the search pool gets `DB_CACHE_KB_SEARCH`; walkers open none) dominates peak RSS. 256 -> 64 MB was perf-neutral, 16 MB ~3% slower: 64 MB is the floor; do not raise it without a measurement. Unexplored: per-handle cache and the seen-inode set (16 B/slot, `scan-walk.md`) memory.
- One batched read transaction, refreshed ~10 s, not one per file (`F_SETLK` ~2/file -> ~800 total, ~24% faster); the writer uses the same cadence. Reader and writer are separate connections (`db` vs `wdb`/`scan_writer`).

# Scan writer units (#274)

- Use the scan writer only through `scanw_unit()` (`dbfile_scan.c`); no caller writes a begin/end pair. It takes the write lock, runs the optional `ops->locked` (may decline), opens the unit, runs `ops->work`, keeps or rolls back by its return, commits when due (`ops->commit`: now), unlocks. Hand pairing at nine sites was review-only (the file row's rename failure once left a unit open).
- `scanw_units()` runs several units under one take of the lock: the consumer's file rows, `ROW_BATCH_MAX` (16) at a time (`row_batch_flush()`, `file_scan.c`), since one take per file queued it behind 32 csum workers (`scan-walk.md`). Each row is still its own unit; once the batch is lost the rest return -1 and the consumer queues none of that batch's ids.
  - The units share one `SAVEPOINT` (`units_together()`) while none fails. When a unit's work fails, the rollback takes the units before it too, and all of them run again alone, one `SAVEPOINT` each, so the failure still drops its own unit only. So `ops->locked` and `ops->work` may run twice and must leave what they write from as they found it: `file_done_work()` once zeroed the staged extent and block counts as it stored them, and a second run would write the digest without the rows (`test_a_hash_batch_written_again_keeps_every_files_rows`). A commit unit always runs alone.
  - The csum workers write their files' final units (`file-done`) the same way, `HASH_BATCH_MAX` (16) or `HASH_BATCH_BYTES` (1 MiB) at a time per worker (`done_batch_flush()`, `scan_hash.c`; flush points in `scan-walk.md`). Each unit sets its own `kept` in its work: what follows a write (layout donor, ETA calibration, interrupt hook) goes by `kept && !lost`, never by `scanw_units()`'s return, which is the first failure of any unit.
- A failed write drops one unit, never the batch: each unit (row, block flush, checkpoint, final digest) ends up in a `SAVEPOINT` of its own when it fails. A whole-batch rollback lost queued row ids and reused `files.id` (`INTEGER PRIMARY KEY`): one file's digest on another's row, exit 0.
- If SQLite drops the transaction itself (failed `COMMIT`, `SQLITE_FULL`/`SQLITE_IOERR`; `sqlite3_get_autocommit()`), `batch_lost()` stops walk, listing and csum workers; exit 1, the next run rehashes.
- Unit statements are prepared once per writer (`sp_exec()`; `sqlite3_exec()` of `SAVEPOINT`/`RELEASE` text cost 8% wall). Finalize them before closing the writer, or the close fails as busy.
- A nested unit aborts (`unit_thread` guard before the lock): the write lock is not recursive, so it would hang the scan.
- `scanw_set_stats()` (`DUPEREMOVE_SCAN_STATS`) times commits and checkpoints. It counts SQLite's autocheckpoints by replacing the connection's WAL hook with one that does the same (passive checkpoint once a commit leaves `wal_autocheckpoint` frames, read at set-up): a later `PRAGMA wal_autocheckpoint` on that connection would put SQLite's hook back. Pinned by `test_scanw_stats_autocheckpoint_from_the_threshold_on`. `wal-frames max` is the largest WAL a checkpoint found (`pnLog`), not a sum: `pnCkpt` counts every frame checkpointed so far, including those an earlier call copied, so summing it counted them twice (the branch's first version did).
  - Cold `many` (250k files, 70 MB hashfile): 2 commits per run, the listing's 10 s refresh (`scanw_checkpoint()`, 140-165 ms with a ~45 ms autocheckpoint, ~12k cache pages written by the hold) and the close's (60-80 ms); no cache spills. Under 0.25 s of a 5 s run: moving them off the hot path buys nothing.
- A unit's `SAVEPOINT` keeps the original of every page it changes in a sub-journal, in memory up to `SQLITE_STMTJRNL_SPILL` (64 KiB). One unit past that (a B-tree rebalance, `balance_nonroot`) turns it into a temp file for the rest of the transaction, in the directory SQLite picks from the environment (`SQLITE_TMPDIR`, then `TMPDIR`, then `/var/tmp`; btrfs here), so every later unit's `subjournalPageIfRequired()` is a `pwrite()` through the file system (btrfs's buffered write: `btrfs_delalloc_reserve_metadata`, `balance_dirty_pages`) under the write lock. The cause of the slow-hold runs (holds 11 -> 20-28 µs, the lock saturates; `scan-walk.md`): those stacks showed in `perf record -g` of slow runs only, and a 128 KiB threshold that spills 10 times per cold `many` held the lock 49 µs per file instead of 8.5. `PRAGMA temp_store = MEMORY` on the writer kept it in memory (no slow run in 11, ~9% likely by chance at a 1-in-5 rate) but cost ~1 µs per hold (1 KiB journal chunks instead of 64 KiB): +2.5% pool wall on the fast runs.
  - `dbfile_init()` (each `main()`, before anything calls SQLite: SQLite refuses the setting once initialised) sets `SQLITE_CONFIG_STMTJRNL_SPILL` to 1 MiB for the process, so a sub-journal stays in memory up to that, in one chunk of that size. A batch's shared `SAVEPOINT` needs it: 16 file rows outgrew 64, 128 and 256 KiB (spills to `/var/tmp`; at 128 KiB 49 vs 8.5 µs of hold per file, at 256 KiB the consumer's row write 1.0 -> 2.7 s; 0 spills at 1 MiB). Without it (`dbfile_subjournal_in_memory()` false) the writer gives every unit its own `SAVEPOINT`, as before. `temp_store = MEMORY` (or a threshold of -1) instead made the shared `SAVEPOINT` slower than none (9.8 vs 8.8 µs per file): its 1 KiB chunks, and no bound on memory.
  - A positive threshold above 128 KiB needs `dbfile_init()`'s default VFS (`subjournal_open()`, SQLite's own with `xOpen` wrapped): a sub-journal that outgrows it copies itself to its file one chunk per write, and the unix VFS writes at most 128 KiB per call (`seekAndWriteFd()` masks the length with `0x1ffff`, SQLite 3.54.1). The chunk went out short, the next write was empty, and SQLite answered `SQLITE_FULL`, losing the batch: a resumed 256 MiB file at `-b 4096` (`test_progress_tty.py`) had a unit past 1 MiB. A sub-journal's file gets its own methods with `xWrite` split into 64 KiB writes; pinned by `test_scanw_a_unit_whose_subjournal_spills_still_writes`. The VFS keeps the real one's `pAppData` (the unix VFS's locking finder).
- Fault seam `scanw_set_fault()` fails the Nth BEGIN, SAVEPOINT, RELEASE, ROLLBACK, COMMIT or `scanw_fault_point()` (optionally rolling the transaction back first). A shared `SAVEPOINT` counts once; when its units run again alone, `units_together()` rewinds the count, so the same unit fails again (without it `DUPEREMOVE_WRITE_FAIL_AT` failed no file). `DUPEREMOVE_WRITE_FAIL_AT=N` / `_LOSES_BATCH` is the fault point in the final digest unit, pinned by `test_write_failure.py`; each step by `test_dbfile_scan.c` and `bugs/dbfile_scan.txt`.

# What a scan write costs

- Profile (`scripts/perf-scanw.py`, `performance.md`; 7950X, cold `many`, 32 hashers, ~8 µs of hold per new file, before the changes below): under `scanw_units()` the consumer's samples were the files upsert 71% (B-tree seeks 12, malloc/free 9, sub-journal 9, VDBE 7, `balance` 6, page faults 6, halt/reset 5, page fetch 5, cell insert 4), two deletes 18.5% and SAVEPOINT/RELEASE 6%; the workers' were the extent insert 50%, the digest update 34% and SAVEPOINT/RELEASE 9%.
- Statements per new small file: the consumer's SAVEPOINT, upsert, RELEASE; the worker's SAVEPOINT, one extent insert, the digest update, RELEASE. The consumer also deleted the file's hashes by id when the id was 0 (`file_row_work()`'s test was `mtime || size`, true for every listed file): 0.12 s of 250k files' row writes (8.3 -> 7.7 µs of hold per file). Only a row from an earlier run (`id != 0`) has hashes to drop.
- The writer's connection has a lookaside of `SCAN_WRITER_LOOKASIDE_SLOTS` (512 × 1200 B; `dbfile_open_scan_writer()`, set in `__dbfile_open_handle()` before anything allocates, or SQLite refuses). The default (40 slots) is all held by the ~40 prepared statements (`SQLITE_DBSTATUS_LOOKASIDE_USED` 123 of 123), so each statement's cursors and registers went to `malloc()` (6.0M lookaside misses on cold `many`), each under SQLite's global memory mutex (`SQLITE_CONFIG_MEMSTATUS`, needed by `show_mem_stats()`). Misses: 200 slots 1009, 300 slots 285, 500 slots 0. 8.1 -> 7.4 µs of hold per file. Only the writer: the search pool opens one connection per thread, and SQLite fills every slot at set-up. Pinned by `test_scanw_units_run_in_the_writers_lookaside`.
- The batch's units share one `SAVEPOINT` (above): one SAVEPOINT/RELEASE per batch, and a page several units change goes to the sub-journal once. 9.5 -> 8.6 µs of hold per file (workers' holding 0.96 -> 0.81 s, consumer 1.13 -> 1.06 s).

# Long readers block WAL checkpoints (#261)

The WAL restarts only after a checkpoint copies all of it, and nothing newer than an open snapshot is copied (an 8 TB image gave a 513 GB WAL). For the listing read transaction and any new long-lived reader:

- End it when the walk ends, not when hashing does.
- End it when the consumer waits > `COMMIT_INTERVAL_SEC` in `walk_fileq_wait()` (under `walk_fileq_pop()`); refreshes happen only when a file arrives.
- Commit the write batch between old and new snapshot (`scan_read_tick()`).
- The first rule is pinned by `test_wal_checkpoint.py` with `DUPEREMOVE_CHECKPOINT_PAUSE=N` (SIGSTOP at the Nth hash checkpoint); the hook first waits for the walk to end, or CI flakes.
- Wrap every GLib hand-off call in `src/tsan.h`: a missing `g_async_queue_timeout_pop()` made every hand-off a race (exit 66), and so did a missing `g_cond_wait_until()` (the csum workers' wait for work: every pop after a timed wait raced the push). `oans_tsan_init()` (both `main()`s) keeps no idle pool threads: GLib reusing one for the next pool raced on Ubuntu's glib only (#353).

# Query shape (#260, #265, #270)

- Never build an `IN (...)` or `DISTINCT` set from an unsorted, tree-sized row stream (#260): the temp B-tree rewrites ~a page per row (20.6 GiB for a 450 MiB hashfile); `PRAGMA temp.cache_size` does not reach it and `temp_store=memory` grows RAM with the window. Use `GROUP BY` (sequential sorter runs) and probe older members per group via the digest index.
- Pass loaders read the window once (#265): `GET_DUPLICATE_BLOCKS`/`_EXTENTS` group it in `g0` and find each anchor (lowest earlier-pass rowid) with one probe; rows come from the window's files (`cross join`, files outer) plus anchors by rowid.
- Row order is part of the contract (loader comments). Pinned by `test_extent_groups_spanning_passes_load_with_their_older_member` (new member has the lower id, like a resumed file, #159).
- No `AS MATERIALIZED`: fails on SQLite < 3.35 (Debian 11, Ubuntu 20.04, RHEL 8); same plan without it.
- Pre-analysis (#270): `COUNT_*_WORK_SINCE` (`dbfile_load.c`) groups new rows and probes once per group; `_ALL` (`seq_lo == 0`) has no window, no probe. Benchmark with `scripts/bench-queries.py` (`performance.md`).
  - `group by +f.digest` in `_SINCE`, or SQLite walks the whole digest index (3 s instead of 0 on 2M files).
  - `count(w), sum(w)` over a NULL-giving `case`, not a `where` on the group (pushed into the subquery, probes twice).
  - `?1` appears in every form (always bound); `_ALL` writes `?1 > 0`.
  - `EXTENTS_OLDER_COPY` is the one definition of an older extent copy, shared by anchor probe and estimate (like `FILEDUP_MEMBER`); copies drift and the bar stops short or waits at 99%.

# Files and rows

- Do not hand-delete `.hashfile-wal`/`.hashfile-shm`. They inherit the db mode: `precreate_hashfile()` makes a new hashfile 0600 before `sqlite3_open_v2()`; an empty one (`touch`ed, `file:` URI) is chmod'ed on `HASHFILE_NEW` from `dbfile_identify()`, before the WAL pragma. Never chmod a hashfile with data on open.
- Hardlinks: `INSERT OR REPLACE` on `UNIQUE(ino, subvol)` can cascade-delete other links' rows; the scan's seen-inode set (`scan_seen.c`) guards it (else the hashfile can empty with exit 0). Keep the regression test (`test_hardlinks.py`).
- Pruning stays stat-based: `prune_missing_files()` (`prune.c`, engines) drops rows whose path `stat()`s ENOENT or ENOTDIR (any other errno keeps the row), then `dbfile_maybe_vacuum` at >=25% free. Never "delete rows not walked": subdir scans and shared hashfiles would lose out-of-scope files. Pinned by `test_prune_is_stat_based_not_scope_based`.
  - The hashfile side does no filesystem I/O: it hands over `{id, filename}` rows (`dbfile_each_file_path()`, table order, statement finished before it returns) and removes the collected ids (`dbfile_remove_file_ids()`). The stat()s and the gone-directory climb are `prune.c`'s; `test_prune.c` drives them through the static `prune_missing()` with a stand-in stat, so every errno and the stat() count are tested without a filesystem.
  - The seen-oracle is the iterator's `skip(id, skip_ctx)` (the context is the scan's `struct scan_seen`, `scan_seen.c`), asked before the name is read: reading every name and filtering in the callback cost 15% more instructions on a 420k-file hashfile with nothing deleted.
  - Rows below the highest gone directory found so far (adjacent rows, whole subtree) are not `stat()`ed.
  - A removal of >= half the files copies survivors out and back (`prune_by_rebuild()`, foreign keys off, search indexes dropped and re-sorted by `dbfile_remove_file_ids()` itself, invisible to callers; their later `dbfile_create_search_indexes()` is then a no-op). Row-by-row deletes hit random `path_hash`/digest index pages: 3.0M of 3.3M rows (1.1 GB) took 124 s vs ~10 s; dropping only the digest indexes still left ~22 s in `path_hash`. At 25% gone it is ~even, at 50% 85 -> 29 s.
  - Extent/block rows go back `order by rowid`: the loaders elect by rowid (#279). `prune_tables` must list every child of `files` (a unit test reads the schema).
