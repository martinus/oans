"""A run rehashes a file that lacks a kind of hash the run needs, once.

--dedupe-options decides what a scan stores: block hashes for partial, extent
hashes unless only_whole_files. An unchanged file used to count as up to date
whichever of them it had, so a partial run over a hashfile an ordinary run had
filled - or one --prune-block-hashes had emptied - found nothing, and so did an
ordinary run after an only_whole_files one.
"""

import os
import unittest

from harness import DuperemoveTest, requires_reflink

KiB, MiB = 1 << 10, 1 << 20
PARTIAL = "--dedupe-options=partial"
WHOLE = "--dedupe-options=only_whole_files"
STOP = {"DUPEREMOVE_CHECKPOINT_BYTES": str(MiB),
        "DUPEREMOVE_CHECKPOINT_STOP": "1"}
# The files.flags bits that say which hashes a row has (src/file_flags.h); an
# older binary knew none of them.
KIND_FLAGS = 0x1c0


@requires_reflink
class HashKindsTest(DuperemoveTest):
    def tree(self):
        """Only a partial run finds b's copy of a's tail: it is not a whole
        extent of b."""
        a = os.urandom(MiB)
        self.write("t/a", a)
        with open(self.path("t/b"), "wb") as f:
            f.write(os.urandom(128 * KiB))
            f.flush()
            os.fsync(f.fileno())
            f.write(a[128 * KiB:])
        self.sync()

    def run_scan(self, *opts, **kw):
        self.dm("-r", self.path("t"), *opts, **kw)
        self.assertDmOk()

    def rows(self):
        """A rehashed file gets a new row, so its id changes."""
        return self.hf_query("select filename, id, dedupe_seq, quote(digest), "
                             "flags from files order by 1")

    def assertRehashed(self, before, *names):
        ids = dict((os.path.basename(r[0]), r[1]) for r in before)
        now = dict((os.path.basename(r[0]), r[1]) for r in self.rows())
        self.assertEqual(sorted(names),
                         sorted(n for n in now if now[n] != ids.get(n)))

    def assertHoldsWhatAFreshRunDoes(self, *opts):
        got = (self.extents_fingerprint(), self.blocks_fingerprint())
        shared = self.hf
        self.hf = self.path("fresh.db")
        self.drop_hashfile()
        try:
            self.run_scan(*opts)
            self.assertEqual(
                (self.extents_fingerprint(), self.blocks_fingerprint()), got)
        finally:
            self.hf = shared

    def check_switch(self, first, then):
        """`first` lacks what `then` needs: rehashed once, then left alone."""
        self.run_scan(*first)
        before = self.rows()
        self.run_scan(*then)
        self.assertRehashed(before, "a", "b")
        self.assertHoldsWhatAFreshRunDoes(*then)
        after = self.rows()
        self.run_scan(*then)
        self.assertEqual(after, self.rows())

    def test_partial_after_an_ordinary_run(self):
        self.tree()
        self.check_switch((), (PARTIAL,))

    def test_ordinary_after_only_whole_files(self):
        self.tree()
        self.check_switch((WHOLE,), ())

    def test_partial_dedupe_after_an_ordinary_run_reclaims(self):
        self.tree()
        self.run_scan()
        self.run_scan("-d", PARTIAL)
        self.assertGreater(self.reclaimed_bytes(), 512 * KiB)

    def test_partial_after_pruning_the_block_hashes(self):
        self.tree()
        self.run_scan(PARTIAL)
        self.dm("--prune-block-hashes")
        self.assertDmOk()
        before = self.rows()
        self.run_scan()
        self.assertRehashed(before)
        self.run_scan(PARTIAL)
        self.assertRehashed(before, "a", "b")
        self.assertHoldsWhatAFreshRunDoes(PARTIAL)

    def test_a_run_that_needs_less_rehashes_nothing(self):
        self.tree()
        self.run_scan(PARTIAL)
        before = self.rows()
        for opts in ((), (WHOLE,), (PARTIAL,)):
            self.run_scan(*opts)
            self.assertEqual(before, self.rows(), opts)

    def test_only_a_file_the_ordinary_run_hashed_is_rehashed(self):
        self.tree()
        self.run_scan(PARTIAL)
        self.write("t/a", os.urandom(MiB))
        self.sync()
        self.run_scan()
        before = self.rows()
        self.run_scan(PARTIAL)
        self.assertRehashed(before, "a")

    def test_a_file_without_rows_is_not_rehashed_every_run(self):
        """No block rows for zeroes under --skip-zeroes, none at all for an
        inlined file; whole-file dedupe deletes its members' extent rows; and
        a copied layout says what it was copied with."""
        self.write("t/zeroes", bytes(MiB))
        self.write("t/tiny", b"x" * 100)
        self.write("t/dup1", os.urandom(2 * MiB))
        self.reflink("t/dup1", "t/dup2")
        self.mkdup("t/copy1", "t/copy2", 256 * KiB)
        self.sync()
        opts = ("-d", PARTIAL, "--skip-zeroes", "--io-threads=1")
        self.run_scan(*opts)
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from extents e join files f on f.id = e.fileid "
            "where f.filename like '%/copy_'"), "dedupe kept the extent rows")
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from blocks b join files f on f.id = b.fileid "
            "where f.filename like '%/zeroes'"))
        before = self.rows()
        self.run_scan(*opts)
        self.assertEqual(before, self.rows())

    def test_an_older_binarys_rows_are_judged_by_their_hashes(self):
        self.tree()
        self.mkdup("t/copy1", "t/copy2", 256 * KiB)
        self.sync()
        self.run_scan("-d")
        self.hf_exec(f"update files set flags = flags & ~{KIND_FLAGS}")
        before = self.rows()

        # Nothing is missing, though copy1 and copy2 have no extent rows.
        self.run_scan()
        self.assertRehashed(before)
        self.assertEqual(4, self.hf_scalar(
            f"select count(*) from files where flags & {KIND_FLAGS}"),
            "what was found out is not written down")
        self.hf_exec(f"update files set flags = flags & ~{KIND_FLAGS}")
        self.run_scan(PARTIAL)
        self.assertRehashed(before, "a", "b", "copy1", "copy2")

    def interrupted(self, *opts):
        self.run_scan(*opts, env=STOP)
        self.assertEqual(1, self.hf_count("scan_checkpoints"))

    def check_resume(self, first, then, resumes, old=False):
        self.write("t/big", os.urandom(6 * MiB))
        self.sync()
        self.interrupted(*first)
        if old:
            self.hf_exec("update files set flags = null")
        fileid = self.hf_scalar("select id from files")
        self.run_scan(*then)
        self.assertEqual(resumes, fileid == self.hf_scalar("select id from files"),
                         "resumed" if not resumes else "not resumed")
        self.assertEqual(0, self.hf_count("scan_checkpoints"))

    def test_partial_does_not_resume_an_ordinary_run(self):
        self.check_resume((), (PARTIAL,), resumes=False)
        self.assertHoldsWhatAFreshRunDoes(PARTIAL)

    def test_partial_does_not_resume_an_older_binarys_ordinary_run(self):
        self.check_resume((), (PARTIAL,), resumes=False, old=True)
        self.assertHoldsWhatAFreshRunDoes(PARTIAL)

    def test_partial_resumes_an_older_binarys_partial_run(self):
        self.check_resume((PARTIAL,), (PARTIAL,), resumes=True, old=True)
        self.assertHoldsWhatAFreshRunDoes(PARTIAL)

    def check_old_resume_at_an_extents_end(self, first, resumes):
        """The checkpoint is at 1 MiB, where a hole ends the first extent, so
        no extent is half hashed there, whatever run wrote it."""
        path = self.write("t/big", b"")
        with open(path, "r+b") as f:
            f.write(os.urandom(MiB))
            f.seek(2 * MiB)
            f.write(os.urandom(4 * MiB))
        self.sync()
        self.interrupted(*first)
        self.assertEqual([(MiB, None)], self.hf_query(
            "select loff, ext_state from scan_checkpoints"))
        self.hf_exec("update files set flags = null")
        self.run_scan("-v", quiet=False)
        self.assertIn("Resuming ", self.out)
        self.assertEqual(not resumes, "hashing from the start" in self.out)
        self.assertHoldsWhatAFreshRunDoes()

    def test_an_older_whole_file_checkpoint_at_an_extents_end(self):
        """Resumed, the extents before it never got a row, and the row then
        claimed them."""
        self.check_old_resume_at_an_extents_end((WHOLE,), resumes=False)

    def test_an_older_ordinary_checkpoint_at_an_extents_end(self):
        self.check_old_resume_at_an_extents_end((), resumes=True)

    def test_an_ordinary_run_resumes_a_partial_one(self):
        """... and leaves the rest without block hashes, so the next partial
        run hashes the file again."""
        self.check_resume((PARTIAL,), (), resumes=True)
        self.run_scan(PARTIAL)
        self.assertHoldsWhatAFreshRunDoes(PARTIAL)

    def test_a_checkpoint_says_what_its_own_run_computed(self):
        """A partial run's checkpoint, carried on by an ordinary run that
        stopped too: the part in between has no block hashes."""
        self.write("t/big", os.urandom(6 * MiB))
        self.sync()
        self.interrupted(PARTIAL)
        self.interrupted()
        self.assertEqual(2 * MiB, self.hf_scalar("select loff from scan_checkpoints"))
        self.run_scan(PARTIAL)
        self.assertHoldsWhatAFreshRunDoes(PARTIAL)


if __name__ == "__main__":
    unittest.main()
