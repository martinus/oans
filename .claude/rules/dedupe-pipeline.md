---
paths:
  - "src/{run_dedupe,dedupe_plan,dedupe_queue}.{c,h}"
  - "src/dedupe_sink.h"
  - "src/dedupe_report.{c,h}"
  - "src/oans.c"
  - "src/dedupe_driver.{c,h}"
  - "tests/unit/test_dedupe_driver.c"
  - "scripts/mutate/bugs/dedupe_driver.txt"
  - "src/filerec.{c,h}"
  - "src/find_dupes.c"
  - "src/threads.{c,h}"
  - "tests/integration/test_streaming_dedupe.py"
  - "tests/integration/test_partial_*.py"
  - "tests/integration/test_pool_spawn_fail.py"
  - "tests/unit/test_run_dedupe.c"
  - "tests/unit/tu_run_dedupe.c"
  - "src/dedupe_io.{c,h}"
  - "src/dedupe.{c,h}"
  - "src/dedupe_load.{c,h}"
  - "scripts/mutate/bugs/{run_dedupe,dedupe_plan,dedupe_queue}.txt"
  - "scripts/mutate/bugs/dedupe.txt"
  - "scripts/mutate/bugs/dedupe_load.txt"
  - "src/results-tree.{c,h}"
  - "src/ownership.h"
  - "tests/unit/tu_filerec.c"
  - "scripts/mutate/bugs/hash-tree.txt"
  - "tests/unit/test_dedupe_report.c"
  - "tests/unit/tu_dedupe_report.c"
  - "scripts/mutate/bugs/dedupe_report.txt"
---

# Streaming dedupe pipeline (Stage 2)

`-d` runs one persistent pool for the whole phase; the main thread is a bounded producer loading batch i+1 while i dedupes, with no drain between batches or passes. API in `run_dedupe.h` (`dedupe_phase_begin/end`, `dedupe_begin_batch`, `dedupe_push`, `dedupe_seal_batch`), driven by `stream_duplicates()` (`dedupe_driver.c`). Without `-d`: sequential `report_duplicates()`.

- `-q` without `-d` or `-v` stops `process_duplicates()` after the prune (`finds_duplicates()`): the report path prints nothing then (the table returns on `quiet`, its load lines are `-v`, the search's notice `qprintf()`) and feeds no counter, `run_history` row or JSON record, yet loaded every group (0.7 s of a 1.2 s warm rescan of 223k files) and built the search indexes. Keep the prune (hashfile upkeep, the systemd unit runs `-q`) and `-q -v`'s loads. Lost with it: a load error's `eprintf()` on a broken hashfile, which nothing then reads. Pinned by `test_dedupe_driver_quiet_report_mode_loads_nothing` and `..._quiet_verbose_report_mode_still_loads`.
  - Such a hashfile has no search indexes until a run that looks builds them in one sort (`dbfile_maint.c`); its scans skip their upkeep. So the first `-d` run on a hashfile kept warm by hash-only `-q` scans (the scheduled job `scan_config.c` suggests) builds them first. `--stats` sorts `files` instead of reading `idx_files_digest_size`: 0.08 vs 0.09 s on 100k files.
  - A prune's rebuild (`prune_by_rebuild()`) drops them and puts back only a set that was there (`has_search_indexes()`); the first version of the `-q` stop missed this, and 40 files `-rq`, 24 deleted, `-rq` again built all three. Pinned by `test_dbfile_a_rebuild_builds_no_index_the_hashfile_lacked`.
  - `test_partial_report.py` runs the print-only path in partial mode (block loads, `find_additional_dedupe()` outside the phase): the harness passes `-q`, so no other test reaches it.

- `docs/architecture.md` ("Dedupe phase", "Ownership rules", "Seams for testing") describes this pipeline for contributors: update it in the same PR when a thread, rule, check or seam it names changes.
- Three files (#370): `run_dedupe.c` the phase (begin/end, the report's figures, `push_results()`), `dedupe_queue.c` the pool and batches (workers, begin/seal/reap/drain), `dedupe_plan.c` one group (cull, plan, batches, results).
  - Phase state is one `struct dedupe_phase` (`run_dedupe.h`), a local of `stream_duplicates()` passed to every `run_dedupe.h` call (the unit suite reuses one static `rd_phase`): `env` (`struct dedupe_env`, `dedupe_plan.h`: io, sink, `tally`, the `-v` pass counters) and `queue` (`struct dedupe_queue`, `dedupe_queue.h`). `run_dedupe.c`, `dedupe_plan.c` and `dedupe_queue.c` keep no phase state in a static: the plan gets `env` as an argument, a worker reaches its queue through `batch->queue` and the pool's user_data. Add new state to one of these structs, not as another static.
  - `dedupe_phase_begin()` resets every field, `env.tally` included (before, a second phase reported the first one's failures), and inits the queue's lock and cond, which `dedupe_phase_end()` clears after the pool joined; `dedupe_queue_open()` resets the queue's other fields.
  - `run_dedupe.h`'s batch calls are wrappers over `dedupe_queue_*()` on `phase.queue`. `dedupe_plan.c` and `dedupe_queue.c` include no `run_dedupe.h` (an include cycle with `run_dedupe.c`), so the sink types are in `dedupe_sink.h`.
- The three print only through `log.h` (`log_printf()`, the macros), one whole line per call: build a digest with `digest_to_hex()`, not a `FILE *` printer (three-piece `-v` lines tore under concurrent output). `make lint-arch` holds it (no `symbol <module> stdio` for any of them).
- `dedupe_phase_end()` prints nothing: it returns a `struct dedupe_report` (groups, reclaimed, net_shared and whether measured, dest counts, lone groups). `stream_duplicates()` prints it with `dedupe_report_print()` (`src/dedupe_report.c`, front layer) and hands it up to `run()` (`oans.c`) for `run_history` and `pscan_json_done()`. Tested byte for byte in `test_dedupe_report.c` (capturing sink; colours as markers by setting `col_*`).
  - Without `-q` the summary is one table, always, zeros included (a no-op run printed "Nothing to deduplicate." and nothing of what it scanned): the scan's totals (`dd->scanned`, `scan-walk.md`), files deduped, groups, Reclaimed, Elapsed, then Not deduped and Already shared when nonzero. The count and size columns have a fixed least width (`SUMMARY_COUNT_W` 11, `SUMMARY_SIZE_W` 10, the widest `human_size()`), so a run's table and its rerun's line up one above the other (widths from the values did not); a wider value still widens its column. Counts are grouped by thousands; `-q`'s one line and the net-change line are unchanged (systemd and scripts read them).
  - "Files deduped" is `tally.dest_deduped`, bumped in `process_dedupe_results()` for a destination whose request ended with status 0 and bytes done: per group, so a file deduped in two extent groups counts twice. A partial DIFFERS or a later-round failure counts under Not deduped only. The status-0, nothing-done case (source past EOF, `clamp_len_to_ioctl_file()`) is not reachable on the fake.
- #288: a failed load still dedupes what loaded, but `load_failed()` caps `dedupe_advance_seq()` at the window's lower bound (a flag plus a value in `struct dedupe_driver`, since that is 0 on a first scan; the phase hands the callback its context) and the run exits 1. A partial search that skipped a file (no database handle, failed extent query) counts as one: `find_additional_dedupe()` returns it.
- Without `-d` a failed load or search still prints what the others gave, says on stderr that the list is incomplete, and the run exits 1 (`report_duplicates()`).
- At most `DEDUPE_MAX_INFLIGHT` (2) batches; `dedupe_await_slot()` blocks.
- Reap is FIFO: `dedupe_seq` advances to `seq_hi` only when this and all earlier batches finished (`dedupe_advance_seq`, under `dbfile_lock`), so after Ctrl+C it covers only finished generations. Empty windows advance it too.
  - The reap flushes the sink first (`sink->flush()` in `free_batch()`), also with the watermark frozen: the batch's rows are committed before `dedupe_seq` names its generations, and an interrupted run keeps its finished groups' rows. Pinned by `test_dedupe_sink_is_flushed_before_the_watermark_moves`, which counts only unflushed groups of the batches the watermark covers (`rs_set_seq()`): a later batch's worker may commit a group before the reap, and counting it flaked.
- Filerec lifetime = batch refs (`refs` in `struct filerec`, not `fd_refs`): one per loaded filerec, taken in `push_results()`, dropped in `free_batch`. Taken at the push, not the load: a filerec new to a loading batch has `refs == 0` until its push (L2).
  - Only the producer thread gets/puts/creates/finds/frees filerecs (L6), so `filerec_by_fileid` and `filerec_head` need no lock; workers only read `filerec` fields.
  - Never free a filerec a live batch references; `free_all_filerecs()` is teardown-only.
- A results tree has one lock, its `tree_mutex` (step 4.6; policy in `results-tree.h`, tests in `dedupe-model-tests.md`). Workers remove through `results_tree_remove_extent()`/`results_tree_free_group()`, which take it; never wrap them in a lock of your own (the old process-wide `phase.mutex` was a different lock from the inserts').
  - A pushed group's members belong to its worker, no `de_mutex`, because nothing inserts into a tree once pushed: `stream_load_batch()` loads and pushes `res_files`, then `res_extents`; `stream_search_blocks()` fills a batch of its own. Keep it so: an insert into a pushed group would race its worker.
- The producer loads on its own read connection (`dbfile_open_handle`). In-memory (no `--hashfile`, no WAL) it reuses the run's handle under `dbfile_lock()` (`inmem`); `dbfile_describe_file()` does the same from the handle's own `inmem`, set at open.
- Stage 2.1: `GET_DUPLICATE_EXTENTS` excludes whole-file members via `FILEDUP_MEMBER`, not by relying on deleted rows, so passes need no barrier and results trees hold disjoint filerecs. Keep it a correlated probe: a `group by digest, size` CTE took 21.7 s vs 0.2 s per load on 3.5M files. Pinned by `test_extent_order_independent.py`, `test_streaming_dedupe.py`.
  - #357: every `extents` read in the phase excludes them too, on both sides. `GET_NONDUPE_EXTENTS` (partial search's start extents) counted a member's rows as copies, so a file holding a member's extent was searched only if the whole-file commit came first (1 fresh run in 10 missed it). `DUPEREMOVE_DEDUPE_DELAY_MS` forces the losing order (`test_partial_whole_file_members.py`, unit `test_nondupe_extents_ignore_whole_file_members`).
- A pushed dext belongs to the worker (L1), which may free it at once: read `dext_work()` etc. before `g_thread_pool_push()`, through `producer_dext()`. `push_results` asserts sane per-group work.
- #227: `--dedupe-options=partial` calls `dedupe_drain()` before `dedupe_begin_batch()`, because `find_additional_dedupe()` walks the global filerec list. Default mode keeps full overlap; add no other drain points.
  - A window is two batches there: its whole-file and extent groups, a drain, then the block search's groups (`stream_search_blocks()`), whose sources may lie in the first ones' members (`find-dupes.md`). The first batch is begun with the window's lower bound, so only the second moves the watermark.
  - No reap while a batch is loading (L2): between load and push its groups (e.g. the reloaded min-id anchor) live only on refs a reap drops (heap UAF). `free_batch()` and `dedupe_drain()` check it in every build.
  - `DUPEREMOVE_DEDUPE_DELAY_MS` keeps a batch in flight during the next load (`test_partial_cross_window.py`).
  - `filerec_free_unreferenced()` after the push frees block-loader filerecs in no group; else every later window re-searches them (`test_partial_stale_filerecs.py`).
- `find_additional_dedupe()` waits for its own workers (counter/cond in `find_dupes.c`) before the caller reaps, not via `psearch_join()`, which no-ops in this phase (#123). `free_batch()` asserts `extents_search_idle()`; `DUPEREMOVE_SEARCH_DELAY_MS` forces the race (`test_partial_search_waits_for_its_workers`).
- #277: `g_thread_pool_push()` errors only on a failed thread start and still queues the item (reading it as "not queued" freed a held item and double-counted). Push only via `pool_push()` (`src/threads.c`): warns once, fatal only if the pool has no thread. `DUPEREMOVE_POOL_SPAWN_FAIL` injects it; `test_pool_spawn_fail.py` uses `dm(..., timeout=120)` because the old bug hangs. Real triggers: `oans@` TasksMax, `RLIMIT_NPROC`.
- Run `make integration-valgrind` before a PR here (`valgrind.md`, PR #105). It missed the pushed-dext race; review lifetimes by hand.

## Ownership rules and their checks (step 4.7)

`src/ownership.h` turns the lifetimes above into aborts naming the rule (`ownership rule broken: L1 ...`), compiled in with `OANS_OWNERSHIP_CHECKS` (`build-flags.md`), to nothing in a release build. Numbering is the architecture review's.

- L1, a group belongs to one party: `de_owner` (`enum dext_owner`, `results-tree.h`) is `DEXT_PRODUCER` while the tree fills (loaders, partial-mode search), set to `DEXT_WORKER` in `push_results()` just before `pool_push()`. Checked: every producer read in `push_results()` (`producer_dext()`), every insert (`insert_extent_list_free()`), the worker's entry (`dedupe_worker_body()`). The reap frees groups in either state (the batch's workers finished by then). Not checked: removes, which tests call on never-pushed groups.
  - `de_owner` exists in every build, in the padding after `de_num_dupes` (`sizeof` stays 88), because the unit suite links objects built without the checks beside TUs built with them: a struct must not change shape.
- L2, no reap while a batch loads (#227): a batch is `BATCH_LOADING` from `dedupe_begin_batch()` (`queue.open_batch`), `BATCH_SEALED` from `dedupe_seal_batch()`, which puts it on the in-flight FIFO (as before step 4.7; moving the enqueue to the begin was equivalent for today's callers but a release change the checks did not need). `free_batch()` frees a sealed batch; there is no reaped state (a checking build poisons the batch, so a second reap sees neither state).
  - Checked: one loading batch at a time, one seal, a reap only after the seal; in every build (`rule_check()`, once per batch), no reap and no drain while one is loading. The drain check is new in release; the reap check was the old `abort_on(open_batch != NULL)`.
  - The plan said "refs taken at load, so none is live at 0"; the code takes them at the push, and this check is what keeps that safe.
- L3, search workers hold plain filerec pointers until wait-idle (#123): `free_batch()` asserts `extents_search_idle()`.
- L4, the hash tree is freed before its filerecs: `filerec_free()` checks the block tree is empty. Commented out upstream since 2015 because `free_all_filerecs()` then ran with blocks loaded; every path now frees the hash tree first (partial-mode load before its push, the report path at `out:`).
- L6, the registry is the producer's: `init_filerec()` claims it for the calling thread (`main()`, and the unit runner's); `filerec_new/find/get/put` and every free check `confined_to()`.
- No filerec is referenced at phase end: `dedupe_phase_end()` calls `filerec_check_unreferenced()` after the drain. It is process-wide, so the unit runner also checks after every test (`main.c` teardown): a leaked ref fails the test that leaked it.
- Poison on free: `free_<type>()` (`memstats.h`) fills a filerec, group, extent, block, token or reaped batch with 0xdb (`valgrind.md`).
- Each check has a test that trips it in a child and runs the same body legally (`test_ownership_*`, `in_child()`, `unit-suite-layout.md`); the integration suite runs with them on under `SANITIZE=` (none fires).
- Bug blocks: `bugs/run_dedupe.txt` puts back the hand-over after the push, #227 as a reap inside `dedupe_push()`, a tree pushed twice, unrecorded refs; `bugs/dedupe_queue.txt` a worker's own refs. `bugs/hash-tree.txt` leaves a block in its file's tree, caught by the duplicate-offset abort before L4 (the property test reuses its filerecs). No hash-tree.c bug reaches L4 first in the suite; the free order it guards is `main()`'s (`oans.c`).

## The workers' system calls: `struct dedupe_io_ops` (step 4.3)

- Every system call on a member goes through `env->io` (`dedupe_io.h`): open/close (`filerec_open()`, `OPEN_ONCE(name, io)`), fstat, fstatfs (`dedupe_blocksize()`), both FIEMAP calls (`do_fiemap_range()`, `fiemap_first_extent_poff()`, `fiemap_count_shared()`), the prefetch `pread`, `FIDEDUPERANGE`.
  - Passed down as an argument; no process-wide current table. oans passes `dedupe_io_sys` to `dedupe_phase_begin()`.
  - A new call on this path goes in the table: a bare one reaches the kernel with the fake's descriptor (EBADF) and the unit tests lose that path.
  - The block-size cache is `dedupe_io_sys`'s only; a fake's (`fk.bs`, default 4 KiB) is asked every time.
- `test_run_dedupe.c` runs the real workers on an in-memory filesystem: per-block content tokens and physical addresses; `FIDEDUPERANGE` as `vfs_dedupe_file_range()` (page limit, whole-call EINVAL past the source's EOF, block-aligned offsets, length cut to whole blocks unless both ranges end at EOF); planted failures (an open from the Nth attempt, a destination from the Nth call, the whole Nth call, NODATASUM, a failing FIEMAP); a log of every request and the bytes each file was prefetched. Pins round splitting (119 destinations, 32 MiB), #218, #317, #280, #186, #191; a bug file per source puts each back.
  - The kernel reports the length asked for, not the one shared (`info->bytes_deduped = len` after `REMAP_FILE_CAN_SHORTEN`, upstream `fs/remap_range.c`). A shortened request is done in one call; its partial block stays unshared. The fake must match, or it invents a second call production never sees. Check the kernel before changing what the fake answers.
  - Not covered: `report_net_shared` (the fake has no SHARED flag; tests turn it off).
  - Assert opens: the target is opened once per ioctl batch; `fk_all_closed()` checks every descriptor came back.
  - The dext-after-push test poisons each pushed group with 0xdb through an interposed `pool_push()` (`unit-suite-layout.md`), since `make mutation-replay` has no sanitizer to see a freed read.

## One group: cull, plan, batches, rounds (step 4.4)

`dedupe_extent_list()` (`dedupe_plan.c`) has no goto but the ENOMEM `out` label; each policy is a function a unit test calls on its own, with a `struct group_plan` whose `env` the test supplies (`pl_env`).

- `plan_cull_by_poff()` is the cull's verdict on one member (#186: against the target, `dedupe-convergence.md`); `cull_by_poff()` does the removing.
- `plan_member()` decides one member's `enum member_fate` (ready, gone, unopenable, changed, shared) and a ready destination's `unshared`, without `FIDEDUPERANGE`. It counts nothing (`account_skip()` counts and prints skip notices) but prints the `-v` "Add extent" line; an open error other than ENOENT reaches stderr from `filerec_open()` at any verbosity. State kept across members (the target's map, the #191 `seen` set) is `struct group_plan`. `next_ready()` walks to the next ready member; `elect_target()` and `fill_batch()` build on it.
- Batches: `new_batch()`, `fill_batch()` (up to 119 destinations), `run_batch()`, close the open list, `reopen_target()` (#317). Every batch closes all it opened and `elect_target()` closes when it elects nobody, so the open list is empty after the loop and the `abort_on()` there holds #218. Add no safety-net close before it: the #218 bug block needs the assertion to see a leak.
- The round iterator is `dedupe.c`'s: `dedupe_extents()` loops over `dedupe_round_next()` (the whole-block retry while `ctxt->retry`, else every queued destination, at most 32 MiB) and `dedupe_round_done()` (takes the answer). A retry is not prefetched again.
- Tests per piece: `test_plan_cull_by_poff_*`, `test_cull_by_poff_*`, `test_plan_member_*`, `test_fill_batch_*` (fake filesystem, no worker), `test_dedupe_round_next_*` (no filesystem; `ri_answer()` writes the kernel's answers).

## What the workers report: `struct dedupe_sink_ops` (step 4.5)

- No worker-side object (`run_dedupe`, `dedupe_plan`, `dedupe_queue`, `dedupe`, `filerec`, `fiemap`) references a `dbfile_*` symbol, and none of their `.d` files names a `dbfile*.h`. A worker's hashfile write goes through `env->sink` (`dedupe_sink.h`), passed to `dedupe_phase_begin()` beside `io`: `remove_file()` for a member gone (ENOENT); `commit_group()` once per group, even with no rows (whole-file: every member, extent hashes dropped; extent: each member whose rescan worked, with the new poff).
  - Nothing enforces it: engines may use the hashfile layer, so `make lint-arch` passes a `dbfile_*` call put back in any of the three (`filerec`/`fiemap` are below hashfile and would fail it). Check with `nm -u src/{run_dedupe,dedupe_plan,dedupe_queue,dedupe}.o | grep dbfile_` and `grep dbfile src/{run_dedupe,dedupe_plan,dedupe_queue,dedupe}.d`.
  - `run_dedupe.c` gets `pool_push()` from `threads.h` (formerly via `file_scan.h` -> `dbfile.h`) and its thread count as `dedupe_phase_begin()`'s `nthreads`.
- The sink does the lock, the writes and the unlock; the worker builds the rows first. The poff rescan (open + FIEMAP + close) stays before `commit_group()`, outside the lock (#325: it was half the hold time). The sink has no `io`, so it cannot do I/O under the lock.
- "wait lock" -> "commit" status: the worker sets `thread_waiting_lock` just before the call; the sink calls `g->locked` (`slot_committing()`) once it holds the lock, before `BEGIN`.
- The hashfile sink is `dedupe_sink_hashfile(&hs, db)` in `dedupe_load.c` (engines, already the phase's bridge to the hashfile): ops whose `arg` is `struct dedupe_sink_hashfile` (the run's handle and its counters), a local of `stream_duplicates()` for the phase. There is no global handle (`dbfile_set_gdb()` is gone, #373). `dedupe_sink_hashfile_end()` flushes and stops the timer.
- The hashfile sink shares one transaction among groups: it commits every `DEDUPE_COMMIT_GROUPS` (256) groups, at `flush()`, and from its timer thread once the transaction is `DEDUPE_COMMIT_AGE_NS` (100 ms) old (`dedupe_load.h`). A per-group commit was a deliberate choice only against per-row autocommits (c62ff73), not for durability: the rows are hints the next scan corrects, and the watermark (flushed first, above) is what makes a run redo a group.
  - Measured with `DUPEREMOVE_SCAN_STATS` on two copies of `~/.rustup` (313k files, 92.7k groups, 8 workers): per group, the lock held 8.0 s of a 9.3 s phase, 6.4 s of it COMMIT, 46 s of worker lock-wait; 16 per commit 5.8 of 8.2 s (commit 4.7 s, wait 31 s); 256 per commit 4.1 of 7.1 s (commit 3.2 s, wait 23 s). A commit costs about its pages (two pwrites each, then the checkpoint's copy), and consecutive groups' rows share few pages, so batching saves the per-commit part, not the page writes. Left: the autocheckpoint runs inside COMMIT, under the lock.
  - Whether a transaction is open is asked of SQLite (`dbfile_group_open()`), not the count: after SQLite rolls one back by itself (`SQLITE_FULL`, `SQLITE_IOERR`) the next group begins a new one, where a count would let each row autocommit. Such a rollback or a failed COMMIT loses up to 256 groups' rows instead of one, and the watermark still moves past them, as it did past one: a whole-file member keeps extent rows every extents read excludes (#357), an extent member the scan's poff, which a later load reads only as a cull miss (#186) costing one FIEMAP (`MEMBER_SHARED`, reclaim 0). A crash loses the open transaction's rows before the watermark names them: the next run reloads those groups, finds the members shared and reclaims 0.
  - The age bound needs its own thread (`sink_timer()`, started at the first BEGIN): checked only at the next group, a transaction stayed open, holding SQLite's write lock, as long as every worker sat in FIDEDUPERANGE or the producer loaded. Another process then waits on it and fails after the 30 s busy timeout: `-R`, a second scan, any open (`dbfile_prepare()` writes the config table). The producer's wait cannot cover it (it blocks in loads too). The timer takes `dbfile_lock`, then `s->mu` (never the other order: it drops `mu` first) and commits only the transaction it timed (`begun_ns` unchanged). A COMMIT that fails and leaves the transaction open (`SQLITE_BUSY`, a deferred constraint) restarts the age, so the timer retries. Pinned by `test_dedupe_sink_hashfile_commits_a_transaction_no_group_comes_to` and `test_dedupe_write_lock.py` (a 2 s `DUPEREMOVE_DEDUPE_DELAY_MS` per group, at most 1 s held; without the timer it was held 4.0 s at a stretch, with a lost wakeup 2.0 s).
    - Test a second transaction on the same sink, not only the first: a lost wakeup (no `g_cond_signal()` in `sink_tell_timer()`) bounded only the first one and passed both tests until each got one (three groups in the integration test). Count lock takes while none is open too: a timer told "open" after a commit loops on the lock.
  - `remove_file()` joins the open transaction, or commits alone with none open; so may the watermark's config write, when a later batch's worker reopened it after the reap's flush (it then commits later, never before the rows it covers).
  - Partial mode commits each group (`dedupe_sink_for_run()`, `dedupe_driver.c`, pinned by `test_dedupe_driver_partial_mode_commits_each_group`): its search threads open handles during the phase, and an open writes the config table (`dbfile_prepare()`), which the open transaction refused (`SQLITE_BUSY`, in memory `SQLITE_LOCKED`): the threads searched nothing and `test_block_batching.py` failed. `ab-compare.py`'s `rd-partial` case showed it first. Any new connection opened during the phase has the same problem.
  - In-memory (`inmem`), the producer loads on the same handle and sees the open transaction's rows, as it saw the committed ones.
- `DUPEREMOVE_SCAN_STATS` prints one `scan-stats: dedupe` line after the phase (`dedupe_stats_*()`, `dedupe_driver.c`): wall, the sink's groups and commits (and their time), and the write lock's takes, contention, wait and hold time between the phase's begin and end (the counters are process-wide, so the scan's are subtracted; hold timing is on only for the phase). Pinned by `test_dedupe_driver_scan_stats_count_the_phases_own_lock_takes`.
- Tests: phase tests pass a recorder (`rs`, `test_run_dedupe.c`; `test_dedupe_sink_*`); `test_dedupe_sink_hashfile_*` (`test_dedupe_load.c`) pins the SQL side. Bugs: reports in `bugs/dedupe_queue.txt` (a gone member's in `bugs/dedupe_plan.txt`), writes in `bugs/dedupe_load.txt`.
