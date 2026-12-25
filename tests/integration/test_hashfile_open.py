"""Opening a hashfile that cannot be written, is damaged, or was left half
made by a run that died.

Everything the open does to the file is one transaction, so whatever stops it
leaves the file as it was. The unit suite fails every single step of it
(test_dbfile_a_creation_that_fails_anywhere_leaves_an_empty_file and its
neighbours); these run the binary against a file size limit, which SQLite
reports as it does a full disk, and against hashfiles damaged between runs.
"""

import os
import re
import resource
import signal
import sqlite3
import subprocess

import hashfile_fixtures as fx
from harness import (DUPEREMOVE, OANS_APP_ID, DuperemoveTest,
                     _settle_scratch, requires_reflink)


def limit_file_size(limit):
    """preexec_fn: no file past `limit` bytes, and an error rather than a
    signal for a write that would grow one."""
    def set_limit():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))
    return set_limit


class HashfileOpenTest(DuperemoveTest):
    def setUp(self):
        super().setUp()
        for i in range(8):
            self.mkrand(f"tree/f{i}", 65536)
        self.tree = os.path.realpath(self.path("tree"))
        _settle_scratch()

    def dm(self, *args, settle=False, **kwargs):
        """The tree is on disk since setUp(), and a syncfs() before each of
        these many runs takes minutes on a busy disk."""
        return super().dm(*args, settle=settle, **kwargs)

    def set_config(self, key, value):
        self.hf_exec("update config set keyval = ? where keyname = ?",
                     (value, key))

    # -- a full disk -----------------------------------------------------------

    def test_a_first_run_on_a_full_disk_fails_and_the_next_one_works(self):
        """It called itself until the stack ran out, aborted, or left a file
        every later run refused, depending on how much still fitted."""
        failed = 0
        # Not 0: valgrind, which CI runs this under, needs files of its own.
        for limit in range(4096, 200 * 1024, 12 * 1024):
            with self.subTest(limit=limit):
                self.drop_hashfile()
                self.dm("-r", self.tree, timeout=60,
                        preexec_fn=limit_file_size(limit))
                self.assertIn(self.rc, (0, 1), self.out)
                self.assertNotIn("Recreating", self.out)
                if self.rc:
                    failed += 1
                    self.assertIn("rror", self.out)
                self.scan(self.tree)
                self.assertDmOk("the run after it")
                self.assertNotIn("Recreating", self.out)
                self.assertEqual(8, self.hf_count("files"))
        self.assertGreater(failed, 4, "the limits reached no write")

    def test_a_rebuild_on_a_full_disk_keeps_the_old_file(self):
        self.scan(self.tree, "--min-filesize=4096")
        self.assertDmOk()
        self.hf_exec("pragma application_id = 0")    # to be rebuilt
        os.chmod(self.hf, 0o640)
        size = os.path.getsize(self.hf)
        for limit in (4096, 32 * 1024, 40 * 1024, 48 * 1024):
            with self.subTest(limit=limit):
                self.assertLess(limit, size, "the rebuild would fit")
                self.dm("-r", self.tree, timeout=60,
                        preexec_fn=limit_file_size(limit))
                self.assertEqual(1, self.rc, self.out)
                self.assertEqual(0, self.hf_scalar("pragma application_id"))
                self.assertEqual(8, self.hf_count("files"))
                self.assertEqual(4096, self.hf_config("opt_min_filesize"))
                self.assertEqual(0o640, os.stat(self.hf).st_mode & 0o777)
        self.dm()       # and the scheduled job goes on as before
        self.assertDmOk()
        self.assertIn("Recreating", self.out)
        self.assertEqual(4096, self.hf_config("opt_min_filesize"))

    # -- left by a first run that died -----------------------------------------

    def test_a_file_a_killed_first_run_left_is_rebuilt(self):
        """Up to 1.16.1 the tables were committed before the brand."""
        self.scan(self.tree)
        con = sqlite3.connect(self.hf)
        try:
            creates = [r[0] for r in con.execute(
                "select sql from sqlite_master where sql is not null and "
                "name not like 'idx_%digest%' order by rowid")]
        finally:
            con.close()
        self.assertGreater(len(creates), 8)
        for n in (1, 2, len(creates)):
            with self.subTest(objects=n):
                self.drop_hashfile()
                con = sqlite3.connect(self.hf)
                try:
                    con.executescript(";".join(creates[:n]))
                finally:
                    con.close()
                self.scan(self.tree)
                self.assertDmOk()
                self.assertIn("Recreating", self.out)
                self.assertEqual(8, self.hf_count("files"))
                self.assertEqual(OANS_APP_ID,
                                 self.hf_scalar("pragma application_id"))

    # -- a bare replay ---------------------------------------------------------

    def test_a_bare_replay_rebuilds_with_the_stored_configuration(self):
        """A hashfile of another format version is rebuilt. That emptied it
        and only then looked for the configuration to replay."""
        self.write("tree/small", b"x" * 5000)
        _settle_scratch()
        self.scan(self.tree, "-b", "8K", "--min-filesize=8192",
                  "--exclude", "f7")
        self.assertDmOk()
        self.assertEqual(7, self.hf_count("files"))
        self.set_config("version_minor", 2)
        self.dm()
        self.assertDmOk()
        self.assertIn("Recreating", self.out)
        self.assertEqual(1, self.hf_config("version_minor"))
        self.assertEqual(8192, self.hf_config("block_size"))
        self.assertEqual(7, self.hf_count("files"))
        self.assertEqual([(self.tree,)],
                         self.hf_query("select path from scan_roots"))

        self.dm()
        self.assertDmOk("the next one")
        self.assertNotIn("Recreating", self.out)
        self.assertEqual(7, self.hf_count("files"))

        self.set_config("version_minor", 2)
        self.dm("-b", "16K")
        self.assertDmOk("a rebuild with -b")
        self.assertEqual(16384, self.hf_config("block_size"))

    def test_two_runs_rebuild_an_old_file_once(self):
        """Both found it old, and the second to get the write lock dropped the
        rows of the first."""
        self.scan(self.tree)
        self.hf_exec("pragma application_id = 0")
        con = sqlite3.connect(self.hf, isolation_level=None)
        procs = []
        try:
            con.execute("begin immediate")
            for _ in range(2):
                procs.append(subprocess.Popen(
                    [DUPEREMOVE, "--io-threads=2", "--hashfile", self.hf, "-r",
                     self.tree],
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                    text=True))
            # Both have looked at the file, and wait to write it.
            blocked = self._wait_until_blocked_on(self.hf, *procs)
        finally:
            con.close()
        outs = [p.communicate(timeout=60)[0] for p in procs]
        self.assertTrue(blocked, outs)
        self.assertEqual([0, 0], [p.returncode for p in procs], outs)
        self.assertEqual(1, sum("Recreating" in out for out in outs), outs)
        self.assertEqual(8, self.hf_count("files"))

    def test_a_refused_bare_replay_leaves_the_file_alone(self):
        """duperemove stores no configuration, so there is nothing to replay
        and no reason to rebuild its file."""
        fx.write_tree(self.tree)
        _settle_scratch()
        reference = os.path.join(self.work, "reference.db")
        self.dm("-r", "--hashfile", reference, self.tree, hashfile=False)
        fx.materialise(fx.read_fixture("duperemove-0.15"), self.hf, self.tree,
                       reference)
        empty = os.path.join(self.work, "empty.db")
        self.write("empty.db", b"")
        for path in (self.hf, empty):
            with self.subTest(path=path):
                with open(path, "rb") as f:
                    before = f.read()
                self.dm("--hashfile", path, hashfile=False)
                self.assertEqual(1, self.rc, self.out)
                self.assertIn("no stored scan configuration", self.out)
                self.assertNotIn("Recreating", self.out)
                with open(path, "rb") as f:
                    self.assertEqual(before, f.read())

    # -- commands that are no scan ---------------------------------------------

    def test_only_a_scan_rebuilds(self):
        """-R and --prune-block-hashes emptied a file they were asked to take
        one path, or the block hashes, out of."""
        gone = os.path.join(self.tree, "f0")
        for sql, works in (
                ("update files set dedupe_seq = -1 where id = 3", True),
                ("update config set keyval = 0 "
                 "where keyname = 'block_size'", True),
                ("update config set keyval = 2 "
                 "where keyname = 'version_minor'", False),
                ("pragma application_id = 0", False)):
            with self.subTest(sql=sql):
                self.drop_hashfile()
                self.scan(self.tree, "--dedupe-options=partial")
                self.assertDmOk()
                extents = self.hf_count("extents")
                self.assertGreater(self.hf_count("blocks"), 0)
                self.hf_exec(sql)

                self.dm("--prune-block-hashes")
                self.assertEqual(0 if works else 1, self.rc, self.out)
                self.assertEqual(not works, self.hf_count("blocks") > 0)
                self.assertEqual(extents, self.hf_count("extents"))
                self.assertEqual(8, self.hf_count("files"))

                self.dm("-R", gone)
                self.assertEqual(0 if works else 1, self.rc, self.out)
                self.assertEqual(7 if works else 8, self.hf_count("files"))
                self.assertNotIn("Recreating", self.out)
                self.assertEqual(not works, "a scan rebuilds it" in self.out)

    # -- damaged values --------------------------------------------------------

    def test_damaged_values_are_rehashed(self):
        """A block size of 0 divided by zero; a generation past the 32nd bit
        was walked to a window at a time."""
        self.scan(self.tree)
        want = self.fingerprints()
        for sql in ("update config set keyval = 0 where keyname = 'block_size'",
                    "update config set keyval = 4294967296000 "
                    "where keyname = 'dedupe_sequence'",
                    "update files set dedupe_seq = 4000000000 where id = 3"):
            with self.subTest(sql=sql):
                self.hf_exec(sql)
                self.dm("-r", self.tree, timeout=60)
                self.assertDmOk()
                self.assertIn("The hashfile is damaged: ", self.out)
                self.assertEqual(want, self.fingerprints())
                self.dm("-r", self.tree)
                self.assertNotIn("damaged", self.out)

    def test_a_far_off_generation_takes_no_time(self):
        """The highest legal one: 2^30 generations, all but two empty."""
        self.scan(self.tree)
        self.hf_exec("update files set dedupe_seq = 1073741823 where id = 3")
        # -v: a -q run without -d or -v loads nothing.
        self.dm("-rv", self.tree, timeout=60)
        self.assertDmOk()
        self.assertNotIn("damaged", self.out)

    def test_a_watermark_at_the_top_is_rebuilt_before_the_scan(self):
        """It passed, the scan stored the next generation as a negative number,
        and the dedupe phase's own handle then took the file for damaged and
        emptied it under the run."""
        self.scan(self.tree)
        for top in (2147483647, 2147483646):
            with self.subTest(top=top):
                self.set_config("dedupe_sequence", top)
                self.mkrand("tree/new", 65536)
                _settle_scratch()
                self.dm("-rd", self.tree)
                self.assertDmOk()
                self.assertEqual(1, self.out.count("The hashfile is damaged"))
                self.assertEqual(9, self.hf_count("files"))
                self.assertEqual(0, self.hf_scalar(
                    "select count(*) from files where dedupe_seq < 1"))
                self.assertEqual(0, self.hf_scalar(
                    "select count(*) from files where digest is null"))


@requires_reflink
class DedupeWriteFailureTest(DuperemoveTest):
    """A write that fails in the dedupe phase: the run says so and exits 1,
    and the watermark stays, so the next run does those groups again."""

    def setUp(self):
        super().setUp()
        self.mkdup("tree/a", "tree/b", 131072)
        self.scan(self.path("tree"))
        self.assertDmOk()

    def watermark(self):
        return self.hf_config("dedupe_sequence")

    def check(self, trigger):
        before = self.watermark()
        self.hf_exec(f"create trigger full {trigger} begin "
                     "select raise(abort, 'disk full'); end")
        self.dedupe(self.path("tree"))
        self.assertEqual(1, self.rc, self.out)
        self.assertEqual(before, self.watermark())
        return before

    def check_next_run(self, before):
        self.hf_exec("drop trigger full")
        self.dedupe(self.path("tree"))
        self.assertDmOk("with room again")
        self.assertGreater(self.watermark(), before)
        self.assertShared(self.path("tree/a"), self.path("tree/b"))

    def test_a_groups_rows(self):
        before = self.check("before delete on extents")
        self.assertIn("a write to the hashfile failed while deduplicating",
                      self.out)
        self.assertTrue(re.search(r"Reclaimed .* across 1 group", self.out),
                        "what was deduplicated is still reported: " + self.out)
        self.check_next_run(before)

    def test_the_watermark(self):
        before = self.check("before insert on config when "
                            "new.keyname = 'dedupe_sequence' and "
                            "new.keyval > 0")
        self.assertIn("a write to the hashfile failed while deduplicating",
                      self.out)
        self.check_next_run(before)

    def test_the_files_to_try_again(self):
        """A copy that would not open, and no room to put it back above the
        watermark: the watermark stays below it instead."""
        if os.geteuid() == 0:
            self.skipTest("root opens a mode-000 file anyway")
        os.chmod(self.path("tree/b"), 0)
        before = self.check("before update of dedupe_seq on files")
        self.assertIn("a write to the hashfile failed while deduplicating",
                      self.out)
        os.chmod(self.path("tree/b"), 0o644)
        self.check_next_run(before)

    def test_the_files_with_holes(self):
        """Written after the last window: the groups are done, and the message
        does not promise that a run looks at them again."""
        data = os.urandom(131072)
        self.write("tree/dense", data + bytes(1 << 20) + data)
        self.head_and_tail("tree/sparse", data, data, hole=1 << 20)
        self.sync()
        self.hf_exec("create trigger full before update of flags on files "
                     "when new.flags & 1024 and not old.flags & 1024 begin "
                     "select raise(abort, 'disk full'); end")
        self.dedupe(self.path("tree"))
        self.assertEqual(1, self.rc, self.out)
        self.assertIn("which files have holes now", self.out)
        self.assertNotIn("the next run checks these files again", self.out)
        self.assertGreater(self.watermark(), 0)
        self.assertShared(self.path("tree/dense"), self.path("tree/sparse"))

    def test_the_run_history(self):
        """Not the dedupe phase's, but a failed write all the same."""
        self.hf_exec("create trigger full before insert on run_history begin "
                     "select raise(abort, 'disk full'); end")
        self.dedupe(self.path("tree"))
        self.assertEqual(1, self.rc, self.out)
        self.assertGreater(self.watermark(), 0)
