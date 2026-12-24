---
paths:
  - "src/filerec.{c,h}"
  - "src/hash-tree.{c,h}"
  - "src/results-tree.{c,h}"
  - "src/rbtree.c"
  - "tests/unit/test_filerec.c"
  - "tests/unit/test_hash_tree.c"
  - "tests/unit/test_results_tree_lock.c"
  - "tests/unit/tu_dbfile.c"
  - "scripts/mutate/bugs/results-tree.txt"
---

`filerec.c`, `hash-tree.c` and `results-tree.c` are pure memory and need no fixture. 502 mutants: 0% -> 73% killed (135 survivors) on nineteen tests; `bugs/{filerec,hash-tree,results-tree}.txt` put nine invariants back.

- `src/rbtree.c` gets no tests of its own: it is verbatim `linux/lib` code, exercised through these modules. Generate insert and erase orders; an ascending sweep never rebalances.
- `free_all_filerecs()` ignores `refs`: "a filerec lives until its last reference" is the dedupe phase's batch-ref rule (`push_results()`, `free_batch()`), not testable here. Test that `filerec_free()` erases the fileid node, so `filerec_find()` cannot return a dead pointer.
- `filerec_open()` takes a `dedupe_io_ops` table: these tests pass `dedupe_io_sys` (real files); the worker tests in `test_run_dedupe.c` count opens and closes on a fake (`dedupe-pipeline.md`).
- Contracts fixtures get wrong:
  - `insert_result()` length is `endoff[0] - startoff[0] + 1`: inclusive, from the first pair only.
  - `results_tree_remove_extent()` collapses a group that drops to one member: removing from a pair takes both extents and returns 0, not 1.
  - `remove_hashed_block()` returns 1 only when it freed the whole list (`find_dupes` then stops walking it).
- Use several files: a block list holds every file's blocks under one digest, so one file cannot tell "this file's share drained" from "the list was freed".
- There is no per-(digest, file) index; do not add one. `find_dupes` walks a file's blocks through `filerec->block_tree` (rbtree keyed on offset); other copies come from `dl_list`. The `file_hash_head` tree and its per-window `list_sort` were removed: nothing read them, and they cost a malloc and an rbtree insert per (digest, file) pair in partial mode.
- Test the fd refcount with a read: `filerec_open()` returns the already-open fd; the test reads a byte through it after an inner close.
- Read the residue by function: at 56% overall, three blocks had no kill at all, and two were code no test called (`insert_result`, the fd group).
- Test the lock policy without a second thread. `tu_dbfile.c` routes `results-tree.c`'s `g_mutex_lock`/`g_mutex_unlock` through stand-ins (`test_results_tree_lock.c`) that record the watched tree's shape (`num_dupes`, `num_extents`, nodes in `root`) at every unlock of its `tree_mutex` and compare at the next lock. A change made outside the lock shows as a different shape, deterministically, so `make mutation-replay` (no sanitizer) catches the `bugs/results-tree.txt` lock blocks. The concurrent test (one inserter and several removers on one tree; two inserters would race on a group's members, which have no lock) is for the TSAN leg; without TSAN it catches a missing lock only by luck of the interleaving.
  - `de_num_dupes` is not in the shape: inserts change it without a lock, between two `tree_mutex` sections (a group's members are its owner's).
