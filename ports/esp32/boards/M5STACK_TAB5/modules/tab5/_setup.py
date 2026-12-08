# The Tab5's settings screen (curses): tab5.setup(), or Ctrl+Alt+C on the
# keyboard at the >>> prompt.
#
#   Up/Down choose a setting, Left/Right (or -/+) change it, Enter opens the
#   Wi-Fi and time zone lists, Esc or Q closes.
#
# Every change takes effect, and is saved, straight away (see tab5.config).
# A new font size or rotation changes the screen's size, so curses is started
# again for it.

import curses
import _tab5
from tab5 import config

BLANK_STEPS = (0, 30, 60, 120, 300, 600, 900, 1800, 3600)
ENTER = (10, 13, curses.KEY_ENTER)
ESC = (27, 3, ord("q"), ord("Q"))  # 3: Ctrl-C, which raw() makes a key
LEFT = (curses.KEY_LEFT, ord("-"), ord("h"))
RIGHT = (curses.KEY_RIGHT, ord("+"), ord("="), ord("l"))
UP = (curses.KEY_UP, ord("k"))
DOWN = (curses.KEY_DOWN, ord("j"))

# Colour pairs.
TITLE, SELECTED, GOOD, BAD, DIM = 1, 2, 3, 4, 5


def _colors():
    curses.init_pair(TITLE, curses.COLOR_WHITE, curses.COLOR_BLUE)
    curses.init_pair(SELECTED, curses.COLOR_BLACK, curses.COLOR_CYAN)
    curses.init_pair(GOOD, curses.COLOR_GREEN, -1)
    curses.init_pair(BAD, curses.COLOR_RED, -1)
    curses.init_pair(DIM, curses.COLOR_CYAN, -1)


def _bar(percent):
    n = (percent + 5) // 10
    return "█" * n + "░" * (10 - n)


def _blank_text(s):
    if s == 0:
        return "never"
    if s % 60:
        return "%d s" % s
    return "%d min" % (s // 60)


def _step(values, current, d):
    # The next value up or down from current, which needn't be in values.
    if d > 0:
        for v in values:
            if v > current:
                return v
        return values[-1]
    for v in reversed(values):
        if v < current:
            return v
    return values[0]


class _Restart(Exception):
    # The screen changed size: start curses again.
    pass


# The settings, one a line: (label, text(), change(d) or None, enter() or None).


def _brightness(d):
    _tab5.brightness(max(10, min(100, (_tab5.brightness() + 5) // 10 * 10 + 10 * d)))


def _volume(d):
    config._volume(max(0, min(100, (config._volume() + 5) // 10 * 10 + 10 * d)))


def _font(d):
    px = _step(config.FONT_SIZES, _tab5.font_size(), d)
    if px != _tab5.font_size():
        _tab5.font_size(px)
        raise _Restart


def _rotation(d):
    _tab5.rotation((_tab5.rotation() + d) % 4)
    raise _Restart


def _blank(d):
    _tab5.blank_after(_step(BLANK_STEPS, _tab5.blank_after(), d))


def _highlight(d):
    _tab5.highlight(not _tab5.highlight())


def _font_text():
    cols, rows = _tab5.size()
    return "%d px  (%dx%d)" % (_tab5.font_size(), cols, rows)


def _rotation_text():
    r = _tab5.rotation()
    return "%d  %s" % (r, ("portrait", "landscape")[r & 1])


def _volume_text():
    v = config._volume()
    return "%s %3d%%%s" % (_bar(v), v, "  muted" if v == 0 else "")


def _wifi_text():
    saved = config.wifi()
    if saved is None:
        return "not set", DIM
    try:
        w = config._wlan()
        if w.active() and w.isconnected():
            return "%s  %s" % (saved[0], w.ifconfig()[0]), GOOD
        return "%s  %s" % (saved[0], "connecting" if w.active() else "off"), BAD
    except Exception:
        return saved[0], 0


ITEMS = (
    ("Brightness", lambda: "%s %3d%%" % (_bar(_tab5.brightness()), _tab5.brightness()), _brightness, None),
    ("Volume", _volume_text, _volume, None),
    ("Font size", _font_text, _font, None),
    ("Rotation", _rotation_text, _rotation, None),
    ("Screen off", lambda: "after " + _blank_text(_tab5.blank_after()) if _tab5.blank_after() else "never", _blank, None),
    ("Syntax", lambda: "colours " + ("on" if _tab5.highlight() else "off"), _highlight, None),
    ("Time zone", lambda: _tab5.timezone(), None, lambda scr: _timezone(scr)),
    ("Wi-Fi", _wifi_text, None, lambda scr: _wifi(scr)),
    ("Clock", lambda: config._clock_text() + "  " + config._ntp_text(), None, lambda scr: _sync(scr)),
)
LABEL_W = 12


# Drawing helpers.


def _pad(text, n):
    # str.ljust, which MicroPython doesn't have.
    return text + " " * (n - len(text))


def _put(scr, y, x, text, attr=0):
    # Clipped to the screen; curses raises writing the bottom-right cell.
    h, w = scr.getmaxyx()
    if 0 <= y < h and x < w - 1:
        try:
            scr.addnstr(y, x, text, w - 1 - x, attr)
        except curses.error:
            pass


def _frame(scr, title, help_text):
    h, w = scr.getmaxyx()
    scr.erase()
    bar = curses.color_pair(TITLE) | curses.A_BOLD
    _put(scr, 0, 0, _pad(" " + title, w), bar)
    _put(scr, h - 1, 0, _pad(" " + help_text, w), curses.color_pair(TITLE))


def _edit(scr, y, label, text="", secret=False):
    """A line of text typed at row y after label. Returns it, or None for
    Esc."""
    h, w = scr.getmaxyx()
    curses.curs_set(1)
    buf = list(text)
    try:
        while True:
            x0 = 1 + len(label)
            room = max(1, w - x0 - 2)
            shown = "*" * len(buf) if secret else "".join(buf)
            shown = shown[-room:]
            scr.move(y, 0)
            scr.clrtoeol()
            _put(scr, y, 1, label + shown)
            scr.move(y, min(w - 2, x0 + len(shown)))
            scr.refresh()
            scr.timeout(-1)
            ch = scr.get_wch()
            if ch in (27, "\x1b", "\x03"):
                return None
            if ch in ("\n", "\r", curses.KEY_ENTER):
                return "".join(buf)
            if ch in (curses.KEY_BACKSPACE, "\x7f", "\x08"):
                if buf:
                    buf.pop()
            elif ch == "\x15":  # Ctrl-U
                buf = []
            elif isinstance(ch, str) and ch >= " ":
                buf.append(ch)
    finally:
        curses.curs_set(0)


def _pick(scr, title, items, sel=0, typing=False, help_text=None, keys=()):
    """Choose from a list of (text, attr). With typing, letters typed narrow
    the list down (the text shown matches them). Returns the index chosen,
    None for Esc, or (key, index) for one of keys."""
    filt = ""
    shown = list(range(len(items)))
    top = 0
    while True:
        h, w = scr.getmaxyx()
        if typing:
            f = filt.lower()
            shown = [i for i in range(len(items)) if f in items[i][0].lower()]
        rows = max(1, h - (5 if typing else 3))
        sel = max(0, min(sel, len(shown) - 1))
        if sel < top:
            top = sel
        elif sel >= top + rows:
            top = sel - rows + 1
        _frame(scr, title, help_text or ("type to search  " if typing else "") + "↑↓ Enter  Esc back")
        y0 = 1
        if typing:
            _put(scr, 1, 1, "Search: " + filt + "_", curses.A_BOLD)
            y0 = 3
        if not shown:
            _put(scr, y0, 3, "(none)", curses.color_pair(DIM))
        for row, i in enumerate(shown[top : top + rows]):
            text, attr = items[i]
            if top + row == sel:
                _put(scr, y0 + row, 0, _pad(" ▶ " + text, w), curses.color_pair(SELECTED))
            else:
                _put(scr, y0 + row, 3, text, attr)
        scr.refresh()
        scr.timeout(-1)
        k = scr.getch()
        if k in UP and not (typing and k == ord("k")):
            sel = (sel - 1) % max(1, len(shown))
        elif k in DOWN and not (typing and k == ord("j")):
            sel = (sel + 1) % max(1, len(shown))
        elif k == curses.KEY_PPAGE:
            sel = max(0, sel - rows)
        elif k == curses.KEY_NPAGE:
            sel = min(len(shown) - 1, sel + rows)
        elif k in ENTER:
            if shown:
                return shown[sel]
        elif k in (27, 3) or (k in ESC and not typing):
            return None
        elif k in keys and not typing:
            return (k, shown[sel] if shown else None)
        elif typing and k in (curses.KEY_BACKSPACE, 0x7F, 8):
            filt = filt[:-1]
            sel = 0
        elif typing and 32 < k < 127:
            filt += chr(k)
            sel = 0


# The sub-screens.


def _timezone(scr):
    names = list(_tab5.timezones())
    names.sort()
    current = _tab5.timezone()
    items = [(n, curses.A_BOLD if n == current else 0) for n in names]
    i = _pick(scr, "Time zone (now %s)" % current, items, names.index(current) if current in names else 0, typing=True)
    if i is not None:
        _tab5.timezone(names[i])
        return "Time zone: " + names[i]


def _wifi(scr):
    msg = None
    nets = None
    sel = 0
    while True:
        if nets is None:
            _frame(scr, "Wi-Fi", "Esc back")
            _put(scr, 2, 1, "Scanning...")
            scr.refresh()
            try:
                nets = config.scan()
            except Exception as e:
                nets = []
                msg = "Scan failed: %s" % e
        saved = config.wifi()
        saved_ssid = saved[0] if saved else None
        items = []
        for ssid, rssi, is_open in nets:
            mark = "✓ " if ssid == saved_ssid else "  "
            text = "%s%-24s %4d dBm%s" % (mark, ssid, rssi, "  open" if is_open else "")
            items.append((text, curses.A_BOLD if ssid == saved_ssid else 0))
        actions = ["Other network...", "Scan again"]
        if saved:
            actions += ["Disconnect", "Forget %s" % saved_ssid]
        items += [(a, curses.color_pair(DIM)) for a in actions]
        state, _ = _wifi_text()
        title = "Wi-Fi: " + state
        if msg:
            title += "  -  " + msg
        i = _pick(scr, title, items, sel, help_text="↑↓ Enter  R scan  Esc back", keys=(ord("r"), ord("R")))
        if i is None:
            return msg
        if isinstance(i, tuple):
            nets = None
            continue
        sel = i
        if i < len(nets):
            ssid, _, is_open = nets[i]
            msg = _join(scr, ssid, None if is_open else (ssid != saved_ssid or not saved[1]))
            continue
        action = actions[i - len(nets)]
        if action.startswith("Other"):
            _frame(scr, "Wi-Fi: other network", "Enter OK  Esc cancel")
            ssid = _edit(scr, 2, "Network name: ")
            if ssid:
                msg = _join(scr, ssid, True)
        elif action.startswith("Scan"):
            nets = None
        elif action == "Disconnect":
            config.wifi_off()
            msg = "Disconnected (still saved)"
        else:
            config.wifi_forget()
            msg = "Forgot %s" % saved_ssid


def _join(scr, ssid, ask):
    """Connect to ssid. ask: True asks for the password (empty: open),
    None: open network, False: the password saved."""
    password = None
    if ask is False:
        password = _tab5._setting_str(config._PASS)
    elif ask:
        _frame(scr, "Wi-Fi: " + ssid, "Enter OK (empty: open network)  Esc cancel")
        password = _edit(scr, 2, "Password: ", secret=True)
        if password is None:
            return None
    _frame(scr, "Wi-Fi: " + ssid, "")
    _put(scr, 2, 1, "Connecting to %s..." % ssid)
    scr.refresh()
    try:
        ok = config.join(ssid, password or None)
    except OSError as e:
        return "%s: %s (not saved)" % (ssid, e.args[0] if e.args else e)
    if ok:
        return "Connected to %s" % ssid
    return "%s saved, still connecting" % ssid


def _sync(scr):
    if config.wifi() is None:
        return "Clock: set up Wi-Fi first, for NTP"
    _frame(scr, "Clock", "")
    _put(scr, 2, 1, "Setting the clock from NTP...")
    scr.refresh()
    if config.sync_time(wait=15):
        return "Clock set from NTP"
    return "Clock: " + config.ntp_state[1]


# The main screen.


def _draw(scr, sel, msg):
    h, w = scr.getmaxyx()
    _frame(scr, "Tab5 Settings", "↑↓ choose  ←→ change  Enter open  Esc close")
    for i, (label, text, change, enter) in enumerate(ITEMS):
        y = 2 + i
        attr = 0
        try:
            value = text()
            if isinstance(value, tuple):
                value, pair = value
                attr = curses.color_pair(pair) if pair else 0
        except Exception as e:
            value, attr = "? %s" % e, curses.color_pair(BAD)
        hint = " ◀▶" if change else " ↵" if enter else ""
        if i == sel:
            line = _pad(" " + label, LABEL_W) + value
            _put(scr, y, 0, _pad(line, w - 1 - len(hint)) + hint, curses.color_pair(SELECTED) | curses.A_BOLD)
        else:
            _put(scr, y, 1, label)
            _put(scr, y, LABEL_W, value, attr)
    if msg:
        _put(scr, h - 2, 1, msg, curses.color_pair(DIM))
    scr.refresh()


def _main(scr, state):
    curses.raw()
    curses.curs_set(0)
    try:
        curses.use_default_colors()
    except Exception:
        pass
    _colors()
    while True:
        _draw(scr, state["sel"], state["msg"])
        scr.timeout(1000)  # redrawn each second (the Wi-Fi state)
        k = scr.getch()
        if k < 0:
            continue
        state["msg"] = ""
        label, text, change, enter = ITEMS[state["sel"]]
        try:
            if k in ESC:
                return False
            elif k in UP:
                state["sel"] = (state["sel"] - 1) % len(ITEMS)
            elif k in DOWN:
                state["sel"] = (state["sel"] + 1) % len(ITEMS)
            elif k in (curses.KEY_HOME, curses.KEY_PPAGE):
                state["sel"] = 0
            elif k in (curses.KEY_END, curses.KEY_NPAGE):
                state["sel"] = len(ITEMS) - 1
            elif change and (k in LEFT or k in RIGHT):
                change(-1 if k in LEFT else 1)
            elif enter and (k in ENTER or k == ord(" ")):
                state["msg"] = enter(scr) or ""
            elif change and k in ENTER:
                change(1)
        except _Restart:
            return True
        except Exception as e:
            state["msg"] = "%s: %s" % (label, e)


def run(from_key=False):
    """Show the settings screen until Esc. from_key: opened by Ctrl+Alt+C at
    the >>> prompt, where Ctrl-C has to stay a character afterwards."""
    state = {"sel": 0, "msg": ""}
    try:
        while curses.wrapper(_main, state):
            pass
    finally:
        if from_key:
            import micropython

            micropython.kbd_intr(-1)


def key():
    # Ctrl+Alt+C, from the keyboard task by way of mp_sched_schedule, when no
    # program is running (checked in C). False if a curses program is (with
    # raw(), Ctrl-C doesn't interrupt it, so C can't tell).
    if not curses.isendwin():
        return False
    run(from_key=True)
    return True
