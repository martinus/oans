---
paths:
  - "src/dbfile.h"
  - "src/dbfile_{schema,history,maint,report}.c"
  - "tests/integration/test_appid.py"
  - "tests/integration/test_hashfile_mode.py"
  - "tests/integration/test_hashfile_open.py"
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
  - unbranded, nothing but empty tables with oans's own CREATE text (`is_stranded()`): what a first run of 1.16.1 or older left when it died before the brand; as the line above. One row, or one foreign table, view, trigger or index, makes it foreign. `ALTER TABLE ADD COLUMN` writes the new column before the table constraints, not at the end, so an altered table is compared only up to there (`CREATE_FILES_HEAD`, `CREATE_RUN_HISTORY_V12`): give the next altered table such a macro.
  - anything else, including another brand: refused untouched, exit 1.
  - A lock is not an answer: set the busy timeout first; only `SQLITE_NOTADB` means foreign, other errors are reported as themselves.
- Creating, upgrading and rebuilding is one `begin immediate` transaction (`dbfile_prepare()`; only the journal mode and `chmod` are outside). Add no commit, and no step whose failure is ignored: the shipped version committed table by table, so a kill left a file every later run refused, and rebuilt by unlink and recursion, so a full disk ended in a stack overflow with the old file gone.
  - Only `dbfile_open_scan_handle()` (`OPEN_SCAN`, called once, in `oans.c`) may rebuild. `dbfile_open_handle()` (`OPEN_WRITE`: `-R`, `--prune-block-hashes`, the scan writer, the dedupe read handle, the search pool) refuses a file that needs it and does not look for damage: `-R` emptied such files, and the dedupe phase's handle could empty one in the middle of its run.
  - What the file is, is asked again after `begin immediate`; the first `dbfile_identify()` only keeps the WAL pragma off a file that is not ours. Deciding on the first answer let a second run drop the tables the first had just rebuilt. `test_dbfile_a_file_another_run_rebuilt_meanwhile_stays` puts the other process between the two without a thread: `sqlite3_auto_extension()` sets an authorizer on the open's own connection, which SQLite calls when it prepares the BEGIN.
  - A rebuild drops the tables in place (`drop_schema()`) and writes back the scan config (`read_scan_config()`/`write_scan_config()`) and a sound block size, unless `-b` was given (`options.blocksize_given`); a config that cannot be read fails the open. The file keeps its mode, as any with data does.
  - `dbfile_prepare()` answers -1 when it has said why, an SQLite code otherwise. A -1 from anything below it is printed by nobody, and through `perror_sqlite()` reads "unknown error": return the step's code.
  - `add_column()` ignores only `SQLITE_ERROR` ("duplicate column name").
  - Tests fail every step in turn through `sqlite3_set_authorizer()` (`deny_each_step()`, `test_dbfile.c`) and compare the database with what it was. Leave `SQLITE_FUNCTION` out: refused, it reads as a plain `SQLITE_ERROR`. `test_hashfile_open.py` does it with `RLIMIT_FSIZE` and SIGXFSZ ignored, which SQLite reports as a full disk.
- `hashfile_damage()` rebuilds on values no version wrote and the run could not work with: a block size outside `MIN_BLOCKSIZE`..`MAX_BLOCKSIZE` (range only: older versions took 5000), a generation outside 0..`DEDUPE_SEQ_MAX` (2^30 - 1: half of what the stored int holds, the rest is room for one run's generations; at `INT32_MAX` itself the next scan stored negative ones). A query that fails there fails the open; it is not "no damage". `get_config_uint()` reads a value that does not fit as `UINT_MAX`, or its low 32 bits pass as sound. A report does not check: it uses neither. A checkpoint's state is checked where it is restored (`hash-resume.md`).
- A report writes nothing: no `PRAGMA journal_mode = WAL`, no `create_tables()`, only the three `count_*` statements `dbfile_get_stats()` uses (others may name columns old hashfiles lack; that broke `--json`). For old `run_history` (no table in v1.1.x, five columns short in v1.2-v1.6) it creates a `TEMP VIEW run_history` reading missing columns as 0.
- Bump `DB_FILE_MINOR` only for changes an old binary could misread, because `dbfile_check()` rebuilds on a differing `minor` (full re-scan). Never for additive changes (`CREATE TABLE IF NOT EXISTS`, optional `config` key; `create_tables()` runs every open) or removed keys (`autotune_io_threads`, left by `--autotune`).
- A from-scratch build sets `hashfile_rebuilt` -> `dbfile_maybe_vacuum()` forces one `VACUUM` (un-vacuumed is ~15-20% larger); incremental runs vacuum only at >=25% free.

# The format is pinned

- `tests/unit/golden/hashfile-schema.txt` is the format: pragmas, `sqlite_master` and `config` keys of a fresh file, plus what the search indexes and a stored scan config add. `test_dbfile_the_format_matches_the_golden_file` diffs a fresh file against it, so a moved CREATE that changes one character fails. Regenerate with `OANS_UPDATE_GOLDEN=1 make test` only for a change you mean, after deciding the `DB_FILE_MINOR` question above; commit the golden file with the change.
  - The suite finds it at run time: `$OANS_UNIT_DIR` (`make test` sets it), else `tests/unit` beside the `./test` binary, which is where a mutation lane runs its own copy. Not a compile-time path: nothing rebuilt the objects when the tree moved, so a copied tree wrote the original's file.
- `test_hashfile_compat.py` meets real old hashfiles (`fixtures/hashfile/*.sql`, each header names the binary that wrote it): reports leave every one byte for byte, a scan upgrades a branded one to exactly the golden schema with every row kept, rebuilds duperemove's, refuses a foreign brand, and a second run changes nothing. Its rescans run without `-q`: a `-q` run without `-d` builds no search index (`dedupe-pipeline.md`), and the golden schema holds them. It sees what the golden file cannot: an `ALTER TABLE ... ADD COLUMN` worded unlike its `CREATE TABLE` gives an upgraded file a different column than a fresh one (tried: dropping one `NOT NULL` fails only the v1.6.0 fixture).
  - Boundaries, from the tags: brand and 5.0 from v1.1.0 (v1.0.0 is unbranded 4.2, upstream 4.1); `run_history`, `scan_roots`, `scan_excludes` from v1.2.0; the five skip/readonly `run_history` columns from v1.7.0; `scan_checkpoints` from v1.10.0; `files.nr_extents` from v1.10.1; `opt_max_filesize` from v1.11.0.
  - An upgraded row gains `FILE_SCAN_CHECKED` (`file_flags.h`) on its first run (one fiemap recheck); nothing else in it changes.
  - Add a fixture when the format changes: build the last release before the change from `git archive <tag>` outside the worktree, then run `scripts/make-hashfile-fixture.py --binary ... --name ... --made-by ...` on btrfs/XFS. Paths and the filesystem UUID are stored as `@ROOT@`/`@FS_UUID@`; `hashfile_fixtures.materialise()` patches inode, subvolume and path hash from a scan of the test's own tree.
