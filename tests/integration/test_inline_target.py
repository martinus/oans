"""#477: files whose first block btrfs stores inline, in its metadata.

It does so for a first block written alone if it is small or, in a compressed
file, compresses to 2048 bytes; other extents can follow. The kernel cannot
share inline data: deduped against it, a file gets a new block of its own, every
time it is asked. oans did ask on every run without a stored hashfile, and
reported the old block as reclaimed.

What each request holds is tests/unit/test_run_dedupe.c's; these are the runs a
user sees, on the kernel's own inline data.
"""

import os
import subprocess

from harness import (DuperemoveTest, FILE_FLAGS, block_map,
                     fiemap_extents, requires_reflink,
                     summary_rows)

KiB = 1 << 10
MiB = 1 << 20
FIRST = (b"hello world " * 342)[:4 * KiB]
FIEMAP_EXTENT_DATA_INLINE = 0x200


def has_inline_first_block(path):
    extents = fiemap_extents(path)
    return len(extents) > 1 and \
        bool(extents[0][3] & FIEMAP_EXTENT_DATA_INLINE)


@requires_reflink
class InlineTargetTest(DuperemoveTest):
    # Which extents a file has decides what is tested.
    serial = True

    def compressed(self, relpath, *parts):
        """A compressed file, each part flushed on its own."""
        p = self.path(relpath)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb"):
            pass
        subprocess.run(["chattr", "+c", p], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
        with open(p, "wb") as f:
            for part in parts:
                f.write(part)
                f.flush()
                os.fsync(f.fileno())
        return p

    def in_extents(self, build, *lengths):
        """The file build() writes, in extents of these lengths, or skip the
        test. Free space can cut one, and then the file has more extents than
        the others of its group and is not elected."""
        for _ in range(8):
            p = build()
            if [e[2] for e in fiemap_extents(p)] == list(lengths):
                return p
            os.unlink(p)
        self.skipTest("free space too fragmented")

    def inline_first(self, relpath, *parts):
        p = self.compressed(relpath, FIRST, *parts)
        if not has_inline_first_block(p):
            self.skipTest("the first block is not stored inline here")
        return self.in_extents(
            lambda: self.compressed(relpath, FIRST, *parts),
            len(FIRST), *map(len, parts))

    def run_fresh(self, *options):
        """Dedupe the tree with a hashfile that knows nothing."""
        self.drop_hashfile()
        return self.run_again(*options)

    def run_again(self, *options):
        """Dedupe the tree: files deduped, bytes reclaimed, files skipped."""
        self.dm("-rd", *options, self.path("t"), quiet=False)
        self.assertDmOk()
        self.sync()
        files = summary_rows(self.out)["Files deduped"][0]
        shared = self.already_shared()
        return files, self.reclaimed_bytes(), shared    # runs oans again

    def test_two_files_with_an_inline_first_block(self):
        tail = os.urandom(MiB)
        a = self.inline_first("t/a", tail)
        b = self.inline_first("t/b", tail)
        digest = self.tree_digest(self.path("t"))

        self.assertEqual(("1", MiB, 0), self.run_fresh())
        self.assertEqual(fiemap_extents(a)[1][1], fiemap_extents(b)[1][1])
        self.assertTrue(has_inline_first_block(b), "a block was added")
        for _ in range(2):
            self.assertEqual(("0", 0, 1), self.run_fresh())
        self.dm("-rd", self.path("t"), quiet=False)
        self.assertEqual("0", summary_rows(self.out)["Files deduped"][0])
        self.assertEqual(0, self.reclaimed_bytes())
        self.assertEqual(digest, self.tree_digest(self.path("t")))

    def test_a_first_block_in_a_longer_extent_leaves_it(self):
        """btrfs frees an extent when nothing of it is in use, so a first block
        that stays keeps it all."""
        one, two = os.urandom(MiB), os.urandom(MiB)
        a = self.inline_first("t/a", one + two)
        # Two extents, so no better a target than a, which has the lower id.
        b = self.in_extents(lambda: self.compressed("t/b", FIRST + one, two),
                            len(FIRST + one), len(two))
        was = block_map(b)[0]
        self.dm(a)
        self.assertDmOk("a alone, no dedupe")

        self.dm("-rd", self.path("t"))
        self.assertDmOk()
        self.sync()
        self.assertTrue(has_inline_first_block(a), "a was not the target")
        self.assertNotEqual(was, block_map(b)[0])
        self.assertEqual(2 * MiB, self.reclaimed_bytes())
        mapped = fiemap_extents(b)
        self.assertEqual(("0", 0, 1), self.run_fresh())
        self.assertEqual([e[1] for e in mapped],
                         [e[1] for e in fiemap_extents(b)])

    def left_of_a_longer_extent(self, relpath, tail):
        """FIRST and `tail`, FIRST in what is left of an 8 MiB extent. The map
        shows a block like any other."""
        p = self.path(relpath)
        os.makedirs(os.path.dirname(p), exist_ok=True)

        def build():
            with open(p, "wb") as f:
                f.write(FIRST + os.urandom(8 * MiB))
                f.flush()
                os.fsync(f.fileno())
                f.truncate(len(FIRST))
                os.fsync(f.fileno())
                f.seek(len(FIRST))
                f.write(tail)
                f.flush()
                os.fsync(f.fileno())
            return p

        return self.in_extents(build, len(FIRST), len(tail))

    def run_electing(self, target):
        """run_fresh(), with the lowest id for `target`: of files with as many
        extents each it is the one elected."""
        self.drop_hashfile()
        self.dm(target)
        self.assertDmOk("one file, no dedupe")
        return self.run_again()

    def test_a_first_block_left_of_a_longer_extent_leaves_it(self):
        """It keeps the rest on disk, truncated or not: 6 files of 100 MiB cut
        to a block gave back 6 MiB of 605."""
        tail = os.urandom(MiB)
        a = self.inline_first("t/a", tail)
        b = self.left_of_a_longer_extent("t/b", tail)
        was = block_map(b)[0]
        self.assertEqual(("1", MiB, 0), self.run_electing(a))
        self.assertTrue(has_inline_first_block(a), "a was not the target")
        moved = block_map(b)
        self.assertNotEqual(was, moved[0])

        for target in (a, b, a):
            self.assertEqual(("0", 0, 1), self.run_electing(target))
        self.assertTrue(has_inline_first_block(a))
        self.assertEqual(moved, block_map(b))

    def test_three_files_settle_whichever_is_the_target(self):
        """Two copies of an inline target get a block each. The first run that
        elects one of them frees the other's, and no run after it does."""
        tail = os.urandom(MiB)
        a = self.inline_first("t/a", tail)
        b = self.left_of_a_longer_extent("t/b", tail)
        c = self.left_of_a_longer_extent("t/c", tail)
        self.assertEqual(("2", 2 * MiB, 0), self.run_electing(a))
        self.assertNotEqual(block_map(b)[0], block_map(c)[0])
        self.assertEqual(("0", 0, 2), self.run_electing(a))

        self.assertEqual(("1", 4 * KiB, 1), self.run_electing(b))
        self.assertEqual(block_map(b), block_map(c))
        for target in (c, a, b):
            self.assertEqual(("0", 0, 2), self.run_electing(target))

    def test_the_one_left_is_found_by_its_kept_rows(self):
        """b counts as on a's storage, though its first block is its own. Both
        keep their extent rows (#469), which name no inline data and are true for
        either: the one left alone is not hashed again, and what it shares with c
        is found."""
        for gone, left in (("a", "b"), ("b", "a")):
            with self.subTest(gone=gone):
                tail, d = os.urandom(MiB), f"t/{gone}/"
                self.drop_hashfile()
                paths = {"a": self.inline_first(d + "a", tail),
                         "b": self.left_of_a_longer_extent(d + "b", tail)}
                self.run_electing(paths["a"])
                self.assertEqual("0", self.run_electing(paths["a"])[0])
                rows = dict(self.hf_query(
                    "select filename, id from files where flags & ?",
                    (FILE_FLAGS["FILE_EXTENTS_KEPT"],)))
                self.assertLessEqual(set(paths.values()), set(rows))

                os.unlink(paths[gone])
                c = self.in_extents(
                    lambda: self.compressed(d + "c", os.urandom(64 * KiB), tail),
                    64 * KiB, MiB)
                for _ in range(3):
                    self.run_again()
                kept = paths[left]
                self.assertEqual(rows[kept], self.hf_scalar(
                    "select id from files where filename = ?", (kept,)))
                self.assertEqual(fiemap_extents(kept)[1][1],
                                 fiemap_extents(c)[1][1])

    def test_only_the_copy_is_inline(self):
        """The copy moves to the target's block and stays there."""
        tail = os.urandom(MiB)
        a = self.in_extents(lambda: self.compressed("t/a", FIRST + tail),
                            len(FIRST + tail))
        b = self.inline_first("t/b", tail)
        self.assertEqual(("1", MiB, 0), self.run_fresh())
        self.assertEqual(block_map(a), block_map(b))
        self.assertEqual(("0", 0, 1), self.run_fresh())

    def test_partial_mode_finds_the_data_behind_it(self):
        """With blocks larger than the inline data the search's groups start in
        it; the data behind it is deduped, and not again."""
        same = os.urandom(MiB)
        for bs in ("4K", "128K"):
            with self.subTest(bs=bs):
                a = self.inline_first(f"t/{bs}/a", same, os.urandom(64 * KiB))
                b = self.compressed(f"t/{bs}/b",
                                    FIRST + same + os.urandom(64 * KiB))
                options = ("--dedupe-options=partial", "-b", bs)
                self.drop_hashfile()
                self.dm("-rd", *options, self.path("t", bs))
                self.assertDmOk()
                self.sync()
                # `same` ends one block into a search block of 128K.
                last = 257 if bs == "4K" else 256
                ma, mb = block_map(a), block_map(b)
                self.assertEqual([ma[k] for k in range(1, last)],
                                 [mb[k] for k in range(1, last)])

                self.drop_hashfile()
                self.dm("-rd", *options, self.path("t", bs))
                self.assertDmOk()
                self.sync()
                self.assertEqual(0, self.reclaimed_bytes())
                self.assertEqual((ma, mb), (block_map(a), block_map(b)))
