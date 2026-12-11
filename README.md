# oans

**Fast, safe, set-and-forget deduplication for btrfs and XFS.**

[![CI](https://github.com/martinus/oans/actions/workflows/ci.yml/badge.svg)](https://github.com/martinus/oans/actions/workflows/ci.yml)
[![License: GPL v2](https://img.shields.io/badge/License-GPL_v2-blue.svg)](LICENSE)

<!-- The demo GIF is a GitHub attachment (on PR #409), not a repository file, so
     re-recording it does not grow the history. To replace it: run
     scripts/demo/record.sh (see its header; this one used copies of ~/.rustup,
     ~/.cargo, a Linux clone with its git objects, a `git archive` of Linux v6.12,
     AFLplusplus and bitcoin: 15 GB, 422k files), drag demo.gif into any issue or
     PR comment, and put the user-attachments URL below. -->
<p align="center">
  <img src="https://github.com/user-attachments/assets/38651df7-e4e8-483f-8fbe-7dc2936a3d65" width="900"
       alt="oans scanning a large tree, deduplicating it, and reporting the space reclaimed">
</p>

<img src="assets/logo.png" align="left" width="180"
     alt="The oans logo, designed and drawn by my 8-year-old daughter">

oans (Austrian dialect for "one", logo by my daughter) finds files and extents
with identical content and asks the kernel to share their storage. It is a
performance-focused fork of
[duperemove](https://github.com/markfasheh/duperemove) by Mark Fasheh — same
proven engine, rebuilt for the workflow that actually matters: **re-running
regularly on a big, mostly-stable tree** (a NAS, a backup target, a build
server) and getting out of the way.

```console
$ sudo oans -dr --hashfile=/var/cache/oans/data.hash /srv/data
...
Summary
  Files scanned         421,631    13.8 GiB
  Files hashed          421,631    13.8 GiB
  Files deduped          20,070
  Duplicate groups       16,406
  Reclaimed                       929.5 MiB
  Elapsed                            10.0 s
```

> [!NOTE]
> Deduplication happens through the kernel's `FIDEDUPERANGE` ioctl, which
> **byte-compares every range before sharing it**. A bug can waste work or miss
> a dedupe — it cannot corrupt your data.

## Why oans?

| Feature | What you get |
|---|---|
| ⚡ **Fast where it counts** | On a real 5.4M-file / 722 GiB home directory, cold, against duperemove 0.15.2: the first run takes **6.2 min instead of 35 min** (5.8×) and a re-run **92 s instead of 11 min** (7.3×), with **~40 % less peak memory** on the first run and **~63 % less** on re-runs ([benchmark](docs/benchmarks.md#oans-vs-duperemove-0152-on-a-real-home-directory)). Without the duplicate listing (`-q`) the re-run takes **~13 s, in ~150 MB of RAM**. And when the tree is **larger than RAM** (the usual NAS/backup case), even a first-run dedupe is **~13× faster** (14 s vs 180 s): oans prefetches the data the kernel re-reads cold — [benchmark](docs/benchmarks.md#larger-than-ram-dedupe). |
| 📸 **Snapshots are close to free** | Hashing N snapshots of a subvolume used to read N× the data. Two files whose physical layout is identical are backed by the same stored bytes, so the second one's hashes are **copied instead of recomputed** — a 4-snapshot tree scans **2.36 s → 0.65 s** cold (3.6×, against a ceiling of 4×). The digest still means the same thing — the hash of the file's bytes — so no existing hashfile is invalidated, and a copy only happens after three independent checks agree. Trees without snapshots are unaffected. |
| 🪄 **Zero-config re-runs** | The hashfile remembers your options, paths and excludes. After the first run, `oans --hashfile=FILE` — nothing else — replays it incrementally. |
| ⏰ **Scheduling built in** | `sudo make install-systemd`, then `systemctl enable --now oans@data.timer`. Weekly dedupe at idle I/O priority, no cron scripts. |
| 📊 **Observability** | `--stats` shows what a hashfile holds and how much is duplicated; `--history` shows space actually reclaimed over time; `--json` exports metrics for dashboards; `--progress=json` streams live per-phase progress for monitoring scheduled runs. |
| 🎯 **Honest reporting** | A clean, colorful live progress display (rate + ETA) and a summary that reports the disk space *actually freed* — not an inflated shared-extents figure. |
| 🔒 **Hardened** | Fixes a data-loss-adjacent upstream bug (hardlinks could silently empty the hashfile), read-only report modes that are safe while a dedupe runs, and an integration suite CI runs against a real btrfs and XFS. |
| 🤝 **Drop-in compatible** | The CLI is a close superset of duperemove's, so a script switches by calling `oans` instead. oans installs only under its own name and sits beside an installed duperemove. |

## Quick start

> **Fedora** 44, 45 and rawhide (x86_64, aarch64), from
> [Copr](https://copr.fedorainfracloud.org/coprs/martinus/oans/):
>
> ```sh
> sudo dnf copr enable martinus/oans
> sudo dnf install oans
> ```

> **Ubuntu** 22.04, 24.04, 26.04 and 26.10 (amd64, arm64), from the
> [PPA](https://launchpad.net/~martin-ankerl/+archive/ubuntu/oans):
>
> ```sh
> sudo add-apt-repository ppa:martin-ankerl/oans
> sudo apt install oans
> ```

> **Prefer a prebuilt binary?** Grab the latest
> `oans-*-linux-x86_64.tar.gz` from the
> [releases page](https://github.com/martinus/oans/releases) — no build step;
> the tarball's `INSTALL.txt` lists the handful of runtime libraries. Otherwise,
> build from source:

<details>
<summary><b>Install build dependencies</b> (Fedora, Debian/Ubuntu)</summary>

```sh
# Fedora / RHEL
sudo dnf install gcc make libatomic pkgconf-pkg-config \
    glib2-devel sqlite-devel xxhash-devel \
    libuuid-devel libmount-devel libblkid-devel libbsd-devel

# Debian / Ubuntu
sudo apt install build-essential pkg-config \
    libglib2.0-dev libsqlite3-dev libxxhash-dev \
    uuid-dev libmount-dev libblkid-dev libbsd-dev
```

Requires Linux 3.13+ with a btrfs or XFS filesystem. On XFS, filesystem
identification is unprivileged on Linux 6.4+; on older kernels run oans as root
(a scheduled root job is unaffected).

</details>

```sh
make && sudo make install
```

`make TEST_HOOKS=0` builds without the `DUPEREMOVE_*` environment hooks the test
suite uses to steer a run; `oans --version` then says so.

> **Arch Linux:** not on the AUR yet (AUR sign-ups are closed). Build the
> package from the in-tree `PKGBUILD` ([`packaging/aur/`](packaging/aur):
> `oans` for releases, `oans-git` for `main`):
>
> ```sh
> git clone https://github.com/martinus/oans && cd oans/packaging/aur/oans
> makepkg -si
> ```

```sh
# 1. First run: hash the tree and deduplicate it (-r recurse, -d dedupe)
sudo oans -dr --hashfile=/var/cache/oans/data.hash /srv/data

# 2. Every run after that: only changed files are re-hashed,
#    already-shared files are skipped. No arguments needed.
sudo oans --hashfile=/var/cache/oans/data.hash

# 3. Optional: make it automatic (weekly, idle-priority)
sudo make install-systemd
sudo systemctl enable --now oans@data.timer
```

📖 **Setting this up on a NAS or home server?** Follow the
**[NAS quick-start guide](docs/nas-quickstart.md)** — a complete walkthrough
from first scan to scheduled, monitored dedupe.

## Watching it work

```sh
oans --stats   --hashfile=data.hash   # files, hashes, logical duplication (freed if deduped)
oans --history --hashfile=data.hash   # reclaimed space per run + lifetime total
oans --json    --hashfile=data.hash   # machine-readable metrics for a dashboard
```

These are read-only and safe to run while a scan or dedupe is in progress.
So is Ctrl+C, by the way: hashes are committed every ~10 s, and a restart
resumes where it left off.

For **live** progress of a running scan/dedupe — feeding a dashboard or a status
check instead of the interactive display — add `--progress=json`. It streams one
JSON object per phase (about once a second) to stderr, ending with a `done`
event, and leaves stdout untouched:

```sh
oans -qd --progress=json --hashfile=data.hash /srv/data 2>progress.jsonl
```

> [!TIP]
> On compressed btrfs (e.g. zstd), `Reclaimed` is a **logical** figure — the
> real disk space freed is smaller by roughly your compression ratio, because
> dedupe shares logical extents but disk holds compressed blocks. Compare
> `compsize` *Disk Usage* before/after for ground truth; *Referenced* staying
> constant is the proof nothing was lost.

## What the fork changes

Same engine as [duperemove](https://github.com/markfasheh/duperemove), retuned
end-to-end for **re-running regularly on a big, mostly-stable tree**. The short
version: warm re-runs skip everything already hashed *and* already shared, the
dedupe phase stops reprocessing groups across passes and stays fast even when the
tree is larger than RAM, an upstream data-loss-adjacent hashfile bug is fixed, and
you get real observability (`--stats`, `--history`, `--json`, `--progress=json`)
plus set-and-forget scheduling.

The headline speedups come from four benchmarks: **oans vs duperemove 0.15.2 on a
real home directory** (5.4M files, 722 GiB: first run and re-run, cold), a **warm
re-run** on a real btrfs tree (2.07M files, ~230 GiB), **re-runs of the 5.5M-entry
tree** release to release, and a **larger-than-RAM** dedupe (a ~10.5 GiB tree
with the page cache capped to 4 GiB — the normal case for a NAS or backup
target). Your mileage depends on your data and filesystem; the exact trees,
commands and comparison binary are documented in the
**[benchmark methodology](docs/benchmarks.md)**:

| Change | Effect |
|---|---|
| All of it, vs duperemove 0.15.2 on a real home directory (5.4M files, 722 GiB, cold) | First run **35 min → 6.2 min** (5.8×), re-run **11 min → 92 s** (7.3×); peak RSS **2.2–2.6 GiB → 1.5 GiB** and **430 → 160 MiB**; 3.4× less written to disk. duperemove left 2,809 files ending in a hole unhashed — [details](docs/benchmarks.md#oans-vs-duperemove-0152-on-a-real-home-directory) |
| Skip already-shared files up front | Warm re-run **~11 min → ~92 s** vs upstream (best case; cold first runs gain less) |
| Copy hashes when a file's physical layout is one already hashed | Snapshot tree scan **2.36 s → 0.65 s (3.6×)** on 4 snapshots of 7.5 GiB, cold; the ceiling is the number of copies. Flat on trees without snapshots |
| Streaming dedupe pipeline + page-cache prefetch | Larger-than-RAM dedupe **179.7 s → 13.8 s (~13×)** at **~2× lower peak RSS**, doing byte-for-byte identical work — [details](docs/benchmarks.md#larger-than-ram-dedupe) |
| No cross-generation reprocessing of duplicate groups | Dedupe phase **~294 s → ~188 s (~36 %)**, kernel dedupe traffic halved, accurate accounting |
| Batched SQLite transactions (~10 s cadence) | **~24 % faster rescans**; hundreds of thousands of file-lock syscalls collapsed to a few hundred |
| 32 hashing threads on an SSD | First scans **~33 % faster** (a 159k-file, 8.9 GB tree 6.9 s → 4.6 s, cold); a hashing thread mostly waits on its read |
| Parallel directory walk (`--walk-threads`) | 16 walkers on an SSD: **10–38 % faster** cold reruns of real trees than 8 |
| Re-runs of a 5.5M-file tree, v1.15.0 → now (16 walkers, a cheaper walk queue, fewer allocations) | Cold **24.0 s → 12.8 s**; warm **10.6 s → 6.4 s** at **1.9 GB → 490 MB** peak RSS; a first run peaks at **~1.6 GB instead of ~3.0 GB** — [details](docs/benchmarks.md#re-runs-of-a-55m-file-tree-release-to-release) |
| Scan writes in batches (one write-lock take per 16 files) | A cold 250k-file first scan **~14 % faster** on a 6-core NAS at 32 hashing threads; ~10 % less CPU |
| Compact 64-bit path-hash index | Smaller hashfile (**39.7 vs 70.9 MiB** on the larger-than-RAM tree), faster path lookups |
| Skip post-dedupe extent measurement on interactive runs | An open + 2 `FIEMAP` ioctls saved per group member |

<details>
<summary><b>Everything the fork changes</b>, grouped — correctness, performance, observability, UI, packaging</summary>

#### 🔒 Correctness & hardening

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
  ([benchmark](docs/benchmarks.md#errors-and-warnings)).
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

#### ⚡ Performance & memory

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
  than upstream under memory pressure ([benchmark](docs/benchmarks.md#larger-than-ram-dedupe)).
- **Batched SQLite transactions** (~10 s cadence) for both the change-detection
  reads and writes — hundreds of thousands of per-file lock syscalls collapse to
  a few hundred (~24 % faster rescans).
- **Parallel directory walk** (`--walk-threads`), 16 walkers on an SSD: a
  rerun with an up-to-date hashfile is bound by the walk, and cold reruns of
  real trees take 10–38 % less time than with 8 (up to 54 % against the old
  default of 4 on a 4-core machine).
- **Compact 64-bit path-hash index** instead of the full-path index.
- **Largest-files-first (LPT) hashing** to shorten the idle tail.
- **fiemap streamlining:** ranged queries in the dedupe phase, one shared core,
  a single ioctl for the rescan extent, and a resume cursor that kills an
  O(n²) rescan.
- **Skip all-hole blocks** in sparse files; grow the scan's hash arrays
  geometrically, not one element at a time.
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
- **The dedupe phase commits every 256 groups or 100 ms**, not after each
  group, and a `-q` scan without `-d` skips the duplicate report it would
  discard.
- **Lower peak RSS:** SQLite cache 256 MB → 64 MB per connection, per-role cache
  budgets, smaller read buffers, and an open-addressing `seen_inodes` set instead
  of a `GHashTable`.

#### 📊 Observability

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

#### 🎯 UI & output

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

#### ⏰ Operations, packaging & compatibility

- **Self-describing hashfile:** each run stores its options, roots and excludes,
  so a bare `oans --hashfile=FILE` replays the last run incrementally — the basis
  for zero-config scheduling.
- **systemd `oans@` service/timer templates** (`make install-systemd`) for
  weekly, idle-priority dedupe, with a **[NAS quick-start guide](docs/nas-quickstart.md)**.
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
  (stat-based), then VACUUM when a build or prune left it worth it.
- **Branded hashfile** (SQLite `application_id`, format 5.0) so oans and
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

</details>

Full reference — every option, FAQ, examples: **[oans man page](docs/man/oans.md)** (`man 8 oans` once installed).

## How it compares

**vs. [bees](https://github.com/Zygo/bees):** bees is an always-on daemon doing
continuous, block-level dedupe across the *whole* filesystem. oans is the other
trade-off — an *offline, batch* tool you point at specific trees and run on a
schedule (or a systemd timer): no resident daemon, no constant background I/O,
plus per-run stats, history and honest accounting. Pick bees for always-on
whole-fs dedupe; pick oans for scheduled, observable, targeted runs.

**vs. ZFS deduplication:** ZFS dedupes inline and keeps a large dedupe table
permanently in RAM (on the order of 1–5 GiB per TiB of data), and it's hard to
undo. oans needs no dedupe table and no permanent RAM cost — you run it when you
want, on the btrfs/XFS you already have.

**vs. upstream duperemove:** the same engine, tuned for *re-running regularly*
and for trees **larger than RAM**: on a real 5.4M-file home directory a first
run is [5.8× and a re-run 7.3× faster](docs/benchmarks.md#oans-vs-duperemove-0152-on-a-real-home-directory),
and a larger-than-RAM dedupe [~13× faster](docs/benchmarks.md#larger-than-ram-dedupe). See
[What the fork changes](#what-the-fork-changes) above, and the
attribution below.

## Relationship to duperemove

oans builds on
[duperemove](https://github.com/markfasheh/duperemove); all of the original
design and code is the work of **Mark Fasheh** and the upstream contributors,
and none of this exists without them. The fork's improvements were developed
with the help of AI tooling; every change was reviewed, tested, and benchmarked
on real btrfs data before landing. By design the tool cannot put your data at
risk regardless: dedupe is performed by the kernel's `FIDEDUPERANGE` ioctl,
which byte-compares every range before sharing it (see the note near the top),
so the worst a bug can do is waste work or miss a dedupe.

Differences to know about:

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

## Links

- 🚀 [NAS quick-start](docs/nas-quickstart.md) — scheduled dedupe on a NAS/server, step by step
- 📖 [Man page](docs/man/oans.md) — full option reference, FAQ, examples
- 📊 [Benchmarks](docs/benchmarks.md) — warm re-runs, re-runs of a 5.5M-file tree release to release, and the larger-than-RAM dedupe, and how the numbers were measured
- ⏰ [systemd templates](systemd/README.md) — the `oans@` service/timer units
- 🧪 [Test suite](tests/) — Python integration tests (stdlib-only) run by [CI](.github/workflows/ci.yml)
- 🏗️ [Architecture](docs/architecture.md) — how the source is layered, what one run does, threads and ownership, the hashfile, and where to start reading
- ⬆️ [Upstream duperemove](https://github.com/markfasheh/duperemove) and its [wiki](https://github.com/markfasheh/duperemove/wiki)

## License

[GPL-2.0](LICENSE), same as upstream.
