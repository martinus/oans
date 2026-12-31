#!/usr/bin/env python3
"""Checks the files Claude Code loads: CLAUDE.md, .claude/rules, skills, agents.

- Every `paths:` glob of a rule matches a tracked file. A stale glob loads the
  rule for nothing, silently (a moved function's rule stops loading).
- The CLAUDE.md rule table lists exactly the rule files that exist.
- CLAUDE.md stays under 200 lines; a SKILL.md under 500 (Anthropic's limits,
  beyond which adherence drops). A rule file stays under 40,000 characters:
  Claude Code cuts an on-demand file there and shows only its start.
- A skill's description stays under 1,024 characters (the Agent Skills limit).
- Skills and agents carry `name` and `description` frontmatter.
- No `**bold**`, IMPORTANT/CRITICAL/MUST or other all-caps emphasis: current
  models follow plain wording, and emphasis makes them over-apply a rule.
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RULE_CHARS = 40_000
EMPHASIS = re.compile(r"\*\*[^*\n]+\*\*|\b(IMPORTANT|CRITICAL|MUST|NEVER|ALWAYS)\b")


def frontmatter(text):
    if not text.startswith("---\n"):
        return None, text
    end = text.index("\n---\n", 4)
    return text[4:end], text[end + 5:]


def glob_re(pattern):
    """Claude Code's path globs: ** spans directories, {a,b} alternates."""
    out, i = "", 0
    while i < len(pattern):
        c = pattern[i]
        if pattern.startswith("**/", i):
            out, i = out + "(?:.*/)?", i + 3
            continue
        if pattern.startswith("**", i):
            out, i = out + ".*", i + 2
            continue
        if c == "*":
            out += "[^/]*"
        elif c == "?":
            out += "[^/]"
        elif c == "{":
            j = pattern.index("}", i)
            out += "(?:" + "|".join(map(re.escape, pattern[i + 1:j].split(","))) + ")"
            i = j
        else:
            out += re.escape(c)
        i += 1
    return re.compile(out + r"\Z")


def strip_code(body):
    body = re.sub(r"```.*?```", "", body, flags=re.S)
    return re.sub(r"`[^`\n]*`", "", body)


def tracked_files():
    """git's view of the tree, or a walk of it where there is no .git (the
    gates.sh mirrors)."""
    git = subprocess.run(["git", "ls-files", "-co", "--exclude-standard"], cwd=ROOT,
                         capture_output=True, text=True)
    if git.returncode == 0:
        return git.stdout.split()
    skip = {".git", "worktrees", ".itest-scratch", "__pycache__"}
    return [str(p.relative_to(ROOT)) for p in ROOT.rglob("*")
            if p.is_file() and not skip & set(p.relative_to(ROOT).parts)]


def main():
    files = tracked_files()
    errors = []
    rules = sorted((ROOT / ".claude/rules").glob("*.md"))
    for rule in rules:
        fm, _ = frontmatter(rule.read_text())
        name = rule.relative_to(ROOT)
        if fm is None:
            errors.append(f"{name}: no frontmatter; a rule without paths: loads in every session")
            continue
        globs = re.findall(r'^\s*-\s*"?([^"\n]+?)"?\s*$', fm, re.M)
        if not globs:
            errors.append(f"{name}: no paths: list")
        for g in globs:
            rx = glob_re(g)
            if not any(rx.match(f) for f in files):
                errors.append(f"{name}: paths glob {g!r} matches no file")

    claude_md = (ROOT / "CLAUDE.md").read_text()
    listed = set(re.findall(r"^\| `([\w.-]+\.md)` \|", claude_md, re.M))
    have = {r.name for r in rules}
    for missing in sorted(have - listed):
        errors.append(f"CLAUDE.md: rule table lacks {missing}")
    for stale in sorted(listed - have):
        errors.append(f"CLAUDE.md: rule table lists {stale}, which does not exist")
    if claude_md.count("\n") > 200:
        errors.append(f"CLAUDE.md: {claude_md.count(chr(10))} lines, limit 200")
    for r in rules:
        chars = len(r.read_text())
        if chars > RULE_CHARS:
            errors.append(f"{r.relative_to(ROOT)}: {chars} characters, limit {RULE_CHARS}")

    for kind, paths, limit in (("skill", (ROOT / ".claude/skills").glob("*/SKILL.md"), 500),
                               ("agent", (ROOT / ".claude/agents").glob("*.md"), None)):
        for p in sorted(paths):
            text = p.read_text()
            fm, _ = frontmatter(text)
            name = p.relative_to(ROOT)
            for key in ("name", "description"):
                if fm is None or not re.search(rf"^{key}:\s*\S", fm, re.M):
                    errors.append(f"{name}: {kind} frontmatter lacks {key}")
            desc = re.search(r"^description:\s*(.*)$", fm or "", re.M)
            if desc and len(desc.group(1)) > 1024:
                errors.append(f"{name}: description {len(desc.group(1))} characters, limit 1024")
            if limit and text.count("\n") > limit:
                errors.append(f"{name}: {text.count(chr(10))} lines, limit {limit}")

    agent_files = [ROOT / "CLAUDE.md", *rules, *(ROOT / ".claude/skills").glob("*/SKILL.md"),
                   *(ROOT / ".claude/agents").glob("*.md")]
    for p in agent_files:
        _, body = frontmatter(p.read_text())
        for n, line in enumerate(strip_code(body).splitlines(), 1):
            m = EMPHASIS.search(line)
            if m:
                errors.append(f"{p.relative_to(ROOT)}: emphasis {m.group(0)!r}; state the rule plainly")
                break

    for e in errors:
        print(f"lint-agent-files: {e}", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
