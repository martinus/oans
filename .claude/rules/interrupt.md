---
paths:
  - "src/interrupt.{c,h}"
  - "src/file_scan.{c,h}"
  - "src/scan_hash.c"
  - "src/scan_walk.c"
  - "src/dedupe_queue.c"
  - "src/dedupe_driver.c"
  - "tests/unit/test_interrupt.c"
  - "tests/integration/test_signal_flush.py"
---

SIGINT/SIGTERM flush the batch (#201):

- The handler only sets a flag (`src/interrupt.{c,h}`), because SQLite and GLib are not async-signal-safe. Loops poll it and unwind normally; `filescan_free()` -> `scan_writer_close()` commits the batch.
- The flag is a lock-free `_Atomic int`, not `volatile sig_atomic_t` (cross-thread readers; TSan): `static_assert` on `ATOMIC_INT_LOCK_FREE`, relaxed ordering. `sigaction` with `SA_RESTART` (no EINTR handling) and `SA_RESETHAND` (a second Ctrl-C kills).
- Four checkpoints:
  - walkers (`scan_walk.c`) still call `dirq_finished()` per skipped directory, else `dir_pending` never reaches zero, `WALK_STOP` is never pushed and the consumer hangs (`test_walk_interrupt_stops_the_walkers`);
  - the consumer stops calling `__scan_file`;
  - csum workers write the finished files they hold, then drop queued files (`HASH_FLUSH_END`). A dropped new small file has no row (#401: the worker inserts it), so the next run finds it new; a changed or big one keeps its digest-less row for the startup prune. A worker waiting for work with files held writes them at most one wait (`HASH_BATCH_WAIT_US`) late; the drain's broadcast ends the wait at once (`scan-walk.md`);
  - `csum_whole_file` abandons its file after an off-interval checkpoint. Check `interrupted()` on every pass, not below the checkpoint-interval test (#281; that was once per GiB, never without a hashfile, and the off-interval checkpoint dead since #212). A lost batch (#274) stops the file the same way.
- Probe-only opens use `O_NONBLOCK`: a FIFO root hung `storage_detect()`'s `open()`, restarted by `SA_RESTART`.
- Dedupe phase: admit no new batches, workers skip queued groups; running groups finish (`FIDEDUPERANGE` is atomic), in-flight batches reap. No new drain points (draining overran `oans@.service`'s stop timeout). A batch with a skipped group sets `cut_short`; from its reap on no batch moves the watermark, or `dedupe_seq` skips a generation. Pinned by `test_signal_flush.py::test_an_interrupted_dedupe_phase_skips_the_queued_groups`.
- An interrupt during the scan skips the dedupe phase (`process_duplicates()` returns before the prune) and `dbfile_maybe_vacuum()` (`run()` in `oans.c`); otherwise prune, index build, group analysis and an uninterruptible VACUUM run first. `dedupe_live` must test `!interrupted()`, or the handed-over block (`pscan_join(continues=true)`) strands worker rows (#179). Pinned by `test_progress_tty.py::test_an_interrupted_scan_leaves_nothing_behind_either`.
- Interrupted runs are not written to `run_history`. Exit `128 + signo`, set last and only over a success.
- Hooks `DUPEREMOVE_INTERRUPT_AFTER=N` / `_AFTER_BATCHES=N` / `DUPEREMOVE_INTERRUPT_SIGNAL=TERM` raise the real signal at a named point, like `DUPEREMOVE_CHECKPOINT_STOP` (#159):
  - count files whose final unit is in the batch, not queued ones: ticked by `done_batch_flush()` per kept unit, after the write, so N are in the batch;
  - atomic counter, only the crossing thread raises (`==`, not `>=`; a second `raise()` kills under `SA_RESETHAND`);
  - workers past the limit wait until the signal landed (#266);
  - values taken once in `interrupt_install()` on the main thread from `test_hook()` (`test-hooks.md`); a lazy read raced.
- No `sleep N; kill` tests. `test_signal_flush.py` keeps one real-signal test that skips if the scan won the race.
