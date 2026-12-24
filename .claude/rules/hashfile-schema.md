---
paths:
  - "src/dbfile.h"
  - "src/dbfile_{schema,history,maint,report}.c"
  - "tests/integration/test_appid.py"
  - "tests/integration/test_hashfile_mode.py"
  - "tests/integration/test_hashfile_open.py"
  - "tests/integration/test_copies_gone.py"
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
  - our brand: ours; a scan rebuilds it on a failed `dbfile_check()` or on `hashfile_damage()` (below);
  - unbranded with `config` row `version_major`: duperemove/pre-brand oans, rebuilt by a scan, refused by a report;
  - unbranded, `config` with the CREATE text those versions used, other tables and indexes by their names only, and not one row (`is_stranded()`): what a first run of 1.16.1 or older left when it died before the brand; as the line above. One row, or one object of another name, makes it foreign. Text and names are frozen literals, not the live `CREATE_TABLE_*`: no later version leaves such a file, so a new or altered table does not go in.
  - anything else, including another brand: refused untouched, exit 1.
  - A lock is not an answer: set the busy timeout first; only `SQLITE_NOTADB` means foreign, other errors are reported as themselves.
- Creating, upgrading and rebuilding is one `begin immediate` transaction (`dbfile_prepare()`; only the journal mode and `chmod` are outside). Add no commit, and no step whose failure is ignored: the shipped version committed table by table, so a kill left a file every later run refused, and rebuilt by unlink and recursion, so a full disk ended in a stack overflow with the old file gone.
  - Only `dbfile_open_scan_handle()` (`OPEN_SCAN`, called once, in `oans.c`) may rebuild. `dbfile_open_handle()` (`OPEN_WRITE`: `-R`, `--prune-block-hashes`, the scan writer, the dedupe read handle, the search pool) refuses a file that needs it and does not look for damage: `-R` emptied such files, and the dedupe phase's handle could empty one in the middle of its run.
  - What the file is, is asked again after `begin immediate`; the first `dbfile_identify()` only keeps the WAL pragma off a file that is not ours. Deciding on the first answer let a second run drop the tables the first had just rebuilt. `test_dbfile_a_file_another_run_rebuilt_meanwhile_stays` puts the other process between the two without a thread: `sqlite3_auto_extension()` sets an authorizer on the open's own connection, which SQLite calls when it prepares the BEGIN.
  - A rebuild drops the tables in place (`drop_schema()`) and writes back the scan config (`read_scan_config()`/`write_scan_config()`) and a sound block size, unless `-b` was given (`options.blocksize_given`); a config that cannot be read fails the open. The file keeps its mode, as any with data does.
  - `dbfile_prepare()` answers -1 when it has said why, an SQLite code otherwise. A -1 from anything below it is printed by nobody, and through `perror_sqlite()` reads "unknown error": return the step's code.
  - `add_column()` ignores only `SQLITE_ERROR` ("duplicate column name").
  - Tests fail every step in turn through `sqlite3_set_authorizer()` (`deny_each_step()`, `test_dbfile.c`) and compare the database with what it was. Leave `SQLITE_FUNCTION` out: refused, it reads as a plain `SQLITE_ERROR`. `test_hashfile_open.py` does it with `RLIMIT_FSIZE` and SIGXFSZ ignored, which SQLite reports as a full disk.
- `hashfile_damage()` rebuilds on values no version wrote and the run could not work with: a block size outside `MIN_BLOCKSIZE`..`MAX_BLOCKSIZE` (range only: older versions took 5000), a generation outside 0..`DEDUPE_SEQ_MAX` (2^30 - 1: half of what the stored int holds, the rest is room for one run's generations; at `INT32_MAX` itself the next scan stored negative ones). A query that fails there fails the open; it is not "no damage". `get_config_ranged()` reads a number outside its key's type as the largest it holds, or its low 32 bits pass as sound. A report does not check: it uses neither. A checkpoint's state is checked where it is restored (`hash-resume.md`).
- A report writes nothing: no `PRAGMA journal_mode = WAL`, no `create_tables()`, only the three `count_*` statements `dbfile_get_stats()` uses (others may name columns old hashfiles lack; that broke `--json`). For old `run_history` (no table in v1.1.x, five columns short in v1.2-v1.6) it creates a `TEMP VIEW run_history` reading missing columns as 0.
- Bump `DB_FILE_MINOR` only for changes an old binary could misread, because `dbfile_check()` rebuilds on a differing `minor` (full re-scan). Never for additive changes (`CREATE TABLE IF NOT EXISTS`, optional `config` key; `create_tables()` runs every open) or removed keys (`autotune_io_threads`, left by `--autotune`).
- A from-scratch build sets `hashfile_rebuilt` -> `dbfile_maybe_vacuum()` forces one `VACUUM` (un-vacuumed is ~15-20% larger); incremental runs vacuum only at >=25% free.

# Which hashes a row has

- `files.flags` says which kinds the hashing run computed: `FILE_EXTENT_HASHES`, `FILE_BLOCK_HASHES`, and `FILE_HASH_KINDS_KNOWN` that the two are meaningful. A row lacking a kind the run needs (`hash_core_kinds()`) is rehashed (`row_is_current()`, `file_scan.c`) unless the file cannot be opened (then it keeps the hashes it has); one with more is left alone. Before, a partial run after an ordinary one or after `--prune-block-hashes` found nothing, exit 0.
- Never judge a current row by its `extents`/`blocks` rows: zeroes under `--skip-zeroes` (no block row), preallocated-only files (no extent row) and inlined files (neither) would be rehashed every run.
- The dedupe of a whole-file group deletes the extent rows of the members it moved and clears their `FILE_EXTENT_HASHES` in one transaction (`dbfile_remove_extent_hashes()`). Up to 1.16.1 the bit stayed, so a member whose copies went was current for ever without an extent row, and what its extents share was never found (#469).
  - Two members keep their rows, marked `FILE_EXTENTS_KEPT` (`& 2048`): the group's target, and the first member found on its storage already, unless a read-only subvolume holds it (`struct dedupe_keep`, `dedupe-pipeline.md`). Snapshots are scanned by default, so without this every file with a snapshot copy lost its rows, and the second run after the last snapshot went read the whole tree again.
  - A kept row is true: offset, length and digest are of the content, which the row's mtime and size vouch for as for any file; only the address goes stale, and the flush keeps rows only if they equal the file's extent map as the dedupe found it (`fiemap_layout_digest()`, `dbfile_rows_match_layout()`). That covers what no plan-side rule can: a killed run that moved the file and lost its rows' transaction, another program's dedupe, a row the block search zeroed. A stale address would have `plan_cull_by_poff()` drop a member for good.
  - At most two sets per group: a member other than the target keeps its rows only if no other one has kept its (`COPY_KEEPS_EXTENTS`), asked after the drops of the same flush. A new target (#272) loads all older members and moves them, which drops theirs. Without the check each day's writable snapshot added a set (`test_a_snapshot_each_day_and_then_none`).
  - Alone, such a file is not hashed: `rehash_lone_files()` gives it a generation of this run and clears the bit, so the next window matches its extents, also against files that were members beside it. Its rows are looked up first: an older binary deletes them and leaves the bits.
  - A moved member, and any member a hashfile of 1.16.1 or older has, is still hashed again once when it is left alone.
  - A row lacking only the extent bit (`row_was_deduped()`) stands during the walk; `rehash_lone_files()` (`file_scan.c`) decides after it. The walk matches such rows by digest in memory (`scan_seen_deduped()`); only a file it saw no copy of is looked up (`dbfile_may_have_copy()`: a copy outside this scan's roots counts), and one without a copy is hashed again. The bit then stays, so this happens once.
  - One lookup per file in `row_is_current()` instead: 0.30 -> 0.68 s for a warm rerun of `many` (250k files, 200k of them deduped). In memory: 27 interleaved rounds, fastest 0.291 -> 0.315 s, quartile 0.317 -> 0.330 s, user instructions +2.5%.
  - A copy deleted or rewritten before run N still has its old row while N walks (the prune and the csum workers come later), so run N+1 hashes the file left alone. Not worth a `stat()` per unseen copy in run N: rows of a root that is away stay too, and would have their copies hashed on every run.
  - A copy that is hashed again in this run counts as a copy (`stands` false), or a pair of which one file is touched daily had the other hashed daily. A replaced one (`rename()`) is a new inode the walk finds no row of, and after a snapshot refresh its new row has no digest yet: so any row of the size without a digest counts (`MAY_HAVE_COPY`), and the next run decides. A large file of the same size that changes before every run puts it off for good. `DUPEREMOVE_LISTING_REFRESH` forces the refresh (`test_a_copy_that_is_replaced_before_every_run`).
  - One that cannot be opened stays as it is without a line or a skip count: its row is up to date, and every run would say it again.
  - Not repaired: a row without `FILE_EXTENTS_KEPT` whose extent rows an older binary deletes on the same hashfile. That binary leaves the bits, so the row claims extent hashes it lacks; finding out needs a query per file on every run.
  - Pinned by `test_copies_gone.py`, `test_file_scan.c`, `test_scan_seen.c`.
- An older binary's row (no known bit) is asked for its rows once (`row_kinds()`, `dbfile_stored_hash_kinds()`), and the answer is stored. A member it deduped has no extent rows, so it counts as lacking them, and the check after the walk decides as for this version's rows: an upgrade hashes no file that has a copy. Do not count a member as having them, as the first version did: the answer is stored, and such a file never got them back once its copies went.
  - `rehash_lone_files()` calls `row_kinds()` again: the new bits are in the writer's batch, the listing's snapshot shows the old ones. A copy whose row was gone before the upgrade is so healed by the first run. `:memory:` handles see the batch (`read_uncommitted`), so the unit test for it uses a file.
  - What has no row to go by is hashed again once: zeroes stored under `--skip-zeroes` (partial runs), a preallocated-only file and what `only_whole_files` hashed (ordinary runs, if without a copy).
  - First warm run of `many` on a hashfile v1.16.1 deduped (250k files, 200k members; 9 interleaved rounds): median 6.14 s with the member check, 5.74 s without; no file hashed by either. Most of it is the one fiemap recheck: rows that need none take 1.23 and 0.89 s.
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
