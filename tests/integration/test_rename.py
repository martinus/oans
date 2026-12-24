"""Rename detection: a moved file keeps its identity, not re-hashed as new."""

import os
from harness import DuperemoveTest, requires_btrfs, requires_reflink


class RenameTest(DuperemoveTest):
    def test_rename_updates_path_not_rows(self):
        self.mkrand("tree/a", 40000)
        self.scan(self.path("tree"))
        digest_before = self.hf_scalar("select quote(digest) from files")
        ino_before = self.hf_scalar("select ino from files")

        os.rename(self.path("tree/a"), self.path("tree/renamed"))
        self.scan(self.path("tree"))
        self.assertDmOk()

        self.assertEqual(1, self.hf_count("files"), "rename must not create a second row")
        self.assertEqual(
            1, self.hf_scalar("select count(*) from files where filename like '%/renamed'"),
            "path updated to the new name")
        self.assertEqual(ino_before, self.hf_scalar("select ino from files"),
                         "same inode after rename")
        self.assertEqual(digest_before, self.hf_scalar("select quote(digest) from files"),
                         "content digest unchanged by a pure rename")

    def test_rename_into_subdir(self):
        self.mkrand("tree/a", 20000)
        self.scan(self.path("tree"))
        os.rename(self.path("tree/a"), self.path("tree/sub/a"))
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(1, self.hf_count("files"), "moved file stays a single row")
        self.assertEqual(
            1, self.hf_scalar("select count(*) from files where filename like '%/sub/a'"),
            "path reflects the new location")


@requires_reflink
class PathTakenTest(DuperemoveTest):
    """A renamed file whose old name another file has by now.

    The old name still exists, so it read as a hard link and the row kept it:
    one file ended up without a row, or with another file's digest, and with
    nothing changed on disk since, for good.
    """

    # Enough of each for the walk to meet the members in both orders.
    N = 6

    def rescan_like_new(self):
        """Rescan, then compare with what a scan into a new hashfile stores."""
        tree = self.path("tree")
        self.sync()
        self.scan(tree)
        self.assertDmOk("rescan")
        got = self.rows()
        hf, self.hf = self.hf, self.path("fresh.db")
        self.scan(tree)
        self.assertDmOk("fresh scan")
        want = self.rows()
        self.hf = hf
        on_disk = sum(len(names) for _, _, names in os.walk(tree))
        self.assertEqual(on_disk, len(want))
        self.assertEqual(want, got)

    def rows(self):
        return self.hf_query(
            "select f.filename, f.ino, quote(f.digest), "
            "(select count(*) from extents e where e.fileid = f.id) "
            "from files f order by f.filename")

    def move(self, *pairs):
        for old, new in pairs:
            os.rename(self.path(f"tree/{old}"), self.path(f"tree/{new}"))

    def test_two_files_swapped(self):
        for i in range(self.N):
            self.mkrand(f"tree/a{i}", 40000)
            self.mkrand(f"tree/b{i}", 40000)
        self.scan(self.path("tree"))
        for i in range(self.N):
            # Into a new name last for a, then for b: both walk orders.
            x, y = ("a", "b") if i % 2 else ("b", "a")
            self.move((f"{x}{i}", "tmp"), (f"{y}{i}", f"{x}{i}"),
                      ("tmp", f"{y}{i}"))
        self.rescan_like_new()

    def test_a_chain_of_renames(self):
        for i in range(self.N):
            for name in "xyz":
                self.mkrand(f"tree/{name}{i}", 40000)
        self.scan(self.path("tree"))
        for i in range(self.N):
            self.move((f"z{i}", f"new{i}"), (f"y{i}", f"z{i}"),
                      (f"x{i}", f"y{i}"))
        self.rescan_like_new()

    def test_a_rotated_log(self):
        """log.2 goes, log.1 and log move up, and a new log appears."""
        for i in range(self.N):
            for name in ("log", "log.1", "log.2"):
                self.mkrand(f"tree/{i}/{name}", 40000)
        self.scan(self.path("tree"))
        for i in range(self.N):
            self.move((f"{i}/log.1", f"{i}/log.2"), (f"{i}/log", f"{i}/log.1"))
            self.mkrand(f"tree/{i}/log", 40000)
        self.rescan_like_new()

    def test_a_renamed_file_whose_name_was_recreated(self):
        for i in range(self.N):
            self.mkrand(f"tree/a{i}", 40000)
        self.scan(self.path("tree"))
        for i in range(self.N):
            new = "0" if i % 2 else "z"
            self.move((f"a{i}", f"{new}{i}"))
            self.mkrand(f"tree/a{i}", 40000)
        self.rescan_like_new()

    @requires_btrfs
    def test_the_same_inode_number_in_another_subvolume(self):
        """A snapshot repeats inode numbers: the name is still taken."""
        live = self.subvol("tree")
        self.mkrand("tree/a", 40000)
        self.sync()
        snap = self.snapshot(live, "snap", readonly=False)
        self.dm("-r", os.path.join(live, "a"))
        self.assertDmOk()
        os.rename(live, self.path("moved"))
        os.rename(snap, live)
        self.dm("-r", self.path("moved"))
        self.assertDmOk()
        self.assertEqual([(self.path("moved/a"),)],
                         self.hf_query("select filename from files"))
