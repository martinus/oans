---
name: plan-steps
description: Executes a multi-PR oans plan (a restructuring, a series of dependent changes) as a stack of branches, each implemented by the implementer agent, reviewed by the reviewer agent, gated, PR'd, merged on green CI and landed. Use when the user asks to carry out, continue or finish a plan of several PRs, or to "work through the plan".
argument-hint: "[plan doc link or step to start at]"
---

# Plan steps

Merging is allowed only when the user said so for this plan ("continue working and merging until the plan is done"). Otherwise stop after the PR is open and green.

## Per step

1. Branch: `scripts/wt.sh new <branch> [<parent-branch>]` creates `.claude/worktrees/<branch>` (stacked on the parent if that PR is still open) and pushes it.
2. Implement: `Agent` with `subagent_type: "implementer"`, in the background (`CLAUDE.md`, Agents); act on its report when it arrives. The brief holds only what is specific to the step:
   - worktree path, branch, parent branch or PR;
   - the step's goal and scope, the design decisions already made, and what is out of scope;
   - the rule files to read beyond CLAUDE.md;
   - extra gate flags: `--ab` for a behaviour-preserving refactor, `--perf` for hot-path changes;
   - the scratchpad subdirectory to use.
   The agent file already carries the gates, the commit and push rules, the waiting rules and the report format; do not repeat them.
3. PR: write the body to a scratch file, `gh pr create --repo martinus/oans --base main --head <branch> --body-file <file>` (base the parent branch while it is unmerged), then link it. Read the body back for a server-added footer. Before the review, so that CI runs beside it.
4. Review: `Agent` with `subagent_type: "reviewer"`, in the background: the branch, the implementer's worktree, and what the implementer claims (from its report). Do not pass your own conclusions.
5. Fixes: `SendMessage` the confirmed findings to the implementer (its context is intact). Fix one-line nits yourself.
6. Gate check: `cd <worktree> && scripts/gates.sh --status`. A stamp for the current tree means the gates passed; do not rerun them. No stamp: ask the implementer to rerun them.
7. CI: watch the PR and end the turn; 13 checks take about 6 minutes. A red one: `scripts/ci-log.sh pr <n> [regex]`. While CI runs, the next step's implementer can work on a branch stacked on this one, so CI time overlaps implementation time.
8. Merge on all-green: squash, with `expectedHeadSha` set to the head CI checked.
9. Land: `scripts/wt.sh land <branch> <next-branch>` rebases the next branch onto `origin/main`, force-pushes it, and removes the merged worktree and branches. Run it only once the next implementer has reported (its worktree clean; `wt.sh` refuses otherwise), because the rebase rewrites the branch under it; until then leave the merged branch in place, since `land` needs it as the rebase's old base. Retarget the next PR's base to `main`.

## Between steps

- Record progress (step to PR number) in the project memory after each merge, so a restarted session resumes from facts.
- After any restart, check `ps`, `git worktree list` and `git log origin/<branch>` before reporting a step as in progress: an agent from a dead session is gone, and only pushed commits survived.
- Bugs found on the way: file an issue (or fix it in its own PR when small), then continue the plan.

## At the end

Report each step with its PR, the issues filed and fixed, and the measurable results the plan promised.
