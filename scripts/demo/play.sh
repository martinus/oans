#!/usr/bin/env bash
# The oans demo SCREENPLAY — this is "what the GIF shows", top to bottom.
# Run it standalone to preview, or let record.sh record it (asciinema+agg path).
#
# Expects the current directory to be the work dir prepared by setup.sh, holding
# the freshly-built ./oans binary and the ./tree dataset.
set -u
# Use the oans exposed by record.sh (falls back to ./oans for standalone preview).
export PATH="${OANS_BIN_DIR:-$PWD}:$PATH"

# Echo a command as if it were typed (green prompt), pause, then run it. LEAD is
# the pause before running; GAP is the reading pause after it finishes.
run() {
  printf '\033[38;5;114m$\033[0m %s\n' "$*"
  sleep "${LEAD:-1.2}"
  "$@"
  echo
  sleep "${GAP:-4}"
}

# Drop the page cache so each run reads cold from disk (passwordless
# `sudo -n tee /proc/sys/vm/drop_caches`, as in setup.sh; best-effort).
drop_caches() {
  sync
  echo 3 | sudo -n tee /proc/sys/vm/drop_caches >/dev/null 2>&1 || true
}

clear

# 1) First run: scan, hash and dedupe the tree, live progress, then the summary.
drop_caches
run oans -dr --hashfile=demo.hash tree

# 2) The same command again, cold cache again: every file is unchanged, so the
#    run only walks the tree and has nothing to hash or dedupe.
drop_caches
GAP=8 run oans -dr --hashfile=demo.hash tree
