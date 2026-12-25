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
  - A static two files need loses `static` and is declared in `dbfile_int.h` (`read_config`, `load_string_rows`), as are shared SQL fragments (`FILEDUP_MEMBER`, `EXTENTS_OLDER_COPY`; bug blocks in `bugs/dbfile_int.txt`).
  - All are `#include`d into `tu_dbfile.c` (and listed in `TEST_INLINED`): one TU, so two files' statics must not share a name.
- Pass loaders hand over rows, not model objects. `dbfile_each_dupe_file`/`_extent`/`_block` and `dbfile_get_file_row` pass plain `struct dbfile_*_row`s to a callback in the query's order (pointers valid during the call only; a nonzero return stops the walk and is returned). `dedupe_load.c` (engines) builds filerecs and trees from them, so no `dbfile_*.c` includes a model header (step 2.3; `lint-arch`). It also holds the dedupe workers' write side, `dedupe_sink_hashfile` (`dedupe-pipeline.md`). An indirect call per row measured within noise of the inlined loop.
  - `struct block_csum`/`extent_csum` (stored hash rows) are in `csum.h`, shared by hashing core and store: `dbfile.c` including `file_scan.h` for them was the `dbfile dbfile_scan file_scan` include cycle.

# Connections

- `cache_size = -65536` (64 MB, `DB_CACHE_KB_DEFAULT`) on every connection (listing, writer, dedupe loader; the search pool gets `DB_CACHE_KB_SEARCH`; walkers open none) dominates peak RSS. 256 -> 64 MB was perf-neutral, 16 MB ~3% slower: 64 MB is the floor; do not raise it without a measurement. At the first run's heap peak on 5.4M files SQLite held 73 MB; the walker queue, not the caches, sets the peak (`performance.md`, "Memory").
- One batched read transaction, refreshed ~10 s, not one per file (`F_SETLK` ~2/file -> ~800 total, ~24% faster); the writer uses the same cadence. Reader and writer are separate connections (`db` vs `wdb`/`scan_writer`).
- `PRAGMA secure_delete = OFF` on every connection (`dbfile_set_modes()`): Fedora's SQLite has it on, so each page a delete, a prune or a `drop table` frees is written once more as zeros, through the WAL. Rebuilding a 108 MB hashfile (`drop_schema()`, 330k files): peak WAL 108 -> 0.2 MB, written 300-375 -> 3.4 MB, sys 0.90 -> 0.16 s. Pinned by `test_dbfile_freed_pages_are_not_overwritten`, which turns it on first, since other builds default to off.

# Scan writer units (#274)

- Use the scan writer only through `scanw_unit()` (`dbfile_scan.c`); no caller writes a begin/end pair. It takes the write lock, runs the optional `ops->locked` (may decline), opens the unit, runs `ops->work`, keeps or rolls back by its return, commits when due (`ops->commit`: now), unlocks. Hand pairing at nine sites was review-only (the file row's rename failure once left a unit open).
- `scanw_units()` runs several units under one take of the lock: the consumer's file rows, `ROW_BATCH_MAX` (16) at a time (`row_batch_flush()`, `file_scan.c`), since one take per file queued it behind 32 csum workers (`scan-walk.md`). Each row stays its own savepoint; once the batch is lost the rest return -1 and the consumer queues none of that batch's ids.
  - The csum workers write their files' final units (`file-done`) the same way, `HASH_BATCH_MAX` (16) or `HASH_BATCH_BYTES` (1 MiB) at a time per worker (`done_batch_flush()`, `scan_hash.c`; flush points in `scan-walk.md`). Each unit sets its own `kept` in its work: what follows a write (layout donor, ETA calibration, interrupt hook) goes by `kept && !lost`, never by `scanw_units()`'s return, which is the first failure of any unit.
- A failed write drops one unit, never the batch: each unit (row, block flush, checkpoint, final digest) is a `SAVEPOINT` under the write lock. A whole-batch rollback lost queued row ids and reused `files.id` (`INTEGER PRIMARY KEY`): one file's digest on another's row, exit 0.
- If SQLite drops the transaction itself (failed `COMMIT`, `SQLITE_FULL`/`SQLITE_IOERR`; `sqlite3_get_autocommit()`), `batch_lost()` stops walk, listing and csum workers; exit 1, the next run rehashes.
- Unit statements are prepared once per writer (`sp_exec()`; `sqlite3_exec()` of `SAVEPOINT`/`RELEASE` text cost 8% wall). Finalize them before closing the writer, or the close fails as busy.
- A nested unit aborts (`unit_thread` guard before the lock): the write lock is not recursive, so it would hang the scan.
- `scanw_set_stats()` (`DUPEREMOVE_SCAN_STATS`) times commits and checkpoints. It counts SQLite's autocheckpoints by replacing the connection's WAL hook with one that does the same (passive checkpoint once a commit leaves `wal_autocheckpoint` frames, read at set-up): a later `PRAGMA wal_autocheckpoint` on that connection would put SQLite's hook back. Pinned by `test_scanw_stats_autocheckpoint_from_the_threshold_on`. `wal-frames max` is the largest WAL a checkpoint found (`pnLog`), not a sum: `pnCkpt` counts every frame checkpointed so far, including those an earlier call copied, so summing it counted them twice (the branch's first version did).
  - Cold `many` (250k files, 70 MB hashfile): 2 commits per run, the listing's 10 s refresh (`scanw_checkpoint()`, 140-165 ms with a ~45 ms autocheckpoint, ~12k cache pages written by the hold) and the close's (60-80 ms); no cache spills. Under 0.25 s of a 5 s run: moving them off the hot path buys nothing.
- A unit's `SAVEPOINT` keeps the original of every page it changes in a sub-journal, in memory up to `SQLITE_STMTJRNL_SPILL` (64 KiB). One unit past that (a B-tree rebalance, `balance_nonroot`) turns it into a temp file for the rest of the transaction, in the directory SQLite picks from the environment (`SQLITE_TMPDIR`, then `TMPDIR`, then `/var/tmp`; btrfs here), so every later unit's `subjournalPageIfRequired()` is a `pwrite()` through the file system (btrfs's buffered write: `btrfs_delalloc_reserve_metadata`, `balance_dirty_pages`) under the write lock. The cause of the slow-hold runs (holds 11 -> 20-28 µs, the lock saturates; `scan-walk.md`): those stacks showed in `perf record -g` of slow runs only. `PRAGMA temp_store = MEMORY` on the writer kept it in memory (no slow run in 11, ~9% likely by chance at a 1-in-5 rate) but cost ~1 µs per hold (1 KiB journal chunks instead of 64 KiB): +2.5% pool wall on the fast runs. A larger `SQLITE_CONFIG_STMTJRNL_SPILL` (set before SQLite initialises) kept slow runs away (none in ~60 desktop runs) but, past 128 KiB, needs a wrapped VFS: the unix VFS writes at most 128 KiB per call (`seekAndWriteFd()` masks the length with `0x1ffff`, SQLite 3.54.1), so a spilling sub-journal's chunk went out short and SQLite answered `SQLITE_FULL` (`dead-ends.md`).
  - So the spill is 120 KiB (`STMTJRNL_SPILL_BYTES`, `dbfile_sqlite_config()`, called first in `main()`: `sqlite3_config()` after SQLite initialised fails and keeps the default; a lazy call from the open would be a new mutable global). NAS, cold `many`, 32 hashers, 20 runs of each alternated: slow-hold runs 5 at 64 KiB (holds 3.5-7.0 s instead of 3.0, wall +0.5 to +4 s), 0 at 120 KiB; fast runs and the hold per file unchanged. Below 128 KiB, so no wrapped VFS (above). No test: the spill shows only in time, and nothing reads the setting back.
- Fault seam `scanw_set_fault()` fails the Nth BEGIN, SAVEPOINT, RELEASE, ROLLBACK, COMMIT or `scanw_fault_point()` (optionally rolling the transaction back first). `DUPEREMOVE_WRITE_FAIL_AT=N` / `_LOSES_BATCH` is the fault point in the final digest unit, pinned by `test_write_failure.py`; each step by `test_dbfile_scan.c` and `bugs/dbfile_scan.txt`.

# What a scan write costs

- Profile (`scripts/perf-scanw.py`, `performance.md`; 7950X, cold `many`, 32 hashers, ~8 µs of hold per new file): under `scanw_units()` the consumer's samples were the files upsert 71% (B-tree seeks 12, malloc/free 9, sub-journal 9, VDBE 7, `balance` 6, page faults 6, halt/reset 5, page fetch 5, cell insert 4), two deletes 18.5% and SAVEPOINT/RELEASE 6%; the workers' were the extent insert 50%, the digest update 34% and SAVEPOINT/RELEASE 9%.
- Statements per new small file: the consumer's SAVEPOINT, upsert, RELEASE; the worker's SAVEPOINT, one extent insert, the digest update, RELEASE. The consumer also deleted the file's hashes by id when the id was 0 (`file_row_work()`'s test was `mtime || size`, true for every listed file): 0.12 s of 250k files' row writes (8.3 -> 7.7 µs of hold per file). Only a row from an earlier run (`id != 0`) has hashes to drop.
- The writer's connection has a lookaside of `SCAN_WRITER_LOOKASIDE_SLOTS` (512 × 1200 B; `dbfile_open_scan_writer()`, set in `__dbfile_open_handle()` before anything allocates, or SQLite refuses). The default (40 slots) is all held by the ~40 prepared statements (`SQLITE_DBSTATUS_LOOKASIDE_USED` 123 of 123), so each statement's cursors and registers went to `malloc()` (6.0M lookaside misses on cold `many`), each under SQLite's global memory mutex (`SQLITE_CONFIG_MEMSTATUS`, needed by `show_mem_stats()`). Misses: 200 slots 1009, 300 slots 285, 500 slots 0. 8.1 -> 7.4 µs of hold per file. Pinned by `test_scanw_units_run_in_the_writers_lookaside`.
  - Every other `dbfile_open_handle()` connection (the run's handle: listing lookups, report, dedupe writes; the dedupe loader; each search-pool thread; `-R`) has `HANDLE_LOOKASIDE_SLOTS` (256, ~300 KB, allocated at open; #413). With the default each lookup (`dbfile_describe_file()`) malloc'd two cursors and two registers, 4 of a rerun's 6 allocations per file. Lookaside misses on a warm 5.4M-file rerun: 21.9M at the default, 12.6M at 96 and 128 slots (SQLite splits them into 1200 B and 128 B slots), 7.1M at 160, ~1000 at 192 and 256 (all at set-up), 0 at 512; 256 timed the same as 512. Pinned by `test_dbfile_a_lookup_runs_in_the_handles_lookaside`.
    - Warm 5.4M-file rerun `-rq`, 16 walkers, 5 interleaved: `describe` 5.87 -> 5.08 s, consumer loop 6.81 -> 5.98 s, wall 7.61 -> 6.81 s; allocations per file 5.58 -> 1.58 (heaptrack, `performance.md`). Its `-r` report (33M lookaside misses) 66.6 -> 64.2 s. `bench.py --rerun --warm -r 9`: `many` 0.55 -> 0.48 s, `realistic` 0.10 -> 0.09 s; first runs unchanged. Partial-mode report on `many` (8 search threads, ~2.3M misses on the run's handle, ~170k per pool thread): 3.35 -> 2.96 s, peak RSS 326 -> 314 MB. `-d` on an already deduped copy of `many`: 4.77 -> 4.72 s.
    - `dbfile_open_handle_ro()` (the report modes) keeps the default: `-L` and `--stats` miss none (they prepare few statements; high-water 71-119 of 123 slots).

# The path hash (format 5.1)

- `UNIQUE(path_hash)` is the one index a first scan fills at random: with XXH3 of the whole path each row goes to any page, and once the index outgrows the 64 MB cache nearly every row costs a page. Only the file rows of a 15.1M-file scan, inserted in id order: 408 s, 72.8 GB written; without the index 52 s, 7.1 GB.
- `csum_path_clustered()`: top 12 bits from the directory above the file's own, 52 from the whole path, so files of neighbouring directories share pages. 6M rows: 66 -> 30 s, 15.3 -> 4.8 GB written (16 bits of the file's own directory 33 s; no index 17 s). In the real scan of `/home` (15.3M files; also with clone copies, so not the hash alone) 10.4M -> 2.9M cache pages written.
- 12 bits and no more: two paths with the same directory two levels up (all of `/data/<id>/file`) differ by the other 52 only, and on a collision the two rows evict each other in every run, so one file is never deduped, with exit status 0 (one such pair among 1M files of one group: 1e-4, among 17M 3%; 3e-8 and 8e-6 with 64 bits). The spread over many groups keeps a normal tree at the 64-bit odds.
- Which hashfile has which hash: `hashfile-schema.md`. A larger cache instead: `dead-ends.md`.

# Long readers block WAL checkpoints (#261)

The WAL restarts only after a checkpoint copies all of it, and nothing newer than an open snapshot is copied (an 8 TB image gave a 513 GB WAL). For the listing read transaction and any new long-lived reader:

- End it when the walk ends, not when hashing does.
- End it when the consumer waits > `COMMIT_INTERVAL_SEC` in `walk_fileq_wait()` (under `walk_fileq_pop()`, only after a pop found the queue empty); refreshes happen only when a file arrives, and `scan_read_tick()` looks at the clock for one every `READ_TICK_FILES` (64) files (#413; `test_the_listing_snapshot_is_refreshed_at_the_next_look_at_the_clock`).
- Close it before printing: a pager or a Ctrl-Z holds a report for hours (`--json`, `--stats`, `--history`; `read_report()`). `-L` still prints from its open transaction: it is a line per file, so gathering first needs memory with the tree (5.4M paths, ~0.5 GB), and paging by id in short transactions lists a file twice when the scan replaces its row (`INSERT OR REPLACE` gives a new id).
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
- Hardlinks: `INSERT OR REPLACE` on `UNIQUE(ino, subvol)` can cascade-delete other links' rows; the scan's seen-inode set (`scan_seen.c`) guards it (else the hashfile can empty with exit 0). Keep the regression test (`test_hardlinks.py`). Without the guard a link in a later row batch replaces the first link's row: still one row per inode, so count what was hashed (`run_history.files_scanned`). Files under btrfs's inline limit store no extent rows, so the late write trips no error: the 1,200-byte `test_hardlinks_across_batch_boundary` caught nothing.
- A renamed file: `row_name_is_stale()` compares the old path's inode and device with the visited file's, since the old name may be another file's by now (swap, log rotation); it read as a hard link and one file lost its row or got the other's digest (`test_rename.py::PathTakenTest`).
  - The upsert replaces both rows a rename touches (this inode's, this path's). Never delete a file's row mid-scan without inserting its replacement in the same statement: SQLite takes max(id) + 1 before `REPLACE` deletes, so ids only grow; `update or replace ... set filename` deleted the highest one, its id was handed out again, and an id read earlier from the listing snapshot named the wrong file (`test_two_swapped_files_each_get_a_row_of_their_own`).
- Pruning stays stat-based: `prune_missing_files()` (`prune.c`, engines) drops rows whose path `stat()`s ENOENT or ENOTDIR (any other errno keeps the row) and rows the scan rejects (next bullet), then `dbfile_maybe_vacuum` at >=25% free. Never "delete rows not walked": subdir scans and shared hashfiles would lose out-of-scope files. Pinned by `test_prune_is_stat_based_not_scope_based`.
  - Rows this run leaves out go too (`prune_oracles.reject`, `scan_roots_reject_row()`): below one of its roots, and excluded (itself or a directory on the way), below a directory that is a symlink by now, outside the size limits, in a skipped read-only subvolume, no regular file any more, or another inode's path by now. The dedupe phase works from rows, so such a file was deduped by its old digest. Kept: rows outside the roots, deeper than a run without `-r` goes, and below a root that could not be used (it says nothing about them). Asked only about rows the walk did not confirm, so a rerun with unchanged options asks nothing. Tests: `test_left_out_rows.py`, `test_scan_roots.c`, `bugs/scan_roots.txt`.
  - The filter therefore outlives `filescan_free()`: roots, exclude set and subvolume caches go in `filescan_release()`.
  - A hard-linked file whose row names a left-out link moves its row to the visited link (`row_name_is_stale()`), or the prune would drop it.
  - The hashfile side does no filesystem I/O: it hands over `{id, filename, ino, subvol}` rows (`dbfile_each_file_path()`, table order, statement finished before it returns) and removes the collected ids (`dbfile_remove_file_ids()`). The stat()s and the gone-directory climb are `prune.c`'s; `test_prune.c` drives them through the static `prune_missing()` with a stand-in stat, so every errno and the stat() count are tested without a filesystem.
  - The seen-oracle is the iterator's `skip(id, skip_ctx)` (the context is the scan's `struct scan_seen`, `scan_seen.c`), asked before the name is read: reading every name and filtering in the callback cost 15% more instructions on a 420k-file hashfile with nothing deleted.
  - Rows below the highest gone directory found so far (adjacent rows, whole subtree) are not `stat()`ed.
  - A removal of >= half the files copies survivors out and back (`prune_by_rebuild()`, foreign keys off, search indexes dropped and, if the hashfile had them, re-sorted by `dbfile_remove_file_ids()` itself, invisible to callers; their later `dbfile_create_search_indexes()` is then a no-op). Row-by-row deletes hit random `path_hash` (5.0 files)/digest index pages: 3.0M of 3.3M rows (1.1 GB) took 124 s vs ~10 s; dropping only the digest indexes still left ~22 s in `path_hash`. At 25% gone it is ~even, at 50% 85 -> 29 s.
  - Extent/block rows go back `order by rowid`: the loaders elect by rowid (#279). `prune_tables` must list every child of `files` (a unit test reads the schema).
