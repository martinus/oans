---
paths:
  - "src/find_dupes.{c,h}"
  - "tests/unit/test_find_dupes.c"
---

`find_dupes.c` (`--dedupe-options=partial`): for each extent nothing else shares, `search_extent()` takes its first block with a duplicate and `compare_extents()` walks from it and from each copy of it in lockstep, recording runs that share digests and are contiguous in both files.

- The trees hold only blocks with a duplicate, so a changed block is a gap, not a mismatch: walk by distance from the start, not node by node. Ending at the gap left 8191 of 8192 blocks of a pair with one changed block unshared, in every run.
- A recorded run holds only compared blocks, `start[]` included: `FIDEDUPERANGE` refuses a range with a differing byte whole, silently losing the matching part.
- Up to a pair's first gap every run is recorded and free, however many copies (as before the search went on past gaps, so it never finds less). Past it two limits apply, each needed (300 versions of a 1 MiB file, 5% of the 4K blocks random in each, `-b 4K`):
  - only blocks of the extent no earlier copy matched (`b_matched`): with all overlapping runs of all pairs the report grew from 0.3 to 20 MB and `-d` was not done after 200 s; with it 1.2 MB, 8 s, and 181 MiB freed where ending at the gap freed 19;
  - at most `SEARCH_MAX_WALKS` walks per extent, or a padding block with as many copies as blocks makes it quadratic. Copies at the extent's own offset in other files go first, or a file's own zero blocks spend the budget before its changed copy is reached.
  - Charging the steps before the first gap too was 13 times faster on mostly-zero files, but lost half the groups.
- `b_matched` needs no lock: only the worker searching the file touches it, on its own blocks. Keep it a separate member, never a bit beside something others write.
- Not found, on purpose: copies of the extent's later blocks are not looked up, so a file differing at the extent's first duplicate block is never compared; a run into the next extent is cut at the last whole block.
- Fixtures must be asymmetric: `record_match()` fills `recs[]`, `soff[]`, `eoff[]` per file, so identical layouts hide side mix-ups (47/72 mutants survived). Same trap as the #197 election fixture.
- `compare_extents()`, `search_extent()` and `record_match()` are unit-reachable because the manifest `#include`s the file (`tu_scan.c`); `find_additional_dedupe`, `search_file_extents` and the pool helpers need pool, progress and hashfile, which `test_the_extent_search_driven_by_its_pool` sets up.
- `test_block_len` covers `block_len()` fully; do not add another.
