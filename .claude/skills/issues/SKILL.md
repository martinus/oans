---
name: issues
description: Works every open GitHub issue to done, grouped into PRs by subject, each merged when CI is green, re-reading the issue list after every merge. Use when the user says "do the issues", "work the issues", or asks to keep going until nothing is left.
argument-hint: "[optional: an issue number or subject to start with]"
---

# Do the issues

- Read every open issue, finish them all, stop when none is left.
- One subject is one PR. Do not move on until that PR is merged and the
  issue list is read again.
- "Do the issues" permits merging: merge your own PR once CI is green, and
  only then. This is the one exception to `CLAUDE.md`'s "merge it" rule; it
  ends with the loop and relaxes nothing else.
- This file is the order of work. The rules are in `CLAUDE.md` and
  `.claude/rules/`, and are not restated here: one rule in two files drifts.

## One pass

### 1. Read them all, then group

- `list_issues` (owner `martinus`, repo `oans`): every open issue, before
  touching anything.
- Group by what they touch, not by number: three issues in `src/glob.c`
  are one PR, two issues in one function are one commit. One PR closing four
  related issues beats four PRs conflicting in `src/file_scan.c`.
- Order:
  - Fixes that put wrong data into the hashfile first: a wrong digest stays
    until the file changes.
  - A change others build on before them.
  - A change that moves much code before the small ones it would rewrite.
- State the grouping and order before starting, one line each.

### 2. Reproduce before you fix

The report was often not the cause:

| Reported | Actually |
| --- | --- |
| dedupe reclaims the same bytes every run (#186) | three causes: the poff cull (`clean_deduped()`, now `plan_cull_by_poff()`) culled per physical offset, `fiemap_maps_share()` compared records not coverage, a trailing partial block never matched |
| WAL grows huge (#261) | a read transaction stayed open through hashing, so no checkpoint restarted the WAL |
| slow SQLite temp table (#260) | an `IN (...)` set filled in random key order rewrites ~1 temp page per row |
| flaky under valgrind (#197) | two dedupe windows elected different targets; a later one deduped onto storage an earlier one was moving (fixed in #199) |
| fails on a loaded CI runner (seen on #266) | the signal-raising thread paused between its count and `raise()` (fixed in #267) |

- Measure, print, run: a scan question by a scan, SQL by `EXPLAIN QUERY PLAN`
  and `scripts/bench-queries.py`, a layout by `filefrag -v`. A fix for a
  guessed cause is a second bug.
- No btrfs/XFS on the box: a scratch copy where `dedupe_probe_fd()` answers
  `DEDUPE_SUPPORT_YES` runs the whole scan and dedupe pipeline on ext4
  (`.claude/rules/mutation-testing.md`). Never scan `/tmp` (tmpfs).

### 3. Ask before you build, never after

- Offer two or three options with their real cost, one marked recommended.
- Ask one level up when an issue asks for something the rules rule out
  (an item in `.claude/rules/dead-ends.md`, any "don't" rule). If a rule must
  change, that is the question, and the rule is rewritten in the same PR.
- Stop and ask about:
  - a hashfile schema change, above all a `DB_FILE_MINOR` bump, which makes
    every user rescan (`.claude/rules/hashfile-schema.md`);
  - a new dependency;
  - a new command-line option, a changed default, or a changed exit status;
  - a change to what `--json`, `--progress=json` or `--history` print (other
    programs read them);
  - anything changing what `FIDEDUPERANGE` is asked to do, or which files a
    scan reaches;
  - an edit to the vendored `scripts/mutate/mutate_core.py` (a three-repo
    errand, `.claude/rules/mutation-testing.md`);
  - any choice where two readings lead to different work.
- A speed change: find its upper bound before building, and ask if it is
  small (`performance.md`, Method). The implementer's brief names the gain
  below which it stops and records a dead end.
- Decide everything else yourself and say what you decided.

### 4. Build it

- A rule file loads by itself only when you open a path it lists. Grep
  `.claude/rules/` for the file or symbol you will touch and read the hits
  before editing.
- Prove every new test by breaking the code it guards: add a block to
  `scripts/mutate/bugs/<source>.txt`, run
  `scripts/mutate/mutate.py --bugs scripts/mutate/bugs/<source>.txt`. A block
  no test catches means the test cannot fail (`mutation-testing.md`, What
  eight iterations of this actually taught).
- Read the count, not the colour:
  - `./test` prints `N tests, M assertions, F failures`. A test missing from
    the `MU_RUN` list never runs; `make lint` checks the list.
  - The integration suite prints `skipped=K`; a dedupe test skips without
    reflink. On such a box compare the failure list with an `origin/main`
    build and let CI's btrfs and XFS jobs be the real check.

### 5. Write the scar down in the same commit

| Where | What |
| --- | --- |
| `.claude/rules/<subject>.md` | a rule the next agent needs |
| `scripts/mutate/bugs/*.txt` | the bug put back, so a test must catch it |
| `docs/man/oans.md`, then `make doc` | user-visible: option, exit status, output |
| `README.md` | anything a new reader needs before the man page |

The rule and the code that keeps it land together. `CLAUDE.md` (Subsystem
rules) says which file and bullet.

### 6. Delegate and review

- A change beyond a few lines goes to the `implementer` agent in its own
  `scripts/wt.sh new` worktree, and its result to the `reviewer` agent
  (`CLAUDE.md`, Agents). Run them in the background; independent subjects
  can have implementers at the same time, each acted on as it reports.
- The reviewer is worth it for a PR touching the dedupe phase and its
  lifetimes, the hashfile schema, a `GET_DUPLICATE_*` / `COUNT_*` statement,
  signal handling, or how file names are printed, and any diff over a few
  hundred lines. A two-line fix needs none.
- `/simplify` after a pass that added much code, or a third spelling of
  something the codebase already names.

Open the PR (step 7) when the implementer has reported and start the review
in the same turn, so that CI runs beside it. Send findings back to the
implementer; merge only after the review. Say in the PR which review ran. An
agent's completion without its agent file's report is not a result:
`SendMessage` it to finish and report (`CLAUDE.md`, Agents).

### 7. Checks, push, watch CI

Before the push run `scripts/gates.sh` (about 2 minutes, foreground, every
local leg in parallel); write the scar and PR text meanwhile. Add for the
code you touched:

- SQL: `scripts/bench-queries.py` against `origin/main` must say `same`;
- a refactor: `scripts/gates.sh --ab`.

CI is the gate, not local green: it alone caught #267's thread race,
#199's target race and a clang + `-O2` build. A red CI on your PR is work now:
find the cause (`scripts/ci-log.sh pr <n> [regex]`), push until green. While
CI runs, start the next subject: the branch stays as CI saw it.

### 8. Merge, land, read the list again

Green means merge. Land the branch and read every open issue again; new ones
arrive while you work. Stop watching the merged PR.

## The pull request loop

Use the host's pull-request tools where listed (link, watch, read checks,
merge); otherwise `gh` with `--repo martinus/oans`. Create with `gh`: a host's
create tool pushes the thread's own branch, and the main checkout is detached
(5 of 5 such calls failed).

1. Push: the implementer pushed; else `git push -u origin <branch>`.
2. Create: `gh pr create --repo martinus/oans --base main --head <branch>
   --body-file <file>`. Link the PR if the host asks for it.
3. Footer: read the body back unless `gh` posted it (`CLAUDE.md`, Workflow,
   "No Claude attribution anywhere").
4. Watch: the host's watch tool, then end the turn; it wakes you on the
   result. Without one, run `gh pr checks <n> --repo martinus/oans --watch`
   as a background command, which wakes you when it exits.
5. CI: done when every check run completed and none failed (`gh pr checks`;
   about 6 minutes: build-and-test on btrfs and XFS with gcc and clang,
   valgrind 1-4, sanitizers address, undefined and thread, mutation 1-2).
   A red one: `scripts/ci-log.sh pr <n> [regex]`.
6. Merge: squash, title `<PR title> (#<n>)`, with the expected head SHA
   (`git rev-parse HEAD`, all 40 characters). A "head branch was modified"
   refusal means the head is not the one CI checked: read the checks on the
   new head, never force.
7. Let go: unwatch the PR.
8. Land: `scripts/wt.sh land <branch>`. It checks that GitHub merged this
   exact head, then removes the worktree and the local and remote branch.
9. `main`: look at its run for the merge before the next merge and before the
   final report: `gh run list --repo martinus/oans --branch main -L 3`. Green on
   the PR is one sample: after #497 and #500 `main` failed on a test and a random
   tree that fail in a few percent of the runs, and the first was found hours
   later by chance. A red one is work now, also when a rerun would pass:
   `scripts/ci-log.sh run <id> [regex]`, then `scripts/repeat.py` for how often.

## While looping

- A bug reported in prose outranks the issue list ("the progress bar is
  stuck"): someone is looking at it now. Reproduce, fix, fold into this pass.
- Something found on the way: do it now if small or in code you are
  already changing (one line from your fix does not widen the PR). Otherwise
  file an issue with the repo's labels (`bug`, `priority: high|medium|low`,
  and `robustness`, `security`, `performance`, `documentation` or
  `investigation` where they fit) and leave it. Trivia is not an issue.
- Never guess a layout, a plan or a kernel answer. Run `filefrag -v`,
  `EXPLAIN QUERY PLAN`, or the ioctl.
- A test an implementer or a gate run names FLAKY is filed as an issue at
  once: one waited 24 hours until it turned `main`'s CI red.
- Say what you left out, and why.

## When it is over

Nothing open, `main` green. Report which issues closed in which PR, what you
filed, what you chose not to do, and what still waits on the reader. A release
is not part of the loop: `scripts/release.sh` runs only when the reader asks.

Then look at where the agents' time went, since most of a loop's time is
theirs and their reports do not show it:

- `scripts/agent-timing.py <session-id>`: wall, tool, idle and model time
  per agent, tool time by kind (gates, bench, mutation, tests, wait), the
  slowest calls, failed calls and repeated commands; then the churn: agents
  that ended without a report, fix rounds and re-reviews per branch, gate
  reruns and weakened passes, failed calls by cause, main-thread idle by
  what resumed it, compactions, repeated reads, hand-rolled patterns (script
  candidates), briefs that send an agent to wait. T3 delegated
  tasks count as agents.
- For each large or avoidable cost (a gate rerun on an unchanged tree, a
  foreground poll, a replay of every bug file for a test-only change), fix the
  brief, the agent file or this skill so the next loop skips it, and say what
  you changed in the report.
- For each churn item, find its cause in the transcript (why the review
  found it, why the change was dropped after it was built). A pattern
  hand-rolled in more than one agent becomes a script in `scripts/` or a
  flag on an existing one.
- Check the agent files against Anthropic's current guidance, fetched now
  (the `claude-code-guide` agent: memory, subagents, skills, prompting best
  practices), and fix what departs.
