---
paths:
  - "tests/integration/**"
  - "tests/run.py"
  - "tests/unit/fixtures.h"
---

# Integration tests: extent layouts and hangs

- A hole gives two extents on any filesystem (#242); fsync and CoW do not. XFS builds the unique-head / hole / shared-tail layout (`test_einval.py`, `@requires_reflink`); don't gate such a test on `@requires_btrfs` (the old `test_extent_dedupe.py`/`harness.py` claim otherwise was wrong).
- A tail shared by several files is written with `head_and_tail()`: written plainly, a `sync` anywhere on the box can cut it in two during the write, no extent pair matches and the test fails with "nothing was deduplicated" (about 3% on a busy box).
- Punch the hole, never seek over it: XFS reserves blocks past a buffered extending write and can map the gap as one DELALLOC record. `make_sparse()` punches then `ftruncate`s, like `fm_open()` (sparse) in `tests/unit/fixtures.h`.
- Reverting the punch fails only CI's xfs leg. `punch_hole()` raises on failure, and a second test pins the raise on every filesystem.
- CoW is needed only to reflink a file and rewrite its head in place so the tail extents survive (`ExtentDedupeCowTest`); that is all `requires_btrfs` means.
- `serial` only for a test that counts or compares physical extents, or needs an fsync-forced extent boundary; one asserting `files_share()` or rows runs in parallel. Put the layout tests of a class in a serial class of their own (`DedupeReclaimedTest`, `StreamingDedupeLayoutTest`, `HashResumeTest`) rather than marking the whole class: the serial phase was half of each valgrind shard (#417). `tests/run.py --durations` prints each phase's wall and the slowest tests.
- `--serial-jobs N` runs them side by side and the failures again alone. Only `make integration-valgrind` uses it: a disturbed layout can let a test pass without reaching what it is about.

## Hangs

- A test past `tests/run.py --timeout` (120 s, `OANS_TEST_TIMEOUT`) is a FAIL naming it, with its Python stack; its worker and every process below it are killed and the suite runs on (mechanism in the runner's docstring, proof in `test_runner_timeout.py`).
- A test whose failure mode is a hang still passes `dm(timeout=...)` or `wait(timeout=...)`, well under the runner's 120 s (60 at most), with a message naming the oans call that hung: `test_pool_spawn_fail.py` passed 120, so the runner always killed first and its own message never showed.
