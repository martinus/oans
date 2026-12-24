---
paths:
  - "src/scan_roots.{c,h}"
  - "src/file_scan.c"
  - "src/scan_hash.c"
  - "src/layout_copy.c"
  - "src/subvol_cache.{c,h}"
  - "src/btrfs-util.{c,h}"
  - "tests/integration/test_readonly_*.py"
---

# Read-only subvolumes are scanned by default (#182)

- The kernel deduplicates into a read-only btrfs subvolume; only a read-only mount is refused (`vfs_dedupe_file_range_one()` → `mnt_want_write_file()`, seen on 7.1.3). Never reintroduce "the kernel refuses read-only destinations": #156/#164 skipped snapshots under `-d` on that belief, #171/#172 made a read-only member the preferred source, #182 flipped the default.
- `--skip-readonly-subvols` (off; no longer tri-state or `-d`-derived) stays for cost: snapper/Timeshift snapshots share live extents (20 snapshots read ~20 TiB per TiB), while rsync-then-snapshot backups hold copies worth deduping.
- Accepted trade: a file deduped against a snapshot points at its extents, so deleting the snapshot frees less than its size.
- 1.7.x stored `opt_skip_readonly_subvols = -1` (old "auto"); `dbfile_load_scan_config()` (`dbfile_history.c`) coerces `< 0` to 0. Only an explicit `1` survives a replay.
- `check_root()` asks after `fs_lock_root()`: before the first root is locked nothing is known to be btrfs, and a file named as the first root was let in. It rejects only a file: a directory in a read-only subvolume is walked and the walk leaves out its own entries, since writable subvolumes may lie right below (`/home` under a read-only `/`); one deeper, below a directory of the read-only subvolume, is not reached. An unreadable entry is answered through its directory, if on the same device (`open_parent_on()`), or it was admitted and reported as an error.
