#!/usr/bin/env python3
"""The test hooks (#295) are one list, and everything agrees with it.

`make TEST_HOOKS=0` builds oans without the DUPEREMOVE_* test hooks. That holds
because every hook is an entry in OANS_TEST_HOOK_LIST (src/test_hooks.h), read
by test_hooks_load() and in the code through test_hook(), which is NULL in such
a build. This checks:

- no DUPEREMOVE_* name is read with a bare getenv(), except the two that are
  deliberately in every build (NOT_HOOKS);
- every listed hook is read somewhere in src/ (`test_hook(HOOK_X)` or a
  `test_hook_uint(HOOK_X, ...)`), so the list holds no dead entry;
- the list equals the integration harness's TEST_HOOK_VARS, which skips a test
  on a hook-less binary; a hook missing there runs the test with it ignored;
- NOT_HOOKS equals the allowlist of CI's `strings oans` check, so the two names
  that may stay in a hook-less binary are the same everywhere.
"""

import ast
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Read in every build: a diagnostic, and the layout copy's kill switch.
NOT_HOOKS = {"DUPEREMOVE_SCAN_STATS", "DUPEREMOVE_NO_LAYOUT_COPY"}

GETENV = re.compile(r'(?<![_A-Za-z0-9])getenv\s*\(\s*"(DUPEREMOVE_[A-Z_]+)"')
HOOK_USE = re.compile(r"\bHOOK_([A-Z][A-Z_]*)\b")
# A HOOK_X named only in a comment is not a read.
COMMENT = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)
CI_ALLOW = re.compile(r"grep -vxE '\s*DUPEREMOVE_\(([A-Z_|]+)\)'")


def hook_list(header: Path) -> list[str]:
    text = header.read_text()
    m = re.search(r"#define OANS_TEST_HOOK_LIST\(X\)(.*?)(?:\n\s*\n|\Z)",
                  text, re.S)
    if not m:
        raise SystemExit(f"{header}: no OANS_TEST_HOOK_LIST")
    return re.findall(r"\bX\(([A-Z_]+)\)", m.group(1))


def harness_vars(harness: Path) -> set[str]:
    for node in ast.walk(ast.parse(harness.read_text())):
        if (isinstance(node, ast.Assign)
                and any(isinstance(t, ast.Name) and t.id == "TEST_HOOK_VARS"
                        for t in node.targets)):
            return set(ast.literal_eval(node.value.args[0]))
    raise SystemExit(f"{harness}: no TEST_HOOK_VARS")


def ci_allowlist(ci: Path) -> set[str]:
    m = CI_ALLOW.search(ci.read_text())
    if not m:
        raise SystemExit(f"{ci}: no `strings oans` allowlist")
    return {f"DUPEREMOVE_{n}" for n in m.group(1).split("|")}


def main() -> int:
    src = ROOT / "src"
    bad = []

    used = set()
    for path in sorted(src.glob("*.[ch]")):
        text = path.read_text()
        for n, line in enumerate(text.splitlines(), 1):
            for m in GETENV.finditer(line):
                if m.group(1) not in NOT_HOOKS:
                    bad.append(f"{path}:{n}: {m.group(1)} read with "
                               f"getenv(); add it to OANS_TEST_HOOK_LIST "
                               f"and read it with test_hook()")
        if path.name not in ("test_hooks.h", "test_hooks.c"):
            used.update(HOOK_USE.findall(COMMENT.sub("", text)))

    listed = hook_list(src / "test_hooks.h")
    if len(listed) < 10:
        bad.append(f"only {len(listed)} hooks parsed from "
                   f"OANS_TEST_HOOK_LIST; the parser is broken")
    names = {f"DUPEREMOVE_{h}" for h in listed}

    for h in sorted(set(listed) - used):
        bad.append(f"DUPEREMOVE_{h} is in OANS_TEST_HOOK_LIST but nothing "
                   f"reads test_hook(HOOK_{h})")
    for h in sorted(used - set(listed)):
        bad.append(f"HOOK_{h} is used but not in OANS_TEST_HOOK_LIST")
    for n in sorted(names & NOT_HOOKS):
        bad.append(f"{n} is read in every build, so it is not a hook")

    harness = ROOT / "tests/integration/harness.py"
    want = harness_vars(harness)
    for n in sorted(names - want):
        bad.append(f"{n} is a hook but not in TEST_HOOK_VARS ({harness})")
    for n in sorted(want - names):
        bad.append(f"{n} is in TEST_HOOK_VARS ({harness}) but not a hook")

    ci = ROOT / ".github/workflows/ci.yml"
    allowed = ci_allowlist(ci)
    if allowed != NOT_HOOKS:
        bad.append(f"{ci}'s `strings oans` allowlist {sorted(allowed)} is "
                   f"not {sorted(NOT_HOOKS)}")

    if bad:
        print("\n".join(bad), file=sys.stderr)
        return 1
    print(f"lint-test-hooks: {len(listed)} hooks, one list, and the harness "
          f"and CI agree with it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
