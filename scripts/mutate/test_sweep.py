#!/usr/bin/env python3
"""Hermetic tests of what sweep.py keeps between two sweeps. No build and no
mutation run: a stand-in for mutate.py answers in a throwaway git repo.

A kept result that is wrong hides a hole in the tests, so it may be used only when
nothing changed that decides a verdict.
"""

import contextlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import sweep  # noqa: E402

# Writes down what it was asked; a mutant whose name is in tests/unit/ is caught.
MUTATE = """\
import json, os, sys
argv = sys.argv[1:]
open("asked", "a").write(" ".join(argv[2:4]) + "\\n")
known = open("tests/unit/test_a.c").read()
json.dump({"results": [
    {"line": int(n), "name": m, "verdict": "caught" if m + n in known else "survived"}
    for n in "123" for m in ("x", "y")]}, open(argv[argv.index("--json") + 1], "w"))
"""


class Kept(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="test-sweep-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.repo = self.tmp / "repo"
        for name, text in {"src/a.c": "one\ntwo\nthree\n", "src/b.h": "b\n",
                           "tests/unit/test_a.c": "x1 y1 x2\n", "Makefile": "\n",
                           "scripts/mutate/mutate.py": MUTATE, ".gitignore": "asked\n"}.items():
            path = self.repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        git = ["git", "-C", str(self.repo), "-c", "user.name=t", "-c", "user.email=t@t"]
        subprocess.run(git + ["init", "-q"], check=True)
        subprocess.run(git + ["add", "."], check=True)
        subprocess.run(git + ["commit", "-qm", "fixture"], check=True)
        for p in (mock.patch.object(sweep, "REPO", str(self.repo)),
                  mock.patch.object(sweep, "HERE", str(self.repo / "scripts/mutate")),
                  mock.patch.dict(os.environ, OANS_SWEEP_DIR=str(self.tmp / "kept"))):
            p.start()
            self.addCleanup(p.stop)

    def sweep(self, *args):
        """(what mutate.py was asked, the report)"""
        asked = self.repo / "asked"
        asked.write_text("")
        out = io.StringIO()
        with mock.patch.object(sys, "argv", ["sweep.py", "HEAD", "--file", "src/a.c", *args]), \
                contextlib.redirect_stdout(out):
            self.assertEqual(0, sweep.main(), out.getvalue())
        return asked.read_text().splitlines(), out.getvalue()

    def write(self, name, text):
        (self.repo / name).write_text(text)

    def test_nothing_changed_asks_nothing_and_says_the_same(self):
        asked, first = self.sweep()
        self.assertEqual(["--diff HEAD"], asked)
        self.assertIn("6 mutants, 3 not noticed", first)
        asked, again = self.sweep()
        self.assertEqual([], asked)
        self.assertIn("6 mutants, 3 not noticed (as before, nothing changed)", again)
        self.assertEqual(first.splitlines()[1:], again.splitlines()[1:])

    def test_anything_else_sweeps_from_the_start(self):
        for name in ("src/a.c", "src/b.h", "src/new.h", "tests/unit/test_a.c", "Makefile"):
            with self.subTest(name):
                self.sweep()
                self.write(name, "one\ntwo\nthree\nfour\n")
                self.assertEqual(["--diff HEAD"], self.sweep()[0])
        self.assertEqual(["--diff HEAD"], self.sweep("--fresh")[0])
        self.assertEqual(["--diff HEAD"], self.sweep("--", "--make-arg", "CC=clang")[0])

    def test_a_damaged_file_is_none(self):
        self.sweep()
        kept = Path(sweep.cache_path("src/a.c"))
        self.assertTrue(json.loads(kept.read_text())["results"])
        kept.write_text("{")
        self.assertEqual(["--diff HEAD"], self.sweep()[0])


if __name__ == "__main__":
    unittest.main(verbosity=0)
