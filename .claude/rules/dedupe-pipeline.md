---
paths:
  - "src/run_dedupe.{c,h}"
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
  - "scripts/mutate/bugs/run_dedupe.txt"
  - "scripts/mutate/bugs/dedupe.txt"
  - "scripts/mutate/bugs/dedupe_load.txt"
  - "src/results-tree.{c,h}"
  - "src/ownership.h"
  - "tests/unit/tu_filerec.c"
  - "scripts/mutate/bugs/hash-tree.txt"
  - "tests/unit/test_dedupe_report.c"
---

# Streaming dedupe pipeline (Stage 2)

`-d` runs **one persistent pool** for the phase; the main thread is a bounded
producer loading batch *i+1* while *i* dedupes; no drain between batches or
passes. `run_dedupe.c` (`dedupe_phase_begin/end`, `dedupe_begin_batch`,
`dedupe_push`, `dedupe_seal_batch`), driven by `stream_duplicates()`
(`dedupe_driver.c`). No `-d`: sequential `report_duplicates()`.

- **The phase's state is one `struct dedupe_phase phase`** (step 4.1);
  `dedupe_phase_begin()` resets every field but the locks, `dedupe_dest_*`
  included (they never were: a second phase reported the first one's
  failures). Add new phase state there, not as another static.
- **`run_dedupe.c` prints only through `log.h`** (`log_printf()`, the
  macros), one whole line per call: build a digest with `digest_to_hex()`,
  not a `FILE *` printer (the old three-piece `-v` lines tore under
  concurrent output). `make lint-arch` holds it: no `symbol run_dedupe
  stdio`. **`dedupe_phase_end()` prints nothing**: it returns a
  `struct dedupe_report` (groups, reclaimed, net_shared and whether it was
  measured, dest counts, lone groups); `stream_duplicates()` prints it with
  `dedupe_report_print()` (`src/dedupe_report.c`, front layer) and hands it
  to `main()` for `run_history` and `pscan_json_done()`. Unit-tested
  byte for byte (`test_dedupe_report.c`, a capturing sink).

- **#288:** a failed load still dedupes what loaded, but `load_failed()` caps
  `dedupe_advance_seq()` at the window's lower bound (0 on a first scan, so a
  flag plus a value) and the run exits 1.
- **`DEDUPE_MAX_INFLIGHT` (2) batches max**; `dedupe_await_slot()` blocks.
- **Reap FIFO.** `dedupe_seq` advances to `seq_hi` only when this and all
  earlier batches finished (`dedupe_advance_seq`, under `dbfile_lock`), so on
  Ctrl+C it covers only finished generations. Empty windows advance it too.
- **Filerec lifetime = batch refs** (`struct filerec.refs`, not `fd_refs`):
  one per loaded filerec, taken in `push_results()`, dropped in `free_batch`.
  Taken at the push, not at the load: a filerec new to a loading batch has
  `refs == 0` until its push (L2 below). **Only the producer thread
  gets/puts/creates/finds/frees** (L6), so `filerec_by_fileid` and
  `filerec_head` need no lock; workers read `filerec` fields. **Never free a
  filerec a live batch references**; `free_all_filerecs()` is teardown-only.
- **A results tree has one lock, its `tree_mutex`** (step 4.6; the policy
  is in `results-tree.h`, the tests in `dedupe-model-tests.md`). Workers
  remove through `results_tree_remove_extent()`/`results_tree_free_group()`,
  which take it; never wrap them in a lock of your own (the old
  process-wide `phase.mutex` was a different lock from the inserts' one).
  A pushed group's members belong to its worker, no `de_mutex`: nothing
  inserts into a tree once it is pushed (`stream_load_batch()` loads and
  pushes `res_files`, then loads, searches and pushes `res_extents`), so
  insert and remove never meet on one tree today. Keep it that way: an
  insert into a pushed group would race its worker.
- Producer loads on its own read connection (`dbfile_open_handle`). In-memory
  (no `--hashfile`, no WAL) it reuses the global handle under `dbfile_lock()`
  (`inmem`); `dbfile_describe_file()` does the same from the handle's own
  `inmem`, set at open.
- **Stage 2.1:** `GET_DUPLICATE_EXTENTS` excludes whole-file members via
  `FILEDUP_MEMBER`, not by relying on deleted rows, so passes need no barrier
  and results trees hold disjoint filerecs. **Keep it a correlated probe**: a
  `group by digest, size` CTE took 21.7 s vs 0.2 s per load on 3.5M files.
  Pinned by `test_extent_order_independent.py`, `test_streaming_dedupe.py`.
  - **#357: so does every `extents` read in the phase**, on both sides.
    `GET_NONDUPE_EXTENTS` (the partial search's start extents) counted a
    member's rows as copies, so a file holding a member's extent was searched
    only if the whole-file commit came first (1 fresh run in 10 missed it).
    `DUPEREMOVE_DEDUPE_DELAY_MS` forces the losing order
    (`test_partial_whole_file_members.py`, unit
    `test_nondupe_extents_ignore_whole_file_members`).
- **A pushed dext belongs to the worker** (L1), which may free it at once.
  Read `dext_work()` etc. **before** `g_thread_pool_push()`, through
  `producer_dext()`; `push_results` asserts sane per-group work.
- **#227:** `--dedupe-options=partial` calls `dedupe_drain()` before
  `dedupe_begin_batch()` (`find_additional_dedupe()` walks the global filerec
  list). Default mode keeps full overlap; add no other drain points.
  - **No reap while a batch is loading** (L2): between load and push its
    groups (e.g. the reloaded min-id anchor) live only on refs a reap drops
    (heap UAF). `free_batch()` and `dedupe_drain()` check it in every build.
  - `DUPEREMOVE_DEDUPE_DELAY_MS` keeps a batch in flight during the next load
    (`test_partial_cross_window.py`).
  - `filerec_free_unreferenced()` after the push frees block-loader filerecs
    in no group; else every later window re-searches them
    (`test_partial_stale_filerecs.py`).
- **`find_additional_dedupe()` waits for its own workers** (counter/cond in
  `find_dupes.c`) before the caller reaps. Not via `psearch_join()`, which
  no-ops in this phase (#123). `free_batch()` asserts `extents_search_idle()`;
  `DUPEREMOVE_SEARCH_DELAY_MS` forces the race
  (`test_partial_search_waits_for_its_workers`).
- **#277:** `g_thread_pool_push()` errors only on a failed thread start and
  still queues the item (reading it as "not queued" freed a held item and
  double-counted). Push only via `pool_push()` (`src/threads.c`): warn
  once, fatal only if the pool has no thread. `DUPEREMOVE_POOL_SPAWN_FAIL`
  injects it; `test_pool_spawn_fail.py` uses `dm(..., timeout=120)` (old bug
  hangs). Real triggers: `oans@` TasksMax, `RLIMIT_NPROC`.
- **Run `make integration-valgrind` before a PR here** (`valgrind.md`, PR
  #105). It missed the pushed-dext race; review lifetimes by hand.

## Ownership rules and their checks (step 4.7)

The lifetimes above are rules, not types. `src/ownership.h` turns them into
aborts naming the rule (`ownership rule broken: L1 ...`), compiled in with
`OANS_OWNERSHIP_CHECKS` (`build-flags.md`) and to nothing in a release build.
The numbering is the architecture review's.

- **L1, a group belongs to one party**: `de_owner` (`enum dext_owner`,
  `results-tree.h`) is `DEXT_PRODUCER` while the tree fills (loaders, the
  partial-mode search) and set to `DEXT_WORKER` in `push_results()` just
  before `pool_push()`. Checked: every producer read in `push_results()`
  (`producer_dext()`), every insert (`insert_extent_list_free()`), and the
  worker's entry (`dedupe_worker_body()`). The reap frees groups in either
  state: by then the batch's workers finished. Not checked: the removes,
  which tests call on groups never pushed.
  - `de_owner` exists in every build, in the padding after `de_num_dupes`
    (`sizeof` stays 88): the unit suite links objects built without the
    checks beside TUs built with them, so a struct must not change shape.
- **L2, no reap while a batch loads (#227)**: a batch is `BATCH_LOADING`
  from `dedupe_begin_batch()` (`phase.open_batch`) and `BATCH_SEALED` from
  `dedupe_seal_batch()`, which puts it on the in-flight FIFO, as before
  step 4.7: moving the enqueue to the begin was equivalent for today's
  callers but a release change the checks did not need. `free_batch()` frees
  a sealed batch; there is no reaped state (a checking build poisons the
  batch, so a second reap sees neither state). Checked: one loading batch at
  a time, one seal, a reap only after the seal; and in every build
  (`rule_check()`, once per batch), no reap and no drain while one is
  loading. The drain check is new in release; the reap check was the old
  `abort_on(open_batch != NULL)`. The plan said "refs taken at load, so none
  is live at 0"; the code takes them at the push, and this check is what
  keeps that safe.
- **L3, search workers hold plain filerec pointers until wait-idle (#123)**:
  `free_batch()` asserts `extents_search_idle()`, as before.
- **L4, the hash tree is freed before its filerecs**: `filerec_free()`
  checks the block tree is empty. Commented out upstream since 2015 because
  `free_all_filerecs()` then ran with blocks loaded; every path frees the
  hash tree first now (the partial-mode load before its push, the report
  path at `out:`), so it holds as written.
- **L6, the registry is the producer's**: `init_filerec()` claims it for the
  calling thread (`main()`, and the unit runner's); `filerec_new/find/get/put`
  and every free check `confined_to()`.
- **No filerec is referenced at the phase end**: `dedupe_phase_end()` calls
  `filerec_check_unreferenced()` after the drain. It is process-wide, so the
  unit runner also checks after every test (`main.c`'s teardown): a leaked
  ref fails the test that leaked it, not the next one to end a phase.
- **Poison on free**: `free_<type>()` (`memstats.h`) fills a filerec, group,
  extent, block, token or reaped batch with 0xdb (`valgrind.md`).
- Each check has a test that trips it in a child and runs the same body
  legally (`test_ownership_*`, `in_child()`, `unit-suite-layout.md`), and the
  integration suite runs with them on under `SANITIZE=` (none fires).
  `bugs/run_dedupe.txt` puts back the hand-over after the push, #227 as a
  reap inside `dedupe_push()`, a tree pushed twice, a worker's own refs and
  unrecorded refs; `bugs/hash-tree.txt` a block left in its file's tree
  (caught by the duplicate-offset abort before L4: the property test
  reuses its filerecs). No hash-tree.c bug reaches L4 first in the suite;
  the free order it guards is `main()`'s (`oans.c`).

## The workers' system calls: `struct dedupe_io_ops` (step 4.3)

- **Every system call on a member goes through `phase.io`** (`dedupe_io.h`):
  open/close (`filerec_open()`, `OPEN_ONCE(name, io)`), fstat, fstatfs
  (`dedupe_blocksize()`), both FIEMAP calls (`do_fiemap_range()`,
  `fiemap_first_extent_poff()`, `fiemap_count_shared()`), the prefetch
  `pread`, `FIDEDUPERANGE`. Passed down as an argument; there is no
  process-wide current table. oans passes `dedupe_io_sys` to
  `dedupe_phase_begin()`. A new call on this path goes in the table: a bare
  one reaches the kernel with the fake's descriptor (EBADF) and the unit
  tests lose that path. The block-size cache is `dedupe_io_sys`'s only; a
  fake's (`fk.bs`, default 4 KiB) is asked every time.
- **The unit tests run the real workers on an in-memory filesystem**
  (`test_run_dedupe.c`): per-block content tokens and physical addresses,
  `FIDEDUPERANGE` as `vfs_dedupe_file_range()` (page limit, whole-call EINVAL
  past the source's EOF, block-aligned offsets, the length cut to whole
  blocks unless both ranges end at EOF), planted failures (an open from the
  Nth attempt, a destination from the Nth call, the whole Nth call,
  NODATASUM, a FIEMAP that fails), a log of every request, and the bytes
  each file was prefetched. They pin round splitting (119
  destinations, 32 MiB), #218, #317, #280, #186, #191; a bug file per source
  puts each back.
  - **The kernel reports the length asked for, not the one it shared**
    (`info->bytes_deduped = len` after `REMAP_FILE_CAN_SHORTEN`, upstream
    `fs/remap_range.c`). A shortened request is done in one call; its
    partial block stays unshared. The fake must do the same, or it invents
    a second call production never sees. Check the kernel before changing
    what the fake answers.
  - Not covered there: `report_net_shared` (the fake has no SHARED flag;
    the tests turn it off).
  - Assert opens: the target is opened once per ioctl batch, and
    `fk_all_closed()` checks every descriptor came back.
  - The dext-after-push test poisons each pushed group with 0xdb through an
    interposed `pool_push()` (`unit-suite-layout.md`), since
    `make mutation-replay` has no sanitizer to see a freed read.

## One group: cull, plan, batches, rounds (step 4.4)

`dedupe_extent_list()` has no goto but the ENOMEM `out` label; each policy is a
function a unit test calls on its own.

- **`plan_cull_by_poff()`** is the cull's verdict on one member (#186: against
  the target); `cull_by_poff()` does the removing.
- **`plan_member()`** decides one member's `enum member_fate` (ready, gone,
  unopenable, changed, shared) and a ready destination's `unshared`, with no
  `FIDEDUPERANGE`. It counts nothing; `account_skip()` counts and prints the
  skip notices. It does print the `-v` "Add extent" line, and an open error
  other than ENOENT reaches stderr from `filerec_open()` at any verbosity.
  What it keeps across members (the target's map, the #191 `seen` set) is
  `struct group_plan`. `next_ready()` walks to the next ready member;
  `elect_target()` and `fill_batch()` are built on it.
- **Batches**: `new_batch()`, `fill_batch()` (up to 119 destinations),
  `run_batch()`, close the open list, `reopen_target()` (#317). **Every batch
  closes all it opened, and `elect_target()` closes when it elects nobody**,
  so the open list is empty after the loop and the `abort_on()` there holds
  #218. Don't add a safety-net close before it: the #218 bug block needs the
  assertion to see a leak.
- **The round iterator is `dedupe.c`'s**: `dedupe_extents()` loops over
  `dedupe_round_next()` (the whole-block retry while `ctxt->retry`, else every
  queued destination, at most 32 MiB) and `dedupe_round_done()` (takes the
  answer). A retry is not prefetched again.
- Tests per piece: `test_plan_cull_by_poff_*`, `test_cull_by_poff_*`,
  `test_plan_member_*`, `test_fill_batch_*` (fake filesystem, no worker) and
  `test_dedupe_round_next_*` (no filesystem; `ri_answer()` writes the
  kernel's answers).

## What the workers report: `struct dedupe_sink_ops` (step 4.5)

- **No worker-side object (`run_dedupe`, `dedupe`, `filerec`, `fiemap`)
  references a `dbfile_*` symbol, and none of their `.d` files names a
  `dbfile*.h`.** A hashfile write from a worker goes in `phase.sink`
  (`run_dedupe.h`), passed to `dedupe_phase_begin()` beside `io`:
  `remove_file()` for a member gone (ENOENT), `commit_group()` once per group
  with its rows (whole-file: every member, extent hashes dropped; extent:
  each member whose rescan worked, with the new poff), even with none.
  - **Nothing enforces it**: engines may use the hashfile layer, so
    `make lint-arch` passes a `dbfile_*` call put back in `run_dedupe.c`
    (`filerec`/`fiemap` are below hashfile, and would fail it). Check with
    `nm -u src/run_dedupe.o src/dedupe.o | grep dbfile_` and
    `grep dbfile src/run_dedupe.d src/dedupe.d`.
  - `run_dedupe.c` takes `pool_push()` from `threads.h` (it used to come
    through `file_scan.h` -> `dbfile.h`) and its thread count as
    `dedupe_phase_begin()`'s `nthreads`.
- **The sink does the lock, one transaction per group, and the unlock**; the
  worker builds the rows first. The poff rescan (open + FIEMAP + close)
  stays before `commit_group()`, outside the lock (#325: it was half the
  hold time). The sink has no `io`, so it cannot do I/O under the lock.
- **"wait lock" -> "commit" happens where it did**: the worker sets
  `thread_waiting_lock` just before the call; the sink calls `g->locked`
  (`slot_committing()`) once it holds the lock, before `BEGIN`.
- **The hashfile sink is `dedupe_sink_hashfile` in `dedupe_load.c`**
  (engines, already the phase's bridge to the hashfile); oans passes it.
  Same statements, order and ignored return values as the inline code had.
- Tests: the phase tests pass a recorder (`rs`, `test_run_dedupe.c`;
  `test_dedupe_sink_*`); `test_dedupe_sink_hashfile_*` (`test_dedupe_load.c`)
  pins the SQL side. Bugs: the reports in `bugs/run_dedupe.txt`, the writes
  in `bugs/dedupe_load.txt`.
