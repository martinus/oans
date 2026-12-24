"""Neither hashing a file nor deduping it may update its access time.

A scan reads every byte of every file, so without O_NOATIME each one was
stamped as read - which is noise for anyone reading atimes and, on a relatime
mount, one metadata write per file. The dedupe phase reads the files it is about
to dedupe into the page cache, with the same effect.
"""

import os

from harness import DuperemoveTest, requires_reflink

DAY = 86400


class NoAtimeTest(DuperemoveTest):
    def _age_atime(self, path):
        """Put the atime well before the mtime, where relatime updates it."""
        st = os.stat(path)
        os.utime(path, ns=(st.st_mtime_ns - 10 * DAY * 10**9, st.st_mtime_ns))
        return os.stat(path).st_atime_ns

    def _need_atime(self):
        probe = self.path("probe")
        self.mkrand("probe", 64 * 1024)
        before = self._age_atime(probe)
        with open(probe, "rb") as f:
            f.read()
        if os.stat(probe).st_atime_ns == before:
            self.skipTest("the scratch filesystem does not update atime "
                          "(mounted noatime?)")

    def test_a_scan_leaves_atime_alone(self):
        self._need_atime()
        self.mkrand("tree/a", 256 * 1024)
        path = self.path("tree/a")
        before = self._age_atime(path)
        self.scan(self.path("tree"))
        self.assertDmOk()
        self.assertEqual(1, self.hf_query(
            "select count(*) from files where digest is not null")[0][0],
            "the file was not hashed, so the test proves nothing")
        self.assertEqual(before, os.stat(path).st_atime_ns,
                         "hashing the file updated its atime")

    @requires_reflink
    def test_a_dedupe_leaves_atime_alone(self):
        self._need_atime()
        data = os.urandom(256 * 1024)
        a, b = (self.write(f"tree/{n}", data) for n in "ab")
        before = [self._age_atime(p) for p in (a, b)]
        self.dedupe(self.path("tree"))
        self.assertDmOk()
        self.assertShared(a, b, "not deduped, so the test proves nothing")
        self.assertEqual(before, [os.stat(p).st_atime_ns for p in (a, b)],
                         "deduping the files updated their atime")
