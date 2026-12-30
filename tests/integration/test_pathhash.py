"""Path-identity semantics that the files-table uniqueness constraint enforces.

path_hash is one of two hashes (csum_path() and csum_path_clustered(),
src/csum.h; which one: enum path_hash_type, src/dbfile.h). These run on a new
hashfile, so on the clustered one; test_hashfile_compat.py asks the same of
files that were made with the other.

These pin the behavior that UNIQUE(path_hash) must preserve versus the old
UNIQUE(filename): one row per path, path reuse evicts the stale row, and
removal-by-path still works. They are written against behavior (not schema), so
they pass on both the path-hash build and stock duperemove.
"""

import os
from harness import DuperemoveTest


class PathIdentityTest(DuperemoveTest):
    def test_new_rows_are_neighbours_in_the_index(self):
        """What the clustered hash is for: the files below one directory and
        its subdirectories share the top 12 bits, so their rows go to index
        pages next to each other, and no two have the same hash."""
        for d in ("a", "b", "c"):
            for f in ("1", "2", "3"):
                self.mkrand(f"tree/{d}/{f}", 4096)
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(1, self.hf_scalar(
            "select keyval from config where keyname = 'version_minor'"))
        hashes = [r[0] for r in self.hf_query("select path_hash from files")]
        self.assertEqual(9, len(set(hashes)))
        self.assertEqual(1, len({h >> 52 for h in hashes}), hashes)

    def test_path_reuse_by_new_inode_evicts_stale_row(self):
        # A file at path P is scanned, then deleted and recreated at the same
        # path with a different inode. The upsert conflicts on the path and must
        # evict the stale (old-inode) row, leaving exactly one row for P.
        p = self.mkrand("tree/f", 10000)
        self.scan(self.path("tree"))
        ino1 = self.hf_scalar("select ino from files where filename like '%/f'")

        os.remove(p)
        self.mkrand("tree/f", 12000)                 # new content -> new inode
        ino2 = os.stat(self.path("tree/f")).st_ino
        if ino1 == ino2:
            self.skipTest("inode was reused; cannot exercise path-reuse path")

        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(1, self.hf_count("files"), "one row per path after reuse")
        self.assertEqual(ino2, self.hf_scalar("select ino from files where filename like '%/f'"),
                         "stale-inode row evicted, new inode kept")

    def test_remove_by_path(self):
        # -R removes the named path's row and leaves the others intact.
        self.mkrand("tree/keep1", 8000)
        target = self.mkrand("tree/gone", 8000)
        self.mkrand("tree/keep2", 8000)
        self.scan(self.path("tree"))
        self.assertEqual(3, self.hf_count("files"))

        self.dm("-R", target)                        # remove just this path
        self.assertDmOk()
        self.assertEqual(2, self.hf_count("files"), "one row removed")
        self.assertEqual(
            0, self.hf_scalar("select count(*) from files where filename like '%/gone'"),
            "the removed path is gone")
        self.assertEqual(
            2, self.hf_scalar("select count(*) from files where filename like '%/keep%'"),
            "the other rows are untouched")

    def test_remove_nonexistent_path_is_noop(self):
        # Removing a path not in the hashfile changes nothing (and must not
        # remove a different path that happens to share a hash bucket) - and
        # says so, with exit 1, rather than "Removed" (#282).
        self.mkrand("tree/a", 8000)
        self.mkrand("tree/b", 8000)
        self.scan(self.path("tree"))
        self.dm("-R", self.path("tree/not-there"))
        self.assertEqual(1, self.rc, self.out)
        self.assertIn("is not in the hashfile", self.out)
        self.assertEqual(2, self.hf_count("files"), "no rows removed for a missing path")

    def test_remove_takes_a_relative_path(self):
        """Stored names are absolute; a relative -R argument used to say
        "Removed" and remove nothing (#282)."""
        self.mkrand("tree/a", 8000)
        self.mkrand("tree/b", 8000)
        self.scan(self.path("tree"))
        self.dm("-R", os.path.relpath(self.path("tree/a")))
        self.assertDmOk()
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from files where filename like '%/tree/a'"))

    def test_remove_takes_a_path_already_gone_from_disk(self):
        self.mkrand("tree/a", 8000)
        self.scan(self.path("tree"))
        os.unlink(self.path("tree/a"))
        self.dm("-R", os.path.relpath(self.path("tree/a")))
        self.assertDmOk()
        self.assertEqual(0, self.hf_count("files"))
