---
paths:
  - "src/storage.{c,h}"
  - "src/btrfs-util.{c,h}"
  - "src/oans.c"
  - "src/cli.c"
---

# Thread options and their defaults (storage heuristic)

- One option per pool, each its own `struct options` field, 0 (auto) until resolved: `--walk-threads` (`walk_threads` → `filescan_params.walk_threads`), `--hash-threads` (`hash_threads` → `filescan_params.hash_threads`, the csum pool), `--dedupe-threads` (`dedupe_threads` → `dedupe_phase_begin()`), `--search-threads` (`search_threads` → `search_params.nthreads`, partial mode). `--io-threads` (`io_threads`) is a shorthand for the first three, `--cpu-threads` a second spelling of `--search-threads` (its own `case`, so an error names the spelling typed).
- Precedence is `pool_threads()`: the pool's option, else `--io-threads` (not for search), else the pick. Resolved after the parse, never in it, so the order on the command line cannot matter (`--hash-threads=64 --io-threads=8` hashes with 64).
- Resolved on the main thread once roots are known and after a replay: `apply_storage_defaults()` in `cli.c`, called by `open_scan()` in `oans.c`; the pure part, `resolve_thread_defaults()`, takes a profile and `ncpus` so the unit suite hands it both (`test_config_each_pool_takes_its_option_then_io_threads_then_auto`). None is stored in the scan config, so a replay takes them from its own command line.
- `-v` prints one `Storage: ...; threads: walk W, hash H, dedupe D, search S` line, given or picked; `DUPEREMOVE_SCAN_STATS` prints `walk walkers=N` and the csum pool's `workers=N` (`test_cli_edge_cases.py` checks both against the line).
- Picks: dedupe `storage_recommend_io_threads()`; walkers `storage_recommend_walk_threads()`; hash `storage_recommend_hash_threads()`; search `min(ncpus, AUTO_THREADS_CAP)`, no storage dependency.
- `storage_detect()` (`src/storage.{c,h}`): rotational-ness and device count (btrfs via `BTRFS_IOC_FS_INFO`/`DEV_INFO` → `/sys/.../queue/rotational`).
- `storage_recommend_io_threads()`, pure and unit-tested: SSD/unknown `min(nproc,8)`; single HDD ≤4; HDD pool ~2/device, cap 8. Since the walkers have their own pick it sizes only the dedupe pool, and the walkers and hashers off known non-rotational media.
- `storage_recommend_walk_threads()`: known non-rotational `WALK_THREADS_CAP` (16) on any core count, else exactly the io-threads answer. A first scan is hash-bound (walker count flat), a rerun walk-bound, and walkers wait on cold metadata reads, so 4 cores gained the most; 32 buys little over 16 and the consumer's lookup is then the limit. Measurements in `scan-walk.md`.
- `storage_recommend_hash_threads()`: known non-rotational `HASH_THREADS_CAP` (32) on any core count, else exactly the io-threads answer. Hashers are read-latency bound (~1.1 CPU over 8 threads).
  - Cap sweep, cold `bench.py -r 5`, walkers at 8, NVMe, 32 cores (median s, hashers 8/16/24/32/48): `many` 11.39/7.69/6.49/5.95/6.45; `realistic` 5.77/4.09/3.77/3.74/3.73; a 159k-file real tree (`~/gra`, 8.9 GB) 6.88/5.26/4.72/4.58/4.54. 32 is the knee; 48 buys nothing.
  - A/B of the auto default vs `origin/main` (same setup): `many` −34%, `realistic` −33%, `~/gra` −33.5% (6.92 → 4.60 s); `mixed` (bandwidth-bound) and `big` unchanged. Costs ~+15–25% sys CPU and ~+48 MiB peak RSS (read buffers of 24 more hashers).
  - Cores (`taskset`, walkers = cores; hashers one per core → 32): 4 cores `many` 18.63 → 6.00 s, `realistic` 9.33 → 3.77, `~/gra` 10.81 → 5.04; 8 cores 11.32 → 5.67, 6.13 → 3.84, 6.88 → 4.41. 4 cores at 32 hashers use 2.6 of 4 cores (0.77 at 4) and nearly match 32 cores. So the count does not follow nproc. `taskset` leaves kernel threads on the other cores: a real 4-core box gains somewhat less.
  - Larger than RAM (`bench-dedupe.py`, 3 kernel copies, 4.7 GiB, `--cap 2G`, `-r 3`): hash 6.47 → 5.76 s, hash+dedupe 14.11 → 11.92 s, identical sharing.
  - Unmeasured, for hashers and walkers alike: HDDs (path unchanged, but a spinner misreporting `rotational=0` now gets 32 readers and 16 walkers, not 8), SATA SSDs, xfs, small-RAM ARM boards. Unknown media keeps the io-threads answer: a failed detect may be a spindle.
- The HDD/pool constants are unmeasured guesses. Given rotational storage, measure with `scripts/bench.py --walk-threads 4,8,16,32` and `--hash-threads 2,4,8,16` instead of guessing again.
- Never reintroduce `--autotune` or any self-measuring mode that writes to the hashfile (#153): it measured warm cache without root, and its persisted count beat the heuristic forever. Use `scripts/bench.py`.
- `pscan_set_storage_rotational()` (scan-ETA weight) is set from the same `storage_detect()` even when every count is given; keep that ordering in `apply_storage_defaults()`.
