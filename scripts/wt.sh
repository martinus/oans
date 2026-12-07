#!/usr/bin/env bash
#
# wt.sh - worktree lifecycle for a branch, or a stack of branches, under
# .claude/worktrees/<branch>.
#
#   scripts/wt.sh new BRANCH [BASE]   worktree + branch from BASE (default
#                                     origin/master, fetched first), pushed at once
#                                     so a crash loses nothing
#   scripts/wt.sh land BRANCH [NEXT]  after BRANCH's PR was squash-merged: rebase
#                                     NEXT (stacked on BRANCH) onto origin/master
#                                     and force-push it, then remove BRANCH's
#                                     worktree and its local and remote branch
#   scripts/wt.sh ls                  every worktree: branch, PR, state, dirty
#
# land refuses unless GitHub reports BRANCH's PR as MERGED. A rebase conflict
# stops with NEXT mid-rebase in its worktree and BRANCH kept, so a re-run of
# land after the conflict is resolved and the rebase continued picks up from there.
set -euo pipefail

REPO=martinus/oans
main=$(git rev-parse --path-format=absolute --git-common-dir)/..
main=$(cd "$main" && pwd)
wtdir=$main/.claude/worktrees

die() { echo "wt: $*" >&2; exit 1; }
path_of() { git -C "$main" worktree list --porcelain | awk -v b="refs/heads/$1" '/^worktree /{p=substr($0,10)} $0=="branch "b{print p}'; }

cmd=${1:-}; shift || true
case "$cmd" in
new)
	b=${1:?branch}; base=${2:-origin/master}
	git -C "$main" fetch -q origin
	git -C "$main" worktree add -q -b "$b" "$wtdir/$b" "$base"
	git -C "$wtdir/$b" push -q -u origin "$b" 2>/dev/null || echo "wt: push of $b failed; push after the first commit" >&2
	echo "$wtdir/$b"
	;;
land)
	b=${1:?branch}; next=${2:-}
	state=$(gh pr view "$b" --repo "$REPO" --json state -q .state 2>/dev/null || true)
	[ "$state" = MERGED ] || die "$b: PR state is '${state:-none}', not MERGED"
	git -C "$main" fetch -q origin
	if [ -n "$next" ]; then
		np=$(path_of "$next"); [ -n "$np" ] || die "$next has no worktree"
		git -C "$np" rebase -q --onto origin/master "$b" "$next" ||
			die "rebase of $next conflicts in $np; resolve, 'git rebase --continue', re-run land"
		git -C "$np" push -q --force-with-lease origin "$next"
		echo "wt: $next rebased onto origin/master and pushed ($(git -C "$np" rev-list --count origin/master.."$next") commits)"
	fi
	bp=$(path_of "$b")
	[ -n "$bp" ] && git -C "$main" worktree remove --force "$bp"
	git -C "$main" branch -D "$b" >/dev/null
	git -C "$main" push -q origin --delete "$b" 2>/dev/null || true
	if [ -z "$(git -C "$main" status --porcelain)" ] && ! git -C "$main" symbolic-ref -q HEAD >/dev/null; then
		git -C "$main" checkout -q --detach origin/master
	fi
	echo "wt: $b landed and removed"
	;;
ls)
	git -C "$main" worktree list --porcelain | awk '/^worktree /{p=substr($0,10)} /^branch /{print p, substr($0,19)}' |
	while read -r p b; do
		pr=$(gh pr view "$b" --repo "$REPO" --json number,state -q '"#\(.number) \(.state)"' 2>/dev/null || echo "no PR")
		dirty=$([ -n "$(git -C "$p" status --porcelain)" ] && echo dirty || echo clean)
		printf '%-28s %-14s %-6s %s\n' "$b" "$pr" "$dirty" "$p"
	done
	;;
*) sed -n '2,/^set -euo/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 2 ;;
esac
