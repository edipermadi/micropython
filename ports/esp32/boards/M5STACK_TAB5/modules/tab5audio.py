# Audio output on the M5Stack Tab5: ES8388 codec, speaker amplifier and
# headphone jack.
#
#   import tab5audio
#   tab5audio.play_wav("/sd/song.wav", volume=60)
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

from machine import I2C, I2S, Pin
import struct

ES8388 = 0x10
EXPANDER = 0x43
EXP_OUT = 0x05
EXP_IN = 0x0F
SPK_EN = 1 << 1
HP_DET = 1 << 7

# I2S pins: MCLK, BCLK, LRCK, DOUT (to the codec).
MCK, SCK, WS, SD = 30, 27, 29, 26
I2S_ID = 0

_i2c = None
_volume = 60
_ready = False


def _bus():
    global _i2c
    if _i2c is None:
        _i2c = I2C(1)
    return _i2c


def _wr(reg, val):
    _bus().writeto_mem(ES8388, reg, bytes([val]))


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
    _volume = max(0, min(100, int(percent)))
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
