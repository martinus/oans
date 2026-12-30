"""SIGINT/SIGTERM must commit the open write batch, not throw it away (#201).

Scan durability rides on the batched writer, which commits every
COMMIT_INTERVAL_SEC (10 s). Before this, a signal killed the process outright:
a run interrupted more often than that persisted *nothing*, over and over, and
`systemctl stop oans@...` - the scheduled NAS case - is exactly such a signal.

Racing a real `sleep N; kill` against a scan is not a test: to make the signal
reliably land mid-run the tree has to be big enough that even fast storage
cannot finish it, which means writing gigabytes in setUp and still coin-flipping
on a faster box. So the deterministic cases use DUPEREMOVE_INTERRUPT_AFTER,
which raises the *real* signal after a named number of files - same handler,
same unwinding, same exit status - exactly as DUPEREMOVE_CHECKPOINT_STOP stands
in for the kill in test_hash_resume.py. One test does send a real signal, to
keep the end-to-end path honest.
"""

import os
import signal
import sqlite3
import subprocess
import time

from harness import (DUPEREMOVE, DuperemoveTest, files_share,
                     requires_real_binary, requires_reflink)

KiB = 1 << 10

# The hook counts files whose worker has written them into the open batch, so
# at least STOP_AFTER of them are in it when the signal lands - the figure the
# flush either saves or loses. Every other worker may still hold up to
# HASH_BATCH_MAX - 1 finished files, which the stop flush writes too; two
# hashing threads keep that under the FILES - STOP_AFTER that leave the run
# genuinely cut short at any default thread count.
FILES = 300
STOP_AFTER = 200
HASH_THREADS = "--hash-threads=2"


class SignalFlushTest(DuperemoveTest):
    def build_tree(self):
        for i in range(FILES):
            self.write(f"tree/f{i:04d}.bin", os.urandom(16 * KiB))
        self.sync()
        return self.path("tree")

    def fingerprints(self):
        return (self.files_fingerprint(), self.extents_fingerprint(),
                self.blocks_fingerprint())

    def interrupt_scan(self, tree, sig="INT", *extra):
        env = {"DUPEREMOVE_INTERRUPT_AFTER": str(STOP_AFTER)}
        if sig != "INT":
            env["DUPEREMOVE_INTERRUPT_SIGNAL"] = sig
        self.dm("-r", HASH_THREADS, tree, *extra, env=env)

    def test_sigterm_persists_what_was_hashed(self):
        tree = self.build_tree()
        self.interrupt_scan(tree, "TERM")

        self.assertEqual(143, self.rc, self.out)
        self.assertGreaterEqual(
            self.hf_scalar("select count(*) from files where digest is not null"),
            STOP_AFTER)

    @requires_reflink
    def test_an_interrupted_scan_does_not_go_on_to_the_dedupe_phase(self):
        """Ctrl-C during hashing stops; it does not carry on into dedupe.

        The interrupt check used to live only inside the dedupe *batch loop*,
        so an interrupted scan still ran everything before it: the deleted-file
        prune, the find-dupes index build, and the group analysis - seconds to
        minutes each on a large hashfile. (Its VACUUM: test_vacuum.py.)

        None of it produced any dedupe (the loop broke at once), so the only
        visible result was a run that ignored the Ctrl-C for a long time and
        then announced "Nothing to deduplicate" when it had stopped looking.
        """
        for i in range(40):
            self.mkdup(f"tree/a{i}.bin", f"tree/b{i}.bin", 128 * KiB)
        self.sync()
        tree = self.path("tree")

        # This tree is 80 files, so it needs its own stop count rather than
        # interrupt_scan()'s STOP_AFTER, which it would never reach.
        self.dm("-rd", tree, env={"DUPEREMOVE_INTERRUPT_AFTER": "40"})
        self.assertEqual(130, self.rc, self.out)

        # The phase announces itself either way - it never deduped anything
        # here, so its summary is the tell that it ran at all.
        self.assertNotIn("Nothing to deduplicate", self.out,
                         "the dedupe phase ran after an interrupted scan")
        self.assertNotIn("net change in shared extents", self.out,
                         "the dedupe phase ran after an interrupted scan")

        # Durability is unchanged: stopping earlier must not drop the batch.
        self.assertGreater(
            self.hf_scalar("select count(*) from files where digest is not null"),
            0, "the interrupted scan persisted nothing")

        # And the work is merely deferred - the next complete run does it.
        self.dm("-rd", tree, quiet=False)
        self.assertDmOk("run after an interrupted scan")
        self.assertReclaimed("the follow-up run found nothing to do")

    def test_resuming_matches_one_straight_through_scan(self):
        """The property that matters: an interrupted-then-resumed hashfile is
        indistinguishable from one produced in a single run.

        A wrong digest is invisible downstream - it just looks like a file with
        no duplicate - so nothing but a byte-for-byte comparison would catch a
        flush that dropped or garbled a row.
        """
        tree = self.build_tree()
        opts = ("-b", "4096", "--dedupe-options=partial")

        self.scan(tree, *opts)
        self.assertDmOk("uninterrupted scan")
        expected = self.fingerprints()

        self.drop_hashfile()
        self.interrupt_scan(tree, "INT", *opts)
        self.assertEqual(130, self.rc, self.out)
        partial = self.hf_scalar(
            "select count(*) from files where digest is not null")
        self.assertGreater(partial, 0)

        self.scan(tree, *opts)
        self.assertDmOk("resumed scan")
        self.assertEqual(expected, self.fingerprints())

    def test_an_interrupt_mid_row_batch_leaves_only_rows_the_next_run_redoes(self):
        """The consumer writes file rows in batches of 16 and runs far ahead
        of the hashing, so the interrupt lands with rows written that no
        worker hashed, and rows still waiting in the batch. Every digest that
        is stored must be its own file's, every digest-less row must hold no
        hashes, and the next run must finish the tree as one straight run
        would (it prunes the digest-less rows at startup).

        --history must not show the partial scan as a finished one; the run
        that does finish is recorded."""
        tree = self.build_tree()
        clean = self.path("clean.db")
        self.dm("-r", tree, "--hashfile", clean, hashfile=False)
        self.assertEqual(0, self.rc, self.out)
        con = sqlite3.connect(clean)
        try:
            want = dict(con.execute(
                "select filename, quote(digest) from files"))
        finally:
            con.close()

        self.interrupt_scan(tree)
        # 128+SIGINT, what a shell reports for a signalled child.
        self.assertEqual(130, self.rc, self.out)
        got = self.hf_query("select filename, quote(digest) from files"
                            " where digest is not null")
        # The regression (#201): on v1.10.1 none, because the batch that held
        # every one of these rows was discarded with the process.
        self.assertGreaterEqual(len(got), STOP_AFTER,
                                "the open write batch was discarded")
        self.assertLess(len(got), FILES, "the run was not actually cut short")
        for name, digest in got:
            self.assertEqual(want[name], digest, name)
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from blocks b join files f on f.id = b.fileid"
            " where f.digest is null"), "hashes on a row never hashed")
        self.assertEqual(0, self.hf_count("run_history"),
                         "the interrupted run was recorded")

        self.scan(tree)
        self.assertDmOk("run after the interrupt")
        self.assertEqual(sorted(want.items()), sorted(self.hf_query(
            "select filename, quote(digest) from files")))
        self.assertEqual(1, self.hf_count("run_history"))

    @requires_reflink
    def test_interrupting_the_dedupe_phase_leaves_a_usable_hashfile(self):
        """Batches in flight finish; no further ones start.

        dedupe_seq moves with the last batch of the whole-file pass only, so the
        follow-up run picks up the rest and the one after that converges -
        reclaiming nothing, the invariant #186 exists to protect.
        """
        for i in range(40):
            self.mkdup(f"tree/a{i}.bin", f"tree/b{i}.bin", 128 * KiB)
        self.sync()
        tree = self.path("tree")

        # Many small batches, so there are some left to cut off.
        env = {"DUPEREMOVE_FILES_PER_PASS": "2",
               "DUPEREMOVE_INTERRUPT_AFTER_BATCHES": "1"}
        self.dm("-rd", "-B", "1", tree, env=env)
        self.assertEqual(130, self.rc, self.out)
        self.assertEqual(0, int(self.hf_config("dedupe_sequence") or 0),
                         "a batch before the last moved dedupe_seq")

        # The groups the interrupted run never reached are still pending, so
        # the follow-up has real work: proof the watermark did not run ahead
        # of what was actually deduped.
        self.dm("-rd", tree, quiet=False)
        self.assertDmOk("run after an interrupted dedupe phase")
        self.assertReclaimed("the interrupted run advanced dedupe_seq past "
                             "groups it never processed")

        # And the tree has converged.
        self.dm("-rd", tree, quiet=False)
        self.assertDmOk("convergence run")
        self.assertReclaimedNothing("the tree is already deduped")

    @requires_reflink
    def test_an_interrupted_dedupe_phase_skips_the_queued_groups(self):
        """A stop must not work through the batches in flight.

        `systemctl stop` sends SIGTERM and kills the unit TimeoutStopSec
        later. Workers used to dedupe every group already queued - two whole
        batches, minutes on a big tree - so the stop timed out. Now a group
        still queued when the signal lands is skipped, and its batch does not
        move the watermark: the next run must still find that work.
        """
        pairs = 8
        for i in range(pairs):
            self.mkdup(f"tree/a{i}.bin", f"tree/b{i}.bin", 128 * KiB)
        self.sync()
        tree = self.path("tree")

        # One generation, so one batch; it is sealed (and the signal raised)
        # while the single worker is still held back on its first group.
        env = {"DUPEREMOVE_DEDUPE_DELAY_MS": "200",
               "DUPEREMOVE_INTERRUPT_AFTER_BATCHES": "1",
               "DUPEREMOVE_INTERRUPT_SIGNAL": "TERM"}
        self.dm("-rd", "--io-threads=1", tree, env=env)
        self.assertEqual(143, self.rc, self.out)

        shared = sum(self.path_shares(f"tree/a{i}.bin", f"tree/b{i}.bin")
                     for i in range(pairs))
        self.assertLessEqual(shared, 1,
                             "the queued groups were deduped after the "
                             "signal instead of being left for the next run")
        watermark = self.hf_config("dedupe_sequence")
        top = self.hf_scalar("select max(dedupe_seq) from files")
        self.assertLess(int(watermark or 0), top,
                        "a batch with skipped groups moved dedupe_seq")

        # The skipped groups are still pending, and the run after converges.
        self.dm("-rd", tree)
        self.assertDmOk("run after an interrupted dedupe phase")
        for i in range(pairs):
            self.assertShared(self.path(f"tree/a{i}.bin"),
                              self.path(f"tree/b{i}.bin"))
        self.dm("-rd", tree, quiet=False)
        self.assertDmOk("convergence run")
        self.assertReclaimedNothing("the tree is already deduped")

    @requires_reflink
    def test_an_interrupt_after_the_whole_files_leaves_only_the_extents(self):
        """The whole-file pass goes first, over all generations, and its
        watermark stays the highest: the scan numbers its files above it."""
        self.mkdup("tree/a.bin", "tree/b.bin", 128 * KiB)
        tail = os.urandom(512 * KiB)
        tails = [self.head_and_tail(f"tree/t{i}.bin", os.urandom(128 * KiB),
                                    tail) for i in range(6)]
        self.sync()
        tree = self.path("tree")

        # Two batches for the pair (the second finds nothing more), then two
        # windows of the 8 that have a file.
        self.dm("-rd", "-B", "1", tree,
                env={"DUPEREMOVE_FILES_PER_PASS": "1",
                     "DUPEREMOVE_INTERRUPT_AFTER_BATCHES": "4"})
        self.assertEqual(130, self.rc, self.out)
        top = self.hf_scalar("select max(dedupe_seq) from files")
        self.assertEqual(top, int(self.hf_config("dedupe_sequence")))
        self.assertLess(int(self.hf_config("extent_sequence")), top)
        self.assertTrue(self.path_shares("tree/a.bin", "tree/b.bin"))

        self.dm("-rd", tree, quiet=False)
        self.assertDmOk("run after an interrupted dedupe phase")
        for t in tails[1:]:
            self.assertShared(tails[0], t)
        self.dm("-rd", tree, quiet=False)
        self.assertDmOk("convergence run")
        self.assertReclaimedNothing("the tree is already deduped")

    @requires_reflink
    def test_a_copy_that_goes_after_an_interrupt_leaves_no_file_uncompared(self):
        """#487: `c` shares its tail with `a` and `b`, which are identical. While
        there are two of these the extent pass leaves them out. Stopped between
        their generations, it had passed the first one, which nothing marked;
        with the other one gone no later run compared its extents."""
        tail = os.urandom(512 * KiB)
        head = os.urandom(128 * KiB)
        tree = self.path("tree")
        for stop in range(1, 5):
            with self.subTest(stop=stop):
                self.drop_hashfile()
                c = self.head_and_tail("tree/c.bin", os.urandom(128 * KiB), tail)
                a = self.head_and_tail("tree/a.bin", head, tail)
                b = self.head_and_tail("tree/b.bin", head, tail)
                self.sync()
                self.scan(tree)
                self.assertDmOk()
                for seq, name in enumerate((c, a, b), 1):
                    self.hf_exec("update files set dedupe_seq = ? "
                                 "where filename = ?", (seq, name))
                self.dm("-rd", "-B", "1", tree,
                        env={"DUPEREMOVE_FILES_PER_PASS": "1",
                             "DUPEREMOVE_INTERRUPT_AFTER_BATCHES": str(stop)})
                self.assertIn(self.rc, (0, 130), self.out)
                os.unlink(b)
                # The first run finds b gone, the second one a on its own.
                for _ in range(2):
                    self.dm("-rd", tree)
                    self.assertDmOk()
                self.assertShared(a, c)

    def path_shares(self, a, b):
        return files_share(self.path(a), self.path(b))

    # The hook-driven tests above do run under the valgrind wrapper.
    @requires_real_binary
    def test_a_real_signal_is_handled_like_the_hook(self):
        """The hook raises a real signal, but nothing beats sending one.

        Scoped to what an external signal can guarantee on unknown hardware:
        that it is *caught* - the run exits 130 rather than dying on the
        default action - and that it exits promptly. How much got hashed first
        is a race with the disk, so the durability claim is left to the
        hook-driven tests above, which pin it exactly.
        """
        for i in range(2000):
            self.write(f"tree/f{i:04d}.bin", os.urandom(64 * KiB))
        self.sync()

        p = subprocess.Popen(
            [DUPEREMOVE, "-q", "--io-threads=1", "-b", "4096",
             "--dedupe-options=partial", "--hashfile", self.hf,
             "-r", self.path("tree")],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.1)
        try:
            p.send_signal(signal.SIGINT)
        except ProcessLookupError:
            pass
        rc = p.wait(timeout=60)

        if rc == 0:
            self.skipTest("the scan finished before the signal was sent")
        # Not -2: a negative code means the default action killed it, which is
        # the behaviour this whole change replaces.
        self.assertEqual(130, rc, "a real SIGINT was not handled")
