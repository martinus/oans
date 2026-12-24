"""Sparse files, holes, unaligned tails, and empty/zero files."""

import errno
import os
from harness import (DuperemoveTest, FILE_FLAGS, fiemap_extents, physical_footprint,
                     requires_reflink)

MiB = 1024 * 1024


class SparseTest(DuperemoveTest):
    def test_make_sparse_really_punches_a_hole(self):
        """The gap is in the extent map, not merely skipped by the writer.

        Seeking over a gap leaves a hole on btrfs and ext4, but XFS reserves
        blocks past the end of a buffered extending write - for these sizes,
        about the size of the gap - so the gap can come back mapped and the
        file has no hole at all on half the CI matrix. Every other assertion in
        this file would then pass by not being about anything (#242).

        SEEK_HOLE/SEEK_DATA ask the kernel what the map really is, which is the
        only way to tell a punched hole from a gap the filesystem filled in.
        """
        head, hole, tail = 65536, 131072, 40000
        p = self.make_sparse("tree/sp", os.urandom(head), hole, os.urandom(tail))
        self.sync()
        with open(p, "rb") as f:
            fd = f.fileno()
            self.assertEqual(head, os.lseek(fd, 0, os.SEEK_HOLE),
                             "the hole begins where the head ends")
            self.assertEqual(head + hole, os.lseek(fd, head, os.SEEK_DATA),
                             "and ends where the tail begins")
        self.assertEqual(head + hole + tail, os.stat(p).st_size,
                         "punching kept the file size")

    def test_a_punch_that_fails_is_raised_not_swallowed(self):
        """The test above can only fail on XFS - btrfs and ext4 leave a hole
        whether or not anything punched - so this pins the other half of the
        guarantee, which every filesystem can show: a punch that did not happen
        must not pass for one. tests/unit/fixtures.h can ignore the return
        value because it aborts on the following ftruncate anyway; here the
        file would simply come back without its hole and nothing would say so.
        """
        from harness import punch_hole
        p = self.write("tree/ro", os.urandom(65536))
        fd = os.open(p, os.O_RDONLY)           # fallocate needs it writable
        try:
            with self.assertRaises(OSError) as caught:
                punch_hole(fd, 0, 4096)
        finally:
            os.close(fd)
        self.assertEqual(errno.EBADF, caught.exception.errno)

    def test_sparse_file_scans(self):
        self.make_sparse("tree/sp", os.urandom(65536), 131072, os.urandom(40000))
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(1, self.hf_count("files"))
        self.assertGreater(self.hf_count("extents"), 0, "sparse file has recorded extents")

    def test_sparse_identical_same_digest(self):
        head, tail = os.urandom(65536), os.urandom(40000)
        self.make_sparse("tree/a", head, 131072, tail)
        self.make_sparse("tree/b", head, 131072, tail)   # identical, independent
        self.scan(self.path("tree"))
        self.assertDmOk()
        da = self.hf_scalar("select quote(digest) from files where filename like '%/a'")
        db = self.hf_scalar("select quote(digest) from files where filename like '%/b'")
        self.assertEqual(da, db, "identical sparse files share a digest")

    def test_empty_files(self):
        self.write("tree/empty1", b"")
        self.write("tree/empty2", b"")
        self.mkrand("tree/data", 8000)
        self.scan(self.path("tree"))
        self.assertDmOk()
        # Whether empty files get a row is a policy detail; the invariant that
        # matters is a clean run with the non-empty file recorded.
        self.assertEqual(
            1, self.hf_scalar("select count(*) from files where filename like '%/data'"),
            "non-empty file recorded")

    def test_trailing_hole_scans(self):
        # A file whose last extent ends before EOF (data then a big hole).
        # FIEMAP omits the hole, so walking extents past the last one used to
        # error ("unable to get extent") and abandon the file (upstream #374).
        self.make_trailing_hole("tree/th", os.urandom(200000), 4 * 1024 * 1024)
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertNotIn("unable to get extent", self.out)
        self.assertNotIn("changed", self.out)
        self.assertEqual(1, self.hf_count("files"), "trailing-hole file recorded")
        self.assertEqual(
            0, self.hf_scalar("select count(*) from files where digest is null"),
            "trailing-hole file digested (not abandoned)")

    def test_trailing_hole_to_unaligned_eof_scans(self):
        # Same as above but with an EOF that is NOT block-aligned, the shape of
        # a real sparse torrent stub. The scan floored the hole run to
        # a block, so the final partial block was never consumed and the file
        # was reported "changed while hashing" and skipped, forever.
        self.make_trailing_hole("tree/th", os.urandom(200000),
                                4 * 1024 * 1024 + 91943)
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertNotIn("changed", self.out)
        self.assertEqual(1, self.hf_count("files"),
                         "unaligned trailing-hole file recorded")
        self.assertEqual(
            0, self.hf_scalar("select count(*) from files where digest is null"),
            "unaligned trailing-hole file digested (not abandoned)")

    def test_hole_only_file_unaligned_eof(self):
        # The same flooring bug with no data at all: a fully sparse file whose
        # size is not a multiple of the block size.
        self.make_trailing_hole("tree/hole", b"", 8 * 1024 * 1024 + 1)
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertNotIn("changed", self.out)
        self.assertEqual(1, self.hf_count("files"), "hole-only file recorded")
        self.assertEqual(
            0, self.hf_scalar("select count(*) from files where digest is null"),
            "hole-only file still digested")

    @requires_reflink
    def test_a_sparse_file_dedupes_with_its_dense_copy(self):
        """`cp --sparse=never`, a restore, an rsync without -S: the same bytes
        with the zeroes written out. The hole was in the digest as a hole, so
        the two never formed a group."""
        head, tail = os.urandom(512 * 1024), os.urandom(512 * 1024)
        a = self.make_sparse("tree/a", head, 1024 * 1024, tail)
        b = self.write("tree/b", head + bytes(1024 * 1024) + tail)
        self.sync()
        before = self.tree_digest(self.path("tree"))
        # Not the extent pass, which could match the heads by themselves.
        self.dedupe(self.path("tree"), "--dedupe-options=only_whole_files")
        self.assertDmOk()
        self.sync()
        self.assertShared(a, b, "a sparse file and its dense copy")
        self.assertEqual(before, self.tree_digest(self.path("tree")))

    @requires_reflink
    def test_trailing_hole_dedupes_and_preserves_data(self):
        data = os.urandom(240000)
        a = self.make_trailing_hole("tree/a", data, 8 * 1024 * 1024)
        b = self.make_trailing_hole("tree/b", data, 8 * 1024 * 1024)
        self.sync()
        before = open(a, "rb").read()

        self.dedupe(self.path("tree"))
        self.assertDmOk()
        self.sync()

        self.assertShared(a, b, "identical trailing-hole files dedupe")
        self.assertEqual(before, open(a, "rb").read(), "data intact after dedupe")

    def test_large_hole_only_file(self):
        # A big fully-sparse file (issue #87: `truncate -s 1T`) maps no extents,
        # so it must record no extents and hash no blocks, yet still be digested.
        # Before the hole-skip it read and hashed every zero byte (ETA minutes);
        # this much of it is not even hashed as zeroes (HASH_ZERO_MAX), which
        # would take most of a minute.
        p = self.write("tree/hole", b"")
        os.truncate(p, 1 << 40)
        self.dm("-r", self.path("tree"), timeout=20)
        self.assertDmOk()
        self.assertEqual(1, self.hf_count("files"), "hole-only file recorded")
        self.assertEqual(0, self.hf_count("extents"), "no extents stored for a hole")
        self.assertEqual(
            0, self.hf_scalar("select count(*) from files where digest is null"),
            "hole-only file still digested")

    def test_a_disk_image_with_many_long_holes_is_not_hashed_as_zeroes(self):
        """A little data every 8 GiB, as a filesystem in an image has: no hole
        is long by itself, but together they are a minute of hashing."""
        p = self.write("tree/image", b"")
        with open(p, "r+b") as f:
            os.truncate(p, 1 << 40)
            for at in range(0, 1 << 40, 8 << 30):
                f.seek(at)
                f.write(b"superblock")
        self.dm("-r", self.path("tree"), timeout=20)
        self.assertDmOk()
        self.assertIsNotNone(self.hf_scalar("select digest from files"))

    def test_interior_hole_layout_distinct_digest(self):
        # Same data blocks, same size, different hole placement: different
        # bytes. Skipping the holes must not collapse these to one digest
        # (issue #87).
        block = 131072
        A, B = os.urandom(65536), os.urandom(65536)

        p = self.path("tree/p")            # A . . B  (holes in the middle/tail)
        with open(p, "wb") as f:
            f.write(A); f.seek(3 * block); f.write(B)
        os.truncate(p, 4 * block)

        q = self.path("tree/q")            # A B . .  (holes at the tail)
        with open(q, "wb") as f:
            f.write(A); f.seek(block); f.write(B)
        os.truncate(q, 4 * block)

        self.scan(self.path("tree"))
        self.assertDmOk()
        dp = self.hf_scalar("select quote(digest) from files where filename like '%/p'")
        dq = self.hf_scalar("select quote(digest) from files where filename like '%/q'")
        self.assertNotEqual(dp, dq, "different sparse layout -> different digest")

    def test_unaligned_sizes(self):
        self.mkrand("tree/a", 131072 + 1)
        self.mkrand("tree/b", 262144 + 4095)
        self.mkrand("tree/c", 1)
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(3, self.hf_count("files"), "unaligned files all recorded")
        self.assertEqual(
            0, self.hf_scalar("select count(*) from files where digest is null"),
            "unaligned files all digested")

    @requires_reflink
    def test_the_hole_is_recorded_however_the_row_is_written(self):
        """Hashed, and copied from a file with the same layout."""
        head, tail = os.urandom(MiB), os.urandom(MiB)
        self.make_sparse("tree/sparse", head, 4 * MiB, tail)
        self.sync()
        self.reflink("tree/sparse", "tree/clone")
        self.write("tree/a-dense", head + bytes(4 * MiB) + tail)
        self.sync()
        self.scan(self.path("tree"), "--io-threads=1")
        self.assertDmOk()
        hole = FILE_FLAGS["FILE_HAS_HOLE"]
        self.assertEqual(
            [(self.path("tree", n), h) for n, h in
             (("a-dense", 0), ("clone", hole), ("sparse", hole))],
            self.hf_query(f"select filename, flags & {hole} from files "
                          "order by filename"))
        self.assertEqual(1, self.hf_scalar(
            f"select count(distinct flags) from files where flags & {hole}"),
            "a copied row says what the hashed one says")


@requires_reflink
class SparseTargetTest(DuperemoveTest):
    """A sparse file and its dense copies have one digest; the zeroes only the
    dense ones store are freed when they are deduped onto the sparse one."""

    # Compares physical storage; see DuperemoveTest.serial.
    serial = True

    HEAD, HOLE, TAIL = MiB, 4 * MiB, MiB

    def dense(self, name):
        p = self.write(f"tree/{name}", self.content)
        with open(p, "rb") as f:
            os.fsync(f.fileno())
        return p

    def setUp(self):
        super().setUp()
        head, tail = os.urandom(self.HEAD), os.urandom(self.TAIL)
        self.content = head + bytes(self.HOLE) + tail
        # In pieces, so that the dense copies are the less fragmented ones.
        self.sparse = self.make_sparse("tree/sparse", head, self.HOLE, b"")
        with open(self.sparse, "r+b") as f:
            for off in range(0, self.TAIL, 128 * 1024):
                f.seek(self.HEAD + self.HOLE + off)
                f.write(tail[off:off + 128 * 1024])
                f.flush()
                os.fsync(f.fileno())

    def hole_of(self, p):
        """(start, end) of the first hole, or None in a file without one."""
        with open(p, "rb") as f:
            start = os.lseek(f.fileno(), 0, os.SEEK_HOLE)
            if start == os.fstat(f.fileno()).st_size:
                return None
            return start, os.lseek(f.fileno(), start, os.SEEK_DATA)

    def assertAllSparse(self, *paths):
        want = (self.HEAD, self.HEAD + self.HOLE)
        for p in paths:
            self.assertEqual(want, self.hole_of(p), p)
            self.assertShared(self.sparse, p)
            with open(p, "rb") as f:
                self.assertEqual(self.content, f.read(), p)

    def test_a_dense_copy_gives_its_zeroes_back(self):
        dense = self.dense("a-dense")
        self.sync()
        if len(fiemap_extents(dense)) >= len(fiemap_extents(self.sparse)):
            self.skipTest("the dense copy is as fragmented as the sparse file")
        self.dedupe(self.path("tree"))
        self.assertDmOk()
        self.sync()
        self.assertAllSparse(self.sparse, dense)
        self.assertEqual(self.HEAD + self.TAIL,
                         physical_footprint(self.path("tree")),
                         "one copy of the data, and no zeroes")

        self.dedupe(self.path("tree"))
        self.assertDmOk()
        self.assertReclaimedNothing("with the hashfile")
        self.drop_hashfile()
        self.dedupe(self.path("tree"))
        self.assertDmOk()
        self.assertReclaimedNothing("looking at every file again")

    def test_every_pass_and_run_takes_the_sparse_file(self):
        """Each file in a window of its own, then a dense copy in a later run,
        and a sparse file that itself arrives after its dense copies (#272)."""
        early = [self.dense("a"), self.dense("z")]
        late = os.path.join(self.work, "late")
        os.rename(self.sparse, late)
        self.sync()
        one = {"DUPEREMOVE_FILES_PER_PASS": "1"}
        self.dm("-rd", self.path("tree"), env=one)
        self.assertDmOk()
        self.assertShared(*early)

        os.rename(late, self.sparse)
        early.append(self.dense("m"))
        self.sync()
        self.dm("-rd", self.path("tree"), env=one)
        self.assertDmOk()
        self.sync()
        self.assertAllSparse(self.sparse, *early)

        early.append(self.dense("b"))
        self.sync()
        self.dm("-rd", self.path("tree"), env=one)
        self.assertDmOk()
        self.sync()
        self.assertAllSparse(self.sparse, *early)
        self.dm("-rd", self.path("tree"), env=one)
        self.assertReclaimedNothing()

    def claims_hole(self, p):
        return bool(self.hf_scalar("select flags from files where filename = ?",
                                   (p,)) & FILE_FLAGS["FILE_HAS_HOLE"])

    def test_a_copy_made_sparse_by_dedupe_stays_sparse(self):
        """#475: the copy's row still said it was dense, so once the sparse
        original was gone, a tidier dense copy became the target and filled the
        copy with its zeroes."""
        d = self.path("tree/d")
        with open(d, "wb") as f:
            for off in range(0, len(self.content), 256 * 1024):
                f.write(self.content[off:off + 256 * 1024])
                f.flush()
                os.fsync(f.fileno())
        self.dm("-rd", self.path("tree"))
        self.assertDmOk()
        self.assertAllSparse(self.sparse, d)
        self.assertTrue(self.claims_hole(d))

        os.unlink(self.sparse)
        e = self.contiguous("tree/e", self.content)
        extents = self.hf_scalar("select nr_extents from files "
                                 "where filename = ?", (d,))
        if extents <= len(fiemap_extents(e)):
            self.skipTest("the first copy was not written in more pieces")
        self.sync()
        self.dm("-rd", self.path("tree"))
        self.assertDmOk()
        self.sync()
        self.assertShared(d, e)
        for p in (d, e):
            self.assertEqual((self.HEAD, self.HEAD + self.HOLE),
                             self.hole_of(p), p)
            with open(p, "rb") as f:
                self.assertEqual(self.content, f.read(), p)
        self.assertEqual(self.HEAD + self.TAIL,
                         physical_footprint(self.path("tree")))
        self.dm("-rd", self.path("tree"))
        self.assertReclaimedNothing()

    def test_a_file_filled_by_a_readonly_target_is_no_longer_sparse(self):
        """The kernel writes into no read-only subvolume, so a dense file there
        is the target of a sparse one, which then has no hole to prefer."""
        source = self.subvol("source")
        with open(os.path.join(source, "f"), "wb") as f:
            f.write(self.content)
        self.sync()
        dense = os.path.join(self.snapshot(source, "tree/ro"), "f")
        self.dm("-rd", self.path("tree"))
        self.assertDmOk()
        self.sync()
        self.assertShared(dense, self.sparse)
        self.assertIsNone(self.hole_of(self.sparse))
        self.assertFalse(self.claims_hole(self.sparse))
        self.dm("-rd", self.path("tree"))
        self.assertReclaimedNothing()
