"""After a partial `-d`, a run of blocks several files have is on disk once.

A block that is moved onto another one takes along nobody who was moved onto it
before, so where the pairs of three files overlap, the order of the requests
used to decide how many copies were left. Hence the physical blocks are counted
here, not the bytes reclaimed.

A second run reclaims nothing, and one without the first one's hashfile, which
searches every file again, moves no block if only one copy was left. (It may still ask the kernel for
ranges that are shared: a source inside an extent is not recognised as such.)
"""

import os

from harness import DuperemoveTest, fiemap_extents, requires_reflink

BS = 4096
KiB = 1 << 10


def block_map(path):
    """Physical block of each mapped logical block."""
    return {(lo + k) // BS: (ph + k) // BS
            for lo, ph, ln, _ in fiemap_extents(path)
            for k in range(0, ln, BS)}


@requires_reflink
class PartialOneCopyTest(DuperemoveTest):
    # Each file must be one extent: which extents have a duplicate matters.
    serial = True

    def setUp(self):
        super().setUp()
        self.blocks = {}

    def write(self, name, spec):
        """A file of one extent, a block per item of `spec`; equal items are
        equal blocks in every file, 0 is a block of zeroes."""
        for s in spec:
            self.blocks.setdefault(s, os.urandom(BS) if s else bytes(BS))
        return self.contiguous(f"t/{name}", b"".join(self.blocks[s] for s in spec),
                               max_extents=1)

    def dedupe(self, files):
        """How many physical blocks each content has after a run."""
        self.sync()
        before = self.tree_digest(self.path("t"))
        maps = []
        for run in ("first", "second", "from scratch"):
            if run == "from scratch":
                self.drop_hashfile()
            self.dm("-rd", self.path("t"), "--dedupe-options=partial", "-b", "4K")
            self.assertDmOk(run)
            if run == "second":
                self.assertReclaimedNothing("a second run found more")
            self.assertNotIn("Not deduped", self.out)
            self.sync()
            maps.append([block_map(path) for path, _ in files])
        self.assertEqual(before, self.tree_digest(self.path("t")))
        self.assertEqual(maps[0], maps[1])
        phys = {}
        for (_, spec), m in zip(files, maps[0]):
            for i, s in enumerate(spec):
                phys.setdefault(s, set()).add(m[i])
        copies = {s: len(p) for s, p in phys.items()}
        if set(copies.values()) == {1}:
            self.assertEqual(maps[0], maps[2])
        return copies

    def check_once(self, specs):
        files = [(self.write(n, spec), spec) for n, spec in specs]
        self.assertEqual({}, {s: n for s, n in self.dedupe(files).items() if n != 1})

    def test_a_third_version_differing_elsewhere(self):
        """The third one's run past its own change is a part of the run the
        first two share."""
        a = [1, 101] + list(range(2, 10))
        b = [1, 102] + list(range(2, 10))
        c = [1, 103, 2, 3, 4, 5, 104, 7, 8, 9]
        self.check_once([("a", a), ("b", b), ("c", c)])

    def test_versions_of_a_file_that_has_a_copy(self):
        """c and d are one whole-file group, which the search leaves alone."""
        tail = list(range(2, 40))
        self.check_once([("a", [1, 101] + tail), ("b", [1, 102] + tail),
                         ("c", [1, 103] + tail), ("d", [1, 103] + tail)])

    def test_a_run_from_another_version_than_the_first(self):
        """The files differ at the extent's first block, and one run is in
        the later two only."""
        self.check_once([("a", [101] + list(range(10, 20)) + [201, 202, 203]),
                         ("b", [102] + list(range(10, 20)) + [30, 31, 32]),
                         ("c", [103] + list(range(10, 20)) + [30, 31, 32])])

    def test_zeroes_within_one_file(self):
        """A run may not be moved onto itself: the kernel refuses it whole."""
        spec = [0] * 8 + [1] + [0] * 20
        f = self.write("f", spec)
        self.assertLessEqual(self.dedupe([(f, spec)])[0], 2)

    def test_a_source_that_an_extent_group_moves(self):
        """c's run is in b only, and the first part of it lies in an extent
        that is itself deduped onto a's. The search has to wait for that, or c
        shares what b gives up."""
        same, x = os.urandom(256 * KiB), os.urandom(64 * KiB)
        a = self.contiguous("t/a", same, max_extents=1)
        b = self.contiguous("t/b", same, max_extents=1)
        with open(b, "ab") as f:
            f.write(x)
            f.flush()
            os.fsync(f.fileno())
        c = self.contiguous("t/c", os.urandom(BS) + same[-128 * KiB:] + x,
                            max_extents=1)
        # The delay holds each group back, so that not waiting shows.
        self.dm("-dv", "--dedupe-options=partial", "-b", "4K", a, b, c,
                quiet=False, env={"DUPEREMOVE_DEDUPE_DELAY_MS": "300"})
        self.assertDmOk("dedupe")
        self.assertIn("Dedupe 1 extents", self.out)
        self.assertLess(self.out.index("Dedupe 1 extents"),
                        self.out.index("threads to search within extents"),
                        "searched before the extent group was deduped")
        self.sync()
        a, b, c = map(block_map, (a, b, c))
        self.assertEqual([a[k] for k in range(32, 64)] +
                         [b[k] for k in range(64, 80)],
                         [c[k] for k in range(1, 49)])
        self.assertEqual([a[k] for k in range(64)], [b[k] for k in range(64)])
