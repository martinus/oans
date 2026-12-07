---
paths:
  - "src/file_scan.c"
  - "src/fs_lock.{c,h}"
  - "tests/unit/test_fs_lock.c"
  - "scripts/mutate/bugs/fs_lock.txt"
  - "src/dedupe.{c,h}"
  - "tests/integration/test_fs_probe.py"
  - "tests/integration/test_unsupported_fs.py"
---

# Which filesystems oans scans: allowlist, then probe (#224)

- btrfs/XFS are a fast path (`is_fs_allowlisted()`), not the definition of supported; any other filesystem is asked by `dedupe_probe_fd()` whether it implements `FIDEDUPERANGE`.
- Probe with a real block-sized request and read both `rc`/`errno` and `info[0].status`: overlayfs over ext4 answers zero-length with `rc=0` and 4K with `rc=0, status=-EINVAL` (plain ext4: `rc=-1/EOPNOTSUPP`), so errno-only accepts every overlay root. Reproduce: `overlay` over ext4, `./oans -rq`.
- Length from `dedupe_shareable_len()`/`cached_blocksize()`, never 4096: an unaligned `dest_offset` gets `EINVAL` even where dedupe works.
- The probe may really share one block within the file (only when the answer is yes); contents, size and mtime stay unchanged, pinned by `test_fs_probe.py::…_leaves_the_file_alone`.
- `dedupe_classify_probe()` (pure, unit-tested): only `EOPNOTSUPP`/`ENOTTY`, from errno or a negative status, mean no. Never widen no: a wrong no skips a whole tree. All else (`EINVAL` above all) is UNKNOWN: the file is hashed normally and the next one asked, up to `FS_PROBE_MAX_TRIES`.
- Probe lazily at the first regular file: a directory fd gives `EISDIR`, and no scratch file is needed on read-only mounts or subvolumes (#182). `fs_lock_root()` locks the root provisionally; the consume loop in `filescan_walk_run()` settles it before hashing (`fs_dedupe_probe_settled()` opens and asks, `fs_lock_settle*()` keep the verdict and counters).
- A definite no stops the consume loop and calls `scan_walk_abort()`, the flag the walkers poll (like `interrupted()`); otherwise they read the whole tree (402 vs 16 `getdents64` on 20k files).
- A file that cannot host the probe is not asked and costs no try: under two blocks, or not openable read-write (else 16 small or 0444 files refuse a supported tree). An owned file is asked via a read-only fd, as dedupe opens it; an UNKNOWN that way does not count (older kernels refuse owner dedupe). `EROFS` counts.
  - Unaskable files have their own cap, `FS_PROBE_MAX_UNASKED` (1024), and are hashed while the question is open.
  - Both probe opens use `open_listed()` (#310): a 0444 FIFO fails `O_RDWR` with `EACCES`, and an `O_RDONLY` fallback blocked the walk. A name no longer regular is neither asked nor counted. Pinned by `test_the_probe_skips_a_fifo_without_blocking` (`test_file_scan.c`; `SIGALRM` without `SA_RESTART` turns the hang into `EINTR`).
- Four refusals, each worded differently: definite no; `FS_PROBE_MAX_TRIES` declines; `FS_PROBE_MAX_UNASKED` unaskable; never asked (`fs_lock_report_unusable()`: empty tree, or all filtered by `--exclude` or size), which must not exit 0.
  - Not via `fs_lock.seed_failed`: roots never locked, it fires only when none was seeded.
  - `report_fs_unusable()` alone words the refusal (`fs_lock.c` owns the state) and skips it on an interrupted run, whose exit status belongs to the signal.
- `fs_lock.c` is the lock, `file_scan.c` the I/O around it. The state is a `struct fs_lock` the scan owns (`filescan.lock`; `scan_rootset.lock` points at it), passed to every `fs_lock_*()`; after the scan, `filescan_fs_lock()` hands it to the exit-status checks. Unit tests drive the static `lock_root()`/`same_fs()` on their own `fl_lock` with a stand-in for `probe_fs()` (passed in, not a global, like `prune_missing()`), so every transition runs without a filesystem; `bugs/fs_lock.txt` puts the real risks back. `probe_fs()` itself (blkid, mountinfo) is integration-only.
- `DUPEREMOVE_FORCE_FS_PROBE=1` drops the fast path so the accept branch is testable; `test_fs_probe.py` runs it on the scratch btrfs/XFS. Refusals test anywhere: ext4 and tmpfs answer `EOPNOTSUPP`, `overlay` adds stacking.
