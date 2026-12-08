"""A run is background work: nice 19 and the idle I/O class, like the systemd
unit, unless --priority=normal.

The unit tests check priority_lower() and priority_describe() in a child;
these check main()'s wiring: that it runs before the first thread, that the
option reaches it, and that report modes leave the priority alone.
"""

import os
import shutil
import signal
import subprocess

from harness import (DUPEREMOVE, DuperemoveTest, _settle_scratch,
                     skip_without_hooks,
                     requires_real_binary, requires_reflink)

MiB = 1 << 20


def _io_class(tid):
    """ionice(1)'s class word for a thread ("idle", "none", "best-effort")."""
    out = subprocess.run(["ionice", "-p", str(tid)], capture_output=True,
                         text=True, check=True).stdout
    return out.split(":")[0].strip()


class PriorityTest(DuperemoveTest):
    def _threads_mid_scan(self, *args, io=True):
        """Stop a scan at its first hash checkpoint, then let it finish.

        Returns {tid: (nice, io class)} for each of its threads; the class is
        None without `io` or without ionice(1)."""
        # One file and one csum worker: each worker that reaches the
        # checkpoint stops the run again, and only one SIGCONT is sent.
        self.mkrand("tree/image", 2 * MiB)
        _settle_scratch()   # extents must exist to be hashed

        env = dict(os.environ,
                   DUPEREMOVE_CHECKPOINT_BYTES=str(MiB),
                   DUPEREMOVE_CHECKPOINT_PAUSE="1")
        skip_without_hooks(env)
        io = io and shutil.which("ionice") is not None
        p = subprocess.Popen(
            [DUPEREMOVE, "-q", "--io-threads=1", *args,
             "--hashfile", self.hf, "-r", self.path("tree")],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        threads = {}
        try:
            _, status = os.waitpid(p.pid, os.WUNTRACED)
            self.assertTrue(os.WIFSTOPPED(status),
                            "the run ended before its first hash checkpoint")
            # A thread that was already exiting (a walker done with its
            # directories) is listed but gone when read: skip it. CI's
            # xfs leg lost one between listdir() and getpriority().
            for tid in os.listdir(f"/proc/{p.pid}/task"):
                try:
                    threads[int(tid)] = (
                        os.getpriority(os.PRIO_PROCESS, int(tid)),
                        _io_class(tid) if io else None)
                except (ProcessLookupError, subprocess.CalledProcessError):
                    if os.path.exists(f"/proc/{p.pid}/task/{tid}"):
                        raise
        finally:
            if p.poll() is None:
                os.kill(p.pid, signal.SIGCONT)
        self.assertEqual(0, p.wait(timeout=60), "the resumed run failed")
        # The main thread and the csum worker.
        self.assertGreaterEqual(len(threads), 2, threads)
        return threads

    @requires_reflink
    @requires_real_binary   # the hook stops oans, not a wrapper around it
    def test_every_thread_runs_at_nice_19_and_idle_io(self):
        threads = self._threads_mid_scan()
        for tid, (nice, io) in threads.items():
            self.assertEqual(19, nice, f"thread {tid}: {threads}")
            if io is not None:
                self.assertEqual("idle", io, f"thread {tid}: {threads}")

    @requires_reflink
    @requires_real_binary
    def test_priority_normal_keeps_the_inherited_one(self):
        mine = os.getpriority(os.PRIO_PROCESS, 0)
        if mine == 19:
            self.skipTest("the suite runs at nice 19 already")
        threads = self._threads_mid_scan("--priority=normal", io=False)
        for tid, (nice, _io) in threads.items():
            self.assertEqual(mine, nice, f"thread {tid}: {threads}")

    def test_v_names_the_priority(self):
        self.write("tree/a", b"a" * 8192)
        self.dm("-v", "-r", self.path("tree"), quiet=False)
        self.assertDmOk()
        self.assertIn("Priority: nice 19, I/O class idle (--priority=low)\n",
                      self.out)

    def test_v_names_a_kept_priority(self):
        self.write("tree/a", b"a" * 8192)
        self.dm("-v", "--priority=normal", "-r", self.path("tree"),
                quiet=False)
        self.assertDmOk()
        mine = os.getpriority(os.PRIO_PROCESS, 0)
        self.assertIn(f"Priority: nice {mine}, I/O class ", self.out)
        self.assertIn(" (--priority=normal)\n", self.out)

    def test_a_report_mode_keeps_the_inherited_priority(self):
        """-L and the other report modes end before the priority is set."""
        self.write("tree/a", b"a" * 8192)
        self.dm("-r", self.path("tree"))
        self.assertDmOk()
        self.dm("-v", "-L", quiet=False)
        self.assertDmOk()
        self.assertIn("tree/a", self.out)
        self.assertNotIn("Priority:", self.out)
