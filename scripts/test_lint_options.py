#!/usr/bin/env python3
"""Hermetic tests for lint-options.py: each kind of drift is planted in a small
set of sources, because a lint that cannot fail reads like a clean tree."""

import importlib.util
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("lint_options",
                                               HERE / "lint-options.py")
lint = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(lint)

LONGS = [f"opt-{c}" for c in "abcdefghijklmnopqrstuvwx"]
CLI = ("static const struct option long_ops[] = {\n"
       + "".join(f'\t{{ "{n}", 0, NULL, 1 }},\n' for n in LONGS)
       + "\t{ NULL, 0, NULL, 0}\n};\n"
       'while ((c = getopt_long(argc, argv, "b:q", long_ops, NULL)) != -1)\n')
MAN = ("# OPTIONS\n\n**-b** *SIZE*\n  ~ Text.\n\n**-q**, **\\--opt-a**\n"
       + "".join(f"**\\--{n}**=*N*\n  ~ Text.\n" for n in LONGS[1:])
       + "\n# NOTES\nSee **\\--opt-b=partial** and `cp --reflink`.\n")
HELP = ('void help(void)\n{\n\tprintf(\n"  -b SIZE  size\\n"\n'
        + '"  -q, --opt-a  quiet\\n"\n'
        + "".join(f'"      --{n}=N  text\\n"\n' for n in LONGS[1:])
        + ");\n}\n")
ZSH = ("_oans() {\n\targs=(\n\t\t'-b[size]:block size: '\n"
       "\t\t'(-q --opt-a)'{-q,--opt-a}'[like --quiet]'\n"
       + "".join(f"\t\t'--{n}=[text]:number: '\n" for n in LONGS[1:])
       + "\t\t'*:file:_files'\n\t)\n}\n")


class LintOptionsTest(unittest.TestCase):
    def check(self, cli=CLI, man=MAN, hlp=HELP, zsh=ZSH):
        return lint.check(cli, man, hlp, zsh)

    def test_agreeing_sources_pass(self):
        self.assertEqual([], self.check())

    def test_an_option_missing_from_each_place(self):
        self.assertEqual(["docs/man/oans.md: --opt-c is missing"],
                         self.check(man=MAN.replace("**\\--opt-c**", "x")))
        self.assertEqual(["src/report.c, help(): --opt-c is missing"],
                         self.check(hlp=HELP.replace("--opt-c", "")))
        self.assertEqual(["completion/zsh/_oans: --opt-c is missing"],
                         self.check(zsh=ZSH.replace("--opt-c", "")))

    def test_a_mention_outside_options_does_not_document_it(self):
        man = MAN.replace("**\\--opt-b**", "x")
        self.assertEqual(["docs/man/oans.md: --opt-b is missing"],
                         self.check(man=man))

    def test_a_short_option_counts(self):
        self.assertEqual(["docs/man/oans.md: -b is missing"],
                         self.check(man=MAN.replace("**-b**", "x")))
        self.assertEqual(["completion/zsh/_oans: -q is missing"],
                         self.check(zsh=ZSH.replace("{-q,", "{")
                                    .replace("(-q ", "(")))

    def test_an_option_oans_does_not_have(self):
        """--file-list stood in the man page's NOTES."""
        self.assertEqual(
            ["docs/man/oans.md: --file-list is not an option of oans"],
            self.check(man=MAN + "Or **\\--file-list**.\n"))
        self.assertEqual(
            ["src/report.c, help(): --gone is not an option of oans"],
            self.check(hlp=HELP.replace(");", '"--gone"\n);')))
        self.assertEqual(
            ["completion/zsh/_oans: --gone is not an option of oans"],
            self.check(zsh=ZSH.replace("\t\t'*:", "\t\t'--gone[x]'\n\t\t'*:")))

    def test_an_unreadable_source_is_no_pass(self):
        with self.assertRaises(SystemExit):
            self.check(cli="int main(void) { return 0; }")


if __name__ == "__main__":
    unittest.main()
