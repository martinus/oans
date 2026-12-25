"""Whole-file dedupe should target the least-fragmented copy, so the other
copies don't inherit a bad on-disk layout (and the dedupe stays cheap).

Requires btrfs: the setup builds a fragmented file by overwriting alternate
blocks in place, which only splits into many extents under copy-on-write.
"""

import os
from harness import (DuperemoveTest, requires_btrfs, fiemap_extents,
                     phys_extents)

MiB = 1 << 20


@requires_btrfs
class LeastFragmentedTargetTest(DuperemoveTest):
    # Extent-layout sensitive: see DuperemoveTest.serial.
    serial = True

    def test_dedupe_prefers_contiguous_target(self):
        """The target is the least-fragmented copy, not the lowest id.

        Built so the two rules disagree: the fragmented copies are scanned
        in a run of their own first, so they hold the lowest ids, and only
        then is the contiguous copy added. A target chosen by id alone
        lands every copy on a fragmented one. The ranking itself
        (FILES_TARGET_ORDER) is the unit test
        test_the_whole_file_target_prefers_readonly_then_fewest_extents;
        this one checks the dedupe acts on it.
        """
        content = os.urandom(2 * MiB)
        frags = [self.fragment(f"tree/frag{i}", content) for i in range(2)]
        self.sync()
        for p in frags:
            self.assertGreater(len(fiemap_extents(p)), 100,
                               f"setup: {os.path.basename(p)} is fragmented")
        self.scan(self.path("tree"))
        self.assertDmOk()

        contig = self.contiguous("tree/contig", content)
        self.sync()
        target_phys = phys_extents(contig)

        self.dedupe(self.path("tree"))
        self.assertDmOk()
        self.sync()

        first = self.hf_scalar("select filename from files order by id limit 1")
        self.assertIn(first, frags, "setup: a fragmented copy has the lowest id")
        # Every copy now holds the contiguous copy's extents, not the
        # fragmented layout spread onto it.
        for p in frags + [contig]:
            self.assertEqual(target_phys, phys_extents(p),
                             f"{os.path.basename(p)} landed on the "
                             f"contiguous copy's extents")

    def test_a_contiguous_copy_added_later_takes_the_older_ones_along(self):
        """#272: the election ranges over every member, so a contiguous copy
        that arrives in a later run wins it - and the older copies, deduped
        onto each other in the earlier run, have to move onto it. They used to
        stay where they were: the new copy was loaded alone, a group of one,
        and no later run loaded the group again."""
        self.check_older_ones_move()

    def test_they_move_too_when_the_extents_have_to_catch_up(self):
        """The first run leaves the extents out, so the second one starts
        below the whole-file pass's mark: what is old counts from that mark."""
        self.check_older_ones_move("--dedupe-options=only_whole_files")

    def check_older_ones_move(self, *first):
        content = os.urandom(4 * MiB)
        frags = [self.fragment(f"tree/frag{i}", content) for i in range(2)]
        self.sync()
        self.dm("-rd", self.path("tree"), *first)
        self.assertDmOk()
        self.assertShared(frags[0], frags[1], "setup: the first run deduped")

        contig = self.contiguous("tree/contig", content)
        self.sync()
        self.dedupe(self.path("tree"))
        self.assertDmOk()
        self.sync()
        for p in frags:
            self.assertShared(contig, p, f"{os.path.basename(p)} moved")

        self.dm("-rd", self.path("tree"), quiet=False)
        self.assertDmOk()
        self.assertReclaimedNothing("a third run has nothing left to do")
