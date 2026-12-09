"""The print-only path in partial mode: --dedupe-options=partial without -d.

The harness runs -q by default, and a -q run without -d stops after the prune
(dedupe-pipeline.md), so without this test nothing runs report_duplicates()
with the block search: dedupe_load_block_hashes() and find_additional_dedupe()
outside the dedupe phase, whose printed groups are what a user feeds to -R.

Two files share their first 256 KiB and differ after it, each in one extent:
their extents hash differently, so only the block search can find the shared
part, and it prints it as an extent group.
"""

import os

from harness import DuperemoveTest, requires_reflink

KiB = 1 << 10


@requires_reflink
class PartialReportTest(DuperemoveTest):
    # The shape needs each file's data in one extent record.
    serial = True

    def test_the_block_search_prints_what_it_found(self):
        shared = os.urandom(256 * KiB)
        a = self.write("tree/a", shared + os.urandom(256 * KiB))
        b = self.write("tree/b", shared + os.urandom(256 * KiB))
        c = self.write("tree/c", os.urandom(512 * KiB))
        self.sync()

        self.dm("-r", "--dedupe-options=partial", self.path("tree"),
                quiet=False)
        self.assertDmOk("partial-mode report failed")

        # The shape under test: no two extents share a digest, so a group
        # can only come from the block search.
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from (select 1 from extents "
            "group by digest, len having count(*) > 1)"),
            "an extent group exists: the layout under test was not built")
        self.assertGreater(self.hf_scalar("select count(*) from blocks"), 0,
                           "no block hashes stored")

        self.assertIn("threads to search within extents", self.out)
        self.assertIn("found 1 instances of extents that might benefit",
                      self.out)
        self.assertIn(f"Showing 2 identical extents of length {256 * KiB} ",
                      self.out)
        self.assertIn(f'0\t"{a}"', self.out)
        self.assertIn(f'0\t"{b}"', self.out)
        self.assertNotIn(c, self.out)
