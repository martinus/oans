---
paths:
  - "scripts/bench*.py"
  - "scripts/test_bench.py"
  - "scripts/perf-profile.sh"
  - "scripts/ab-compare.py"
  - "scripts/perf-scanw.py"
  - "scripts/rss-trace.py"
  - "docs/benchmarks.md"
---

# Profiling and measurement

```sh
# perf self/caller views, perf stat, syscall summary
scripts/perf-profile.sh --cold -- -dr --hashfile=/tmp/prof.db ~/git
scripts/bench.py -p mixed --bin base=build:origin/main --bin new=./oans  # A/B
scripts/bench.py -p git --walk-threads 4,8,16,32           # thread sweep
scripts/bench.py -p many --walk-threads 8 --hash-threads 8,16,32  # csum pool
scripts/bench.py -p git --variant a: --variant b:DUPEREMOVE_FOO=1  # env
scripts/bench.py -p many --bin base=build:origin/main --bin new=./oans --stats  # scan-stats medians
scripts/bench.py --tree /home/.oans-bench/p --rerun --warm -r 3 \
    --hashfile /var/tmp/oans-bench/413/p413.hash --stats=consumer  # 5.4M-file warm rerun
scripts/bench.py --host podfather@speichi -p many --bin base=build:origin/main --bin new=build:HEAD  # NAS
# the scan writer's write-lock hold, by function and SQLite internals
DEBUGINFOD_URLS=https://debuginfod.fedoraproject.org/ scripts/perf-scanw.py scanw.data
# canonical dedupe A/B
scripts/bench-dedupe.py --baseline build:897a222 --source ~/git/linux \
    --cap 4G --rounds 10 --verify
scripts/bench-queries.py -q count-extents -p fragmented    # one SQL query
scripts/gates.sh --perf    # bench.py -p realistic,many --warm -r 5, base vs new
scripts/ab-compare.py      # refactor behaviour-identical? 59 CLI cases, ~30 s
```

## `bench.py`

- `scripts/bench.py` is the scan harness; never add a `bench-*.sh` (it replaced `bench-scan.sh`, `bench-scan-cold.sh`, `bench-ram.sh`; `scripts/demo/*` is the GIF). `ab-compare.py` compares output, not speed, so it is not a bench script.
- `ab-compare.py` must show no difference for one binary against itself, also under load (#380): its docstring lists each noise source and its fix (one walker, `--io-threads=1` for worker output, progress-frame and JSON-tick normalisation, and reruns until A twice and B once ran on the same fresh-tree layout). Key a rerun only on inputs, never on anything a binary under test wrote: keying on the tree after an `sh` step let a misbehaving B run be skipped for one where it behaved. New noise gets a cause and a narrow fix there.
- Matrix of binaries × io-threads × walk-threads × hash-threads × env variants on trees from `scripts/demo/gen.py`, interleaved rounds; `median` is the headline, `--rss` adds peak RSS. Needs btrfs/xfs (checks reflink); scans `-rq`.
  - `-rq` without `-d` stops after the prune since the run skips the report it would not print (`dedupe-pipeline.md`): no group loads, no search-index build. Scan numbers recorded before that include the work (a warm 100k-file rescan 0.66 -> 0.19 s, a first scan 1.73 -> 1.20 s): do not compare them with later ones, and an A/B against a base from before shows it as a gain.
- By default a cell passes no thread option, so it runs the binary's storage defaults (`io-threads.md`): what a user gets. `--io-threads N` passes `--io-threads=N --cpu-threads=N`, `auto` passes neither. The default was 8 until #399: "default" runs then had 8 hashers where users on an SSD get 32, and on the NAS that hid a 10% gap and a change that only pays at 32 (#398's wait for work). Pass `--io-threads 8` to compare with numbers from before. `--walk-threads`/`--hash-threads` add those flags (a base without `--walk-threads` gets `DUPEREMOVE_WALK_THREADS`; one without `--hash-threads` is refused). `--dry-run` prints each cell's command line.
- `--rerun` times reruns: each cell first scans into its own hashfile (untimed, warm), and every timed run starts from a copy of it. A rerun is walk-bound where a first scan is hash-bound (`scan-walk.md`), so walker changes show only here.
- `--hashfile F` (with `--rerun`, one profile) starts every timed run from a reflink copy of F, seeded into the workdir once; F is only read. Every binary must accept F's schema. The 5.4M-file case: `--tree /home/.oans-bench/p --hashfile /var/tmp/oans-bench/413/p413.hash`, warm ~6.5 s per run plus ~1 min of setup (the file count and one untimed warm-up run).
- `--stats[=REGEX]` runs with `DUPEREMOVE_SCAN_STATS=1` and prints each `scan-stats:` counter's median per cell, in the cells' columns: the 20 whose medians differ most first (a floor per unit keeps 0-vs-1 counts down), or every key REGEX matches. Keys are read generically from the lines (`parse_scan_stats()`: line kind, segment, field, e.g. `consumer.row-write.lock-wait`), so a new counter needs no change; `scripts/test_bench.py` (in `make lint`) pins them on real lines.
- `--tree PATH` (repeatable) benchmarks any directory as a profile `tree:NAME`; only tmpfs/ramfs is refused up front (`fs-probe.md`: other filesystems oans probes itself). `--args=STR` adds oans options to every run, walked with oans's getopt table (`OANS_SHORT`, `OANS_LONG`, pinned against `src/cli.c` by `test_bench.py`): a word that is no option's value is refused (oans would scan it as one more root, and with `-d` dedupe it), and so are `--`, unknown and abbreviated options.
- `-d` (also in `-rd`) only on a generated profile tree or a `--tree` strictly inside `~/.itest-scratch` (not that directory itself: it is `DUPEREMOVE_TEST_DIR`, other agents' integration trees); `--workdir` grants nothing, since it can be `~`. And only for a matrix of one timed run without `--rerun`: every later run dedupes nothing (`scripts/bench-dedupe.py` times dedupe). A generated tree loses its manifest before that run, so a failed or interrupted run cannot leave a deduped tree that still counts as current. A review got past the first guard four ways (`--workdir ~`, `--workdir /home --tree`, `--args="-d ~/git"`, `--tree ~/.itest-scratch --args="-rd ~"`); `test_bench.py` runs each.
- `--host USER@HOST` builds each `build:REF` there from `git archive` (cached in its `~/.cache/oans-bins`), copies `bench.py` and `gen.py` over and runs the same command line there under `ssh -tt`, so Ctrl+C reaches the remote run and its cleanup (bench.py removes its hashfile copies on Ctrl+C, hangup and `SIGTERM`); paths are the host's, the build drops the host's `CC`/`CFLAGS` like `build_ref()`, and an interrupted build removes its directory; only `build:REF` binaries (default `new=build:HEAD`, so push or commit first). The NAS is `podfather@speichi` (6-core 5500GT, cold works).
- These replace the loops agents wrote by hand (one session: 79 `DUPEREMOVE_SCAN_STATS=1` runs, 19 of them `for i ..; rm hash*; drop_caches; ./oans | grep scan-stats` loops; 48 hand-built base binaries; 36 `cp --reflink` hashfile snapshots; 27 ssh runs with a remote `git archive` build). A measurement `bench.py` cannot express gets a flag here, not a loop.
- `--bin LABEL=build:REF` builds REF once per commit SHA, cached in `~/.cache/oans-bins` (from `git archive`, no worktree), so a moving ref like `origin/main` never serves a stale build.
- With exactly two binaries it prints a `delta` line: median wall % plus the largest min-max spread, inside which a delta is noise. It warns when both binaries are byte-identical.
- Profiles are `PROFILES` keys: `realistic` (default regression check), `mixed` (bandwidth-bound hashing), `bigfile` (idle tail; `--io-threads 2`), `many` (~250k tiny; find_dupes pool + walk), `big` (read buffers; `--rss`), `fragmented` (8 × 512 MiB at ~32k extents; `--warm`, `--io-threads 2`), `git` (`--external`, default `~/git`), and any `--tree`. ~10 s cold.
- Only `fragmented` has many extents per file (real trees ~1), so only it sees per-file extent-list cost, like the O(extents²) `get_extent` scan (49% of CPU until #134). `_fragment` must `sync` before rewriting, or no CoW happens and it yields ~6k extents, not ~32k.
- Cold is the default (`--warm` opts out), via passwordless `sudo tee /proc/sys/vm/drop_caches`; `sudo -n true` still needs a password, so check `sudo -n -l` before telling an agent cold runs need sudo (one brief did, and #413 shipped without cold numbers).

## The two exceptions

- `scripts/bench-dedupe.py` times dedupe, since `bench.py` only scans and dedupe mutates the tree, costly only larger-than-RAM. It times hash and hash+dedupe of N `--reflink=never` copies cold under a `MemoryMax`-capped `systemd-run --user --scope`, restores them between rounds, `--verify` checks `btrfs filesystem du -s`, reuses `bench.py`'s `drop_caches`/reflink helpers and builder (`--baseline build:REF`), and produces `docs/benchmarks.md`'s larger-than-RAM numbers. `build:897a222` (pure-upstream base) is the only valid baseline; `../duperemove` and `../dm-backports` carry fork commits.
- `scripts/bench-queries.py` runs each dedupe-phase query from the dbfile sources named in `SOURCES`, at `--base` (default `origin/main`) and in the working tree (via `cc -E`), on cached synthetic hashfiles (`blocks`, `fragmented`, `snapshots`, `manyfiles`; `--workdir`); exit 1 if results differ. Run it for any `GET_DUPLICATE_*`/`COUNT_*` change and read the temp-write column: it exposed #260, #265, #270, which time hides on a fast disk.

## Method

- A speed change starts with its upper bound: the most it can save, from `DUPEREMOVE_SCAN_STATS` (`bench.py --stats`) or `perf` on the run it targets, on both machines where it matters. Under about 5% of wall: ask before building. Otherwise prototype it and `bench.py --bin` the prototype before tests, bug blocks and review. #396 (19.2 -> 14.2 syscalls per file, wall unchanged) and #401 (total lock hold unchanged, 2.21 s) each cost ~80 agent minutes, then were dropped on a bound the scan stats already showed.
- A memory change is measured on a warm rerun (`rss-trace.py`) and its wall on `bench.py -p many`. A 5-minute first run of the 5.4M-file tree swung 272 -> 372 s with the disk's slow-read mode and showed no RSS the warm rerun did not.
- Synthetic trees: `scripts/demo/gen.py` writes files from a `<bytes>\t<path>` job list; 16 agents wrote their own `seq` + `head -c /dev/urandom` loops.
- Never trust `strace -c` (showed `statx` 66%, really ~7%). Use `perf record -g --call-graph dwarf` for where time goes, `perf stat -e task-clock` for A/B wall clock.
- SQLite internals: Fedora's `libsqlite3` is stripped and LTO-inlined; `perf` resolves it with `DEBUGINFOD_URLS` set. Build oans with `OPT="-O2 -fno-omit-frame-pointer"` (a separate tree) so `-g` stacks reach the oans caller; `scripts/perf-scanw.py`'s docstring has the run.
- A/B distinctly named binaries, confirm they differ (a stale object once hid a ~24% win), interleave runs.
- A lone result contradicting prior profiling is probably a measurement bug; reconcile before acting.
- A slow job (CI, a replay, a gate): timestamp each phase before redesigning, and remove fixed per-call cost before adding parallelism. Mutation CI's ~35 s per bug file (lanes built from nothing, idle lanes at each file's tail) first got 6-way sharding; one queue over every file (`scripts/mutate/replay.py`, #379) then replaced it, 20 → 2.5 minutes.

## Memory (#413)

- `scripts/rss-trace.py -- CMD` samples RSS over time and splits it at the end of the scan (`DUPEREMOVE_SCAN_STATS=1`'s `scan-stats: consumer` line); `heaptrack --record-only -o F` then `heaptrack_print -f F.zst -p 1 -a 1 -s 0` names the call sites (`-s 8`: their callers). heaptrack adds ~1 µs per allocation (a 420k-file first scan 7 -> 17 s); `MALLOC_ARENA_MAX` does not help (`dead-ends.md`).
- Peak RSS, 5.4M-file home snapshot (722 GiB, btrfs, NVMe, 32 cores, 32 hashers), cf5cd0f, warm: first run `-r --hashfile` 2944 MB at 16 walkers, 3120 MB at 8 (wall 399/350 s); without a hashfile 4699/4940 MB; rerun `-rq` 1858-1865 MB at 16, 1662-1724 MB at 8 (wall 8.0/8.5 s); cold reruns after #414: 171/153 MB (`scan-walk.md`).
- Where (heaptrack, first run, 16 walkers, before #413's blocks): heap peak 2.24 GB, 1.99 GB of it the walker-to-consumer file queue (`item_new()`, ~377 B per file: `struct statx` 256 B, the path 112 B on average). A warm walk lists the tree in ~20 s; the consumer takes 229 s (row-write 195 s behind the hashers on the write lock), so the queue holds the whole tree. SQLite 73 MB, read buffers 34 MB (32 × 1 MiB), fiemaps and hash rows in flight ~90 MB. A warm rerun's peak is the same queue (consumer 7 s).
  - The queue in blocks (#413, `scan-walk.md`): ~60 B of heap per queued file, the directory's path once per block and per file a 48-byte `struct walk_stat` and its name. Warm rerun, 16 walkers: heap peak 1.84 GB -> 399 MB (queue 1.77 GB in 5.48M `item_new()` calls -> 328 MB in 581k blocks, 9.4 files each), peak RSS 1894-1952 -> 493-501 MB, wall 8.0-8.2 -> 7.2-7.4 s; first run 2942/3194 -> 1525/1609 MB; cold rerun 177-180 -> 152-153 MB. All of #413 (`bench.py --rerun -r 3 --rss --hashfile`, 16 walkers, cold), cf5cd0f vs 7815805: median wall 13.12 vs 12.92 s (noise), user CPU 15.9 vs 13.5 s, `describe` 8.1 vs 7.4 s, peak RSS 179 vs 153 MB.
  - Without a hashfile the consumer is done after 42 s and the csum queue holds the rest of the tree while hashing runs ~280 s (~190 B per queued file: `struct file_to_scan` and its path), beside the in-memory database (about the hashfile's size, 2.0 GB).
  - The seen-inode set at 5.36M inodes: 2^23 slots, 134 MB, plus the old 67 MB while it grows (`scan-walk.md`). Only a run that writes a row for every file fills it; presizing it is a dead end (`dead-ends.md`).
- After the scan the freed queue and seen-inode set stayed in glibc's arenas, so a `-r` rerun's 65 s report ran at 1.4 GB (`malloc_trim(0)` through `gdb` took it 1.18 GB -> 92 MB). `release_scan_memory()` (`dedupe_driver.c`, #413) now trims once after `filescan_free()`: 12-15 ms on the 5.4M-file warm rerun, report phase ~280 -> ~130 MB. Untested: no unit test reaches `scan_files()`, and an RSS assertion would depend on the allocator, so a mutant deleting the call survives.
- Allocations per file: first run 21.8 (117M calls): SQLite 9.6 (lookup 2, row upsert ~3, extent insert ~1, 2 reallocs), the running checksums 4.6 (a wrapper and an XXH3 state for the file digest and each extent's; none since #413, below), `strdup` 2.1 (the row's filename, the csum request's path), and one each for the queue item, the csum request, the fiemap and two hash-row arrays. Rerun 6.1: the queue item, 4 in SQLite's lookup step (two cursors, two `sqlite3VdbeMemGrow()`; the listing connection had no lookaside then, `hashfile-sqlite.md`) and the stored filename's copy. The queue's blocks (#413) took the 5.4M-file warm rerun from 35.4M to 30.5M calls (6.47 -> 5.58 per file) and `many`'s from 6.89 to 6.10 (one block per directory of 5). The lookaside on the run's handle (#413, `hashfile-sqlite.md`) took the warm rerun to 8.6M calls (1.58 per file): 6.1M the stored filename's `strdup()`, ~0.6M each per directory (`opendir()`, `process_dir()`, a GLib one, the queue's block), SQLite 34k in all. The checksum states held in `struct hash_core` and reset per use (#413, `hash-resume.md`) took `many`'s first run from 4.67M to 3.67M calls (18.7 -> 14.7 per file; digests and extent rows byte-identical); `bench.py -r 7` cold first runs, base/new median wall: `many` 5.14/5.17 s, `realistic` 3.60/3.64 s, warm (`-r 9`) 4.52/4.55, 3.42/3.43 s, all inside the min-max spread, user CPU equal or 1% lower. The allocations were tcache hits: kept for the count, not for speed.
- Dedupe phase, a `--reflink=never` copy of `many` (250k files, 50k groups of 4), `-d` from a scanned hashfile: peak RSS 126 MB, heap 100 MB: SQLite page caches 64 MB, per member a filerec (58 B), an extent (51 B) and its name, every filerec of a window alive at once; 87 allocations per group, 48 of them SQLite's.
