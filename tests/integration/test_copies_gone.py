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
KIND_FLAGS = (EXTENTS | FILE_FLAGS["FILE_BLOCK_HASHES"] |
              FILE_FLAGS["FILE_HASH_KINDS_KNOWN"])
PARTIAL = "--dedupe-options=partial"
WHOLE = "--dedupe-options=only_whole_files"


class DedupedPairTest(DuperemoveTest):
    """a and b, deduped as whole files, and what a run does to their rows."""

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


@requires_reflink
class CopiesGoneTest(DedupedPairTest):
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
        """With nothing of a's: what b kept, c would be deduped onto."""
        self.write("t/b", os.urandom(MiB))
        self.sync()
        c = self.copy("t/c", os.urandom(128 * KiB))
        self.sync()
        self.run_dedupe()
        self.run_dedupe()
        self.assertTailShared(c)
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

    def test_a_copy_that_is_replaced_before_every_run(self):
        """With the same content, through a temporary file and rename(), as
        rsync and package managers do. The listing's snapshot is refreshed while
        the new file waits to be hashed (after 10 s of a longer scan)."""
        content = os.urandom(32 * MiB)
        keep, new = self.path("t/keep"), self.path("t/new")
        self.write("t/keep", content)
        self.write("t/new", content)
        self.sync()
        self.run_dedupe()
        for victim, other in [(new, keep), (keep, new)] * 2:
            self.write("t/tmp", content)
            self.sync()
            os.rename(self.path("t/tmp"), victim)
            before = self.rows()
            self.dm("-dr", self.path("t"),
                    env={"DUPEREMOVE_LISTING_REFRESH": "1"})
            self.assertDmOk()
            after = self.rows()
            self.assertNotEqual(before[victim], after[victim])
            self.assertEqual(before[other], after[other])
            self.assertShared(keep, new)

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
        self.run_dedupe(PARTIAL)
        self.assertSettled(PARTIAL)
        self.dm("--prune-block-hashes")
        self.assertDmOk()
        before = self.rows()
        self.run_dedupe(PARTIAL)
        self.assertNotIn(before[self.a], self.rows().values())
        os.unlink(self.b)
        self.run_dedupe(PARTIAL)
        self.run_dedupe(PARTIAL)
        self.assertTrue(self.claims_extents(self.a))
        self.assertSettled(PARTIAL)

    def test_whole_file_runs_leave_it_alone(self):
        os.unlink(self.b)
        self.run_dedupe(WHOLE)
        self.assertSettled(WHOLE)
        self.assertFalse(self.claims_extents(self.a))
        self.run_dedupe()
        self.assertTrue(self.claims_extents(self.a))
        self.assertSettled()


@requires_reflink
class OlderReleaseTest(DedupedPairTest):
    """The same rows without the bits that say which hashes they have, which
    1.16.1 and older did not know. (test_hashfile_compat.py has the same from
    hashfiles such releases wrote.)"""

    def forget_kinds(self):
        self.hf_exec(f"update files set flags = flags & ~{KIND_FLAGS}")

    def hashed(self, *opts):
        """The names of the files a run hashes."""
        before = self.rows()
        self.run_dedupe(*opts)
        return sorted(os.path.basename(n) for n, i in self.rows().items()
                      if before.get(n) != i)

    def assertHashed(self, names, *opts):
        """... by the first run after the upgrade, and none by the next."""
        self.forget_kinds()
        self.assertEqual(names, self.hashed(*opts))
        self.assertEqual([], self.hashed(*opts))

    def test_files_with_their_copies_are_left_alone(self):
        self.write("t/single", os.urandom(MiB))
        self.sync()
        self.run_dedupe()
        self.assertHashed([])
        self.assertFalse(self.claims_extents(self.a))
        self.assertTrue(self.claims_extents(self.path("t/single")))

    def test_a_copy_deleted_after_the_upgrade(self):
        self.assertHashed([])
        os.unlink(self.b)
        c = self.copy("t/c", os.urandom(128 * KiB))
        self.sync()
        self.assertEqual(["c"], self.hashed())
        self.assertEqual(["a"], self.hashed())
        self.assertTailShared(c)
        self.assertSettled()

    def test_a_copy_the_older_release_forgot(self):
        """Its row is gone at the upgrade: the first run hashes a."""
        os.unlink(self.b)
        c = self.copy("t/c", os.urandom(128 * KiB))
        self.sync()
        self.run_dedupe()
        self.assertNotShared(self.a, c)
        self.assertHashed(["a"])
        self.assertTailShared(c)

    def test_a_copy_outside_the_scan(self):
        os.makedirs(self.path("u"))
        os.rename(self.b, self.path("u/b"))
        self.dm("-dr", self.path("t"), self.path("u"))
        self.assertDmOk()
        self.assertHashed([])

    def test_a_pair_not_deduped_yet(self):
        """It has its extent hashes."""
        self.mkdup("t/new1", "t/new2", MiB)
        self.sync()
        self.dm("-r", self.path("t"))
        self.assertDmOk()
        self.forget_kinds()
        self.dm("-r", self.path("t"))
        self.assertDmOk()
        self.assertTrue(self.claims_extents(self.path("t/new1")))
        self.assertFalse(self.claims_extents(self.a))

    def test_files_without_a_row_to_go_by(self):
        """Nothing tells what an older release computed for a file whose hashes
        have no rows, so it is hashed again, once: zeroes for the block hashes
        under --skip-zeroes, preallocated extents for the extent hashes."""
        self.write("t/zeroes", bytes(MiB))
        with open(self.path("t/prealloc"), "wb") as f:
            os.posix_fallocate(f.fileno(), 0, 2 * MiB)
        self.sync()
        self.run_dedupe("--skip-zeroes")
        self.assertHashed(["prealloc"], "--skip-zeroes")
        self.run_dedupe("--skip-zeroes", PARTIAL)
        self.assertHashed(["prealloc", "zeroes"], "--skip-zeroes", PARTIAL)

    def test_a_switch_of_the_dedupe_options(self):
        self.write("t/single", os.urandom(MiB))
        self.sync()
        self.run_dedupe()
        self.assertHashed([], WHOLE)
        self.assertEqual([], self.hashed())
        self.assertHashed(["a", "b", "single"], PARTIAL)
        self.assertEqual([], self.hashed())

    def test_files_an_only_whole_files_run_hashed(self):
        """They have no extent hashes either: the pair stands, as any pair."""
        self.write("t/single", os.urandom(MiB))
        self.sync()
        os.unlink(self.hf)
        self.run_dedupe(WHOLE)
        self.assertHashed([], WHOLE)
        self.assertHashed(["single"])

    def test_a_hashfile_no_dedupe_touched(self):
        os.unlink(self.hf)
        self.dm("-qr", self.path("t"))
        self.assertDmOk()
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from sqlite_master "
            "where name = 'idx_files_digest_size'"))
        before = self.rows()
        self.forget_kinds()
        self.dm("-qr", self.path("t"))
        self.assertDmOk()
        self.assertEqual(before, self.rows())
        self.assertTrue(self.claims_extents(self.a))
        self.assertHashed([])


if __name__ == "__main__":
    import unittest
    unittest.main()
