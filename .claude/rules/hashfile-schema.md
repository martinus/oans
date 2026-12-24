---
paths:
  - "src/dbfile.h"
  - "src/dbfile_{schema,history,maint,report}.c"
  - "tests/integration/test_appid.py"
  - "tests/integration/test_hashfile_mode.py"
  - "tests/integration/test_readonly_reports.py"
  - "tests/integration/test_hashfile_compat.py"
  - "tests/integration/hashfile_fixtures.py"
  - "tests/integration/fixtures/hashfile/**"
  - "tests/unit/golden/**"
  - "scripts/make-hashfile-fixture.py"
---

# Identity and version

- `docs/architecture.md` ("The hashfile") describes the tables, generations and format stability for contributors: update it in the same PR when they change.
- Version is `DB_FILE_MAJOR`.`DB_FILE_MINOR` in `dbfile.h` (5.0); every hashfile gets `PRAGMA application_id = OANS_APP_ID` ("oans").
- `dbfile_identify()` runs before anything writes (#275), because every open step writes and a mistyped `--hashfile` may name another program's database:
  - empty (no schema, application_id 0): new, branded;
  - our brand: ours; a failed `dbfile_check()` recreates it;
  - unbranded with `config` row `version_major`: duperemove/pre-brand oans, rebuilt by a scan, refused by a report;
  - anything else, including another brand: refused untouched, exit 1.
  - A lock is not an answer: set the busy timeout first; only `SQLITE_NOTADB` means foreign, other errors are reported as themselves.
- A report writes nothing: no `PRAGMA journal_mode = WAL`, no `create_tables()`, only the three `count_*` statements `dbfile_get_stats()` uses (others may name columns old hashfiles lack; that broke `--json`). For old `run_history` (no table in v1.1.x, five columns short in v1.2-v1.6) it creates a `TEMP VIEW run_history` reading missing columns as 0.
- Bump `DB_FILE_MINOR` only for changes an old binary could misread, because `dbfile_check()` rebuilds on a differing `minor` (full re-scan). Never for additive changes (`CREATE TABLE IF NOT EXISTS`, optional `config` key; `create_tables()` runs every open) or removed keys (`autotune_io_threads`, left by `--autotune`).
- A from-scratch build sets `hashfile_rebuilt` -> `dbfile_maybe_vacuum()` forces one `VACUUM` (un-vacuumed is ~15-20% larger); incremental runs vacuum only at >=25% free.

# Which hashes a row has

- `files.flags` says which kinds the hashing run computed: `FILE_EXTENT_HASHES`, `FILE_BLOCK_HASHES`, and `FILE_HASH_KINDS_KNOWN` that the two are meaningful. A row lacking a kind the run needs (`scan_hash_kinds()`) is rehashed (`row_is_current()`, `file_scan.c`) unless the file cannot be opened (then it keeps the hashes it has); one with more is left alone. Before, a partial run after an ordinary one or after `--prune-block-hashes` found nothing, exit 0.
- Never judge a current row by its `extents`/`blocks` rows: zeroes under `--skip-zeroes` and inlined files have none, and whole-file dedupe deletes its members' extent rows; such files would be rehashed every run.
- An older binary's row (no known bit) is asked for its rows once (`row_kinds()`, `dbfile_stored_hash_kinds()`), and the answer is stored. A whole-file member counts as having its extents, or an upgrade rehashes every duplicate; that also covers members hashed by an old `only_whole_files` run, which nothing tells apart.
- Whatever deletes hash rows of a kind for good clears its bit in the same transaction (`dbfile_drop_block_hashes()`, also when `blocks` is empty already: an older binary may have emptied it).
- A new `--dedupe-options` value that stores less needs a bit here. `--skip-zeroes` has none: toggling it does not rehash.
- Pinned by `test_hash_kinds.py`, `test_file_scan.c`, `test_dbfile.c`.

# The format is pinned

- `tests/unit/golden/hashfile-schema.txt` is the format: pragmas, `sqlite_master` and `config` keys of a fresh file, plus what the search indexes and a stored scan config add. `test_dbfile_the_format_matches_the_golden_file` diffs a fresh file against it, so a moved CREATE that changes one character fails. Regenerate with `OANS_UPDATE_GOLDEN=1 make test` only for a change you mean, after deciding the `DB_FILE_MINOR` question above; commit the golden file with the change.
  - The suite finds it at run time: `$OANS_UNIT_DIR` (`make test` sets it), else `tests/unit` beside the `./test` binary, which is where a mutation lane runs its own copy. Not a compile-time path: nothing rebuilt the objects when the tree moved, so a copied tree wrote the original's file.
- `test_hashfile_compat.py` meets real old hashfiles (`fixtures/hashfile/*.sql`, each header names the binary that wrote it): reports leave every one byte for byte, a scan upgrades a branded one to exactly the golden schema with every row kept, rebuilds duperemove's, refuses a foreign brand, and a second run changes nothing. Its rescans run without `-q`: a `-q` run without `-d` builds no search index (`dedupe-pipeline.md`), and the golden schema holds them. It sees what the golden file cannot: an `ALTER TABLE ... ADD COLUMN` worded unlike its `CREATE TABLE` gives an upgraded file a different column than a fresh one (tried: dropping one `NOT NULL` fails only the v1.6.0 fixture).
  - Boundaries, from the tags: brand and 5.0 from v1.1.0 (v1.0.0 is unbranded 4.2, upstream 4.1); `run_history`, `scan_roots`, `scan_excludes` from v1.2.0; the five skip/readonly `run_history` columns from v1.7.0; `scan_checkpoints` from v1.10.0; `files.nr_extents` from v1.10.1; `opt_max_filesize` from v1.11.0.
  - An upgraded row gains `FILE_SCAN_CHECKED` (`file_flags.h`) on its first run (one fiemap recheck) and the hash-kind bits its stored rows show; nothing else in it changes.
  - Add a fixture when the format changes: build the last release before the change from `git archive <tag>` outside the worktree, then run `scripts/make-hashfile-fixture.py --binary ... --name ... --made-by ...` on btrfs/XFS. Paths and the filesystem UUID are stored as `@ROOT@`/`@FS_UUID@`; `hashfile_fixtures.materialise()` patches inode, subvolume and path hash from a scan of the test's own tree.
