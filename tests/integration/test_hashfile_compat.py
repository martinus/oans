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
  run changes nothing. The file is a 5.1 one from then on, with a note that it
  keeps 5.0's path hashes. -R and --prune-block-hashes leave it a 5.0 one;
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
from harness import (DuperemoveTest, FILE_FLAGS, OANS_APP_ID, REPO_DIR,
                     fiemap_extents, requires_reflink)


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
        self.sql = fx.read_fixture(self.fixture)
        if fx.is_5_0(self.sql):
            empty = os.path.join(self.work, "empty")
            os.mkdir(empty)
            self.dm("-r", "--hashfile", self.reference, empty, hashfile=False)
            self.assertDmOk("creating a 5.0 reference")
            fx.make_5_0(self.reference)
        self.dm("-r", "--hashfile", self.reference, self.root, hashfile=False)
        self.assertDmOk("reference scan")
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
            self.assertEqual("5.0", json.loads(out)["format"])
        if flag == "--stats":
            self.assertRegex(out, r"format\s+5\.0  \(oans\)")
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
                # The run's own counter, and the version; every other key
                # keeps its value.
                rows = [r for r in rows if r[0] not in
                        ("dedupe_sequence", "version_minor")]
                new = [r for r in new if r[0] != "dedupe_sequence"]
                self.assertLessEqual(set(rows), set(new), "a config key changed")
                self.assertLessEqual({("version_major", 5), ("version_minor", 1),
                                      ("path_hash_type", "plain")}, set(new))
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
        self.assertEqual("5.1", json.loads(self.dm("--json"))["format"])
        self.assertRegex(self.dm("--stats"), r"format\s+5\.1  \(oans\)")

    def marked(self, fileid):
        """The bits a run adds to an older binary's row: what it checked, and
        the hashes it found stored. A pair its dedupe settled has none: that
        deleted their extents, and the row has to say so (#469)."""
        bits = FILE_FLAGS["FILE_SCAN_CHECKED"] | FILE_FLAGS["FILE_HASH_KINDS_KNOWN"]
        for table, kind in (("extents", "FILE_EXTENT_HASHES"),
                            ("blocks", "FILE_BLOCK_HASHES")):
            if self.hf_scalar(f"select exists (select 1 from {table} "
                              f"where fileid = {fileid})"):
                bits |= FILE_FLAGS[kind]
        return bits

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
        hashes = self.path_hashes()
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
        self.assertEqual(hashes, self.path_hashes(),
                         "the new row has another version's path hash")

    def path_hashes(self):
        return dict(self.hf_query("select filename, path_hash from files"))

    def test_a_file_replaced_by_another_inode_keeps_one_row(self):
        """The new row replaces the old one because their path hashes are equal:
        with another version's hash the path would have two."""
        unique = os.path.join(self.root, "unique")
        hashes = self.path_hashes()
        other = os.path.join(self.root, "other")
        with open(other, "wb") as f:
            f.write(os.urandom(24576))
        os.rename(other, unique)
        self.read_write_run()
        self.assertDmOk()
        self.assertEqual(len(fx.TREE), self.hf_count("files"))
        self.assertEqual(hashes, self.path_hashes())
        self.assertEqual(os.stat(unique).st_ino, self.hf_scalar(
            "select ino from files where filename like '%/unique'"))

    def test_a_row_is_removed_by_its_path(self):
        """Before a scan has upgraded the file, which -R does not, and after."""
        self.dm("-R", os.path.join(self.root, "unique"))
        self.assertDmOk()
        self.assertEqual(["dup-a", "dup-b"], sorted(
            os.path.basename(n) for n in self.path_hashes()))
        self.dm("--prune-block-hashes")
        self.assertDmOk()
        self.assertEqual(0, self.hf_config("version_minor"))
        self.assertEqual(0, self.hf_count(
            "config where keyname = 'path_hash_type'"))

        self.read_write_run()
        self.assertDmOk()
        self.assertEqual(1, self.hf_config("version_minor"))
        for name in ("unique", "dup-a"):
            self.dm("-R", os.path.join(self.root, name))
            self.assertDmOk()
        self.assertEqual(["dup-b"], [
            os.path.basename(n) for n in self.path_hashes()])
        self.assertEqual("plain", self.hf_config("path_hash_type"))


class DedupedPairChecks(UpgradeChecks):
    """The old binary deduped dup-a and dup-b, and deleted their extents."""

    @requires_reflink
    def test_a_file_whose_copy_went_is_deduped_by_its_extent(self):
        """#469: nothing found out that dup-b lacks its extent hashes. The
        first run still meets dup-a's row and then prunes it, the second hashes
        dup-b."""
        a, b = (os.path.join(self.root, n) for n in ("dup-a", "dup-b"))
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from extents where fileid in (select id from "
            "files where filename like '%/dup-_')"), "setup: not deduped")
        if len(fiemap_extents(a)) + len(fiemap_extents(b)) != 2:
            self.skipTest("free space too fragmented for a file in one extent")
        ids = dict(self.hf_query("select filename, id from files"))
        self.dm("-rd", self.root)
        self.assertDmOk()
        self.assertEqual(ids, dict(self.hf_query("select filename, id from files")),
                         "an upgrade hashed a file that has its copy")

        os.unlink(a)
        c = self.head_and_tail(os.path.join(self.root, "c"), os.urandom(131072),
                               fx.content(*fx.TREE["dup-b"]), hole=131072)
        self.sync()
        self.dm("-rd", self.root)
        self.assertDmOk()
        self.assertNotShared(b, c)
        self.dm("-rd", self.root)
        self.assertDmOk()
        self.assertShared(b, c)
        ids = dict(self.hf_query("select filename, id from files"))
        self.dm("-rd", self.root)
        self.assertReclaimedNothing()
        self.assertEqual(ids, dict(self.hf_query("select filename, id from files")),
                         "hashed on every run")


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


class Oans160Test(DedupedPairChecks, DuperemoveTest):
    """run_history without the five skip/readonly columns of v1.7.0."""
    fixture = "oans-1.6.0"


class Oans190Test(DedupedPairChecks, DuperemoveTest):
    """No scan_checkpoints, no files.nr_extents."""
    fixture = "oans-1.9.0"


class Oans1100Test(DedupedPairChecks, DuperemoveTest):
    """scan_checkpoints, but no files.nr_extents."""
    fixture = "oans-1.10.0"


class Oans1161Test(DedupedPairChecks, DuperemoveTest):
    """files.nr_extents. The last format before 5.1: only the path hash and the
    version tell its files table from a new one's."""
    fixture = "oans-1.16.1"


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
