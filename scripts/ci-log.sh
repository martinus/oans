#!/usr/bin/env bash
#
# ci-log.sh - print the log of a failed CI job of martinus/oans, colour codes
# stripped.
#
#   scripts/ci-log.sh pr N [PATTERN]       every failed job of PR N's checks
#   scripts/ci-log.sh run RUN_ID [PATTERN] every failed job of one workflow run
#   scripts/ci-log.sh job JOB_ID [PATTERN] one job, failed or not
#
# With PATTERN (a grep -E regex) only matching lines are printed, with 5 lines
# of context; without it, the last 200 lines of each job.
#
# Why a script: `gh run view --log-failed` and `--log` printed nothing for
# these runs, and `gh api .../logs` refuses the log's escape sequences unless
# given --allow-escape-sequences. Five attempts per failure before this.
set -euo pipefail

REPO=martinus/oans
die() { echo "ci-log: $*" >&2; exit 1; }

kind=${1:-}; id=${2:-}; pattern=${3:-}
[ -n "$kind" ] && [ -n "$id" ] || die "usage: ci-log.sh pr|run|job ID [PATTERN]"

case "$kind" in
pr)
	jobs=$(gh pr checks "$id" --repo "$REPO" --json name,bucket,link \
		-q '.[] | select(.bucket == "fail") | (.link | sub(".*/job/"; "")) + "\t" + .name' || true) ;;
run)
	jobs=$(gh run view "$id" --repo "$REPO" --json jobs \
		-q '.jobs[] | select(.conclusion == "failure") | "\(.databaseId)\t\(.name)"') ;;
job)
	jobs=$(printf '%s\tjob %s\n' "$id" "$id") ;;
*)
	die "unknown kind '$kind': pr, run or job" ;;
esac
[ -n "$jobs" ] || die "no failed job in $kind $id"

while IFS=$'\t' read -r job name; do
	echo "=== $name (job $job)"
	log=$(gh api "repos/$REPO/actions/jobs/$job/logs" --allow-escape-sequences |
		sed 's/\x1b\[[0-9;]*m//g')
	if [ -n "$pattern" ]; then
		grep -E -C5 -- "$pattern" <<<"$log" || echo "(no line matches '$pattern')"
	else
		tail -n 200 <<<"$log"
	fi
done <<<"$jobs"
