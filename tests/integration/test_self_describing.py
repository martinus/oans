"""Self-describing hashfile: a run stores its scan-shaping options, roots and
exclude patterns, so a later bare `oans --hashfile=X` (no file arguments)
replays it.

Covers the option/root/exclude round-trip, last-run-wins overwrite semantics,
and the two guards: refuse a bare run with nothing stored, and refuse (without
pruning) when none of the stored roots still exist.
"""

import os
import shutil

from harness import DuperemoveTest, requires_reflink


class SelfDescribingConfigTest(DuperemoveTest):
    """Config storage/replay that does not depend on real dedupe."""

    def _seed_tree(self, name="tree", contents=b"x" * 4096):
        """Create <name>/ holding one file; return the dir's absolute path."""
        d = self.path(name)
        os.makedirs(d)
        self.write(f"{name}/a", contents)
        return d

    def test_run_stores_options_and_roots(self):
        d = self._seed_tree()

        self.dm("-r", "--min-filesize=2048", d)
        self.assertDmOk()

        self.assertEqual(self.hf_config("scan_config"), 1)
        self.assertEqual(self.hf_config("opt_recurse"), 1)
        self.assertEqual(self.hf_config("opt_run_dedupe"), 0)
        self.assertEqual(self.hf_config("opt_min_filesize"), 2048)
        roots = [r[0] for r in self.hf_query("select path from scan_roots")]
        self.assertEqual(roots, [os.path.realpath(d)])

    def test_last_run_wins_overwrites(self):
        d = self._seed_tree()

        self.dm("-rd", d)
        self.assertEqual(self.hf_config("opt_run_dedupe"), 1)

        # A second run with different options replaces the stored set.
        self.dm("-r", "--dedupe-options=nosame", d)
        self.assertEqual(self.hf_config("opt_run_dedupe"), 0)
        self.assertEqual(self.hf_config("opt_dedupe_same_file"), 0)

    def test_all_sticky_options_round_trip(self):
        # Backstop: every scan-shaping option a run uses must be persisted, so
        # adding a new one without wiring persist_scan_config fails here.
        d = self._seed_tree(contents=b"x" * 16384)
        self.dm("-rd", "--skip-zeroes", "--min-filesize=8192",
                "--max-filesize=1M",
                "--dedupe-options=nosame,only_whole_files", d)
        self.assertDmOk()
        self.assertEqual(self.hf_config("opt_run_dedupe"), 1)
        self.assertEqual(self.hf_config("opt_recurse"), 1)
        self.assertEqual(self.hf_config("opt_skip_zeroes"), 1)
        self.assertEqual(self.hf_config("opt_only_whole_files"), 1)
        self.assertEqual(self.hf_config("opt_dedupe_same_file"), 0)   # nosame
        self.assertEqual(self.hf_config("opt_do_block_hash"), 0)      # not requested
        self.assertEqual(self.hf_config("opt_min_filesize"), 8192)
        self.assertEqual(self.hf_config("opt_max_filesize"), 1024 * 1024)

    def test_bare_run_without_stored_config_errors(self):
        # No hashfile at all: nothing to replay, and nothing created (#284).
        self.dm()
        self.assertEqual(1, self.rc, self.out)
        self.assertIn("there is no hashfile", self.out)
        self.assertFalse(os.path.exists(self.hf))

        # A hashfile, but one a stdin-list scan wrote, which stores no
        # configuration.
        self.mkrand("tree/a", 8000)
        self.dm("-", stdin=self.path("tree/a") + "\n")
        self.assertDmOk()
        self.dm()
        self.assertEqual(1, self.rc, self.out)
        self.assertIn("no stored scan configuration", self.out)

    def test_all_roots_missing_refuses_and_keeps_rows(self):
        d = self._seed_tree()
        self.dm("-r", d)
        rows_before = self.hf_count("files")
        self.assertGreater(rows_before, 0)

        shutil.rmtree(d)          # the only stored root disappears

        self.dm()                 # bare replay
        # 1, not 2 ("incomplete", #146): it scanned nothing (#284).
        self.assertEqual(1, self.rc, self.out)
        self.assertIn("refusing to run", self.out)
        # The guard must not let the prune wipe the hashfile.
        self.assertEqual(self.hf_count("files"), rows_before)

    def test_some_roots_missing_skips_and_keeps_going(self):
        # Two roots stored; delete one. The run must warn, scan the survivor,
        # and not crash (regression for a double-free while compacting roots).
        os.makedirs(self.path("one"))
        os.makedirs(self.path("two"))
        self.write("one/a", b"a" * 4096)
        self.write("two/b", b"b" * 4096)
        self.dm("-r", self.path("one"), self.path("two"))
        self.assertEqual(self.hf_count("scan_roots"), 2)
        self.dm()                           # both roots still there: healthy
        self.assertDmOk()

        shutil.rmtree(self.path("one"))     # one of two roots vanishes
        self.dm()
        # Exit 2 = "completed, but covered less than asked" (#146). Asserting
        # the exact code rather than just non-zero keeps this a crash
        # regression too: a double-free would show up as a signal, not as 2.
        self.assertEqual(self.rc, 2)
        self.assertIn("no longer exists", self.out)
        # A replay does not rewrite the stored config, so the temporarily
        # missing root is kept and retried next time (e.g. an unmounted drive),
        # not silently forgotten.
        roots = sorted(r[0] for r in self.hf_query("select path from scan_roots"))
        self.assertEqual(roots, sorted([os.path.realpath(self.path("one")),
                                        os.path.realpath(self.path("two"))]))

    def test_a_run_that_used_no_root_keeps_the_stored_config(self):
        """A mistyped path stored an empty root list, and a null filesystem
        UUID with it: the next replay had nothing to run."""
        self._seed_tree()
        self.dm("-r", self.path("tree"))
        self.assertDmOk()

        def stored():
            return (self.hf_query("select * from scan_roots"),
                    self.hf_query("select * from config where "
                                  "keyname like 'opt_%' or "
                                  "keyname like '%uuid%' order by keyname"))
        before = stored()
        self.assertTrue(before[0] and before[1])
        self.dm("-r", "--skip-zeroes", self.path("tree-typo"))
        self.assertEqual(2, self.rc, self.out)
        self.assertIn("the hashfile is unchanged", self.out)
        self.assertEqual(before, stored())
        self.dm()
        self.assertDmOk()

        # Nor did it look at anything, so it prunes nothing either: "disk"
        # is not mounted right now.
        self._seed_tree("disk")
        self.dm("-r", self.path("tree"), self.path("disk"))
        rows = self.hf_count("files")
        before = stored()
        os.rename(self.path("disk"), self.path("away"))
        self.dm("-r", self.path("tree-typo"))
        self.assertEqual(2, self.rc, self.out)
        self.assertEqual(rows, self.hf_count("files"))
        self.assertEqual(before, stored())

        # One usable root is enough to store the run's configuration.
        self.dm("-r", "--skip-zeroes", self.path("tree"), self.path("typo"))
        self.assertEqual(2, self.rc, self.out)
        self.assertEqual(before[0][:1], stored()[0])
        self.assertEqual(1, self.hf_config("opt_skip_zeroes"))

    def test_a_replay_keeps_the_rows_of_an_unmounted_root(self):
        """An unmount leaves the root missing or its mount point empty. The
        prune then removed every row of it, and with the mount point left the
        run exited 0."""
        for leave_mount_point in (False, True):
            with self.subTest(leave_mount_point=leave_mount_point):
                self.drop_hashfile()
                self._seed_tree("here")
                self._seed_tree("disk")
                self.write("here/deleted", b"d" * 4096)
                self.dm("-r", self.path("here"), self.path("disk"))
                self.assertDmOk()
                rows = self.hf_count("files")
                os.unlink(self.path("here/deleted"))
                os.rename(self.path("disk"), self.path("away"))
                if leave_mount_point:
                    os.mkdir(self.path("disk"))

                self.dm()
                self.assertEqual(2, self.rc, self.out)
                self.assertIn("probably not mounted", self.out)
                self.assertEqual(rows - 1, self.hf_count("files"),
                                 "only the deleted file's row goes")

                # Named on the command line, it is pruned as ever.
                self.dm("-r", self.path("here"), self.path("disk"))
                self.assertEqual(0 if leave_mount_point else 2, self.rc)
                self.assertNotIn("probably not mounted", self.out)
                self.assertEqual(0, self.hf_scalar(
                    "select count(*) from files where filename like "
                    "'%/disk/%'"))
                if leave_mount_point:
                    os.rmdir(self.path("disk"))
                shutil.rmtree(self.path("away"))
                shutil.rmtree(self.path("here"))

    @requires_reflink
    def test_a_run_that_used_no_root_ends_there(self):
        """It went on to dedupe what earlier runs had left, and recorded
        itself as a run."""
        self.mkdup("tree/a", "tree/b", 200000)
        self.dm("-r", self.path("tree"))
        self.assertDmOk()
        runs = self.hf_count("run_history")
        self.dm("-rd", "--progress=json", self.path("typo"))
        self.assertEqual(2, self.rc, self.out)
        self.assertIn("none of the paths could be scanned", self.out)
        self.assertEqual(1, self.out.count('"event":"done"'), self.out)
        self.assertNotShared(self.path("tree/a"), self.path("tree/b"))
        self.assertEqual(runs, self.hf_count("run_history"))

        # Nothing of a hashfile where there is none.
        self.dm("-r", self.path("typo"), hashfile=False)
        self.assertEqual(2, self.rc, self.out)
        self.assertIn("could be scanned.\n", self.out)

    def test_a_deleted_root_that_was_a_file_is_pruned(self):
        """Its directory is still there, so nothing was unmounted: the row
        stayed for good."""
        self._seed_tree()
        self.write("img/disk.img", b"i" * 8192)
        self.dm("-r", self.path("tree"), self.path("img/disk.img"))
        self.assertDmOk()
        os.unlink(self.path("img/disk.img"))
        self.dm()
        self.assertEqual(2, self.rc, self.out)
        self.assertNotIn("probably not mounted", self.out)
        self.assertEqual(0, self.hf_scalar(
            "select count(*) from files where filename like '%/img/%'"))

    def test_an_empty_root_the_hashfile_has_no_files_of_is_healthy(self):
        self._seed_tree()
        os.mkdir(self.path("empty"))
        self.dm("-r", self.path("tree"), self.path("empty"))
        self.assertDmOk()
        self.dm()
        self.assertDmOk()
        self.assertNotIn("probably not mounted", self.out)

    def test_stats_shows_stored_config(self):
        os.makedirs(self.path("tree/skip"))
        self.write("tree/a", b"a" * 8192)
        self.dm("-rd", "--min-filesize=4096",
                "--exclude", self.path("tree/skip"), self.path("tree"))

        self.dm("--stats")
        self.assertDmOk()
        self.assertIn("stored scan", self.out)
        self.assertIn("-r", self.out)
        self.assertIn("-d", self.out)
        self.assertIn("--min-filesize=4096", self.out)
        self.assertIn(os.path.realpath(self.path("tree")), self.out)
        self.assertIn(os.path.realpath(self.path("tree/skip")), self.out)

    def test_excludes_round_trip(self):
        os.makedirs(self.path("tree/keep"))
        os.makedirs(self.path("tree/skip"))
        self.write("tree/keep/a", b"a" * 4096)
        self.write("tree/skip/b", b"b" * 4096)

        self.dm("-r", "--exclude", self.path("tree/skip"), self.path("tree"))
        stored = [r[0] for r in self.hf_query("select pattern from scan_excludes")]
        self.assertEqual(stored, [os.path.realpath(self.path("tree/skip"))])
        self.assertNotIn("skip", self.hf_query("select filename from files").__repr__())

        # A new file under the excluded dir must stay out on replay.
        self.write("tree/skip/c", b"c" * 4096)
        self.dm()
        self.assertDmOk()
        names = [r[0] for r in self.hf_query("select filename from files")]
        self.assertTrue(all("/skip/" not in n for n in names), names)

    def test_a_replay_whose_config_cannot_be_read_refuses(self):
        # A failed read of the stored excludes used to come back as a SQLite
        # code that callers took for "a config was loaded": the replay then
        # ran the stored roots with no excludes and exited 0.
        os.makedirs(self.path("tree/keep"))
        os.makedirs(self.path("tree/skip"))
        self.write("tree/keep/a", b"a" * 4096)
        self.write("tree/skip/b", b"b" * 4096)
        self.dm("-r", "--exclude", self.path("tree/skip"), self.path("tree"))
        self.assertDmOk()

        # A view whose column does not exist fails to prepare.
        self.hf_exec("alter table scan_excludes rename to saved_excludes")
        self.hf_exec("create view scan_excludes as select nosuch from config")

        self.write("tree/skip/c", b"c" * 4096)
        self.dm()
        self.assertEqual(1, self.rc, self.out)
        self.assertIn("refusing to replay", self.out)
        names = [r[0] for r in self.hf_query("select filename from files")]
        self.assertTrue(all("/skip/" not in n for n in names), names)

        # The reports error out too, rather than reading it as "none stored".
        for mode in ("--stats", "--json"):
            self.dm(mode)
            self.assertEqual(1, self.rc, (mode, self.out))


@requires_reflink
class SelfDescribingReplayDedupeTest(DuperemoveTest):
    """A bare replay must actually re-scan the stored root and dedupe."""

    def test_an_unmounted_root_does_not_hold_the_dedupe_back(self):
        """While the root is away its copies do not open. Their rows stay, the
        other copies are deduped and the watermark moves, and the copy that is
        away waits above it for the next run."""
        def watermark():
            return self.hf_config("dedupe_sequence")
        data = os.urandom(100000)
        self.write("here/a", os.urandom(100000))
        self.write("disk/old", data)
        self.sync()
        self.dm("-rd", self.path("here"), self.path("disk"))
        self.assertDmOk()
        before = watermark()

        os.rename(self.path("disk"), self.path("away"))
        os.mkdir(self.path("disk"))
        self.write("here/new", data)
        self.write("here/new2", data)
        self.dm()
        self.assertEqual(2, self.rc, self.out)
        self.assertShared(self.path("here/new"), self.path("here/new2"))
        self.assertEqual(4, self.hf_count("files"))
        self.assertGreater(watermark(), before)
        self.assertIn((self.path("disk/old"),), self.hf_query(
            "select filename from files where dedupe_seq > ?", (watermark(),)))

        # Back again, it is matched with what came in, though nothing changed.
        os.rmdir(self.path("disk"))
        os.rename(self.path("away"), self.path("disk"))
        self.dm()
        self.assertDmOk()
        self.assertShared(self.path("here/new"), self.path("disk/old"))
        self.assertEqual([], self.hf_query(
            "select filename from files where dedupe_seq > ?", (watermark(),)))

    def test_replay_dedupes_new_duplicates(self):
        d = self.path("tree")
        os.makedirs(d)
        a, b = self.mkdup("tree/a", "tree/b", 1 << 20)

        # First run stores "-rd <tree>" and dedupes the initial pair.
        self.dm("-rd", d)
        self.assertShared(a, b)

        # Add a brand-new duplicate pair, then replay with no arguments.
        c, e = self.mkdup("tree/c", "tree/e", 1 << 20)
        self.assertNotShared(c, e)

        self.dm()                 # bare: replays -r -d <tree>
        self.assertDmOk()
        self.assertShared(c, e)   # proves the stored root was re-scanned + deduped

    def test_a_tree_that_is_gone_is_pruned_with_a_note(self):
        """#288: the prune is by existence, so the rows of a tree that is not
        mounted right now go while another tree is scanned into the same
        hashfile, and are hashed again once it is back. That is right - a
        stat cannot tell unmounted from deleted - but it should not be
        silent."""
        for i in range(3):
            self.mkrand(f"a/f{i}", 8000)
            self.mkrand(f"b/sub/f{i}", 8000)
        self.dm("-r", self.path("a"))
        self.dm("-r", self.path("b"))
        self.assertDmOk()
        os.rename(self.path("b"), self.path("b-unmounted"))

        self.dm("-r", self.path("a"), quiet=True)
        self.assertDmOk()
        self.assertIn("3 of them were in directories that are gone too",
                      self.out)
        # The highest directory that is gone: where it would be mounted.
        self.assertIn(f"such as {self.path('b')}. ", self.out)

