"""A whole-file pass that was stopped goes on where it was.

The pass goes over the groups of identical files in the order of their digest,
and a group's members have any generation, so the watermark moves only at its
end. Until then the hashfile's config has the pass's place: its highest
generation and the last group done. A run that starts from there must not look
at the finished groups again, and must not lose a file for it: one that was
scanned since can have a digest before the place as well as behind it.
"""

import os
import random
import signal
import subprocess
import time

import hashfile_fixtures as fx
from harness import (DUPEREMOVE, DuperemoveTest, files_share,
                     requires_real_binary, requires_reflink,
                     skip_without_hooks)

KiB = 1 << 10
GROUPS = 60
# Two pairs in a batch, and a generation for each file.
SMALL = {"DUPEREMOVE_FILES_PER_PASS": "4"}


class PlaceTest(DuperemoveTest):
    def setUp(self):
        super().setUp()
        self.tree = self.path("tree")
        # Always the same contents, so the same digests, on both sides of the
        # place.
        self.rng = random.Random(4096)
        self.groups = {}        # content: its files
        for i in range(GROUPS):
            self.pair(f"tree/{i}")

    def pair(self, name):
        head, tail = (self.rng.randbytes(8 * KiB) for _ in range(2))
        self.groups[head, tail] = [
            self.write(f"{name}{c}", head + bytes(64 * KiB) + tail)
            for c in "ab"]

    def run_tree(self, *extra, stop=None, env=None):
        env = dict(SMALL, **(env or {}))
        if stop:
            env["DUPEREMOVE_INTERRUPT_AFTER_BATCHES"] = str(stop)
        self.dm("-rd", "-B", "1", "--dedupe-threads=2", *extra, self.tree,
                quiet=False, env=env)
        if stop:
            self.assertEqual(130, self.rc, self.out)
        else:
            self.assertDmOk()

    def place(self):
        """The unfinished pass's last generation, and the last group done."""
        got = dict(self.hf_query("select keyname, keyval from config "
                                 "where keyname like 'file_pass_%'"))
        if not got:
            return None
        self.assertEqual(3, len(got), got)
        return (got["file_pass_sequence"],
                (got["file_pass_digest"], got["file_pass_size"]))

    def done(self, files):
        """Whether the group of `files` is before the place."""
        key = self.hf_query("select digest, size from files where filename = ?",
                            (files[0],))[0]
        return key <= self.place()[1]

    def shared(self):
        return sum(all(files_share(files[0], f) for f in files[1:])
                   for files in self.groups.values())

    def assertAllDone(self):
        for files in self.groups.values():
            for f in files[1:]:
                self.assertShared(files[0], f)
        self.assertIsNone(self.place())
        self.assertEqual(self.hf_scalar("select max(dedupe_seq) from files"),
                         self.hf_config("dedupe_sequence"))
        self.dm("-rd", self.tree, quiet=False)
        self.assertDmOk()
        self.assertReclaimedNothing()
        self.assertEqual(0, self.already_shared())

    def add_files(self, tag):
        """Copies of old files and new pairs, each on both sides of the place.
        One copy of three has a hole, which wins it the election: the files of
        its group have to move, also if they have just been deduped. Returns the
        new files whose group was done."""
        late = []
        for i, ((head, tail), files) in enumerate(list(self.groups.items())):
            if i % 3 == 2:
                continue
            name = f"tree/{tag}-{i}"
            if self.done(files):
                late.append(self.path(name))
            files.append(self.make_sparse(name, head, 64 * KiB, tail)
                         if i % 3 else self.write(
                             name, head + bytes(64 * KiB) + tail))
        self.assertGreater(len(late), 2)
        self.assertLess(len(late), len(self.groups) - 3)
        for i in range(10):
            self.pair(f"tree/{tag}-new{i}")
        return late


@requires_reflink
class UnfinishedPassTest(PlaceTest):
    def test_each_run_dedupes_what_the_last_one_did_not(self):
        top, place = 0, None
        for _ in range(3):
            before = self.shared()
            self.run_tree(stop=8)
            # At most two of the batches were still in flight. The last run
            # finished some groups of its own two after the place it stored:
            # this one meets them again.
            again = self.already_shared()
            self.assertGreaterEqual(self.shared() + again, before + 12)
            self.assertLessEqual(again, 4,
                                 "a run went over the last one's groups")
            self.assertEqual(0, self.hf_config("dedupe_sequence"))
            self.assertEqual(0, self.hf_config("extent_sequence"))
            hi, key = self.place()
            self.assertEqual(top or hi, hi, "an unchanged tree has no new "
                                            "generation")
            if place:
                self.assertGreater(key, place)
            top, place = hi, key
        self.assertEqual(top, self.hf_scalar(
            "select max(dedupe_seq) from files"))
        self.run_tree()
        self.assertLessEqual(self.already_shared(), 4)
        self.assertAllDone()

    def test_files_added_since_are_deduped_whatever_their_digest(self):
        self.run_tree(stop=10)
        hi = self.place()[0]
        late = self.add_files("x")
        self.run_tree()
        seqs = dict(self.hf_query("select filename, dedupe_seq from files"))
        for f in late:
            self.assertGreater(seqs[f], hi, "the scan gave it a generation "
                                            "that counts as done")
        self.assertAllDone()

    def test_so_are_those_of_runs_that_are_stopped_again(self):
        """In the rest of the first pass, in the pass over the files scanned
        since, and in the one over those after it."""
        self.run_tree(stop=10)
        hi, key = self.place()
        self.add_files("x")
        self.run_tree(stop=5)
        self.assertEqual(hi, self.place()[0])
        self.assertGreater(self.place()[1], key)
        self.assertEqual(0, self.hf_config("dedupe_sequence"))
        # A scan alone does not touch the place, and numbers its files above it.
        place = self.place()
        os.utime(self.path("tree/0a"))
        self.scan(self.tree)
        self.assertDmOk()
        self.assertEqual(place, self.place())
        self.assertGreater(self.hf_scalar(
            "select dedupe_seq from files where filename = ?",
            (self.path("tree/0a"),)), hi)

        # 25 batches are left of the first pass at most.
        self.run_tree(stop=40)
        self.assertEqual(hi, self.hf_config("dedupe_sequence"))
        self.assertGreater(self.place()[0], hi)
        self.add_files("y")
        self.run_tree()
        self.assertAllDone()

    def test_the_files_of_earlier_runs_follow_a_target_scanned_since(self):
        """Two stopped runs in a row. The rest of the first pass moves its files
        onto a target scanned after it, and one of them, which has got that
        one's hole and is older, is the target from then on. The files of the
        first run, which is complete, are not new in any pass after that."""
        self.run_tree()
        for i, ((head, tail), files) in enumerate(self.groups.items()):
            files.append(self.write(f"tree/{i}n", head + bytes(64 * KiB) + tail))
        self.run_tree(stop=5)
        hi, _ = self.place()
        for i, ((head, tail), files) in enumerate(self.groups.items()):
            files.append(self.make_sparse(f"tree/{i}t", head, 64 * KiB, tail))
        self.run_tree(stop=10)
        self.assertEqual(hi, self.place()[0], "stopped in the first pass")
        self.run_tree()
        self.assertAllDone()

    def test_a_run_of_whole_files_only_goes_on_too(self):
        self.run_tree(stop=8)
        place = self.place()
        self.run_tree("--dedupe-options=only_whole_files", stop=5)
        self.assertGreater(self.place()[1], place[1])
        self.assertLessEqual(self.already_shared(), 4)
        self.run_tree()
        self.assertLessEqual(self.already_shared(), 4)
        self.assertAllDone()

    def test_a_report_lists_what_is_left_and_moves_nothing(self):
        self.run_tree(stop=10)
        place = self.place()
        self.dm("-r", "-B", "1", self.tree, quiet=False, env=SMALL)
        self.assertDmOk()
        for files in self.groups.values():
            self.assertEqual(self.done(files), files[0] + '"' not in self.out,
                             files[0])
        self.assertEqual(place, self.place())
        self.assertEqual(0, self.hf_config("dedupe_sequence"))
        self.run_tree()
        self.assertAllDone()

    def test_a_place_that_makes_no_sense_is_none(self):
        """Damaged, or half of it lost: the pass starts over."""
        for sql in ("update config set keyval = 0 where keyname = "
                    "'file_pass_sequence'",
                    "update config set keyval = 1 << 30 where keyname = "
                    "'file_pass_sequence'",
                    "update config set keyval = x'ff' where keyname = "
                    "'file_pass_digest'",
                    "delete from config where keyname = 'file_pass_size'"):
            with self.subTest(sql=sql):
                self.drop_hashfile()
                self.run_tree(stop=6)
                self.assertIsNotNone(self.place())
                self.hf_exec(sql)
                self.run_tree()
                self.assertAllDone()

    def test_a_5_0_hashfile_keeps_the_place_too(self):
        """What every user of 1.16.1 has. The scan makes it 5.1, which 1.16.1
        does not touch: it numbers new files from dedupe_sequence + 1, which an
        unfinished pass counts as done."""
        os.makedirs(self.path("empty"))
        self.scan(self.path("empty"))
        fx.make_5_0(self.hf)
        self.scan(self.tree, "-B", "1")
        self.assertDmOk()
        fx.make_5_0(self.hf)
        rows = "select id, filename, path_hash, dedupe_seq from files"
        before = self.hf_query(rows)

        self.run_tree(stop=8)
        self.assertEqual(before, self.hf_query(rows), "hashed again")
        self.assertEqual(1, self.hf_config("version_minor"))
        place = self.place()
        self.assertIsNotNone(place)
        self.assertEqual(0, self.hf_config("dedupe_sequence"))
        shared = self.shared()
        self.assertGreater(shared, 8)

        self.run_tree(stop=8)
        self.assertLessEqual(self.already_shared(), 4)
        self.assertGreater(self.place()[1], place[1])
        self.assertGreater(self.shared(), shared + 8)
        self.run_tree()
        self.assertLessEqual(self.already_shared(), 4)
        self.assertAllDone()
        self.assertEqual(before, self.hf_query(rows))


@requires_reflink
class RetryBesideAPlaceTest(PlaceTest):
    """Files that fail in a run that begins at a place, or is stopped again."""

    def setUp(self):
        super().setUp()
        if os.geteuid() == 0:
            self.skipTest("root opens a mode-000 file anyway")

    def fail_files(self):
        """A new copy of a group that is done, and a file of one that is the
        next, unreadable from here on."""
        late = self.add_files("x")
        # Hashed first, or the scan skips them.
        self.scan(self.tree, "-B", "1")
        self.assertDmOk()
        left = [files for files in self.groups.values()
                if not self.done(files) and len(files) == 3]
        left.sort(key=lambda files: self.hf_query(
            "select digest from files where filename = ?", (files[0],)))
        bad = [late[0], left[0][1], left[1][0], left[-1][2]]
        for f in bad:
            os.chmod(f, 0)
        return bad

    def readable_again(self, bad):
        for f in bad:
            os.chmod(f, 0o644)
        self.run_tree()
        self.assertAllDone()

    def test_a_run_to_the_end(self):
        self.run_tree(stop=10)
        bad = self.fail_files()
        self.dm("-rd", "-B", "1", self.tree, env=SMALL)
        self.assertIsNone(self.place())
        self.assertGreater(self.hf_scalar(
            "select dedupe_seq from files where filename = ?", (bad[1],)),
            self.hf_config("dedupe_sequence"))
        self.readable_again(bad)

    def test_a_run_stopped_again(self):
        """In the first pass, and in the second."""
        for stop in (6, 45):
            with self.subTest(stop=stop):
                self.run_tree(stop=10)
                bad = self.fail_files()
                self.dm("-rd", "-B", "1", self.tree, env=dict(
                    SMALL, DUPEREMOVE_INTERRUPT_AFTER_BATCHES=str(stop)))
                self.assertEqual(130, self.rc, self.out)
                hi = self.place()[0]
                self.assertGreater(self.hf_scalar(
                    "select dedupe_seq from files where filename = ?",
                    (bad[1],)), hi, "a pass that is to go on behind it has it")
                self.readable_again(bad)
                self.tearDown()
                self.setUp()

    @requires_real_binary       # the kill must reach oans, not a wrapper
    def test_a_killed_run(self):
        """No end of the phase, so no new generation: the place that is stored
        must be before the first group that failed."""
        self.run_tree(stop=10)
        place = self.place()
        bad = self.fail_files()
        env = dict(os.environ, DUPEREMOVE_DEDUPE_DELAY_MS="20", **SMALL)
        skip_without_hooks(env)
        # The last group of the first pass that has only good files.
        last = max((files for files in self.groups.values()
                    if not self.done(files) and not set(files) & set(bad)),
                   key=lambda files: self.hf_query(
                       "select digest from files where filename = ?",
                       (files[0],)))
        p = subprocess.Popen(
            [DUPEREMOVE, "-q", "--dedupe-threads=1", "--hashfile", self.hf,
             "-rd", "-B", "1", self.tree],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        try:
            deadline = time.monotonic() + 60
            while not files_share(last[0], last[1]):
                self.assertIsNone(p.poll(), "the run ended before the kill")
                self.assertLess(time.monotonic(), deadline)
                time.sleep(0.002)
        finally:
            p.send_signal(signal.SIGKILL)
            p.wait()
        self.assertEqual(-signal.SIGKILL, p.returncode)
        self.assertEqual(place[0], self.place()[0])
        self.assertFalse(self.done([bad[1]]))
        self.readable_again(bad)
