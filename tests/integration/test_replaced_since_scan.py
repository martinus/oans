"""A name that no longer holds the scanned file is left alone by the dedupe.

The dedupe phase opens each member by the name the scan stored, maybe days
later (a dedupe from the hashfile, a systemd timer). It opened whatever was
there: a FIFO hung the run for good, a symlink brought in a file outside the
scanned tree, which was then rewritten to share the group's storage, and so did
a parent directory swapped for a symlink. All of them count as changed since
the scan, and the rest of the group is deduped as ever.
"""

import os
from harness import DuperemoveTest, files_share, requires_reflink

MiB = 1 << 20


@requires_reflink
class ReplacedSinceScanTest(DuperemoveTest):

    def setUp(self):
        super().setUp()
        self.data = os.urandom(MiB)
        self.a, self.b, self.c = (
            self.write(f"tree/{n}", self.data) for n in ("a", "b", "sub/c"))
        self.sync()
        self.dm("-r", self.path("tree"))
        self.assertDmOk()

    def dedupe_as_recorded(self):
        """Dedupe the rows as they are: scan only an unrelated empty dir."""
        self.sync()
        empty = self.path("empty")
        os.makedirs(empty)
        self.dm("-d", "-r", empty, quiet=False, timeout=60)
        self.assertDmOk()
        self.assertNotIn(" failed", self.out)
        self.assertShared(self.a, self.b, "the members still there dedupe")

    def test_a_fifo_does_not_hang_the_dedupe(self):
        os.unlink(self.c)
        os.mkfifo(self.c)
        self.dedupe_as_recorded()

    def test_a_symlink_does_not_bring_in_a_file_outside_the_tree(self):
        outside = self.write("outside/c", self.data)
        os.unlink(self.c)
        os.symlink(outside, self.c)
        self.dedupe_as_recorded()
        self.assertFalse(files_share(outside, self.a),
                         "a file outside the scanned tree was deduped")

    def test_nor_does_a_directory_swapped_for_a_symlink(self):
        outside = self.write("outside/c", self.data)
        os.rename(self.path("tree/sub"), self.path("moved"))
        os.symlink(self.path("outside"), self.path("tree/sub"))
        self.dedupe_as_recorded()
        self.assertFalse(files_share(outside, self.a),
                         "a file outside the scanned tree was deduped")

    def test_nor_is_another_file_of_the_same_name(self):
        other = self.write("tree/new", self.data)
        os.rename(other, self.c)
        self.dedupe_as_recorded()
        self.assertFalse(files_share(self.c, self.a),
                         "a file nothing scanned was deduped")
