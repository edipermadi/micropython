# Spectrum analyser and audio test for the M5Stack Tab5.
#
#   import spectrum        (copied to the microSD card)
#
# Draws a live spectrum (64 bands, 50 Hz .. 8 kHz) with tab5.display, from:
#
#   M  the microphones (mic 1, 16 kHz)
#   T  a test tone on the speaker / headphones   (Left/Right: frequency)
#   S  a sweep, 50 Hz .. 7.5 kHz in 10 s, repeated
#   N  white noise (a flat spectrum)
#
#   Up/Down     the test signal's level (6 dB steps)
#   G / g       microphone gain up / down (3 dB steps)
#   + / -       speaker volume
#   Q, Esc      quit (Ctrl-C too)
#
# A tap on the screen goes to the next mode, so the keyboard isn't needed.
# The test signals are analysed as they are sent to the codec; the speaker
# and microphones share the I2S bus, so they can't run at the same time.
#
# The FFT is 512 points, fixed point, in viper (about 2.5 ms). Drawing is on
# a 640x360 canvas that display.show() enlarges 2x, which is 4x less to draw
# than the full screen.

import array
import math
import micropython
import select
import sys
import time

import framebuf
import tab5
from tab5 import audio, display

RATE = 16000
N = 512  # FFT size: 31.25 Hz bins
LOG2N = 9
BANDS = 64
F_LO = 50
DB_MIN = -90  # the bottom of the scale, dBFS
OUT_BLOCK = 800  # samples written per frame for the test signals (50 ms)
SCALE = 2  # canvas pixels are 2x2 on the screen

MODES = ("mic", "tone", "sweep", "noise")
MODE_KEYS = {"m": "mic", "t": "tone", "s": "sweep", "n": "noise"}

# ---------------------------------------------------------------------------
# Tables.

_win = array.array("i", (int(16384 * (1 - math.cos(2 * math.pi * i / N))) for i in range(N)))  # Hann, Q15
_cos = array.array("i", (int(32767 * math.cos(2 * math.pi * k / N)) for k in range(N // 2)))
_sin = array.array("i", (int(-32767 * math.sin(2 * math.pi * k / N)) for k in range(N // 2)))
_sine = array.array("i", (int(32767 * math.sin(2 * math.pi * i / 1024)) for i in range(1024)))
_re = array.array("i", bytearray(4 * N))
_im = array.array("i", bytearray(4 * N))
_power = array.array("i", bytearray(4 * BANDS))

# Band b covers FFT bins _edge[b] .. _edge[b + 1] - 1 (at least one), log spaced.
_edge = array.array("i", bytearray(4 * (BANDS + 1)))
for _b in range(BANDS + 1):
    _f = F_LO * (RATE / 2 / F_LO) ** (_b / BANDS)
    _edge[_b] = min(N // 2, max(1, int(_f * N / RATE + 0.5)))
for _b in range(1, BANDS + 1):
    if _edge[_b] <= _edge[_b - 1]:
        _edge[_b] = min(N // 2, _edge[_b - 1] + 1)

# A full-scale sine's bin, after the window and the FFT's 1/N: (32767/4)^2/4.
_REF_DB = 10 * math.log10((32767 / 4) ** 2 / 4)


# ---------------------------------------------------------------------------
# Signal processing (viper: machine words, so all fixed point).


@micropython.viper
def _prepare(src: ptr16, n: int, win: ptr32, re: ptr32, im: ptr32) -> int:
    # Window the int16 samples into re (im = 0), shifted up as far as they
    # go (block floating point); returns the shift.
    peak = 0
    i = 0
    while i < n:
        v = int(src[i])
        if v & 0x8000:
            v -= 0x10000
        if v < 0:
            v = -v
        if v > peak:
            peak = v
        i += 1
    shift = 0
    while shift < 8 and (peak << (shift + 1)) < 16384:
        shift += 1
    i = 0
    while i < n:
        v = int(src[i])
        if v & 0x8000:
            v -= 0x10000
        re[i] = ((v << shift) * win[i] + 16384) >> 15
        im[i] = 0
        i += 1
    return shift


@micropython.viper
def _fft(re: ptr32, im: ptr32, n: int, log2n: int, wr: ptr32, wi: ptr32):
    # In place, radix 2, each stage halved so nothing overflows (output / n).
    j = 0
    i = 0
    while i < n - 1:
        if i < j:
            t = re[i]
            re[i] = re[j]
            re[j] = t
            t = im[i]
            im[i] = im[j]
            im[j] = t
        k = n >> 1
        while k <= j:
            j -= k
            k >>= 1
        j += k
        i += 1
    stage = 1
    while stage <= log2n:
        size = 1 << stage
        half = size >> 1
        tshift = log2n - stage  # twiddle index step = n / size
        start = 0
        while start < n:
            k = 0
            while k < half:
                c = wr[k << tshift]
                s = wi[k << tshift]
                a = start + k
                b = a + half
                br = re[b]
                bi = im[b]
                # Rounded, not truncated: truncation's bias shows as spurs.
                tr = (br * c - bi * s + 16384) >> 15
                ti = (br * s + bi * c + 16384) >> 15
                ar = re[a]
                ai = im[a]
                re[a] = (ar + tr + 1) >> 1
                im[a] = (ai + ti + 1) >> 1
                re[b] = (ar - tr + 1) >> 1
                im[b] = (ai - ti + 1) >> 1
                k += 1
            start += size
        stage += 1


@micropython.viper
def _bands(re: ptr32, im: ptr32, edge: ptr32, nb: int, out: ptr32):
    # The biggest bin power (/4, to stay in 32 bits) in each band.
    b = 0
    while b < nb:
        k = edge[b]
        end = edge[b + 1]
        if end <= k:
            end = k + 1
        m = 0
        while k < end:
            r = re[k]
            q = im[k]
            p = ((r * r) >> 2) + ((q * q) >> 2)
            if p > m:
                m = p
            k += 1
        out[b] = m
        b += 1


@micropython.viper
def _tone(dst: ptr16, n: int, phase: int, inc: int, table: ptr32, amp: int) -> int:
    # Sine samples (int16) from a 1024-entry table, interpolated; phase is in
    # 1/65536 of a table step. Returns the phase to carry on from.
    mask = (1024 << 16) - 1
    i = 0
    while i < n:
        k = phase >> 16
        a = table[k]
        b = table[(k + 1) & 1023]
        v = a + (((b - a) * ((phase >> 1) & 0x7FFF)) >> 15)
        v = (v * amp) >> 15
        dst[i] = v & 0xFFFF
        phase = (phase + inc) & mask
        i += 1
    return phase


@micropython.viper
def _noise(dst: ptr16, n: int, seed: int, amp: int) -> int:
    i = 0
    while i < n:
        seed = seed * 1664525 + 1013904223  # (constants small enough for viper)
        v = ((seed >> 16) & 0xFFFF) - 32768
        dst[i] = ((v * amp) >> 15) & 0xFFFF
        i += 1
    return seed


def analyse(samples):
    """dBFS for each band, from N int16 samples (a bytes-like object)."""
    shift = _prepare(samples, N, _win, _re, _im)
    _fft(_re, _im, N, LOG2N, _cos, _sin)
    _bands(_re, _im, _edge, BANDS, _power)
    offset = _REF_DB + 6.0206 * shift
    out = []
    for p in _power:
        out.append(10 * math.log10(p) - offset if p > 0 else DB_MIN)
    return out


# ---------------------------------------------------------------------------
# Drawing.

GRID = display.rgb(40, 40, 60)
LABEL = display.rgb(150, 150, 170)
TITLE = display.rgb(120, 200, 255)
PEAK = display.WHITE
LOW = display.rgb(0, 200, 80)
MID = display.rgb(230, 200, 0)
HIGH = display.rgb(240, 50, 40)


def big_text(fb, text, x, y, color, scale=2):
    # framebuf's 8x8 font, scaled up.
    w = len(text) * 8
    if w == 0:
        return
    small = framebuf.FrameBuffer(bytearray((w + 7) // 8 * 8), w, 8, framebuf.MONO_HLSB)
    small.text(text, 0, 0, 1)
    for yy in range(8):
        run = -1
        for xx in range(w + 1):
            on = xx < w and small.pixel(xx, yy)
            if on and run < 0:
                run = xx
            elif not on and run >= 0:
                fb.fill_rect(x + run * scale, y + yy * scale, (xx - run) * scale, scale, color)
                run = -1


class Screen:
    def __init__(self):
        self.fb = display.open(scale=SCALE)
        self.w, self.h = display.size()
        self.top = 62
        self.bottom = self.h - 34
        self.left = 36
        self.right = self.w - 8
        self.fb.fill(display.BLACK)
        self.scale()
        display.show()

    def db_y(self, db):
        db = max(DB_MIN, min(0, db))
        return self.bottom - int((db - DB_MIN) * (self.bottom - self.top) / -DB_MIN)

    def scale(self):
        fb = self.fb
        for db in range(0, DB_MIN - 1, -10):
            big_text(fb, "%4d" % db, 0, self.db_y(db) - 4, LABEL, 1)
        last = -100
        for f in (100, 200, 500, 1000, 2000, 5000):
            x = self.freq_x(f)
            if x - last < 40:
                continue  # too close to the last label
            last = x
            fb.vline(x, self.bottom + 2, 4, LABEL)
            label = "%dk" % (f // 1000) if f >= 1000 else str(f)
            big_text(fb, label, x - len(label) * 4, self.bottom + 8, LABEL, 1)
        big_text(fb, "dBFS", 0, self.top - 14, LABEL, 1)
        big_text(fb, "Hz", self.right - 16, self.bottom + 8, LABEL, 1)
        help_text = "M mic T tone S sweep N noise  <> freq  ^v level  G/g gain  +/- vol  Q quit"
        big_text(fb, help_text, 4, self.h - 11, LABEL, 1)

    def freq_x(self, f):
        # Where frequency f is, from the bands' real edges (the low ones are
        # wider than a log scale would make them: at least one FFT bin).
        k = f * N / RATE
        bw = (self.right - self.left) / BANDS
        for b in range(BANDS):
            lo, hi = _edge[b], max(_edge[b + 1], _edge[b] + 1)
            if k < hi:
                return self.left + int((b + max(0, k - lo) / (hi - lo)) * bw)
        return self.right

    def header(self, title, info):
        fb = self.fb
        fb.fill_rect(0, 0, self.w, self.top - 16, display.BLACK)
        big_text(fb, title, 4, 4, TITLE, 2)
        big_text(fb, info, 4, 26, display.WHITE, 1)
        display.show(0, 0, self.w, self.top - 16)

    def bars(self, levels, peaks):
        fb = self.fb
        x0, y0 = self.left, self.top
        fb.fill_rect(x0, y0, self.right - x0, self.bottom - y0 + 1, display.BLACK)
        for db in range(-10, DB_MIN, -10):
            fb.hline(x0, self.db_y(db), self.right - x0, GRID)
        bw = (self.right - x0) / BANDS
        y_mid, y_high = self.db_y(-40), self.db_y(-15)
        for b in range(BANDS):
            x = x0 + int(b * bw)
            w = max(1, int((b + 1) * bw) - int(b * bw) - 2)
            y = self.db_y(levels[b])
            if y < self.bottom:
                # Green below -40 dBFS, yellow to -15, red above.
                fb.fill_rect(x, max(y, y_mid), w, self.bottom - max(y, y_mid), LOW)
                if y < y_mid:
                    fb.fill_rect(x, max(y, y_high), w, y_mid - max(y, y_high), MID)
                if y < y_high:
                    fb.fill_rect(x, y, w, y_high - y, HIGH)
            if peaks[b] > DB_MIN + 1:
                fb.hline(x, self.db_y(peaks[b]), w, PEAK)
        display.show(x0, y0, self.right - x0, self.bottom - y0 + 1)


# ---------------------------------------------------------------------------
# Input: keys (as the terminal sends them) and taps.

_poll = select.poll()
_poll.register(sys.stdin, select.POLLIN)


def keys():
    out = []
    while _poll.poll(0):
        c = sys.stdin.read(1)
        if c == "\x1b":
            seq = ""
            for _ in range(2):
                if _poll.poll(30):
                    seq += sys.stdin.read(1)
            out.append({"[A": "up", "[B": "down", "[C": "right", "[D": "left"}.get(seq, "esc"))
        else:
            out.append(c)
    return out


class Taps:
    def __init__(self):
        self.down = False

    def tapped(self):
        try:
            touching = bool(tab5.touch())
        except Exception:
            return False
        tap = touching and not self.down
        self.down = touching
        return tap


# ---------------------------------------------------------------------------
# The analyser.


class Analyser:
    def __init__(self):
        self.mode = None
        self.i2s = None
        self.freq = 1000.0
        self.level_db = -12
        self.sweep_t0 = 0
        self.phase = 0
        self.seed = 1
        self.out = bytearray(2 * OUT_BLOCK)
        self.inp = bytearray(2 * N)
        self.levels = [DB_MIN] * BANDS
        self.peaks = [DB_MIN] * BANDS

    def stop(self):
        if self.i2s is not None:
            self.i2s.deinit()
            self.i2s = None
        if self.mode == "mic":
            audio.mic_stop()

    def start(self, mode):
        self.stop()
        self.mode = mode
        if mode == "mic":
            # (A smaller ibuf than the default makes the I2S driver read
            # far slower than real time.)
            self.i2s = audio.mic_input(RATE, 1)
            for _ in range(4):  # let the ADC settle (~130 ms)
                self.i2s.readinto(self.inp)
            self.due = 0
            self.read_at = time.ticks_ms()
        else:
            self.i2s = audio.output(RATE, 1)
            self.sweep_t0 = time.ticks_ms()

    def info(self):
        if self.mode == "mic":
            return "Microphone  gain %.1f dB" % audio.mic_gain()
        vol = "volume %d%%%s" % (audio.volume(), "" if audio.volume() else " (muted)")
        where = "headphones" if audio.headphones() else "speaker"
        if self.mode == "noise":
            return "White noise %d dBFS  %s  %s" % (self.level_db, where, vol)
        name = "Sweep" if self.mode == "sweep" else "Tone"
        return "%s %d Hz %d dBFS  %s  %s" % (name, self.freq, self.level_db, where, vol)

    def frame(self):
        """One block of samples, analysed; True if the header should change."""
        if self.mode == "mic":
            # Read as much as came in since the last frame, so what is shown
            # doesn't fall behind; analyse the newest N samples.
            now = time.ticks_ms()
            self.due += time.ticks_diff(now, self.read_at) * RATE // 1000
            self.read_at = now
            self.due = min(self.due, 8 * N)
            while True:
                self.i2s.readinto(self.inp)
                self.due -= N
                if self.due < N:
                    break
            self.due = max(self.due, 0)
            return analyse(self.inp), False
        amp = int(32767 * 10 ** (self.level_db / 20))
        changed = False
        if self.mode == "noise":
            self.seed = _noise(self.out, OUT_BLOCK, self.seed, amp)
        else:
            if self.mode == "sweep":
                t = time.ticks_diff(time.ticks_ms(), self.sweep_t0) % 10000 / 10000
                self.freq = 50 * (7500 / 50) ** t
                changed = True
            inc = int(self.freq * 1024 * 65536 / RATE)
            self.phase = _tone(self.out, OUT_BLOCK, self.phase, inc, _sine, amp)
        self.i2s.write(self.out)  # blocks while the codec's buffer is full
        return analyse(memoryview(self.out)[: 2 * N]), changed

    def key(self, k):
        if k in MODE_KEYS:
            self.start(MODE_KEYS[k])
        elif k == "right":
            self.freq = min(7800, self.freq * 2 ** (1 / 12))
        elif k == "left":
            self.freq = max(40, self.freq / 2 ** (1 / 12))
        elif k == "up":
            self.level_db = min(0, self.level_db + 6)
        elif k == "down":
            self.level_db = max(-60, self.level_db - 6)
        elif k == "G":
            audio.mic_gain(min(37.5, audio.mic_gain() + 3))
        elif k == "g":
            audio.mic_gain(max(0, audio.mic_gain() - 3))
        elif k in "+=":
            audio.volume(min(100, audio.volume() + 10))
        elif k in "-_":
            audio.volume(max(0, audio.volume() - 10))
        else:
            return False
        return True


fps_by_mode = {}  # frames a second seen in each mode, for testing


def main(mode="mic"):
    screen = Screen()
    an = Analyser()
    taps = Taps()
    try:
        an.start(mode)
        screen.header("Tab5 Spectrum", an.info())
        frames = 0
        t0 = time.ticks_ms()
        fps = 0
        while True:
            redraw = False
            for k in keys():
                if k in ("q", "Q", "esc"):
                    return
                redraw |= an.key(k)
            if taps.tapped():
                an.start(MODES[(MODES.index(an.mode) + 1) % len(MODES)])
                redraw = True
            levels, changed = an.frame()
            for b in range(BANDS):
                # Bars fall at most 4 dB a frame; peaks hold, then fall slowly.
                an.levels[b] = max(levels[b], an.levels[b] - 4)
                an.peaks[b] = max(an.levels[b], an.peaks[b] - 0.5)
            screen.bars(an.levels, an.peaks)
            frames += 1
            dt = time.ticks_diff(time.ticks_ms(), t0)
            if dt >= 1000:
                fps = frames * 1000 // dt
                fps_by_mode[an.mode] = fps
                frames, t0 = 0, time.ticks_ms()
                redraw = True
            if redraw or (changed and frames % 5 == 0):
                screen.header("Tab5 Spectrum", "%s  %d fps" % (an.info(), fps))
    finally:
        an.stop()
        display.close()


main()
