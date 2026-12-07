#!/usr/bin/env python3
"""Hermetic tests for lint-arch.py: a tiny tree, compiled with $CC.

A lint that cannot fail reads exactly like a clean tree, so every check gets a
planted violation here. Each test writes a six-module fixture into a temp dir,
plants one thing, compiles it (the link, symbol and statics checks read `nm`,
so the objects must be real), and runs the script on it as `make lint-arch`
does.

Fixture layers: base {util, util2, test_hooks} <- hashfile {db} <-
front {app, cli}.
"""

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
LINT = HERE / "lint-arch.py"
CC = shlex.split(os.environ.get("CC") or "cc")

LAYERS = """\
exclude: minunit
layer base
  modules: util util2 test_hooks
  uses:
layer hashfile
  modules: db
  uses: base
layer front
  modules: app cli
  uses: hashfile base
"""

CLEAN = {
    "util.h": "int util_fn(void);\n",
    "util.c": '#include "util.h"\nint util_fn(void) { return 1; }\n',
    "util2.h": "int util2_fn(void);\n",
    "util2.c": '#include "util2.h"\nint util2_fn(void) { return 2; }\n',
    "db.h": "int db_fn(void);\n",
    "db.c": ('#include "db.h"\n#include "util.h"\n'
             "int db_fn(void) { return util_fn(); }\n"),
    "app.c": '#include "db.h"\nint main(void) { return db_fn(); }\n',
    # The one object allowed getenv, as src/test_hooks.c is.
    "test_hooks.c": ("#include <stdlib.h>\nconst char *test_hook_getenv"
                     "(const char *n) { return getenv(n); }\n"),
    # The other one, as src/cli.c's cli_parse() is: a front module.
    "cli.c": ("#include <stdlib.h>\nconst char *cli_getenv"
              "(const char *n) { return getenv(n); }\n"),
    # Excluded, so no module: its upward include is no edge.
    "minunit.h": '#include "db.h"\n',
}


class Fixture:
    def __init__(self, tmp):
        self.dir = Path(tmp)
        self.src = self.dir / "src"

    def create(self):
        self.src.mkdir()
        (self.dir / "layers.txt").write_text(LAYERS)
        for name, text in CLEAN.items():
            (self.src / name).write_text(text)

    def append(self, name, text):
        p = self.src / name
        p.write_text((p.read_text() if p.exists() else "") + text)

    def build(self):
        """Compile what is older than its .c or any header, in one run.

        -MMD writes the .d files the lint's staleness check reads, as the
        Makefile's flags do.
        """
        newest_h = max(h.stat().st_mtime_ns for h in self.src.glob("*.h"))
        todo = [c.name for c in sorted(self.src.glob("*.c"))
                if not c.with_suffix(".o").exists()
                or c.with_suffix(".o").stat().st_mtime_ns
                <= max(c.stat().st_mtime_ns, newest_h)]
        if todo:
            # -fPIE as Ubuntu's gcc defaults to: it puts a table of const
            # pointers in .data.rel.ro, which nm calls `d`.
            subprocess.run(CC + ["-O0", "-fPIE", "-MMD", "-c"] + todo,
                           cwd=self.src, check=True)

    def lint(self, *args, min_seen=0, required=False):
        cmd = [sys.executable, str(LINT), "--src", str(self.src),
               "--layers", str(self.dir / "layers.txt"),
               "--violations", str(self.dir / "violations.txt"),
               "--statics", str(self.dir / "statics.allow"),
               "--accepted", str(self.dir / "accepted.txt")]
        if min_seen is not None:
            cmd += ["--min-seen", str(min_seen)]
        env = {k: v for k, v in os.environ.items()
               if k != "LINT_ARCH_REQUIRED"}
        if required:
            env["LINT_ARCH_REQUIRED"] = "1"
        r = subprocess.run(cmd + list(args), capture_output=True, text=True,
                           env=env)
        return r.returncode, r.stdout + r.stderr

    def baseline(self):
        """Build the clean tree and record its (empty) ratchet."""
        self.build()
        rc, out = self.lint("--update")
        assert rc == 0, out


class LintArchTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        """Build the clean fixture once; each test works on a copy."""
        cls._clean = tempfile.TemporaryDirectory()
        clean = Fixture(cls._clean.name)
        clean.create()
        clean.baseline()

    @classmethod
    def tearDownClass(cls):
        cls._clean.cleanup()

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        tree = Path(self._tmp.name) / "t"
        shutil.copytree(self._clean.name, tree)  # copy2: mtimes survive
        self.f = Fixture(tree)

    def tearDown(self):
        self._tmp.cleanup()

    def fails_with(self, *needles):
        self.f.build()
        rc, out = self.f.lint()
        self.assertEqual(1, rc, out)
        for n in needles:
            self.assertIn(n, out)
        return out

    def passes(self):
        self.f.build()
        rc, out = self.f.lint()
        self.assertEqual(0, rc, out)

    def test_the_clean_fixture_passes_with_an_empty_ratchet(self):
        self.passes()
        listed = [l for l in (self.f.dir / "violations.txt").read_text()
                  .splitlines() if l and not l.startswith("#")]
        self.assertEqual([], listed)

    def test_an_upward_include_is_flagged(self):
        self.f.append("util.c", '#include "db.h"\n')
        self.fails_with("new dependency util -> db (include",
                        "base may not use hashfile",
                        "`include util -> db`")

    def test_an_upward_call_is_a_link_edge(self):
        # No #include: the declaration is spelled locally, as a macro would.
        self.f.append("util.c", "int db_fn(void);\n"
                                "int util_up(void) { return db_fn(); }\n")
        out = self.fails_with("`link util -> db`", "link: db_fn")
        self.assertNotIn("include util -> db", out)

    def test_a_cycle_inside_one_layer_is_flagged(self):
        self.f.append("util.c", '#include "util2.h"\n'
                                "int u1(void) { return util2_fn(); }\n")
        self.f.append("util2.c", '#include "util.h"\n'
                                 "int u2(void) { return util_fn(); }\n")
        out = self.fails_with("new link cycle: util util2",
                              "new include cycle: util util2")
        self.assertNotIn("breaks the layering", out)

    def test_sqlite_outside_the_hashfile_layer_is_flagged(self):
        self.f.append("app.c", "extern int sqlite3_fake(void);\n"
                               "int a(void) { return sqlite3_fake(); }\n")
        self.fails_with("`symbol app sqlite3_* 1`")

    def test_sqlite_inside_the_hashfile_layer_is_fine(self):
        self.f.append("db.c", "extern int sqlite3_fake(void);\n"
                              "int d(void) { return sqlite3_fake(); }\n")
        self.passes()

    def test_getenv_is_flagged_even_in_base(self):
        self.f.append("util.c", "#include <stdlib.h>\n"
                                'char *g(void) { return getenv("X"); }\n')
        self.fails_with("`symbol util getenv 1`")

    def test_printf_outside_base_is_flagged(self):
        self.f.append("db.c", "#include <stdio.h>\n"
                              'void p(int n) { printf("n=%d\\n", n); }\n')
        self.fails_with("`symbol db stdio`")

    def test_printf_in_base_is_fine(self):
        self.f.append("util.c", "#include <stdio.h>\n"
                                'void p(int n) { printf("n=%d\\n", n); }\n')
        self.passes()

    def test_an_options_read_outside_front_is_counted(self):
        decl = "extern struct o { int x; } options;\n"
        self.f.append("db.c", decl + "int o1(void) { return options.x; }\n"
                      "/* options.x in a comment is no read */\n")
        self.fails_with("`options db 1`")
        rc, out = self.f.lint("--update")
        self.assertEqual(0, rc, out)

        # The front layer reads options freely: built, checked, and clean.
        self.f.append("app.c", decl + "int o2(void) { return options.x; }\n")
        self.passes()
        listed = (self.f.dir / "violations.txt").read_text()
        self.assertIn("options db 1\n", listed)
        self.assertNotIn("options app", listed)

    def test_a_new_static_is_flagged(self):
        self.f.append("db.c", "static int counter;\n"
                              "int bump(void) { return ++counter; }\n")
        self.fails_with("new mutable global `counter` in db.o",
                        "`db counter 1`")

    def test_a_second_static_of_the_same_name_is_counted(self):
        # gcc: buf.0, buf.1; clang: f1.buf, f2.buf. Both are `buf` twice.
        one = "int f1(void) { static int buf; return ++buf; }\n"
        self.f.append("db.c", one)
        self.f.build()
        self.f.lint("--update")
        self.assertIn("db buf 1\n",
                      (self.f.dir / "statics.allow").read_text())

        self.f.append("db.c", one.replace("f1", "f2"))
        self.fails_with("1 more mutable global(s) named `buf` in db.o "
                        "(2, statics.allow allows 1)")
        self.f.lint("--update")
        (self.f.src / "db.c").write_text(CLEAN["db.c"] + one)
        self.fails_with("`db buf` is down to 1: lower it to 1 in "
                        "statics.allow")

    def test_a_const_pointer_table_is_not_a_mutable_global(self):
        # Only the pointers' own const-ness decides: `names` below has it,
        # `slots` does not.
        self.f.append("db.c", 'static const char *const names[] = {"a"};\n'
                              "const char *nm0(void) { return names[0]; }\n")
        self.passes()
        self.f.append("db.c", 'static const char *slots[] = {"a"};\n'
                              "const char **sl(void) { return slots; }\n")
        self.fails_with("new mutable global `slots` in db.o")

    def test_update_keeps_a_line_s_reason(self):
        self.f.append("db.c", "int counter;\nint c2(void) { static int buf;"
                              " return ++buf; }\n"
                              "extern struct o { int x; } options;\n"
                              "int o1(void) { return options.x; }\n")
        self.f.build()
        self.f.lint("--update")
        statics = self.f.dir / "statics.allow"
        statics.write_text(statics.read_text().replace(
            "db counter 1", "db counter 1  # why it stays"))
        violations = self.f.dir / "violations.txt"
        violations.write_text(violations.read_text().replace(
            "options db 1", "options db 1 # read once"))
        rc, out = self.f.lint("--update")
        self.assertEqual(0, rc, out)
        self.assertIn("db counter 1\t# why it stays\n", statics.read_text())
        self.assertIn("db buf 1\n", statics.read_text())
        self.assertIn("options db 1\t# read once\n", violations.read_text())
        self.passes()

    def test_a_vanished_static_is_flagged(self):
        self.f.append("db.c", "int counter;\n")
        self.f.build()
        self.f.lint("--update")
        (self.f.src / "db.c").write_text(CLEAN["db.c"])
        self.fails_with("fixed: delete this line from statics.allow: "
                        "`db counter 1`")

    def test_a_counted_line_without_its_count_is_an_error(self):
        self.f.append("db.c", "extern struct o { int x; } options;\n"
                              "int o1(void) { return options.x; }\n")
        with open(self.f.dir / "violations.txt", "a") as v:
            v.write("options db\n")
        self.fails_with("`options db` needs its count")
        (self.f.dir / "violations.txt").write_text("options db 1\n")
        self.passes()
        (self.f.dir / "statics.allow").write_text("db counter\n")
        self.fails_with("`db counter` is not `<object> <name> <count>`")

    def test_getenv_outside_cli_and_test_hooks_is_flagged_in_front_too(self):
        self.f.append("app.c", "#include <stdlib.h>\n"
                               'char *g(void) { return getenv("X"); }\n')
        self.fails_with("`symbol app getenv 1`")

    def test_an_accepted_violation_passes_and_update_leaves_it_out(self):
        # util2 -> db closes no cycle: db includes util, not util2.
        self.f.append("util2.c", '#include "db.h"\n')
        accepted = self.f.dir / "accepted.txt"
        accepted.write_text("include util2 -> db  # planted on purpose\n")
        self.passes()
        rc, out = self.f.lint("--update")
        self.assertEqual(0, rc, out)
        self.assertNotIn("util2 -> db",
                         (self.f.dir / "violations.txt").read_text())
        self.passes()
        self.assertIn("planted", accepted.read_text())  # never rewritten

        # Gone from the code: the accepted line is stale, like a listed one.
        (self.f.src / "util2.c").write_text(CLEAN["util2.c"])
        self.fails_with("fixed: delete this line from accepted.txt: "
                        "`include util2 -> db`")

    def test_an_accepted_violation_needs_its_reason(self):
        self.f.append("util2.c", '#include "db.h"\n')
        accepted = self.f.dir / "accepted.txt"
        accepted.write_text("include util2 -> db  #  \n")
        self.fails_with("`include util2 -> db` needs its reason")

    def test_a_violation_in_both_lists_is_an_error(self):
        self.f.append("util2.c", '#include "db.h"\n')
        (self.f.dir / "accepted.txt").write_text(
            "include util2 -> db  # planted\n")
        with open(self.f.dir / "violations.txt", "a") as v:
            v.write("include util2 -> db\n")
        self.fails_with("is in violations.txt and in accepted.txt")

    def test_an_accepted_count_may_not_grow(self):
        self.f.append("app.c", "extern int sqlite3_a(void);\n"
                               "extern int sqlite3_b(void);\n"
                               "int a(void) { return sqlite3_a(); }\n")
        (self.f.dir / "accepted.txt").write_text(
            "symbol app sqlite3_* 1  # planted\n")
        self.passes()
        self.f.append("app.c", "int b(void) { return sqlite3_b(); }\n")
        self.fails_with("`symbol app sqlite3_* 2`, but accepted.txt "
                        "allows 1")

    def test_getenv_in_test_hooks_is_allowed(self):
        rc, out = self.f.lint("--update")
        self.assertEqual(0, rc, out)
        self.assertNotIn("getenv",
                         (self.f.dir / "violations.txt").read_text())

    def test_an_include_inside_a_comment_is_no_edge(self):
        self.f.append("util.c", '/*\n#include "db.h"\n*/\n'
                                '// #include "db.h"\n')
        self.passes()

    def test_a_changed_header_makes_its_includers_stale(self):
        self.f.append("util.h", "/* touched */\n")
        rc, out = self.f.lint()  # no build: db.c includes util.h
        self.assertEqual(1, rc, out)
        self.assertIn("db.o is older than util.h", out)
        self.assertIn("run make first", out)
        self.assertNotIn("util2.o", out)  # includes no util.h

    def test_a_non_default_build_is_skipped_unless_required(self):
        self.f.append("util.c", '#include "db.h"\n')  # a violation
        self.f.build()
        stamp = self.f.dir / ".build-flags-stamp"
        stamp.write_text("cc -O1 -fsanitize=address\nSANITIZE\n")
        rc, out = self.f.lint()
        self.assertEqual(0, rc, out)
        self.assertIn("skipped: objects not built with the default flags "
                      "(set: SANITIZE)", out)
        rc, out = self.f.lint(required=True)
        self.assertEqual(1, rc, out)
        self.assertIn("LINT_ARCH_REQUIRED is set: failing", out)
        rc, out = self.f.lint("--update")
        self.assertEqual(1, rc, out)

        stamp.write_text("cc -O2\ndefault\n")
        self.fails_with("`include util -> db`")

    def test_a_stale_ratchet_line_fails(self):
        with open(self.f.dir / "violations.txt", "a") as v:
            v.write("include util -> app\n")
        self.fails_with("fixed: delete this line from violations.txt: "
                        "`include util -> app`")

    def test_a_count_must_be_lowered_and_may_not_grow(self):
        self.f.append("app.c", "extern int sqlite3_a(void);\n"
                               "extern int sqlite3_b(void);\n"
                               "int a(void) { return sqlite3_a(); }\n")
        keep = (self.f.src / "app.c").read_text()
        self.f.append("app.c", "int b(void) { return sqlite3_b(); }\n")
        self.f.build()
        self.f.lint("--update")
        self.passes()

        (self.f.src / "app.c").write_text(keep)
        self.fails_with("lower it to 1")
        rc, out = self.f.lint("--update")
        self.assertEqual(0, rc, out)
        self.passes()

        self.f.append("app.c", "int b(void) { return sqlite3_b(); }\n")
        self.fails_with("`symbol app sqlite3_* 2`, but violations.txt "
                        "allows 1")

    def test_a_module_in_no_layer_is_an_error(self):
        (self.f.src / "stray.c").write_text("int stray(void) { return 0; }\n")
        self.fails_with("src/stray is in no layer")

    def test_a_layer_member_without_a_file_is_an_error(self):
        (self.f.src / "util2.c").unlink()
        (self.f.src / "util2.h").unlink()
        (self.f.src / "util2.o").unlink()
        self.fails_with("lists util2, which has no src/util2.c")

    def test_a_missing_object_says_run_make(self):
        self.f.build()
        (self.f.src / "util.o").unlink()
        rc, out = self.f.lint()
        self.assertEqual(1, rc, out)
        self.assertIn("run make first", out)

    def test_too_few_modules_is_checking_nothing(self):
        rc, out = self.f.lint(min_seen=None)
        self.assertEqual(1, rc, out)
        self.assertIn("expected at least 20", out)

    def test_mermaid_needs_no_build_and_draws_layers_and_exceptions(self):
        self.f.append("util.c", '#include "db.h"\n')
        (self.f.dir / "violations.txt").write_text("include util -> db\n")
        (self.f.dir / "accepted.txt").write_text(
            "symbol app stdio  # planted\n")
        for o in self.f.src.glob("*.o"):
            o.unlink()  # `make lint` runs before `make`

        rc, out = self.f.lint("--mermaid")
        self.assertEqual(0, rc, out)
        self.assertTrue(out.startswith("```mermaid\n"), out)
        self.assertTrue(out.endswith("```\n"), out)
        self.assertIn('L_front["<b>front</b><br/>app, cli"]', out)
        self.assertIn('L_base["<b>base</b><br/>test_hooks, util, util2"]',
                      out)
        # Solid: the layer pairs the includes join, and only allowed ones.
        self.assertIn("L_front --> L_hashfile\n", out)
        self.assertIn("L_hashfile --> L_base\n", out)
        self.assertNotIn("L_front --> L_base", out)  # no include does it
        self.assertNotIn("L_base --> L_hashfile", out)
        # Dashed: the debt and the accepted exception.
        self.assertIn('L_base -.->|"include: util → db, listed debt"| '
                      'L_hashfile\n', out)
        self.assertIn('L_front -.->|"app uses stdio, accepted"| X_stdio\n',
                      out)
        self.assertIn('X_stdio(["stdio output"])', out)

    def test_a_stale_graph_in_the_doc_fails_until_rewritten(self):
        doc = self.f.dir / "architecture.md"
        begin = ("<!-- BEGIN generated by scripts/lint-arch.py --mermaid: "
                 "regenerate with `make arch-doc`, checked by `make lint` -->")
        end = "<!-- END generated by scripts/lint-arch.py --mermaid -->"
        doc.write_text(f"# Before\n\n{begin}\nold graph\n{end}\n\nAfter\n")

        rc, out = self.f.lint("--check-doc", str(doc))
        self.assertEqual(1, rc, out)
        self.assertIn(f"the layer graph in {doc} is not what "
                      f"scripts/lint-arch.py --mermaid prints", out)
        self.assertIn("run `make arch-doc` and commit", out)
        self.assertIn("-old graph", out)

        rc, out = self.f.lint("--write-doc", str(doc))
        self.assertEqual(0, rc, out)
        text = doc.read_text()
        self.assertTrue(text.startswith(f"# Before\n\n{begin}\n```mermaid\n"))
        self.assertTrue(text.endswith(f"```\n{end}\n\nAfter\n"))
        rc, out = self.f.lint("--check-doc", str(doc))
        self.assertEqual(0, rc, out)
        self.assertIn("is current", out)

        # A new layer edge in the code makes it stale again.
        self.f.append("app.c", '#include "util.h"\n')
        rc, out = self.f.lint("--check-doc", str(doc))
        self.assertEqual(1, rc, out)
        self.assertIn("+    L_front --> L_base", out)

        doc.write_text("# no markers\n")
        rc, out = self.f.lint("--check-doc", str(doc))
        self.assertEqual(1, rc, out)
        self.assertIn("has no generated block", out)

    def test_a_link_edge_between_layers_without_an_include_fails(self):
        # Allowed (front uses base), but the drawn graph would miss it.
        self.f.append("app.c", "int util_fn(void);\n"
                               "int a2(void) { return util_fn(); }\n")
        self.fails_with("link edge app -> util goes from layer front to "
                        "layer base, which no #include in src/ does")
        self.f.append("app.c", '#include "util.h"\n')
        self.passes()


    def test_mermaid_draws_options_reads_cross_layer_cycles_and_externals(self):
        # --mermaid draws what the lists say; the full check matches them to
        # the code, so none of this needs to be planted in src/.
        (self.f.dir / "violations.txt").write_text(
            "options db 1\ncycle include: db util\n")
        (self.f.dir / "accepted.txt").write_text(
            "symbol db sqlite3_* 2  # planted\n")
        rc, out = self.f.lint("--mermaid")
        self.assertEqual(0, rc, out)
        self.assertIn('L_hashfile -.->|"db reads options., listed debt"| '
                      'L_front\n', out)
        # Two layers: a ring, one dashed edge each way.
        cycle = '"include cycle: db ⇄ util, listed debt"'
        self.assertIn(f"L_base -.->|{cycle}| L_hashfile\n", out)
        self.assertIn(f"L_hashfile -.->|{cycle}| L_base\n", out)
        self.assertIn('X_sqlite3__(["SQLite (sqlite3_*)"])', out)
        self.assertIn('L_hashfile -.->|"db uses sqlite3_*, accepted"| '
                      'X_sqlite3__\n', out)
        self.assertIn("classDef external stroke-dasharray: 4 3\n"
                      "    class X_sqlite3__ external\n", out)

    def _doc(self, body):
        begin = ("<!-- BEGIN generated by scripts/lint-arch.py --mermaid: "
                 "regenerate with `make arch-doc`, checked by `make lint` -->")
        end = "<!-- END generated by scripts/lint-arch.py --mermaid -->"
        return begin, end, body.replace("BEGIN", begin).replace("END", end)

    def test_a_doc_without_its_end_marker_is_left_alone(self):
        doc = self.f.dir / "architecture.md"
        for body in ("# a\nBEGIN\nold graph\nthe rest of the doc\n",
                     "# a\nEND\nold graph\nBEGIN\nthe rest\n"):
            _b, _e, text = self._doc(body)
            doc.write_text(text)
            for flag in ("--write-doc", "--check-doc"):
                rc, out = self.f.lint(flag, str(doc))
                self.assertEqual(1, rc, out)
                self.assertIn("has no generated block", out)
            self.assertEqual(text, doc.read_text())  # nothing truncated

    def test_a_whitespace_change_in_the_doc_s_graph_is_stale(self):
        doc = self.f.dir / "architecture.md"
        _b, _e, text = self._doc("BEGIN\nEND\n")
        doc.write_text(text)
        rc, out = self.f.lint("--write-doc", str(doc))
        self.assertEqual(0, rc, out)
        good = doc.read_text()
        for bad in (good.replace("flowchart TD\n", "flowchart TD \n"),
                    good.replace("    L_front -->", "  L_front -->"),
                    good.replace("```\n<!-- END", "```\n\n<!-- END")):
            self.assertNotEqual(good, bad)
            doc.write_text(bad)
            rc, out = self.f.lint("--check-doc", str(doc))
            self.assertEqual(1, rc, out)
            self.assertIn("run `make arch-doc`", out)


if __name__ == "__main__":
    # Quiet on success, like test_lint_escape.py, and a real exit status.
    import io

    buf = io.StringIO()
    tests = unittest.TestLoader().loadTestsFromModule(sys.modules[__name__])
    result = unittest.TextTestRunner(verbosity=2, stream=buf).run(tests)
    if not result.wasSuccessful():
        sys.stderr.write(buf.getvalue())
        sys.exit(1)
    print(f"lint-arch-selftest: {result.testsRun} tests, each check caught "
          "its planted violation")
