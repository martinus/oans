#!/usr/bin/env python3
"""Every place that lists oans's options lists the ones it has.

The option table is cli_parse()'s in src/cli.c: long_ops[] and getopt_long()'s
short string. The man page's OPTIONS, `oans --help` (help() in src/report.c) and
the zsh completion each repeat it by hand, and they drifted: the completion
lacked five options, and the man page named one that never existed here. This
checks that each lists every option, and none that is not in the table. In the
man page an option named in bold anywhere counts, not only in OPTIONS.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

LONG = r"--([a-z][a-z-]*[a-z])"
SHORT = r"(?<![\w-])-([A-Za-z])(?![\w-])"


def fail(what: str) -> None:
    raise SystemExit(f"lint-options: {what}; the parser is broken")


def option_table(cli_c: str) -> tuple[dict[str, bool], str]:
    """cli_parse()'s options: the long names, each with whether it takes a
    value, and getopt_long()'s short string. test_bench.py reads it too."""
    table = re.search(r"long_ops\[\] = \{(.*?)\{ NULL", cli_c, re.S)
    short = re.search(r'getopt_long\(argc, argv, "([^"]+)"', cli_c)
    if not table or not short:
        fail("no option table in src/cli.c")
    longs = re.findall(r'\{\s*"([a-z-]+)",\s*(\d)', table.group(1))
    return {name: arg == "1" for name, arg in longs}, short.group(1)


def find(text: str) -> set[str]:
    return ({"--" + n for n in re.findall(LONG, text)}
            | {"-" + c for c in re.findall(SHORT, text)})


def man_options(md: str) -> tuple[set[str], set[str]]:
    """(the terms of OPTIONS, every option named in bold)."""
    md = md.replace("\\--", "--")
    m = re.search(r"^# OPTIONS$(.*?)^# ", md, re.S | re.M)
    if not m:
        fail("no OPTIONS in the man page")
    terms = "\n".join(ln for ln in m.group(1).splitlines()
                      if ln.startswith("**-"))
    bold = " ".join(re.findall(r"\*\*(-[^*]*)\*\*", md))
    return find(terms), find(bold)


def help_options(report_c: str) -> set[str]:
    m = re.search(r"^void help\(void\)\n\{(.*?)^\}", report_c, re.S | re.M)
    if not m:
        fail("no help() in src/report.c")
    return find(m.group(1).replace("\\n", "\n"))


def completion_options(zsh: str) -> set[str]:
    """The specs of _arguments, their descriptions left out."""
    m = re.search(r"args=\((.*?)^\t\)", zsh, re.S | re.M)
    if not m:
        fail("no args=( ... ) in the completion")
    return find(re.sub(r"\[[^]]*\][^\n]*", "", m.group(1)))


def check(cli_c: str, md: str, report_c: str, zsh: str) -> list[str]:
    longs, short = option_table(cli_c)
    table = {"--" + n for n in longs} | {"-" + c for c in short.replace(":", "")}
    if len(table) < 20:
        fail(f"only {len(table)} options parsed from src/cli.c")
    terms, bold = man_options(md)
    bad = []
    for where, listed, named in (
            ("docs/man/oans.md", terms, bold),
            ("src/report.c, help()", help_options(report_c), None),
            ("completion/zsh/_oans", completion_options(zsh), None)):
        for o in sorted(table - listed):
            bad.append(f"{where}: {o} is missing")
        for o in sorted((named or listed) - table):
            bad.append(f"{where}: {o} is not an option of oans")
    return bad


def main() -> int:
    bad = check(*((ROOT / f).read_text() for f in (
        "src/cli.c", "docs/man/oans.md", "src/report.c",
        "completion/zsh/_oans")))
    for b in bad:
        print(b, file=sys.stderr)
    if not bad:
        print("lint-options: the man page, --help and the completion list "
              "the options cli.c takes")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
