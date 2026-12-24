---
paths:
  - "src/fiemap.{c,h}"
  - "src/storage.{c,h}"
  - "src/btrfs-util.{c,h}"
  - "tests/unit/test_fiemap.c"
  - "tests/unit/test_storage.c"
  - "tests/unit/test_btrfs_util.c"
  - "tests/unit/fixtures.h"
---

# `fiemap.c` and `storage.c` tests

## fiemap

- `fm_mapped_extents` never exceeds the buffer (#288). With too few slots (none, if the count found none or failed) the kernel only counts; the file can change between calls.
  - Never return a short map: a filled buffer looks complete and readers take the rest for a hole, so two maps cut at one index compare unknown tails as shared. `fiemap_map()` asks about the remainder when the buffer is full and the last record is neither `LAST` nor at the range end, retries with more slots, then returns NULL.
  - A retry doubles the slots; never recount. btrfs skips its shared check when counting (`fi_extents_max == 0`), so adjacent extents with one shared count as one record and map as two (any deduped file); a recount came back short every run. Pinned by `test_fiemap_map_outgrows_a_short_count`.
  - Its fixture needs two physically adjacent extents, and btrfs offers no way to place one: build the donors as chunks of one file, gaps punched, written back by one `fsync`, so the allocations follow each other within one writeback. Donor files fsynced in turn left an I/O wait between two allocations; other writers took the space between and the block came back `survived` in 3 of 3 full replays (#385). Skipped builds, old vs one writeback: full replay (64 lanes) 29 of 308 vs 0 of 1,848 in 6 replays; 64 parallel suites 52 of 320 vs 0 of 960; 128 suites 260 of 640 vs 0 of 640. It narrows the race, so a survivor next to a chance skip is rerun, not scored (`mutation-testing.md`).
  - A failed count is an error, not 0 (`count_extents()` answers -1 with errno): read as 0, the count of the tail made a cut map whole, and the first one lost the `FIEMAP_FLAG_SYNC` flush. The whole-file map prints nothing and returns errno; the caller names the file and counts it as skipped (an up-to-date row's recheck keeps the row). Test errors through `map_whole_file(io, fd)` with a fake ioctl.
- `struct fm_rec` fixtures suit `fiemap_maps_share()` and the layout key; `do_fiemap()` (buffer sizing, range arithmetic) needs a real file.
- Probe the filesystem: tmpfs (`/tmp`) has no `->fiemap` (`EOPNOTSUPP`). The fixture prefers `DUPEREMOVE_TEST_DIR`, probes `FS_IOC_FIEMAP` and skips by name (at `/dev/shm`: five named skips, suite green).
  - Every fixture skips when `FS_IOC_FIEMAP` fails, never aborts: an `abort()` on it in `adj_try()` made `DUPEREMOVE_TEST_DIR=/dev/shm/x ./test` exit 134.
  - Make holes with `fallocate(FALLOC_FL_PUNCH_HOLE)` + `ftruncate`, never by seeking: XFS preallocation (`xfs_iomap_prealloc_size`) reports a seeked gap as `DELALLOC`.
  - The fixtures need a working `fsync`. A rootless podman container's overlay root mounts with `fsync=volatile`, so the data stayed in delalloc and the count and map passes disagreed (`test_fiemap_maps_a_real_file`; `test_fiemap_map_never_claims_more_than_it_holds`: 3 counted, 6 mapped) in an RPM build there; on a btrfs bind mount it passed (`packaging/fedora/README.md`).
  - A negative assertion needs the map to exist: `fiemap_count_shared()` returns early on NULL, so "shares nothing" passed with `fiemap_count_extents()` stubbed to `0`. Assert the precondition first.

## storage

- Prove equivalent mutants one at a time. `storage_recommend_io_threads()` had nine survivors, eight equivalent (`<` → `<=` at `ncpus < AUTO_THREADS_CAP` differs only where both answer `CAP`; `num_devices <= 1` → `<= 2` is identical, since a two-device pool's `2 * 2` equals the single-disk clamp of 4). The two that were not:
  - `<= 1` → `== 1`: a zeroed profile reaches the pool arm and recommends `2 * 0`, no reader threads for three pools. `storage_detect()` seeds `num_devices = 1`; the test holds the defensive code anyway.
  - A clamp of three agrees with `base < 4 ? base : 4` at `base >= 4` and `base <= 2`; a three-core case separates them.
- `storage_describe()` is pure, so test it: untested, its device-count mutants (`>= 1`, `> 0`, `> 2`) swapped single disk and pool in the line a run prints.
- `btrfs-util.c`: `test_btrfs_util.c` runs each `BTRFS_IOC_*` wrapper's error path on a `/proc` descriptor (a real `ENOTTY`, no seam; `/` failed on a btrfs root). One errno is enough: every one takes the same branch. The success paths need btrfs and are left to the integration suite, like most of `storage_detect`/`read_rotational`/`detect_btrfs`; the next step there is a fault-injection seam.
