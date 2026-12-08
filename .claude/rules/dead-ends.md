---
paths:
  - "src/file_scan.c"
  - "src/hash_core.c"
  - "src/scan_hash.c"
  - "src/dbfile_{core,store}.c"
  - "scripts/bench*.py"
  - "scripts/perf-profile.sh"
---

# Measured dead-ends

Re-attempt one only with new evidence against the measurement given.

- Walk then hash in two phases (`DUPEREMOVE_SEPARATE_PHASES`: whole walk, then global largest-first hashing): reverted. `mixed`/`bigfile` (incl. io-threads=2) identical, disk-bandwidth-bound (6 GB cold: 2.7 s wall, 0.5 s user); cold `~/git` ~3% slower (14.5 vs 14.1 s), losing the overlap of hashing with the metadata walk. An exact ETA needs no serialization: the walk already counts files.
- `STATX_CHANGE_COOKIE` is not userspace ABI (#207), only in-kernel (`include/linux/stat.h`, NFSD's `i_version`). On 7.1.3 `struct statx` has no `stx_change_cookie`, `kernel-headers` lacks the macro, and the mask never returns the bit (btrfs, tmpfs; root irrelevant).
  - `ctime` closes the hole and is already read (`STATX_BASIC_STATS`): a `chattr +C` rewrite with mtime restored by `touch -d` keeps a stale digest, but `utimensat()` moves ctime.
  - `FIDEDUPERANGE` (both ends) and `btrfs filesystem defragment` keep ctime, so deduped files are not rehashed; `chmod`/`chown`/xattr/relabel and `rsync -a` restores cost one rehash. Measured on btrfs only: re-measure the dedupe row on xfs before implementing (sketch on #207).
- Warm rescan is single-consumer latency-bound: ~174k files take ~2 s wall / ~0.9 s CPU at any `--io-threads` (1..16); the `__scan_file` handoff plus per-file `dbfile_describe_file` (~0.12 s CPU) is the floor.
- Preloading `files` to skip per-file `describe_file`: 2.0 → 3.1 s; the query is not the bottleneck, the preload costs ~1 s.
- `statx` relative to a dir fd: ~5-8% less CPU, zero wall; PR closed.
- Single-writer refactor for `io_mutex` contention: don't. `DUPEREMOVE_SCAN_STATS`, warm 173k files: contended% 2.3/4.8/9.9/16.4 at `--io-threads` 4/8/16/32, wall flat past ~16 (12.21 → 12.22 s), total lock-wait ≤3.7 thread-seconds (<1%), each wait tens of µs. Users' ~20%+ is a ratio, not time; `--hashfile` waits ~2× longer, still absorbed.
  - Contradicted cold at 32 hashers, being re-measured: cold `many` (250k tiny files, `bench.py`), `--hash-threads=32`: 6-core NAS 49.8% contended, 42.17 s lock wait (avg 169 µs); desktop 7950X 37.5% contended, 22.32 s at 32 hashers vs 7.22 s at 12. The `scan-stats: consumer` line splits the consumer's lock share from the workers' (`scan-walk.md`).
    - The consumer's share, cut by writing its file rows in batches (`scanw_units()`, `ROW_BATCH_MAX`): desktop cold `many`, 32 hashers, batch 1/8/16/32/64: consumer loop 3.4/2.8/2.4/2.25/1.9 s, workers' lock wait 19/22/24/30-64/33 s, wall 6.2/6.2/6.2/6.4-7.1/6.5 s. The wall here was the workers' own units (one take per file, then); a bigger batch makes them wait longer, so 16. NAS (consumer loop 5.67 s, 86% row write, half of it lock wait) not yet re-measured.
    - The workers' share, cut by writing their final units in batches per worker (`HASH_BATCH_MAX`, `scan-walk.md`): desktop cold `many`, 32 hashers, 3 runs each, batch 1/4/16/64: holds 268k/81k/36k/25k, lock-wait 25-26/6.6-6.8/4.8/4.4 s, holding 1.5/1.0/0.74/0.63 s, pool wall 4.71-4.79/4.35-4.46/4.32-4.35/4.26-4.31 s. 64 buys 1% over 16 and holds four times the files unwritten, so 16. `bench.py` A/B vs main: `--hash-threads 32` -2.1% median wall (7 rounds), auto -4.6%, `realistic` -0.3% (noise); user CPU ~10% lower. The NAS (lock busy 76% of the pool's wall, lock-wait 58% of the workers' time) gains more, below.
      - NAS with these batches (#398; 5500GT, NVMe, cold `many`, 32 hashers): -10% wall, but 50.1% starved, and every starved pop wrote its batch: 127k batches of ~2 files (124,892 `wait`), lock contended 78%, the consumer's row write 3.6 of its 4.4 s loop. Hence the wait for work (`HASH_BATCH_WAIT_US`, `scan-walk.md`). Desktop sweep, cold `many`, 32 hashers, 5 rounds: wait 0/2/10/50 ms median wall 5.94/5.85/5.87/5.87 s (noise; the desktop starves 0.4%); `wait` flushes 994-1456 at 0, 0-1 at 2 ms and up; so any wait catches the work, and 10 ms leaves the NAS margin.
      - NAS with the wait, cold `many`, 7 rounds, median wall: 32 hashers (its default) main 7.61, batches 6.93, + wait 6.57 s (-13.7%); 8 hashers 7.65 vs 7.67 s (few starved pops, so batches fill anyway). Stats at 32: 15,640 batches (15,609 full), 33k takes of the lock (was 144k), workers' lock-wait 9.5 s (54 s), consumer's 0.94 s (1.8 s); but the lock is still held 3.52 s of the pool's 4.23 s wall (3.65 s before): batching removed contention, not SQLite's work, about 14 us per new file on the 5500GT. The consumer's own row inserts (~1.9 s) stay its critical path.
    - The workers' wait is a convoy of short holds, not long ones (`write-lock holds`, `csum-phases`, `scan-walk.md`): ~267k holds of ~11 µs (all < 1 ms but the two commits) are ~3 s of a 4.9 s pool wall, and ~170 µs per contended take adds up to 27-30 s, ~18% of the workers' time; they spend 72% reading. Pool wall at 16/32/48/64 hashers: 7.3/4.9/4.4/4.5 s, lock-wait 19/29/68-71/72 s: more reads in flight still help to 48. When the holds double (sub-journal spill, `hashfile-sqlite.md`) the lock saturates and the wall grows ~50%.
- Batching csum dispatch buys nothing: `empty-waits` ~0 (8 = the startup ramp); the single `__scan_file` producer keeps the queue full. Idle csum rows in the live UI are cosmetic (one slot per worker for life). Batching the workers' commits did pay once the consumer stopped being the limit (above: lock-wait 25 -> 4.8 s on cold `many`).
  - Contradicted cold at 32 hashers, being re-measured: cold `many` (250k tiny files), `--hash-threads=32`: 6-core NAS 90.2% starved (`empty-waits` 225,591 of 250,000 pops); desktop 7950X 11.8% starved at 32 hashers vs 0.0% at 12. A walker sweep (4/8/16) was flat, so the consumer, not the walk, is the suspect; its line says where its time goes.
    - It was: NAS consumer loop 5.67 s, 4.90 s of it the per-file row write (2.76 s lock wait), walk wait 0.03 s. Row batches of 16 took desktop starvation 8.8% -> 0.4% at an unchanged wall (above).
- No savings preview / dry-run: reclaimed disk depends on compression, alignment, kernel refusals and snapshot/external refcounts; dedupe is safe and self-reporting; `--stats` gives the logical bound; a physical estimate needs root (`BTRFS_IOC_LOGICAL_INO`).
- Biggest-savings-first exists: `push_results()` (`run_dedupe.c`) qsorts by `cmp_dext_work` (`de_len*(de_num_dupes-1)`, desc) per generation pass; going global is not worth it.
