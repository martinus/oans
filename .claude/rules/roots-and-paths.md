---
paths:
  - "src/scan_roots.{c,h}"
  - "src/fs_lock.{c,h}"
  - "tests/unit/test_fs_lock.c"
  - "src/util.c"
  - "src/oans.c"
  - "src/scan_config.c"
  - "src/hashfile_admin.c"
  - "src/cli.c"
  - "tests/integration/test_scan_scope.py"
---

# One run, one filesystem; paths as the walk spells them (#282)

- A root on another filesystem is an uncovered root: `other_fs()` (`fs_lock.c`) warns, `lock_root()` counts it in `fs_lock.roots_unusable`, so the run exits 2 like a missing root (it used to be dropped silently with exit 0, on every replay). So is a root that cannot be locked at all (no UUID, `seed_reject()`), beside one that can: `lock_root()` counts every refusal, in one place. A filesystem mounted below a root stays out with a `-v` message only: `fs_lock_same_fs()` (the walkers') never counts a root.
- The hashfile's UUID is pinned once, by `scan_files()` from the loaded config right after `filescan_init()`, so what it stores back after the scan is the stored UUID also when no root locked. A null one stored after a mistyped path let the next run take the hashfile to another filesystem (`test_a_run_that_used_no_root_keeps_the_stored_config`).
- Whether a path is a root or below it: `path_at_or_below()` (`src/util.c`).
- Any path compared with stored ones goes through `absolute_path()` (`src/util.c`): `realpath()`, else resolved directory plus last component (`-R` of a deleted file), else lexical. Otherwise a relative `--hashfile` exclude never matches, and the hashfile and its `-wal`/`-shm` get hashed.
- `-R` exits 1 when a path removed nothing: `dbfile_remove_file_checked()` answers 0 from `sqlite3_changes()`.
- `scan_rootset.roots` maps each root to what became of it. A root the options left out is recorded as rejected (the prune drops its rows); one that is gone or on another filesystem is not recorded (its rows stay). A root named twice is taken once, and the walk leaves an entry that is itself a root to that root's own walk (`scan_roots_admit()`), so no file is met twice.
- What the walk does with a path is asked in one place, `struct descent` (`scan_roots.c`): from the nearest root down, one directory at a time, excluded / symlink or no directory / skipped read-only subvolume / `-r` depth. `walk_would_reach()` (checkpoint seeding) and `stored_path_reach()` (the prune, a hard link's stored name) use it. A directory that cannot be stat'ed says nothing: seeding declines, the prune keeps the row to its own rule.
