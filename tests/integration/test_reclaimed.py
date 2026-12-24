"""What a run says it reclaimed, and what it does not read to get there.

test_convergence.py holds the figure to the disk for one tree of many layouts.
These are the shapes it does not have: groups that overlap (partial mode), run
by one thread and by many; sparse files far larger than any disk; and a target
whose last block changed its length after the scan.
"""

import os
import time
import unittest

from harness import (DuperemoveTest, files_share, physical_footprint,
                     requires_reflink)

KiB = 1 << 10
MiB = 1 << 20
TiB = 1 << 40
PiB = 1 << 50


@requires_reflink
class ReclaimedTest(DuperemoveTest):
    # The figures are measured on the physical layout; see
    # DuperemoveTest.serial.
    serial = True

    def _write_synced(self, path, *parts):
        """Each part in an extent of its own."""
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            for part in parts:
                f.write(part)
                f.flush()
                os.fsync(f.fileno())

    def _sparse(self, path, size, *data):
        """A hole of `size` bytes but for `data`, pairs of offset and bytes."""
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.truncate(size)
            for off, d in data:
                f.seek(off)
                f.write(d)

    def _dedupe(self, tree, *args):
        """Dedupe `tree`; the bytes this run reported and the bytes freed."""
        self.sync()
        before = physical_footprint(tree)
        # The figure is the hashfile's total over all its runs.
        earlier = (self.reclaimed_bytes()
                   if os.path.exists(self.hf) else 0)
        self.dm("-rd", *args, tree, timeout=60)
        self.assertDmOk()
        self.sync()
        return self.reclaimed_bytes() - earlier, before - physical_footprint(tree)

    # -- groups that overlap ------------------------------------------------

    def _self_similar(self, tree):
        """Six files of one 64 KiB block, eight times over, and a tail."""
        block = os.urandom(64 * KiB)
        for i in range(6):
            self._write_synced(f"{tree}/f{i}", *[block] * 8,
                               os.urandom(4 * KiB))

    def test_overlapping_groups_count_storage_once(self):
        # Partial mode finds the block at every offset, in groups that have
        # most of their bytes in common. Each counted its own: up to several
        # times what the whole tree held, but only on some layouts of the
        # blocks, so what pins this is test_run_dedupe.c.
        for threads in ("1", "8"):
            with self.subTest(threads=threads):
                self.drop_hashfile()
                tree = self.path(f"similar{threads}")
                self._self_similar(tree)
                self.sync()
                held = physical_footprint(tree)
                reported, freed = self._dedupe(
                    tree, "--dedupe-options=partial", "-b", "4K",
                    f"--dedupe-threads={threads}")
                # 2.6 to 2.9 MiB as a rule. Where neighbouring extents of a
                # file land next to each other they are one record, and each
                # length found twice keeps a copy: 2 MiB with four of them.
                self.assertGreater(freed, MiB)
                # Not `freed`: a block counts though the target of an earlier
                # group still has it (the man page, OUTPUT). But only once.
                self.assertLessEqual(reported, held)
                self.assertGreater(reported, freed // 2)

    def test_a_group_inside_another_counts_once(self):
        # b is a copy of a; c only starts like it. b's first half is in both
        # groups, and with several threads they run at once. Scanned by a run
        # of its own: one that also dedupes queues the two groups apart, and
        # never counted twice. Four such sets, as it is a race.
        for threads in ("1", "4"):
            with self.subTest(threads=threads):
                self.drop_hashfile()
                tree = self.path(f"inside{threads}")
                for i in range(4):
                    half = os.urandom(2 * MiB)
                    rest = os.urandom(2 * MiB)
                    self._write_synced(f"{tree}/a{i}", half + rest)
                    self._write_synced(f"{tree}/b{i}", half + rest)
                    self._write_synced(f"{tree}/c{i}",
                                       half + os.urandom(2 * MiB))
                self.scan(tree, "--dedupe-options=partial")
                self.assertDmOk()
                reported, freed = self._dedupe(
                    tree, "--dedupe-options=partial",
                    f"--dedupe-threads={threads}")
                self.assertEqual(4 * 6 * MiB, freed)
                self.assertEqual(freed, reported)

    # -- sparse files -------------------------------------------------------

    def test_holes_cost_no_time(self):
        # 16 TiB, of which 384 KiB are data. Compared 32 MiB at a time, as it
        # was, the holes alone take hours.
        tree = self.path("sparse")
        head, mid, tail = (os.urandom(128 * KiB) for _ in range(3))
        size = 16 * TiB
        for name in "ab":
            self._sparse(f"{tree}/{name}", size, (0, head), (5 * TiB, mid),
                         (size - len(tail), tail))
        start = time.monotonic()
        reported, freed = self._dedupe(tree)
        self.assertLess(time.monotonic() - start, 30)
        self.assertEqual(384 * KiB, freed)
        self.assertEqual(freed, reported)
        self.assertEqual((0, 0), self._dedupe(tree))

    def test_files_past_a_pebibyte_do_not_stop_the_run(self):
        # Legal sizes, up to 8 EiB, and more than 2^63 bytes of copies. The
        # check on a group's work aborted before the small pair's turn.
        tree = self.path("huge")
        small, data = os.urandom(70000), os.urandom(64 * KiB)
        self.write("huge/small_a", small)
        self.write("huge/small_b", small)
        for name in "abc":
            self._sparse(f"{tree}/hole_{name}", 7 * 1024 * PiB)
            self._sparse(f"{tree}/data_{name}", PiB + 4 * KiB, (PiB, data[:4096]))
        self.sync()
        self.dm("-rd", tree, timeout=60)
        self.assertDmOk()
        self.sync()
        self.assertTrue(files_share(f"{tree}/small_a", f"{tree}/small_b"))
        self.assertTrue(files_share(f"{tree}/data_a", f"{tree}/data_c"))
        # Reads --json too, which adds the sizes up.
        self.assertEqual((0, 0), self._dedupe(tree))

    def test_zeros_on_disk_go_to_a_hole(self):
        # a is the target, and has no extent to compare: every run counted
        # the whole length as freed.
        tree = self.path("zeros")
        self._sparse(f"{tree}/a", 4 * MiB)
        self._write_synced(f"{tree}/b", bytes(4 * MiB))
        for expect in 4 * MiB, 0:
            self.drop_hashfile()
            self.scan(tree)
            self.assertDmOk()
            # Whether a hole and zeros get one digest is the scan's business.
            self.hf_exec("update files set digest = (select digest from files"
                         " where filename like '%/a')")
            # Not against the footprint: zeros may be compressed.
            self.assertEqual(expect, self._dedupe(tree)[0])
            self.assertEqual(0, os.stat(f"{tree}/b").st_blocks)

    # -- a last block that changed its length ------------------------------

    def _tails(self, tree):
        """Four files with only their last extent in common, less than a block
        long, scanned; their paths, the target (the lowest id) first."""
        tail = os.urandom(3005)
        for name in "abcd":
            self.head_and_tail(f"{tree}/{name}", os.urandom(16 * KiB), tail)
        self.scan(self.path(tree))
        self.assertDmOk()
        return [row[0] for row in self.hf_query(
            "select filename from files order by id")]

    def _dedupe_stored(self):
        """Dedupe the stored groups, without a look at their tree."""
        empty = self.path("empty")
        os.makedirs(empty, exist_ok=True)
        self.sync()
        self.dm("-rd", empty, timeout=60)
        self.assertDmOk()
        self.sync()

    def test_a_target_that_shrank_is_left_out(self):
        # Its range ends at EOF and the others' do not: the kernel shares
        # nothing and reports it all, on this run and every later one.
        target, *rest = self._tails("shrunk")
        os.truncate(target, os.path.getsize(target) - 400)
        self._dedupe_stored()
        for path in rest[1:]:
            self.assertTrue(files_share(rest[0], path), path)
        self.assertFalse(files_share(target, rest[0]))
        self.assertEqual(2 * 4 * KiB, self.reclaimed_bytes())

    def test_a_destination_that_grew_is_settled_by_one_run(self):
        first, *rest = self._tails("grown")
        with open(rest[2], "ab") as f:
            f.write(bytes(400))
        self._dedupe_stored()
        self.assertTrue(files_share(first, rest[0]))
        self.assertTrue(files_share(first, rest[1]))
        self.assertEqual(2 * 4 * KiB, self.reclaimed_bytes())
        self.assertEqual([(0,)], self.hf_query(
            "select count(*) from files where filename = ?", (rest[2],)))
        # Tried again, it would be in a group once more.
        self._dedupe_stored()
        self.assertReclaimedNothing()
        self.assertEqual(2 * 4 * KiB, self.reclaimed_bytes())

    def test_a_last_partial_block_counts_as_a_block(self):
        tree = self.path("small")
        for i in range(50):
            data = os.urandom(5000)
            self.write(f"small/a{i}", data)
            self.write(f"small/b{i}", data)
        reported, freed = self._dedupe(tree)
        self.assertEqual(50 * 8 * KiB, freed)
        self.assertEqual(freed, reported)


if __name__ == "__main__":
    unittest.main()
