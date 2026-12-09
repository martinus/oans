# oans demo — VHS screenplay (https://github.com/charmbracelet/vhs).
# Rendered by record.sh, which runs `vhs` from a work dir containing ./oans and
# ./tree. VHS is the highest-quality path (real typing, window chrome, exact
# timing). To render by hand:  cd <workdir> && vhs /path/to/demo.tape
#
# VHS emits the GIF at 10 fps; record.sh then resamples it to 5 fps on a
# 128-colour palette and optimizes it with gifsicle.
Output demo.gif

Set Shell bash
Set FontFamily "IosevkaTerm Nerd Font"
Set FontSize 20
Set Width 1280
Set Height 860
Set Padding 24
Set Theme "Dracula"
Set WindowBar Colorful
Set BorderRadius 10
Set TypingSpeed 55ms
Set Framerate 10   # matches oans's ~10Hz progress redraw (every distinct state, no waste)

# Put oans on PATH (exposed by record.sh) without filming the plumbing. `dc`
# drops the page cache so each run reads cold from disk (passwordless
# `sudo -n tee /proc/sys/vm/drop_caches`, as in setup.sh; best-effort), then
# erases its own command line so the film shows no trace of it.
Hide
Type "export PATH=${OANS_BIN_DIR:-$PWD}:$PATH; dc() { sync; echo 3 | sudo -n tee /proc/sys/vm/drop_caches >/dev/null 2>&1; printf '\e[1A\e[2K'; }; clear"
Enter
Show

Sleep 1s

# 1) First run, cold cache: scan, hash and dedupe the tree, live progress,
#    then the summary. Each run waits for the shell prompt rather than a fixed
#    sleep, so this stays correct however long the tree takes to scan.
Hide
Type "dc"
Enter
Wait
Show
Type "oans -dr --hashfile=demo.hash tree"
Sleep 500ms
Enter
Wait@600s
Sleep 4s

# 2) The same command again, cold cache again: every file is unchanged, so the
#    run only walks the tree and has nothing to hash or dedupe. The `echo`
#    leaves an empty line between the two runs.
Hide
Type "dc; echo"
Enter
Wait
Show
Type "oans -dr --hashfile=demo.hash tree"
Sleep 500ms
Enter
Wait@600s
Sleep 8s
