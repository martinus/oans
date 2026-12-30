"""The print-only path in partial mode: --dedupe-options=partial without -d.

The harness runs -q by default, and a -q run without -d stops after the prune
(dedupe-pipeline.md), so without this test nothing runs report_window()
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
        # As the list quotes it: a frame of the progress names the files being
        # hashed too, when the scan is slow (valgrind on a busy runner).
        self.assertNotIn(f'0\t"{c}"', self.out)

    def test_every_copy_is_listed_whatever_was_loaded_before(self):
        """A file of an extent group is loaded before the blocks are. Here it is
        the last of more copies of a block than the search looks at, and has to
        be matched after them all the same."""
        same, tail = os.urandom(4 * KiB), os.urandom(64 * KiB)
        files = [self.contiguous(f"tree/{i:02}", same + os.urandom(4 * KiB),
                                 max_extents=1) for i in range(69)]
        files.append(self.head_and_tail("tree/69", same + os.urandom(4 * KiB),
                                        tail))
        files.append(self.contiguous("tree/tail", tail, max_extents=1))
        self.dm("-b", "4K", "--dedupe-options=partial", *files, quiet=False)
        self.assertDmOk("partial-mode report failed")
        self.assertIn(f"Showing 2 identical extents of length {64 * KiB} ",
                      self.out)
        self.assertIn(f"Showing 70 identical extents of length {4 * KiB} ",
                      self.out)
