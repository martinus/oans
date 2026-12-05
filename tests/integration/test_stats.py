"""oans --stats reports a summary of a hashfile (folds in the old hashstats)."""

import json
import os
import unittest
from harness import DuperemoveTest


class StatsTest(DuperemoveTest):
    def test_stats_reports_hashfile_summary(self):
        data = os.urandom(50000)
        for n in ("a", "b", "c"):            # three identical files -> one dup group
            self.write(f"tree/{n}", data)
        self.write("tree/u", os.urandom(7001))   # unique
        self.sync()
        self.dm("-rd", self.path("tree"))        # build the hashfile
        self.assertDmOk()

        out = self.dm("--stats")                 # report on it
        self.assertIn("oans hashfile", out)
        self.assertIn("format", out)
        self.assertIn("whole-file duplicates", out)
        self.assertRegex(out, r"tracked\s+4")
        self.assertRegex(out, r"groups\s+1")
        self.assertIn("duplicated", out)
        # top-groups list: the a/b/c group of 3 shows as "... x 3 ..."
        self.assertIn("top groups", out)
        self.assertRegex(out, r"x 3\b")
        self.assertIn("timing", out)
        self.assertRegex(out, r"load\s+\d")
        self.assertIn("dup analysis", out)

    def test_inlined_copies_are_not_counted_as_duplicates(self):
        """--stats and --json count a duplicate group as the dedupe does.

        A btrfs-inlined file (FILE_INLINED) is never deduped, so FILEDUP_MEMBER
        leaves it out. The summary once grouped every hashed file, so three
        identical tiny files showed up as a group dedupe could never touch.
        """
        tiny = os.urandom(1000)                  # below btrfs max_inline
        for n in ("t1", "t2", "t3"):
            self.write(f"tree/{n}", tiny)
        data = os.urandom(50000)
        for n in ("a", "b"):
            self.write(f"tree/{n}", data)
        self.sync()
        self.dm("-r", self.path("tree"))
        self.assertDmOk()
        if not self.hf_scalar("select count(*) from files where flags & 1"):
            self.skipTest("no inlined files on this filesystem")

        out = self.dm("--stats")
        self.assertRegex(out, r"groups\s+1\b")
        self.assertRegex(out, r"files in groups\s+2\b")
        self.assertNotRegex(out, r"x 3\b")

        summary = json.loads(self.dm("--json"))
        self.assertEqual(1, summary["dup_groups"])
        self.assertEqual(2, summary["dup_files"])
        self.assertEqual(50000, summary["reclaimable_logical_bytes"])

    def test_stats_requires_hashfile(self):
        proc = self.dm("--stats", hashfile=False)
        self.assertNotEqual(0, self.rc)
        self.assertIn("hashfile", proc)


if __name__ == "__main__":
    unittest.main()
