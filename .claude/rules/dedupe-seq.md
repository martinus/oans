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

- The scan assigns `seq = dedupe_seq + 1` (`scan_next_seq()`, `file_scan.c`; the watermark comes in through `filescan_init()` from `struct dedupe_driver`'s `config.dedupe_seq` (`dedupe_driver.h`, owned by `main()`), the one copy), bumped every `--batchsize`/`-B` files (1024). `process_duplicates()` walks windows from the lowest watermark its passes need (next point) up to `max`; each group is deduped once, so a no-change rerun nets 0.
- Three watermarks in `config`: `dedupe_sequence` (whole files), `extent_sequence`, `block_sequence`. A run moves those of its passes (`dedupe_advance_seq()`), walks its windows from the lowest of them, and gives each pass only what is above its own (`pass_starts()`; a pass left out starts at `PASS_LEFT_OUT`, above every generation). With one for all, a scan or an interrupted run stored extent (block) hashes, an `only_whole_files` (ordinary) dedupe went past the files, and no later run compared those hashes: nothing had changed, so nothing was rehashed.
  - Not all passes from the lowest one: a report without `-d` then listed whole-file groups that were deduped, and a partial run of one directory reloaded every group of the hashfile (6,000 already shared ones: 0.0 to 0.4 s).
  - The scan numbers its files above `dedupe_sequence`, the highest of the three. The two others are clamped to it when read, and stand for it when absent (1.16.1 and older), so an upgrade repeats nothing. An older oans moves only the first: the next run repeats the other passes over what it did, once.
  - A run that was never partial leaves `block_sequence` behind for good. The first partial run then searches every generation, but only files with block hashes have blocks to load.
  - Pinned by `test_dedupe_driver_a_pass_left_out_keeps_its_watermark`, `test_hash_kinds.py`, and for `?3` by `test_they_move_too_when_the_extents_have_to_catch_up`.
- Windows without a file are skipped (`next_window()`, `dedupe_driver.c`), on the same grid, so a far-off generation costs one index probe and not a pass per window. A run starts at or below `DEDUPE_SEQ_MAX`, half of what `dbfile_store_file_info()`'s int holds (`hashfile-schema.md`, damage). A failed lookup is an error, not "no more files" (`load_failed()` and exit 1, also in report mode): pinned by `test_dedupe_driver_a_lost_window_fails_the_run`. So is a failed `dbfile_max_dedupe_seq()`, asked before the progress block begins (#470: it answered 0, and the run exited 0 with nothing deduped).
- `GET_DUPLICATE_*` load a pass's new members plus one earlier member as target, loaded first (the anchor; #265 in `hashfile-sqlite.md`, #197/#237). Never load all `dedupe_seq <= ?2` members: that re-fiemaps deduped members and the target drifts per pass. Test with `DUPEREMOVE_FILES_PER_PASS` (`test_streaming_dedupe.py`).
- Every window, in every run, must elect the same target, or the group silently converges to two clusters:
  - The whole-file order is `FILES_TARGET_ORDER` (`dbfile_int.h`), shared by loader and estimate (`FILES_ELECTED`) and by `idx_files_groups`; another order needs another index name, since a hashfile keeps the index it has: read-only, has a hole (else deduping fills a sparse file with references to a dense copy's zeroes), fewest extents, id.
  - #475: a copy with its zeroes written out is sparse once it is deduped onto a sparse target, though the scan never looks at it again. Without the flag a tidier dense copy won the election once the sparse original was gone, and filled the copy's holes. So the plan compares the target's map with the row's flag for each member that ends up on the target whole (`report_holes()`, `dedupe_plan.c`), both ways: a dense read-only target fills the holes of its copies. The sink collects them (`set_has_hole()`) and `dedupe_sink_hashfile_end()` writes them, after the last window; at a flush the next window would elect another target.
    - A killed run loses them, and those rows then say what the scan found: costs space when a dense copy comes later, never data.
    - A member can so become the target of later runs instead of the sparse file it was deduped onto. Both are on the same storage, and its generation is old, so #272's reload does not start.
    - `nr_extents` still says what the scan found: only a tie-break between layouts, and a stale one costs a dedupe onto another target at most.
  - #272: a later whole-file copy can outrank the target an earlier run used. The window holding a target new this run (generation in `(?1, ?2]`) also loads every member at or below `?3` (the whole-file watermark the run began with, not its first window's start: after an `only_whole_files` run that is lower), not earlier windows' members (already on it). `COUNT_FILES_WORK` (`dbfile_load.c`) counts it `new - 1 + old`.
  - The query must count all members of a group, not only `dedupe_seq <= ?2`, or an early window's lone copy is never deduped (27% of a first scan's bytes on `bench-queries.py` `manyfiles`). Per-window loader work must sum to `dbfile_count_dupe_work()`; a mismatch is a loader bug.
  - #279: the extent target is the smallest (generation, file id, rowid). Not `order by wo.id, o.rowid`, which breaks on a resumed file (#159): it keeps its id with a later generation (`bugs/dbfile_schema.txt`).
  - `tgt` keeps a target-only window's group only if another member loads, else `push_results()` skips a group of one; that line is `--debug`, with one `-v` count.
  - A target that fails (will not open, or not again for the second batch; changed, replaced or gone since the scan) breaks this: each window goes on with a member of its own. So its whole group is tried again (below), and the next run loads all of them in one window.
  - Pinned by `test_a_new_whole_file_target_takes_the_older_copies_with_it`, `test_every_window_takes_the_same_extent_target` (row order defeats every weaker key).
  - Not fixed: in partial mode a block group can give a file a hole without its row getting `FILE_HAS_HOLE` (4 of 2,361 random trees), so a later copy's election ranks it as dense.

Files to try again:

- A member an error kept from being deduped (will not open, any error status, the whole ioctl) used to be passed by the watermark and was never loaded again until its contents changed. The planner names such files to the sink (`retry_files()`), and after the phase `dedupe_sink_hashfile_requeue()` gives those at or below the final watermark generations above it, in one transaction with the watermark. No schema change: an older oans reads them as new files.
  - Several generations, of about `-B` files (`dbfile_requeue_files()`): `process_duplicates()` cannot split one, so one for all made a run with millions of failures (EPERM as non-root, EROFS) load them all at once, and Ctrl+C lose that window. The next scan numbers its files from the same generation up, so one can hold about twice `-B`.
  - A generation ends only between two groups, else the parts of a group whose target fails again settle on a copy each. So the sink gets the group's digest and the requeue sorts by it: a group's windows report it in pieces. A file reported more than once is one entry (`merge_requeue()`) and one UPDATE. Files of whole-file groups are in no other group (`FILEDUP_MEMBER`), so none is ever split; a file in several extent groups goes with the first, so an extent group may be, which strands copies only if its first member keeps failing at a window's edge.
  - Not at once: a generation decides what the phase's own later windows load.
  - Not a member that changed, was replaced, is gone, or DIFFERS: the next scan sees to those. But if it was the group's first member, the rest of the group.
  - A changed or replaced member's row is dropped like a gone one's (`account_skip()`). The scan rehashes only what it still scans: a file now empty, excluded, or outside the run's roots kept its row, stayed the target, and would have its group tried again by every run. Pinned by `test_retry_failed.py::ChangedTargetTest`.
  - From the first such file on, `dedupe_advance_seq()` moves the watermark in memory only (why: its comment). Pinned by `test_retry_failed.py::test_a_killed_run_forgets_no_failure`; `stream_duplicates()` is out of the unit suite's reach.
  - The files a target was refused for (NOCOW and normal, `dedupe-pipeline.md`) are always among them, also when another target took them: a later copy of their kind is loaded with the group's elected target, which is the other kind, and must meet them. So a tree with such a group loads it on every run and reclaims 0.
  - A file the kernel refused with nothing done gets `FILE_DEDUPE_REFUSED` with its generation, and the next run asks one block of it before it reads any of its data (`dedupe-pipeline.md`). Cleared with the group's rows (`dedupe_sink_row.accepted`, in the group's transaction) when the first target tried takes it, not when a later one of its kind does: the first refuses it again next run. A stale bit costs one call; the scan's rewrite of the row drops it.
  - A file that never opens (another user's) costs its group's load, FIEMAP and an error line on every run.
