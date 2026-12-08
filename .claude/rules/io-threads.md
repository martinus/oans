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
- `storage_recommend_hash_threads()`: known non-rotational `HASH_THREADS_CAP` (32) on any core count, else exactly the io-threads answer. Hashers are read-latency bound (~1.1 CPU over 8 threads).
  - Cap sweep, cold `bench.py -r 5`, walkers at 8, NVMe, 32 cores (median s, hashers 8/16/24/32/48): `many` 11.39/7.69/6.49/5.95/6.45; `realistic` 5.77/4.09/3.77/3.74/3.73; a 159k-file real tree (`~/gra`, 8.9 GB) 6.88/5.26/4.72/4.58/4.54. 32 is the knee; 48 buys nothing.
  - A/B of the auto default vs `origin/main` (same setup): `many` −34%, `realistic` −33%, `~/gra` −33.5% (6.92 → 4.60 s); `mixed` (bandwidth-bound) and `big` unchanged. Costs ~+15–25% sys CPU and ~+48 MiB peak RSS (read buffers of 24 more hashers).
  - Cores (`taskset`, walkers = cores; hashers one per core → 32): 4 cores `many` 18.63 → 6.00 s, `realistic` 9.33 → 3.77, `~/gra` 10.81 → 5.04; 8 cores 11.32 → 5.67, 6.13 → 3.84, 6.88 → 4.41. 4 cores at 32 hashers use 2.6 of 4 cores (0.77 at 4) and nearly match 32 cores. So the count does not follow nproc. `taskset` leaves kernel threads on the other cores: a real 4-core box gains somewhat less.
  - Larger than RAM (`bench-dedupe.py`, 3 kernel copies, 4.7 GiB, `--cap 2G`, `-r 3`): hash 6.47 → 5.76 s, hash+dedupe 14.11 → 11.92 s, identical sharing.
  - Unmeasured: HDDs (path unchanged, but a spinner misreporting `rotational=0` now gets 32 readers, not 8), SATA SSDs, xfs, small-RAM ARM boards. Unknown media keeps the io-threads answer: a failed detect may be a spindle.
- The HDD/pool constants are unmeasured guesses. Given rotational storage, measure with `scripts/bench.py --walk-threads 4,8,16,32` instead of guessing again.
- Never reintroduce `--autotune` or any self-measuring mode that writes to the hashfile (#153): it measured warm cache without root, and its persisted count beat the heuristic forever. Use `scripts/bench.py`.
- `pscan_set_storage_rotational()` (scan-ETA weight) is set from the same `storage_detect()` even when `--io-threads` is explicit; keep that ordering in `apply_storage_defaults()`.
