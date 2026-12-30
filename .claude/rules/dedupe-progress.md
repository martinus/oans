---
paths:
  - "src/progress*.{c,h}"
  - "src/{run_dedupe,dedupe_plan,dedupe_queue}.c"
  - "src/{dedupe_driver,dedupe_stream,dedupe_marks,scan_phase}.c"
  - "tests/integration/test_progress_bytes.py"
  - "tests/integration/test_progress_json.py"
  - "src/layout_copy.c"
---

Dedupe progress is byte-weighted:

- Group work = `de_len * (de_num_dupes - 1)` (`dext_work()`, also the key of `cmp_dext_work()`), at most `PDEDUPE_GROUP_WORK_MAX` (1 PiB), in the SQL too (`SUM_OF_WORK`, with `total()`: SQLite's `sum()` fails on overflow). Sparse files pass that, and 2^64: a group past 1 PiB aborted the run. Holes a request jumps over tick like compared bytes. The total comes up front from `dbfile_count_dupe_work()` (whole-file + extent, minus whole-file members' extents), each kind counted from its own pass's watermark; batch-invariant (`test_progress_bytes.py::test_upfront_total_stable_across_passes`).
- Each group credits exactly `w0` to `work_done_bytes` by worker return: ticks per ≤32 MiB round (`ctxt->progress_fn`) plus one settle-up lump in `dedupe_worker_body()` for skips (poff cull, already-shared, changed, ENOENT/EINVAL, `DEDUPE_EXTENTS_CLEANED`). Do not credit skip paths individually. Capture `w0` first, because the worker may free `dext`. `group_tick()` stops at `w0`.
- `--dedupe-options=partial` groups add via `pdedupe_add_pushed_work()`; `total = max(upfront, pushed)`.
- `--progress=json` emits `work_done_bytes`/`work_total_bytes` raw; `pdedupe_end()` emits a final `done == total` record.
- `reclaimed_bytes` may go down between two records, kept on purpose (#472) and in the man page (`--progress`): `account_freed()` takes storage out again that a later batch finds in use. Do not clamp it; the `done` record has the final figure.
- The scan's side: `pscan_join()` emits a final hashing record, `bytes == bytes_total` after a complete scan. Leave `file_scanned_bytes` alone for a file that was not read: `pscan_finish_file()` credits what the row lacks, so a full row credits nothing (the layout copy stopped a tree of snapshots at the share that was read). A copied file is credited by `copy_written()` (`scan_hash.c`) instead, once it is written (`layout-copy.md`).
  - A file the run gives up on (`HASH_STOPPED`) gets neither the top-up nor a file count, so the last record of an interrupted or failed scan is below 100%. Pinned by `test_a_scan_stopped_inside_a_file_does_not_end_at_100_percent`.
- The done event is printed once, last in `main()`, with the final `exit_status`, so failed and interrupted runs have it too; `run()` fills `struct run_result` for it. Printed inside `run()`, every early return skipped it. Pinned by `test_every_run_ends_with_one_done_event`.
  - Its `files_scanned` is the files queued (`pscan_files_scanned()`), but the files hashed or copied when the scan was cut short (`files_done()`). `run_history` takes the same number and never sees the second: such a run records none.
- #184, #270: `dbfile_count_dupe_work()` (once per phase) runs one query per kind (whole-file, extent), each giving count and sum, grouping only rows newer than the pass's watermark with one older-member probe per group (#265; `hashfile-sqlite.md`). `seq_lo == 0` has no window, no probe. Not a `WHERE` on the group key (#184): 12.5 s at 100% new.
- The whole files take one query per `struct file_pass` of `file_passes()`, the array the loader walks too: `COUNT_FILES_REST` for the rest of a stopped pass (`dedupe-seq.md`), `_SINCE` or `_ALL` for the other. Pinned by `test_file_groups_the_rest_of_a_pass`.
- The group estimate is per-run, like `dd.done`, for `max(estimate, queued)`.
- "batch x/y" counts the windows of extents and blocks; the whole-file pass has no number of chunks to show, so it shows none (`pdedupe_set_batch()` is called from the first window on).
- `process_duplicates()` skips the call when no pass has anything to do: insurance for a failed best-effort `dbfile_create_search_indexes()`.
