"""Streaming dedupe pipeline (Stage 2).

The dedupe phase runs one persistent thread pool while a bounded producer loads
the next batch as the current one dedupes (at most two batches in flight): the
whole-file groups first, then the extents by window of generations. The
watermarks advance in order as batches complete, so an interrupt leaves only
fully-processed generations marked. These tests drive many groups across many
batches (small DUPEREMOVE_FILES_PER_PASS), and check that everything still
converges, the durable watermark lands on the last generation, a group is
dispatched once however its files are scattered, a rerun is a no-op, and the
in-memory (no-hashfile) path works too.
"""

import os
from harness import (DuperemoveTest, requires_reflink, phys_extents,
                     files_share, summary_rows)

MiB = 1 << 20


class _Streaming(DuperemoveTest):
    """The settings and queries both classes below use; holds no test."""

    # tiny passes + small batchsize => work spans many batches, so the
    # producer/watermark, split group and cross-batch anchor paths are all
    # exercised.
    ENV = {"DUPEREMOVE_FILES_PER_PASS": "8"}
    BOPT = ("-B", "4")

    def _max_file_seq(self):
        return self.hf_scalar("select max(dedupe_seq) from files")

    def _config_seq(self):
        return self.hf_config("dedupe_sequence")


@requires_reflink
class StreamingDedupeTest(_Streaming):
    """Asserts only that pairs share storage, whatever the extents: runs in
    the parallel phase (#417)."""

    def test_many_groups_across_generations(self):
        pairs = []
        for i in range(40):
            d = os.urandom(20000 + i)  # distinct sizes => distinct groups
            a = self.write(f"tree/a{i:02d}", d)
            b = self.write(f"tree/b{i:02d}", d)
            pairs.append((a, b))
        self.sync()

        self.dm("-rd", *self.BOPT, self.path("tree"), env=self.ENV)
        self.assertDmOk()
        self.sync()

        for a, b in pairs:
            self.assertTrue(files_share(a, b),
                            f"{os.path.basename(a)} pair deduped")

        # The watermark advanced all the way to the last scanned generation.
        self.assertEqual(self._config_seq(), self._max_file_seq(),
                         "dedupe_seq watermark reached the final generation")

        # Rerun is a no-op.
        self.dm("-rd", *self.BOPT, self.path("tree"), env=self.ENV)
        self.assertDmOk()
        self.assertNoNewSharing()

    def test_scattered_groups_are_dispatched_once(self):
        """Every group has a copy in every quarter of the scan, and the batches
        hold two groups: each is loaded and deduped once, not once per window of
        generations with a file of it."""
        groups = 8
        data = [os.urandom(20000 + i) for i in range(groups)]
        copies = [[self.write(f"tree/{c}/f{i}", data[i]) for c in range(4)]
                  for i in range(groups)]
        self.sync()
        self.dm("-rd", *self.BOPT, self.path("tree"), env=self.ENV, quiet=False)
        self.assertDmOk()
        self.assertGreater(self._max_file_seq(), 4)
        rows = summary_rows(self.out)
        self.assertEqual([str(groups)], rows["Duplicate groups"], self.out)
        self.sync()
        for paths in copies:
            for p in paths[1:]:
                self.assertTrue(files_share(paths[0], p), p)

    def test_partial_search_waits_for_its_workers(self):
        """--dedupe-options=partial streams too, and find_additional_dedupe()
        must not return while its pool still holds filerecs the producer is
        about to free (#123).

        The producer drains prior batches before the block-hash search (partial
        mode gives up cross-batch pipelining); many small windows exercise that
        drain path.
        The search runs on a persistent pool, and the producer reaps the
        previous batches right afterwards -- which frees their filerecs. The
        search used to rely on psearch_join() to wait, but that is a
        *progress* concern and no-ops during the dedupe phase, so nothing
        waited: a worker could still be dereferencing a filerec that
        free_batch() had freed. The window is microseconds wide, so it
        reproduced in only a few percent of runs (and only under
        valgrind/ASAN, since a plain build reads the freed memory silently).

        DUPEREMOVE_SEARCH_DELAY_MS holds every worker back so the producer wins
        the race every time, and free_batch() asserts the search is idle. On the
        unfixed code this aborts on the first reap; fixed, it just runs slower.
        Everything must still converge, and a rerun must be a no-op.
        """
        pairs = []
        for i in range(24):
            d = os.urandom(200000 + i)
            a = self.write(f"tree/a{i:02d}", d)
            b = self.write(f"tree/b{i:02d}", d)
            pairs.append((a, b))
        self.sync()

        env = dict(self.ENV, DUPEREMOVE_SEARCH_DELAY_MS="40")
        opts = ("-rd", "--dedupe-options=partial", *self.BOPT)
        self.dm(*opts, self.path("tree"), env=env)
        self.assertDmOk()   # SIGABRT here => the search returned too early
        self.sync()

        # partial was actually active: block hashes were stored
        self.assertGreater(
            self.hf_scalar("select count(*) from blocks"), 0,
            "block hashes stored under --dedupe-options=partial")
        for a, b in pairs:
            self.assertTrue(files_share(a, b),
                            f"{os.path.basename(a)} pair deduped")
        self.assertEqual(self._config_seq(), self._max_file_seq(),
                         "dedupe_seq watermark reached the final generation")

        self.dm(*opts, self.path("tree"), env=env)
        self.assertDmOk()
        self.assertNoNewSharing()

    def test_in_memory_dedupe_streams(self):
        # No --hashfile: the producer shares the in-memory handle and serializes
        # loads with the write lock. Dedupe must still happen on disk.
        pairs = []
        for i in range(12):
            d = os.urandom(30000 + i)
            a = self.write(f"tree/a{i}", d)
            b = self.write(f"tree/b{i}", d)
            pairs.append((a, b))
        self.sync()

        self.dm("-rd", *self.BOPT, self.path("tree"), env=self.ENV,
                hashfile=False)
        self.assertDmOk()
        self.sync()
        for a, b in pairs:
            self.assertTrue(files_share(a, b),
                            f"{os.path.basename(a)} deduped in-memory run")


@requires_reflink
class StreamingDedupeLayoutTest(_Streaming):
    # Counts physical extents, or needs an fsync-forced extent boundary to
    # dedupe a shared tail: see DuperemoveTest.serial.
    serial = True

    def test_a_group_of_many_batches_converges_to_one_extent(self):
        # 120 identical copies in many different generations, loaded in many
        # batches, must still converge onto a single physical extent, not one
        # cluster per batch.
        data = os.urandom(96 * 1024)
        paths = [self.write(f"tree/c{i:03d}", data) for i in range(120)]
        self.sync()

        self.dm("-rd", *self.BOPT, self.path("tree"), env=self.ENV)
        self.assertDmOk()
        self.sync()

        allphys = set()
        for p in paths:
            allphys |= phys_extents(p)
        self.assertEqual(len(allphys), 1,
                         f"all copies converge to one extent, got {len(allphys)}")
        self.assertEqual(self._config_seq(), self._max_file_seq())
        for p in (paths[0], paths[60], paths[-1]):
            with open(p, "rb") as f:
                self.assertEqual(f.read(), data, "content preserved")

        # The watermark covers every generation, so a rerun loads nothing; with
        # the watermark left behind it reloads and re-dedupes the shared copies.
        self.dm("-rd", *self.BOPT, self.path("tree"), env=self.ENV)
        self.assertDmOk()
        self.assertNoNewSharing()

    def test_whole_file_and_extent_passes_stream_together(self):
        # A whole-file triple plus an independent extent-only pair in the same
        # run: both passes feed the one pool without a drain between them.
        t = os.urandom(2 * MiB)
        wf = [self.write(f"tree/w{i}", t) for i in range(3)]
        # extent-only sharers: distinct heads, shared tail
        tail = os.urandom(2 * MiB)
        ext = [self.head_and_tail(f"tree/{name}", os.urandom(64 * 1024), tail)
               for name in ("x", "y")]
        self.sync()

        self.dm("-rd", *self.BOPT, self.path("tree"), env=self.ENV)
        self.assertDmOk()
        self.sync()

        self.assertShared(wf[0], wf[1], "whole-file triple deduped")
        self.assertShared(wf[1], wf[2], "whole-file triple deduped")
        self.assertShared(ext[0], ext[1], "extent tail deduped")
