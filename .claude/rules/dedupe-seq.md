---
paths:
  - "src/dbfile_{schema,load}.c"
  - "src/dbfile_int.h"
  - "src/dedupe_load.c"
  - "src/dedupe_driver.c"
  - "src/{run_dedupe,dedupe_queue}.c"
  - "tests/integration/test_streaming_dedupe.py"
  - "tests/integration/test_pass_stride.py"
---

dedupe_seq (incremental dedupe):

- The scan assigns `seq = dedupe_seq + 1` (`scan_next_seq()`, `file_scan.c`; the watermark comes in through `filescan_init()` from `struct dedupe_driver`'s `config.dedupe_seq` (`dedupe_driver.h`, owned by `main()`), the one copy), bumped every `--batchsize`/`-B` files (1024). `process_duplicates()` walks windows from `dedupe_seq` up to `max`; each group is deduped once, so a no-change rerun nets 0.
- Windows without a file are skipped (`next_window()`, `dedupe_driver.c`), on the same grid, so a far-off generation costs one index probe and not a pass per window. A run starts at or below `DEDUPE_SEQ_MAX`, half of what `dbfile_store_file_info()`'s int holds (`hashfile-schema.md`, damage). A failed lookup is an error, not "no more files" (`load_failed()` and exit 1, also in report mode): pinned by `test_dedupe_driver_a_lost_window_fails_the_run`.
- `GET_DUPLICATE_*` load a pass's new members plus one earlier member as target, loaded first (the anchor; #265 in `hashfile-sqlite.md`, #197/#237). Never load all `dedupe_seq <= ?2` members: that re-fiemaps deduped members and the target drifts per pass. Test with `DUPEREMOVE_FILES_PER_PASS` (`test_streaming_dedupe.py`).
- Every window, in every run, must elect the same target, or the group silently converges to two clusters:
  - #272: a later whole-file copy can outrank (read-only, fewest extents, id) the target an earlier run used. The window holding a target new this run (generation in `(?1, ?2]`) also loads every member at or below `?3` (the phase's start generation), not earlier windows' members (already on it). `COUNT_FILES_WORK` (`dbfile_load.c`) counts it `new - 1 + old`.
  - `grp` must count all members, not only `dedupe_seq <= ?2`, or an early window's lone copy is never deduped (27% of a first scan's bytes on `bench-queries.py` `manyfiles`). Per-window loader work must sum to `dbfile_count_dupe_work()`; a mismatch is a loader bug.
  - #279: the extent target is the smallest (generation, file id, rowid). Not `order by wo.id, o.rowid`, which breaks on a resumed file (#159): it keeps its id with a later generation (`bugs/dbfile_schema.txt`).
  - `tgt` keeps a target-only window's group only if another member loads, else `push_results()` skips a group of one; that line is `--debug`, with one `-v` count.
  - Pinned by `test_a_new_whole_file_target_takes_the_older_copies_with_it`, `test_every_window_takes_the_same_extent_target` (row order defeats every weaker key).
