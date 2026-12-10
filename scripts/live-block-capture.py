#!/usr/bin/env python3
"""Capture oans's live progress block on a pty and render the frames.

    scripts/live-block-capture.py [--oans ./oans] [--size 120x50,80x24]
        [--every 0.5] [--frames N] [--html out.html] [--text] -- <oans args...>

A layout change to the block is settled on captured frames the user approves
(`.claude/rules/live-block.md`): this is that capture. It runs oans once per
size on a pty of that size, replays the output through `vtscreen.py` (the
emulator `tests/integration/test_progress_tty.py` uses) and keeps a snapshot
of the screen every `--every` seconds (0: at every redraw), plus the final
screen.

    # Both sizes the rule asks for, as HTML for the user, and text to read.
    scripts/live-block-capture.py --html ~/live-block.html --text -- \\
        -dr --hashfile ~/.itest-scratch/lb.hash ~/.itest-scratch/lb-tree

    # A slow scan with every worker row on screen: environment variables pass
    # through, so test hooks work (DUPEREMOVE_HASH_AWAIT_FRAME, see
    # `.claude/rules/live-block.md`; DUPEREMOVE_DEDUPE_DELAY_MS slows dedupe).
    DUPEREMOVE_HASH_AWAIT_FRAME=1 scripts/live-block-capture.py --size 80x24 \\
        --every 0.1 --text -- -r ~/.itest-scratch/lb-tree

Output:
  --text   each frame as plain text under a header line as wide as the
           terminal (size, frame number, time), trailing blank rows cut; the
           default when --html is not given.
  --html   one self-contained page: the sizes side by side, each one's frames
           in order, colours kept, on a dark terminal background.

A snapshot is taken at the first redraw after its time comes up, just before
the block homes (`ESC[nA`), so it holds one whole frame: stdout is line
buffered on a tty and a frame arrives in many writes. With no redraw (a
plain message stream, the partial-mode search bar) it is taken once the pty
has been quiet for 50 ms. A frame equal to the one before is dropped. A
frame shorter than `--every` can fall between two snapshots: the block a
fast scan draws once before its closing frame lived 4 ms; `--every 0` keeps
it.

Every size starts from the same state: with --hashfile in the oans arguments
and more than one size, the hashfile is copied before the first run and put
back before each later one; with -d, each root is reflink-copied first and
restored the same way, so the 80x24 run has duplicates left to dedupe.

Guards: a root on tmpfs is refused (oans refuses it too; /tmp is one), and
-d only runs on roots strictly inside ~/.itest-scratch, given on the command
line (a bare `--hashfile` replay would dedupe the roots stored in it, `-`
reads them from stdin); the same check as `scripts/bench.py`'s.

Exits with oans's status (the first size's that was not 0; 128+N for a
signal). Ctrl+C stops oans with SIGINT, then SIGKILL after 3 s.
"""

import argparse
import fcntl
import html
import importlib.util
import os
import select
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
sys.path.insert(0, str(REPO / "tests" / "integration"))

import vtscreen  # noqa: E402  (needs the sys.path insert above)

_spec = importlib.util.spec_from_file_location("bench", HERE / "bench.py")
bench = importlib.util.module_from_spec(_spec)
sys.modules["bench"] = bench        # dataclasses looks its module up there
_spec.loader.exec_module(bench)

QUIET_S = 0.05          # no output this long: no redraw is coming
KILL_AFTER_S = 3.0


# --------------------------------------------------------------------------- #
# The oans command line: roots, -d, --hashfile.
# --------------------------------------------------------------------------- #
def _long_name(word):
    """The option a `--word` names, as getopt_long reads it: exact, or the one
    option it is a prefix of. None if it names none or several."""
    if word in bench.OANS_LONG:
        return word
    hits = [n for n in bench.OANS_LONG if n.startswith(word)]
    return hits[0] if len(hits) == 1 else None


def parse_oans_args(argv):
    """(roots, dedupes, hashfile) of an oans command line, walked as its
    getopt_long would (options and roots in any order, `--` ends options).
    An option oans does not know is left for oans to refuse."""
    roots, dedupe, hashfile = [], False, None
    it = iter(argv)
    for a in it:
        if a == "--":
            roots.extend(it)
            break
        if a.startswith("--"):
            word, eq, value = a[2:].partition("=")
            name = _long_name(word)
            if name and bench.OANS_LONG[name] and not eq:
                value = next(it, None)
            if name == "hashfile":
                hashfile = value
        elif a.startswith("-") and a != "-":
            for i, ch in enumerate(a[1:], 1):
                j = bench.OANS_SHORT.find(ch)
                if ch == ":" or j < 0:
                    continue
                dedupe |= ch == "d"
                if bench.OANS_SHORT[j + 1:j + 2] == ":":
                    if i == len(a) - 1:
                        next(it, None)
                    break       # the rest of the word, or the next, is its value
        else:
            roots.append(a)
    return roots, dedupe, hashfile


def inside_scratch(path):
    """Strictly inside ~/.itest-scratch: never the user's own data, and not
    the scratch itself, where the integration suite's trees live."""
    tree = Path(os.path.expanduser(path)).resolve()
    scratch = bench.SCRATCH.expanduser().resolve()
    return tree != scratch and tree.is_relative_to(scratch)


def check_roots(roots, dedupe, hashfile):
    """Exit unless oans may run on these roots."""
    for r in roots:
        if r != "-" and os.path.exists(r):
            bench.require_scannable(Path(r))
    if not dedupe:
        return
    if not roots:
        sys.exit("error: -d with no roots would dedupe the roots stored in "
                 f"{hashfile or 'the hashfile'}; name them, inside "
                 f"{bench.SCRATCH}")
    bad = [r for r in roots if r == "-" or not inside_scratch(r)]
    if bad:
        sys.exit("error: -d runs only on roots strictly inside "
                 f"{bench.SCRATCH}, never on your own data: "
                 + " ".join(_display(shlex.quote(r)) for r in bad))


def _display(s):
    """`s` with control characters as \\xNN, as oans's path_for_display()
    prints them (`.claude/rules/untrusted-names.md`)."""
    return "".join(f"\\x{ord(c):02x}" if ord(c) < 0x20 or 0x7f <= ord(c) < 0xa0
                   else c for c in s)


class StartState:
    """Puts the hashfile, and with -d the roots, back to how they were before
    the first run, so every size captures the same work."""

    def __init__(self, roots, dedupe, hashfile):
        self.dirs = []
        self.hashfile = hashfile
        self.saved_hashfile = None
        self.roots = [Path(r) for r in roots] if dedupe else []
        self.saved_roots = []
        if hashfile and os.path.exists(hashfile):
            d = tempfile.mkdtemp(prefix=".live-block-capture.",
                                 dir=os.path.dirname(os.path.abspath(hashfile)))
            self.dirs.append(d)
            self.saved_hashfile = os.path.join(d, "hashfile")
            bench.copy_hashfile(hashfile, self.saved_hashfile)
        if self.roots:
            d = tempfile.mkdtemp(prefix=".live-block-capture.",
                                 dir=bench.SCRATCH.expanduser().resolve())
            self.dirs.append(d)
            for i, r in enumerate(self.roots):
                dst = os.path.join(d, str(i))
                subprocess.run(["cp", "-a", "--reflink=always", "--", str(r), dst],
                               check=True)
                self.saved_roots.append(dst)

    def restore(self):
        if self.hashfile:
            if self.saved_hashfile:
                bench.copy_hashfile(self.saved_hashfile, self.hashfile)
            else:
                bench.remove_hashfile(self.hashfile)
        for r, saved in zip(self.roots, self.saved_roots):
            assert inside_scratch(r)
            if r.is_dir() and not r.is_symlink():
                shutil.rmtree(r)
            else:
                r.unlink(missing_ok=True)
            subprocess.run(["cp", "-a", "--reflink=always", "--", saved, str(r)],
                           check=True)

    def close(self):
        for d in self.dirs:
            shutil.rmtree(d, ignore_errors=True)


# --------------------------------------------------------------------------- #
# The capture.
# --------------------------------------------------------------------------- #
class Frame:
    def __init__(self, t, cells, final=False):
        self.t, self.cells, self.final = t, cells, final


def _status(returncode):
    return 128 - returncode if returncode < 0 else returncode


def capture(argv, cols, rows, every, env=None):
    """Run argv on a cols x rows pty; (exit status, [Frame])."""
    master, slave = os.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    try:
        proc = subprocess.Popen(argv, stdin=slave, stdout=slave, stderr=slave,
                                env=env, start_new_session=True)
    finally:
        os.close(slave)
    screen = vtscreen.Screen(cols, rows)
    frames = []
    t0 = time.monotonic()
    state = {"next": t0 + every, "want": None}

    def take():
        now = time.monotonic()
        snap = screen.snapshot()
        if not frames or frames[-1].cells != snap:
            frames.append(Frame(now - t0, snap))
        state["want"] = None
        if every <= 0:
            state["next"] = now
        while state["next"] < now:
            state["next"] += every

    screen.on_home = lambda: state["want"] is not None and take()
    try:
        while True:
            now = time.monotonic()
            if state["want"] is None and now >= state["next"]:
                state["want"] = now
            if state["want"] is not None:
                # Output, but no redraw: take what is there.
                if now - state["want"] >= max(every, QUIET_S):
                    take()
                    continue
                timeout = QUIET_S
            else:
                timeout = state["next"] - now
            if not select.select([master], [], [], max(timeout, 0))[0]:
                if state["want"] is not None:
                    take()
                continue
            try:
                data = os.read(master, 65536)
            except OSError:                 # EIO: every writer closed the pty
                break
            if not data:
                break
            screen.feed(data)
        status = _status(proc.wait())
    except KeyboardInterrupt:
        _stop(proc)
        raise
    finally:
        os.close(master)
    screen.finish()
    if frames and frames[-1].cells == screen.snapshot():
        frames.pop()
    frames.append(Frame(time.monotonic() - t0, screen.snapshot(), final=True))
    return status, frames


def _stop(proc):
    if proc.poll() is None:
        proc.send_signal(signal.SIGINT)     # oans flushes its batch
        try:
            proc.wait(KILL_AFTER_S)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def sample(frames, n):
    """At most n frames, evenly spread, the first and the final kept."""
    if not n or len(frames) <= n:
        return frames
    if n == 1:
        return frames[-1:]
    last = len(frames) - 1
    return [frames[round(i * last / (n - 1))] for i in range(n)]


def parse_sizes(spec):
    out = []
    for part in spec.split(","):
        try:
            c, r = (int(v) for v in part.lower().split("x"))
        except ValueError:
            raise argparse.ArgumentTypeError(f"{part!r} is not COLSxROWS")
        if not (10 <= c <= 1000 and 3 <= r <= 500):
            raise argparse.ArgumentTypeError(f"{part!r}: out of range")
        out.append((c, r))
    return out


# --------------------------------------------------------------------------- #
# Rendering.
# --------------------------------------------------------------------------- #
def _trimmed(cells):
    """The rows down to the last one with text on it (at least one)."""
    rows = list(cells)
    while len(rows) > 1 and not "".join(ch for ch, _ in rows[-1]).strip():
        rows.pop()
    return rows


def _caption(f, i, n):
    return "final" if f.final else f"frame {i}/{n}"


def render_text(runs):
    """Every run's frames as plain text, each under a header as wide as its
    terminal."""
    out = []
    for (cols, rows), status, frames in runs:
        n = sum(not f.final for f in frames)
        for i, f in enumerate(frames, 1):
            head = (f"== {cols}x{rows} {_caption(f, i, n)} t={f.t:.2f}s"
                    + (f" exit {status}" if f.final else "") + " ")
            out.append(head.ljust(cols, "="))
            for row in _trimmed(f.cells):
                out.append(_display("".join(ch for ch, _ in row)).rstrip())
    return "\n".join(out) + "\n"


# A dark terminal palette: the 16 base colours, then xterm's 256-colour cube.
_BASE16 = ["#2e3436", "#ef5350", "#8ae234", "#fce94f", "#729fcf", "#ce93d8",
           "#4dd0e1", "#d3d7cf", "#555753", "#ff7b72", "#b5f06e", "#fff27a",
           "#9cc2f0", "#e1b3eb", "#87e8f2", "#eeeeec"]
FG, BG = "#d0d0d0", "#16181c"


def _colour(c):
    if c is None or isinstance(c, str):
        return c
    if c < 16:
        return _BASE16[c]
    if c < 232:
        c -= 16
        lv = [0, 95, 135, 175, 215, 255]
        return "#%02x%02x%02x" % (lv[c // 36], lv[c // 6 % 6], lv[c % 6])
    g = 8 + 10 * (c - 232)
    return f"#{g:02x}{g:02x}{g:02x}"


def _style(attr):
    fg, bg, bold, dim, italic, under, rev = attr
    fg, bg = _colour(fg), _colour(bg)
    if rev:
        fg, bg = bg or BG, fg or FG
    css = []
    if fg:
        css.append(f"color:{fg}")
    if bg:
        css.append(f"background:{bg}")
    if bold:
        css.append("font-weight:bold")
    if dim:
        css.append("opacity:.6")
    if italic:
        css.append("font-style:italic")
    if under:
        css.append("text-decoration:underline")
    return ";".join(css)


def _row_html(row):
    out, run, attr = [], [], None
    for ch, a in list(row) + [(None, None)]:
        if a != attr or ch is None:
            if run:
                text = html.escape(_display("".join(run)))
                style = _style(attr)
                out.append(f'<span style="{style}">{text}</span>' if style else text)
            run, attr = [], a
        if ch is not None:
            run.append(ch)
    return "".join(out).rstrip()


_CSS = f"""
:root {{ color-scheme: dark; }}
body {{ background:#0d0f12; color:#c9d1d9; margin:0; padding:16px;
  font:14px/1.4 system-ui, sans-serif; }}
h1 {{ font-size:18px; margin:0 0 4px; }}
.meta {{ color:#8b949e; margin:0 0 16px; }}
.meta code {{ color:#c9d1d9; overflow-wrap:anywhere; }}
.sizes {{ display:flex; gap:24px; align-items:flex-start; overflow-x:auto; }}
.size h2 {{ font-size:15px; margin:0 0 8px; position:sticky; top:0;
  background:#0d0f12; padding:4px 0; }}
figure {{ margin:0 0 14px; }}
figcaption {{ color:#8b949e; font:12px ui-monospace, monospace; margin-bottom:3px; }}
pre.term {{ margin:0; padding:6px 8px; background:{BG}; color:{FG};
  border:1px solid #30363d; border-radius:6px;
  font:13px/1.25 ui-monospace, 'DejaVu Sans Mono', Menlo, Consolas, monospace;
  white-space:pre; box-sizing:content-box; overflow:hidden; }}
.final pre.term {{ border-color:#58a6ff; }}
"""


def render_html(runs, argv, binary):
    cmd = html.escape(_display(shlex.join([binary] + argv)))
    parts = [
        "<!doctype html><html lang=en><head><meta charset=utf-8>",
        '<meta name=viewport content="width=device-width, initial-scale=1">',
        "<title>Live block capture</title>",
        f"<style>{_CSS}</style></head><body>",
        "<h1>Live block capture</h1>",
        f'<p class=meta><code>{cmd}</code><br>'
        f'{html.escape(time.strftime("%Y-%m-%d %H:%M:%S"))}</p>',
        "<div class=sizes>",
    ]
    for (cols, rows), status, frames in runs:
        n = sum(not f.final for f in frames)
        parts.append(f"<section class=size><h2>{cols}x{rows} &middot; "
                     f"{n} frames &middot; exit {status}</h2>")
        for i, f in enumerate(frames, 1):
            body = "\n".join(_row_html(r) for r in _trimmed(f.cells))
            parts.append(
                f'<figure class="{"final" if f.final else "frame"}">'
                f"<figcaption>{_caption(f, i, n)} &middot; t={f.t:.2f}s</figcaption>"
                # The parser drops one newline right after <pre>: this one,
                # not a blank first row of the screen.
                f'<pre class=term style="width:{cols}ch">\n{body}</pre></figure>')
        parts.append("</section>")
    parts.append("</div></body></html>\n")
    return "".join(parts)


# --------------------------------------------------------------------------- #
def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    split = argv.index("--") if "--" in argv else len(argv)
    ours, oans_args = argv[:split], argv[split + 1:]
    ap = argparse.ArgumentParser(
        description="Capture oans's live progress block on a pty.",
        formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    ap.add_argument("--oans", default=os.environ.get("DUPEREMOVE",
                                                     str(REPO / "oans")),
                    help="the binary (default: $DUPEREMOVE, else the repo's ./oans)")
    ap.add_argument("--size", type=parse_sizes, default=parse_sizes("120x50,80x24"),
                    help="COLSxROWS[,...], one run each (default 120x50,80x24)")
    ap.add_argument("--every", type=float, default=0.5,
                    help="seconds between snapshots (default 0.5; 0: every redraw)")
    ap.add_argument("--frames", type=int, help="keep at most N frames per size, "
                    "evenly spread, the first and the final kept")
    ap.add_argument("--html", help="write the frames to this HTML file")
    ap.add_argument("--text", action="store_true",
                    help="print the frames as text (the default without --html)")
    ap.add_argument("--term", default="xterm-256color", help="TERM for oans")
    args = ap.parse_args(ours)
    if args.every < 0:
        ap.error("--every cannot be negative")
    if not oans_args:
        ap.error("no oans arguments: put them after --")

    binary = os.path.abspath(args.oans)
    if not os.access(binary, os.X_OK):
        sys.exit(f"error: {binary} is not an executable; build it (make) or "
                 "pass --oans")
    roots, dedupe, hashfile = parse_oans_args(oans_args)
    check_roots(roots, dedupe, hashfile)
    env = dict(os.environ, TERM=args.term)

    runs, worst = [], 0
    start = StartState(roots, dedupe, hashfile) if len(args.size) > 1 else None
    try:
        for k, (cols, rows) in enumerate(args.size):
            if k and start:
                start.restore()
            status, frames = capture([binary] + oans_args, cols, rows,
                                     args.every, env)
            frames = sample(frames, args.frames)
            print(f"{cols}x{rows}: {len(frames) - 1} frames + final, exit {status}",
                  file=sys.stderr)
            runs.append(((cols, rows), status, frames))
            worst = worst or status
    except KeyboardInterrupt:
        print("interrupted; oans stopped", file=sys.stderr)
        worst = 128 + signal.SIGINT
    finally:
        if start:
            start.close()

    if args.html and runs:
        Path(args.html).write_text(render_html(runs, oans_args, binary),
                                   encoding="utf-8")
        print(f"wrote {args.html}", file=sys.stderr)
    if (args.text or not args.html) and runs:
        sys.stdout.write(render_text(runs))
    return worst


if __name__ == "__main__":
    sys.exit(main())
