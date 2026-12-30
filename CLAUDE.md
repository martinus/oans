# oans

- oans, a duperemove fork, finds duplicate extents and dedupes them with the `FIDEDUPERANGE` ioctl (atomic, byte-verified). Hashes live in a SQLite hashfile (WAL, `synchronous=OFF`, `cache_size=-65536` = 64 MB).
- C sources in `src/`: `main()` in `oans.c`, command line `cli.c`, report modes `report.c`, stored scan config `scan_config.c`, `-R` `hashfile_admin.c`, the run's scan and dedupe phases `dedupe_driver.c`. C unit suite in `tests/unit/`, one file per subject behind a single-translation-unit manifest. Man-page sources in `docs/man/`.
- `make install` installs only the `oans` name, so it sits beside a real duperemove; it removes a leftover `duperemove` link to oans from 1.15.0 and older. The `DUPEREMOVE*` env vars and the `DuperemoveTest` Python base class keep the old name on purpose.
- Dev box: `source scripts/devenv.sh` once per shell (once per Bash call in an agent). The `/tmp/devroot` pkg-config shim exists because this box cannot `dnf install` the `-devel` packages; a machine with the README's deps needs none of it.

## Subsystem rules: `.claude/rules/`

A rule file loads by itself when you read or edit a path in its `paths:` list. Open it yourself when working on its subject before touching such a path (planning, reproducing, answering). Before optimizing, read `performance.md` and `dead-ends.md`.

| File | Subject |
| --- | --- |
| `scan-walk.md` | walker threads (`scan_walk.c`), single consumer, `statx` (#278), `u128set` |
| `fs-probe.md` | `fs_lock.c`: accepted filesystems, the `FIDEDUPERANGE` probe (#224) |
| `roots-and-paths.md` | one filesystem per run, `absolute_path()` (#282) |
| `exclude-glob.md` | `--exclude`, `.gitignore` syntax (#147, #283) |
| `readonly-subvols.md` | read-only subvolumes scanned by default (#182) |
| `untrusted-names.md` | printing file names, `path_for_display()` (#202) |
| `hash-resume.md` | checkpoints for very large files (#159) |
| `prealloc-holes.md` | hashing core (`hash_core.c`), preallocated extents, holes in digests (#273) |
| `layout-copy.md` | snapshot-aware scan, copying hashes (#206, #287) |
| `interrupt.md` | SIGINT/SIGTERM flush the batch (#201) |
| `hashfile-sqlite.md` | WAL, scan writer, temp B-trees, pass-loader SQL |
| `hashfile-schema.md` | `dbfile_identify()`, when to bump `DB_FILE_MINOR` |
| `hashfile-config-history.md` | replay, `run_history`, report modes, systemd |
| `dedupe-seq.md` | generations, target election across windows |
| `dedupe-pipeline.md` | streaming dedupe phase, filerec lifetimes, one group's plan and rounds |
| `dedupe-convergence.md` | a second run must reclaim 0 (#186, #280) |
| `correctness-invariants.md` | Ctrl+C safety, "reclaimed" (#187, #191) |
| `dedupe-progress.md` | byte-weighted dedupe progress |
| `live-block.md` | output while the progress block is up (#179, #286) |
| `io-threads.md` | one thread option per pool, defaults from storage type |
| `priority.md` | `--priority`: nice 19 and idle I/O for a scan, never raised |
| `find-dupes.md` | partial-mode extent search |
| `build-flags.md` | `WERROR=1` and `-O2`, clang + FORTIFY |
| `architecture.md` | layer map, `make lint-arch` ratchet |
| `test-hooks.md` | adding a `DUPEREMOVE_*` test hook |
| `integration-tests.md` | extent layouts in integration tests (#242), the per-test timeout |
| `unit-suite-layout.md` | C unit suite translation units |
| `mutation-testing.md` | `mutate.py`, `report.py`, bug files, survivors |
| `proptest.md` | property tests, soaking |
| `dedupe-model-tests.md` | unit-test findings: dedupe model |
| `dbfile-tests.md` | unit-test findings: hashfile |
| `fiemap-storage-tests.md` | unit-test findings: fiemap, storage |
| `valgrind.md` | memcheck runs, suppressions |
| `performance.md` | `bench.py`, `bench-dedupe.py`, `bench-queries.py`, perf |
| `dead-ends.md` | measured and rejected optimizations |
| `man-page.md` | `make doc`, pandoc, where options are listed |

- Put a lesson in the file for its subject, next to the bullet holding that kind of bug; grep `.claude/rules/` for the symbol first. A new subject gets a new file with a `paths:` list and a row in this table.
- Write each rule once: a rule in two files drifts.
- Agent files (this file, rules, skills, `.claude/agents/`) are read only by Claude: terse bullets, plain wording, no bold or all-caps emphasis, the reason in a clause. `python3 scripts/lint-agent-files.py` (in `make lint`) checks stale `paths:` globs, this table, size limits and emphasis.

## Scripts that replace hand-rolled work

| Need | Command |
| --- | --- |
| every pre-PR gate (gcc, clang, PIE, DEBUG, ASAN+UBSAN, TSAN, valgrind unit, affected mutation replay, random-tree sweep, verify.sh), about 1 to 2 min, never past its 540 s budget | `scripts/gates.sh` |
| did this exact tree already pass? | `scripts/gates.sh --status` |
| refactor changes no output (59 CLI cases vs a base, about 30 s) | `scripts/ab-compare.py` or `gates.sh --ab` |
| performance A/B against a git ref; its scan-stats counters, any tree, a saved hashfile's rerun, the NAS | `scripts/bench.py --bin base=build:origin/main --bin new=./oans`, or `gates.sh --perf`; `--stats`, `--tree`, `--hashfile`, `--host` (`performance.md`) |
| oans vs upstream duperemove (a release tag) on a real tree, cold: first run, re-run, dedupe of a copy; time, RSS, disk I/O, report, errors | `scripts/bench-upstream.py --tree DIR` or `--dedupe SRC` (`performance.md`) |
| what many runs over a changing tree lose against one with a fresh hashfile (random trees; `--grow` for stopped runs, `--partial`, `--base BIN`, `--seed` for others than the gates') | `scripts/fresh-sweep.py`; `make fresh-sweep` in gates and CI (`hashfile-schema.md`) |
| the live progress block as frames on a pty (HTML for the user to approve, text to read), at 120x50 and 80x24 | `scripts/live-block-capture.py --html out.html --text -- -dr <tree under ~/.itest-scratch>` (`live-block.md`) |
| what no test noticed in the code a branch changed (all its `src/*.c`, one file after the other, stops before the Bash limit; run again on an unchanged tree it prints the last result at once) | `scripts/mutate/sweep.py` (`mutation-testing.md`) |
| replay several bug files: one call, not a loop over `mutate.py --bugs` (173 blocks of 5 files: 41 s, not 151 s) | `scripts/mutate/replay.py scripts/mutate/bugs/{a,b}.txt` |
| the binary of a git ref, to compare behaviour with | `scripts/bench.py --print-build origin/main` prints its path (cached per commit) |
| peak RSS of a run, and which phase sets it | `scripts/rss-trace.py -- ./oans ...` (`performance.md`, Memory) |
| where a session's subagents and T3 delegates spent their time (tool kinds, waits, slowest and repeated calls), and its churn (agents without a report, fix rounds, gate reruns, failed calls by cause, main-thread idle, compactions, hand-rolled patterns) | `scripts/agent-timing.py <session-id>` |
| worktree for a branch; landing it after a squash merge | `scripts/wt.sh new <branch> [base]`, `scripts/wt.sh land <branch> [next]` |
| one rerun of a failing leg; a sanitizer build without `make clean` | `scripts/gates.sh --legs <leg>`; each leg keeps its build in `~/.cache/oans-gates/<worktree>/<leg>` (`asan`, `tsan`, ...) to rerun from |
| a failed CI job's log (`gh run view --log-failed` prints nothing here) | `scripts/ci-log.sh pr <n> [regex]`, `run <id>`, `job <id>` |
| how often a flake or race fails, before and after a fix | `scripts/repeat.py -n 300 -j 8 [--match regex] -- <cmd>` (stops starting runs at 480 s) |
| re-record the README demo GIF | `scripts/demo/record.sh` (recipe in its header and the README comment). The GIF is never committed (history growth): the user drags it into any GitHub issue or PR comment (no API uploads attachments), you read the `user-attachments` URL back with `gh api repos/martinus/oans/issues/<n>/comments` and put it in the README's `<img>`. GitHub rejects AVIF attachments; MP4 does not autoplay |

Write a new helper script into `scripts/` (with a usage docstring) when a step needs one twice; do not leave it in scratch.

## Agents and long-running work

- Delegate a scoped change to the `implementer` agent and its review to the `reviewer` agent (`.claude/agents/`). The brief holds only the change, the worktree, the branch and the rule files; the agent file holds the rest.
- Create agent worktrees with `scripts/wt.sh new` and pass the path. `isolation: "worktree"` agents could not run `source`, `git -C` or scratch-path commands (about 25 refused calls in one session).
- Run implementers and reviewers in the background (Claude Code's default; a host that forbids a background `Agent` has its own background delegate tool), and act on each completion as it arrives: review a finished implementer, open its PR, merge a green one. Two foreground agents launched together block until the slower returns; that cost 162 minutes in one session, with finished work waiting 89 minutes for review and green PRs 67 for a merge.
- Each long check has one owner and runs once per head that is about to merge, not once per agent and fix round. One change took 7 hours: about 50 minutes were `make integration-valgrind`, run by four agents in turn though CI runs it on every push to a PR, and up to 95 minutes random trees, by six.
  - CI: `make integration-valgrind` (6 shards, about 4 minutes) and the xfs legs. Run it here (under 3 minutes on 32 cores) only to look into a finding or before there is a PR.
  - Implementer: `scripts/gates.sh`, one `sweep.py`. Reviewer: random trees beyond the gates' (`reviewer.md`). You: timing against the base (`gates.sh --perf`, `bench*.py`), once, on the final head, with the PR open.
  - `scripts/agent-timing.py <session-id>`, "long checks over the session", shows who repeated what.
- Open the PR when the implementer reports, and start the reviewer in the same turn: CI (6 minutes) and the review then run side by side. Say in the PR that the review is still running; a fix round pushes to the open PR, which cancels the old CI run.
- Do not send quick calls in one message with a call of minutes: their results come back with the slowest (two times 9 minutes and more in one session). In the main thread start the long one with `run_in_background` and go on; an agent sends the quick ones first.
- Never `find /` or `ls -R` from the root: two agents lost 2 minutes each to it. Look in `~/.cache/oans-*`, `~/.itest-scratch` and the scratchpad.
- Only one agent at a time may load the machine on purpose (stress-ng, `make -j` loops, a 20-run self-compare): one such agent pushed its neighbour's `scripts/gates.sh` from 2 to 9.5 minutes (now legs that TIMEOUT at the budget). Say so in the briefs of agents that run beside it. A fix round reruns a repeated acceptance check at 5 repetitions, not the full count.
- A change across more than about 8 modules goes to several implementers in sequence: one agent doing 12 per-module commits ran out of context. Hand reading a file over 1,000 lines (`mutate_core.py` is 2,831) to an agent and keep its conclusion.
- Bash refuses `sleep N; cmd`, and a call ends at 10 minutes. Run gates in the foreground with `timeout: 600000`. `scripts/gates.sh` ends within its budget (540 s; 590 with `--full-mutation` or `--perf`; limits in its header), so a hung leg is a TIMEOUT row with its log, and a hung integration test a FAIL naming it (`tests/run.py --timeout`, `integration-tests.md`), not a call the limit cuts off: one such call cost 24 minutes with the FAIL already in the log. A subagent cannot be woken by a background job, so it must not poll with `until` loops, nor end its turn to wait. A completion without the agent file's report ("ending the turn until the job notifies me") is an unfinished agent: resume it with `SendMessage` at once, and do not tell the user it is still running. Time one run before a repeat loop and keep the loop under 8 minutes (`scripts/repeat.py --budget`).
- Stop a process by its saved PID. `pkill -f <pattern>` also matches the shell running it when the pattern is in that command line (exit 144, three times in one session).
- Do not rerun gates an implementer ran: `scripts/gates.sh --status` reads its stamp.
- A brief never tells an agent to wait for a background job or a notice: two briefs did, against the agent file, and one agent ended unreported while the machine sat idle an hour.
- Fix a review finding of a few lines yourself; send larger ones back to the implementer, whose context holds the change. After a fix rerun only the failing leg (`gates.sh --legs <leg>`), then the full gates once.
- Land a branch (`scripts/wt.sh land`) only when no agent works in its worktree: landing deletes the tree under its shell (3 failed calls in one session).
- After a session restart, check `ps`, `git worktree list` and the pushed branch before reporting an agent's work as in progress: agents of a dead session are gone, and only pushed commits survive.
- Multi-PR plans: the `plan-steps` skill.

## Workflow

- Branch from `origin/main` (`scripts/wt.sh new`, or `git fetch origin && git checkout -b <branch> origin/main`). Local `main` may be stale or held by another worktree. Park a worktree afterwards with `git checkout --detach origin/main`.
- Every `gh` command needs `--repo martinus/oans` (GitHub fork).
- A closing keyword closes every issue it names ("Also fixes #284 item 1" closed all of #284). For part of an issue write "part of #N" or "see #N"; "Fixes" only for issues the PR finishes.
- Merge a PR only when the user says "merge it". Rhythm: branch, PR, wait; the user often asks for `/simplify` first. Merge with `--squash`: the local permission classifier blocks `gh pr merge --merge`.
  - Exceptions: "do the issues" (or `/issues`) starts `.claude/skills/issues/SKILL.md` and permits merging the loop's own PRs, each only when CI is green; a plan the user told to "continue merging" permits merging its PRs on green CI (`plan-steps`). Each ends with its loop; nothing else is relaxed. Skills hold the order of work; rules go in this file and `.claude/rules/`.
- No Claude attribution anywhere: no `Co-Authored-By` or `Claude-Session` commit trailer; no "Generated with Claude Code" line or session link in a PR, issue, comment, review or release notes. `.claude/settings.json` turns off what Claude Code adds itself; this rule covers text you write.
  - The GitHub MCP server adds a "_Generated by Claude Code_" footer to PR descriptions and comments posted through its tools. After posting with anything but `gh`, read the text back and edit the line out; an edit does not re-add it (seen on #266). `gh` adds none.
- `scripts/gates.sh` is the local pre-PR gate; it runs `scripts/verify.sh` (build with warnings as failures, `make check`, valgrind scan+dedupe+replay smoke) as its last leg. CI replays every mutation bug file; gates replays the affected ones.
- Every path oans prints goes through `path_for_display()`: file names are chosen by whoever writes to the scanned tree. `make lint` enforces it; idiom in `untrusted-names.md`.
- Confirm you are running this `./oans`, not a system `duperemove`, before diagnosing runtime behaviour.
- Releases: the `release` skill.

## Build and test

```sh
make -j$(nproc)                        # build oans
make check                             # lint + C unit tests + Python integration suite
DUPEREMOVE=./oans python3 tests/run.py # integration suite only
```

- Integration tests: stdlib `unittest`; they drive the built binary on a scratch tree and assert on the hashfile and on-disk sharing. Dedupe cases need a reflink fs (`DUPEREMOVE_TEST_DIR`, set by `devenv.sh`). Tests live in `tests/`; no shell tests.
- The suite runs in parallel (`make integration TEST_JOBS=…`, `tests/run.py -j`; reasons in its docstring; 26.4 to 4.3 s on 4 cores). A new test must not share state outside `setUp`'s per-test `mkdtemp` + hashfile, or it flakes. `TEST_JOBS=1` runs sequentially to pin a flake. `auto` over-subscribes on purpose (`2 × nproc`, capped; the suite is I/O-bound): keep it.
- A test asserting on the physical extent layout sets `serial = True` (`DuperemoveTest.serial`: runs alone after the pool drains). Per-test scratch does not help: btrfs writeback under concurrent I/O changes the layout and fiemap counts (`test_extent_order_independent`, `test_streaming_dedupe` failed on btrfs CI).
- Never scan or benchmark in `/tmp`: it is tmpfs, which has no `FIDEDUPERANGE`, so the scan refuses it (`fs-probe.md`). Use btrfs/xfs and check for a non-zero file count before trusting a before/after. Usual benchmark target: `~/git` (~174k files, btrfs).
