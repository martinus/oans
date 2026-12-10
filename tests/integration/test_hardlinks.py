"""Hardlinks - regression coverage for the batched-writer bug.

duperemove keeps one filerec per inode (UNIQUE(ino, subvol)). Before the fix, a
second hardlink to an inode within one write batch made the change-detection
read miss the pending row and re-store the inode; the resulting REPLACE deleted
the pending row, cascade-deleted its in-flight hashes, and aborted the whole
batch - so a single hardlink pair could leave the hashfile empty while the
process still exited 0. These tests assert the full, uncorrupted hashfile.
"""

from harness import DuperemoveTest


class HardlinkTest(DuperemoveTest):
    def test_hardlink_pair_does_not_empty_hashfile(self):
        for n in range(400):
            self.mkrand(f"tree/f{n:03d}", 8000)
        # One extra inode reached by two names (the trigger).
        self.mkrand("tree/orig", 15000)
        self.hardlink("tree/orig", "tree/link")

        self.scan(self.path("tree"))
        self.assertDmOk()
        # 400 plain files + 1 shared inode = 401 distinct inodes/rows.
        self.assertEqual(401, self.hf_count("files"), "every inode recorded exactly once")
        # At least one extent per inode. Not exactly one: how many extents a
        # file gets is btrfs's business, and under the load of a parallel suite
        # writeback can split one of these into two (CI saw 402). The bug this
        # test guards emptied the hashfile, so what matters is that every inode
        # has extents at all - the count above is the exact invariant.
        self.assertGreaterEqual(self.hf_count("extents"), 401,
                                "extents present for every inode")

    def test_hardlinks_across_batch_boundary(self):
        # The consumer writes file rows ROW_BATCH_MAX (16) at a time, so the
        # two dirents of a hardlink can land in different row batches. 100
        # base inodes, every third also reached by a second name created after
        # all of them, so its dirents fall several batches apart: the
        # seen-inode guard has to hold after the first link's row is written,
        # not only while it waits in the batch. Without it the second link
        # replaces the first one's row, which still leaves one row per inode
        # but hashes the inode twice: run_history counts it. The files are
        # past btrfs's inline limit, so they get extent rows a late write
        # for the replaced row would trip over.
        for n in range(100):
            self.mkrand(f"tree/a{n:03d}", 8000)
        for n in range(0, 100, 3):
            self.hardlink(f"tree/a{n:03d}", f"tree/z{n:03d}_ln")
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(100, self.hf_count("files"),
                         "all 100 inodes recorded across batches")
        self.assertEqual(100, self.hf_scalar(
            "select files_scanned from run_history"),
            "an inode was hashed once per link")
