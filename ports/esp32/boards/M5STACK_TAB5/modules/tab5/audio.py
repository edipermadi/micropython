# Audio on the M5Stack Tab5: ES8388 codec, speaker amplifier and headphone
# jack for output, ES7210 ADC with two microphones for input.
#
#   from tab5 import audio
#   audio.play_wav("/song.wav", volume=60)
#   audio.record_wav("/voice.wav", 5)
#
# The ES8388 (I2C 0x10 on the system bus) runs as an I2S slave with
# MCLK = 256 x sample rate and drives both the speaker amplifier and the
# headphone jack. The amplifier is switched by SPK_EN (pin 1 of the I/O
# expander at 0x43); headphones are detected on HP_DET (pin 7 of the same
# expander), and the speaker is muted while they are plugged in.
#
# The codec register sequence is Espressif's esp_codec_dev ES8388 driver
# (DAC path), as M5Stack's Tab5 BSP uses it. The speaker amplifier runs from
# 5V, so like M5Stack the DAC is kept 3.5 dB below full scale.
#
# The ES7210 (I2C 0x40) is also an I2S slave on the same clocks, with its
# SDOUT1 on GPIO28: microphone 1 in the left slot, microphone 2 in the right.
# Its register sequence is esp_codec_dev's ES7210 driver in slave mode. Output
# and input share the I2S pins, so they cannot run at the same time.

from machine import I2C, I2S, Pin
import struct
import _tab5

ES8388 = 0x10
ES7210 = 0x40
EXPANDER = 0x43
EXP_OUT = 0x05
EXP_IN = 0x0F
SPK_EN = 1 << 1
HP_DET = 1 << 7

# I2S pins: MCLK, BCLK, LRCK, DOUT (to the ES8388), DIN (from the ES7210).
MCK, SCK, WS, SD, SD_IN = 30, 27, 29, 26, 28
I2S_ID = 0

_i2c = None
_volume = _tab5._setting("volume")  # kept over restarts
if _volume is None:
    _volume = 60
_ready = False
_mic_gain = 30


def _bus():
    global _i2c
    if _i2c is None:
        _i2c = I2C(1)
    return _i2c


def _wr(reg, val, addr=ES8388):
    _bus().writeto_mem(addr, reg, bytes([val]))


def _mic_wr(reg, val):
    _bus().writeto_mem(ES7210, reg, bytes([val]))


def _mic_update(reg, mask, val):
    v = _bus().readfrom_mem(ES7210, reg, 1)[0]
    _mic_wr(reg, (v & ~mask) | (val & mask))


def _expander_update(mask, on):
    i2c = _bus()
    out = i2c.readfrom_mem(EXPANDER, EXP_OUT, 1)[0]
    out = (out | mask) if on else (out & ~mask)
    i2c.writeto_mem(EXPANDER, EXP_OUT, bytes([out]))


def headphones():
    """True while headphones are plugged in."""
    return bool(_bus().readfrom_mem(EXPANDER, EXP_IN, 1)[0] & HP_DET)


def speaker(on):
    """Switch the speaker amplifier on or off."""
    _expander_update(SPK_EN, on)


def auto_speaker():
    """Speaker on unless headphones are plugged in. Returns the new state."""
    on = not headphones()
    speaker(on)
    return on


def volume(percent=None):
    """Get or set the output volume, 0 (mute) .. 100."""
    global _volume
    if percent is None:
        return _volume
    percent = max(0, min(100, int(percent)))
    if percent != _volume:
        _tab5._setting("volume", percent)  # saved a second later
    _volume = percent
    if _ready:
        # DAC attenuation in 0.5 dB steps: 100 % = -3.5 dB, 1 % = -51 dB.
        reg = 0xC0 if _volume == 0 else 7 + (100 - _volume) * 95 // 100
        _wr(0x1A, reg)
        _wr(0x1B, reg)


def init():
    """Set up the codec (16-bit I2S slave) and the speaker. Safe to repeat."""
    global _ready
    if _ready:
        return
    speaker(False)  # no pops while the codec comes up
    for reg, val in (
        (0x19, 0x04),  # DAC mute
        (0x01, 0x50),
        (0x02, 0x00),  # power up
        (0x35, 0xA0),  # internal DLL off
        (0x37, 0xD0),
        (0x39, 0xD0),
        (0x08, 0x00),  # I2S slave
        (0x04, 0xC0),  # DAC and outputs off while configuring
        (0x00, 0x12),
        (0x17, 0x18),  # 16-bit I2S
        (0x18, 0x02),  # single speed, MCLK/LRCK = 256
        (0x26, 0x00),
        (0x27, 0x90),  # left DAC to left mixer, 0 dB
        (0x2A, 0x90),  # right DAC to right mixer, 0 dB
        (0x2B, 0x80),  # ADC and DAC share LRCK
        (0x2D, 0x00),
        (0x2E, 0x1E),  # LOUT1/ROUT1 0 dB
        (0x2F, 0x1E),
        (0x30, 0x00),  # LOUT2/ROUT2
        (0x31, 0x00),
        (0x03, 0x09),  # ADC (microphones) left as esp_codec_dev leaves it
        (0x04, 0x3C),  # DAC and all outputs on
        (0x19, 0x00),  # unmute
    ):
        _wr(reg, val)
    _ready = True
    volume(_volume)
    auto_speaker()


def output(rate, channels=2, ibuf=16384):
    """Return a machine.I2S for 16-bit audio at `rate` Hz, codec set up."""
    init()
    return I2S(
        I2S_ID,
        sck=Pin(SCK),
        ws=Pin(WS),
        sd=Pin(SD),
        mck=Pin(MCK),
        mode=I2S.TX,
        bits=16,
        format=I2S.MONO if channels == 1 else I2S.STEREO,
        rate=rate,
        ibuf=ibuf,
    )


def _wav_info(f):
    # Returns (channels, rate, bits, data_size), leaving f at the samples.
    riff = f.read(12)
    if len(riff) < 12 or riff[:4] != b"RIFF" or riff[8:12] != b"WAVE":
        raise ValueError("not a WAV file")
    fmt = None
    while True:
        hdr = f.read(8)
        if len(hdr) < 8:
            raise ValueError("no data chunk")
        cid = hdr[:4]
        size = struct.unpack("<I", hdr[4:])[0]
        if cid == b"fmt ":
            fmt = f.read(size)
            if size & 1:
                f.read(1)
        elif cid == b"data":
            break
        else:
            f.seek(size + (size & 1), 1)
    if fmt is None:
        raise ValueError("no fmt chunk")
    tag, channels, rate, _, _, bits = struct.unpack("<HHIIHH", fmt[:16])
    if tag not in (1, 0xFFFE):
        raise ValueError("only PCM WAV is supported")
    return channels, rate, bits, size


def play_wav(path, volume=None):
    """Play a 16-bit PCM WAV file (mono or stereo, any common rate).

    Blocks until the end; Ctrl-C stops it. The speaker follows the headphone
    jack while playing.
    """
    if volume is not None:
        globals()["volume"](volume)
    with open(path, "rb") as f:
        channels, rate, bits, size = _wav_info(f)
        if bits != 16 or channels not in (1, 2):
            raise ValueError("only 16-bit mono or stereo WAV is supported")
        i2s = output(rate, channels)
        buf = bytearray(4096)
        mv = memoryview(buf)
        remaining = size
        blocks = 0
        try:
            while remaining > 0:
                n = f.readinto(mv[: min(len(buf), remaining)])
                if not n:
                    break
                i2s.write(mv[:n])
                remaining -= n
                blocks += 1
                if blocks % 16 == 0:
                    auto_speaker()
        finally:
            i2s.deinit()


# ---------------------------------------------------------------------------
# Microphones


def _gain_code(db):
    # ES7210 PGA: 0..33 dB in 3 dB steps (codes 0..11), then 34.5, 36, 37.5 dB.
    db += 0.5
    if db < 33:
        return 0 if db < 3 else int(db / 3)
    return 11 if db < 34.5 else 12 if db < 36 else 13 if db < 37 else 14


def mic_gain(db=None):
    """Get or set the microphone gain in dB, 0 .. 37.5 (default 30)."""
    global _mic_gain
    if db is None:
        return _mic_gain
    _mic_gain = max(0, min(37.5, db))
    code = _gain_code(_mic_gain)
    for reg in (0x43, 0x44):
        _mic_update(reg, 0x0F, code)


def _mic_select():
    # Microphones 1 and 2 on, 3 and 4 off; not TDM.
    for i in range(4):
        _mic_update(0x43 + i, 0x10, 0x00)
    _mic_wr(0x4B, 0xFF)
    _mic_wr(0x4C, 0xFF)
    code = _gain_code(_mic_gain)
    for reg in (0x43, 0x44):
        _mic_update(0x01, 0x0B, 0x00)
        _mic_wr(0x4B, 0x00)
        _mic_update(reg, 0x10, 0x10)
        _mic_update(reg, 0x0F, code)
    _mic_wr(0x12, 0x00)


def _mic_start():
    # esp_codec_dev es7210_open (slave), set_fs (16-bit I2S) and start. The
    # I2S clocks must already be running.
    for reg, val in (
        (0x00, 0xFF),  # reset
        (0x00, 0x41),
        (0x01, 0x3F),  # clocks off
        (0x09, 0x30),  # chip state cycle
        (0x0A, 0x30),  # power-on state cycle
        (0x23, 0x2A),  # high-pass filters
        (0x22, 0x0A),
        (0x20, 0x0A),
        (0x21, 0x2A),
    ):
        _mic_wr(reg, val)
    _mic_update(0x08, 0x01, 0x00)  # slave
    _mic_wr(0x40, 0x43)  # analog power, VMID 5k
    _mic_wr(0x41, 0x70)  # mic 1/2 bias 2.87 V
    _mic_wr(0x42, 0x70)
    _mic_wr(0x07, 0x20)  # OSR
    _mic_wr(0x02, 0xC1)
    _mic_select()
    off = _bus().readfrom_mem(ES7210, 0x01, 1)[0]
    _mic_update(0x11, 0xE0, 0x60)  # 16-bit
    _mic_update(0x11, 0x03, 0x00)  # I2S format
    _mic_wr(0x01, off)
    _mic_wr(0x06, 0x00)  # power up
    _mic_wr(0x40, 0x43)
    for reg in (0x47, 0x48, 0x49, 0x4A):
        _mic_wr(reg, 0x08)
    _mic_select()
    _mic_wr(0x40, 0x43)
    _mic_wr(0x00, 0x71)
    _mic_wr(0x00, 0x41)


def mic_stop():
    """Power the microphone ADC down."""
    for reg in (0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C):
        _mic_wr(reg, 0xFF)
    _mic_wr(0x40, 0xC0)
    _mic_wr(0x01, 0x7F)
    _mic_wr(0x06, 0x07)


def mic_input(rate=16000, channels=1, ibuf=16384):
    """Return a machine.I2S reading 16-bit samples from the microphones.

    channels=1 gives microphone 1 only; channels=2 gives both (left = mic 1,
    right = mic 2). Call mic_stop() after deinit() to save power.
    """
    i2s = I2S(
        I2S_ID,
        sck=Pin(SCK),
        ws=Pin(WS),
        sd=Pin(SD_IN),
        mck=Pin(MCK),
        mode=I2S.RX,
        bits=16,
        format=I2S.MONO if channels == 1 else I2S.STEREO,
        rate=rate,
        ibuf=ibuf,
    )
    _mic_start()
    return i2s


def _wav_header(rate, channels, data_size):
    return (
        b"RIFF" + struct.pack("<I", 36 + data_size) + b"WAVE"
        + b"fmt " + struct.pack("<IHHIIHH", 16, 1, channels, rate, rate * channels * 2, channels * 2, 16)
        + b"data" + struct.pack("<I", data_size)
    )


def record_wav(path, seconds, rate=16000, channels=1):
    """Record from the microphones into a 16-bit PCM WAV file.

    Blocks for `seconds`; Ctrl-C stops early and still leaves a valid file.
    """
    total = int(seconds * rate) * channels * 2
    i2s = mic_input(rate, channels)
    buf = bytearray(4096)
    mv = memoryview(buf)
    written = 0
    try:
        # Drop the first 100 ms while the ADC settles.
        skip = rate // 10 * channels * 2
        while skip > 0:
            skip -= i2s.readinto(mv[: min(len(buf), skip)])
        with open(path, "wb") as f:
            f.write(_wav_header(rate, channels, 0))
            try:
                while written < total:
                    n = i2s.readinto(mv[: min(len(buf), total - written)])
                    f.write(mv[:n])
                    written += n
            finally:
                f.seek(0)
                f.write(_wav_header(rate, channels, written))
    finally:
        i2s.deinit()
        mic_stop()
    return written // (channels * 2)


def level(seconds=0.5, rate=16000):
    """Peak and RMS of each microphone over `seconds`, as ((peak, rms), (peak, rms))."""
    i2s = mic_input(rate, 2)
    buf = bytearray(int(seconds * rate) * 4)
    try:
        i2s.readinto(buf)  # settle
        mv = memoryview(buf)
        got = 0
        while got < len(buf):
            got += i2s.readinto(mv[got:])
    finally:
        i2s.deinit()
        mic_stop()
    out = []
    for ch in (0, 1):
        peak = 0
        acc = 0
        n = len(buf) // 4
        for i in range(n):
            v = struct.unpack_from("<h", buf, i * 4 + ch * 2)[0]
            peak = max(peak, abs(v))
            acc += v * v
        out.append((peak, int((acc / n) ** 0.5)))
    return tuple(out)
