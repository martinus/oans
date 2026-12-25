---
paths:
  - "src/file_scan.c"
  - "src/scan_roots.{c,h}"
  - "src/scan_hash.c"
  - "src/hash_core.{c,h}"
  - "src/csum.{c,h}"
  - "tests/integration/test_hash_resume.py"
  - "tests/integration/test_interrupt_resume.py"
---

# Checkpoints (#159)

- `csum_whole_file()` (`scan_hash.c`) checkpoints every `CHECKPOINT_INTERVAL_BYTES` (1 GiB); the next run resumes there.
- The file digest must not change meaning. A hash of extent digests (#158) was rejected: it makes fragmentation part of file identity. The running xxhash state is snapshotted instead (`running_checksum_save`/`_restore`; `csum.c` is the only file that knows xxhash).
  - The blob is `XXH3_state_t` copied verbatim (as `XXH3_copyState`), valid within one build only: it carries magic + `XXH_versionNumber()` + `sizeof(state)`, and restore refuses anything it cannot vouch for (an upgrade means a rehash, never a wrong digest). `state_is_sound()` checks every field but the hashed bytes against a fresh state: XXH3 checks none, and a damaged `bufferedSize` crashed every run. A flipped bit in the bytes passes, and costs a missed duplicate. Re-point `extSecret` at this process's static secret on restore.
  - Keep the memset in `running_checksum_init()`: a reset leaves padding and the buffer tail undefined (or, in a reused state, the last file's bytes), and they get written to the hashfile (`test_a_reused_running_checksum_saves_what_a_fresh_one_does`).
  - The states are plain structs (`RUNNING_CSUM_BYTES`, 64-byte aligned; `csum.c` checks both against `XXH3_state_t` at compile time): the core holds its file and extent state in `struct hash_core` and inits them per use (#413). Only a restored checkpoint is heap-allocated, and `hash_core_resume()` copies it in and frees it.
- A checkpoint carries the in-flight extent digest plus `ext_loff`/`ext_len`, because btrfs reports a contiguous file as one fiemap extent however large, so boundary-only checkpoints never fired. A resume that does not find that extent where it was left discards the checkpoint; this also catches a rewritten layout (a defrag need not move mtime or size).
- A checkpoint is trusted on mtime + size: a `chattr +C` file modified in place with its timestamp restored resumes into a digest of bytes that never existed. The incremental path shares the blind spot; `FIDEDUPERANGE` byte-verifies. Do not fix this in the resume path alone; a stronger identity (`STATX_CHANGE_COOKIE`/`i_version`) is repo-wide or nothing. The extent check catches it on CoW btrfs only incidentally (not on nodatacow, nor at an extent boundary).
- Each checkpoint sets (not adds) the row's hash-kind flags (`hashfile-schema.md`) to what its run computes, and `__scan_file()` resumes only one whose row has `FILE_HASH_KINDS_KNOWN` and every kind this run needs, or the head keeps no block hashes. A run needing less resumes, claims only its own kinds, and drops the head's rows of the others (`scan_hash_resume()`): `fresh-sweep.py` found extent rows no row claimed, in 1 of 4,000 trees. The flags change in the same unit (`resume_work()`), not at the next checkpoint: a queued file never reaches one when the run is interrupted, and the next run then resumed on a claim whose rows were gone, for good (`test_a_resume_that_is_interrupted_too_claims_no_dropped_hashes`).
- An older binary's checkpoint therefore starts over, once, after an upgrade (a deliberate cost: one interrupted big file). Its stored rows cannot tell what it hashed, since a file in one extent has no extent row before its end.
- Stamp the checkpoint with the mtime read at listing time, not checkpoint time, or a file modified during run 1's hashing looks consistent to run 2.
- A row (mtime, size) is written before hashing; only the digest says it was hashed. `SELECT_FILE_CHANGES` selects `digest is not null` and the up-to-date shortcut requires it. `dbfile_prune_unscanned_files()` deletes digest-less rows at startup but spares rows with a checkpoint.
- A resumed file keeps its row but gets this run's `dedupe_seq` (`dbfile_update_dedupe_seq`). Never re-run the upsert: `INSERT OR REPLACE` cascades away checkpoint and hashes. The old generation would leave it at or below the watermark, never deduped. Pinned by `test_a_resumed_file_is_deduped_by_the_run_that_finishes_it`.
- A file that may checkpoint (`filesize >= checkpoint_interval`) or resumes goes alone (`file_goes_alone()`, `scan_hash.c`): its worker writes the small files it holds before hashing it and its final unit right after, so an interval checkpoint's commit never overtakes files finished before it, also with `DUPEREMOVE_CHECKPOINT_BYTES` below `HASH_BATCH_BYTES`. The off-interval checkpoint on a stop (`job_pass()`) can be any file's and may commit while its worker still holds finished files; the stop's `end` flush writes them right after, so only a `SIGKILL` in between loses them, and the next run hashes them again.
- A region's hashes and its checkpoint land in one transaction, force-committed (a `.commit` unit, not the 10 s batch cadence). Extent rows are written only by a checkpoint, so none exist past one; block rows flush on their own cadence (#161), hence `dbfile_remove_hashes_from()` on resume.
- Staged rows count as stored only once `scanw_unit()` returned 0 (`write_checkpoint()`), never within the unit's work: a failed checkpoint rolls its rows back while the scan goes on, and rows unstaged there were missing from a file marked as hashed. Pinned by `test_a_failed_checkpoint_keeps_its_rows_staged`.

# Seeding checkpointed files

`scan_roots_seed_checkpointed()` (`scan_roots.c`, from `filescan_walk_run()`) hands checkpointed files to the pool before the walk (resume in 0.02 s instead of 0.73 s on 120k files). Each constraint has a test:

- Only under this run's roots and only if `scan_roots_admit()` accepts it, because one hashfile may cover several trees.
- Only if the walk would reach it (#281): `walk_would_reach()` follows the walk's way down from the nearest root (`struct descent`, `roots-and-paths.md`) and asks `fs_lock_same_fs()` for each directory. A bare prefix match seeded files under `--exclude`d directories, without `-r`, or behind a symlink.
- `adopt_resume()` (`scan_hash.c`) refuses a checkpoint without extent state past the start of a data extent (#281): an `only_whole_files` checkpoint resumed by a default run stored a partial extent digest. The row's kinds refuse it first; the check stays for a checkpoint an older binary carried on, which leaves the flags as they were (`test_a_resume_needs_the_extents_before_it`).
- Mark it seen (`scan_seen_mark_inode` + `scan_seen_mark_file`, done by `__scan_file()`) or two workers hash it. Pinned via `run_history.files_scanned` (2 instead of 1).
- Seed after the roots, before the walkers and the consume loop. `scan_file()` (`scan_roots_add()`) seeds every root first, and `check_root()` locks the filesystem there, so `walk_would_reach()`'s `fs_lock_same_fs()` has a lock to check against (it aborts on none). Queued then, they precede everything the walkers find (only regular-file roots come earlier). The walkers start next and open no hashfile connection: they never read it.
- Open no handle while a write transaction is held: `dbfile_open_handle()` (`begin immediate`) then cannot get the write lock and fails after the busy timeout.

# Interrupts and hooks

- Kills more often than `COMMIT_INTERVAL_SEC` (10 s) loop forever at zero progress: nothing is durable before the batched writer commits (a checkpoint force-commits the shared batch). SIGINT/SIGTERM flush the open batch (#201, `interrupt.md`); only `SIGKILL` discards it.
- Hooks: `DUPEREMOVE_CHECKPOINT_BYTES` lowers the interval; `DUPEREMOVE_CHECKPOINT_STOP=N` abandons a file after N checkpoints (deterministic, no signal race).
- `tests/integration/test_hash_resume.py` asserts that digests, extent and block hashes after dozens of interruptions are identical to one straight-through scan, because nothing downstream can tell a wrong digest from a file without duplicates.
