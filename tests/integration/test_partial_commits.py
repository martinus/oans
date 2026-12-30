"""Partial mode shares the hashfile's transactions among groups.

The block search's threads open hashfile handles of their own in the middle of
the dedupe phase, and an open writes the config table, which an open transaction
of the phase refuses ("database is locked"): the threads then search nothing.
Partial mode therefore used to commit after every group. Now the drain before
the search leaves no transaction open, so the groups are committed together as
in every other mode, and the search still has to find its handles.

Each window holds pairs with a common tail, an extent group whose rows a
transaction collects, and files that only the block search can match; whole-file
pairs go before all of them. The delay per group keeps groups in
flight when the producer gets to the search, and the one per search thread has
the threads open their handles after the first group began its transaction.
Without the drain the run then hangs, and the per-test timeout reports it.
"""

import os
import re

from harness import DuperemoveTest, block_map, files_share, requires_reflink

BS = 4096
PAIRS = 16
BLOCKS = 16
ARGS = ("--dedupe-options=partial", "-b", "4K", "-B", "8",
        "--io-threads=4")
ENV = {"DUPEREMOVE_FILES_PER_PASS": "16", "DUPEREMOVE_DEDUPE_DELAY_MS": "10",
       "DUPEREMOVE_SEARCH_DELAY_MS": "15", "DUPEREMOVE_SCAN_STATS": "1"}
_STATS_RE = re.compile(r"scan-stats: dedupe .*groups=(\d+) commits=(\d+)")


@requires_reflink
class PartialCommitsTest(DuperemoveTest):

    def _tree(self):
        """Whole-file pairs, pairs with a common tail, and pairs that differ in
        one block."""
        whole, tails, partial = [], [], []
        for i in range(PAIRS):
            whole.append(self.mkdup(f"t/w{i:02d}a", f"t/w{i:02d}b", 20000 + i))
            tail = os.urandom(BLOCKS * BS)
            tails.append([self.head_and_tail(f"t/e{i:02d}{c}",
                                             os.urandom(BLOCKS * BS), tail)
                          for c in "ab"])
            data = bytearray(os.urandom(BLOCKS * BS))
            a = self.write(f"t/p{i:02d}a", bytes(data))
            data[5 * BS:6 * BS] = os.urandom(BS)
            b = self.write(f"t/p{i:02d}b", bytes(data))
            partial.append((a, b))
        self.sync()
        return whole + tails, partial

    def _check_shared(self, exact, partial):
        for a, b in exact:
            self.assertTrue(files_share(a, b), a)
        for a, b in partial:
            ma, mb = block_map(a), block_map(b)
            self.assertEqual(set(range(BLOCKS)) - {5},
                             {i for i in range(BLOCKS) if ma[i] == mb[i]}, a)

    def _check_commits(self):
        self.assertDmOk("partial dedupe")
        self.assertNotIn("locked", self.out)
        self.assertNotIn("Couldn't open", self.out)
        groups, commits = map(int, _STATS_RE.search(self.out).groups())
        self.assertGreaterEqual(groups, 3 * PAIRS)
        self.assertLess(commits, groups, "a commit per group")

    def test_the_search_works_beside_shared_transactions(self):
        tree = self._tree()
        self.dm("-rd", *ARGS, self.path("t"), env=ENV)
        self._check_commits()
        self._check_shared(*tree)
        self.assertEqual(self.hf_scalar("select max(dedupe_seq) from files"),
                         self.hf_config("dedupe_sequence"))

        self.dm("-rd", *ARGS, self.path("t"), env=ENV)
        self.assertDmOk("second run")
        self.assertReclaimedNothing("a second run found more")

    def test_in_memory_too(self):
        """Shared cache: a conflict there fails at once (SQLITE_LOCKED)."""
        tree = self._tree()
        self.dm("-rd", *ARGS, self.path("t"), env=ENV, hashfile=False)
        self._check_commits()
        self._check_shared(*tree)

    def test_an_interrupted_run_leaves_the_rest_to_the_next(self):
        """What it did not finish is done again, no generation is skipped."""
        tree = self._tree()
        self.dm("-rd", *ARGS, self.path("t"),
                env=dict(ENV, DUPEREMOVE_INTERRUPT_AFTER_BATCHES="1"))
        self.assertEqual(130, self.rc, self.out)
        self.assertLess(self.hf_config("dedupe_sequence"),
                        self.hf_scalar("select max(dedupe_seq) from files"))

        self.dm("-rd", *ARGS, self.path("t"), env=ENV)
        self.assertDmOk("the run after it")
        self._check_shared(*tree)
