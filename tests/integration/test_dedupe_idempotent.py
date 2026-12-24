"""A second dedupe of an unchanged tree must be a no-op.

Every destination oans hands the kernel a second time is a full byte-compare of
the range for nothing, and the kernel reports those bytes as deduped, so a run
that frees no space can still claim to have reclaimed gigabytes (#186). What
keeps that from happening is the already-shared skip, which has to recognise
the layouts dedupe itself leaves behind: a tail split on a block boundary, a
file smaller than one block, a sparse file whose extent map stops well before
the end of the range.

These run without a hashfile so each invocation reconsiders the whole tree.
With one, the incremental dedupe_seq watermark would skip the unchanged groups
and every second run would pass for the wrong reason.
"""

import fcntl
import os
import struct
import subprocess
from harness import (BTRFS, DuperemoveTest, fiemap_extents, requires_btrfs,
                     requires_reflink)

KiB = 1 << 10
MiB = 1 << 20
FICLONERANGE = (1 << 30) | (32 << 16) | (0x94 << 8) | 13
FIEMAP_EXTENT_ENCODED = 0x8


@requires_reflink
class DedupeIdempotentTest(DuperemoveTest):
    # Every case here turns on the physical layout dedupe leaves behind - a
    # split tail, a hole map, a sub-block extent - so it belongs in the
    # one-at-a-time pass. See DuperemoveTest.serial: concurrent I/O perturbs
    # btrfs writeback, and CI caught exactly that (a valgrind shard failed
    # test_tail_block_split_off while the plain btrfs legs passed).
    serial = True

    def assertRunFindsNothingToDo(self, tree, why):
        """One dedupe over `tree` that must free nothing and say why."""
        self.dm("-rd", tree, hashfile=False, quiet=False)
        self.assertDmOk()
        self.assertReclaimedNothing(why)
        # Distinguishes "recognised as shared" from "no group at all" - the
        # latter would make every assertion above pass without testing
        # anything. On failure the run's own summary says which it was.
        self.assertGreater(self.already_shared(), 0,
                           "expected the already-shared skip to fire; oans said:"
                           f"\n{self.out.strip()}")

    def assertSecondRunIsNoop(self, tree):
        """Dedupe twice; the second run must reclaim nothing."""
        self.dm("-rd", tree, hashfile=False)
        self.assertDmOk("first dedupe")
        self.sync()
        self.assertRunFindsNothingToDo(tree, "the tree is already deduped")

    def test_block_aligned_files(self):
        self.mkdup("tree/a", "tree/b", 64 * KiB)
        self.sync()
        self.assertSecondRunIsNoop(self.path("tree"))

    def test_unaligned_tail(self):
        """A size that is not a whole number of blocks.

        The kernel will not share the trailing partial block, so the copy keeps
        its own tail record forever. Comparing that tail makes the skip
        unsatisfiable and the whole file is resubmitted on every run.
        """
        self.mkdup("tree/a", "tree/b", 64 * KiB + 1234)
        self.sync()
        self.assertSecondRunIsNoop(self.path("tree"))

    def test_file_smaller_than_a_block(self):
        """The whole file is one partial block: there is no aligned part to
        compare, so the skip has to fall back to comparing it whole.

        Sized above btrfs's max_inline (2048 by default) on purpose: an inline
        extent has no physical location, the kernel declines to dedupe it, and
        the run comes out at zero however the skip behaves - which would make
        this pass without testing anything.
        """
        self.mkdup("tree/a", "tree/b", 4 * KiB - 96)
        self.sync()
        self.assertSecondRunIsNoop(self.path("tree"))

    def test_tail_block_split_off(self):
        """Every full block shared, the trailing partial block not.

        This is the layout dedupe leaves on a file whose size is not a whole
        number of blocks, because the kernel rounds the length down and never
        shares that last block. If the already-shared check insists on it, the
        file can never pass and its whole length is byte-compared again on
        every run - which is where most of #186's phantom "reclaimed" came
        from. Built by hand here (reflink, then rewrite the tail with the same
        bytes so copy-on-write splits it off) rather than by deduping, so the
        test does not depend on how the kernel treats an unaligned tail.

        Asserted on the *first* run: there is nothing here left to share, and
        recognising that without byte-comparing the whole file is the point.
        """
        aligned = 128 * KiB
        data = os.urandom(aligned + 2000)
        self.write("tree/a", data)
        self.sync()
        b = self.reflink("tree/a", "tree/b")
        with open(b, "r+b") as f:
            f.seek(aligned)
            f.write(data[aligned:])
        self.sync()

        self.assertRunFindsNothingToDo(self.path("tree"),
                                       "nothing here is left to share")

    def test_sparse_twins(self):
        """fiemap omits holes, so the map stops short of the range end. Two
        files with the same hole layout share it; that must not read as a
        difference."""
        head, tail = os.urandom(8 * KiB), os.urandom(8 * KiB)
        self.make_sparse("tree/a", head, 256 * KiB, tail)
        self.make_sparse("tree/b", head, 256 * KiB, tail)
        self.sync()
        self.assertSecondRunIsNoop(self.path("tree"))

    def test_trailing_hole(self):
        """Same, with the hole at the end - the map simply runs out."""
        data = os.urandom(8 * KiB)
        self.make_trailing_hole("tree/a", data, 256 * KiB)
        self.make_trailing_hole("tree/b", data, 256 * KiB)
        self.sync()
        self.assertSecondRunIsNoop(self.path("tree"))

    def test_copy_from_the_middle_of_an_extent(self):
        """#471: b is a clone of 2 MiB from inside a's extent, so its record
        starts at the shared part and a's a megabyte before it."""
        a = self.write("tree/a", os.urandom(8 * MiB))
        self.sync()
        with open(a, "rb") as src, open(self.path("tree/b"), "wb") as dst:
            fcntl.ioctl(dst, FICLONERANGE,
                        struct.pack("qQQQ", src.fileno(), MiB, 2 * MiB, 0))
        self.sync()

        self.dm("-rd", "-b", "4K", "--dedupe-options=partial",
                self.path("tree"), hashfile=False, quiet=False)
        self.assertDmOk()
        out = " ".join(self.out.split())
        self.assertIn("Files deduped 0 Duplicate groups 1 ", out)
        # XFS ends a's record where the sharing does, so the pair is an extent
        # group, culled by its stored address before this is counted.
        if BTRFS:
            self.assertEqual(1, self.already_shared(), self.out)

    @requires_btrfs
    def test_request_that_ends_inside_a_compressed_extent(self):
        """#471: a request ends at 32 MiB, and one that ends inside a
        compressed extent leaves the copy two records for it, with one
        address, where the target has one. The first 8 KiB are flushed on
        their own, so the 128 KiB extents behind them do not end at 32 MiB (4
        KiB would be stored inline, and inline data is never shared)."""
        tree = self.path("tree")
        os.makedirs(tree)
        subprocess.run(["chattr", "+c", tree])  # compress what goes in
        data = b"".join(b"%015d\n" % i for i in range(33 * MiB // 16))
        names = [self.path("tree/a"), self.path("tree/b")]
        for name in names:
            with open(name, "wb") as f:
                f.write(data[:8 * KiB])
                f.flush()
                os.fsync(f.fileno())
                f.write(data[8 * KiB:])
        self.sync()

        def over_the_cut(name):
            return any(log < 32 * MiB < log + length and
                       flags & FIEMAP_EXTENT_ENCODED
                       for log, _phys, length, flags in fiemap_extents(name))

        if not all(map(over_the_cut, names)):
            self.skipTest("no compressed extent lies across 32 MiB")
        digest = self.tree_digest(tree)

        self.dm("-rd", tree, hashfile=False)
        self.assertDmOk("first dedupe")
        self.sync()
        a, b = ({phys for _log, phys, _len, _fl in fiemap_extents(name)}
                for name in names)
        self.assertEqual(a, b, "the first run shares every extent")
        self.assertFalse(all(map(over_the_cut, names)),
                         "the copy's record was not cut: nothing is tested")

        self.assertRunFindsNothingToDo(tree, "every extent is shared")
        self.assertEqual(digest, self.tree_digest(tree))
