"""Partial mode shares every run of equal blocks of two extents.

Two copies of one file with a few blocks changed are what partial matching is
for. The search used to end at the first differing block of an extent, so all
that followed stayed unshared: one changed block near the start of a 32 MiB
pair left 8191 of its 8192 blocks alone, in every run.

FIDEDUPERANGE byte-verifies a request and refuses it whole, so a run recorded
over a differing block would share nothing at all: the exact set of shared
blocks says both what was found and that no run was too long.
"""

import os

from harness import DuperemoveTest, fiemap_extents, requires_reflink

BS = 4096
KiB = 1 << 10


def block_map(path):
    """Physical block of each mapped logical block."""
    return {(lo + k) // BS: (ph + k) // BS
            for lo, ph, ln, _ in fiemap_extents(path)
            for k in range(0, ln, BS)}


@requires_reflink
class PartialGapsTest(DuperemoveTest):
    # Each file must be one extent: the search runs per extent.
    serial = True

    def check(self, blocks, differ, *opts, want=None):
        """Two files of `blocks` 4K blocks, equal but for those in `differ`;
        `want` are the blocks shared, all the equal ones if not given."""
        data = bytearray(os.urandom(blocks * BS))
        a = self.contiguous("t/a", bytes(data), max_extents=1)
        for i in differ:
            data[i * BS:(i + 1) * BS] = os.urandom(BS)
        b = self.contiguous("t/b", bytes(data), max_extents=1)
        self.sync()
        before = self.tree_digest(self.path("t"))
        if want is None:
            want = set(range(blocks)) - set(differ)

        self.dm("-rd", self.path("t"), "--dedupe-options=partial", *opts)
        self.assertDmOk("dedupe")
        ma, mb = block_map(a), block_map(b)
        shared = {i for i in range(blocks) if ma[i] == mb[i]}
        self.assertEqual(set(want), shared)
        self.assertEqual(before, self.tree_digest(self.path("t")))

        self.dm("-rd", self.path("t"), "--dedupe-options=partial", *opts)
        self.assertDmOk("second run")
        self.assertReclaimedNothing("a second run found more")

    def test_every_run_between_differing_blocks_is_shared(self):
        self.check(64, [1, 2, 20, 40, 62], "-b", "4K")

    def test_an_extent_whose_first_block_differs_is_searched(self):
        self.check(16, [0, 9], "-b", "4K")

    def test_default_block_size_with_a_tail_shorter_than_a_block(self):
        """The extent ends inside a hash block and at the end of the file, so
        that block is short and belongs to the last run."""
        self.check(4 * 32 + 3, [40], want=set(range(131)) - set(range(32, 64)))
