"""Snapshot-aware scan: identical physical layout means identical bytes (#206).

Hashing N snapshots of a subvolume used to read N times the data. A snapshot
shares the live subvolume's extents, so when two files' fiemaps describe exactly
the same records their content is the same and the second one's digest, extent
hashes and block hashes can be copied instead of computed.

The only acceptable definition of correct here is byte-identical output: a wrong
digest is invisible downstream (it just looks like a file with no duplicate), so
every test below compares the hashfile against a control run with
DUPEREMOVE_NO_LAYOUT_COPY=1, which hashes everything the old way.

Physical-layout assertions, so serial - see DuperemoveTest.serial.
"""

import fcntl
import json
import os
import signal
import struct
import subprocess

from harness import (DUPEREMOVE, DuperemoveTest, fiemap_extents,
                     requires_btrfs, requires_real_binary, requires_reflink,
                     skip_without_hooks)

KiB = 1 << 10
MiB = 1 << 20

SIZE = 2 * MiB
# Below one read buffer: only a file that shares all its extents is looked up,
# and a worker writes up to 16 files (or 1 MiB of them) together. A file is a
# donor once it is written, so a test of small ones needs MANY of them.
SMALL = 64 * KiB
MANY = 40

FICLONERANGE = (1 << 30) | (32 << 16) | (0x94 << 8) | 13
FIEMAP_EXTENT_ENCODED = 0x8


@requires_btrfs
class LayoutCopyTest(DuperemoveTest):
    serial = True

    def setUp(self):
        super().setUp()
        self.live = self.subvol("live")

    def _fill(self, n=4, size=SIZE, prefix="f"):
        for i in range(n):
            with open(os.path.join(self.live, f"{prefix}{i}.bin"), "wb") as f:
                f.write(os.urandom(size))
        self.sync()

    def _compress(self, directory):
        """What is written to `directory` from now on is stored compressed."""
        os.makedirs(directory, exist_ok=True)
        if subprocess.run(["chattr", "+c", directory],
                          stderr=subprocess.DEVNULL).returncode:
            self.skipTest("chattr +c is not supported here")

    def assertCompressed(self, path):
        if not all(fl & FIEMAP_EXTENT_ENCODED
                   for _l, _p, _n, fl in fiemap_extents(path)):
            self.skipTest(f"{os.path.basename(path)} was not stored compressed")

    def _halves_source(self, path):
        """Sixteen compressed extents of 128 KiB, each of two unlike halves."""
        with open(path, "wb") as f:
            for i in range(16):
                f.write((b"first-%02d " % i) * (64 * KiB // 9)
                        + b"x" * (64 * KiB % 9))
                f.write((b"SECOND-%02d " % i) * (64 * KiB // 10)
                        + b"y" * (64 * KiB % 10))
        self.sync()
        self.assertCompressed(path)

    def _clone_half(self, source, path, half, extents=16):
        """Point `path` at the first or the second half of each extent."""
        src = os.open(source, os.O_RDONLY)
        fd = os.open(path, os.O_WRONLY | os.O_CREAT, 0o644)
        try:
            for i in range(extents):
                fcntl.ioctl(fd, FICLONERANGE, struct.pack(
                    "qQQQ", src, i * 128 * KiB + half * 64 * KiB,
                    64 * KiB, i * 64 * KiB))
        finally:
            os.close(fd)
            os.close(src)
        return path

    def assertSameRecords(self, a, b):
        self.assertEqual([x[:3] for x in fiemap_extents(a)],
                         [x[:3] for x in fiemap_extents(b)],
                         "setup: identical records")

    def _digest(self, path):
        return self.hf_scalar(
            "select hex(digest) from files where filename = ?", (path,))

    def _scan_both_ways(self, *extra):
        """Scan the scratch tree with the copy on, then off; return both prints.

        Same tree, two fresh hashfiles - the control is what the scan would have
        produced before this feature existed.

        --io-threads=1 makes the hit deterministic. A file only has a donor if
        some other file *finished* hashing first, so on a tree this small the
        original and its snapshot are otherwise hashed side by side and neither
        can donate to the other. That race is fine in production - a miss just
        costs a hash - but it would make these tests flaky.
        """
        self.dm("-r", "--io-threads=1", self.work, *extra, quiet=False)
        self.assertDmOk("layout-copy scan")
        with_copy = self.fingerprints()
        copied = self.layout_copies()

        self.drop_hashfile()
        self.dm("-r", "--io-threads=1", self.work, *extra, quiet=False,
                env={"DUPEREMOVE_NO_LAYOUT_COPY": "1"})
        self.assertDmOk("control scan")
        self.assertEqual(0, self.layout_copies(),
                         "the kill switch did not switch anything off")
        return with_copy, self.fingerprints(), copied

    def layout_copies(self):
        """Files whose hashes were copied, from the last run's summary."""
        for line in self.out.splitlines():
            if "matched an already-hashed layout" in line:
                return int(line.split()[2])
        return 0

    def test_a_snapshot_is_not_read_again(self):
        self._fill()
        self.snapshot(self.live, "snap")
        self.sync()

        copy, control, copied = self._scan_both_ways()
        self.assertEqual(control, copy,
                         "the copied hashes differ from hashing the file")
        self.assertGreater(copied, 0, "nothing matched an identical layout")

    def test_copied_files_count_towards_the_scan_progress(self):
        """The listing counts a file's bytes before anyone knows that they
        need not be read. The copy did not credit them, so the scan of a tree
        of snapshots ended at a fraction of bytes_total."""
        self._fill(n=3)
        self._fill(n=MANY, size=SMALL, prefix="small")
        self.snapshot(self.live, "snap")
        self.sync()
        self.dm("-r", "--io-threads=1", "--walk-threads=1", self.work,
                "--progress=json", quiet=False)
        self.assertDmOk()
        self.assertGreater(self.layout_copies(), 3)     # small ones too
        last = [json.loads(ln) for ln in self.out.splitlines()
                if ln.startswith('{"phase":"hashing"')][-1]
        self.assertGreaterEqual(last["bytes_total"], 6 * SIZE)
        self.assertEqual(last["bytes_total"], last["bytes"])

    def test_block_hashes_are_copied_too(self):
        # --dedupe-options=partial is the only mode that stores block hashes,
        # and they are the bulk of what a copy avoids recomputing.
        self._fill(n=2)
        self.snapshot(self.live, "snap")
        self.sync()

        copy, control, copied = self._scan_both_ways(
            "-b", "4096", "--dedupe-options=partial")
        self.assertEqual(control, copy)
        self.assertGreater(copied, 0)
        self.assertGreater(self.hf_count("blocks"), 0)

    def test_a_modified_file_is_hashed_normally(self):
        """The negative case: a rewrite moves the file's extents, so it misses.

        A writable snapshot whose file is rewritten no longer shares the
        original's storage; copying its digest would be the catastrophic
        failure this feature has to avoid.
        """
        self._fill(n=2)
        snap = self.snapshot(self.live, "snap", readonly=False)
        changed = os.path.join(snap, "f0.bin")
        with open(changed, "r+b") as f:
            f.write(os.urandom(SIZE))       # CoW: new extents
        self.sync()

        copy, control, _copied = self._scan_both_ways()
        self.assertEqual(control, copy)

        # And the rewritten copy really did end up with its own digest.
        rows = dict(self.hf_query("select filename, quote(digest) from files"))
        self.assertNotEqual(rows[os.path.join(self.live, "f0.bin")],
                            rows[changed],
                            "a rewritten file kept the original's digest")

    def test_small_shared_files_are_copied_too(self):
        """Any size counts: most files of a home directory are small."""
        self._fill(n=MANY, size=SMALL)
        self.snapshot(self.live, "snap")
        self.sync()

        copy, control, copied = self._scan_both_ways("--walk-threads=1")
        self.assertEqual(control, copy)
        # All but those whose twin still waited in the worker's batch.
        self.assertGreaterEqual(copied, MANY - 16)

    def test_compressed_files_are_copied_from_a_snapshot(self):
        """Their records do not say which part of an extent they use, but a
        snapshot's copy is the same version of the same inode."""
        self._compress(self.live)
        for name, size, n in (("big", SIZE, 3), ("small", SMALL, MANY)):
            for i in range(n):
                self.write(f"live/{name}{i}",
                           (b"%s %d " % (name.encode(), i) * size)[:size])
        self.sync()
        for name in ("big0", "small0"):
            self.assertCompressed(os.path.join(self.live, name))
        self.snapshot(self.live, "snap")
        self.sync()

        copy, control, copied = self._scan_both_ways("--walk-threads=1")
        self.assertEqual(control, copy)
        self.assertGreaterEqual(copied, 3 + MANY - 16)

    def test_a_run_without_extent_hashes_copies_nothing(self):
        """It has no rows to check a donor by."""
        self._fill(n=2)
        self.snapshot(self.live, "snap")
        self.sync()
        copy, control, copied = self._scan_both_ways(
            "--dedupe-options=only_whole_files")
        self.assertEqual(control, copy)
        self.assertEqual(0, copied)

    def test_an_interrupted_scan_of_copies_goes_on_like_a_whole_one(self):
        self._fill(n=MANY, size=SMALL)
        snap = self.snapshot(self.live, "snap")
        self.sync()
        args = ("-r", "--io-threads=1", "--walk-threads=1", self.live, snap)
        env = {"DUPEREMOVE_INTERRUPT_AFTER": str(MANY + 10)}
        self.dm(*args, quiet=False, env=env)
        self.assertEqual(130, self.rc, "not interrupted")
        self.assertGreater(self.layout_copies(), 0)
        left = self.hf_scalar("select count(*) from files "
                              "where digest is null")
        self.assertGreater(left, 0, "nothing was left to do")
        self.dm(*args)
        self.assertDmOk()
        self.assertLikeAFreshScan(*args)

    @requires_reflink
    def test_dedupe_still_works_on_copied_hashes(self):
        """Copied rows have to be as good as hashed ones downstream."""
        self._fill(n=2)
        self.snapshot(self.live, "snap", readonly=False)
        self.sync()

        self.dm("-rd", self.work, quiet=False)
        self.assertDmOk("dedupe over a snapshot tree")

        # Converges: a second run over the unchanged tree frees nothing. The
        # invariant #186 exists to protect, and the one a bogus copied digest
        # would break first.
        self.dm("-rd", self.work, quiet=False)
        self.assertDmOk("second dedupe")
        self.assertReclaimedNothing("the tree is already deduped")

    @requires_reflink
    def test_it_works_without_a_hashfile_too(self):
        """No --hashfile is not "no database" - it is an in-memory one.

        The donor's rows are read back through the same handle the scan wrote
        them with, so the copy works there exactly as it does on disk. What
        matters is that the outcome is identical either way.
        """
        self._fill(n=2)
        self.snapshot(self.live, "snap", readonly=False)
        # An independently written pair, so the run has something to reclaim.
        self.mkdup("live/dupA.bin", "live/dupB.bin", SIZE)
        self.sync()

        self.dm("-r", "--io-threads=1", self.work, hashfile=False, quiet=False)
        self.assertDmOk()
        self.assertGreater(self.layout_copies(), 0,
                           "no --hashfile should not switch the copy off")

    def test_the_kill_switch_is_the_only_thing_that_disables_it(self):
        self._fill(n=2)
        self.snapshot(self.live, "snap")
        self.sync()

        self.dm("-r", "--io-threads=1", self.work, quiet=False,
                env={"DUPEREMOVE_NO_LAYOUT_COPY": "1"})
        self.assertDmOk()
        self.assertEqual(0, self.layout_copies())

    def test_halves_of_one_compressed_extent_are_not_one_layout(self):
        """#287: a compressed extent reports its own address, whatever offset
        of it a file references. X holds the first half of each of sixteen
        128 KiB compressed extents and Y the second half, each by clone: the
        records are identical, the bytes are not, and Y used to be stored
        with X's digest."""
        tree = self.path("tree")
        self._compress(tree)
        c = self.path("tree/C")
        self._halves_source(c)
        x = self._clone_half(c, self.path("tree/X"), 0)
        y = self._clone_half(c, self.path("tree/Y"), 1)
        self.sync()
        self.assertSameRecords(x, y)

        self.scan(tree, "--io-threads=1")
        self.assertDmOk()
        self.assertNotEqual(self._digest(x), self._digest(y),
                            "Y was stored with X's digest")

    def test_small_halves_of_one_compressed_extent_are_not_one_layout(self):
        """The same below one read buffer. An uncompressed pair around the same
        files is copied, so X was a donor by the time Y was looked up."""
        source, tree = self.path("source"), self.path("tree")
        self._compress(source)
        self._halves_source(self.path("source/C"))
        os.makedirs(tree)
        self.write("tree/U", os.urandom(SMALL))
        x = self._clone_half(self.path("source/C"), self.path("tree/X"), 0, 1)
        for i in range(MANY):
            self.write(f"tree/filler{i}", os.urandom(SMALL))
        y = self._clone_half(self.path("source/C"), self.path("tree/Y"), 1, 1)
        self.sync()
        self.reflink("tree/U", "tree/U2")
        self.sync()
        self.assertSameRecords(x, y)

        self.dm("-r", "--io-threads=1", "--walk-threads=1", tree, quiet=False)
        self.assertDmOk()
        self.assertEqual(1, self.layout_copies(), "U2, and nothing else")
        self.assertNotEqual(self._digest(x), self._digest(y),
                            "Y was stored with X's digest")

    def test_a_snapshots_compressed_file_changed_by_a_clone_is_hashed(self):
        """The same inode, birth time and records, and other bytes: only the
        ctime says that the snapshot's file was changed after they parted."""
        self._compress(self.live)
        c = os.path.join(self.live, "C")
        self._halves_source(c)
        x = self._clone_half(c, os.path.join(self.live, "X"), 0)
        self.sync()
        snap = self.snapshot(self.live, "snap", readonly=False)
        y = self._clone_half(c, os.path.join(snap, "X"), 1)
        self.sync()
        self.assertSameRecords(x, y)
        self.assertEqual(os.stat(x).st_ino, os.stat(y).st_ino)

        copy, control, copied = self._scan_both_ways()
        self.assertEqual(control, copy)
        self.assertEqual(1, copied, "C, and not X")
        self.assertNotEqual(self._digest(x), self._digest(y))


@requires_reflink
class DonorRewrittenTest(DuperemoveTest):
    """One clone of a pair is written to while it is hashed.

    The donor's map is taken before its bytes are read, so a rewrite in between
    leaves a digest of the new bytes beside the old layout, the one the other
    clone still has. Copied, that clone kept a digest of bytes it never held,
    and nothing hashed it again.
    """

    @requires_real_binary   # the hook stops oans, not a wrapper around it
    def test_a_clone_does_not_take_a_rewritten_donors_digest(self):
        size = 8 * MiB
        data = os.urandom(size)
        self.write("tree/a", data)
        self.reflink("tree/a", "tree/b")
        self.sync()
        env = dict(os.environ, DUPEREMOVE_CHECKPOINT_BYTES=str(MiB),
                   DUPEREMOVE_CHECKPOINT_PAUSE="1")
        skip_without_hooks(env)
        p = subprocess.Popen(
            [DUPEREMOVE, "-q", "--io-threads=1", "--hashfile", self.hf,
             "-r", self.path("tree")],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        try:
            _, status = os.waitpid(p.pid, os.WUNTRACED)
            self.assertTrue(os.WIFSTOPPED(status), "no checkpoint pause")
            donor = self.hf_scalar(
                "select f.filename from scan_checkpoints c "
                "join files f on f.id = c.fileid")
            victim = self.path("tree", {"a": "b", "b": "a"}[donor[-1]])
            # The tail: mapped, and not read yet.
            with open(donor, "r+b") as f:
                f.seek(size - 64 * 1024)
                f.write(os.urandom(64 * 1024))
                f.flush()
                os.fsync(f.fileno())
            # The other clone, hashed on its own, stops at its checkpoint too.
            while os.WIFSTOPPED(status):
                os.kill(p.pid, signal.SIGCONT)
                _, status = os.waitpid(p.pid, os.WUNTRACED)
            p.returncode = os.waitstatus_to_exitcode(status)
        finally:
            if p.returncode is None:
                p.kill()
                p.wait(timeout=60)
        self.assertEqual(0, p.returncode, "run failed")

        got = self.hf_scalar("select hex(digest) from files where filename = ?",
                             (victim,))
        self.write("ref/ref", data)
        self.scan(self.path("ref"))
        self.assertDmOk()
        want = self.hf_scalar(
            "select hex(digest) from files where filename like '%/ref/ref'")
        self.assertIsNotNone(want)
        self.assertEqual(want, got, "the clone's digest is of its own bytes")
