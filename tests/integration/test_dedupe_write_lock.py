"""The dedupe phase leaves the hashfile's write lock free while it waits.

The dedupe workers' hashfile rows share one transaction across groups, and an
open transaction holds SQLite's write lock against every other process. Any
process that opens the hashfile read-write takes it too: dbfile_prepare()
writes the config table on every open, so `oans -R` or a second scan waits out
the 30 s busy timeout and fails ("database is locked"). The first version of
the batching committed a transaction only at the next group or the batch's
end, so while every worker sat in a long FIDEDUPERANGE (multi-GB files, a NAS:
minutes) the lock stayed held. The sink's timer now commits a transaction once
it is DEDUPE_COMMIT_AGE_NS (100 ms) old.

DUPEREMOVE_DEDUPE_DELAY_MS makes each group wait before its dedupe, which is
the long FIDEDUPERANGE: with one dedupe thread, each group's rows are written
and the next group is minutes, here seconds, away. Three groups, so the gap
after the timer's first commit is measured too: a timer that missed the news
of the next transaction (a lost wakeup) bounded only the first. The files of a
group share one extent and are not equal: the rows of whole-file groups are only
collected, and written at the batch's end, so with those no transaction was open
and the test passed without the timer.
Another connection probes the write lock the whole run (BEGIN IMMEDIATE with
no busy timeout) and the longest stretch it found taken must stay far below
the delay.
"""

import os
import sqlite3
import subprocess
import time

from harness import (DUPEREMOVE, DuperemoveTest, _is_wrapper_script,
                     requires_reflink, skip_without_hooks)

KiB = 1024
# Each second is 3 s of the suite's parallel phase, which this test sets. Under
# valgrind a short transaction can take 1.5 s on a loaded CI runner.
DELAY_MS = 5000 if _is_wrapper_script(DUPEREMOVE) else 2000
# The probe's verdict: the old code held the lock for at least DELAY_MS at a
# stretch (no timer twice that, a timer with the lost wakeup once); the timer
# commits after 100 ms.
LONGEST_OK = 0.75 * DELAY_MS / 1000
GROUPS = ("g1", "g2", "g3")


def _write_lock_taken(path):
    """Whether another connection holds the hashfile's write lock now."""
    con = sqlite3.connect(path, timeout=0, isolation_level=None)
    try:
        con.execute("BEGIN IMMEDIATE")
        con.execute("ROLLBACK")
        return False
    except sqlite3.OperationalError as e:
        if "locked" in str(e) or "busy" in str(e):
            return True
        raise
    finally:
        con.close()


@requires_reflink
class DedupeWriteLockTest(DuperemoveTest):
    def test_the_write_lock_is_free_while_no_group_is_written(self):
        for group in GROUPS:
            tail = os.urandom(256 * KiB)
            for f in "ab":
                self.head_and_tail(f"tree/{group}-{f}",
                                   os.urandom(64 * KiB), tail)
        self.sync()
        env = {"DUPEREMOVE_DEDUPE_DELAY_MS": str(DELAY_MS)}
        skip_without_hooks(env)
        # Scanned before: creating the hashfile is one transaction (#463), over
        # 1 s of it under valgrind on a loaded runner.
        self.dm("-r", self.path("tree"))
        self.assertDmOk()

        proc = subprocess.Popen(
            [DUPEREMOVE, "-q", "-rd", "--dedupe-threads=1",
             "--hashfile", self.hf, self.path("tree")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
            env=dict(os.environ, **env))
        longest = 0.0
        taken_since = None
        try:
            while proc.poll() is None:
                now = time.monotonic()
                # Probe only a hashfile oans has written: an empty file the
                # probe created would be a different start for it.
                if os.path.exists(self.hf) and os.path.getsize(self.hf):
                    if _write_lock_taken(self.hf):
                        if taken_since is None:
                            taken_since = now
                        longest = max(longest, now - taken_since)
                    else:
                        taken_since = None
                time.sleep(0.05)
            out = proc.communicate(timeout=60)[0]
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()

        self.assertEqual(0, proc.returncode, out)
        # Every group was deduped, so the delay ran each time.
        for group in GROUPS:
            self.assertShared(self.path(f"tree/{group}-a"),
                              self.path(f"tree/{group}-b"),
                              f"{group} was not deduped:\n{out}")
        self.assertLess(longest, LONGEST_OK,
                        f"the write lock was held {longest:.1f}s on end")
