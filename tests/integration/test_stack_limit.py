"""A run works under a small stack limit (`ulimit -s`).

glibc carves a thread's thread-local storage out of its stack, and sizes that
stack by the limit. A 1 MiB thread-local read buffer therefore crashed every
run at `ulimit -s 1024` or less, before the first file was hashed.
"""

import os
import re
import resource
import subprocess

from harness import (DUPEREMOVE, DuperemoveTest, _settle_scratch,
                     requires_reflink)
from test_progress_tty import _run_in_pty

KiB = 1 << 10
MiB = 1 << 20
STACK = 256 * KiB


def _limit_stack():
    resource.setrlimit(resource.RLIMIT_STACK, (STACK, STACK))


@requires_reflink
class StackLimitTest(DuperemoveTest):
    def _tree(self):
        big, small = os.urandom(3 * MiB), os.urandom(64 * KiB)
        for i in range(2):
            self.write(f"tree/big{i}", big)
        for i in range(8):
            self.write(f"tree/small{i}", small)
            self.write(f"tree/other{i}", small[:32 * KiB] + os.urandom(4096))
        _settle_scratch()
        return self.path("tree")

    def test_a_run_works_with_a_small_stack(self):
        tree = self._tree()
        for options in ((), ("--dedupe-options=partial",)):
            with self.subTest(options=options):
                self.drop_hashfile()
                p = subprocess.run(
                    [DUPEREMOVE, "-rd", "--hashfile", self.hf, *options, tree],
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                    preexec_fn=_limit_stack)
                self.assertEqual(0, p.returncode, p.stdout)
                self.assertNoSanitizerReport(p.stdout)
        self.assertShared(self.path("tree/big0"), self.path("tree/big1"))
        self.assertShared(self.path("tree/small0"), self.path("tree/small7"))

    def test_the_progress_block_draws_with_a_small_stack(self):
        tree = self._tree()
        data = _run_in_pty(["bash", "-c", f'ulimit -s {STACK // KiB} && exec "$@"',
                            "-", DUPEREMOVE, "-rd", "--hashfile", self.hf, tree])
        self.assertTrue(re.search(rb"\d+ threads?:", data),
                        "no progress block was drawn")
        self.assertShared(self.path("tree/big0"), self.path("tree/big1"))
