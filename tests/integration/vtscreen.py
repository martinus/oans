"""A small VT emulator: replay a terminal byte stream into a screen of cells.

Shared by `test_progress_tty.py` (the final screen of a pty run, as text) and
`scripts/live-block-capture.py` (frames with colours, for a person to look
at). Named so it cannot shadow a stdlib module: an agent's `pty.py` beside its
capture script once replaced `import pty`.

It handles what oans writes to a tty (`src/progress_tty.c`, `src/term.c`) and
a little more, so a capture of a changed layout still renders:

- CR, LF (also as CR LF: the pty's ONLCR), BS, TAB; other C0 bytes are dropped.
- CSI A/B/C/D (cursor up/down/right/left), G (column), H/f (position),
  J and K (erase below/above/all, in line), m (SGR); any other CSI and
  `ESC[?25l`/`h` are consumed and ignored, as are other escapes (`ESC Z`,
  `ESC ( B`); an ESC before a control byte is dropped alone.
- SGR: reset, bold, dim, italic, underline, reverse, 30-37/90-97 and
  40-47/100-107, 38/48 with ;5;n or ;2;r;g;b, 39/49.
- UTF-8, every code point one column wide (as `put_fitted()` counts: the
  braille bar cells, arrows and ticks are); a byte that starts no valid
  character becomes "?".
- Wrap on write: a character written past the last column wraps first, so a
  line of exactly `cols` characters and a newline take one row, as on a real
  terminal (the long routed messages depend on it). LF on the last row
  scrolls the top row into `scrollback`.

Feed it in chunks: an escape or a UTF-8 character cut at a chunk's end waits
for the next one. `on_home`, if set, is called before each cursor-up, the
first thing of every redraw of the block (`progress_home()`), so a caller can
take a snapshot of a whole frame rather than half of one.
"""

import re

_CSI = re.compile(rb"\x1b\[([0-9;?<=>]*)([\x20-\x2f]*)([\x40-\x7e])")
# Any other escape: ESC, intermediates, one final byte (`ESC Z`, `ESC ( B`).
_ESC = re.compile(rb"\x1b[\x20-\x2f]*[\x30-\x7e]")
# An escape cut by the end of a chunk: ESC, then the parameters of a CSI or
# the intermediates of another escape, and no final byte.
_ESC_PREFIX = re.compile(rb"\x1b(\[[0-9;?<=>\x20-\x2f]*|[\x20-\x2f]*)\Z")

# Attributes of a cell: (fg, bg, bold, dim, italic, underline, reverse).
# fg/bg are None (the default), 0-255 (the xterm palette) or "#rrggbb".
DEFAULT = (None, None, False, False, False, False, False)


def _sgr(attr, params):
    """The attribute tuple after one SGR sequence's parameters."""
    fg, bg, bold, dim, italic, under, rev = attr
    ps = [int(p) if p.isdigit() else 0 for p in params.split(";")] \
        if params else [0]
    i = 0
    while i < len(ps):
        p = ps[i]
        if p == 0:
            fg, bg, bold, dim, italic, under, rev = DEFAULT
        elif p == 1:
            bold = True
        elif p == 2:
            dim = True
        elif p == 3:
            italic = True
        elif p == 4:
            under = True
        elif p == 7:
            rev = True
        elif p == 22:
            bold = dim = False
        elif p == 23:
            italic = False
        elif p == 24:
            under = False
        elif p == 27:
            rev = False
        elif 30 <= p <= 37:
            fg = p - 30
        elif 90 <= p <= 97:
            fg = p - 90 + 8
        elif p == 39:
            fg = None
        elif 40 <= p <= 47:
            bg = p - 40
        elif 100 <= p <= 107:
            bg = p - 100 + 8
        elif p == 49:
            bg = None
        elif p in (38, 48):
            colour = None
            if ps[i + 1:i + 2] == [5] and i + 2 < len(ps):
                colour, i = ps[i + 2] & 0xff, i + 2
            elif ps[i + 1:i + 2] == [2] and i + 4 < len(ps):
                r, g, b = (min(v, 255) for v in ps[i + 2:i + 5])
                colour, i = f"#{r:02x}{g:02x}{b:02x}", i + 4
            if p == 38:
                fg = colour
            else:
                bg = colour
        i += 1
    return (fg, bg, bold, dim, italic, under, rev)


def _utf8_len(b0):
    return 1 if b0 < 0x80 else 2 if b0 < 0xE0 else 3 if b0 < 0xF0 else 4


class Screen:
    """`rows` x `cols` cells, each a (char, attr) pair, plus the scrollback."""

    def __init__(self, cols, rows):
        self.cols, self.rows = cols, rows
        self.grid = [self._blank_row() for _ in range(rows)]
        self.scrollback = []            # rows scrolled off the top, as text
        self.cy = self.cx = 0
        self.attr = DEFAULT
        self.on_home = None
        self._pending = b""

    def _blank_row(self):
        return [(" ", DEFAULT)] * self.cols

    def _newline(self):
        self.cy += 1
        if self.cy >= self.rows:
            self.scrollback.append(_row_text(self.grid[0]))
            self.grid.pop(0)
            self.grid.append(self._blank_row())
            self.cy = self.rows - 1

    def _erase(self, y, x0, x1):
        # Erased cells keep the background colour, as on xterm.
        blank = (" ", DEFAULT[:1] + (self.attr[1],) + DEFAULT[2:])
        self.grid[y][x0:x1] = [blank] * (x1 - x0)

    def _put(self, ch):
        if self.cx >= self.cols:        # the deferred wrap
            self.cx = 0
            self._newline()
        self.grid[self.cy][self.cx] = (ch, self.attr)
        self.cx += 1

    def _csi(self, params, final):
        if params.startswith("?"):      # cursor show/hide and other modes
            return
        nums = [int(p) if p.isdigit() else 0 for p in params.split(";")]
        arg = nums[0]
        cols, rows = self.cols, self.rows
        if final == "A":
            if self.on_home:
                self.on_home()
            self.cy = max(0, self.cy - max(arg, 1))
        elif final == "B":
            self.cy = min(rows - 1, self.cy + max(arg, 1))
        elif final == "C":
            self.cx = min(cols - 1, self.cx + max(arg, 1))
        elif final == "D":
            self.cx = max(0, min(self.cx, cols - 1) - max(arg, 1))
        elif final == "G":
            self.cx = min(cols, max(arg, 1)) - 1
        elif final in "Hf":
            col = nums[1] if len(nums) > 1 else 0
            self.cy = min(rows, max(arg, 1)) - 1
            self.cx = min(cols, max(col, 1)) - 1
        elif final == "K":
            if arg == 0:
                self._erase(self.cy, min(self.cx, cols), cols)
            elif arg == 1:
                self._erase(self.cy, 0, min(self.cx + 1, cols))
            elif arg == 2:
                self._erase(self.cy, 0, cols)
        elif final == "J":
            if arg == 0:
                self._erase(self.cy, min(self.cx, cols), cols)
                for y in range(self.cy + 1, rows):
                    self._erase(y, 0, cols)
            elif arg == 1:
                for y in range(self.cy):
                    self._erase(y, 0, cols)
                self._erase(self.cy, 0, min(self.cx + 1, cols))
            elif arg in (2, 3):
                for y in range(rows):
                    self._erase(y, 0, cols)
        elif final == "m":
            self.attr = _sgr(self.attr, params)

    def feed(self, data):
        """Replay `data` (bytes); a sequence cut at its end waits for more."""
        data = self._pending + data
        self._pending = b""
        i, n = 0, len(data)
        while i < n:
            b0 = data[i]
            if b0 == 0x1b:
                m = _CSI.match(data, i)
                if m:
                    self._csi(m.group(1).decode(), m.group(3).decode())
                    i = m.end()
                elif _ESC_PREFIX.match(data, i):
                    self._pending = data[i:]
                    return
                else:                   # another escape: drawn as nothing
                    m = _ESC.match(data, i)
                    i = m.end() if m else i + 1
                continue
            if b0 == 0x0d:
                self.cx = 0
            elif b0 == 0x0a:
                self.cx = 0
                self._newline()
            elif b0 == 0x08:
                self.cx = max(0, min(self.cx, self.cols) - 1)
            elif b0 == 0x09:
                self.cx = min(self.cols - 1, (self.cx // 8 + 1) * 8)
            elif b0 < 0x20 or b0 == 0x7f:
                pass
            else:
                width = _utf8_len(b0)
                if i + width > n and b0 >= 0xC0:
                    self._pending = data[i:]
                    return
                try:
                    ch = data[i:i + width].decode()
                except UnicodeDecodeError:
                    ch = "?"
                self._put(ch)
                i += width
                continue
            i += 1

    def finish(self):
        """Render whatever a chunk's end left waiting, as text."""
        rest, self._pending = self._pending, b""
        for b in rest:
            if b != 0x1b:
                self._put("?")

    def text(self):
        """The visible rows as text, trailing blanks cut."""
        return [_row_text(row) for row in self.grid]

    def lines(self):
        """Every line the user saw, scrollback first."""
        return self.scrollback + self.text()

    def snapshot(self):
        """The visible cells, as a tuple of rows of (char, attr): hashable,
        so equal frames compare equal."""
        return tuple(tuple(row) for row in self.grid)


def _row_text(row):
    return "".join(ch for ch, _ in row).rstrip()


def render(data, cols, rows):
    """Every line `data` leaves for the user to see, scrollback first."""
    s = Screen(cols, rows)
    s.feed(data)
    s.finish()
    return s.lines()
