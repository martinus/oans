"""Hashfiles written by older binaries, met by this one.

Each fixture in fixtures/hashfile/ is the SQL dump of a hashfile a real old
oans (or upstream duperemove) wrote; hashfile_fixtures.py and
scripts/make-hashfile-fixture.py say how. The rules these tests hold the
current binary to are in .claude/rules/hashfile-schema.md:

- a report (--stats, --history, --json, -L) reads a branded file of any
  version and writes nothing, refuses an unbranded (duperemove, pre-brand
  oans) one, and refuses another program's - always leaving it byte for byte;
- a scan upgrades a branded file additively: every row stays, the schema
  becomes the golden one (tests/unit/golden/hashfile-schema.txt), and a second
  run changes nothing;
- a scan rebuilds an unbranded file from scratch and refuses a foreign one.

The unit test test_dbfile_the_format_matches_the_golden_file pins the format a
fresh file gets; these pin the way there from every older format.
"""

import hashlib
import json
import os
import re
import sqlite3
import unittest

import hashfile_fixtures as fx
from harness import DuperemoveTest, REPO_DIR

OANS_APP_ID = 0x6F616E73  # ascii "oans"


def file_flags():
    """The FILE_* bits of src/file_flags.h, FILE_SCAN_CHECKED being the OR of
    the flags its #define names."""
    with open(os.path.join(REPO_DIR, "src", "file_flags.h")) as f:
        text = f.read().replace("\\\n", " ")
    flags = {name: int(value, 0) for name, value in
             re.findall(r"#define\s+(FILE_\w+)\s+(0x[0-9a-fA-F]+|\d+)\s*$",
                        text, re.M)}
    expr = re.search(r"#define\s+FILE_SCAN_CHECKED\s+\(([^)]*)\)", text).group(1)
    flags["FILE_SCAN_CHECKED"] = 0
    for name in expr.split("|"):
        flags["FILE_SCAN_CHECKED"] |= flags[name.strip()]
    return flags


FLAGS = file_flags()
GOLDEN = os.path.join(REPO_DIR, "tests", "unit", "golden", "hashfile-schema.txt")
REPORTS = ("--stats", "--history", "--json", "-L")


def golden_schema():
    """The (type, name, tbl_name, sql) rows of the golden file's schema sections."""
    rows, section = [], None
    with open(GOLDEN, encoding="utf-8") as f:
        for line in f.read().splitlines():
            if line.startswith("["):
                section = line
            elif line and not line.startswith("#") and section.startswith("[schema"):
                typ, name, tbl, sql = line.split("\t")
                rows.append((typ, name, tbl, None if sql == "NULL" else sql))
    return sorted(rows)


def structure(con):
    """The schema as SQLite understands it, not as it was spelled.

    An upgraded file's tables were created by an older CREATE and grown by
    ALTER TABLE, so their stored SQL need not read like a fresh file's. Two
    files with the same columns, constraints, keys and indexes are the same
    format to every binary.
    """
    out = {}
    for typ, name, tbl in con.execute(
            "select type, name, tbl_name from sqlite_master "
            "where name not like 'sqlite_%' order by name"):
        if typ == "table":
            indexes = []
            for _seq, iname, unique, origin, partial in con.execute(
                    "select * from pragma_index_list(?)", (name,)):
                cols = tuple(r[0] for r in con.execute(
                    "select name from pragma_index_info(?) order by seqno",
                    (iname,)))
                # Constraint indexes are named by position; their columns
                # are what identify them.
                key = iname if origin == "c" else origin
                indexes.append((key, unique, partial, cols))
            out[(typ, name)] = (
                tuple(con.execute(
                    'select name, type, "notnull", dflt_value, pk '
                    "from pragma_table_info(?) order by cid", (name,))),
                tuple(con.execute(
                    'select "table", "from", "to", on_update, on_delete '
                    "from pragma_foreign_key_list(?) order by id, seq", (name,))),
                tuple(sorted(indexes)))
        else:
            out[(typ, name)] = tbl
    return out


def golden_structure():
    con = sqlite3.connect(":memory:")
    try:
        rows = golden_schema()
        for typ in ("table", "index"):
            for t, _name, _tbl, sql in rows:
                if t == typ and sql:
                    con.execute(sql)
        return structure(con)
    finally:
        con.close()


class CompatChecks:
    """What every fixture is put through. `kind` says what the rules expect:
    "upgrade" (branded, any version), "rebuild" (unbranded) or "refuse"
    (another program's brand)."""

    fixture = None
    kind = None

    def setUp(self):
        super().setUp()
        self.root = os.path.realpath(os.path.join(self.work, "tree"))
        fx.write_tree(self.root)
        # What the current binary makes of the same tree: the inodes, the
        # subvolume and the filesystem the fixture has to be patched to, and
        # the expected result of a rebuild.
        self.reference = os.path.join(self.work, "reference.db")
        self.dm("-r", "--hashfile", self.reference, self.root, hashfile=False)
        self.assertDmOk("reference scan")
        self.sql = fx.read_fixture(self.fixture)
        fx.materialise(self.sql, self.hf, self.root, self.reference)

    # -- reading the hashfile ------------------------------------------------

    def on_disk(self):
        """Digest and mtime of the hashfile and its WAL, or None if absent."""
        out = []
        for suffix in ("", "-wal"):
            path = self.hf + suffix
            if not os.path.exists(path):
                out.append((suffix, None))
                continue
            with open(path, "rb") as f:
                digest = hashlib.sha256(f.read()).hexdigest()
            out.append((suffix, digest, os.stat(path).st_mtime_ns))
        return out

    def rows(self, table, cols=None):
        """Every row of `table` in the columns it had in the fixture."""
        con = sqlite3.connect(self.hf)
        try:
            if not con.execute("select count(*) from sqlite_master where "
                               "type = 'table' and name = ?", (table,)).fetchone()[0]:
                return None
            cols = cols or [r[1] for r in con.execute(
                f"pragma table_info({table})")]
            return sorted(con.execute(
                f"select {', '.join(cols)} from {table}").fetchall(), key=repr), cols
        finally:
            con.close()

    def stores_scan_config(self):
        return bool(self.hf_query("select 1 from config "
                                  "where keyname = 'scan_config' and keyval = 1"))

    def read_write_run(self):
        """A rescan the way a user would run one: replay the stored config,
        or name the root when there is none. Without -q: a -q run without -d
        looks for no duplicates and so builds no search index, which the
        golden schema holds."""
        if self.kind == "upgrade" and self.stores_scan_config():
            return self.dm(quiet=False)
        return self.dm("-r", self.root, quiet=False)

    # -- reports ---------------------------------------------------------------

    def test_reports_write_nothing(self):
        for flag in REPORTS:
            with self.subTest(flag=flag):
                before = self.on_disk()
                con = sqlite3.connect(self.hf)
                try:
                    version = con.execute("pragma data_version").fetchone()[0]
                    out = self.dm(flag)
                    self.assertEqual(version, con.execute(
                        "pragma data_version").fetchone()[0],
                        f"{flag} committed to the hashfile")
                finally:
                    con.close()
                self.assertEqual(before, self.on_disk(),
                                 f"{flag} changed the hashfile on disk")
                self.check_report(flag, out)

    def check_report(self, flag, out):
        if self.kind == "rebuild":
            self.assertNotEqual(0, self.rc, out)
            self.assertIn("was written by duperemove or an older oans", out)
            return
        if self.kind == "refuse":
            self.assertNotEqual(0, self.rc, out)
            self.assertIn("belongs to another program", out)
            return
        self.assertEqual(0, self.rc, f"{flag}:\n{out}")
        runs = self.hf_scalar("select count(*) from sqlite_master "
                              "where name = 'run_history'")
        if runs:
            runs = self.hf_count("run_history")
        if flag == "--json":
            self.assertEqual(runs, json.loads(out)["runs"])
        if flag == "-L":
            for name in fx.TREE:
                self.assertIn(os.path.join(self.root, name), out)

    # -- a read-write run ------------------------------------------------------

    def test_a_scan_does_what_the_rules_say(self):
        getattr(self, "check_" + self.kind)()

    def check_refuse(self):
        before = self.on_disk()
        self.read_write_run()
        self.assertEqual(1, self.rc, self.out)
        self.assertIn("belongs to another program", self.out)
        self.assertEqual(before, self.on_disk(), "a foreign file was touched")

    def check_rebuild(self):
        self.read_write_run()
        self.assertDmOk()
        self.assertIn("Recreating", self.out)
        self.assertEqual(OANS_APP_ID, self.hf_scalar("pragma application_id"))
        self.assertEqual(golden_structure(), self.schema())
        # Rebuilt from nothing, so it holds what a fresh scan holds.
        self.assertEqual(self.fingerprints_of(self.reference), self.fingerprints())
        self.check_second_run_is_a_no_op()

    def check_upgrade(self):
        tables = ("files", "extents", "blocks", "config", "run_history",
                  "scan_roots", "scan_excludes", "scan_checkpoints")
        before = {t: self.rows(t) for t in tables}
        self.read_write_run()
        self.assertDmOk()
        self.assertNotIn("Recreating", self.out, "an oans hashfile was rebuilt")
        self.assertEqual(OANS_APP_ID, self.hf_scalar("pragma application_id"))

        for table, old in before.items():
            if old is None:
                continue
            rows, cols = old
            new, _ = self.rows(table, cols)
            if table == "config":
                # The run's own counter; every other key keeps its value.
                rows = [r for r in rows if r[0] != "dedupe_sequence"]
                new = [r for r in new if r[0] != "dedupe_sequence"]
                self.assertLessEqual(set(rows), set(new), "a config key changed")
            elif table == "run_history":
                self.assertEqual(rows, new[:len(rows)], "old runs changed")
                self.assertEqual(len(rows) + 1, len(new), "this run recorded")
            elif table == "files":
                # An older binary's row is rechecked once and then marked
                # (file_flags.h, prealloc-holes.md); nothing else changes.
                flags, fileid = cols.index("flags"), cols.index("id")
                rows = [r[:flags] + (r[flags] | self.marked(r[fileid]),)
                        + r[flags + 1:] for r in rows]
                self.assertEqual(rows, new, "files rows changed")
            else:
                self.assertEqual(rows, new, f"{table} rows changed")

        self.assertEqual(golden_structure(), self.schema())
        self.assertEqual(golden_schema(), sorted(self.hf_query(
            "select type, name, tbl_name, sql from sqlite_master")),
            "same structure, different spelling: does an ALTER TABLE in "
            "create_tables() word a column unlike its CREATE TABLE?")
        self.check_second_run_is_a_no_op()

    def marked(self, fileid):
        """The bits a run adds to an older binary's row: what it checked, and
        the hashes it found stored (every fixture's files have extents)."""
        blocks = self.hf_scalar(
            f"select exists (select 1 from blocks where fileid = {fileid})")
        return (FLAGS["FILE_SCAN_CHECKED"] | FLAGS["FILE_HASH_KINDS_KNOWN"] |
                FLAGS["FILE_EXTENT_HASHES"] |
                (FLAGS["FILE_BLOCK_HASHES"] if blocks else 0))

    def check_second_run_is_a_no_op(self):
        first = (self.fingerprints(), self.rows("files"), self.rows("extents"),
                 self.rows("blocks"))
        self.read_write_run()
        self.assertDmOk("second run")
        self.assertNoNewSharing()
        self.assertEqual(first, (self.fingerprints(), self.rows("files"),
                                 self.rows("extents"), self.rows("blocks")),
                         "the second run changed the hashfile")

    def schema(self):
        con = sqlite3.connect(self.hf)
        try:
            return structure(con)
        finally:
            con.close()

    def fingerprints_of(self, path):
        hf, self.hf = self.hf, path
        try:
            return self.fingerprints()
        finally:
            self.hf = hf


class UpgradeChecks(CompatChecks):
    kind = "upgrade"

    def test_a_changed_file_is_rehashed_and_the_rest_kept(self):
        """The one exception to "every row survives": a file that changed
        since the old binary hashed it. Same size, so only the mtime and the
        content tell."""
        unique = os.path.join(self.root, "unique")
        old = dict(self.hf_query("select filename, digest from files"))
        with open(unique, "r+b") as f:
            f.write(fx.content("changed", 4096))
        st = os.stat(unique)
        os.utime(unique, ns=(st.st_atime_ns, st.st_mtime_ns + 10**9))
        self.read_write_run()
        self.assertDmOk()
        new = dict(self.hf_query("select filename, digest from files"))
        self.assertEqual(set(old), set(new))
        self.assertNotEqual(old.pop(unique), new.pop(unique), "not rehashed")
        self.assertEqual(old, new, "an unchanged file's digest changed")


class Duperemove015Test(CompatChecks, DuperemoveTest):
    """Upstream duperemove's 4.1 format, unbranded: rebuilt, never read."""
    fixture = "duperemove-0.15"
    kind = "rebuild"


class Oans110Test(UpgradeChecks, DuperemoveTest):
    """The first branded format: no run_history, no stored scan config."""
    fixture = "oans-1.1.0"

    def test_a_dedupe_run_finishes_what_the_old_scan_left(self):
        """Its scan ran without -d, so the duplicate pair is hashed and still
        separate. A dedupe run takes the old rows as they are."""
        a, b = (os.path.join(self.root, n) for n in ("dup-a", "dup-b"))
        self.assertNotShared(a, b)
        self.dm("-rd", self.root)
        self.assertDmOk()
        self.assertNotIn("Recreating", self.out)
        self.assertShared(a, b)
        self.dm("-rd", self.root)
        self.assertDmOk("second run")
        self.assertNoNewSharing()


class Oans160Test(UpgradeChecks, DuperemoveTest):
    """run_history without the five skip/readonly columns of v1.7.0."""
    fixture = "oans-1.6.0"


class Oans190Test(UpgradeChecks, DuperemoveTest):
    """No scan_checkpoints, no files.nr_extents."""
    fixture = "oans-1.9.0"


class Oans1100Test(UpgradeChecks, DuperemoveTest):
    """scan_checkpoints, but no files.nr_extents."""
    fixture = "oans-1.10.0"


class ForeignBrandTest(CompatChecks, DuperemoveTest):
    """An oans-shaped file under another program's application_id."""
    fixture = "foreign-brand"
    kind = "refuse"


class FixtureFilesTest(unittest.TestCase):
    def test_every_fixture_says_where_it_came_from_and_is_tested(self):
        """A fixture's worth is its provenance: which binary wrote it, and
        how. And one no class loads tests nothing."""
        tested = {c.fixture for c in globals().values()
                  if isinstance(c, type) and issubclass(c, CompatChecks)
                  and c.fixture}
        self.assertEqual(sorted(tested), fx.fixture_names())
        for name in fx.fixture_names():
            with self.subTest(fixture=name):
                head = fx.header(fx.read_fixture(name))
                self.assertTrue(head.get("made_by"), "no made_by line")
                self.assertTrue(head.get("command"), "no command line")


class FreshScanTest(DuperemoveTest):
    def test_a_fresh_scan_writes_exactly_the_golden_schema(self):
        """The golden file is a unit test's dump of an open plus the search
        indexes; a real run must not add to it or spell it differently."""
        fx.write_tree(self.path("tree"))
        self.dm("-rd", self.path("tree"))
        self.assertDmOk()
        self.assertEqual(golden_schema(), sorted(self.hf_query(
            "select type, name, tbl_name, sql from sqlite_master")))
