---
paths:
  - "src/storage.{c,h}"
  - "src/btrfs-util.{c,h}"
  - "src/oans.c"
  - "src/cli.c"
---

# io-threads default (storage heuristic)

- An explicit `--io-threads=N` sizes three pools (walkers, csum/read, dedupe) at N. The auto default (`io_threads == 0` in the config) is resolved on the main thread once roots are known and after a replay: `apply_storage_defaults()` in `cli.c`, called by `open_scan()` in `oans.c`; the pure part, `resolve_thread_defaults()`, takes a profile so the unit suite can hand it one. Auto splits: `io_threads` (walkers via `filescan_params.io_threads`, dedupe pool via `dedupe_phase_begin()`) and `hash_threads` (csum pool via `filescan_params.hash_threads`). No option sets `hash_threads` alone; sweep it with an explicit `--io-threads` plus `DUPEREMOVE_WALK_THREADS` holding the walkers.
- `storage_detect()` (`src/storage.{c,h}`): rotational-ness and device count (btrfs via `BTRFS_IOC_FS_INFO`/`DEV_INFO` → `/sys/.../queue/rotational`).
- `storage_recommend_io_threads()`, pure and unit-tested: SSD/unknown `min(nproc,8)` (measured, `scan-walk.md`); single HDD ≤4; HDD pool ~2/device, cap 8.
- `storage_recommend_hash_threads()`: known non-rotational `min(nproc, HASH_THREADS_CAP)` (32), else exactly the io-threads answer. Hashers are read-latency bound (~1.1 CPU over 8 threads); cold `bench.py`, walkers at 8: `many` 10.98 s at 8 hashers, 6.28 s at 32; `realistic` 5.62 → 4.49 s. 32 is the first point measured, not a tuned optimum. Unknown media keeps the io-threads answer: a failed detect may be a spindle.
- The HDD/pool constants are unmeasured guesses. Given rotational storage, measure with `scripts/bench.py --walk-threads 4,8,16,32` instead of guessing again.
- Never reintroduce `--autotune` or any self-measuring mode that writes to the hashfile (#153): it measured warm cache without root, and its persisted count beat the heuristic forever. Use `scripts/bench.py`.
- `pscan_set_storage_rotational()` (scan-ETA weight) is set from the same `storage_detect()` even when `--io-threads` is explicit; keep that ordering in `apply_storage_defaults()`.
