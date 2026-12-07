---
paths:
  - "src/file_scan.{c,h}"
  - "src/scan_walk.{c,h}"
  - "src/scan_hash.{c,h}"
  - "src/scan_stats.{c,h}"
  - "src/threads.{c,h}"
  - "src/fs_lock.{c,h}"
  - "src/subvol_cache.{c,h}"
  - "src/u128set.{c,h}"
  - "tests/unit/test_u128set.c"
  - "tests/unit/test_scan_walk.c"
  - "scripts/mutate/bugs/u128set.txt"
  - "scripts/mutate/bugs/scan_walk.txt"
---

# Walk

- Walker threads (`opendir`/`readdir`/`statx`, `--io-threads` of them) feed one consumer, the main thread in `__scan_file()`. Pool and both queues: `src/scan_walk.c`. Consume loop, seeding and per-entry check (`check_child()`, passed as `scan_walk_ops.admit`) stay in `file_scan.c`, so `scan_walk` never calls it by name (no link cycle).
- Never move per-file DB state onto walkers: batched writer, `dedupe_seq`, `seen_inodes`, read txn and `subvol_cache` are lock-free because only the consumer touches them. Walkers only read the fs lock (`fs_lock.c`, set by seeding before spawn) and its mutex-guarded `verified_devs`, and open no hashfile connection.
- Walkers classify from their own `statx` (`AT_SYMLINK_NOFOLLOW`, `stx_mode`), not `d_type` (#278): a swapped entry queued as a file hit the consumer's `abort_on(!S_ISREG)`. The consumer skips and counts non-regular files; the hashing open adds `O_NOFOLLOW`.
- Open a listed file with `open_listed_file()`, never bare `open()` (`O_NONBLOCK|O_NOFOLLOW`, refuses non-regular per `fstat`): a swapped-in FIFO otherwise blocks the consumer forever.

# End of walk

- The walk ends when `dir_pending` reaches zero: queued directories plus a seeding token `scan_walk_start()` releases after spawning. A walker counts a directory done after queuing its files, so the end-of-walk sentinel follows them in the file queue.
- Every stop (`scan_walk_abort()`, `interrupted()`, `ops->stopped`, i.e. a lost batch) only makes walkers pass over queued directories, still counting each done; the consumer drains to `NULL`. Queues are unbounded: a walker never blocks on the consumer.
- `scan_walk_begin()` resets the abort flag: a second walk in one process (the unit tests) must not inherit the first one's stop.
- `test_scan_walk.c` walks real trees under `alarm()` (3 s: a hang fails the test by name, below the mutation tool's 20 s timeout, and every hung mutant waits it out); a gated `admit` holds the walkers mid-tree so a stop lands mid-walk. Bug file `scan_walk.txt`.

# `u128set`

- `seen_inodes` and the layout-copy donor table are each a `u128set` (`src/u128set.c`): open addressing, 128-bit keys inline (16 B/slot, 24 with a value, vs ~50 B per `GHashTable` entry), occupancy in a bitmap so no key is a sentinel (`(0, 0)` and an all-zero digest are members). First value wins; grows at 70%.
- Not locked: the seen set is consumer-only, the donor table takes `donor_lock`.
- Mutation sweep residue: `u128_hash` mixing (correct with any hash) and the grow-OOM branch (needs fault injection).

# Performance

- `DUPEREMOVE_SCAN_STATS=1`: end-of-scan stderr line with csum-queue `pops`/`empty-waits` and write-lock `acquisitions`/`contended`/`lock-wait`; tells producer starvation from lock contention. Normal: ~3 `dbfile_lock()` per file in-memory, ~2 with `--hashfile`.
- Do not raise the walker cap (~8 on btrfs): 16/32 add no wall, `sys` 16 → 46 s from b-tree lock contention (`btrfs_search_slot`/`_raw_spin_lock`).
- Do not decouple or double walkers: walker count 4..32 at fixed `--io-threads` measured flat; the csum pool is the bottleneck. `DUPEREMOVE_WALK_THREADS` (overrides only the walker count) exists solely as the `bench.py --walk-threads` hook.
- Cold-walk cost is btrfs metadata I/O (`statx→btrfs_iget→btree`), SQLite <2%: parallelizing the consumer won't help.
