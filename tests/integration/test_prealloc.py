"""Files with preallocated (UNWRITTEN) extents, as fallocate() makes them.

A read buffer that touched a preallocated extent used to be filled with zeroes
whole, data and all, so two different files got one digest (#273). Nothing
downstream can tell a wrong digest from a file with no duplicate, so each test
compares against the same bytes written out, which is the digest that is right
by definition.
"""

import os
from harness import (DuperemoveTest, FILE_FLAGS, fiemap_extents,
                     preallocate_past_eof, punch_hole, requires_reflink)

FIEMAP_EXTENT_UNWRITTEN = 0x0800

MiB = 1024 * 1024


class _Prealloc(DuperemoveTest):
    def prealloc(self, relpath, head, gap, length):
        """`head`, then `gap` bytes of hole, then `length` preallocated bytes."""
        p = self.path(relpath)
        with open(p, "wb") as f:
            f.write(head)
            f.flush()
            os.posix_fallocate(f.fileno(), len(head) + gap, length)
        self.sync()
        if not any(flags & FIEMAP_EXTENT_UNWRITTEN
                   for _l, _p, _n, flags in fiemap_extents(p)):
            self.skipTest("no UNWRITTEN extent: the test would prove nothing")
        return p

    def digest(self, name):
        return self.hf_scalar(
            "select hex(digest) from files where filename like ?",
            ("%/" + name,))


class PreallocTest(_Prealloc):
    def test_data_next_to_a_preallocated_tail_is_hashed(self):
        a, b = os.urandom(512 * 1024), os.urandom(512 * 1024)
        self.prealloc("tree/a", a, 0, 512 * 1024)
        self.prealloc("tree/b", b, 0, 512 * 1024)
        self.write("tree/c", a + bytes(512 * 1024))   # a's bytes, written out
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertNotEqual(self.digest("a"), self.digest("b"),
                            "different bytes, different digests")
        self.assertEqual(self.digest("a"), self.digest("c"),
                         "the digest describes the bytes, not zeroes")

    def test_blocks_after_a_preallocated_buffer_stay_on_the_block_grid(self):
        """Preallocated blocks are skipped, not read. With a -b that does not
        divide the 1 MiB buffer, skipping a buffer of them moved every later
        block off the grid a plain read uses, so the data after it was
        hashed at offsets no written-out copy has."""
        bs = 96 * 1024
        head, tail = os.urandom(100 * 1024), os.urandom(512 * 1024)
        p = self.prealloc("tree/a", head, 0, 5 * MiB - len(head))
        with open(p, "r+b") as f:
            f.seek(5 * MiB)
            f.write(tail)
        self.write("tree/c", head + bytes(5 * MiB - len(head)) + tail)
        self.sync()
        self.scan(self.path("tree"), "-b", "96K",
                  "--dedupe-options=partial")
        self.assertDmOk()

        def blocks(name):
            return set(self.hf_query(
                "select b.loff, hex(b.digest) from blocks b join files f "
                "on f.id = b.fileid where f.filename like ?", ("%/" + name,)))

        a, c = blocks("a"), blocks("c")
        self.assertTrue(any(loff >= 5 * MiB for loff, _d in a),
                        "the data after the preallocated extent was hashed")
        self.assertEqual(set(), {loff for loff, _d in a if loff % bs},
                         "every block on the -b grid")
        self.assertLessEqual(a, c, "the same blocks as the written-out copy")

    def test_data_before_a_hole_and_a_preallocated_extent_is_hashed(self):
        """On a hole, the next extent can start far past the buffer: it must
        not decide what the buffer holds."""
        a, b = os.urandom(64 * 1024), os.urandom(64 * 1024)
        gap = 8 * MiB - len(a)
        self.prealloc("tree/a", a, gap, MiB)
        self.prealloc("tree/b", b, gap, MiB)
        self.make_sparse("tree/c", a, gap, bytes(MiB))
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertNotEqual(self.digest("a"), self.digest("b"))
        self.assertEqual(self.digest("a"), self.digest("c"))

    def test_a_row_from_an_older_binary_is_rechecked_once(self):
        """An unchanged file is never hashed again, so a hashfile written
        before the fix would keep its wrong digests. A row without
        FILE_UNWRITTEN_CHECKED (0x4) is rehashed if the file has a
        preallocated extent, and only marked otherwise."""
        self.prealloc("tree/a", os.urandom(512 * 1024), 0, 512 * 1024)
        self.mkrand("tree/plain", 256 * 1024)
        self.scan(self.path("tree"))
        self.assertDmOk()
        right = self.digest("a")
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from files where not (flags & 4)"),
            "every file this binary hashes carries the bit")

        # What an older binary leaves behind: no bit, and a digest nobody
        # checks again. The plain file gets one too, to show it is not rehashed.
        wrong = "00" * 16
        self.hf_exec("update files set flags = flags & ~4, "
                     f"digest = x'{wrong}'")
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(right, self.digest("a"), "rehashed")
        self.assertEqual(wrong.upper(), self.digest("plain"),
                         "no preallocated extent: marked, not rehashed")
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from files where not (flags & 4)"),
            "both rows are marked, so the next run asks nothing")


class ZeroRunTest(_Prealloc):
    """The same zeroes written out, preallocated and as a hole."""

    # Each file is built for its physical shape; see DuperemoveTest.serial.
    serial = True

    # One content, 1 MiB of zeroes at the head, in the middle and at the end,
    # and every way to store such a run. "mixed" is preallocated in its first
    # half and a hole in its second.
    RUN = MiB
    KINDS = ("written", "preallocated", "hole", "mixed")

    def zero_run_twins(self):
        """tree/<kind>-<n> for each place and kind, all with the same bytes;
        returns the names. Skips when a layout did not come out."""
        d1, d2 = os.urandom(MiB), os.urandom(MiB)
        content = bytes(self.RUN) + d1 + bytes(self.RUN) + d2 + bytes(self.RUN)
        names = ["dense"]
        self.write("tree/dense", content)
        for place, at in (("head", 0), ("middle", 2 * MiB), ("tail", 4 * MiB)):
            for kind in self.KINDS[1:]:
                p = self.write(f"tree/{kind}-{place}", content)
                with open(p, "r+b") as f:
                    os.fsync(f.fileno())
                    punch_hole(f.fileno(), at, self.RUN)
                    if kind != "hole":
                        os.posix_fallocate(
                            f.fileno(), at,
                            self.RUN if kind == "preallocated"
                            else self.RUN // 2)
                names.append(f"{kind}-{place}")
        self.sync()
        for name in names[1:]:
            recs = fiemap_extents(self.path("tree", name))
            unwritten = sum(n for _l, _p, n, fl in recs
                            if fl & FIEMAP_EXTENT_UNWRITTEN)
            want = {"hole": 0, "mixed": self.RUN // 2,
                    "preallocated": self.RUN}[name.split("-")[0]]
            if unwritten != want or sum(r[2] for r in recs) - want > 4 * MiB:
                self.skipTest(f"{name} did not get its layout: {recs}")
        return names

    def test_zeroes_have_one_digest_however_they_are_stored(self):
        """A hole used to go into the digest as its offset and length, and a
        preallocated extent as zeroes, so equal files never formed a group."""
        names = self.zero_run_twins()
        self.scan(self.path("tree"))
        self.assertDmOk()
        digests = {n: self.digest(n) for n in names}
        self.assertNotIn(None, digests.values())
        self.assertEqual(1, len(set(digests.values())), digests)

    def test_rows_with_a_hole_in_their_digest_are_rehashed_once(self):
        """An older binary's row is rehashed if the file has a whole block of
        hole, and only marked otherwise. Either way it says afterwards what a
        new one says, which hashes it has included."""
        names = self.zero_run_twins()
        self.scan(self.path("tree"))
        self.assertDmOk()
        right = self.digest("dense")
        wrong = "00" * 16
        flags = "select filename, flags from files order by 1"
        new = self.hf_query(flags)
        older = (FILE_FLAGS["FILE_UNWRITTEN_CHECKED"] |
                 FILE_FLAGS["FILE_EOF_EXTENT_CHECKED"] |
                 FILE_FLAGS["FILE_HOLE_EXTENT_CHECKED"])
        self.hf_exec(f"update files set flags = {older}, digest = x'{wrong}'")
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(
            {n: right if n.startswith(("hole", "mixed")) else wrong
             for n in names},
            {n: self.digest(n) for n in names},
            "only the files with a hole were hashed again")
        self.assertEqual(new, self.hf_query(flags),
                         "every row is marked, so the next run asks nothing")


@requires_reflink
class PreallocPastEofTest(DuperemoveTest):
    """The extent holding EOF runs to the end of its block, past the file size.

    That overshoot was allowed for only when the extent was FIEMAP_EXTENT_LAST.
    A preallocated extent past EOF (`fallocate -n`, as journald and download
    clients do) follows it, so it is not LAST: the scan never reached the
    extent's end and stored no row for it, and the extent pass could never
    dedupe it. Nothing said so.
    """
    # Asserts on the physical layout of the shared tail.
    serial = True

    TAIL = 10000            # not a block multiple: the extent runs past EOF

    def preallocate_after(self, p, size):
        with open(p, "r+b") as f:
            f.flush()
            os.fsync(f.fileno())
            preallocate_past_eof(f.fileno(), size + 16 * 1024, MiB)
        self.sync()
        recs = fiemap_extents(p)
        if not any(fl & FIEMAP_EXTENT_UNWRITTEN for _l, _p, _n, fl in recs):
            self.skipTest("no UNWRITTEN extent: the test would prove nothing")
        tail = [(l, n) for l, _p, n, fl in recs
                if not fl & FIEMAP_EXTENT_UNWRITTEN and l < size < l + n]
        if not tail:
            self.skipTest("no data extent runs past EOF here")
        return tail[0]

    def test_the_extent_holding_eof_gets_its_row(self):
        p = self.mkrand("tree/a", self.TAIL)
        tail = self.preallocate_after(p, self.TAIL)
        self.scan(self.path("tree"))
        self.assertDmOk()
        rows = set(self.hf_query("select loff, len from extents"))
        self.assertIn(tail, rows, "the data extent before the preallocated "
                      "one is stored")

    def test_a_row_from_an_older_binary_gets_the_missing_extent(self):
        """An unchanged file is never hashed again, so a row an older binary
        wrote would lack the extent for good. A row without
        FILE_EOF_EXTENT_CHECKED (0x8) is rehashed if its EOF extent has a
        record after it, and only marked otherwise."""
        p = self.mkrand("tree/a", self.TAIL)
        tail = self.preallocate_after(p, self.TAIL)
        self.mkrand("tree/plain", self.TAIL)
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from files where not (flags & 8)"),
            "every file this binary hashes carries the bit")

        # What 1.13 leaves behind: the #273 bit, no extent row, no 0x8.
        self.hf_exec("delete from extents where loff = ? and fileid = "
                     "(select id from files where filename like '%/a')",
                     (tail[0],))
        self.hf_exec("update files set flags = flags & ~8")
        # The plain file gets a digest nobody checks again, to show it is not
        # rehashed.
        plain = ("select hex(e.digest) from extents e join files f on "
                 "f.id = e.fileid where f.filename like '%/plain'")
        self.hf_exec(f"update extents set digest = x'00' "
                     f"where hex(digest) in ({plain})")
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertIn(tail, set(self.hf_query("select loff, len from extents")),
                      "rehashed")
        self.assertEqual([("00",)], self.hf_query(plain),
                         "no record after its EOF extent: marked, not rehashed")
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from files where not (flags & 8)"),
            "both rows are marked, so the next run asks nothing")

    def test_two_such_tails_are_deduped(self):
        """Different heads, so only the extent pass can share the tails."""
        tail = os.urandom(self.TAIL)
        head, hole = 64 * 1024, 64 * 1024
        size = head + hole + self.TAIL
        a = self.make_sparse("tree/a", os.urandom(head), hole, tail)
        b = self.make_sparse("tree/b", os.urandom(head), hole, tail)
        self.preallocate_after(a, size)
        self.preallocate_after(b, size)
        before = self.tree_digest(self.path("tree"))
        self.assertNotShared(a, b)
        self.dedupe(self.path("tree"))
        self.assertDmOk()
        self.sync()
        # Not assertShared(): btrfs may split the tail, and the piece wholly
        # inside the file was deduped before the fix as well.
        self.assertEqual(self.eof_physical(a, size),
                         self.eof_physical(b, size),
                         "the extents holding EOF were deduped")
        self.assertEqual(before, self.tree_digest(self.path("tree")))

    def eof_physical(self, p, size):
        return [ph for l, ph, n, _fl in fiemap_extents(p)
                if l < size <= l + n]


class UnflushedTest(DuperemoveTest):
    # Any other test's run syncfs()es the whole scratch (_settle_scratch),
    # which would flush this file before the scan and pass it vacuously.
    serial = True
    digest = PreallocTest.digest

    def test_unflushed_data_over_a_preallocated_extent_is_hashed(self):
        """Data written into a preallocated range is not on disk until it is
        flushed, and until then the extent can still read as UNWRITTEN to an
        unsynced fiemap - while a read() returns the data. On XFS the same
        state also comes from writeback in flight. The scan used to fake that
        data as zeroes (the flaky crafted-name test on the xfs leg)."""
        a = os.urandom(MiB)
        p = self.path("tree/a")
        with open(p, "wb") as f:
            os.posix_fallocate(f.fileno(), 0, len(a))
            f.write(a)
        if not any(flags & FIEMAP_EXTENT_UNWRITTEN for _l, _p, _n, flags
                   in fiemap_extents(p, sync=False)):
            self.skipTest("the unflushed data does not map as UNWRITTEN "
                          "here (btrfs reports it DELALLOC)")
        self.write("tree/c", a)
        self.dm("-r", self.path("tree"), settle=False)
        self.assertDmOk()
        a_digest, c_digest = self.digest("a"), self.digest("c")
        # Two missing rows would compare equal too.
        self.assertIsNotNone(a_digest, "a was hashed")
        self.assertIsNotNone(c_digest, "c was hashed")
        self.assertEqual(c_digest, a_digest,
                         "the digest describes the bytes, not zeroes")
