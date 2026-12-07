# LVGL on the Tab5: the screen (through tab5.display), the touch screen and
# the keyboard, and the loop that runs it all.
#
#   import lvgl as lv
#   from tab5 import ui
#   ui.init()
#   lv.label(lv.screen_active()).set_text("Hello")
#   ui.run()                        # until Ctrl+C, or ui.stop()
#
# LVGL draws straight into tab5.display's buffer (RGB565, "direct" mode, so
# it keeps the whole picture and redraws only what changes); each rectangle
# it has redrawn goes to the screen with display.show(), through the PPA.

import lvgl as lv
import select
import sys
import time

import _tab5
from _tab5 import display

_disp = None
_stop = False
_last = 0
_scale = 1
_rotation = 0

# Panel size, in its own (portrait) pixels.
_PW = 720
_PH = 1280


def _flush(disp, area, px_map):
    display.show(area.x1, area.y1, area.x2 - area.x1 + 1, area.y2 - area.y1 + 1)
    disp.flush_ready()


# --- Touch -----------------------------------------------------------------
# tab5.touch() turns points as the terminal is turned (tab5.rotation()); the
# screen LVGL draws on may be turned another way (init(rotation=...)) and
# scaled down, so points go back to the panel's own and on from there. The
# turns are those of tab5_touch.c and tab5_fb.c.


def _to_panel(x, y, r):
    if r == 0:
        return x, y
    if r == 1:
        return _PW - 1 - y, x
    if r == 2:
        return _PW - 1 - x, _PH - 1 - y
    return y, _PH - 1 - x


def _from_panel(px, py, r):
    if r == 0:
        return px, py
    if r == 1:
        return py, _PW - 1 - px
    if r == 2:
        return _PW - 1 - px, _PH - 1 - py
    return _PH - 1 - py, px


def _read_touch(indev, data):
    try:
        points = _tab5.touch()
    except OSError:
        points = None
    if points:
        x, y = points[0]
        term = _tab5.rotation()
        if term != _rotation:
            x, y = _from_panel(*_to_panel(x, y, term), _rotation)
        data.point.x = x // _scale
        data.point.y = y // _scale
        data.state = lv.INDEV_STATE.PRESSED
    else:
        data.state = lv.INDEV_STATE.RELEASED


# --- Keyboard --------------------------------------------------------------
# Keys come as the terminal gets them (sys.stdin), escape sequences and all:
# the Tab5 Keyboard, or a terminal over USB. Ctrl+C still stops the program.

_poll = None
_keys = []
_pressed = None

_SEQ = {
    "[A": lv.KEY.UP,
    "[B": lv.KEY.DOWN,
    "[C": lv.KEY.RIGHT,
    "[D": lv.KEY.LEFT,
    "[H": lv.KEY.HOME,
    "[F": lv.KEY.END,
    "[3~": lv.KEY.DEL,
    "[Z": lv.KEY.PREV,
}

_CHAR = {
    "\r": lv.KEY.ENTER,
    "\n": lv.KEY.ENTER,
    "\t": lv.KEY.NEXT,
    "\x7f": lv.KEY.BACKSPACE,
    "\x08": lv.KEY.BACKSPACE,
}


def _read_stdin():
    c = None
    while c is not None or _poll.poll(0):
        if c is None:
            c = sys.stdin.read(1)
        if c == "\x1b":
            # Esc alone, or the start of a sequence ("\x1b[", then digits or
            # ";" up to a final letter or "~"): wait a little for more.
            c = sys.stdin.read(1) if _poll.poll(30) else None
            if c != "[":
                _keys.append(lv.KEY.ESC)
                continue  # c (if any) is a key of its own
            seq = "["
            while len(seq) < 8 and _poll.poll(30):
                seq += sys.stdin.read(1)
                if seq[-1] not in "0123456789;":
                    break
            if seq in _SEQ:
                _keys.append(_SEQ[seq])
        elif c in _CHAR:
            _keys.append(_CHAR[c])
        elif c >= " ":
            _keys.append(ord(c))
        c = None


def _read_keys(indev, data):
    # Each key is pressed in one read and let go in the next.
    global _pressed
    if _pressed is not None:
        data.key = _pressed
        data.state = lv.INDEV_STATE.RELEASED
        _pressed = None
        data.continue_reading = bool(_keys)
        return
    _read_stdin()
    if _keys:
        _pressed = _keys.pop(0)
        data.key = _pressed
        data.state = lv.INDEV_STATE.PRESSED
        data.continue_reading = True
    else:
        data.state = lv.INDEV_STATE.RELEASED


# --- Set-up and the loop ---------------------------------------------------


def init(rotation=None, scale=1, touch=True, keyboard=True):
    """Start LVGL on the screen and return its lv.display.

    rotation: 0..3, or None for the terminal's (tab5.rotation()).
    scale: 1 draws every pixel; 2 draws a quarter as many, each shown as 2x2
    (faster full-screen redraws, softer edges). touch and keyboard make an
    input device each; widgets made after init() are in the default group,
    so the keyboard reaches them (Tab and Shift+Tab move between them).

    Calling it again starts LVGL afresh: everything made before is gone.
    """
    global _disp, _stop, _scale, _rotation, _poll, _last
    if lv.is_initialized():
        lv.deinit()
    lv.init()
    _stop = False
    _last = time.ticks_ms()
    _rotation = _tab5.rotation() if rotation is None else rotation % 4
    _scale = scale
    fb = display.open(rotation=_rotation, scale=scale)
    w, h = display.size()
    buf = memoryview(fb)
    _disp = lv.display_create(w, h)
    _disp.set_color_format(lv.COLOR_FORMAT.RGB565)
    _disp.set_buffers(buf, None, len(buf), lv.DISPLAY_RENDER_MODE.DIRECT)
    _disp.set_flush_cb(_flush)
    if touch:
        indev = lv.indev_create()
        indev.set_type(lv.INDEV_TYPE.POINTER)
        indev.set_read_cb(_read_touch)
    if keyboard:
        group = lv.group_create()
        group.set_default()
        indev = lv.indev_create()
        indev.set_type(lv.INDEV_TYPE.KEYPAD)
        indev.set_read_cb(_read_keys)
        indev.set_group(group)
        _keys.clear()
        if _poll is None:
            _poll = select.poll()
            _poll.register(sys.stdin, select.POLLIN)
    return _disp


def stop():
    """Make run() return (from a callback, say)."""
    global _stop
    _stop = True


def run(until=None):
    """Run LVGL: timers, input, animations, drawing. Returns after stop(),
    when until() (if given, called each pass) returns true, or raises
    KeyboardInterrupt on Ctrl+C, which gives the screen back to the
    terminal. The picture stays up after a return; display.close() (or
    Ctrl+L) brings the terminal back."""
    global _stop
    if _disp is None:
        raise RuntimeError("ui.init() first")
    _stop = False
    while not _stop:
        wait = step()
        if until is not None and until():
            break
        time.sleep_ms(max(1, min(wait, 10)))


def step():
    """One pass of run(), for programs with a loop of their own."""
    global _last
    now = time.ticks_ms()
    lv.tick_inc(time.ticks_diff(now, _last))
    _last = now
    return lv.task_handler()
