"""#357: partial mode must not depend on the whole-file dedupe having committed.

Two identical files are a whole-file group; a third holds the same data plus a
trailing hole, so only the block search (--dedupe-options=partial) can match
it to them. The search starts only from a file's "nondupe" extents, the ones
no other extent row shares. The third file's data extent has the same digest
as the twins' extents, and the extent loader leaves the twins out of every
extent group (FILEDUP_MEMBER), so that extent is in no group: it is a nondupe
extent as soon as the twins' extent rows are ignored.

The whole-file dedupe deletes the extent rows of the twin it moves when it
commits, and it used to run while the producer loaded and searched the same
window. The nondupe query ignored whole-file membership, so it answered by
whether that commit had happened yet: about one fresh run in ten searched before
it, saw the third file's extent as shared, and never deduped it.

Now all whole-file groups are done before the first search
(DUPEREMOVE_DEDUPE_DELAY_MS holds them back), but the target keeps its extent
rows (#469), so a query that ignores the membership still loses the file, in
every run.
"""

import os
from harness import DuperemoveTest, requires_reflink

KiB = 1 << 10


@requires_reflink
class PartialBesideWholeFilesTest(DuperemoveTest):
    # The setup needs each file's data in one extent record of the same
    # length, so the third file's extent has the twins' digest.
    serial = True

    def test_a_file_like_a_whole_file_group_is_searched_in_either_order(self):
        data = os.urandom(256 * KiB)
        a0 = self.write("t/a0", data)
        a1 = self.write("t/a1", data)
        b = self.make_trailing_hole("t/b", data, 320 * KiB)
        self.sync()

        self.dm("-r", self.work, "--dedupe-options=partial")
        self.assertDmOk("scan failed")

        # The shape under test: b's data extent has the same digest and
        # length as an extent of a whole-file member. Without it the extent
        # is a nondupe one in either order and the test proves nothing.
        shared = self.hf_scalar(
            "select count(*) from extents e join files f on f.id = e.fileid "
            "join extents o on o.digest = e.digest and o.len = e.len "
            "join files fo on fo.id = o.fileid "
            "where f.filename = ? and fo.filename = ?", (b, a0))
        self.assertGreaterEqual(shared, 1, "b's extent is not a0's: the "
                                "layout under test was not built")

        self.dm("-rd", self.work, "--dedupe-options=partial", quiet=False,
                env={"DUPEREMOVE_DEDUPE_DELAY_MS": "300"})
        self.assertDmOk("partial-mode dedupe failed")
        self.sync()

        self.assertShared(a0, a1, "the whole-file group was not deduped")
        self.assertShared(b, a0, "the block search never compared b with "
                          "the whole-file group: its extent still counted "
                          "as shared with rows the whole-file dedupe drops")
