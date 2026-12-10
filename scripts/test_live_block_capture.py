#!/usr/bin/env python3
"""Tests for live-block-capture.py and the emulator it shares with
tests/integration/test_progress_tty.py (vtscreen.py).

    python3 scripts/test_live_block_capture.py      # also in `make lint`

The emulator cases replay byte sequences shaped like oans's redraw
(`progress_home()`, `render_at()`). The capture cases run a stand-in child on
a real pty, and one short `oans -r` on a tree under ~/.itest-scratch, skipped
when there is no build or no scratch.
"""

import contextlib
import importlib.util
import io
import os
import re
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("live_block_capture",
                                               HERE / "live-block-capture.py")
lbc = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(lbc)
vtscreen = lbc.vtscreen


def screen(data, cols=20, rows=6, chunks=None):
    s = vtscreen.Screen(cols, rows)
    for part in (chunks or [data]):
        s.feed(part)
    s.finish()
    return s


class Emulator(unittest.TestCase):
    def test_cursor_up_redraws_the_block_in_place(self):
        # A three-line block, homed (ESC[3A CR) and redrawn shorter: each
        # line erases its tail (ESC[K) and ESC[J drops the rows left below.
        s = screen(b"msg\n\x1b[Kstage one\n\x1b[Kbar 10%\n\x1b[Krow\n"
                   b"\x1b[3A\r\x1b[Kstage\n\x1b[J")
        self.assertEqual(["msg", "stage", "", "", "", ""], s.text())

    def test_erase_line_keeps_the_head(self):
        s = screen(b"abcdef\rab\x1b[K\n")
        self.assertEqual("ab", s.text()[0])

    def test_erase_screen_and_position(self):
        s = screen(b"x\ny\n\x1b[2J\x1b[2;3Hz")
        self.assertEqual(["", "  z", "", "", "", ""], s.text())

    def test_a_long_line_wraps_on_write(self):
        s = screen(b"0123456789AB\n", cols=10)
        self.assertEqual(["0123456789", "AB"], s.text()[:2])
        # Exactly the width and a newline: one row, as on a terminal.
        s = screen(b"0123456789\nnext", cols=10)
        self.assertEqual(["0123456789", "next"], s.text()[:2])

    def test_scrolling_keeps_the_scrollback(self):
        s = screen(b"1\n2\n3\n4", rows=3)
        self.assertEqual(["1"], s.scrollback)
        self.assertEqual(["1", "2", "3", "4"], s.lines())

    def test_braille_is_one_column_even_cut_between_chunks(self):
        bar = "[⣿⣷·]".encode()       # [⣿⣷·]
        s = screen(None, chunks=[bar[:3], bar[3:5], bar[5:]])
        self.assertEqual("[⣿⣷·]", s.text()[0])
        self.assertEqual("]", s.grid[0][4][0])

    def test_an_escape_cut_between_chunks_waits(self):
        s = screen(None, chunks=[b"ab\n\x1b[", b"1", b"Ac"])
        self.assertEqual("c", s.grid[0][0][0], s.text())   # moved up, then wrote

    def test_colours_stay_on_their_cells(self):
        s = screen(b"\x1b[1m\x1b[32mok\x1b[0m \x1b[38;5;208mx\x1b[39;2my")
        fg, _, bold = s.grid[0][0][1][:3]
        self.assertEqual((2, True), (fg, bold))
        self.assertEqual(vtscreen.DEFAULT, s.grid[0][2][1])
        self.assertEqual(208, s.grid[0][3][1][0])
        self.assertEqual((None, True), (s.grid[0][4][1][0], s.grid[0][4][1][3]))

    def test_on_home_sees_the_whole_frame(self):
        s = vtscreen.Screen(20, 4)
        seen = []
        s.on_home = lambda: seen.append(s.text()[:2])
        s.feed(b"frame 1\nrow 1\n\x1b[2A\rframe 2\nrow 2\n")
        self.assertEqual([["frame 1", "row 1"]], seen)

    def test_cursor_show_hide_and_control_bytes_draw_nothing(self):
        s = screen(b"\x1b[?25la\x07\x1bZb\x1b[?25h")
        self.assertEqual("ab", s.text()[0])


class OansArgs(unittest.TestCase):
    def test_roots_dedupe_and_hashfile(self):
        self.assertEqual((["t1", "t2"], True, "h.db"),
                         lbc.parse_oans_args(["-rd", "-b", "4096", "t1",
                                              "--hashfile=h.db", "t2"]))
        self.assertEqual((["t"], False, "x"),
                         lbc.parse_oans_args(["--hashf", "x", "-b4096", "t"]))
        self.assertEqual((["-d"], False, None),
                         lbc.parse_oans_args(["--", "-d"]))
        self.assertEqual(([], True, None),
                         lbc.parse_oans_args(["-qvd", "--io-threads", "4"]))
        self.assertEqual((["t"], False, None),
                         lbc.parse_oans_args(["--quiet", "t"]))

    def test_dedupe_only_inside_the_scratch(self):
        scratch = lbc.bench.SCRATCH.expanduser().resolve()
        self.assertTrue(lbc.inside_scratch(str(scratch / "tree")))
        self.assertFalse(lbc.inside_scratch(str(scratch)))
        self.assertFalse(lbc.inside_scratch(str(scratch / ".." / "git")))
        for roots in ([str(Path.home())], ["-"], []):
            with self.assertRaises(SystemExit, msg=roots):
                lbc.check_roots(roots, True, None)
        lbc.check_roots([str(scratch / "no-such-tree")], True, None)


class Rendering(unittest.TestCase):
    def run_of(self, data, cols=30, rows=4):
        s = screen(data, cols, rows)
        return [((cols, rows), 0, [lbc.Frame(0.5, s.snapshot()),
                                   lbc.Frame(1.0, s.snapshot(), final=True)])]

    def test_html_escapes_names_and_keeps_colours(self):
        page = lbc.render_html(self.run_of(b"\x1b[32m<b>&\x1b[0m"),
                               ["-r", "a<\x1b>b"], "/x/oans")
        self.assertIn('<span style="color:#8ae234">&lt;b&gt;&amp;</span>', page)
        self.assertIn("a&lt;\\x1b&gt;b", page)
        self.assertNotIn("\x1b", page)
        self.assertNotIn("<b>", page)

    def test_html_keeps_a_blank_first_row(self):
        page = lbc.render_html(self.run_of(b"\nstage"), ["-r"], "oans")
        self.assertIn('ch">\n\nstage</pre>', page)

    def test_text_header_is_the_terminal_width(self):
        text = lbc.render_text(self.run_of(b"\nstage\n")).splitlines()
        self.assertEqual(30, len(text[0]))
        self.assertTrue(text[0].startswith("== 30x4 frame 1/1 t=0.50s "), text[0])
        self.assertEqual(["", "stage"], text[1:3])
        self.assertIn("final t=1.00s exit 0", text[3])

    def test_sample_keeps_the_first_and_the_final(self):
        frames = list(range(10))
        self.assertEqual([0, 3, 6, 9], lbc.sample(frames, 4))
        self.assertEqual([9], lbc.sample(frames, 1))
        self.assertEqual(frames, lbc.sample(frames, None))


# Draws frames the way oans does: home, then line by line, one write each.
# No gap reaches QUIET_S, so only the snapshot before a home keeps them whole:
# one taken at any other read lands between a frame's two lines.
CHILD = r"""
import os, sys, time
cols, rows = os.get_terminal_size(1)
print(f"size {cols}x{rows}", flush=True)
for i in range(20):
    if i:
        sys.stdout.write("\x1b[2A\r")
    sys.stdout.write(f"\x1b[Kframe {i}\n"); sys.stdout.flush()
    time.sleep(0.01)
    sys.stdout.write(f"\x1b[Krow {i}\n"); sys.stdout.flush()
    time.sleep(0.02)
sys.exit(3)
"""


class Capture(unittest.TestCase):
    def test_frames_are_whole_and_the_status_is_the_childs(self):
        status, frames = lbc.capture([sys.executable, "-c", CHILD], 50, 8, 0.1)
        self.assertEqual(3, status)
        texts = [f.cells for f in frames]
        self.assertTrue(frames[-1].final)
        self.assertEqual(len(texts), len(set(texts)), "a repeated frame was kept")
        seen = set()
        for f in frames:
            rows = ["".join(c for c, _ in r).rstrip() for r in f.cells]
            self.assertEqual("size 50x8", rows[0])
            m = re.fullmatch(r"frame (\d)", rows[1])
            if m:       # never frame N over row N-1: a torn frame
                self.assertEqual(f"row {m.group(1)}", rows[2], rows)
                seen.add(m.group(1))
        self.assertGreaterEqual(len(seen), 3, [f.t for f in frames])

    def test_a_screen_that_stands_still_is_one_frame(self):
        status, frames = lbc.capture(
            [sys.executable, "-c", "import time; print('still'); time.sleep(0.4)"],
            50, 8, 0.05)
        self.assertEqual(0, status)
        self.assertEqual([True], [f.final for f in frames])


class RealCapture(unittest.TestCase):
    """One short `oans -r` on a pty: the block's thread header shows up."""

    def test_oans_scan(self):
        binary = os.environ.get("DUPEREMOVE", str(lbc.REPO / "oans"))
        scratch = lbc.bench.SCRATCH.expanduser()
        if not os.access(binary, os.X_OK):
            self.skipTest(f"no build at {binary}")
        if not scratch.is_dir() or lbc.bench.fs_type(scratch) in lbc.bench.MEMORY_FS:
            self.skipTest(f"no scannable {scratch}")
        work = tempfile.mkdtemp(prefix="live-block-capture.", dir=scratch)
        self.addCleanup(shutil.rmtree, work, True)
        tree = Path(work, "tree")
        tree.mkdir()
        for i in range(6):
            (tree / f"f{i}.bin").write_bytes(os.urandom(256 * 1024))
        out = io.StringIO()
        env = {"DUPEREMOVE_HASH_AWAIT_FRAME": "1"}
        argv = ["--oans", binary, "--size", "80x24", "--every", "0", "--text",
                "--", "-r", "--hashfile", str(Path(work, "h.db")), str(tree)]
        old = {k: os.environ.get(k) for k in env}
        os.environ.update(env)
        try:
            with contextlib.redirect_stdout(out), \
                 contextlib.redirect_stderr(io.StringIO()):
                status = lbc.main(argv)
        except OSError as e:            # a binary mid-link under make -j
            self.skipTest(f"{binary}: {e}")
        finally:
            for k, v in old.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v
        text = out.getvalue()
        self.assertEqual(0, status, text)
        self.assertRegex(text, r"(?m)^== 80x24 frame 1/\d+ ")
        self.assertRegex(text, r"(?m)^\d+ threads?:", text)
        self.assertRegex(text, r"(?m)^== 80x24 final .* exit 0 =+$")
        self.assertNotIn("\x1b", text)


if __name__ == "__main__":
    unittest.main()
