# Benchmarks

The headline numbers in the [README](../README.md) come from the measurements
below. They are one person's results on one machine and a few datasets; **your
mileage depends heavily on your data, filesystem and hardware.** Everything here
is reproducible — the point is that you can re-run it on your own tree rather
than trust a number.

There are four scenarios:

1. **[oans vs duperemove 0.15.2 on a real home directory](#oans-vs-duperemove-0152-on-a-real-home-directory)**
   — the README's headline: a first run and a re-run of a 5.4M-file, 722 GiB
   tree, cold, with peak memory, disk writes and every error either tool
   printed; plus a smaller tree and a dedupe of a copy of it.
2. **[Warm re-runs on a large tree](#warm-re-runs-on-a-large-tree)** — the
   everyday workflow: re-scan an already-hashed, already-deduped tree and skip
   the work that is already done.
3. **[Re-runs of a 5.5M-file tree, release to release](#re-runs-of-a-55m-file-tree-release-to-release)**
   — the same workflow on a much bigger tree, tracking oans against its own
   last release: time and peak memory.
4. **[Larger-than-RAM dedupe](#larger-than-ram-dedupe)** — a first-run dedupe of
   a tree that does not fit in the page cache, where the kernel's dedupe re-read
   goes cold and oans prefetches it.

Scenarios 1, 2 and 4 compare oans against upstream
[duperemove](https://github.com/markfasheh/duperemove) **0.15.2** (its latest
release and the fork's base), on the same tree and hardware, with runs
interleaved to cancel drift.

---

## oans vs duperemove 0.15.2 on a real home directory

The README's headline numbers. Both tools scan the same real data, cold,
each at its own defaults, with the runs interleaved.

### TL;DR

A read-only btrfs snapshot of a home directory: **5.36M files, 722 GiB**.

| Cold, no dedupe (`-r --hashfile`) | duperemove 0.15.2 | oans (main, d9114f7) | |
|---|---:|---:|---:|
| **First run** (empty hashfile) | 35.4 min (2,099 / 2,148 s) | **6.2 min** (360 / 378 s) | **5.8× faster** |
| First run: peak RSS | 2,240 / 2,589 MiB | **1,451 / 1,505 MiB** | ~40 % less |
| First run: written to disk | 49.8 GiB | **14.7 GiB** | 3.4× less |
| **Re-run**, nothing changed (median of 4) | 670 s (664–690) | **92 s** (90–96) | **7.3× faster** |
| Re-run: peak RSS | 426–437 MiB | **157–164 MiB** | ~63 % less |
| Hashfile | 2.67 GiB | **1.86 GiB** | 30 % smaller |
| Files it could not hash | **2,809 files, 33.8 GiB**, each ending in a hole | 0 | |

On a smaller real tree, and with dedupe on a copy of it:

| Cold | duperemove 0.15.2 | oans | |
|---|---:|---:|---:|
| `~/gra` (159k files, 8.5 GiB of git checkouts): first run, median of 3 | 34.4 s, 258 MiB | **4.8 s**, 147 MiB | **7.2× faster** |
| `~/gra`: re-run, median of 5 | 6.4 s, **47 MiB** | **0.8 s**, 83 MiB | **8× faster** |
| Dedupe of an unshared copy (`-dr`), median of 3 | 34.9 s, 262 MiB | **4.0 s**, 157 MiB | **8.7× faster** |
| Space freed by that dedupe (`btrfs filesystem du`) | 511.9 MiB, 9 failed `FIDEDUPERANGE` calls | **513.6 MiB**, no failures | |
| Dedupe re-run (`-dr`), median of 3 | 5.1 s | **0.3 s** | 17× faster |

Both tools hit the same 108 unreadable paths (below), and on the 5.4M-file
tree they find the same whole-file duplicates, apart from the files with holes
that duperemove skips.

### Dataset and machine

- A read-only btrfs snapshot of a real home directory (the same snapshot as the
  [release-to-release section](#re-runs-of-a-55m-file-tree-release-to-release)):
  5,363,251 files, 722 GiB, about 1.5M of them in whole-file duplicate groups.
  The biggest parts: a compression corpus (155 GiB), books (112 GiB), caches
  (1.9M files, 102 GiB), container storage under `~/.local` (82 GiB), photos
  and videos (62 GiB), and 0.6M files (48 GiB) of oans's own generated
  benchmark trees that were in the home directory at the time. A snapshot, so
  nothing changes between runs.
- `~/gra`: a live tree of git checkouts and worktrees, 158,934 files, 8.5 GiB,
  unchanged during the runs.
- AMD Ryzen 9 7950X (16 cores, 32 threads), 64 GB RAM, Corsair MP400 NVMe,
  btrfs, Linux 7.3.
- duperemove v0.15.2 (its latest release) built from its tag with its own
  Makefile; oans built from `main` at d9114f7. No thread or block-size options:
  what a user gets. Here duperemove runs 32 I/O threads, oans 32 hashing
  threads and 16 directory walkers.

### What was measured

Every run starts with the page cache dropped (`echo 3 >
/proc/sys/vm/drop_caches`):

- **First run**: no hashfile. Walk, hash every file, find the duplicates,
  print them.
- **Re-run**: from a reflink copy of that tool's own hashfile from its first
  run, with nothing changed: walk, look every file up, find the duplicates,
  print them.
- **Dedupe**: `-dr` on a fresh `cp --reflink=never` copy of `~/gra`, so the
  copy starts with nothing shared, then a cold `-dr` re-run of the same copy.
  Freed space is the drop in `btrfs filesystem du`'s *Exclusive*.

No `-q`: without `-d`, oans `-q` skips building the duplicate report it would
not print, while duperemove `-q` still runs its search and only hides the
output. Both runs here build and print the full report (to a file), so they do
the same work. If you do not need the listing, `oans -rq` re-runs the 5.4M-file
tree in ~13 s cold
([release-to-release section](#re-runs-of-a-55m-file-tree-release-to-release)).

Wall, user and system time, peak RSS and block I/O come from the kernel's
`rusage` of each run (`scripts/rss-trace.py`).

### Results: the 5.4M-file home directory

Two passes, each one first run and then re-runs per tool, interleaved in
random order: 2 first runs and 4 re-runs per tool.

| Run | Tool | Wall | User CPU | System CPU | Peak RSS | Disk read | Disk written |
|---|---|---:|---:|---:|---:|---:|---:|
| First run, pass 1 | duperemove | 2,148 s | 986 s | 1,701 s | 2,589 MiB | — | — |
| | oans | **360 s** | 260 s | 679 s | **1,505 MiB** | — | — |
| First run, pass 2 | duperemove | 2,099 s | 982 s | 1,644 s | 2,240 MiB | 484 GiB | 49.8 GiB |
| | oans | **378 s** | 266 s | 692 s | **1,451 MiB** | 477 GiB | **14.7 GiB** |
| Re-run (4 each) | duperemove | 664 / 669 / 670 / 690 s | 354–362 s | 284–287 s | 426–437 MiB | 16.9 GiB | 5.8 GiB |
| | oans | **90 / 91 / 93 / 95 s** | 73–78 s | 82–90 s | **157–164 MiB** | 6.8 GiB | 0.35 GiB |

Disk I/O was recorded in the second pass only. The writes include the printed
report: 6.2 GB from duperemove, 0.29 GB from oans.

Where duperemove's time goes:

- **It searches for duplicates 5,238 times per run.** duperemove marks every
  batch of 1,024 scanned files as a new generation, and without `-d` none is
  ever marked done, so every run, the re-runs included, loads and prints the
  duplicates once per generation.
- **The same bytes are listed many times.** A group with members in many
  generations is printed once per generation (up to 410 times here), and 96 %
  of the members of its extent groups are files it already listed as
  whole-file duplicates. Summed as printed, the report offers 1.15 TB of
  savings on a 722 GiB tree. That is why the report is 6.2 GB.
- **Writes.** Its first run makes 244M `write()` calls totalling ~400 GB,
  mostly SQLite's; about 50 GiB of that reaches the disk, against 14.7 GiB
  for oans, whose scan writes its rows in batches.

### What each tool found

Counted once per group id (a group printed in several windows counts once,
each member once):

| | duperemove 0.15.2 | oans |
|---|---:|---:|
| Whole-file duplicate groups | 223,519 | **223,570** |
| Files in them | 1,475,233 | **1,475,842** |
| Duplicate bytes in them (beyond one copy each) | 47.67 GiB | **47.83 GiB** |
| Extent groups (parts of files) | 418,830, 74.6 GiB | 127,772, 25.5 GiB |

The whole-file results match except for files with holes, which duperemove
cannot hash (below). The extent rows are not comparable: duperemove's re-list
the files already in whole-file groups, oans lists extents only of files
outside them. On the `~/gra` copy, where both deduped, the space freed matches
to 0.3 %.

The oans measured here also printed a group once per window it has members in
(up to 25 times; since then a whole-file group is printed once). Which window a
file falls in follows the order the 16 walkers deliver files, so the number of
printed groups varies between runs (662,004 and 732,610 in the two first runs);
the groups, files and bytes counted once are identical.

### Errors and warnings

| | duperemove 0.15.2 | oans |
|---|---|---|
| Unreadable directories (`Permission denied`: rootless-container storage) | 84 | 84 |
| Unreadable files | 24 | 24 |
| Files ending in a hole, reported as changed and left unhashed | **2,809** (33.8 GiB) | 0 |
| Failed dedupe calls on the `~/gra` copy | **9 per run** (`EINVAL`) | 0 |
| Where errors go | stdout, inside the 6.2 GB report | stderr |

- **Files with holes.** For 2,809 files of the read-only snapshot duperemove
  prints `process_extents: unable to get extent` and `file … changed`. The
  files cannot change; they end in a hole (2,807 have fewer allocated blocks
  than their size, and all 200 checked with `filefrag` end in one; SQLite
  databases from browser profiles, among others). duperemove finds no extent
  for the hole (upstream #374, fixed in oans), so the file is stored without
  a digest and is never deduped: 623 of these files (379 MiB) have a whole-file duplicate elsewhere
  in the tree. oans hashed all 2,809.
- **Failed dedupe calls.** Every duperemove `-dr` of the `~/gra` copy logged
  `FAILURE: Dedupe ioctl returns 22: Invalid argument` nine times, and it
  freed 1.7 MiB less than oans in every round.
- The unreadable paths are the same for both, and neither tool stops for them.

### Reproduce it

[`scripts/bench-upstream.py`](../scripts/bench-upstream.py) builds
duperemove from its tag (`upstream:v0.15.2`) and oans from a git ref, drops
the page cache before every run, and saves each run's output, errors and RSS
trace:

```sh
# The home directory: one first run and 3 re-runs per tool (run it twice)
scripts/bench-upstream.py --tree /path/to/snapshot --fresh 1 --rerun 3

# A smaller tree, and dedupe on unshared copies of it (the source is only read)
scripts/bench-upstream.py --tree ~/gra --fresh 3 --rerun 5
scripts/bench-upstream.py --dedupe ~/gra --rounds 3
```

### Caveats

- Two first runs per tool on the large tree (a duperemove first run takes
  35 minutes); they agree within 2 % (duperemove) and 5 % (oans).
- Dedupe timings on a just-made copy are noisy: btrfs writes the copy back and
  frees the previous one in the background. The harness waits for the disk
  to go idle first, yet one oans run took 10.9 s (others 3.9–4.0 s) and one
  duperemove re-run 11.2 s (others 4.1–5.1 s). The medians above leave them
  out of the centre; the freed bytes were identical in every round.
- duperemove's re-run of `~/gra` and its dedupe re-run peak lower than oans's
  (47 vs 83 MiB, 37 vs 89 MiB). On the 5.4M-file tree oans peaks lower in
  every run.

---

## Warm re-runs on a large tree

### Dataset

- A real btrfs tree: **~2.07M files, ~230 GiB**, mostly stable between runs
  (the shape oans is built for: a NAS / backup / build tree re-scanned
  regularly).
- Filesystem: **btrfs** on the test machine. (Never benchmark on `/tmp` — it is
  tmpfs, not reflink-capable, and a scan there stores zero files silently.)

### What "cold" vs "warm" means

- **Cold first run** — empty hashfile: every file is read and hashed, then
  deduped. This is dominated by btrfs metadata I/O and raw hashing; oans gains
  the least here. (For the cold-dedupe *phase* specifically, see the
  [larger-than-RAM benchmark](#larger-than-ram-dedupe) below.)
- **Warm re-run** — an existing hashfile from a previous run: only changed files
  are re-hashed, and files whose extents are already shared are skipped up
  front. This is the workflow oans optimizes, and where the large speedups show.

### Commands

```sh
# Cold: fresh hashfile
sudo oans -dr --hashfile=/var/cache/oans/bench.hash /srv/data

# Warm: re-run against the populated hashfile (no other args needed —
# oans replays the stored paths/options)
sudo oans --hashfile=/var/cache/oans/bench.hash
```

Compared against **duperemove 0.15.2** on the same tree and hardware, runs
interleaved to cancel drift (A/B/A/B), keeping each candidate's fastest run.

### Results

| Scenario | duperemove 0.15.2 | oans | Speedup |
|---|---|---|---|
| Warm re-run of an already-deduped tree | ~11 min | ~92 s | ~7× |
| Dedupe phase (no cross-generation reprocessing) | ~294 s | ~188 s | ~1.6× |
| Batched SQLite transactions (rescan) | baseline | ~24 % faster | — |

Cold first runs gain much less: the win is in *not repeating work* on re-runs,
not in the initial hash-everything pass.

---

## Re-runs of a 5.5M-file tree, release to release

### Dataset and machine

- A read-only btrfs snapshot of a real home directory: **~5.5M files,
  722 GiB**, on NVMe (Corsair MP400).
- AMD Ryzen 9 7950X (16 cores, 32 threads), 64 GB RAM.
- Each binary at its own defaults for this storage, as a user gets them.

### Commands

Every timed run starts from a reflink copy of the same up-to-date hashfile, so
each one is a re-run that finds nothing changed. `scripts/bench.py` builds each
release from its tag, interleaves the binaries round by round and, for cold
runs, drops the page cache before every run:

```sh
scripts/bench.py --tree /path/to/snapshot --rerun -r 3 --rss \
    --hashfile /path/to/uptodate.hash \
    --bin v1.15.0=build:v1.15.0 --bin main=build:origin/main
# the same with --warm for the warm rows
```

### Results

Median of 3 runs each (`oans -rq`, no dedupe):

| Re-run | v1.15.0 | main (after #412–#434) | Change |
|---|---|---|---|
| Cold (page cache dropped): wall | 24.0 s | **12.8 s** | −47 % |
| Cold: peak RSS | 148 MiB | 153 MiB | flat |
| Warm (metadata cached): wall | 10.6 s | **6.4 s** | −40 % |
| Warm: peak RSS | 1941 MiB | **490 MiB** | −75 % |
| Warm: user CPU | 14.5 s | 10.2 s | −29 % |

Where it comes from:

- **16 directory walkers on an SSD** instead of 8 (#412): a re-run with an
  up-to-date hashfile is bound by the walk, so the cold re-run gains most of
  its time here.
- **A cheaper walk queue** (#420, #413): walkers hand files to the scan in
  blocks of one directory, with only the stat fields the scan reads (~60 bytes
  per file instead of ~380). When the walk runs ahead of the scan, the queue
  holds most of the tree; that was the warm re-run's 1.9 GB.
- **Fewer allocations** (#413): SQLite gets a lookaside on the run's own
  connection, and the checksum states are reused rather than allocated per
  file. A warm re-run makes 1.6 allocations per file, down from 6.5.
- **Memory returned after the scan** (#413): the report phase of a `-r` re-run
  ran at the scan's peak; it now drops from ~280 MB to ~130 MB.

A first run of the same tree (empty hashfile, ~6 minutes, bound by reading
722 GiB) peaks at **~1.6 GB instead of ~3.0 GB** with these changes.

v1.14.1 is left out of the table: it built the duplicate report under `-rq`
and then discarded it (fixed in v1.15.0, #405), which made its re-run 73–84 s
here. That measures the bug, not the scan.

---

## Larger-than-RAM dedupe

This scenario isolates the workload oans's dedupe phase is built for: a tree
**larger than the available page cache**. It is where the largest single win
lives.

### TL;DR

On a dataset that does not fit in the page cache, oans:

| Metric (median of 10) | oans | duperemove 0.15.2 | oans advantage |
|---|---:|---:|---:|
| **Hash + dedupe** (`-dr`) | **13.8 s** | 179.7 s | **~13× faster** |
| Hash only (`-r`, in-memory) | 7.8 s | 9.8 s | ~1.3× faster |
| Peak RSS (dedupe) | **121 MiB** | 243 MiB | ~2× lower |
| Peak RSS (hash) | **120 MiB** | 333 MiB | ~2.8× lower |
| Hashfile size | **39.7 MiB** | 70.9 MiB | ~1.8× smaller |

Both tools read the **same 16.7 GiB** and perform **byte-for-byte identical
dedupe**: after each run the tree is `Total 10.49 GiB / Exclusive 0.00 B /
Set-shared 4.75 GiB` (`btrfs filesystem du -s`) — the exact same physical
layout. The ~13× gap is purely *how* the dedupe phase reads the data back.

### Why limit RAM? (the whole point of this benchmark)

Deduplication goes through the kernel's `FIDEDUPERANGE` ioctl, which
**byte-compares the source range against every destination range before sharing
them**. That comparison reads the data the scanner just finished hashing.

- If that data is still in the **page cache**, the compare is a RAM read and is
  nearly free.
- If it has been **evicted**, the kernel re-reads it from disk — and btrfs'
  in-kernel dedupe read path does *not* issue readahead, so cold it crawls
  (~50 MiB/s in our measurements, vs GiB/s for a normal sequential read).

Whether the hashed data survives to the dedupe phase depends entirely on whether
the working set **fits in RAM**:

- **Fits in RAM** (small tree, big-RAM box): the data stays cached, the re-read
  is free, and there is nothing to optimize. This is the *easy* case — and the
  misleading one, because it hides the problem.
- **Larger than RAM** (the real target: a NAS / backup / build tree of hundreds
  of GiB on a box with modest RAM): the earliest-hashed files are evicted long
  before dedupe reaches them, so dedupe pays the cold re-read. **This is the case
  that matters in production, and the one oans optimizes.**

The development machine has **62 GiB of RAM**, so any tree we could reasonably
generate fits entirely in cache and the larger-than-RAM behaviour never appears —
you would need a >62 GiB dataset to see it naturally. Instead of building a
100+ GiB tree, we **cap the page cache available to the process** with a cgroup
v2 memory limit set *below the dataset size*. That faithfully and cheaply
reproduces the larger-than-RAM regime: the process can cache at most `cap` bytes,
so a dataset bigger than `cap` is partially evicted during the run exactly as it
would be on a RAM-constrained server. Swap is disabled for the run
(`MemorySwapMax=0`) so eviction is real, not merely pushed to swap.

Concretely: dataset ≈ **10.5 GiB**, cap = **4 GiB**. During the dedupe phase the
tree cannot stay resident, so the just-hashed data is evicted and must be
re-read — the production scenario, on a dataset small enough to run 10× in a few
minutes.

### How oans handles it

Two changes (merged in [#107](https://github.com/martinus/oans/pull/107)) address
the cold re-read:

1. **Keep hashed data warm** — the scanner no longer drops each file from the
   page cache (`POSIX_FADV_DONTNEED`) when a dedupe will follow. This alone fixes
   the case where the working set *fits* in RAM.
2. **Prefetch each dedupe round** — right before every `FIDEDUPERANGE` call, oans
   reads that round's source and destination ranges (≤ 32 MiB each) back into the
   page cache with a plain sequential read, so the kernel's compare hits RAM
   instead of the cold path. This covers the larger-than-RAM case, where #1 can't
   keep everything warm. It is chunked to the dedupe round, so a file far larger
   than RAM is warmed a piece at a time.

Upstream duperemove has neither, so under memory pressure its dedupe phase takes
the cold in-kernel read path for the evicted data. The dedupe phase also now runs
a **streaming pipeline** (a persistent worker pool with a double-buffered
producer) that keeps peak RSS low and flat regardless of hashfile size.

### Setup and parameters

| | |
|---|---|
| **oans** | `master` @ `c20c50a` (`v1.3.0-26-gc20c`: byte-weighted dedupe progress + streaming pool) |
| **duperemove** | `v0.15.2-2-g897a222` (built from upstream, the fork's base) |
| **CPU** | AMD Ryzen 9 7950X (16 cores / 32 threads) |
| **RAM** | 62 GiB |
| **Storage** | Corsair MP400 NVMe, **btrfs** |
| **OS** | Fedora Linux 44 |
| **Kernel** | 7.1.3-200.fc44.x86_64 (cgroup v2) |
| **Dataset** | two non-reflinked copies of a Linux kernel git tree: **189,546 files, ~10.5 GiB** (~8.4 GiB unique data hashed), fully duplicated (copy2 == copy1) |
| **Memory cap** | **4 GiB** per run, via `systemd-run --user --scope -p MemoryMax=4G -p MemorySwapMax=0` |
| **Rounds** | 10 per configuration |

Methodology:

- **Cold caches:** `sync; echo 3 > /proc/sys/vm/drop_caches` before every timed
  run, so each run reads the tree from disk.
- **Interleaved:** the two binaries alternate in a randomized order each round, so
  drift and thermal effects hit both roughly equally.
- **Non-reflinked copies:** the tree is built with `cp --reflink=never`, so the
  two copies are independent physical data and dedupe has real work (it reclaims
  copy2 against copy1).
- **Between dedupe runs** the shared state is undone by removing and re-copying
  `copy2` (`rm copy2 && sync && cp --reflink=never … && sync`); `copy1` stays put
  as the dedupe target, so every run starts from the same fully-unshared tree
  with an empty hashfile.
- **Timing** via `/usr/bin/time`: `%e` wall, `%U` user, `%S` sys, `%M` peak RSS,
  `%I` filesystem inputs (disk reads).

The two phases:

- **Phase 1 — hash only:** `<bin> -rq <tree>` (in-memory, no hashfile, no
  dedupe). The tree is never modified, so only `drop_caches` is needed between
  runs. This is a control: both tools read and hash the same ~8.4 GiB.
- **Phase 2 — hash + dedupe:** `<bin> -dr --hashfile=<hf> <tree>`. This is the
  real workload; the dedupe re-read is where the larger-than-RAM penalty lands.

### Results

#### Phase 1 — hash only (in-memory), cap 4 GiB, 10 rounds

| binary | wall median | wall avg | min | max | user | sys | peak RSS | disk read |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **oans** | **7.83 s** | 7.95 | 7.78 | 8.68 | 3.37 | 10.95 | **120 MiB** | 8.4 GiB |
| duperemove | 9.83 s | 9.87 | 9.76 | 10.27 | 5.93 | 12.64 | 333 MiB | 8.4 GiB |

Both read and hash the same ~8.4 GiB. oans is ~1.3× faster on the wall (the cold
read is I/O-bound, so the gap is modest here) at ~2.8× lower peak RSS and roughly
half the user CPU (3.4 s vs 5.9 s) — the parallel walk and lower per-file
overhead show up as CPU headroom.

#### Phase 2 — hash + dedupe, cap 4 GiB, 10 rounds

| binary | wall median | wall avg | min | max | user | sys | peak RSS | disk read | hashfile |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **oans** | **13.84 s** | 16.54 | 13.56 | 26.99 | 5.17 | 24.76 | **121 MiB** | 16.7 GiB | **39.7 MiB** |
| duperemove | 179.66 s | 184.43 | 169.85 | 213.95 | 13.29 | 47.84 | 243 MiB | 16.7 GiB | 70.9 MiB |

oans's dedupe is **~13× faster** (median 13.8 s vs 179.7 s). Both read the same
16.7 GiB (~8.4 GiB to hash + ~8.3 GiB re-read for the dedupe compare) and reach
the identical shared-extent layout — the difference is that oans prefetches the
re-read as fast sequential I/O while duperemove takes the kernel's slow cold path.

Notes:

- oans's median (13.8 s) is clean; its **average** (16.5 s) is pulled up by 2 of
  10 rounds spiking to ~27 s — background btrfs/NVMe activity hitting the cold
  hash read, not a property of the tool. duperemove is steady at ~170–214 s.
- oans's dedupe peak RSS (**121 MiB**) is now *lower* than its own hash-phase
  figure and ~2× below duperemove's, thanks to the streaming pipeline — it no
  longer grows with the number of duplicate groups in flight.
- oans writes a **39.7 MiB** hashfile vs duperemove's **70.9 MiB** (~1.8×
  smaller), from oans's compact 64-bit path-hash index.

### Verifying identical dedupe

Both tools reclaim the same space and leave the tree in the same physical state.
After deduping a freshly-unshared copy with each:

```
$ btrfs filesystem du -s tree      # after oans
  10.49GiB       0.00B     4.75GiB  tree
$ btrfs filesystem du -s tree      # after duperemove
  10.49GiB       0.00B     4.75GiB  tree
```

Identical `Exclusive` (0 B — nothing unique left in copy2) and `Set-shared`
(4.75 GiB). oans reports `Reclaimed 5.1 GiB across 45626 groups`.

### Reproduce it

The whole benchmark above is one command — [`scripts/bench-dedupe.py`](../scripts/bench-dedupe.py):

```sh
scripts/bench-dedupe.py --baseline build:897a222 --source ~/git/linux \
    --copies 2 --cap 4G --rounds 10 --verify
```

`build:897a222` builds the fork's pure-upstream base (duperemove 0.15.2) in a
cached worktree; pass `--baseline /path/to/duperemove` to use a binary you
already have, or omit `--baseline` to benchmark oans alone. `--verify` runs the
byte-identical-sharing check (`btrfs filesystem du -s`). The dataset is a
stand-in — use any `--source` tree, as long as its `--copies` total is larger
than `--cap`.

Under the hood, for each round and interleaving the binaries, it:

1. builds `--copies` non-reflinked copies of the source (dedupe reclaims the
   later copies against `copy0`);
2. restores the unshared copies (`rm` + `cp --reflink=never`) and removes the
   hashfile before each dedupe run;
3. drops the page cache (`sync; echo 3 > /proc/sys/vm/drop_caches`) and runs each
   binary under a capped scope, recording `/usr/bin/time` metrics:
   ```sh
   systemd-run --user --scope -p MemoryMax=4G -p MemorySwapMax=0 \
     /usr/bin/time -f '%e %U %S %M %I' \
     <bin> -dr --hashfile=/path/bench.hash /path/tree
   ```
4. reports the median across rounds (robust to the occasional cold-cache spike).

## Caveats worth stating up front

- **`Reclaimed` is a logical figure.** On compressed btrfs (e.g. zstd) the real
  disk freed is smaller by roughly your compression ratio, because dedupe shares
  logical extents while disk holds compressed blocks. For ground truth compare
  `compsize` **Disk Usage** before/after; `Referenced` staying constant proves
  nothing was lost.
- **Walker parallelism plateaus.** On btrfs, a first scan gains nothing from
  more walkers (hashing is the limit), and a rerun with an up-to-date hashfile
  stops gaining at ~16, when the single thread that looks each file up in the
  hashfile becomes the limit. oans sizes the default from the detected storage
  (16 on an SSD); pass `--walk-threads=N` to override.
- **One machine, one filesystem.** A fast NVMe here — on a slow HDD (a typical
  NAS) the cold dedupe re-read is far more expensive, so the larger-than-RAM gap
  would be *larger*, not smaller. The cgroup cap models RAM pressure; a real
  larger-than-RAM tree on a smaller-RAM box behaves the same way but is more
  expensive to run repeatedly.
- **Numbers are not portable across machines.** As always: **re-run it on your
  own data** before quoting them.
