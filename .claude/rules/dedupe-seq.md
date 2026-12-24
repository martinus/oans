---
paths:
  - "src/dbfile_{schema,load}.c"
  - "src/dbfile_int.h"
  - "src/dedupe_load.c"
  - "src/dedupe_driver.c"
  - "src/{run_dedupe,dedupe_queue}.c"
  - "tests/integration/test_streaming_dedupe.py"
  - "tests/integration/test_retry_failed.py"
  - "tests/integration/test_pass_stride.py"
---

dedupe_seq (incremental dedupe):

- The scan assigns `seq = dedupe_seq + 1` (`scan_next_seq()`, `file_scan.c`; the watermark comes in through `filescan_init()` from `struct dedupe_driver`'s `config.dedupe_seq` (`dedupe_driver.h`, owned by `main()`), the one copy), bumped every `--batchsize`/`-B` files (1024). `process_duplicates()` walks windows from `dedupe_seq` up to `max`; each group is deduped once, so a no-change rerun nets 0.
- `GET_DUPLICATE_*` load a pass's new members plus one earlier member as target, loaded first (the anchor; #265 in `hashfile-sqlite.md`, #197/#237). Never load all `dedupe_seq <= ?2` members: that re-fiemaps deduped members and the target drifts per pass. Test with `DUPEREMOVE_FILES_PER_PASS` (`test_streaming_dedupe.py`).
- Every window, in every run, must elect the same target, or the group silently converges to two clusters:
  - #272: a later whole-file copy can outrank (read-only, fewest extents, id) the target an earlier run used. The window holding a target new this run (generation in `(?1, ?2]`) also loads every member at or below `?3` (the phase's start generation), not earlier windows' members (already on it). `COUNT_FILES_WORK` (`dbfile_load.c`) counts it `new - 1 + old`.
  - `grp` must count all members, not only `dedupe_seq <= ?2`, or an early window's lone copy is never deduped (27% of a first scan's bytes on `bench-queries.py` `manyfiles`). Per-window loader work must sum to `dbfile_count_dupe_work()`; a mismatch is a loader bug.
  - #279: the extent target is the smallest (generation, file id, rowid). Not `order by wo.id, o.rowid`, which breaks on a resumed file (#159): it keeps its id with a later generation (`bugs/dbfile_schema.txt`).
  - `tgt` keeps a target-only window's group only if another member loads, else `push_results()` skips a group of one; that line is `--debug`, with one `-v` count.
  - A target that fails (will not open, or not again for the second batch) breaks this: each window goes on with a member of its own. So its whole group is tried again (below), and the next run loads all of them in one window.
  - Pinned by `test_a_new_whole_file_target_takes_the_older_copies_with_it`, `test_every_window_takes_the_same_extent_target` (row order defeats every weaker key).

Files to try again:

- A member an error kept from being deduped (will not open, any error status, the whole ioctl) used to be passed by the watermark and was never loaded again until its contents changed. The planner names such files to the sink (`retry_files()`), and after the phase `dedupe_sink_hashfile_requeue()` gives those at or below the final watermark the generation above it, in one transaction with the watermark. No schema change: an older oans reads them as new files.
  - Not at once: a generation decides what the phase's own later windows load.
  - Not a member that changed, was replaced, is gone, or DIFFERS: the next scan sees to those.
  - From the first such file on, `dedupe_advance_seq()` moves the watermark in memory only. Stored past the file's generation, a run killed before its end would forget it; now the next run goes over the generations since again and finds them shared. Pinned by `test_retry_failed.py::test_a_killed_run_forgets_no_failure`; `stream_duplicates()` is out of the unit suite's reach.
  - The files a target was refused for (NOCOW and normal, `dedupe-pipeline.md`) are always among them, also when another target took them: a later copy of their kind is loaded with the group's elected target, which is the other kind, and must meet them. So a tree with such a group loads it on every run and reclaims 0.
  - A file that never opens (another user's) costs its group's load, FIEMAP and an error line on every run.
