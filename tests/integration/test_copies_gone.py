"""A file whose whole-file copies are gone is deduped by its extents again (#469).

No extent pass looks at the members of a whole-file group, and the dedupe deletes
the extent rows of those it moved. The member left when the others were deleted
or rewritten did not change, so it was never hashed again, and an extent it shares
with another file was never found. The target, and one member that was on its
storage already, keep their rows and need no hashing.
"""

import fcntl
import os
import struct
import subprocess

from harness import (DuperemoveTest, FILE_FLAGS, requires_btrfs,
                     requires_reflink)

KiB, MiB = 1 << 10, 1 << 20
FICLONERANGE = 0x4020940D
EXTENTS = FILE_FLAGS["FILE_EXTENT_HASHES"]
KIND_FLAGS = (EXTENTS | FILE_FLAGS["FILE_BLOCK_HASHES"] |
              FILE_FLAGS["FILE_HASH_KINDS_KNOWN"])
KEPT = FILE_FLAGS["FILE_EXTENTS_KEPT"]
PARTIAL = "--dedupe-options=partial"
WHOLE = "--dedupe-options=only_whole_files"


class DedupedPairTest(DuperemoveTest):
    """a and b, deduped as whole files, and what a run does to their rows: a is
    the target, b was moved."""

    def setUp(self):
        super().setUp()
        self.shared = os.urandom(MiB)
        head = os.urandom(128 * KiB)
        self.a = self.copy("t/a", head)
        self.b = self.copy("t/b", head)
        self.sync()
        self.run_dedupe()
        self.assertShared(self.a, self.b)
        self.assertEqual({"a": 2, "b": 0}, self.extent_rows())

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

    def assertTailShared(self, c, left=None):
        """c's shared extent, behind its own head, is that of the file left."""
        self.assertShared(left or self.a, c)


@requires_reflink
class CopiesGoneTest(DedupedPairTest):
    def test_the_rows_say_what_they_have(self):
        self.assertTrue(self.claims_extents(self.a))
        self.assertFalse(self.claims_extents(self.b))
        self.assertSettled()

    def one_left(self, gone, left):
        """`gone` is deleted. The prune drops its row after the scan, so the next
        run finds the file left alone: it looks at the rows of one that has
        them, and hashes any other. Returns whether it was hashed."""
        os.unlink(gone)
        c = self.copy("t/c", os.urandom(128 * KiB))
        self.sync()
        self.run_dedupe()
        before = self.rows()
        self.assertNotShared(left, c)
        self.run_dedupe()
        self.assertTailShared(c, left)
        self.assertTrue(self.claims_extents(left))
        hashed = before[left] != self.rows()[left]
        self.assertSettled()
        return hashed

    def test_the_target_is_left(self):
        self.assertFalse(self.one_left(self.b, self.a))

    def test_the_moved_copy_is_left(self):
        self.assertTrue(self.one_left(self.a, self.b))

    def test_the_target_is_left_in_partial_mode(self):
        """The hashes of its blocks were there all the time."""
        self.run_dedupe(PARTIAL)
        os.unlink(self.b)
        self.run_dedupe(PARTIAL)
        before = self.rows()
        self.run_dedupe(PARTIAL)
        self.assertEqual(before, self.rows())
        self.assertSettled(PARTIAL)

    def test_a_kept_file_moved_by_somebody_else(self):
        """Its rows name the old place. A dedupe of the group finds that out and
        drops them: kept, they would have an extent culled as shared that is
        not."""
        other = self.path("other")
        self.write("other", b"")
        with open(self.a, "rb") as f, open(other, "wb") as g:
            g.write(f.read())
        self.sync()
        st = os.stat(self.a)
        subprocess.run(["cp", "--reflink=always", "--no-preserve=all", other,
                        self.a], check=True)
        os.utime(self.a, ns=(st.st_atime_ns, st.st_mtime_ns))
        self.write("t/b2", open(other, "rb").read())
        self.sync()
        self.run_dedupe()
        self.assertFalse(self.claims_extents(self.a))
        self.assertEqual(0, self.extent_rows()["a"])

    def moved_away(self, path):
        """Have `path` rewritten in place behind the first hole, with the same
        bytes and its time put back, as a defragmentation does."""
        st = os.stat(path)
        with open(path, "r+b") as f:
            f.seek(256 * KiB)
            f.write(self.shared)
        self.sync()
        os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))

    def fresh_reclaims(self):
        """What a run with a new hashfile frees: 0 if the others left nothing."""
        self.drop_hashfile()
        self.run_dedupe()
        return self.reclaimed_bytes()

    def test_nobody_is_left_on_a_kept_files_old_storage(self):
        """In the run whose prune forgets b, a is alone, and in an old generation.
        c must not be deduped onto it: the next run gives a its turn and moves it
        to d."""
        d = self.copy("t/d", os.urandom(128 * KiB))
        self.sync()
        self.run_dedupe()
        os.unlink(self.b)
        c = self.copy("t/c", os.urandom(128 * KiB))
        self.sync()
        for _ in range(3):
            self.run_dedupe()
        self.assertTailShared(c)
        self.assertTailShared(d)
        self.assertSettled()
        self.assertEqual(0, self.fresh_reclaims())

    def test_a_kept_file_moved_after_the_dedupe(self):
        """Nothing looks at a again until b is gone. c is on the storage a's rows
        name, so by them the two share it."""
        c = self.copy("t/c", os.urandom(128 * KiB))
        with open(self.a, "rb") as f, open(c, "r+b") as g:
            fcntl.ioctl(g, FICLONERANGE, struct.pack(
                "=qQQQ", f.fileno(), 256 * KiB, MiB, 256 * KiB))
        self.sync()
        self.assertTailShared(c)
        self.moved_away(self.a)
        self.assertNotShared(self.a, c)
        os.unlink(self.b)
        for _ in range(3):
            self.run_dedupe()
        self.assertTailShared(c)
        self.assertSettled()
        self.assertEqual(0, self.fresh_reclaims())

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
        before = self.rows()
        self.run_dedupe()
        self.assertEqual(before, self.rows())
        self.assertFalse(self.kept(self.a))
        self.assertSettled()

    def kept(self, path):
        return bool(self.hf_scalar("select flags from files where filename = ?",
                                   (path,)) & KEPT)


@requires_btrfs
class SnapshotsTest(DuperemoveTest):
    """Snapshots are scanned by default, so every file in one is a member of a
    whole-file group. Those that go must not have the live tree read again."""

    N = 4

    def setUp(self):
        super().setUp()
        self.live = self.subvol("live")
        self.shared = os.urandom(MiB)
        for i in range(self.N):
            with open(os.path.join(self.live, f"f{i}"), "wb") as f:
                f.write(os.urandom(MiB + i * 4096))
        for name in ("tail", "tail2"):
            self.with_tail(name)
        self.sync()

    def with_tail(self, name):
        self.head_and_tail(f"live/{name}", os.urandom(128 * KiB), self.shared,
                           hole=128 * KiB)

    def snap(self, i):
        return self.snapshot(self.live, f"snap{i}", readonly=True)

    def drop(self, path):
        self.delete_subvol(path)
        self.assertFalse(os.path.exists(path))

    def live_rows(self):
        return dict(self.hf_query("select filename, id from files where "
                                  "filename like ?", (self.live + "/%",)))

    def sets_of_rows(self):
        """The most files of one content that have extent rows."""
        return self.hf_scalar(
            "select max(n) from (select count(distinct f.id) as n from files f "
            "join extents e on e.fileid = f.id group by f.digest)")

    def run_dedupe(self):
        self.dm("-dr", self.work)
        self.assertDmOk()

    def test_a_snapshot_each_day_and_then_none(self):
        """The live files are hashed once, by the first run, whichever snapshots
        come and go, and no group keeps more than two sets of rows. When the
        last snapshot is gone their extents are looked at."""
        self.run_dedupe()
        ids = self.live_rows()
        self.assertEqual(self.N + 2, len(ids))
        snaps = []
        for day in range(5):
            snaps.append(self.snap(day))
            if len(snaps) > 2:
                self.drop(snaps.pop(0))
            self.run_dedupe()
            self.assertEqual(ids, self.live_rows(), f"hashed on day {day}")
            self.assertLessEqual(self.sets_of_rows(), 2)
        for path in snaps:
            self.drop(path)
        self.with_tail("new")
        self.sync()
        for _ in range(3):
            self.run_dedupe()
            rows = self.live_rows()
            rows.pop(os.path.join(self.live, "new"))
            self.assertEqual(ids, rows)
        self.assertEqual(0, self.hf_scalar(
            f"select count(*) from files where flags & {KEPT}"))

    def test_the_first_run_has_a_snapshot(self):
        """Its copy of a file is the target, the live one on its storage. What
        two live files share is found once the snapshot is gone."""
        snap = self.snap(0)
        self.run_dedupe()
        ids = self.live_rows()
        self.assertEqual(2, self.sets_of_rows())
        self.drop(snap)
        tails = [os.path.join(self.live, n) for n in ("tail", "tail2")]
        self.assertNotShared(*tails)
        for _ in range(3):
            self.run_dedupe()
        self.assertEqual(ids, self.live_rows())
        self.assertShared(*tails)


@requires_reflink
class OlderReleaseTest(DedupedPairTest):
    """The same rows without the bits that say which hashes they have, which
    1.16.1 and older did not know, and without the target's extent rows, which
    those deleted too. (test_hashfile_compat.py has the same from hashfiles such
    releases wrote.)"""

    def forget_kinds(self):
        self.hf_exec("delete from extents where fileid in "
                     f"(select id from files where flags & {KEPT})")
        self.hf_exec("update files set flags = flags & "
                     f"~{KIND_FLAGS | KEPT}")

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
        self.forget_kinds()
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
