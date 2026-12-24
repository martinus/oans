---
paths:
  - "src/layout_copy.{c,h}"
  - "src/scan_hash.c"
  - "src/fiemap.{c,h}"
  - "src/dbfile_store.c"
  - "tests/integration/test_layout_copy.py"
---

Snapshot-aware scan (#206): files with the same fiemap records (`fe_logical`, `fe_physical`, `fe_length`, `fe_flags`) and size get the donor's digest, extent and block hashes copied (4 snapshots cold: 2.36 s -> 0.65 s).

- Misses are free, false hits are catastrophic, so all three bars must pass: `fiemap_layout_key()` refuses records it cannot vouch for (DATA_INLINE, UNKNOWN, DELALLOC, DATA_ENCRYPTED, none at all); the key is a 128-bit digest of every record; `dbfile_layout_matches()` re-checks the donor's stored `(loff, poff, len)` triples. The donor's `extents` rows are its record array, so vanished rows (aborted batch, hardlink cascade, `only_whole_files`) are a miss by construction.
- Never normalize or merge records: other record boundaries (#186) must miss. SHARED and LAST are masked out (unrelated dedupe changes SHARED; LAST is positional).
- ENCODED refuses the key (#287): a compressed extent reports its own address whatever offset a file uses, so clones of different halves look identical. `test_layout_copy.py` builds that with `FICLONERANGE`.
- Donors are this run's files only, so hashing options (`--skip-zeroes`, block size) match. Re-check and copy run on the `scan_writer` connection in the open batch, so an uncommitted donor is visible; another connection would need a fallback. A donor is offered (`layout_copy_add()`) only once its worker's batch wrote its final unit (`done_batch_flush()`), never when its hashing ends.
  - So extent rows that a dedupe of an earlier run left in place (`FILE_EXTENTS_KEPT`, `hashfile-schema.md`) are never a donor's, and those of this run's donors are written before any dedupe.
- `LAYOUT_COPY_MIN_SIZE = READ_BUF_LEN` (1 MiB), checked before building the key: map RSS on huge trees (#208), and a post-key gate made small files and kill-switch runs pay for a useless hash.
- Donor table: a `u128set` (layout key -> file id) in `struct layout_copy`, owned by the scan (`filescan.layout`) and handed to the csum workers in `scan_hash_cfg.layout`; see `scan-walk.md`. Its counters outlive the scan: the summary reads them through `filescan_layout_copied()`.
- A donor must not have changed from before its fiemap until after its last read (`struct donor_watch`, `scan_hash.c`): a rewrite in between leaves a digest of new bytes beside the old map, which its clone still has. Witness: ctime, since an mtime can be put back; one from the current clock tick is refused (a write right after would not move it), and so is a resumed file whose mtime is not the listing's.
  - Not covered: a donor rewritten in place (nodatacow, or XFS once unshared) after its last read and cloned before the clone's fiemap. The clone then takes a digest of the older bytes; no check on the donor's own hashing sees it.
- Not gated on `--hashfile` (the in-memory database works the same). A hit needs a finished donor; tests use `--io-threads=1`.
- `DUPEREMOVE_NO_LAYOUT_COPY=1` is the kill switch. The test gate is byte-identical output against a run with it set (`test_layout_copy.py`), not a counter.
