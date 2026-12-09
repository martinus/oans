#!/usr/bin/env bash
# One command to (re)record the oans demo GIF, fully automatically.
#
# It runs in the directory you start it from; the paths it shows while hashing
# start there, so pick one outside your home directory, e.g.:
#
#   mkdir -p /var/tmp/oans-demo && cd /var/tmp/oans-demo && \
#     DEMO_SOURCE=~/.rustup:~/.cargo:~/src/linux record.sh   # -> ./demo.gif
#
# DEMO_SOURCE copies real trees (see setup.sh); without it a generated tree is
# used. The film is two runs of the same command, each on a cold page cache.
#
#   DEMO_DIR=/srv/demo record.sh   # or force the work dir explicitly
#   OUT=~/oans.gif        record.sh # choose the output path
#   KEEP=1                record.sh # keep the generated dataset
#
# Publishing: never commit the GIF, every re-recording would stay in the git
# history. Drag it into any GitHub issue or PR comment (GitHub hosts it as a
# user attachment; there is no API for that upload), post the comment, and put
# the https://github.com/user-attachments/assets/... URL it shows into the
# README's <img src>. GitHub rejects AVIF attachments, and an MP4 does not
# autoplay in a README, so it stays a GIF.
#
# Picks VHS if installed (highest quality), else asciinema + agg. The work dir
# must be on btrfs/xfs so the dedupe is real. No root needed — you dedupe files
# you own. WARNING: it creates/removes a ./tree and ./demo.hash* here, so run it
# from a scratch directory.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../.." && pwd)"
WORK="${DEMO_DIR:-$PWD}"
OUT="${OUT:-$WORK/demo.gif}"
FONT="${FONT:-IosevkaTerm Nerd Font}"   # used only by the asciinema+agg fallback
FPS="${DEMO_FPS:-5}"         # frame rate of the final GIF (VHS records at 10)
COLORS="${DEMO_COLORS:-128}"  # palette size of the final GIF

# Build oans if needed and expose it on PATH for the recording — without copying
# the binary into the work dir, so we never risk deleting your real ./oans.
if [ ! -x "$repo/oans" ]; then
  echo "building oans ..."; make -C "$repo" -j"$(nproc)"
fi
export OANS_BIN_DIR="$repo"

"$here/setup.sh" "$WORK"

if command -v vhs >/dev/null; then
  echo "recording with vhs ..."
  ( cd "$WORK" && vhs "$here/demo.tape" )   # writes demo.gif at the tape's framerate
  [ "$WORK/demo.gif" -ef "$OUT" ] 2>/dev/null || mv -f "$WORK/demo.gif" "$OUT"
elif command -v asciinema >/dev/null && command -v agg >/dev/null; then
  echo "recording with asciinema + agg ..."
  # Force v2 (agg can't read asciinema 3.x's default v3) and pin the size so the
  # GIF dimensions are deterministic even when run headless / in CI.
  ( cd "$WORK" && asciinema rec --overwrite -f asciicast-v2 --window-size 100x30 \
      --command "bash '$here/play.sh'" demo.cast )
  agg --font-family "$FONT" --font-size 22 --theme dracula --speed 1.0 \
      "$WORK/demo.cast" "$OUT"
else
  echo "error: need either 'vhs', or 'asciinema' + 'agg'." >&2
  echo "  Fedora:  sudo dnf install vhs ttyd      # ffmpeg already present" >&2
  echo "  or:      pipx install asciinema ; cargo install agg" >&2
  exit 1
fi

# Shrink the GIF: resample to $FPS and map every frame onto one $COLORS-colour
# palette without dithering, then let gifsicle drop unchanged pixels. 5 fps and
# 128 colours took the 15 GB demo from 6.3 to 2.8 MB with the same colours.
# Fewer colours do not pay: at 64 Dracula's purple and green turned grey, and
# gifsicle's --colors 32 / --lossy made grey text brown and left ghost text.
if command -v ffmpeg >/dev/null; then
  ffmpeg -v error -y -i "$OUT" -vf "fps=$FPS,split[a][b];[a]palettegen=max_colors=$COLORS:stats_mode=full[p];[b][p]paletteuse=dither=none:diff_mode=rectangle" \
    "$OUT.tmp.gif" && mv -f "$OUT.tmp.gif" "$OUT" || rm -f "$OUT.tmp.gif"
fi
if command -v gifsicle >/dev/null; then
  gifsicle -O3 "$OUT" -o "$OUT.tmp" 2>/dev/null && mv -f "$OUT.tmp" "$OUT" || rm -f "$OUT.tmp"
else
  echo "note: install gifsicle to shrink the GIF." >&2
fi

# Tidy up the dataset (keep the gif).
if [ "${KEEP:-0}" != 1 ]; then
  rm -rf "$WORK/tree"; rm -f "$WORK"/demo.hash* "$WORK/demo.cast"
fi

echo "wrote $OUT ($(du -h "$OUT" | cut -f1))"
echo "to publish: drag it into a GitHub issue or PR comment, post it, and put the"
echo "user-attachments URL into README.md's <img src> (do not commit the GIF)."
