---
paths:
  - "src/layout_copy.{c,h}"
  - "src/scan_hash.c"
  - "src/fiemap.{c,h}"
  - "src/dbfile_store.c"
  - "tests/integration/test_layout_copy.py"
  - "scripts/mutate/bugs/layout_copy.txt"
---

Snapshot-aware scan (#206): files with the same fiemap records (`fe_logical`, `fe_physical`, `fe_length`, `fe_flags`) and size get the donor's digest, extent and block hashes copied (4 snapshots cold: 2.36 s -> 0.65 s).

- Misses are free, false hits are catastrophic, so all three bars must pass: `fiemap_layout_key()` refuses records it cannot vouch for (DATA_INLINE, UNKNOWN, DELALLOC, DATA_ENCRYPTED, UNWRITTEN since it has no stored row to check by, none at all); the key is a 128-bit digest of every record; `dbfile_layout_matches()` re-checks the donor's stored `(loff, poff, len)` triples. The donor's `extents` rows are its record array, so vanished rows (aborted batch, hardlink cascade, `only_whole_files`) are a miss by construction.
- Never normalize or merge records: other record boundaries (#186) must miss. SHARED and LAST are masked out (unrelated dedupe changes SHARED; LAST is positional).
- ENCODED: a compressed extent reports its own address whatever offset a file uses, so clones of different halves look identical (#287; `test_layout_copy.py` builds that with `FICLONERANGE`). So with any such record the key also holds the inode number, birth time and ctime (`struct file_version`, `fiemap.h`), and there is no key without a birth time.
  - A snapshot's copy keeps all three (checked on btrfs, read-only and writable), any change of content moves ctime, and nothing sets one. A clone under another inode is hashed: its records prove nothing.
  - The donor must have been unchanged while it was hashed (`struct donor_watch`, below), the taker needs only its first look: if it was the donor's version then, the digest is of bytes it held.
  - Not covered: two versions with one ctime, since ctime ticks at 1 to 10 ms. Either files in two unrelated subvolumes (inode numbers start alike in each) made within one tick, 38 of 40 pairs when a script does it on purpose, or one inode changed again within the tick of the ctime both sides have; 60 tries did not hit that, a snapshot took 2 ms or more. Both also need range clones of different parts of the same compressed extents, same place and lengths. The offset itself needs root. The cost is a wrong digest until the file changes, not data: `FIDEDUPERANGE` compares.
  - Considered for the first: the subvolume's lineage (`BTRFS_IOC_GET_SUBVOL_INFO` gives uuid, parent and creation time without root). A snapshot of a snapshot (every `btrfs receive` chain) needs the walk up through subvolumes the scan may not have met yet, too much for a case nobody has outside a test.
- Donors are this run's files only, so hashing options (`--skip-zeroes`, block size) match. Re-check and copy run on the `scan_writer` connection in the open batch, so an uncommitted donor is visible; another connection would need a fallback. A donor is offered (`layout_copy_add()`) only once its worker's batch wrote its final unit (`done_batch_flush()`), never when its hashing ends. So twins in one worker's batch are both hashed, and a test with small files needs more than 16 between them.
  - So extent rows that a dedupe of an earlier run left in place (`FILE_EXTENTS_KEPT`, `hashfile-schema.md`) are never a donor's, and those of this run's donors are written before any dedupe.
- A copy is a unit of the csum worker's batch (`struct file_done_unit` with a `donor`), checked in its `locked` step: one take of the write lock per copy made the lock the scan's limit (15.3M files: workers' lock-wait 203 -> 787 thread-s, 345 batched). It counts no bytes towards `HASH_BATCH_BYTES`.
  - Declined there (donor's rows gone, a failed write), the file goes on the worker's own `declined` list and is hashed next, without a second lookup. `worker_next()` does every flush there is for want of work, and looks at the list after each: on an empty queue the file would wait for the next one, after the last flush it would never be hashed.
  - Its bytes and file count move at the write, for a kept copy only, or a declined one counts twice.
  - Off without extent hashes (`filescan_init()`, `only_whole_files`): no rows to check by, so every copy would be declined and its file opened twice.
- Any size, but below `LAYOUT_COPY_UNSHARED_MIN` (`READ_BUF_LEN`, 1 MiB) only a file whose extents are all `SHARED` is keyed, looked up and offered (`layout_copy_key()`): all of 9,000 sampled small files with a twin were, so an unshared tree pays no table memory (#208) for its small files, only one `statx()` each. Asked before the key is built.
  - On that 15.3M-file /home (live and one snapshot, `compress=zstd:1`) 71% of the 8.26M smaller files with extents have an earlier file's records.
- Donor table: a `u128set` (layout key -> file id) in `struct layout_copy`, owned by the scan (`filescan.layout`) and handed to the csum workers in `scan_hash_cfg.layout`; see `scan-walk.md`. Its counters outlive the scan: the summary reads them through `filescan_layout_copied()`.
- A donor must not have changed from before its fiemap until after its last read (`struct donor_watch`, `scan_hash.c`): a rewrite in between leaves a digest of new bytes beside the old map, which its clone still has. Witness: ctime, since an mtime can be put back; one from the current clock tick is refused (a write right after would not move it), and so is a resumed file whose mtime is not the listing's.
- The taker must have been last changed before the scan began (`may_take_copy()`): it has then held its extents all along, so they were not rewritten in place (nodatacow, XFS once unshared) nor freed and reused, with a new clone made of them, after the donor's last read. No check on the donor's own hashing sees that. A new snapshot's files keep their old ctime and are still copied.
  - Not covered: what moves a file onto reused extents without a new ctime (`FIDEDUPERANGE`, defrag, balance) during the scan.
- Not gated on `--hashfile` (the in-memory database works the same). A hit needs a finished donor; tests use `--io-threads=1`.
- `DUPEREMOVE_NO_LAYOUT_COPY=1` is the kill switch. The test gate is byte-identical output against a run with it set (`test_layout_copy.py`), not a counter.
- /home, 15.3M files with one snapshot of it, cold first scan: 3.28M files copied, 935 -> 691 GB read; 1195 -> 571 s together with the clustered path hash and without the final VACUUM. Digests of 15.08M unchanged files equal those a build without the change had read.
