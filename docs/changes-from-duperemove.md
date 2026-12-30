# What oans changes from duperemove

oans is a fork of [duperemove](https://github.com/markfasheh/duperemove) by Mark
Fasheh. The engine is the same, retuned end-to-end for **re-running regularly on
a big, mostly-stable tree**. The short version: warm re-runs skip everything
already hashed *and* already shared, the dedupe phase stops reprocessing groups
across passes and stays fast even when the tree is larger than RAM, an upstream
data-loss-adjacent hashfile bug is fixed, and you get real observability
(`--stats`, `--history`, `--json`, `--progress=json`) plus set-and-forget
scheduling.

## Differences to know about

- **Hashfiles are not interchangeable.** oans brands its hashfile with its own
  SQLite `application_id`; oans and duperemove will each rebuild rather than
  read the other's. Hashfiles are only caches, so nothing is lost.
- **CLI**: a few additions (`--stats`, `--history`, `--json`, `--progress=json`,
  `--min-filesize`, `--walk-threads`/`--hash-threads`/`--dedupe-threads`/
  `--search-threads`, `--no-color`, `-q`), a few legacy/testing
  options removed.
- Scripts written for duperemove work with `oans` in its place, including the
  stable `net change in shared extents` output line. oans installs no
  `duperemove` name, so both can be installed side by side.

## Measured effect

These numbers come from four benchmarks: **oans vs duperemove 0.15.2 on a
real home directory** (5.4M files, 722 GiB: first run and re-run, cold), a **warm
re-run** on a real btrfs tree (2.07M files, ~230 GiB), **re-runs of the 5.5M-entry
tree** release to release, and a **larger-than-RAM** dedupe (a ~10.5 GiB tree
with the page cache capped to 4 GiB — the normal case for a NAS or backup
target). Your mileage depends on your data and filesystem; the exact trees,
commands and comparison binary are documented in the
**[benchmark methodology](benchmarks.md)**:

| Change | Effect |
|---|---|
| All of it, vs duperemove 0.15.2 on a real home directory (5.4M files, 722 GiB, cold) | First run **35 min → 6.2 min** (5.8×), re-run **11 min → 92 s** (7.3×); peak RSS **2.2–2.6 GiB → 1.5 GiB** and **430 → 160 MiB**; 3.4× less written to disk. duperemove left 2,809 files ending in a hole unhashed — [details](benchmarks.md#oans-vs-duperemove-0152-on-a-real-home-directory) |
| Skip already-shared files up front | Warm re-run **~11 min → ~92 s** vs upstream (best case; cold first runs gain less) |
| Copy hashes when a file's physical layout is one already hashed | Snapshot tree scan **2.36 s → 0.65 s (3.6×)** on 4 snapshots of 7.5 GiB, cold; a home directory of 15.3M files with one snapshot reads 691 GB instead of 935 GB. The ceiling is the number of copies. Flat on trees without snapshots |
| Streaming dedupe pipeline + page-cache prefetch | Larger-than-RAM dedupe **179.7 s → 13.8 s (~13×)** at **~2× lower peak RSS**, doing byte-for-byte identical work — [details](benchmarks.md#larger-than-ram-dedupe) |
| No cross-generation reprocessing of duplicate groups | Dedupe phase **~294 s → ~188 s (~36 %)**, kernel dedupe traffic halved, accurate accounting |
| Batched SQLite transactions (~10 s cadence) | **~24 % faster rescans**; hundreds of thousands of file-lock syscalls collapsed to a few hundred |
| 32 hashing threads on an SSD | First scans **~33 % faster** (a 159k-file, 8.9 GB tree 6.9 s → 4.6 s, cold); a hashing thread mostly waits on its read |
| Parallel directory walk (`--walk-threads`) | 16 walkers on an SSD: **10–38 % faster** cold reruns of real trees than 8 |
| Re-runs of a 5.5M-file tree, v1.15.0 → now (16 walkers, a cheaper walk queue, fewer allocations) | Cold **24.0 s → 12.8 s**; warm **10.6 s → 6.4 s** at **1.9 GB → 490 MB** peak RSS; a first run peaks at **~1.6 GB instead of ~3.0 GB** — [details](benchmarks.md#re-runs-of-a-55m-file-tree-release-to-release) |
| Scan writes in batches (one write-lock take per 16 files) | A cold 250k-file first scan **~14 % faster** on a 6-core NAS at 32 hashing threads; ~10 % less CPU |
| Compact 64-bit path-hash index | Smaller hashfile (**39.7 vs 70.9 MiB** on the larger-than-RAM tree), faster path lookups |
| Skip post-dedupe extent measurement on interactive runs | An open + 2 `FIEMAP` ioctls saved per group member |

## 🔒 Correctness & hardening

- **Hardlink hashfile-emptying hazard fixed.** `INSERT OR REPLACE` on
  `UNIQUE(ino, subvol)` could cascade-delete rows for other links to an inode and
  silently empty the hashfile while exiting 0; an in-memory `seen_inodes` guard
  and a regression test pin it.
- **Files whose absolute path exceeds `PATH_MAX`** (4096 bytes) are hashed and
  deduped instead of skipped — the kernel rejects any single over-long path
  argument, so oans walks the tree in bounded segments.
- **Use-after-free & leak fixed** when a rejected hashfile is recreated (a closed
  handle was handed back to the caller); found by running the whole suite under
  valgrind, which is now a CI job.
- **Two dedupe-phase races fixed**, both caught by tooling now wired into CI: a
  use-after-free between the block-hash search and batch teardown, and one found
  by ThreadSanitizer in the thread-pool lifetime handling.
- **Dedupe robustness:** stop spinning when a round makes no progress
  (upstream #396/#407), clamp the source range to file size to avoid `EINVAL`,
  fix the infinite loop on NoCOW files (upstream #376), and skip members whose
  size changed since the scan.
- **Sparse-file fixes:** handle files with a trailing hole (upstream #374); hash
  the actual block, not a stale zero check. On a real home directory duperemove
  0.15.2 reported 2,809 files ending in a hole as "changed" and never hashed them
  (33.8 GiB, 623 of them with a duplicate); oans hashes them all
  ([benchmark](benchmarks.md#errors-and-warnings)).
- **Uninitialised-memory fix** in UUID config load, with a committed valgrind
  suppressions file for the one library false-positive.
- **In-memory (no `--hashfile`) “database table is locked” fixed** (shared-cache
  read/write connection split).
- **Robust output:** 32-bit-correct counters, sanitized filenames in the status
  line, no `-nan%` bar.
- **`busy_timeout`** so transient lock contention retries instead of failing.
- **Report modes open the hashfile read-only** — `--stats`/`--history`/`--json`
  are safe to run while a scan or dedupe is in progress.
- **Refuse unsupported-fs roots up front** instead of silently storing 0 files;
  hint at permissions when a hashfile can't be opened; report a version even when
  built outside a git checkout (upstream #387).

## ⚡ Performance & memory

- **Skip already-shared files up front** (upstream #331) — the headline
  warm-rescan win.
- **Streaming dedupe pipeline:** one persistent worker pool for the whole dedupe
  phase, with the next batch of duplicate groups loaded while the current one
  dedupes — no pool drain between batches or passes, and Ctrl+C still resumes
  exactly where it left off.
- **No cross-generation reprocessing** of duplicate groups that span passes
  (halves kernel dedupe traffic, fixes accounting).
- **Fixed an O(extents²) scan on fragmented files** — it was 49 % of all CPU on a
  heavily fragmented tree, the shape a long-lived dedupe target degrades into
  since dedupe fragments what it shares.
- **Fast dedupe on trees larger than RAM:** keep just-hashed data in the page
  cache for the dedupe phase and prefetch each `FIDEDUPERANGE` round, so the
  kernel byte-compares from RAM instead of a slow cold re-read — **~13× faster**
  than upstream under memory pressure ([benchmark](benchmarks.md#larger-than-ram-dedupe)).
- **Batched SQLite transactions** (~10 s cadence) for both the change-detection
  reads and writes — hundreds of thousands of per-file lock syscalls collapse to
  a few hundred (~24 % faster rescans).
- **Parallel directory walk** (`--walk-threads`), 16 walkers on an SSD: a
  rerun with an up-to-date hashfile is bound by the walk, and cold reruns of
  real trees take 10–38 % less time than with 8 (up to 54 % against the old
  default of 4 on a 4-core machine).
- **Compact 64-bit path-hash index** instead of the full-path index. The files of
  neighbouring directories are neighbours in it, so a first scan of many
  millions of files no longer writes a random index page per file.
- **Largest-files-first (LPT) hashing** to shorten the idle tail.
- **fiemap streamlining:** ranged queries in the dedupe phase, one shared core,
  a single ioctl for the rescan extent, and a resume cursor that kills an
  O(n²) rescan.
- **Skip blocks without data**, holes and preallocated extents, in sparse files:
  their zeroes are hashed without a read, so a sparse file matches its dense
  copy; grow the scan's hash arrays geometrically, not one element at a time.
- **Fewer redundant lookups:** cache per-device fs verification and btrfs
  subvolume lookups; build find-dupes indexes after the scan; drop indexes that
  duplicate a UNIQUE prefix.
- **Scan writes in batches:** the scan's file rows and the hashing threads'
  finished files are written 16 at a time under one take of the write lock, a
  hashing thread briefly waits for more work before writing a short batch, and
  SQLite keeps a statement's undo pages in memory up to 120 KiB instead of
  spilling them to a temp file. A cold 250k-file first scan is ~14 % faster on a
  6-core NAS at 32 hashing threads.
- **A cheaper walk queue:** walkers hand files to the scan in blocks of one
  directory with only the stat fields it reads (~60 bytes per file instead of
  ~380), and the scan takes the whole queue at once. A warm re-run of a
  5.5M-file tree went from 10.6 s at 1.9 GB peak RSS to 6.4 s at 490 MB; a
  first run of it peaks at ~1.6 GB instead of ~3.0 GB.
- **Fewer allocations:** a SQLite lookaside on the run's own connection and
  checksum states reused per file: a warm re-run makes 1.6 allocations per file
  (was 6.5). Memory freed after the scan goes back to the system, so a `-r`
  report no longer runs at the scan's peak (~280 → ~130 MB).
- **Each group of identical files is loaded once**, in one pass over an index,
  not once per batch of generations with a member of it: 2.7 instead of 14.6 s on
  2M files, half of them in groups of four spread over the tree. Its target is
  one lookup: with two other changes that had taken a `-r` report over 15.3M
  files from almost 10 minutes to about 4.
- **The dedupe phase commits every 256 groups or 100 ms**, not after each
  group, and a `-q` scan without `-d` skips the duplicate report it would
  discard.
- **Lower peak RSS:** SQLite cache 256 MB → 64 MB per connection, per-role cache
  budgets, smaller read buffers, and an open-addressing `seen_inodes` set instead
  of a `GHashTable`.

## 📊 Observability

- **`--stats`** — a full hashfile report: file/hash counts, logical duplication
  ratio, file-size summary, free space a VACUUM would reclaim, and the top
  duplicate groups (size × copies, with an example path).
- **`--history`** — a per-run timeline of space actually reclaimed, plus lifetime
  totals, from an appended `run_history` table.
- **`--json`** — a flat metrics object for jq / Telegraf / dashboards.
- **`--progress=json`** — one JSON object per phase (~1/s) to stderr, ending with
  a `done` event, for monitoring scheduled runs; stdout untouched.
- **Scan diagnostics** (`DUPEREMOVE_SCAN_STATS`) — queue starvation,
  write-lock contention and hold times, and where the hashing threads' time
  goes.

## 🎯 UI & output

- **Unified live progress UI** across scanning / hashing / dedupe / done — one
  stable, colorful status line with rate, percentage, runtime and a weighted-ETA,
  a `mapping:` pre-read phase, and a summary block.
- **Honest reporting:** the summary reports disk space *actually freed*
  (one physical copy kept per group), not an inflated shared-extents figure.
- **Progress polish:** hashing throughput shown during the scan phase, workers
  marked idle when the queue starves, ellipsized path middles so the numbers stay
  visible, always-human sizes, no bar pinned at 100 %, no live-block drift,
  files-examined shown during listing, quieter per-file errors, and “Skipping
  dedupe” no longer collides with the status bar.
- **Self-contained `--help`/usage** instead of shelling out to `man`.

## ⏰ Operations, packaging & compatibility

- **Self-describing hashfile:** each run stores its options, roots and excludes,
  so a bare `oans --hashfile=FILE` replays the last run incrementally — the basis
  for zero-config scheduling.
- **systemd `oans@` service/timer templates** (`make install-systemd`) for
  weekly, idle-priority dedupe, with a **[NAS quick-start guide](nas-quickstart.md)**.
- **Background priority by default:** every run, by hand or from the timer,
  runs at nice 19 and in the idle I/O class, like the systemd unit, so it
  gives way to other work (the I/O class only where the disk's scheduler
  honours it, see the man page); `--priority=normal` keeps the inherited one.
- **Storage-aware thread defaults, one option per pool:** `--walk-threads`,
  `--hash-threads`, `--dedupe-threads` and `--search-threads` each default from
  the detected backing storage (SSD vs single spinning disk vs multi-device
  pool); on an SSD the hashing pool gets 32 threads, since a hashing thread
  mostly waits on its read. `--io-threads=N` sets the first three at once,
  and `--cpu-threads` is the old name of `--search-threads`.
- **`--exclude` takes `.gitignore`-style patterns** (as git, ripgrep and fd do):
  a bare name like `@eaDir` or `node_modules` matches at any depth, `**` crosses
  directories, a trailing `/` means directories only. Patterns that match
  nothing are reported instead of failing silently.
- **`--min-filesize`**, the per-pool thread options, **`--no-color`** and **`-q`** added;
  the legacy `--fdupes` mode and other dead/testing options removed.
- **Automatic housekeeping:** prune deleted files from the hashfile after a scan
  (stat-based), then VACUUM when that left a quarter of it free.
- **Branded hashfile** (SQLite `application_id`, format 5.1) so oans and
  duperemove never misread each other's caches.
- **Drop-in compatibility:** a close superset of duperemove's CLI, and the
  stable `net change in shared extents` output line.
- **Packaging & release:** prebuilt x86_64 tarball attached to each GitHub
  release (`scripts/release.sh`), AUR `PKGBUILD`s, and a hand-drawn logo +
  scripted demo GIF.
- **Build & CI hardening:** `src/` layout, `-Wextra`/hardened flags with warnings
  as errors, reproducible builds, and CI running the unit + integration suites
  against real btrfs *and* XFS — plus a valgrind pass and clang
  ASAN/UBSAN/TSAN legs. `make check-all` runs every CI leg locally.
- **`make TEST_HOOKS=0`** builds without the `DUPEREMOVE_*` environment hooks
  the test suite uses to steer a run; `oans --version` then says so.
