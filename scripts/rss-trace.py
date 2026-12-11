#!/usr/bin/env python3
"""Run a command and trace its memory over time, to tell which phase sets the peak.

    scripts/rss-trace.py [-i SECONDS] [-o TRACE.tsv] [--mark REGEX] -- CMD ARGS...

Samples the child's VmRSS (and RssAnon/RssFile) every `-i` seconds (default
0.5) from /proc/<pid>/status, timestamps each stderr line matching `--mark`
(default `^scan-stats: consumer`, printed at the end of the scan with
DUPEREMOVE_SCAN_STATS=1), and prints one summary line:

    TRACE wall=… user=… sys=… maxrss_mb=… peak_at=…s marks=[…] phase_peaks=[…]

`maxrss_mb` is the kernel's `ru_maxrss` from `wait4()`, the figure
`/usr/bin/time -v` prints as "Maximum resident set size"; `read_mb` and
`write_mb` are its `ru_inblock`/`ru_oublock` (bytes that reached the block
layer; a write the page cache absorbed before exit counts when written back). `phase_peaks` is the
highest sampled VmRSS before the first mark and after it (scan vs. the rest:
report, dedupe, close). The child's stdout goes to `--stdout` (default
/dev/null); its stderr is passed through to `--stderr` (default: discarded but
marks). `-o` writes every sample as `t_s rss_mb anon_mb file_mb`.

Needs nothing but the standard library. Linux only (/proc).
"""

import argparse
import os
import re
import select
import subprocess
import sys
import threading
import time


def read_status(pid):
    out = {}
    try:
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                k, _, v = line.partition(":")
                if k in ("VmRSS", "RssAnon", "RssFile", "VmHWM"):
                    out[k] = int(v.split()[0]) / 1024.0
    except (FileNotFoundError, ProcessLookupError):
        pass
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("-i", "--interval", type=float, default=0.5)
    ap.add_argument("-o", "--out", help="write every sample to this TSV")
    ap.add_argument("--mark", default=r"^scan-stats: consumer", help="stderr lines to timestamp")
    ap.add_argument("--stdout", default="/dev/null")
    ap.add_argument("--stderr", default=None, help="file for the child's stderr")
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    cmd = a.cmd[1:] if a.cmd and a.cmd[0] == "--" else a.cmd
    if not cmd:
        ap.error("no command")

    mark = re.compile(a.mark)
    out = open(a.stdout, "wb")
    t0 = time.monotonic()
    p = subprocess.Popen(cmd, stdout=out, stderr=subprocess.PIPE)
    # Sleep on a pidfd, not a fixed interval: it wakes at the child's exit, so
    # `wall` is exact rather than rounded up to the next sample.
    pidfd = os.pidfd_open(p.pid)
    marks = []
    errf = open(a.stderr, "w") if a.stderr else None

    def pump():
        for raw in p.stderr:
            line = raw.decode(errors="replace")
            if errf:
                errf.write(line)
            if mark.search(line):
                marks.append((time.monotonic() - t0, line.strip()[:60]))

    th = threading.Thread(target=pump, daemon=True)
    th.start()
    samples = []
    while True:
        res = os.wait4(p.pid, os.WNOHANG)
        if res[0] == p.pid:
            status, ru = res[1], res[2]
            break
        st = read_status(p.pid)
        if st:
            samples.append((time.monotonic() - t0, st.get("VmRSS", 0),
                            st.get("RssAnon", 0), st.get("RssFile", 0)))
        select.select([pidfd], [], [], a.interval)
    wall = time.monotonic() - t0
    p.returncode = os.waitstatus_to_exitcode(status)
    th.join(timeout=5)
    if errf:
        errf.close()
    if a.out:
        with open(a.out, "w") as f:
            for s in samples:
                f.write("%.2f\t%.1f\t%.1f\t%.1f\n" % s)
    peak = max(samples, key=lambda s: s[1]) if samples else (0, 0, 0, 0)
    first_mark = marks[0][0] if marks else None
    before = max((s[1] for s in samples if first_mark is None or s[0] <= first_mark), default=0)
    after = max((s[1] for s in samples if first_mark is not None and s[0] > first_mark), default=0)
    print("TRACE rc=%d wall=%.2f user=%.2f sys=%.2f maxrss_mb=%.0f read_mb=%.0f write_mb=%.0f "
          "peak_at=%.1fs "
          "anon_at_peak=%.0f file_at_peak=%.0f first_mark=%s phase_peaks=[before %.0f, after %.0f]"
          % (p.returncode, wall, ru.ru_utime, ru.ru_stime, ru.ru_maxrss / 1024.0,
             ru.ru_inblock / 2048.0, ru.ru_oublock / 2048.0,
             peak[0], peak[2], peak[3],
             "%.1fs" % first_mark if first_mark is not None else "-", before, after))
    sys.exit(0 if p.returncode == 0 else 1)


if __name__ == "__main__":
    main()
