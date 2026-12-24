---
paths:
  - "src/find_dupes.{c,h}"
  - "src/hash-tree.h"
  - "scripts/mutate/bugs/find_dupes.txt"
  - "tests/unit/test_find_dupes.c"
  - "tests/integration/test_partial_*.py"
---

`find_dupes.c` (`--dedupe-options=partial`): the search threads only ask which extents of a file nothing else shares and mark their blocks (`mark_blocks()`); then the producer alone decides for each of those blocks whether it stays or moves (`settle_blocks()`), taking the longest run among its copies.

- A block moves at most once, and only onto one that stays for good (`enum block_state`, `hash-tree.h`). So the order in which the workers dedupe the groups does not matter, and every run ends up once. Matching each file against each other one instead, whichever thread got there first, moved a source away under the copies already shared with it.
  - What stays from the start (`BLOCK_STAYS` is 0): blocks of an extent that has a duplicate, of a whole-file member, of a file of an older generation, of a file whose query failed. They are sources only.
  - Those of the window's own whole-file and extent groups stay only once their group is deduped, so `stream_duplicates()` drains before it pushes the search's groups (`dedupe-pipeline.md`).
  - A group is one source, its first member, and what moves onto it. The digest covers where the source is: two sources of equal content in one group would move onto each other.
- The files are settled in the order of the copy lists (`hash_tree.files`, the order the block loader brought them in), or the copy that stays is not among the first `SEARCH_MAX_COPIES`. Not that of `filerec_head`: without `-d` the filerecs of whole-file and extent groups come first there, and the report missed such a file with 70 copies of a block.
- Within a file a run must not overlap its source: `FIDEDUPERANGE` refuses the request whole. `use_run()` moves it in steps of the distance; of an area that repeats more often (zeroes) as much stays as the source of `SEARCH_MAX_USES` steps, about 1/17 (#473, what more would free: `dead-ends.md`).
- Limits, each needed: `SEARCH_MAX_COPIES` copies are compared per run (a block of zeroes has millions), and a block is the source of at most `SEARCH_MAX_USES` blocks of one area of equal neighbours. A run costs its length per copy, so the search is linear in the blocks.
  - The second one counts per area, not per file: per file, files where every second block is zeroes freed 1 MiB instead of 32.
  - `-b 4K`, against the search that matched pairs and ended at the first gap: 300 versions of a 1 MiB file, 5% of the blocks random in each, freed 284 instead of 19 MiB; four 16 MiB files, nine blocks in ten zeroes, took 0.4 instead of 7.4 s to report, and `-d` 1.3 s where it was not done after 80.
- The trees hold only blocks with a duplicate, so a changed block is a gap: a run goes on only to the block directly behind (`adjacent_block()`). `FIDEDUPERANGE` refuses a range with a differing byte whole.
- Left as more than one copy, on purpose: a run that two groups of duplicated extents or whole files have in common (both are fixed; #474, `dead-ends.md`); a member whose better-ranked whole-file target is in a later window and moves it then; copies past the two limits.
- Fixtures must be asymmetric: `record_match()` fills `recs[]`, `soff[]`, `eoff[]` per file, so identical layouts hide side mix-ups (47/72 mutants survived). Same trap as the #197 election fixture.
- `mark_blocks()`, `settle_blocks()` and `record_match()` are unit-reachable because the manifest `#include`s the file (`tu_scan.c`); `find_additional_dedupe`, `search_file_extents` and the pool helpers need pool, progress and hashfile, which `test_the_extent_search_driven_by_its_pool` sets up.
- `test_block_len` covers `block_len()` fully; do not add another.
