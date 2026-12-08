"""A run is background work: nice 19 and the idle I/O class, like the systemd
unit, unless --priority=normal.

main() lowers its own thread before any other starts. Linux keeps both values
per thread and a new thread copies its creator's, so every walker, csum worker
and dedupe worker runs at the lowered priority without setting it itself. The
unit tests check priority_apply() in a child; these check the wiring: that it
runs, that it runs before the first thread, and that the option reaches it.
"""

import os
import shutil
import signal
import subprocess

from harness import (DUPEREMOVE, DuperemoveTest, _settle_scratch,
                     skip_without_hooks,
                     requires_real_binary, requires_reflink)

MiB = 1 << 20


def _nice(pid, tid):
    with open(f"/proc/{pid}/task/{tid}/stat") as f:
        # Field 19; the command name in field 2 may hold spaces.
        return int(f.read().rsplit(")", 1)[1].split()[16])


def _io_class(tid):
    """ionice(1)'s class word for a thread ("idle", "none", "best-effort")."""
    out = subprocess.run(["ionice", "-p", str(tid)], capture_output=True,
                         text=True, check=True).stdout
    return out.split(":")[0].strip()


class PriorityTest(DuperemoveTest):
    def _threads_mid_scan(self, *args):
        """Stop a scan at its first hash checkpoint and return {tid: (nice, io class or None)} for each of its threads, then
        let it finish."""
        # One file and one csum worker: each worker that reaches the
        # checkpoint stops the run again, and only one SIGCONT is sent.
        self.mkrand("tree/image", 4 * MiB)
        _settle_scratch()   # extents must exist to be hashed

        env = dict(os.environ,
                   DUPEREMOVE_CHECKPOINT_BYTES=str(MiB),
                   DUPEREMOVE_CHECKPOINT_PAUSE="1")
        skip_without_hooks(env)
        has_ionice = shutil.which("ionice") is not None
        p = subprocess.Popen(
            [DUPEREMOVE, "-q", "--io-threads=1", *args,
             "--hashfile", self.hf, "-r", self.path("tree")],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        threads = {}
        try:
            _, status = os.waitpid(p.pid, os.WUNTRACED)
            self.assertTrue(os.WIFSTOPPED(status),
                            "the run ended before its first hash checkpoint")
            for tid in os.listdir(f"/proc/{p.pid}/task"):
                threads[int(tid)] = (_nice(p.pid, tid),
                                     _io_class(tid) if has_ionice else None)
        finally:
            if p.poll() is None:
                os.kill(p.pid, signal.SIGCONT)
        self.assertEqual(0, p.wait(timeout=60), "the resumed run failed")
        # The main thread and the csum worker.
        self.assertGreaterEqual(len(threads), 2, threads)
        return threads, has_ionice

    @requires_reflink
    @requires_real_binary   # the hook stops oans, not a wrapper around it
    def test_every_thread_runs_at_nice_19_and_idle_io(self):
        threads, has_ionice = self._threads_mid_scan()
        for tid, (nice, io) in threads.items():
            self.assertEqual(19, nice, f"thread {tid}: {threads}")
            if has_ionice:
                self.assertEqual("idle", io, f"thread {tid}: {threads}")

    @requires_reflink
    @requires_real_binary
    def test_priority_normal_keeps_the_inherited_one(self):
        mine = os.getpriority(os.PRIO_PROCESS, 0)
        if mine == 19:
            self.skipTest("the suite runs at nice 19 already")
        threads, _ = self._threads_mid_scan("--priority=normal")
        for tid, (nice, _io) in threads.items():
            self.assertEqual(mine, nice, f"thread {tid}: {threads}")

    def test_v_names_the_priority(self):
        self.write("tree/a", b"a" * 8192)
        self.dm("-v", "-r", self.path("tree"), quiet=False)
        self.assertDmOk()
        self.assertIn("Priority: nice 19, I/O class idle (", self.out)

    def test_v_names_a_kept_priority(self):
        self.write("tree/a", b"a" * 8192)
        self.dm("-v", "--priority=normal", "-r", self.path("tree"),
                quiet=False)
        self.assertDmOk()
        mine = os.getpriority(os.PRIO_PROCESS, 0)
        self.assertIn(f"Priority: nice {mine}, I/O class ", self.out)
        self.assertIn("(--priority=normal: as inherited)", self.out)

    def test_a_bad_priority_is_refused(self):
        self.write("tree/a", b"a" * 8192)
        self.dm("--priority=idle", "-r", self.path("tree"))
        self.assertEqual(1, self.rc)
        self.assertIn("Error: --priority takes 'low' or 'normal', "
                      "'idle' found", self.out)
