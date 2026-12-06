# curses for MicroPython: the commonly used part of CPython's curses module,
# for VT100 / xterm terminals, which is what the Tab5's own screen and the
# terminal on the other end of the USB serial port both are.
#
# Like ncurses, each window keeps its contents; refresh() copies the rows that
# changed to a virtual screen, and doupdate() sends the terminal only what
# differs from what it shows. Scrolling a full-width window uses the
# terminal's scroll region instead of redrawing it.
#
# Not supported: terminfo, mouse, soft labels, resizing, curses.panel,
# curses.textpad. getch() returns bytes; get_wch() decodes UTF-8.
#
# On the Tab5 an emoji (with its skin tone, joiners...) takes two cells, as on
# its screen; inch() gives the first character of a cell.

import sys
import time
import select

try:
    import micropython
except ImportError:
    micropython = None

try:
    # How the Tab5's terminal puts text on the screen: emoji take two cells.
    from _tab5 import _segment
except ImportError:
    _segment = None


def _unpair(row, x):
    """Before row[x] is overwritten: blank the other half of a wide character.
    (A wide character is its text in one cell and "" in the next.)"""
    if row[x] == "" and x > 0:
        row[x - 1] = " "
    if x + 1 < len(row) and row[x + 1] == "":
        row[x + 1] = " "


class error(Exception):
    pass


# Attributes. COLOR_PAIR(n) is n << 8, as in CPython.
A_NORMAL = 0
A_CHARTEXT = 0xFF
A_COLOR = 0xFF00
A_STANDOUT = 0x10000
A_UNDERLINE = 0x20000
A_REVERSE = 0x40000
A_BLINK = 0x80000
A_DIM = 0x100000
A_BOLD = 0x200000
A_ALTCHARSET = 0x400000
A_INVIS = 0x800000
A_PROTECT = 0x1000000
A_ITALIC = 0x2000000
A_ATTRIBUTES = 0x3FFFFF00

COLOR_BLACK = 0
COLOR_RED = 1
COLOR_GREEN = 2
COLOR_YELLOW = 3
COLOR_BLUE = 4
COLOR_MAGENTA = 5
COLOR_CYAN = 6
COLOR_WHITE = 7
COLORS = 256
COLOR_PAIRS = 256

ERR = -1
OK = 0

# Key codes, as in ncurses.
KEY_MIN = 0o401
KEY_BREAK = 0o401
KEY_DOWN = 0o402
KEY_UP = 0o403
KEY_LEFT = 0o404
KEY_RIGHT = 0o405
KEY_HOME = 0o406
KEY_BACKSPACE = 0o407
KEY_F0 = 0o410
KEY_DL = 0o510
KEY_IL = 0o511
KEY_DC = 0o512
KEY_IC = 0o513
KEY_NPAGE = 0o522
KEY_PPAGE = 0o523
KEY_ENTER = 0o527
KEY_BTAB = 0o541
KEY_END = 0o550
KEY_RESIZE = 0o632
KEY_MAX = 0o777


def KEY_F(n):
    return KEY_F0 + n


for _i in range(1, 13):
    globals()["KEY_F%d" % _i] = KEY_F0 + _i

_KEY_NAMES = {
    KEY_DOWN: "KEY_DOWN", KEY_UP: "KEY_UP", KEY_LEFT: "KEY_LEFT",
    KEY_RIGHT: "KEY_RIGHT", KEY_HOME: "KEY_HOME", KEY_BACKSPACE: "KEY_BACKSPACE",
    KEY_DC: "KEY_DC", KEY_IC: "KEY_IC", KEY_NPAGE: "KEY_NPAGE",
    KEY_PPAGE: "KEY_PPAGE", KEY_ENTER: "KEY_ENTER", KEY_BTAB: "KEY_BTAB",
    KEY_END: "KEY_END", KEY_RESIZE: "KEY_RESIZE",
}

# Escape sequences the keyboard / terminal sends, after the ESC.
_SEQS = {
    "[A": KEY_UP, "[B": KEY_DOWN, "[C": KEY_RIGHT, "[D": KEY_LEFT,
    "[H": KEY_HOME, "[F": KEY_END, "[Z": KEY_BTAB,
    "OA": KEY_UP, "OB": KEY_DOWN, "OC": KEY_RIGHT, "OD": KEY_LEFT,
    "OH": KEY_HOME, "OF": KEY_END, "OM": KEY_ENTER,
    "OP": KEY_F0 + 1, "OQ": KEY_F0 + 2, "OR": KEY_F0 + 3, "OS": KEY_F0 + 4,
    "[1~": KEY_HOME, "[2~": KEY_IC, "[3~": KEY_DC, "[4~": KEY_END,
    "[5~": KEY_PPAGE, "[6~": KEY_NPAGE, "[7~": KEY_HOME, "[8~": KEY_END,
    "[11~": KEY_F0 + 1, "[12~": KEY_F0 + 2, "[13~": KEY_F0 + 3,
    "[14~": KEY_F0 + 4, "[15~": KEY_F0 + 5, "[17~": KEY_F0 + 6,
    "[18~": KEY_F0 + 7, "[19~": KEY_F0 + 8, "[20~": KEY_F0 + 9,
    "[21~": KEY_F0 + 10, "[23~": KEY_F0 + 11, "[24~": KEY_F0 + 12,
}

# Line drawing: ACS_* are the DEC special graphics characters with
# A_ALTCHARSET, drawn as the Unicode characters here.
_ACS = {
    "l": "┌", "m": "└", "k": "┐", "j": "┘",
    "t": "├", "u": "┤", "v": "┴", "w": "┬",
    "q": "─", "x": "│", "n": "┼",
    "o": "⎺", "p": "⎻", "r": "⎼", "s": "⎽",
    "`": "◆", "a": "▒", "f": "°", "g": "±",
    "~": "·", ",": "←", "+": "→", ".": "↓",
    "-": "↑", "h": "▒", "i": "§", "0": "█",
    "y": "≤", "z": "≥", "{": "π", "|": "≠",
    "}": "£",
}
_ACS_NAMES = (
    ("ULCORNER", "l"), ("LLCORNER", "m"), ("URCORNER", "k"), ("LRCORNER", "j"),
    ("LTEE", "t"), ("RTEE", "u"), ("BTEE", "v"), ("TTEE", "w"),
    ("HLINE", "q"), ("VLINE", "x"), ("PLUS", "n"),
    ("S1", "o"), ("S3", "p"), ("S7", "r"), ("S9", "s"),
    ("DIAMOND", "`"), ("CKBOARD", "a"), ("DEGREE", "f"), ("PLMINUS", "g"),
    ("BULLET", "~"), ("LARROW", ","), ("RARROW", "+"), ("DARROW", "."),
    ("UARROW", "-"), ("BOARD", "h"), ("LANTERN", "i"), ("BLOCK", "0"),
    ("LEQUAL", "y"), ("GEQUAL", "z"), ("PI", "{"), ("NEQUAL", "|"),
    ("STERLING", "}"),
    # Names for the same characters by where the lines go (S = single).
    ("BSSB", "l"), ("SSBB", "m"), ("BBSS", "k"), ("SBBS", "j"),
    ("SBSS", "u"), ("SSSB", "t"), ("SSBS", "v"), ("BSSS", "w"),
    ("BSBS", "q"), ("SBSB", "x"), ("SSSS", "n"),
)
for _n, _c in _ACS_NAMES:
    globals()["ACS_" + _n] = ord(_c) | A_ALTCHARSET
del _n, _c, _i

LINES = 24
COLS = 80

# ---------------------------------------------------------------------------
# Terminal state.

_out = sys.stdout
_in = sys.stdin.buffer if hasattr(sys.stdin, "buffer") else sys.stdin
_poll = select.poll()
_poll.register(sys.stdin, select.POLLIN)

_stdscr = None
_ended = True
_echo = True
_nl = True
_raw = False
_halfdelay = -1  # tenths of a second, or -1
_escdelay = 25  # ms to wait for the rest of an escape sequence
_cursor = 1
_pending = []  # key codes from ungetch() or split sequences, read first
_pairs = {0: (-1, -1)}
_default_fg, _default_bg = -1, -1
_has_colors = False
_sgr_cache = {}

# The screen: what refresh() has put together (_vch/_vat) and what the
# terminal shows (_pch/_pat). Rows changed since the last update are in
# _vdirty; scrolls to do on the terminal first are in _scrolls.
_vch = _vat = _pch = _pat = None
_vdirty = None
_scrolls = []
_vcur = (0, 0)
_clear_next = False


def _write(s):
    _out.write(s)


def _sgr(attr):
    s = _sgr_cache.get(attr)
    if s is not None:
        return s
    p = ["0"]
    if attr & A_BOLD:
        p.append("1")
    if attr & A_DIM:
        p.append("2")
    if attr & A_ITALIC:
        p.append("3")
    if attr & A_UNDERLINE:
        p.append("4")
    if attr & A_BLINK:
        p.append("5")
    if attr & (A_REVERSE | A_STANDOUT):
        p.append("7")
    fg, bg = _pairs.get((attr & A_COLOR) >> 8, (-1, -1))
    if fg < 0:
        fg = _default_fg
    if bg < 0:
        bg = _default_bg
    if fg >= 0:
        p.append(str(30 + fg) if fg < 8 else str(82 + fg) if fg < 16 else "38;5;%d" % fg)
    if bg >= 0:
        p.append(str(40 + bg) if bg < 8 else str(92 + bg) if bg < 16 else "48;5;%d" % bg)
    s = "\x1b[" + ";".join(p) + "m"
    _sgr_cache[attr] = s
    return s


def _terminal_size():
    try:
        import tab5

        if tab5.term():
            c, r = tab5.size()
            return r, c
    except Exception:
        pass
    # Ask the terminal where the cursor ends up when sent far down-right.
    _write("\x1b7\x1b[999;999H\x1b[6n\x1b8")
    reply = ""
    deadline = time.ticks_add(time.ticks_ms(), 300)
    while time.ticks_diff(deadline, time.ticks_ms()) > 0:
        if _poll.poll(10):
            c = _in.read(1)
            reply += c.decode() if isinstance(c, bytes) else c
            if reply.endswith("R"):
                break
    i = reply.find("\x1b[")
    if i >= 0 and reply.endswith("R"):
        try:
            r, c = reply[i + 2 : -1].split(";")
            return int(r), int(c)
        except ValueError:
            pass
    return 24, 80


def _blank_screen():
    global _vch, _vat, _pch, _pat, _vdirty
    _vch = [[" "] * COLS for _ in range(LINES)]
    _vat = [[0] * COLS for _ in range(LINES)]
    _pch = [[" "] * COLS for _ in range(LINES)]
    _pat = [[0] * COLS for _ in range(LINES)]
    _vdirty = [False] * LINES


def _enter():
    global _ended
    _ended = False
    _write("\x1b[?1049h\x1b[0m\x1b[r\x1b[2J\x1b[H")
    if not _cursor:
        _write("\x1b[?25l")
    for r in range(LINES):
        _pch[r] = [" "] * COLS
        _pat[r] = [0] * COLS
        _vdirty[r] = True


def doupdate():
    """Bring the terminal up to date with what has been refreshed."""
    global _clear_next
    if _ended:
        _enter()
    buf = []
    w = buf.append
    if _clear_next:
        _clear_next = False
        _scrolls.clear()
        w("\x1b[0m\x1b[2J")
        for r in range(LINES):
            _pch[r] = [" "] * COLS
            _pat[r] = [0] * COLS
            _vdirty[r] = True
    cy = cx = -1
    cattr = -1
    # Scroll the terminal like the windows scrolled; the comparison below
    # then fixes up whatever doesn't match.
    for top, bot, n in _scrolls:
        w("\x1b[0m\x1b[%d;%dr" % (top + 1, bot + 1))
        cattr = 0
        if n > 0:
            w("\x1b[%dH" % (bot + 1) + "\x1bD" * n)
            for _ in range(n):
                _pch.insert(bot + 1, [" "] * COLS)
                _pat.insert(bot + 1, [0] * COLS)
                del _pch[top], _pat[top]
        else:
            w("\x1b[%dH" % (top + 1) + "\x1bM" * -n)
            for _ in range(-n):
                del _pch[bot], _pat[bot]
                _pch.insert(top, [" "] * COLS)
                _pat.insert(top, [0] * COLS)
        w("\x1b[r")
        cy = cx = 0
        for r in range(top, bot + 1):
            _vdirty[r] = True
    _scrolls.clear()
    for r in range(LINES):
        if not _vdirty[r]:
            continue
        _vdirty[r] = False
        vc, va, pc, pa = _vch[r], _vat[r], _pch[r], _pat[r]
        if vc == pc and va == pa:
            continue
        a = 0
        while vc[a] == pc[a] and va[a] == pa[a]:
            a += 1
        b = COLS - 1
        while vc[b] == pc[b] and va[b] == pa[b]:
            b -= 1
        # Whole wide characters only (the terminal blanks a half overwritten).
        if a > 0 and (vc[a] == "" or pc[a] == ""):
            a -= 1
        if b + 1 < COLS and (vc[b + 1] == "" or pc[b + 1] == ""):
            b += 1
        if cy != r or cx != a:
            w("\x1b[%d;%dH" % (r + 1, a + 1))
        x = a
        while x <= b:
            # A run of cells with the same attributes.
            at = va[x]
            x1 = x + 1
            while x1 <= b and va[x1] == at:
                x1 += 1
            if at != cattr:
                w(_sgr(at))
                cattr = at
            w(" " * (x1 - x) if at & A_INVIS else "".join(vc[x:x1]))
            x = x1
        pc[a : b + 1] = vc[a : b + 1]
        pa[a : b + 1] = va[a : b + 1]
        cy, cx = r, b + 1
    if cattr != 0 and cattr != -1:
        w("\x1b[0m")
    y, x = _vcur
    if (y, x) != (cy, cx):
        w("\x1b[%d;%dH" % (y + 1, x + 1))
    _write("".join(buf))


# ---------------------------------------------------------------------------
# Input.


def _read(timeout):
    """One byte as an int, waiting up to timeout ms (-1: forever), or -1."""
    if not _poll.poll(timeout):
        return -1
    c = _in.read(1)
    if not c:
        return -1
    return c[0] if isinstance(c, bytes) else ord(c)


def _get(win):
    if _pending:
        return _pending.pop(0)
    if _halfdelay >= 0:
        timeout = _halfdelay * 100
    else:
        timeout = win._delay
    c = _read(timeout)
    if c < 0:
        return -1
    if c == 0x1B and win._keypad:
        seq = ""
        while True:
            b = _read(_escdelay)
            if b < 0:
                break
            seq += chr(b)
            if len(seq) == 1 and seq not in "[O":
                break
            if len(seq) > 1 and (0x40 <= b <= 0x7E):
                break
            if len(seq) > 8:
                break
        if not seq:
            return 0x1B
        key = _SEQS.get(seq)
        if key is None and ";" in seq and seq[0] == "[":
            # Modifiers, eg ESC[1;5A (Ctrl+Up): reported as the key alone.
            key = _SEQS.get("[" + seq[seq.index(";") + 2 :]) or _SEQS.get(
                "[" + seq[1 : seq.index(";")] + "~"
            )
        if key is not None:
            return key
        _pending.extend(ord(ch) for ch in seq)
        return 0x1B
    if win._keypad and c in (0x7F, 0x08):
        return KEY_BACKSPACE
    if c == 0x0D and _nl:
        return 0x0A
    return c


# ---------------------------------------------------------------------------
# Windows.


class window:
    encoding = "utf-8"

    def __init__(self, nlines, ncols, begin_y, begin_x, parent=None):
        if nlines <= 0:
            nlines = LINES - begin_y
        if ncols <= 0:
            ncols = COLS - begin_x
        self._h, self._w = nlines, ncols
        self._by, self._bx = begin_y, begin_x
        self._parent = parent
        if parent is None:
            self._ch = [[" "] * ncols for _ in range(nlines)]
            self._at = [[0] * ncols for _ in range(nlines)]
            self._touch = [True] * nlines
            self._oy = self._ox = 0
        else:
            # A subwindow shares its parent's cells.
            self._ch, self._at, self._touch = parent._ch, parent._at, parent._touch
            self._oy = parent._oy + begin_y - parent._by
            self._ox = parent._ox + begin_x - parent._bx
        self._y = self._x = 0
        self._attr = 0
        self._bgch, self._bgat = " ", 0
        self._keypad = False
        self._delay = -1
        self._scroll = False
        self._top, self._bot = 0, nlines - 1
        self._leave = False
        self._clear = False
        self._changed = True

    # Helpers -------------------------------------------------------------

    def _args(self, args, n):
        # Optional leading (y, x): move there.
        if len(args) >= n + 2:
            self.move(args[0], args[1])
            return args[2:]
        return args

    def _cellattr(self, attr):
        a = attr | self._attr | (self._bgat & ~A_COLOR)
        if not a & A_COLOR:
            a |= self._bgat & A_COLOR
        return a & ~A_ALTCHARSET

    def _char(self, ch, attr):
        if isinstance(ch, int):
            attr |= ch & A_ATTRIBUTES
            c = ch & A_CHARTEXT
            ch = _ACS.get(chr(c), "?") if ch & A_ALTCHARSET else chr(c)
        elif isinstance(ch, bytes):
            ch = ch.decode()
        return ch, attr

    def _row_touched(self, y):
        self._touch[self._oy + y] = True
        self._changed = True

    def _put(self, ch, a, width=1):
        """Put one character (width cells) at the cursor and advance; False
        at the end."""
        y, x = self._y, self._x
        if width != 1:
            return self._put_wide(ch, a, width)
        if ch == "\n":
            self.clrtoeol()
            return self._newline()
        if ch == "\r":
            self._x = 0
            return True
        if ch == "\b":
            if x > 0:
                self._x = x - 1
            return True
        if ch == "\t":
            n = 8 - x % 8
            for _ in range(n):
                if not self._put(" ", a):
                    return False
            return True
        if ch < " ":
            for c in "^" + chr(ord(ch) + 64):
                if not self._put(c, a):
                    return False
            return True
        row = self._ch[self._oy + y]
        _unpair(row, self._ox + x)
        row[self._ox + x] = ch
        self._at[self._oy + y][self._ox + x] = a
        self._row_touched(y)
        if x + 1 < self._w:
            self._x = x + 1
            return True
        return self._newline()

    def _put_wide(self, ch, a, width):
        y, x = self._y, self._x
        if width == 0:
            # Joins the character before (eg U+FE0F).
            if x > 0:
                row = self._ch[self._oy + y]
                X = self._ox + x - 1
                if row[X] == "" and x > 1:
                    X -= 1
                row[X] += ch
                self._row_touched(y)
            return True
        if x + 1 >= self._w:
            # No room for both halves: wrap, as the terminal does.
            if not self._put(self._bgch, a):
                return False
            y, x = self._y, self._x
            if x + 1 >= self._w:
                return False
        row, ats = self._ch[self._oy + y], self._at[self._oy + y]
        X = self._ox + x
        _unpair(row, X)
        _unpair(row, X + 1)
        row[X], row[X + 1] = ch, ""
        ats[X] = ats[X + 1] = a
        self._row_touched(y)
        if x + 2 < self._w:
            self._x = x + 2
            return True
        self._x = x + 1
        return self._newline()

    def _newline(self):
        self._x = 0
        if self._y == self._bot:
            if self._scroll:
                self.scroll(1)
                return True
            self._x = self._w - 1
            return False
        if self._y + 1 >= self._h:
            self._x = self._w - 1
            return False
        self._y += 1
        return True

    def _fill(self, y, x0, x1):
        row_c, row_a = self._ch[self._oy + y], self._at[self._oy + y]
        o = self._ox
        if x1 > x0:
            _unpair(row_c, o + x0)
            _unpair(row_c, o + x1 - 1)
        for x in range(o + x0, o + x1):
            row_c[x] = self._bgch
            row_a[x] = self._bgat
        self._row_touched(y)

    # Output --------------------------------------------------------------

    def addch(self, *args):
        args = self._args(args, 1)
        ch, attr = self._char(args[0], args[1] if len(args) > 1 else 0)
        if not self._put(ch, self._cellattr(attr)):
            raise error("addch() returned ERR")

    def addstr(self, *args):
        args = self._args(args, 1)
        self._addstr(args[0], args[1] if len(args) > 1 else 0, -1)

    def addnstr(self, *args):
        args = self._args(args, 2)
        self._addstr(args[0], args[2] if len(args) > 2 else 0, args[1])

    def _addstr(self, s, attr, n):
        if isinstance(s, bytes):
            s = s.decode()
        a = self._cellattr(attr)
        if n >= 0:
            s = s[:n]
        if _segment is not None and len(s.encode()) != len(s):
            for ch, width in _segment(s):
                if not self._put(ch, a, width):
                    raise error("addstr() returned ERR")
            return
        for ch in s:
            if not self._put(ch, a):
                raise error("addstr() returned ERR")

    def insch(self, *args):
        args = self._args(args, 1)
        ch, attr = self._char(args[0], args[1] if len(args) > 1 else 0)
        self._insert(ch, self._cellattr(attr))

    def insstr(self, *args):
        args = self._args(args, 1)
        s = args[0].decode() if isinstance(args[0], bytes) else args[0]
        a = self._cellattr(args[1] if len(args) > 1 else 0)
        for ch in reversed(s[: self._w - self._x]):
            self._insert(ch, a)

    def insnstr(self, *args):
        args = self._args(args, 2)
        self.insstr(args[0][: args[1]], *args[2:])

    def _insert(self, ch, a):
        y, x = self._oy + self._y, self._ox + self._x
        end = self._ox + self._w
        row_c, row_a = self._ch[y], self._at[y]
        row_c[x + 1 : end] = row_c[x : end - 1]
        row_a[x + 1 : end] = row_a[x : end - 1]
        row_c[x], row_a[x] = ch, a
        self._row_touched(self._y)

    def delch(self, *args):
        self._args(args, 0)
        y, x = self._oy + self._y, self._ox + self._x
        end = self._ox + self._w
        row_c, row_a = self._ch[y], self._at[y]
        row_c[x : end - 1] = row_c[x + 1 : end]
        row_a[x : end - 1] = row_a[x + 1 : end]
        row_c[end - 1], row_a[end - 1] = self._bgch, self._bgat
        self._row_touched(self._y)

    def insdelln(self, n):
        """Insert n lines above the cursor (n > 0) or delete -n (n < 0)."""
        if n:
            self._shift(self._y, self._h - 1, -n)
            self._term_scroll(self._y, self._h - 1, -n)
        self._x = 0

    def insertln(self):
        self.insdelln(1)

    def deleteln(self):
        self.insdelln(-1)

    def _shift(self, top, bot, n):
        # Move rows top..bot up by n (down for n < 0), blanking those freed.
        o, w = self._ox, self._w
        rows = list(range(top, bot + 1))
        if n < 0:
            rows.reverse()
        for r in rows:
            src = r + n
            dst_c, dst_a = self._ch[self._oy + r], self._at[self._oy + r]
            if top <= src <= bot:
                dst_c[o : o + w] = self._ch[self._oy + src][o : o + w]
                dst_a[o : o + w] = self._at[self._oy + src][o : o + w]
                self._row_touched(r)
            else:
                self._fill(r, 0, w)

    def scroll(self, n=1):
        if not self._scroll:
            raise error("scroll() returned ERR")
        self._shift(self._top, self._bot, n)
        # A full-width window scrolls on the terminal too.
        self._term_scroll(self._top, self._bot, n)

    def _term_scroll(self, top, bot, n):
        # Rows of a full-width window moved by n: have the terminal do the
        # same (see doupdate()).
        if self._parent is None and self._bx == 0 and self._w == COLS and not isinstance(self, _Pad):
            top, bot = self._by + top, self._by + bot
            if 0 <= top < bot < LINES:
                _scrolls.append((top, bot, n))

    def scrollok(self, flag):
        self._scroll = bool(flag)

    def setscrreg(self, top, bottom):
        if not (0 <= top <= bottom < self._h):
            raise error("setscrreg() returned ERR")
        self._top, self._bot = top, bottom

    def idlok(self, flag):
        pass

    def idcok(self, flag):
        pass

    def immedok(self, flag):
        pass

    def syncok(self, flag):
        pass

    def leaveok(self, flag):
        self._leave = bool(flag)

    def clearok(self, flag):
        self._clear = bool(flag)

    def erase(self):
        for y in range(self._h):
            self._fill(y, 0, self._w)
        self._y = self._x = 0

    def clear(self):
        self.erase()
        self._clear = True

    def clrtoeol(self):
        self._fill(self._y, self._x, self._w)

    def clrtobot(self):
        self.clrtoeol()
        for y in range(self._y + 1, self._h):
            self._fill(y, 0, self._w)

    def border(self, ls=0, rs=0, ts=0, bs=0, tl=0, tr=0, bl=0, br=0):
        ls = ls or ACS_VLINE
        rs = rs or ACS_VLINE
        ts = ts or ACS_HLINE
        bs = bs or ACS_HLINE
        tl, tr = tl or ACS_ULCORNER, tr or ACS_URCORNER
        bl, br = bl or ACS_LLCORNER, br or ACS_LRCORNER
        h, w = self._h, self._w
        y, x = self._y, self._x
        self._set(0, 0, tl)
        self._set(0, w - 1, tr)
        self._set(h - 1, 0, bl)
        self._set(h - 1, w - 1, br)
        for i in range(1, w - 1):
            self._set(0, i, ts)
            self._set(h - 1, i, bs)
        for i in range(1, h - 1):
            self._set(i, 0, ls)
            self._set(i, w - 1, rs)
        self._y, self._x = y, x

    def box(self, vertch=0, horch=0):
        self.border(vertch, vertch, horch, horch)

    def _set(self, y, x, ch, attr=0):
        c, a = self._char(ch, attr)
        _unpair(self._ch[self._oy + y], self._ox + x)
        self._ch[self._oy + y][self._ox + x] = c
        self._at[self._oy + y][self._ox + x] = self._cellattr(a)
        self._row_touched(y)

    def hline(self, *args):
        args = self._args(args, 2)
        ch, n = args[0], args[1]
        for i in range(min(n, self._w - self._x)):
            self._set(self._y, self._x + i, ch)

    def vline(self, *args):
        args = self._args(args, 2)
        ch, n = args[0], args[1]
        for i in range(min(n, self._h - self._y)):
            self._set(self._y + i, self._x, ch)

    def chgat(self, *args):
        # chgat([y, x,] [num,] attr)
        if len(args) >= 3:
            self.move(args[0], args[1])
            args = args[2:]
        num = args[0] if len(args) == 2 else -1
        attr = args[-1]
        end = self._w if num < 0 else min(self._w, self._x + num)
        row = self._at[self._oy + self._y]
        for x in range(self._x, end):
            row[self._ox + x] = attr & ~A_ALTCHARSET
        self._row_touched(self._y)

    def inch(self, *args):
        self._args(args, 0)
        c = self._ch[self._oy + self._y][self._ox + self._x][:1] or " "
        a = self._at[self._oy + self._y][self._ox + self._x]
        return (ord(c) if ord(c) < 256 else ord("?")) | a

    def instr(self, *args):
        n = args[-1] if len(args) in (1, 3) else self._w
        if len(args) >= 2:
            self.move(args[0], args[1])
        row = self._ch[self._oy + self._y]
        return "".join(row[self._ox + self._x : self._ox + min(self._w, self._x + n)]).encode()

    # Attributes ----------------------------------------------------------

    def attron(self, attr):
        self._attr |= attr

    def attroff(self, attr):
        self._attr &= ~attr

    def attrset(self, attr):
        self._attr = attr

    def standout(self):
        self._attr |= A_STANDOUT

    def standend(self):
        self._attr = 0

    def bkgdset(self, ch, attr=0):
        c, a = self._char(ch, attr)
        self._bgch, self._bgat = c, a & ~A_ALTCHARSET

    def bkgd(self, ch, attr=0):
        old_c, old_a = self._bgch, self._bgat
        self.bkgdset(ch, attr)
        for y in range(self._h):
            row_c, row_a = self._ch[self._oy + y], self._at[self._oy + y]
            for x in range(self._ox, self._ox + self._w):
                if row_c[x] == old_c:
                    row_c[x] = self._bgch
                row_a[x] = (row_a[x] & ~old_a) | self._bgat
            self._row_touched(y)

    def getbkgd(self):
        return (ord(self._bgch) & 0xFF) | self._bgat

    # Cursor and geometry ---------------------------------------------------

    def move(self, y, x):
        if not (0 <= y < self._h and 0 <= x < self._w):
            raise error("wmove() returned ERR")
        self._y, self._x = y, x

    def getyx(self):
        return self._y, self._x

    def getmaxyx(self):
        return self._h, self._w

    def getbegyx(self):
        return self._by, self._bx

    def getparyx(self):
        if self._parent is None:
            return -1, -1
        return self._by - self._parent._by, self._bx - self._parent._bx

    def enclose(self, y, x):
        return self._by <= y < self._by + self._h and self._bx <= x < self._bx + self._w

    def mvwin(self, y, x):
        if y < 0 or x < 0 or y + self._h > LINES or x + self._w > COLS:
            raise error("mvwin() returned ERR")
        self._by, self._bx = y, x
        self.touchwin()

    def subwin(self, *args):
        if len(args) == 2:
            nlines, ncols, y, x = self._by + self._h - args[0], self._bx + self._w - args[1], args[0], args[1]
        else:
            nlines, ncols, y, x = args
        if nlines <= 0:
            nlines = self._by + self._h - y
        if ncols <= 0:
            ncols = self._bx + self._w - x
        if y < self._by or x < self._bx or y + nlines > self._by + self._h or x + ncols > self._bx + self._w:
            raise error("subwin() returned ERR")
        return window(nlines, ncols, y, x, self)

    def derwin(self, *args):
        if len(args) == 2:
            return self.subwin(self._by + args[0], self._bx + args[1])
        n, c, y, x = args
        return self.subwin(n, c, self._by + y, self._bx + x)

    # Refresh -------------------------------------------------------------

    def touchwin(self):
        for y in range(self._h):
            self._row_touched(y)

    def touchline(self, start, count, changed=True):
        for y in range(start, min(self._h, start + count)):
            if changed:
                self._row_touched(y)
            else:
                self._touch[self._oy + y] = False

    def untouchwin(self):
        for y in range(self._h):
            self._touch[self._oy + y] = False
        self._changed = False

    def redrawwin(self):
        global _clear_next
        _clear_next = True
        self.touchwin()

    def redrawln(self, beg, num):
        self.redrawwin()

    def is_wintouched(self):
        return self._changed

    def is_linetouched(self, line):
        return self._touch[self._oy + line]

    def noutrefresh(self):
        global _clear_next, _vcur
        if _vch is None:
            raise error("must call initscr() first")
        if self._clear:
            _clear_next = True
            self._clear = False
        full = self._parent is None
        for y in range(self._h):
            sy = self._by + y
            if not (0 <= sy < LINES) or not self._touch[self._oy + y]:
                continue
            x0 = max(0, -self._bx)
            x1 = min(self._w, COLS - self._bx)
            if x1 <= x0:
                continue
            o = self._ox
            vrow, L, R = _vch[sy], self._bx + x0, self._bx + x1
            # Wide characters cut by the window's edges become blanks.
            if L > 0 and vrow[L] == "":
                vrow[L - 1] = " "
            if R < COLS and vrow[R] == "":
                vrow[R] = " "
            src = self._ch[self._oy + y]
            vrow[L:R] = src[o + x0 : o + x1]
            if vrow[L] == "":
                vrow[L] = " "
            if R < COLS and o + x1 < len(src) and src[o + x1] == "":
                vrow[R - 1] = " "
            _vat[sy][self._bx + x0 : self._bx + x1] = self._at[self._oy + y][o + x0 : o + x1]
            _vdirty[sy] = True
            if full:
                self._touch[y] = False
        if not self._leave:
            _vcur = (min(LINES - 1, self._by + self._y), min(COLS - 1, self._bx + self._x))
        self._changed = False

    def refresh(self, *args):
        self.noutrefresh(*args)
        doupdate()

    # Input ---------------------------------------------------------------

    def keypad(self, flag):
        self._keypad = bool(flag)

    def nodelay(self, flag):
        self._delay = 0 if flag else -1

    def timeout(self, delay):
        self._delay = delay

    def notimeout(self, flag):
        pass

    def getch(self, *args):
        self._args(args, 0)
        if self._changed or _ended:
            self.refresh()
        c = _get(self)
        if _echo and 32 <= c < 127:
            self._echo_char(chr(c))
        return c

    def _echo_char(self, ch):
        try:
            self._put(ch, self._cellattr(0))
        except error:
            pass
        self.refresh()

    def getkey(self, *args):
        c = self.getch(*args)
        if c < 0:
            raise error("no input")
        return keyname(c).decode() if c > 255 else chr(c)

    def get_wch(self, *args):
        self._args(args, 0)
        if self._changed or _ended:
            self.refresh()
        c = _get(self)
        if c < 0:
            raise error("no input")
        if c > 255:
            return c
        n = 3 if c >= 0xF0 else 2 if c >= 0xE0 else 1 if c >= 0xC0 else 0
        b = bytes([c] + [max(0, _get(self)) for _ in range(n)])
        try:
            ch = b.decode()
        except UnicodeError:
            ch = "?"
        if _echo and ch >= " ":
            self._echo_char(ch)
        return ch

    def getstr(self, *args):
        # getstr([y, x,] [n]): read a line, with backspace, up to n chars.
        n = args[-1] if len(args) in (1, 3) else 1024
        if len(args) >= 2:
            self.move(args[0], args[1])
        if self._changed or _ended:
            self.refresh()
        s = ""
        while True:
            c = _get(self)
            if c < 0:
                continue
            if c in (10, 13, KEY_ENTER):
                break
            if c in (8, 127, KEY_BACKSPACE):
                if s:
                    s = s[:-1]
                    if _echo:
                        y, x = self.getyx()
                        if x > 0:
                            self.move(y, x - 1)
                            self.delch()
                            self.refresh()
                continue
            if 32 <= c < 256 and len(s) < n:
                s += chr(c)
                if _echo:
                    self._echo_char(chr(c))
        return s.encode()


class _Pad(window):
    """A window bigger than the screen; refresh() shows part of it."""

    def noutrefresh(self, pminrow=0, pmincol=0, sminrow=0, smincol=0, smaxrow=None, smaxcol=None):
        global _vcur
        if smaxrow is None:
            smaxrow, smaxcol = LINES - 1, COLS - 1
        smaxrow = min(smaxrow, LINES - 1, sminrow + self._h - pminrow - 1)
        smaxcol = min(smaxcol, COLS - 1, smincol + self._w - pmincol - 1)
        w = smaxcol - smincol + 1
        for sy in range(sminrow, smaxrow + 1):
            py = pminrow + sy - sminrow
            _vch[sy][smincol : smincol + w] = self._ch[py][pmincol : pmincol + w]
            _vat[sy][smincol : smincol + w] = self._at[py][pmincol : pmincol + w]
            _vdirty[sy] = True
        if not self._leave:
            _vcur = (
                min(LINES - 1, max(0, sminrow + self._y - pminrow)),
                min(COLS - 1, max(0, smincol + self._x - pmincol)),
            )
        self._changed = False

    def refresh(self, *args):
        self.noutrefresh(*args)
        doupdate()

    def getch(self, *args):
        self._args(args, 0)
        return _get(self)


# ---------------------------------------------------------------------------
# Module functions.


def initscr():
    global LINES, COLS, _stdscr, _cursor
    LINES, COLS = _terminal_size()
    _blank_screen()
    _scrolls.clear()
    _cursor = 1
    _enter()
    _stdscr = window(LINES, COLS, 0, 0)
    return _stdscr


def endwin():
    global _ended
    if _ended:
        return
    _ended = True
    _write("\x1b[0m\x1b[r\x1b[?25h\x1b[?1049l")
    if micropython:
        micropython.kbd_intr(3)


def isendwin():
    return _ended


def newwin(*args):
    if len(args) == 2:
        nlines, ncols, y, x = 0, 0, args[0], args[1]
    else:
        nlines, ncols, y, x = args
    return window(nlines, ncols, y, x)


def newpad(nlines, ncols):
    return _Pad(nlines, ncols, 0, 0)


def wrapper(func, *args, **kwds):
    stdscr = initscr()
    try:
        noecho()
        cbreak()
        stdscr.keypad(True)
        try:
            start_color()
        except Exception:
            pass
        return func(stdscr, *args, **kwds)
    finally:
        stdscr.keypad(False)
        echo()
        nocbreak()
        endwin()


def update_lines_cols():
    pass


def cbreak(flag=True):
    pass


def nocbreak():
    pass


def raw(flag=True):
    # Ctrl-C becomes a key (3) instead of KeyboardInterrupt.
    global _raw
    _raw = bool(flag)
    if micropython:
        micropython.kbd_intr(-1 if flag else 3)


def noraw():
    raw(False)


def echo(flag=True):
    global _echo
    _echo = bool(flag)


def noecho():
    echo(False)


def nl(flag=True):
    global _nl
    _nl = bool(flag)


def nonl():
    nl(False)


def halfdelay(tenths):
    global _halfdelay
    _halfdelay = tenths


def intrflush(flag):
    pass


def meta(flag):
    pass


def set_escdelay(ms):
    global _escdelay
    _escdelay = ms


def get_escdelay():
    return _escdelay


def curs_set(visibility):
    global _cursor
    old = _cursor
    _cursor = visibility
    _write("\x1b[?25h" if visibility else "\x1b[?25l")
    return old


def start_color():
    global _has_colors
    _has_colors = True


def has_colors():
    return True


def can_change_color():
    return False


def use_default_colors():
    global _default_fg, _default_bg
    _default_fg, _default_bg = -1, -1


def assume_default_colors(fg, bg):
    global _default_fg, _default_bg
    _default_fg, _default_bg = fg, bg
    _sgr_cache.clear()


def init_pair(pair, fg, bg):
    if not (1 <= pair < COLOR_PAIRS):
        raise error("init_pair() returned ERR")
    _pairs[pair] = (fg, bg)
    _sgr_cache.clear()
    if _stdscr is not None:
        # Cells already drawn in this pair change colour too.
        for r in range(LINES):
            _vdirty[r] = True
            for x in range(COLS):
                if (_pat[r][x] & A_COLOR) >> 8 == pair:
                    _pat[r][x] = -1


def pair_content(pair):
    return _pairs.get(pair, (-1, -1))


def color_pair(n):
    return (n & 0xFF) << 8


def pair_number(attr):
    return (attr & A_COLOR) >> 8


COLOR_PAIR = color_pair
PAIR_NUMBER = pair_number


def color_content(color):
    if color < 16:
        hi = 1000 if color >= 8 else 750
        return tuple(hi if color & bit else 0 for bit in (1, 2, 4))
    if color < 232:
        c = color - 16
        lv = (0, 373, 529, 686, 843, 1000)
        return lv[c // 36], lv[c // 6 % 6], lv[c % 6]
    g = (8 + 10 * (color - 232)) * 1000 // 255
    return g, g, g


def napms(ms):
    time.sleep_ms(ms)
    return 0


def beep():
    _write("\x07")


def flash():
    pass


def flushinp():
    _pending.clear()
    while _read(0) >= 0:
        pass


def ungetch(ch):
    if isinstance(ch, str):
        ch = ord(ch)
    _pending.insert(0, ch)


def unget_wch(ch):
    ungetch(ch)


def keyname(k):
    if k in _KEY_NAMES:
        return _KEY_NAMES[k].encode()
    if KEY_F0 < k <= KEY_F0 + 12:
        return ("KEY_F(%d)" % (k - KEY_F0)).encode()
    if k > 255:
        return b"UNKNOWN KEY"
    if k < 32:
        return ("^" + chr(k + 64)).encode()
    if k == 127:
        return b"^?"
    return bytes([k])


def has_key(k):
    return k in _SEQS.values() or k == KEY_BACKSPACE


def getsyx():
    return _vcur


def setsyx(y, x):
    global _vcur
    _vcur = (y, x)


def baudrate():
    return 115200


def termname():
    return b"xterm-256color"


def longname():
    return b"VT100 / xterm compatible"


def setupterm(term=None, fd=-1):
    pass


def def_prog_mode():
    pass


def reset_prog_mode():
    pass


def def_shell_mode():
    pass


def reset_shell_mode():
    pass


def resetty():
    pass


def savetty():
    pass


def is_term_resized(nlines, ncols):
    return False


def unctrl(ch):
    if isinstance(ch, str):
        ch = ord(ch)
    return keyname(ch & 0xFF)


def tigetstr(cap):
    return None
