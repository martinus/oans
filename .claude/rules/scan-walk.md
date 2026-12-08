---
paths:
  - "src/file_scan.{c,h}"
  - "src/scan_roots.{c,h}"
  - "src/scan_seen.{c,h}"
  - "src/scan_walk.{c,h}"
  - "src/scan_hash.{c,h}"
  - "src/scan_stats.{c,h}"
  - "src/threads.{c,h}"
  - "src/fs_lock.{c,h}"
  - "src/subvol_cache.{c,h}"
  - "src/u128set.{c,h}"
  - "tests/unit/test_u128set.c"
  - "tests/unit/test_scan_walk.c"
  - "tests/unit/test_scan_seen.c"
  - "scripts/mutate/bugs/scan_seen.txt"
  - "scripts/mutate/bugs/u128set.txt"
  - "scripts/mutate/bugs/scan_walk.txt"
  - "scripts/mutate/bugs/scan_hash.txt"
---

# Walk

- `docs/architecture.md` ("Scan phase") describes these threads and who owns what: update it in the same PR when that changes.
- Walker threads (`opendir`/`readdir`/`statx`, `walk_threads` of them; the csum workers are `hash_threads`, `io-threads.md`) feed one consumer, the main thread in `__scan_file()`. Pool and both queues: `src/scan_walk.c`. Consume loop: `file_scan.c`. Roots, seeding and the per-entry check (`check_child()`, reached through `scan_walk_ops.admit` with the scan as context): `scan_roots.c`. Seen-inode and seen-file sets plus the prune's oracle: `scan_seen.c`. `scan_walk` calls neither by name (no link cycle).
- The scan's state is a `struct filescan` (`file_scan.h`) owned by `run()` and passed down; `file_scan`, `scan_roots`, `scan_seen`, `scan_walk`, `scan_hash`, `scan_stats`, `layout_copy`, `fs_lock` and `subvol_cache` keep no globals (`statics.allow`): their state is a member of `struct filescan` (`walk`, `hash`, `stats`, `layout`, `lock`, `subvols`), and a module that only counts, reads or seeds it holds a pointer set in `filescan_init()` (`scan_rootset.lock`/`.stats`/`.subvols`/`.walk`, `scan_hash_cfg.layout`/`.stats`, `fs_lock.stats`, `scan_walk_begin(w, ..., stats, ...)`). The counters and the lock outlive `filescan_free()`: the summary reads them through `filescan_stats()`, `filescan_fs_lock()`, `filescan_layout_copied()`, `filescan_get_workq_stats()`, `filescan_walk_threads()`. A callback that needs it takes a context: `scan_walk_begin(w, ops, ctx, ...)`, `prune_missing_files(db, seen, seen_ctx, ...)`, `dbfile_each_file_path(db, skip, skip_ctx, ...)`. The csum workers' `readonly_subvol(ctx, fd)` gets the scan's `scan_rootset` (fs lock and subvol cache) as `readonly_subvol_ctx`: `filescan_init()` picks `scan_fd_is_readonly_subvol()` or a constant false by `--skip-readonly-subvols`.
- Never move per-file DB state onto walkers: batched writer, generation counter (`filescan.seq`), seen sets, read txn and `subvol_cache.ids` are lock-free because only the consumer touches them. Other threads only read `struct filescan` fields that are fixed while they run: walkers read `roots`' filter fields (`admit`) and `writer`/`batch_lost` (`stopped` via `filescan_batch_lost()`), csum workers use `writer` (its own write lock), `layout` (its own mutex) and `hash` (`struct scan_hash`: queue under its mutex, the rest fixed by `scan_hash_start()`). All are set in `filescan_init()` before any thread spawns; `filescan_free()` closes the writer and sets `batch_lost` only after `scan_walk_finish()` joined the walkers and `scan_hash_drain()` the workers. Walkers only read the fs lock (`filescan.lock`, set by seeding before spawn) and its mutex-guarded `verified_devs`, and the mutex-guarded `subvols.ro`, and open no hashfile connection.
- Walkers classify from their own `statx` (`AT_SYMLINK_NOFOLLOW`, `stx_mode`), not `d_type` (#278): a swapped entry queued as a file hit the consumer's `abort_on(!S_ISREG)`. The consumer skips and counts non-regular files; the hashing open adds `O_NOFOLLOW`.
- The consumer writes new or changed file rows in batches (`struct scan_row_batch`, `filescan.rows`, `ROW_BATCH_MAX`), one `scanw_units()` each, then marks and queues the files in listing order. A file is queued only after its row is written (`hash-resume.md`). Flush points, all but the last pinned in `test_file_scan.c` and `bugs/file_scan.txt`: a full batch, or one holding `ROW_BATCH_BYTES` (1 MiB) of files (a walk ahead of the consumer never empties the queue, so on a warm tree the one big changed file waited for the end of the walk); before `walk_fileq_pop()` waits on an empty file queue (rows held across a slow walk starve the workers); after the loop (the end marker can follow the last file without an empty pop; interrupted, refused and lost scans only drain, so this covers them); before a link whose inode waits in the batch (the seen-inode set learns an inode only at the flush, and a second row would replace the first while its id is queued); before a resumed file's seq unit (queue order only; untested, a resume needs a real checkpoint). The read connection never saw uncommitted rows (WAL; in memory `read_uncommitted` sees only this run's, found by inode), so `dbfile_describe_file()` needs no flush.
- Open a listed file with `open_listed_file()`, never bare `open()` (`O_NONBLOCK|O_NOFOLLOW`, refuses non-regular per `fstat`): a swapped-in FIFO otherwise blocks the consumer forever.

# End of walk

- The walk ends when `dir_pending` reaches zero: queued directories plus a seeding token `scan_walk_start()` releases after spawning. A walker counts a directory done after queuing its files, so the end-of-walk sentinel follows them in the file queue.
- Every stop (`scan_walk_abort()`, `interrupted()`, `ops->stopped`, i.e. a lost batch) only makes walkers pass over queued directories, still counting each done; the consumer drains to `NULL`. Queues are unbounded: a walker never blocks on the consumer.
- `scan_walk_begin()` resets the abort flag: a second walk on one `struct scan_walk` (the unit tests reuse `wt_w`) must not inherit the first one's stop.
- `test_scan_walk.c` walks real trees under `alarm()` (3 s: a hang fails the test by name, below the mutation tool's 20 s timeout, and every hung mutant waits it out); a gated `admit` holds the walkers mid-tree so a stop lands mid-walk. Bug file `scan_walk.txt`.

# `u128set`

- The seen-inode set (`scan_seen.inodes`) and the layout-copy donor table are each a `u128set` (`src/u128set.c`): open addressing, 128-bit keys inline (16 B/slot, 24 with a value, vs ~50 B per `GHashTable` entry), occupancy in a bitmap so no key is a sentinel (`(0, 0)` and an all-zero digest are members). First value wins; grows at 70%.
- Not locked: the seen set is consumer-only; the donor table (`struct layout_copy`, the scan's `filescan.layout`) takes its own `lock`.
- Mutation sweep residue: `u128_hash` mixing (correct with any hash) and the grow-OOM branch (needs fault injection).

# Performance

- `DUPEREMOVE_SCAN_STATS=1`: end-of-scan stderr lines with the walker count (`walk walkers=`) and csum-queue `workers` (the pool size; `test_the_pools_get_the_counts_the_storage_line_names` checks both against `-v`), `pops`/`empty-waits` and write-lock `acquisitions`/`contended`/`lock-wait`; tells producer starvation from lock contention. Normal per new file: ~2 `dbfile_lock()` in-memory, ~1 with `--hashfile`, since the file row's take is shared by a row batch (one each before).
  - `scan-stats: consumer` says why the csum pool starves: `files` popped, `loop` (walker start to end of walk), `walk-wait` (pops that found the file queue empty, and their wait), `describe` (`dbfile_describe_file()`), `row-write` (the row batches' `scanw_units()` and resumed seqs' `scanw_unit()`, lock wait included: R rows in B batches, its own lock-wait and contended N of M, M = B), `handoff` (`scan_hash_queue()`), then the consumer's write-lock share over the loop and `others` (totals minus it: the csum workers plus the main thread outside the loop). The phases are disjoint, so they sum to at most `loop`; `test_scan_stats_say_where_the_consumer_spent_its_time` checks that, R = one row per new file and M = B.
  - Timers are `struct scan_consumer_stats` (`filescan.consumer`), gated by `filescan_params.stats` (`consumer_now()` reads no clock when off). The lock split is the per-thread `iolock_mine` in `dbfile_core.c` (`dbfile_get_thread_lock_stats()`), read before and after a stretch on the consumer's thread; a stretch's lock figures are only the reading thread's.
  - `scan-stats: write-lock holds` times every take of the lock from `filescan_init()` to `filescan_free()` (`dbfile_lock_timing()`, turned off again so the dedupe phase reads no clock; count, total, avg, max, <1/<10/<100/>=100 ms); `scan-stats: scan-writer` the writer's commits, `scanw_checkpoint()`s and SQLite's autocheckpoints (`hashfile-sqlite.md`); a hold of the writer over `SCANW_SLOW_HOLD_NS` (50 ms; `w->slow_hold_ns`, which unit tests set to 0 to see every hold) prints `scan-stats: write lock held` at once, naming the units (`scanw_ops.name`) and the commit, checkpoint and cache-page shares.
  - `scan-stats: csum-phases` sums the workers' `struct csum_phases` (`scan_hash.c`): queue, open, fiemap, read (pread and fadvise), hash (the core less its reads and lock time), lock-wait and holding (the worker's `iolock_mine` over its life), `other` = life minus those (signed: negative means two phases overlap), against workers × the pool's wall. Each worker sums into its own and adds it under `q.lock` at exit; `phase_now()` reads no clock when off. `test_scan_stats_say_where_the_csum_workers_spent_their_time` checks the sums, to the microsecond.
  - Cold `many`, 32 hashers, 7950X, QLC NVMe (Corsair MP400): pool wall ~4.9 s, workers' 155 s: read 112 (72%; it equals the disk's own read-ms in `/proc/diskstats`, ~410 µs per read at ~32 in flight), lock-wait 27-30, fiemap 10, open 1, holding 1.7, queue 0.7, hash 0.25. `realistic` (8 GiB): read 91%, lock 1%. The pool is disk-latency-bound.
  - Two slow modes, each in about 1 of 5 cold runs. Slow reads: the disk's read latency doubles (950-1150 µs; wall 4.9 -> 8.8-16.5 s, lock-wait lower; the likely source of `bench.py`'s 12-19 s outliers); btrfs async discard ran during two of them, an observation, not a known cause. Slow holds: every hold of the lock doubles (11 -> 20-28 µs avg), the lock saturates and lock-wait goes 30 -> 120-143 s (wall +50%). Likely cause, not proven: the savepoint sub-journal spilled to a file (`hashfile-sqlite.md`); `perf` showed its `pwrite()` stacks in slow runs only, and `temp_store = MEMORY` had 0 slow runs in 11, which at a 1-in-5 base rate happens by chance ~9% of the time. No hold of a unit ever reached 1 ms; the only long holds are the two commits (`hashfile-sqlite.md`).
- Do not raise the walker cap (~8 on btrfs): 16/32 add no wall, `sys` 16 → 46 s from b-tree lock contention (`btrfs_search_slot`/`_raw_spin_lock`).
- Do not raise the walkers' default: walker count 4..32 at a fixed csum pool measured flat; the csum pool is the bottleneck, hence its own auto count (`hash_threads`, `io-threads.md`). `ab-compare.py` passes `--walk-threads=1` (`DUPEREMOVE_WALK_THREADS=1`, the retired hook, to a base older than the option): with several walkers the file ids, hence member order and target ties, follow thread timing (#380).
- Cold-walk cost is btrfs metadata I/O (`statx→btrfs_iget→btree`), SQLite <2%: parallelizing the consumer won't help.
