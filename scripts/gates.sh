#!/usr/bin/env bash
#
# gates.sh - every local pre-PR gate in one command, legs in parallel.
#
#   scripts/gates.sh                 # all legs; prints a table, exit 0 = all pass
#   scripts/gates.sh --legs gcc,tsan # a subset (no pass stamp is written)
#   scripts/gates.sh --full-mutation # replay every bug file, not only affected ones
#   scripts/gates.sh --ab            # add ab-compare.py: output identical to --base?
#   scripts/gates.sh --perf          # add a bench.py A/B against --base (serial, last)
#   scripts/gates.sh --status        # did this exact tree already pass? exit 0/1
#   scripts/gates.sh --budget 900    # whole-run deadline in seconds (see below)
#
# Each leg builds in its own mirror of the working tree under
# $OANS_GATES_DIR (default ~/.cache/oans-gates/<worktree>/<leg>), so the
# compiler and sanitizer configurations never rebuild over each other and a
# second run is incremental. The mirror is a snapshot taken at start: keep
# editing while it runs, the result still describes the snapshot.
#
# Legs (parallel, then verify alone because the integration suite has
# load-sensitive timing tests):
#   gcc       WERROR build, make lint, lint-arch (LINT_ARCH_REQUIRED=1), unit tests,
#             and those again on tmpfs, which cannot dedupe
#   clang     WERROR=1 CC=clang, unit tests
#   pie       CC="gcc -fPIE" WERROR + lint-arch: CI's Ubuntu gcc is PIE, nm differs
#   debug     DEBUG=1 unit tests (ASAN, -O0, ownership checks)
#   asan      SANITIZE=address,undefined CC=clang unit tests
#   tsan      SANITIZE=thread CC=clang unit tests, fails on any TSAN report
#   valgrind  unit suite under memcheck, the CI command
#   mutation  bug files whose `# file:` target (or the bug file) changed vs base
#   sweep     make fresh-sweep: many runs over changing trees lose nothing that
#             one run with a fresh hashfile finds
#   verify    scripts/verify.sh; retried once, a pass on retry is reported
#   ab        only with --ab: scripts/ab-compare.py against --base (refactors)
#   perf      only with --perf: bench.py realistic,many warm against --base
#
# A full pass writes a stamp keyed by the snapshot's git tree id; --status
# reads it, so nobody re-runs gates on a tree that already passed.
#
# A leg whose build fails stops the others (STOPPED rows): the tree changes anyway,
# and a run that went on for the slow legs took 3 minutes to say what clang had
# said after 15 s. A failing test stops nothing. --keep-going runs all legs.
#
# Time limits: the whole run ends within --budget seconds of its start, 540 by
# default, so a hung leg is a TIMEOUT row (exit 1) inside one 10-minute agent
# Bash call instead of a call the Bash limit cuts off. Each parallel leg gets at
# most 240 s (a fresh build's slowest leg is ~25 s, the most ever seen ~60 s);
# the mutation leg 240 to 360 s, by the share of bug files it replays (all of
# them alone take ~70 s); verify what the parallel phase left, retry included.
# A timed-out leg's process group gets TERM, then KILL 10 s later; each limit
# leaves those 10 s inside the budget, and a leg with nothing left does not
# start (a TIMEOUT row). --full-mutation and --perf (240 s kept for perf after
# verify) raise the default budget to 590: run those in a Bash call with the
# full 600000 ms timeout, or in parts (`--legs mutation --full-mutation`, then
# the rest; parts write no pass stamp). Under another agent's load a leg may
# TIMEOUT; rerun it alone with --legs. The integration suite has its own
# per-test timeout (tests/run.py --timeout), so a hung test is a FAIL naming
# the test; a hung C unit test is this leg-level TIMEOUT.
set -uo pipefail

top=$(git rev-parse --show-toplevel) || exit 2
cd "$top" || exit 2
# shellcheck source=/dev/null
[ -f scripts/devenv.sh ] && . scripts/devenv.sh

ALL_LEGS="gcc clang pie debug asan tsan valgrind mutation sweep verify"
legs=$ALL_LEGS
base=""
full_mutation=0
perf=0
ab=0
status_only=0
keep_going=0
budget=""
while [ $# -gt 0 ]; do
	case "$1" in
	--legs) legs=${2//,/ }; shift ;;
	--base) base=$2; shift ;;
	--full-mutation) full_mutation=1 ;;
	--perf) perf=1 ;;
	--ab) ab=1 ;;
	--status) status_only=1 ;;
	--keep-going) keep_going=1 ;;
	--budget) budget=$2; shift ;;
	-h|--help) sed -n '2,/^set -uo/p' "$0" | sed '$d; s/^# \{0,1\}//'; exit 0 ;;
	*) echo "gates: unknown argument $1" >&2; exit 2 ;;
	esac
	shift
done
[ -n "$base" ] || base=$(git merge-base HEAD origin/main 2>/dev/null || git rev-parse HEAD)
# ab and perf named in --legs mean --ab and --perf.
for l in $legs; do
	case " $ALL_LEGS " in *" $l "*) ;; *)
		case $l in ab) ab=1 ;; perf) perf=1 ;;
		*) echo "gates: unknown leg $l (have: $ALL_LEGS ab perf)" >&2; exit 2 ;; esac ;;
	esac
done
legs=$(for l in $legs; do case $l in ab|perf) ;; *) printf '%s ' "$l" ;; esac; done)
legs=${legs% }
case $budget in
'') budget=540; [ $full_mutation = 1 ] || [ $perf = 1 ] && budget=590 ;;
*[!0-9]*|0) echo "gates: --budget takes a positive number of seconds" >&2; exit 2 ;;
esac
# Counted from here: the snapshot and a base build for --ab/--perf are in it.
t_start=$(date +%s)
deadline=$(( t_start + budget ))
LEG_CAP=240
FULL_MUTATION_CAP=360
PERF_RESERVE=240
KILL_GRACE=10

key=$(basename "$top")-$(printf '%s' "$top" | sha1sum | cut -c1-8)
root=${OANS_GATES_DIR:-$HOME/.cache/oans-gates}/$key
mkdir -p "$root"

# The tree id of the working tree as `git add -A` would stage it, from a copy
# of the index so the real one is untouched.
tree_id() {
	local idx
	idx=$(mktemp)
	cp "$(git rev-parse --git-path index)" "$idx"
	GIT_INDEX_FILE=$idx git add -A >/dev/null 2>&1
	GIT_INDEX_FILE=$idx git write-tree
	rm -f "$idx"
}
tree=$(tree_id)
stamp=$root/pass-$tree

if [ $status_only = 1 ]; then
	if [ -f "$stamp" ]; then cat "$stamp"; exit 0; fi
	echo "gates: tree ${tree:0:12} has no passing run"; exit 1
fi

# Two runs on one worktree would share the mirrors and result files.
exec 9>"$root/lock"
flock -n 9 || { echo "gates: another run holds $root/lock; wait for it" >&2; exit 2; }

ignored=$(mktemp)
trap 'rm -f "$ignored"' EXIT
# Ctrl+C: each leg's `timeout` leads its own process group; kill those too.
kill_legs() {
	local f
	for f in "$root"/*.pid; do [ -f "$f" ] && kill -TERM -- "-$(cat "$f")" 2>/dev/null; done
	echo "gates: interrupted" >&2
	exit 130
}
trap kill_legs INT TERM

# Snapshot: one rsync into stage/, then stage/ fans out to the legs. Ignored
# paths are excluded on both sides, so each leg keeps its build outputs.
# --checksum and no -t: a file whose content changed gets the current mtime,
# so make rebuilds it even if the source's own mtime is older than the
# object a previous run built from an older snapshot.
git ls-files -oi --exclude-standard --directory | sed 's|^|/|' > "$ignored"
sync_to() {
	rsync -rlpD --checksum --delete --filter=':- .gitignore' --exclude=/.git \
		--exclude-from="$ignored" "$1/" "$2/"
}
mkdir -p "$root/stage"
sync_to "$top" "$root/stage"
[ "$(tree_id)" = "$tree" ] || { echo "gates: the tree changed during the snapshot; no stamp will be written" >&2; tree=""; }
VERSION=$(git describe --abbrev=4 --dirty --always --tags 2>/dev/null || echo gates)
export VERSION

J=$(nproc)
MK="make -j$J -l$J"
# CI's valgrind and mutation jobs run the unit suite on ext4, which cannot dedupe
# (#478: a test passed on btrfs here and failed four jobs there).
NO_REFLINK_UNIT='d=$(mktemp -d /dev/shm/oans-unit.XXXXXX) && { DUPEREMOVE_TEST_DIR=$d OANS_UNIT_DIR=$PWD/tests/unit ./test; rc=$?; rm -rf $d; (exit $rc); }'
CI_VALGRIND='OANS_PROPTEST_NO_JIT=1 valgrind -q --leak-check=full --error-exitcode=42 --suppressions=tests/valgrind.supp ./test'

changed=$( { git diff --name-only "$base"; git ls-files -o --exclude-standard; } | sort -u)
mutation_files() {
	local f t
	for f in scripts/mutate/bugs/*.txt; do
		[ -f "$f" ] || continue
		if [ $full_mutation = 1 ] || grep -qxF "$f" <<<"$changed"; then echo "$f"; continue; fi
		t=$(sed -n 's/^#[[:space:]]*file:[[:space:]]*\([^[:space:]]*\).*/\1/p' "$f" | head -1)
		[ -n "$t" ] && grep -qxF "$t" <<<"$changed" && echo "$f"
	done
}

mut_files=$(mutation_files | tr '\n' ' ')
mut_count=$(wc -w <<<"$mut_files")
mut_total=$(find scripts/mutate/bugs -name '*.txt' 2>/dev/null | wc -l)
[ "$mut_total" -gt 0 ] || mut_total=1

leg_cmd() {
	case "$1" in
	gcc) echo "$MK WERROR=1 oans test-build && make lint && LINT_ARCH_REQUIRED=1 make lint-arch && make test && $NO_REFLINK_UNIT" ;;
	clang) echo "$MK WERROR=1 CC=clang oans test-build && make WERROR=1 CC=clang test" ;;
	pie) echo "$MK WERROR=1 CC='gcc -fPIE' oans && LINT_ARCH_REQUIRED=1 make CC='gcc -fPIE' lint-arch" ;;
	debug) echo "$MK WERROR=1 DEBUG=1 test" ;;
	asan) echo "$MK SANITIZE=address,undefined CC=clang test" ;;
	tsan) echo "$MK SANITIZE=thread CC=clang test && ! grep -q 'WARNING: ThreadSanitizer' \"\$LOG\"" ;;
	valgrind) echo "$MK test-build && $CI_VALGRIND" ;;
	mutation)
		if [ "$mut_count" = 0 ]; then echo "echo 'no bug file targets a changed source'"; return; fi
		echo "python3 scripts/mutate/replay.py --lanes $J $mut_files" ;;
	sweep) echo "$MK oans && make fresh-sweep" ;;
	verify) echo "scripts/verify.sh || { echo '=== verify failed, retrying once ==='; echo RETRIED > \"\$LOG.retry\"; scripts/verify.sh; }" ;;
	ab) echo "$MK oans && python3 scripts/ab-compare.py --base $basebin --new ./oans" ;;
	perf) echo "make -j$J oans && python3 scripts/bench.py -p realistic,many --warm -r 5 --bin base=$basebin --bin new=./oans" ;;
	*) return 1 ;;
	esac
}

# Is this the log of a compiler or linker error? Make names the target it could
# not make, after Makefile:<line> or <builtin>; `test` is the suite, not a build.
does_not_build() {
	grep -qE '(^|[ :])(fatal )?error: |undefined reference to|multiple definition of' "$1" &&
		grep -qE '^make.*\*\*\* \[[^]]*: ([^] ]+\.o|oans|test-build)\]' "$1"
}

# After the first leg whose build failed: end the others. Each gets a mark, for
# what `timeout` exits with after a TERM of ours differs between machines.
stop_others() {
	local f
	echo "$1" > "$root/stopped-by"
	for f in "$root"/*.pid; do
		[ -f "$f" ] && touch "${f%.pid}.stopped" && kill -TERM -- "-$(cat "$f")" 2>/dev/null
	done
}

run_leg() {
	local leg=$1 dir=$root/$1 t0 rc
	mkdir -p "$dir"
	sync_to "$root/stage" "$dir"
	export LOG=$root/$leg.log
	rm -f "$LOG.retry"
	t0=$(date +%s)
	if [ -f "$root/stopped-by" ]; then
		echo "gates: not started, $(cat "$root/stopped-by") does not build" > "$LOG"
		echo "stopped 0 0" > "$root/$leg.rc"
		return
	fi
	local limit
	limit=$(leg_limit "$leg" "$t0")
	if [ "$limit" -lt 1 ]; then
		echo "gates: no time left in the ${budget}s budget for $leg" > "$LOG"
		echo "124 0 0" > "$root/$leg.rc"
		return
	fi
	# -k: a leg that ignores TERM is killed KILL_GRACE s later (exit 137, not 124).
	(cd "$dir" && exec timeout -k $KILL_GRACE "$limit" bash -c "$(leg_cmd "$leg")") >"$LOG" 2>&1 9>&- &
	echo $! > "$root/$leg.pid"
	# Stopped between the check above and the line before: nobody saw the pid.
	[ -f "$root/stopped-by" ] && touch "$root/$leg.stopped" && kill -TERM -- "-$!" 2>/dev/null
	wait $!
	rc=$?
	rm -f "$root/$leg.pid"
	if [ $rc != 0 ] && [ -f "$root/$leg.stopped" ]; then
		rc=stopped
	elif [ $rc != 0 ] && [ $keep_going = 0 ] && [ ! -f "$root/stopped-by" ] && does_not_build "$LOG"; then
		stop_others "$leg"
	fi
	echo "$rc $(( $(date +%s) - t0 )) $limit" > "$root/$leg.rc"
}

# Seconds a leg may run, started at $2: its cap, cut to what is left of the
# budget less the kill grace, and less the time perf keeps for itself after
# verify. Under 1: no time left, the leg does not start.
leg_limit() {
	local leg=$1 now=$2 cap left
	case $leg in
	verify|perf) cap=$budget ;;
	mutation) cap=$(( LEG_CAP + (FULL_MUTATION_CAP - LEG_CAP) * mut_count / mut_total )) ;;
	*) cap=$LEG_CAP ;;
	esac
	left=$(( deadline - now - KILL_GRACE ))
	[ "$leg" != perf ] && [ $perf = 1 ] && left=$(( left - PERF_RESERVE ))
	[ $left -lt $cap ] && cap=$left
	echo $cap
}

# Did the leg whose .rc line is "rc secs limit" run out of time? A failure in
# its last second is still a FAIL: only timeout's own exits (124 after TERM,
# 137 after KILL) count.
timed_out() {
	case $1 in 124|137) [ "$2" -ge "$3" ] ;; *) false ;; esac
}

# The base binary is built here: the mirrors have no .git to build it from.
if [ $ab = 1 ] || [ $perf = 1 ]; then
	basebin=$(cd scripts && python3 -c "import bench, sys; print(bench.build_ref(sys.argv[1]))" "$base") || exit 2
fi
[ $ab = 1 ] && legs="$legs ab"
[ $perf = 1 ] && legs="$legs perf"
rm -f "$root"/*.rc "$root"/*.pid "$root"/*.stopped "$root/stopped-by"

echo "gates: tree ${tree:0:12} = HEAD $(git rev-parse --short HEAD)$(git diff --quiet HEAD && echo '' || echo ' + uncommitted'), base $(git rev-parse --short "$base"), budget ${budget}s, mirrors in $root"
pids=()
for l in $legs; do
	case $l in verify|perf) ;; *) run_leg "$l" & pids+=($!) ;; esac
done
wait "${pids[@]}"
for l in verify perf; do
	case " $legs " in *" $l "*) run_leg "$l" ;; esac
done

fail=0
printf '%-9s %-7s %5s  %s\n' leg result secs log
for l in $legs; do
	read -r rc secs limit < "$root/$l.rc"
	res=PASS
	[ "$rc" = 0 ] || { res=FAIL; fail=1; }
	timed_out "$rc" "$secs" "$limit" && res=TIMEOUT
	[ "$rc" = stopped ] && res=STOPPED
	[ $res = PASS ] && [ -f "$root/$l.log.retry" ] && res=FLAKY
	note=""
	[ "$l" = mutation ] && note=" ($(grep -c '^=== ' "$root/$l.log" || true) of $mut_total bug files; CI replays all)"
	printf '%-9s %-7s %5s  %s%s\n' "$l" "$res" "$secs" "$root/$l.log" "$note"
done
for l in $legs; do
	read -r rc secs limit < "$root/$l.rc"
	[ "$rc" = 0 ] || [ "$rc" = stopped ] && continue
	if timed_out "$rc" "$secs" "$limit"; then
		# A hang prints no error line: show where the log stopped.
		echo; echo "--- $l: TIMEOUT after ${secs}s (limit ${limit}s); last lines of $root/$l.log"
		tail -n 15 "$root/$l.log"
		continue
	fi
	echo; echo "--- $l: last matching lines of $root/$l.log"
	grep -nE '(error|warning):|Error|FAIL|failed|SURVIVED|^DIFF|^  (exit|stdout|stderr|dump):|WARNING: ThreadSanitizer|ERROR SUMMARY: [1-9]|definitely lost: [1-9]|Assertion|not self-contained|lint-arch:|do not apply|not a commit|trees bad|checked nothing|^[0-9]+: ' \
		"$root/$l.log" | grep -vE '^[0-9]+:(cc|gcc|clang)( |$)' | tail -25
done
echo
if [ $fail = 0 ]; then
	case "$legs " in "$ALL_LEGS "*) full=1 ;; *) full=0 ;; esac
	if [ $full = 1 ] && [ -n "$tree" ]; then
		{ echo "gates: PASS tree ${tree:0:12} HEAD $(git rev-parse --short HEAD) at $(date -Is)"
		  echo "legs: $legs$([ $full_mutation = 1 ] && echo ' (full mutation)')"
		  grep -l RETRIED "$root"/*.retry 2>/dev/null | sed 's|.*/|flaky: |'; } > "$stamp"
	fi
	echo "gates: PASS ($(( $(date +%s) - t_start ))s)"
else
	[ -f "$root/stopped-by" ] && echo "gates: $(cat "$root/stopped-by") does not build, so the rest was stopped (--keep-going runs it)"
	echo "gates: FAIL ($(( $(date +%s) - t_start ))s)"
fi
exit $fail
