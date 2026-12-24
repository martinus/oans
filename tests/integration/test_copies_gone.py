"""A file whose whole-file copies are gone is deduped by its extents again (#469).

The dedupe of a whole-file group deletes the extent rows of its members, which no
extent pass looks at. The member left when the others were deleted or rewritten
did not change, so it was never hashed again, and an extent it shares with
another file was never found.
"""

import os

from harness import DuperemoveTest, FILE_FLAGS, requires_reflink

KiB, MiB = 1 << 10, 1 << 20
EXTENTS = FILE_FLAGS["FILE_EXTENT_HASHES"]


@requires_reflink
class CopiesGoneTest(DuperemoveTest):
    def setUp(self):
        super().setUp()
        self.shared = os.urandom(MiB)
        head = os.urandom(128 * KiB)
        self.a = self.copy("t/a", head)
        self.b = self.copy("t/b", head)
        self.sync()
        self.run_dedupe()
        self.assertShared(self.a, self.b)
        self.assertEqual({"a": 0, "b": 0}, self.extent_rows())

    def copy(self, name, head):
        """`head`, a hole, and the extent every file here has."""
        return self.head_and_tail(name, head, self.shared, hole=128 * KiB)

    def run_dedupe(self, *opts):
        self.dm("-dr", self.path("t"), *opts)
        self.assertDmOk()

    def rows(self):
        """A file hashed again gets a new row, so its id changes."""
        return dict(self.hf_query("select filename, id from files"))

    def extent_rows(self):
        return {os.path.basename(n): c for n, c in self.hf_query(
            "select filename, (select count(*) from extents "
            "where fileid = files.id) from files")}

    def claims_extents(self, path):
        return bool(self.hf_scalar("select flags from files where filename = ?",
                                   (path,)) & EXTENTS)

    def assertSettled(self, *opts):
        """Another run hashes nothing and frees nothing."""
        before, freed = self.rows(), self.reclaimed_bytes()
        self.run_dedupe(*opts)
        self.assertEqual(before, self.rows(), "hashed again")
        self.assertEqual(freed, self.reclaimed_bytes())

    def assertTailShared(self, c):
        """c's shared extent, behind its own head, is a's."""
        self.assertShared(self.a, c)

    def test_the_rows_say_what_they_have(self):
        self.assertFalse(self.claims_extents(self.a))
        self.assertSettled()

    def test_a_copy_is_deleted(self):
        """The prune drops b's row after the scan, so the run after it hashes
        a."""
        os.unlink(self.b)
        c = self.copy("t/c", os.urandom(128 * KiB))
        self.sync()
        self.run_dedupe()
        freed = self.reclaimed_bytes()
        self.assertNotShared(self.a, c)
        self.run_dedupe()
        self.assertTailShared(c)
        self.assertGreaterEqual(self.reclaimed_bytes() - freed, len(self.shared))
        self.assertTrue(self.claims_extents(self.a))
        self.assertSettled()

    def test_a_copy_is_rewritten(self):
        with open(self.b, "r+b") as f:
            f.write(os.urandom(128 * KiB))
        self.sync()
        c = self.copy("t/c", os.urandom(128 * KiB))
        self.sync()
        self.run_dedupe()
        self.run_dedupe()
        self.assertTailShared(c)
        self.assertShared(self.a, self.b)
        self.assertSettled()

    def test_a_copy_that_only_got_a_new_time(self):
        """b is hashed again before every run and stays a's copy: a is not."""
        a = self.rows()[self.a]
        for t in range(3):
            os.utime(self.b, (1000 + t, 1000 + t))
            before = self.rows()[self.b]
            self.run_dedupe()
            self.assertNotEqual(before, self.rows()[self.b])
            self.assertEqual(a, self.rows()[self.a])

    def test_a_copy_outside_the_scan(self):
        """The hashfile knows it, though the walk does not come by."""
        os.makedirs(self.path("u"))
        out = self.path("u/b")
        os.rename(self.b, out)
        self.dm("-dr", self.path("t"), self.path("u"))
        self.assertDmOk()
        self.assertSettled()
        self.assertEqual({self.a, out}, set(self.rows()))

    def test_a_file_without_an_extent_to_store(self):
        """A file of preallocated extents has no extent row, alone or not."""
        for name in ("t/z1", "t/z2"):
            with open(self.path(name), "wb") as f:
                os.posix_fallocate(f.fileno(), 0, MiB)
        self.sync()
        self.run_dedupe()
        self.assertFalse(self.claims_extents(self.path("t/z1")))
        os.unlink(self.path("t/z2"))
        self.run_dedupe()
        self.run_dedupe()
        self.assertEqual(0, self.extent_rows()["z1"])
        self.assertTrue(self.claims_extents(self.path("t/z1")))
        self.assertSettled()

    def test_partial_mode_and_pruned_block_hashes(self):
        partial = "--dedupe-options=partial"
        self.run_dedupe(partial)
        self.assertSettled(partial)
        self.dm("--prune-block-hashes")
        self.assertDmOk()
        before = self.rows()
        self.run_dedupe(partial)
        self.assertNotIn(before[self.a], self.rows().values())
        os.unlink(self.b)
        self.run_dedupe(partial)
        self.run_dedupe(partial)
        self.assertTrue(self.claims_extents(self.a))
        self.assertSettled(partial)

    def test_whole_file_runs_leave_it_alone(self):
        whole = "--dedupe-options=only_whole_files"
        os.unlink(self.b)
        self.run_dedupe(whole)
        self.assertSettled(whole)
        self.assertFalse(self.claims_extents(self.a))
        self.run_dedupe()
        self.assertTrue(self.claims_extents(self.a))
        self.assertSettled()


if __name__ == "__main__":
    import unittest
    unittest.main()
