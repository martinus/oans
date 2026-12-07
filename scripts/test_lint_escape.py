#!/usr/bin/env python3
"""Hermetic tests for lint-escape.py. No compiler, no build.

A lint that cannot fail reads exactly like a clean tree. This one had that hole
for its whole life (#276): its lookahead wanted a `,` or `)` after the path, and
the argument text it searched had the call's closing `)` already cut off, so a
path passed as the *last* argument - the most common place for one - was never
checked. Five raw prints of scanned names sat in src/ behind it. Every case
below is a shape src/ uses.

It had a second hole until #362: it matched spellings, a path followed by `,`
or `)`, so `file ? file->filename : "(null)"` (a `:` follows) and
`ctxt->ioctl_file->filename` (a chain it did not list) hid five raw prints of
scanned names in src/dedupe.c. The cases after the waiver pin those shapes,
and the ones that are not a printed path at all, which keep it quiet enough to
stay enabled.
"""

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("lint_escape",
                                               HERE / "lint-escape.py")
lint = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(lint)


def hits(body: str) -> list[str]:
    """What the lint says about one C file holding `body`."""
    with tempfile.TemporaryDirectory() as d:
        p = Path(d) / "t.c"
        p.write_text(body)
        return [why for _line, why, _text in lint.check_file(p)]


class LintEscapeTest(unittest.TestCase):
    def test_a_path_as_the_last_argument_is_flagged(self):
        self.assertEqual(["path printed unescaped"],
                         hits('eprintf("%s\\n", path);\n'))

    def test_a_path_as_the_last_argument_of_a_wrapped_call_is_flagged(self):
        self.assertEqual(["extent->e_file->filename printed unescaped"],
                         hits('vprintf("%s: Skipping dedupe.\\n",\n'
                              '\textent->e_file->filename);\n'))

    def test_a_path_before_another_argument_is_flagged(self):
        self.assertEqual(["path printed unescaped"],
                         hits('eprintf("%s x %d\\n", path, 1);\n'))

    def test_an_escaped_copy_is_fine(self):
        self.assertEqual([], hits('declare_display_path(disp, path);\n'
                                  'eprintf("%s\\n", disp);\n'))

    def test_a_name_that_only_ends_in_path_is_not_a_path(self):
        self.assertEqual([], hits('eprintf("%s\\n", hashpath);\n'))

    def test_a_path_inside_the_format_string_is_not_an_argument(self):
        self.assertEqual([], hits('eprintf("path %s\\n", disp);\n'))

    def test_a_waiver_holds(self):
        self.assertEqual([], hits('/* escape-ok: our own argument. */\n'
                                  'eprintf("%s\\n", filename);\n'))

    # -- #362: the argument is an expression, not a spelling. --

    def test_a_path_in_the_true_arm_of_a_conditional_is_flagged(self):
        self.assertEqual(["file->filename printed unescaped"],
                         hits('dprintf("\\"%s\\"\\n",\n'
                              '\tfile ? file->filename : "(null)");\n'))

    def test_a_conditional_path_before_another_argument_is_flagged(self):
        self.assertEqual(["file->filename printed unescaped"],
                         hits('dprintf("%d %s %lld\\n",\n'
                              '\ti, file ? file->filename : "(null)", '
                              '(long long)fd);\n'))

    def test_a_path_in_the_false_arm_of_a_conditional_is_flagged(self):
        self.assertEqual(["path printed unescaped"],
                         hits('eprintf("%s\\n", quiet ? "-" : path);\n'))

    def test_a_path_at_the_end_of_a_long_member_chain_is_flagged(self):
        self.assertEqual(["ctxt->ioctl_file->filename printed unescaped"],
                         hits('dprintf("%llu %s\\n", off,\n'
                              '\tctxt->ioctl_file->filename);\n'))

    def test_a_dot_member_path_is_flagged(self):
        self.assertEqual(["f.filename printed unescaped"],
                         hits('eprintf("%s\\n", f.filename);\n'))

    def test_a_chain_through_a_subscript_is_flagged(self):
        self.assertEqual(["files[i]->filename printed unescaped"],
                         hits('eprintf("%s\\n", files[i]->filename);\n'))

    def test_a_member_of_a_call_result_is_flagged(self):
        self.assertEqual(["filename printed unescaped"],
                         hits('eprintf("%s\\n", first(l)->filename);\n'))

    def test_a_cast_path_is_flagged(self):
        self.assertEqual(["path printed unescaped"],
                         hits('eprintf("%s\\n", (const char *)path);\n'))

    def test_a_parenthesised_path_is_flagged(self):
        self.assertEqual(["name printed unescaped"],
                         hits('eprintf("%s %d\\n", (name), 1);\n'))

    def test_an_element_of_a_path_array_is_flagged(self):
        self.assertEqual(["sc->roots[i] printed unescaped"],
                         hits('eprintf("%s\\n", sc->roots[i]);\n'))

    def test_a_member_sharing_an_escaped_copys_name_is_flagged(self):
        self.assertEqual(["f->name printed unescaped"],
                         hits('declare_display_path(name, path);\n'
                              'eprintf("%s %s\\n", name, f->name);\n'))

    def test_fprintf_fputs_and_g_string_append_are_print_calls(self):
        self.assertEqual(["path printed unescaped"] * 3,
                         hits('fprintf(stderr, "%s\\n", path);\n'
                              'fputs(path, stdout);\n'
                              'g_string_append(msg, path);\n'))

    def test_a_path_only_tested_or_measured_is_not_printed(self):
        self.assertEqual([], hits(
            'eprintf("%d\\n", path ? 1 : 0);\n'
            'eprintf("%d\\n", path == NULL);\n'
            'eprintf("%d\\n", !name);\n'
            'eprintf("%c\\n", *path);\n'
            'eprintf("%c\\n", path[0]);\n'
            'eprintf("%zu\\n", strlen(path));\n'
            'eprintf("%s\\n", human_size(f->filename));\n'
            'eprintf("%zu\\n", sizeof(path));\n'))

    def test_a_path_shaped_function_name_is_not_printed(self):
        self.assertEqual([], hits('eprintf("%s\\n", name(f));\n'))


if __name__ == "__main__":
    # Quiet on success, like report-selftest, and a real exit status.
    import io

    buf = io.StringIO()
    tests = unittest.TestLoader().loadTestsFromModule(sys.modules[__name__])
    result = unittest.TextTestRunner(verbosity=2, stream=buf).run(tests)
    if not result.wasSuccessful():
        sys.stderr.write(buf.getvalue())
        sys.exit(1)
    print(f"lint-escape-selftest: {result.testsRun} tests, "
          "last-argument and ?: paths included")
