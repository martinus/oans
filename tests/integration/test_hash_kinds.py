"""A run rehashes a file that lacks a kind of hash the run needs, once.

--dedupe-options decides what a scan stores: block hashes for partial, extent
hashes unless only_whole_files. An unchanged file used to count as up to date
whichever of them it had, so a partial run over a hashfile an ordinary run had
filled - or one --prune-block-hashes had emptied - found nothing, and so did an
ordinary run after an only_whole_files one.
"""

import os
import unittest

from harness import DuperemoveTest, FILE_FLAGS, requires_reflink

KiB, MiB = 1 << 10, 1 << 20
PARTIAL = "--dedupe-options=partial"
WHOLE = "--dedupe-options=only_whole_files"
STOP = {"DUPEREMOVE_CHECKPOINT_BYTES": str(MiB),
        "DUPEREMOVE_CHECKPOINT_STOP": "1"}
# The files.flags bits that say which hashes a row has (src/file_flags.h); an
# older binary knew none of them.
KIND_FLAGS = (FILE_FLAGS["FILE_HASH_KINDS_KNOWN"] |
              FILE_FLAGS["FILE_EXTENT_HASHES"] | FILE_FLAGS["FILE_BLOCK_HASHES"])


@requires_reflink
class HashKindsTest(DuperemoveTest):
    def tree(self):
        """Only a partial run finds b's copy of a's tail: it is not a whole
        extent of b."""
        a = os.urandom(MiB)
        self.contiguous("t/a", a)
        self.head_and_tail("t/b", os.urandom(128 * KiB), a[256 * KiB:],
                           hole=128 * KiB)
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

    def check_switch(self, first, then):
        """`first` lacks what `then` needs: rehashed once, then left alone."""
        self.run_scan(*first)
        before = self.rows()
        self.run_scan(*then)
        self.assertRehashed(before, "a", "b")
        self.assertLikeAFreshScan("-r", self.path("t"), *then)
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
        self.assertLikeAFreshScan("-r", self.path("t"), PARTIAL)

    def test_a_run_that_needs_less_rehashes_nothing(self):
        self.tree()
        self.run_scan(PARTIAL)
        before = self.rows()
        for opts in ((), (WHOLE,), (PARTIAL,)):
            self.run_scan(*opts)
            self.assertEqual(before, self.rows(), opts)

    def check_left_out(self, full, less):
        """A run that leaves a pass out does not count it as done for the files
        an earlier, wider scan hashed: the next one with the pass does it."""
        self.run_scan(*full)
        self.run_scan("-d", *less)
        self.assertEqual(0, self.reclaimed_bytes())
        self.run_scan("-d", *full)
        self.assertGreater(self.reclaimed_bytes(), 512 * KiB)
        before = self.rows()
        self.run_scan("-d", *full)
        self.assertReclaimedNothing()
        self.assertEqual(before, self.rows())

    def test_an_only_whole_files_dedupe_leaves_the_extents_to_the_next(self):
        a = os.urandom(MiB)
        self.head_and_tail("t/a", os.urandom(128 * KiB), a)
        self.head_and_tail("t/b", os.urandom(64 * KiB), a)
        self.sync()
        self.check_left_out((), (WHOLE,))

    def test_the_pass_that_catches_up_leaves_the_done_ones_alone(self):
        """The extents of a and b are due again, the pair is not: a report
        without -d lists only what is left to dedupe."""
        a, pair = os.urandom(MiB), os.urandom(MiB)
        self.head_and_tail("t/a", os.urandom(128 * KiB), a)
        self.head_and_tail("t/b", os.urandom(64 * KiB), a)
        for name in ("t/pair1", "t/pair2"):
            self.contiguous(name, pair)
        self.sync()
        self.run_scan(quiet=False)
        self.assertIn("pair1", self.out)
        self.run_scan("-d", WHOLE)
        self.assertReclaimed()
        self.run_scan(quiet=False)
        self.assertIn("t/a", self.out)
        self.assertNotIn("pair1", self.out)

    def test_an_ordinary_dedupe_leaves_the_blocks_to_the_next_partial_one(self):
        self.tree()
        self.check_left_out((PARTIAL,), ())

    def test_a_report_lists_the_blocks_an_ordinary_dedupe_left(self):
        self.tree()
        self.run_scan(PARTIAL)
        self.run_scan("-d")
        self.run_scan(PARTIAL, quiet=False)
        self.assertIn("t/a", self.out)
        self.assertIn("t/b", self.out)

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
        inlined file; whole-file dedupe deletes a moved member's extent rows; and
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
            "where f.filename like '%/copy2'"), "dedupe kept the extent rows")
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

    def test_a_refusal_goes_with_the_contents_it_was_about(self):
        """The bit has the next dedupe try one block of the file first. Asking
        an unchanged row for its hashes is no reason to forget it."""
        refused = FILE_FLAGS["FILE_DEDUPE_REFUSED"]
        self.tree()
        self.run_scan()
        self.hf_exec(f"update files set flags = flags & ~{KIND_FLAGS} "
                     f"| {refused}")
        self.mkrand("t/b", 256 * KiB)
        self.run_scan()
        self.assertEqual(
            [("a", refused), ("b", 0)],
            [(os.path.basename(name), flags & refused) for name, flags in
             self.hf_query("select filename, flags from files order by 1")])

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
        self.assertLikeAFreshScan("-r", self.path("t"), PARTIAL)

    def test_an_older_binarys_checkpoint_starts_over_once(self):
        """Its row does not say what it hashed, nor can its rows tell: extents
        are missing until the first is complete."""
        self.check_resume((), (), resumes=False, old=True)
        self.assertLikeAFreshScan("-r", self.path("t"))

    def test_an_ordinary_run_resumes_a_partial_one(self):
        """... and leaves the rest without block hashes, so the next partial
        run hashes the file again."""
        self.check_resume((PARTIAL,), (), resumes=True)
        self.run_scan(PARTIAL)
        self.assertLikeAFreshScan("-r", self.path("t"), PARTIAL)

    def test_a_resume_drops_the_hashes_it_will_not_complete(self):
        """The row claims only what the run that finished it computed. Extent
        rows of the part before the checkpoint stayed, claimed by nobody."""
        self.head_and_tail("t/big", os.urandom(2 * MiB), os.urandom(4 * MiB))
        self.sync()
        self.interrupted(PARTIAL)
        self.interrupted(PARTIAL)
        self.interrupted(PARTIAL)
        self.assertGreater(self.hf_count("extents"), 0)
        self.assertGreater(self.hf_count("blocks"), 0)
        self.run_scan(WHOLE)
        self.assertEqual(0, self.hf_count("scan_checkpoints"))
        self.assertEqual(0, self.hf_count("extents"))
        self.assertEqual(0, self.hf_count("blocks"))

    def test_a_resume_that_is_interrupted_too_claims_no_dropped_hashes(self):
        """The second file is still queued when the run ends: its hashes are
        dropped by then, and its row has to say so, or the last run carries on
        without them."""
        for name in ("t/a", "t/b"):
            self.head_and_tail(name, os.urandom(2 * MiB), os.urandom(4 * MiB))
        self.sync()
        one = "--io-threads=1"
        for full, less in ((PARTIAL, WHOLE), (PARTIAL, one), (one, WHOLE)):
            with self.subTest(full=full, less=less):
                for f in os.listdir(os.path.dirname(self.hf)):
                    if f.startswith(os.path.basename(self.hf)):
                        os.unlink(os.path.join(os.path.dirname(self.hf), f))
                self.run_scan(full, one, env=dict(
                    STOP, DUPEREMOVE_CHECKPOINT_STOP="3"))
                self.assertEqual(2, self.hf_count("scan_checkpoints"))
                self.dm("-r", self.path("t"), less, one,
                        env={"DUPEREMOVE_INTERRUPT_AFTER": "1"})
                self.assertEqual(130, self.rc)
                self.assertEqual(1, self.hf_count("scan_checkpoints"))
                self.run_scan(full, one)
                self.assertLikeAFreshScan("-r", self.path("t"), full, one)

    def test_a_checkpoint_says_what_its_own_run_computed(self):
        """A partial run's checkpoint, carried on by an ordinary run that
        stopped too: the part in between has no block hashes."""
        self.write("t/big", os.urandom(6 * MiB))
        self.sync()
        self.interrupted(PARTIAL)
        self.interrupted()
        self.assertEqual(2 * MiB, self.hf_scalar("select loff from scan_checkpoints"))
        self.run_scan(PARTIAL)
        self.assertLikeAFreshScan("-r", self.path("t"), PARTIAL)


if __name__ == "__main__":
    unittest.main()
