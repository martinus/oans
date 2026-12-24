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
- Test a hashing rule in `test_hash_core.c` (synthetic fiemap, in-memory file, expected digests built by the test from the bytes, never by the core) and add its bug to `bugs/hash_core.txt`. `test_hash_core_digests_do_not_depend_on_the_layout` draws random layouts.
- The file digest is of the bytes, however they are stored: written zeroes, a hole and a preallocated extent give one digest. A run of whole hash blocks without data (holes and `UNWRITTEN` extents, any mix: `zero_run_at()`) is never read; its zeroes are hashed from memory (`hash_zero_run()`, 18-20 GiB/s on a 7950X).
  - Before `FILE_ZERO_RUN_CHECKED` a hole went in as a 16-byte `(off, len)` descriptor (#87), so a sparse file never matched its dense or preallocated copy.
  - A file with more than `HASH_ZERO_MAX` (16 GiB) bytes without data still gets a descriptor per run, or `truncate -s 1T` costs a minute of CPU: there a hole and a preallocated extent match each other, but not written zeroes. Counted per file from the map (`too_many_zeroes()`), before the first byte: a limit per run is no limit on a disk image, and a count kept while hashing would not survive a resume. Stored digests depend on the limit; changing it needs a new recheck bit.
  - Long runs are hashed in steps of `ZERO_STEP`, with `hash_sink.pass` between them (interrupt, checkpoint).
  - A run starts only on the block grid. A read ends off it when `-b` does not divide `READ_BUF_LEN` (`-b 96K`); a descriptor there held an offset that depended on the extents before it.
- A run ends on the hash-block grid or at EOF. Past EOF (an extent `fallocate -n` left there) or floored before an unaligned one (#152), the file is skipped as changed on every run; off the grid (`-b 96K` does not divide the 1 MiB buffer), the blocks after it match nothing.
- `process_blocks()` must consume something whenever the read is capped, or the core loops for ever. A checkpoint of a run without block digests can lie within a block (`-b 96K`): one with them skips the rest of that block.
- An inline extent is data although it is in `FIEMAP_SKIP_FLAGS`; that set means "nothing to dedupe here". Taken for zeroes, small files grown by `truncate()` to 1 MiB and more got one digest whatever they held.
- `is_area_ignored()` only decides which blocks get no block digest; it must hold for the whole block (#273), or data beside a preallocated extent loses its row.
- An extent's digest excludes the hole before it. A partial-block hole is read as zeroes and `get_extent()` answers the next extent, whose row says `fe_logical`/`fe_length`; `process_extents()` steps over the gap.
- UNWRITTEN is zeroes only once flushed (XFS delalloc, writes into a fallocated range); `do_fiemap()` counts with `FIEMAP_FLAG_SYNC`. The harness's `syncfs()` before `dm()` hides this, so the test uses `settle=False` and `serial` (xfs flake of `test_a_crafted_name_...`).
- Compare against the digest of the same bytes written out (`test_prealloc.py`); "the digests differ" passes for garbage.

## Repairing old hashfiles

- Repair per row via `flags` bits, never a `DB_FILE_MINOR` bump or a global "done" key: unchanged files are never rehashed, and one hashfile covers trees scanned on different days. Set the bits on every file hashed or copied. Old binaries read only `& 1`/`& 2`; one that rewrites a row drops the bits (costs one more fiemap).
  - `FILE_UNWRITTEN_CHECKED` (`& 4`): an up-to-date row without it costs one fiemap; rehash if it has an `UNWRITTEN` extent, else just mark.
  - `FILE_EOF_EXTENT_CHECKED` (`& 8`), same fiemap (`scan_row_ok()`): the EOF extent runs past the size and is not always `FIEMAP_EXTENT_LAST`; `process_extents()` must allow the overshoot on any extent (`fallocate -n`). `FILE_SCAN_CHECKED` = every bit.
  - `FILE_HOLE_EXTENT_CHECKED` (`& 16`): rehash when a data extent follows a gap unaligned to the hash block, or a preallocated extent; deliberately wider than exact (`hole_read_before()`).
  - `FILE_ZERO_RUN_CHECKED` (`& 512`): rehash when a run has a hole; in a file past `HASH_ZERO_MAX`, where a hole alone changed nothing, when a run has a preallocated extent or `-b` does not divide `READ_BUF_LEN`; in any file when an inline extent ends before EOF (`hash_core_zero_runs_changed()`); preallocated-only and dense files keep their digests.
  - `FILE_HAS_HOLE` (`& 1024`) is no recheck bit: it says the file is sparse, for the target election (`dedupe-seq.md`).

## Checkpoints across versions

- Refuse an older binary's checkpoint after such a gap. `ext_loff >= loff` is refused from anyone; later damage (extent state, or rows `dbfile_remove_hashes_from()` keeps) is invisible.
- The checksum state magic tells the writer: `OANSCSM1`, `OANSCSM2`, and `OANSCSM4` for version 3 (a "3" is one flipped bit from the other two, and a damaged header must not read as another version). `adopt_resume()` refuses version 1 when a data extent before its offset is one `hash_core_extent_digests_changed()` names, and versions 1 and 2 when `hash_core_zero_runs_changed()` says so up to the offset. Decide at adoption; a re-save has the current version. Older binaries refuse a newer version and rehash.
- `DUPEREMOVE_OLD_HOLE_DIGESTS=1` or `=2` hashes as the binaries that saved that version and saves their states (`running_checksum_old_version()`); never fake one by rewriting the magic (that cannot yield a wrong digest). Pinned by `test_an_older_binarys_checkpoint_*`.
