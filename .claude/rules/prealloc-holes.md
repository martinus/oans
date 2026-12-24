---
paths:
  - "src/file_scan.c"
  - "src/hash_core.{c,h}"
  - "src/scan_hash.c"
  - "tests/unit/test_hash_core.c"
  - "scripts/mutate/bugs/hash_core.txt"
  - "src/csum.c"
  - "src/fiemap.c"
  - "src/file_flags.h"
  - "tests/integration/test_prealloc.py"
  - "tests/integration/test_hole_extent.py"
---

# Preallocated extents and holes (#273)

## Hashing core

- Digest rules live in `hash_core.c`, a pure core: no file, no database, no globals. Bytes come in through a `hash_source`; block batches, progress and the checkpoint/stop decision go out through a `hash_sink`; `scan_hash.c` is the I/O around it.
- Test a hashing rule in `test_hash_core.c` (synthetic fiemap, in-memory file, expected digests built by the test from the bytes and hole descriptors, never by the core) and add its bug to `bugs/hash_core.txt`.
- Holes skipped whole fold a 16-byte `(off, len)` descriptor into the file digest (#87); a trailing hole runs to an unaligned EOF (#152).
- A faked buffer is a whole number of hash blocks: `-b 96K` does not divide the 1 MiB buffer, and a block after a fake, hashed off the grid a plain read uses, matches nothing.
- `is_area_ignored()` may let `fill_buffer()` fake a 1 MiB buffer with zeroes only when no byte of the area is data (all hole or `FIEMAP_SKIP_FLAGS` extent); otherwise data before a `posix_fallocate` tail hashes as zeroes.
- An extent's digest excludes the hole before it. A partial-block hole is read as zeroes and `get_extent()` answers the next extent, whose row says `fe_logical`/`fe_length`; `process_extents()` steps over the gap.
- UNWRITTEN is zeroes only once flushed (XFS delalloc, writes into a fallocated range); `do_fiemap()` counts with `FIEMAP_FLAG_SYNC`. The harness's `syncfs()` before `dm()` hides this, so the test uses `settle=False` and `serial` (xfs flake of `test_a_crafted_name_...`).
- Compare against the digest of the same bytes written out (`test_prealloc.py`); "the digests differ" passes for garbage.

## Repairing old hashfiles

- Repair per row via `flags` bits, never a `DB_FILE_MINOR` bump or a global "done" key: unchanged files are never rehashed, and one hashfile covers trees scanned on different days. Set the bits on every file hashed or copied. Old binaries read only `& 1`/`& 2`; one that rewrites a row drops the bits (costs one more fiemap).
  - `FILE_UNWRITTEN_CHECKED` (`& 4`): an up-to-date row without it costs one fiemap; rehash if it has an `UNWRITTEN` extent, else just mark.
  - `FILE_EOF_EXTENT_CHECKED` (`& 8`), same fiemap (`scan_row_ok()`): the EOF extent runs past the size and is not always `FIEMAP_EXTENT_LAST`; `process_extents()` must allow the overshoot on any extent (`fallocate -n`). `FILE_SCAN_CHECKED` = both.
  - The hash kinds (`& 64` extents, `& 128` blocks, `& 256` known) are repaired the same way but judged by the stored rows, not a fiemap (`hashfile-schema.md`).
  - `FILE_HOLE_EXTENT_CHECKED` (`& 16`): rehash when a data extent follows a gap unaligned to the hash block, or a preallocated extent; deliberately wider than exact (`hash_core_hole_read_before()`).

## Checkpoints across versions

- Refuse an older binary's checkpoint after such a gap. `ext_loff >= loff` is refused from anyone; later damage (extent state, or rows `dbfile_remove_hashes_from()` keeps) is invisible.
- The checksum state magic tells the writer: `OANSCSM2` now, `OANSCSM1` before. `adopt_resume()` refuses version 1 when a data extent before its offset is one `hash_core_hole_read_before()` names. Decide at adoption; a re-save is version 2. Older binaries refuse version 2 and rehash.
- `DUPEREMOVE_OLD_HOLE_DIGESTS` restores old gap hashing and saves version 1 states; never fake one by rewriting the magic (that cannot yield a wrong digest). Pinned by `test_an_older_binarys_checkpoint_*`.
