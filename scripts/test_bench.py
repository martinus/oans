#!/usr/bin/env python3
"""Hermetic tests for bench.py's pure parts. No build, no tree, no oans run.

    python3 scripts/test_bench.py      # also in `make lint`

`--stats` reads the `scan-stats:` lines generically, so a wrong key reads like a
real counter: these pin the keys on lines copied from real runs. The `-d` guard
and the hashfile copy are what stand between a benchmark and the user's data
(`CLAUDE.md`): a guard that misses `-rd`, or a copy that writes the original,
would show nothing until it did the damage.
"""

import contextlib
import importlib.util
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
_spec = importlib.util.spec_from_file_location("bench", HERE / "bench.py")
bench = importlib.util.module_from_spec(_spec)
# dataclasses looks its module up in sys.modules (Python 3.14 failed without it).
sys.modules["bench"] = bench
_spec.loader.exec_module(bench)

# One run's stderr, cold `many` (250k files), trimmed to one line per kind.
RUN = """\
scan-stats: write lock held 199.265ms by 1 wal-checkpoint: commit 199.262ms (autocheckpoint 60.377ms), checkpoint 0.003ms, units 0.000ms; cache pages written 12075 (spilled 0)
scan-stats: walk walkers=16
scan-stats: layout-copies files=0 bytes-not-read=0
scan-stats: csum-queue workers=32 pops=250000 empty-waits=32 (0.0% starved); write-lock acquisitions=31267 contended=13051 (41.7%); lock-wait total=7.51s avg=575.4us
scan-stats: consumer files=250000 loop=1.750s walk-wait=0.000s (0 empty) describe=0.048s row-write=1.556s (250000 rows in 15625 batches, lock-wait=0.459s, contended 5020 of 15625) handoff=0.043s; write-lock acquisitions=15625 contended=5020 lock-wait=0.459s, others acquisitions=15642 contended=8031 lock-wait=7.051s
scan-stats: write-lock holds=31267 total=2.360569s avg=75.5us max=0.199266s (<1ms 31265, <10ms 0, <100ms 1, >=100ms 1)
scan-stats: scan-writer commits=2 total=0.297367s max=0.199262s; checkpoints=1 total=0.000003s max=0.000003s; autocheckpoints=2 total=0.098038s max=0.060377s; wal-frames max=12124; cache-pages written=18884 spilled=0; slow-holds=2
scan-stats: csum-phases workers=32 wall=4.458746s queue=0.545026s open=1.371509s fiemap=4.531608s read=126.601141s hash=0.355969s lock-wait=7.051361s holding=0.977778s other=-0.886227s; sum=142.320619s of 32x4.458746s=142.679864s
scan-stats: csum-batches files=250000 batches=15640 (full 15611, alone 0, wait 0, end 29)
scan-stats: dedupe wall=1.000s groups=5 commits=2 (0.100s, 1 by age); write-lock acquisitions=3 contended=0 lock-wait=0.000s holds=3 held=0.010s
eta-calibration: overhead=65.9us/file hash=67.88s/GiB -> ideal weight 1 KiB/file (using 32 KiB)
12.34 1.00 2.00 4096
"""


class ParseScanStats(unittest.TestCase):
    def setUp(self):
        self.s = bench.parse_scan_stats(RUN)

    def test_named_fields_carry_value_and_unit(self):
        self.assertEqual(self.s["walk.walkers"], (16.0, ""))
        self.assertEqual(self.s["consumer.loop"], (1.75, "s"))
        self.assertEqual(self.s["csum-queue.lock-wait.avg"], (575.4, "us"))
        self.assertEqual(self.s["csum-phases.other"], (-0.886227, "s"))

    def test_bare_numbers_take_the_word_beside_them(self):
        self.assertEqual(self.s["consumer.walk-wait.empty"], (0.0, ""))
        self.assertEqual(self.s["consumer.row-write.rows"], (250000.0, ""))
        self.assertEqual(self.s["consumer.row-write.batches"], (15625.0, ""))
        self.assertEqual(self.s["consumer.row-write.contended"], (5020.0, ""))
        self.assertEqual(self.s["consumer.row-write.contended-of"], (15625.0, ""))
        self.assertEqual(self.s["csum-queue.empty-waits.starved"], (0.0, "%"))
        self.assertEqual(self.s["csum-queue.write-lock.contended.pct"], (41.7, "%"))
        self.assertEqual(self.s["csum-batches.batches.end"], (29.0, ""))
        self.assertEqual(self.s["dedupe.commits.time"], (0.1, "s"))
        self.assertEqual(self.s["dedupe.commits.by-age"], (1.0, ""))

    def test_a_histogram_bucket_names_itself(self):
        self.assertEqual(self.s["write-lock.<1ms"], (31265.0, ""))
        self.assertEqual(self.s["write-lock.>=100ms"], (1.0, ""))
        self.assertNotIn("write-lock.>", self.s)

    def test_segments_after_a_semicolon_or_comma_are_qualified(self):
        # Three lock-waits on the consumer line, each its own counter.
        self.assertEqual(self.s["consumer.row-write.lock-wait"], (0.459, "s"))
        self.assertEqual(self.s["consumer.write-lock.lock-wait"], (0.459, "s"))
        self.assertEqual(self.s["consumer.others.lock-wait"], (7.051, "s"))
        self.assertEqual(self.s["consumer.others.acquisitions"], (15642.0, ""))
        # A segment led by a field is named by it.
        self.assertEqual(self.s["scan-writer.checkpoints"], (1.0, ""))
        self.assertEqual(self.s["scan-writer.autocheckpoints.max"], (0.060377, "s"))
        self.assertEqual(self.s["scan-writer.wal-frames.max"], (12124.0, ""))
        self.assertEqual(self.s["scan-writer.cache-pages.written"], (18884.0, ""))
        self.assertEqual(self.s["scan-writer.slow-holds"], (2.0, ""))
        self.assertEqual(self.s["csum-phases.sum"], (142.320619, "s"))

    def test_only_scan_stats_lines_and_no_slow_hold(self):
        kinds = {k.split(".")[0] for k in self.s}
        self.assertEqual(kinds, {"walk", "layout-copies", "csum-queue", "consumer",
                                 "write-lock", "scan-writer", "csum-phases",
                                 "csum-batches", "dedupe"})

    def test_a_repeated_key_is_numbered_not_overwritten(self):
        s = bench.parse_scan_stats("scan-stats: x a=1 a=2\n")
        self.assertEqual(s, {"x.a": (1.0, ""), "x.a#2": (2.0, "")})


def cell(label, *runs):
    c = bench.Cell(label, "oans", None)
    c.samples = [bench.Sample(1.0, 0.0, 0.0, 0.0, r) for r in runs]
    return c


class StatsRows(unittest.TestCase):
    def test_most_different_first_median_per_cell(self):
        a = cell("a", {"x": (1.0, "s"), "y": (1.0, "s")},
                 {"x": (1.0, "s"), "y": (1.2, "s")}, {"x": (9.0, "s"), "y": (1.1, "s")})
        b = cell("b", {"x": (1.0, "s"), "y": (2.0, "s")})
        rows, cut = bench.stats_rows([a, b], "")
        self.assertEqual([r[0] for r in rows], ["y", "x"])
        self.assertEqual(rows[0][2], [1.1, 2.0])
        self.assertEqual(rows[1][2], [1.0, 1.0])
        self.assertEqual(cut, 0)

    def test_tiny_counts_rank_below_real_differences(self):
        a = cell("a", {"batches": (0.0, ""), "loop": (2.0, "s")})
        b = cell("b", {"batches": (1.0, ""), "loop": (2.4, "s")})
        rows, _ = bench.stats_rows([a, b], "")
        self.assertEqual([r[0] for r in rows], ["loop", "batches"])

    def test_a_counter_one_binary_lacks_goes_last(self):
        a = cell("a", {"old": (1.0, ""), "same": (5.0, "")})
        b = cell("b", {"new": (100.0, ""), "same": (5.0, "")})
        rows, _ = bench.stats_rows([a, b], "")
        self.assertEqual(rows[0][0], "same")
        self.assertEqual(rows[1][2], [1.0, None])

    def test_regex_picks_every_match_and_top_cuts_the_rest(self):
        runs = {f"k{i:02d}": (float(i), "") for i in range(bench.STATS_TOP + 5)}
        rows, cut = bench.stats_rows([cell("a", runs)], "")
        self.assertEqual(len(rows), bench.STATS_TOP)
        self.assertEqual(cut, 5)
        self.assertEqual(rows[0][0], "k00")    # one cell: line order
        rows, cut = bench.stats_rows([cell("a", runs)], "^k1")
        self.assertEqual([r[0] for r in rows], [f"k{i}" for i in range(10, 20)])
        self.assertEqual(cut, 0)
        rows, cut = bench.stats_rows([cell("a", runs)], "^k")
        self.assertEqual((len(rows), cut), (bench.STATS_TOP + 5, 0))


class OansArgs(unittest.TestCase):
    def test_finds_d_alone_and_in_clusters(self):
        for args in (["-d"], ["-rd"], ["-dr"], ["-v", "-qd"], ["-b", "64k", "-d"],
                     ["-b64k", "-d"]):
            self.assertTrue(bench.dedupes(args), args)

    def test_a_value_or_a_long_option_is_not_d(self):
        for args in ([], ["-v"], ["-b", "d"], ["-bd"], ["-m", "-d"], ["-Bd"],
                     ["--dedupe-options=partial"], ["--exclude", "-d"],
                     ["--exclude=x", "--quiet"]):
            self.assertFalse(bench.dedupes(args), args)

    def test_a_path_or_a_bare_double_dash_is_refused(self):
        # oans would scan (and with -d dedupe) every such word as a root.
        for args in (["-d", "/home/u/git"], ["-rd", "/home/u"], ["dir"], ["--"],
                     ["--", "-d"], ["-v", "--", "x"], ["-b", "64k", "x"],
                     ["--exclude", "x", "y"]):
            with self.assertRaises(SystemExit, msg=args):
                bench.oans_options(args)

    def test_an_unknown_short_or_long_option_is_refused(self):
        # An abbreviation or an unknown one may or may not take the next word.
        for args in (["-x"], ["-rx"], ["-:"], ["--hashf=x"], ["--dedupe"], ["--nope"],
                     ["-b"], ["--exclude"]):
            with self.assertRaises(SystemExit, msg=args):
                bench.oans_options(args)

    def test_the_long_table_matches_cli_c(self):
        spec = importlib.util.spec_from_file_location(
            "lint_options", HERE / "lint-options.py")
        lint = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(lint)
        cli = (HERE.parent / "src" / "cli.c").read_text()
        self.assertEqual((bench.OANS_LONG, bench.OANS_SHORT),
                         lint.option_table(cli))


class DedupeGuard(unittest.TestCase):
    """Each command a review got past the -d guard with must fail now."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = Path(self.tmp.name)
        self.scratch = d / "scratch"
        (self.scratch / "t").mkdir(parents=True)
        (d / "home" / "data").mkdir(parents=True)
        (self.scratch / "link").symlink_to(d / "home" / "data")
        self.home = d / "home"
        self.saved = (bench.SCRATCH, dict(bench.PROFILES), bench.require_scannable)
        bench.SCRATCH = self.scratch
        bench.require_scannable = lambda *_a: None    # the tmpdir is tmpfs

    def tearDown(self):
        bench.SCRATCH, profiles, bench.require_scannable = self.saved
        bench.PROFILES.clear()
        bench.PROFILES.update(profiles)
        self.tmp.cleanup()

    def main(self, *argv):
        """bench.py's exit status for argv (a dry run), and what it said."""
        old = sys.argv
        sys.argv = ["bench.py", "--dry-run", "--bin", "x=/bin/true", *argv]
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                bench.main()
            return 0, ""
        except SystemExit as e:
            return (e.code if isinstance(e.code, int) else 1), str(e.code)
        finally:
            sys.argv = old

    def refused(self, *argv, why):
        code, msg = self.main(*argv)
        self.assertNotEqual(code, 0, argv)
        self.assertIn(why, msg, argv)

    def test_a_workdir_over_the_users_data_does_not_count(self):
        h = str(self.home)
        self.refused("--workdir", h, "-p", "git", "--external", h + "/data",
                     "--args=-d", "-r", "1", why="refusing -d")
        self.refused("--workdir", h, "--tree", h + "/data", "--args=-d", "-r", "1",
                     why="refusing -d")

    def test_only_a_strict_subdirectory_of_scratch(self):
        self.refused("--tree", str(self.scratch), "--args=-d", "-r", "1", why="refusing -d")
        self.refused("--tree", str(self.scratch / "link"), "--args=-d", "-r", "1",
                     why="refusing -d")
        self.refused("-p", "git", "--external", str(self.scratch / "link"), "--args=-d",
                     "-r", "1", why="refusing -d")    # --external is not resolved first
        self.assertEqual(self.main("--tree", str(self.scratch / "t"), "--args=-d",
                                   "-r", "1")[0], 0)
        self.assertEqual(self.main("-p", "many", "--args=-d", "-r", "1")[0], 0)

    def test_a_path_in_args_is_refused(self):
        self.refused("-p", "many", "--args=-d " + str(self.home), "-r", "1",
                     why="is not an option")
        self.refused("--tree", str(self.scratch / "t"), "--args=-rd " + str(self.home),
                     "-r", "1", why="is not an option")
        self.refused("-p", "many", "--args=-v -- x", why="no `--`")

    def test_d_needs_exactly_one_timed_run(self):
        for argv in (["-p", "many", "--args=-d"],                       # 5 rounds
                     ["-p", "many,big", "--args=-d", "-r", "1"],
                     ["-p", "many", "--args=-d", "-r", "1", "--bin", "y=/bin/true"],
                     ["-p", "many", "--args=-d", "-r", "1", "--walk-threads", "4,8"],
                     ["-p", "many", "--args=-d", "-r", "1", "--variant", "a:",
                      "--variant", "b:X=1"],
                     ["-p", "many", "--args=-d", "-r", "1", "--rerun"]):
            self.refused(*argv, why="bench-dedupe.py")


class ForgetTree(unittest.TestCase):
    def test_a_generated_tree_is_forgotten_before_its_first_dedupe_run(self):
        """A run that fails or is interrupted must not leave a deduped tree
        that still counts as current."""
        prof = bench.Profile(note="t", unique=1)
        with tempfile.TemporaryDirectory() as d:
            work = Path(d)
            tree = work / "t" / "tree"
            tree.mkdir(parents=True)
            (tree / "f").write_text("x")
            manifest = work / "t" / "manifest.json"
            manifest.write_text(json.dumps(bench.tree_key(prof, 1)))

            class Args:
                workdir, cold, rerun, hashfile, rounds = d, False, False, None, 1
            seen = []
            (work / ".bench.1.db").write_text("another run's")

            def run_once(cmd, env, cold):
                seen.append(manifest.exists())
                db = next(a for a in cmd if a.startswith("--hashfile="))
                self.assertEqual(f"--hashfile={work}/.bench.{os.getpid()}.db", db)
                Path(db.partition("=")[2]).write_text("db")     # a run's hashfile
                raise KeyboardInterrupt
            saved = bench.run_once
            bench.run_once = run_once
            try:
                with self.assertRaises(KeyboardInterrupt), \
                        contextlib.redirect_stderr(io.StringIO()):
                    bench.run_profile("t", prof, [bench.Cell("c", "/bin/true", None,
                                                             extra=["-d"])], Args)
            finally:
                bench.run_once = saved
            self.assertEqual(seen, [False])
            # Its own files are gone on Ctrl+C, another run's are not.
            self.assertEqual([".bench.1.db"],
                             [p.name for p in work.glob(".bench.*")])

            manifest.write_text(json.dumps(bench.tree_key(prof, 1)))
            bench.run_once = run_once
            try:
                with self.assertRaises(KeyboardInterrupt), \
                        contextlib.redirect_stderr(io.StringIO()):
                    bench.run_profile("t", prof, [bench.Cell("c", "/bin/true", None)], Args)
            finally:
                bench.run_once = saved
            self.assertEqual(seen, [False, True])   # no -d: the tree stays current


class Trees(unittest.TestCase):
    def test_tmpfs_is_refused(self):
        for fs in bench.MEMORY_FS:
            with self.assertRaises(SystemExit):
                bench.require_scannable(Path("/x"), fs)

    def test_other_filesystems_are_left_to_oans(self):
        for fs in ("btrfs", "xfs", "ext4", "overlayfs"):
            bench.require_scannable(Path("/x"), fs)


class CopyHashfile(unittest.TestCase):
    def test_copies_sidecars_and_never_writes_the_source(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, "src.db"), os.path.join(d, "dst.db")
            for suffix, body in (("", "main"), ("-wal", "wal")):
                Path(src + suffix).write_text(body)
            Path(dst + "-shm").write_text("stale")      # from an earlier run
            os.chmod(src, 0o444)
            bench.copy_hashfile(src, dst)
            self.assertEqual(Path(dst).read_text(), "main")
            self.assertEqual(Path(dst + "-wal").read_text(), "wal")
            self.assertFalse(Path(dst + "-shm").exists())
            Path(dst).write_text("scanned into")
            self.assertEqual(Path(src).read_text(), "main")


class EnsureTree(unittest.TestCase):
    def test_a_directory_bench_did_not_make_is_never_removed(self):
        prof = bench.Profile(note="t", unique=1, mean_kb=4, min_kb=4, max_kb=4)
        with tempfile.TemporaryDirectory() as d:
            mine = Path(d) / "t" / "notes.txt"         # `--workdir ~`, and ~/t is the user's
            mine.parent.mkdir()
            mine.write_text("keep")
            with self.assertRaises(SystemExit):
                bench.ensure_tree("t", prof, Path(d))
            self.assertEqual(mine.read_text(), "keep")
            # A stale tree it did make (marker or manifest) is regenerated; the
            # stand-in reflink check stops it right after the removal.
            saved = bench._require_reflink_fs
            bench._require_reflink_fs = lambda _p: sys.exit("stop")
            self.addCleanup(setattr, bench, "_require_reflink_fs", saved)
            for mark in (bench.TREE_MARK, "manifest.json"):
                (mine.parent / mark).write_text("{}")
                with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                    bench.ensure_tree("t", prof, Path(d))
                self.assertFalse(mine.exists())
                self.assertTrue((mine.parent / bench.TREE_MARK).exists())
                mine.write_text("keep")
                (mine.parent / bench.TREE_MARK).unlink()


class StatsDelta(unittest.TestCase):
    def test_a_negative_base_keeps_the_sign(self):
        a = cell("a", {"other": (-2.0, "s")})
        b = cell("b", {"other": (-1.0, "s")})
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            bench.print_stats([a, b], "")
        self.assertIn("+50.0%", out.getvalue())


class RemoteArgv(unittest.TestCase):
    def test_host_and_bin_are_dropped_in_both_spellings(self):
        argv = ["--host", "u@h", "-p", "big", "--bin=a=build:X", "--bin", "b=build:Y",
                "--host=u@h", "--stats=consumer", "-r", "1"]
        self.assertEqual(bench.strip_options(argv, ("--host", "--bin")),
                         ["-p", "big", "--stats=consumer", "-r", "1"])


if __name__ == "__main__":
    unittest.main(verbosity=1)
