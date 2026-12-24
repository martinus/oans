"""Rows of files a later run leaves out leave the hashfile.

A row stayed as long as its path existed, whatever this run's options said, and
the dedupe phase works from rows: a file excluded, over --max-filesize or in a
skipped snapshot was deduped all the same, and one emptied or replaced by a FIFO
since kept its old digest in every group. Rows the run was not asked about - of
another tree, or below a directory it did not descend into - stay.
"""

import os

from harness import (DuperemoveTest, requires_btrfs, requires_reflink,
                     summary_rows)


class LeftOutRowsTest(DuperemoveTest):
    def stored(self):
        """The stored paths, relative to the work directory."""
        return sorted(os.path.relpath(r[0], self.work)
                      for r in self.hf_query("select filename from files"))

    def seed(self, *names):
        for name in names:
            self.mkrand(name, 20000)
        self.scan(self.work)
        self.assertDmOk()
        self.assertEqual(sorted(names), self.stored())

    def test_an_excluded_file_and_directory(self):
        self.seed("t/a", "t/b.iso", "t/cache/x", "t/d/cache/e/y", "t/d/z")
        self.dm("-r", self.path("t"), "--exclude=*.iso", "--exclude=cache/",
                quiet=False)
        self.assertDmOk()
        self.assertEqual(["t/a", "t/d/z"], self.stored())
        self.assertIn("Dropped 3 files from the hashfile that this scan "
                      "leaves out", self.out)
        self.assertNotIn("Pruned", self.out)

    def test_the_size_limits(self):
        self.write("t/small", b"x" * 100)
        self.mkrand("t/big", 100000)
        self.mkrand("t/mid", 20000)
        self.scan(self.path("t"))
        self.scan(self.path("t"), "--min-filesize=1K", "--max-filesize=50K")
        self.assertDmOk()
        self.assertEqual(["t/mid"], self.stored())

    def test_a_left_out_root(self):
        """The root itself: a file over the limit, an excluded directory."""
        self.seed("t/a", "u/b", "u/d/c")
        self.scan(self.path("t/a"), "--max-filesize=1K")
        self.assertDmOk()
        self.assertEqual(["u/b", "u/d/c"], self.stored())
        self.dm(self.path("u"), "--exclude=u")
        self.assertDmOk()
        self.assertEqual(["u/d/c"], self.stored(), "without -r")

    def test_what_is_no_regular_file_any_more(self):
        self.seed("t/dir", "t/empty", "t/fifo", "t/link", "t/target")
        for name in ("dir", "fifo", "link"):
            os.unlink(self.path("t", name))
        os.mkdir(self.path("t/dir"))
        os.mkfifo(self.path("t/fifo"))
        os.symlink("target", self.path("t/link"))
        os.truncate(self.path("t/empty"), 0)
        self.scan(self.path("t"))
        self.assertDmOk()
        self.assertEqual(["t/target"], self.stored())

    def test_below_a_directory_that_is_a_symlink_now(self):
        """The walk does not follow it, so the file is outside the tree, though
        its old path still leads there."""
        self.seed("t/a", "t/d/b", "t/d/e/c")
        os.rename(self.path("t/d"), self.path("moved"))
        os.symlink(self.path("moved"), self.path("t/d"))
        self.scan(self.path("t"))
        self.assertDmOk()
        self.assertEqual(["t/a"], self.stored())

    def test_a_deleted_file_whose_name_is_a_link_now(self):
        """The link's own file is up to date under its other name, so nothing
        replaces the deleted file's row."""
        self.seed("t/a", "t/b")
        os.unlink(self.path("t/a"))
        os.link(self.path("t/b"), self.path("t/a"))
        self.scan(self.path("t"))
        self.assertDmOk()
        self.assertEqual(["t/b"], self.stored())

    def test_the_link_that_stays_in_takes_the_row(self):
        self.seed("t/a.skip")
        os.link(self.path("t/a.skip"), self.path("t/b"))
        self.scan(self.path("t"), "--exclude=*.skip")
        self.assertDmOk()
        self.assertEqual(["t/b"], self.stored())
        self.assertEqual(1, self.hf_scalar(
            "select count(*) from files where digest is not null"))

    def test_rows_the_run_was_not_asked_about_stay(self):
        everything = ["other/a.iso", "t/a", "t/sub/b.iso", "tt/a.iso"]
        self.seed(*everything)
        # Another tree of the hashfile, one whose name starts alike, and a
        # directory this run does not descend into.
        self.dm(self.path("t"), "--exclude=*.iso", "--max-filesize=1M")
        self.assertDmOk()
        self.assertEqual(everything, self.stored())

    def test_a_root_that_is_gone_says_nothing_about_its_rows(self):
        self.seed("t/a", "u/b")
        os.rename(self.path("u"), self.path("moved"))
        os.symlink("moved", self.path("u"))
        self.scan(self.path("t"), self.path("nowhere"))
        self.assertEqual(["t/a", "u/b"], self.stored())

    @requires_reflink
    def test_a_left_out_file_is_not_deduped(self):
        self.mkdup("t/keep", "t/out.iso", 1 << 20)
        self.scan(self.path("t"))
        self.dedupe(self.path("t"), "--exclude=*.iso")
        self.assertDmOk()
        self.assertNotShared(self.path("t/keep"), self.path("t/out.iso"))

    @requires_btrfs
    def test_a_snapshot_skipped_later(self):
        live = self.subvol("live")
        self.mkrand("live/a", 20000)
        self.sync()
        self.snapshot(live, "snap")
        self.scan(self.work)
        self.assertEqual(["live/a", "snap/a"], self.stored())
        self.scan(self.work, "--skip-readonly-subvols")
        self.assertDmOk()
        self.assertEqual(["live/a"], self.stored())
        # And in again without it.
        self.scan(self.work)
        self.assertDmOk()
        self.assertEqual(["live/a", "snap/a"], self.stored())


class OverlappingRootsTest(DuperemoveTest):
    def test_a_file_below_two_roots_is_scanned_once(self):
        self.mkrand("t/a", 9000)
        self.mkrand("t/sub/b", 9000)
        for roots in (("t", "t"), ("t", "t/sub"), ("t/sub/b", "t"),
                      ("t/a", "t/a", "t/sub")):
            self.drop_hashfile()
            for run in ("first run", "rerun"):
                self.dm("-rd", *map(self.path, roots), quiet=False)
                self.assertDmOk()
                self.assertEqual("2", summary_rows(self.out)["Files scanned"][0],
                                 f"{roots}, {run}")
            self.assertEqual(2, self.hf_count("files"))
