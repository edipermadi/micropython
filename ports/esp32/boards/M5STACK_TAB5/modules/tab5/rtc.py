# The Tab5's real-time clock: an Epson RX8130CE at I2C 0x32 on the system
# bus, kept running by the battery while the Tab5 is off.
#
#   from tab5 import rtc
#   rtc.datetime()          # (year, month, day, weekday, hours, minutes, seconds, 0)
#   rtc.datetime((2026, 12, 6, 6, 21, 30, 0, 0))   # sets the chip and the system clock
#   rtc.save()              # the system clock (eg after ntptime.settime()) into the chip
#   rtc.load()              # the chip's time into the system clock
#   rtc.ntp()               # set both from the network (Wi-Fi connected)
#
# The tuple is as machine.RTC().datetime()'s: weekday 0 is Monday. The time
# kept is whatever it was set to (UTC from ntp()); the chip has no time
# zone. At power-up tab5_boot.py calls load(), so time.time() and
# time.localtime() are right from the start.

from machine import I2C, RTC
import time

ADDR = 0x32

_SEC = 0x10  # seconds .. year: 7 BCD registers
_FLAG = 0x1D
_CTRL0 = 0x1E
_CTRL1 = 0x1F

_FLAG_VLF = 0x02  # the oscillator stopped (power lost): the time is wrong
_CTRL0_STOP = 0x40
_CTRL1_BATTERY = 0x30  # INIEN, CHGEN: switch over to (and charge) the backup

_i2c = None


def _bus():
    global _i2c
    if _i2c is None:
        _i2c = I2C(1)
    return _i2c


def _bcd(v):
    return (v >> 4) * 10 + (v & 0x0F)


def _tobcd(v):
    return (v // 10) << 4 | v % 10


def valid():
    """Whether the chip holds a time (it has been set, and kept running)."""
    i2c = _bus()
    if i2c.readfrom_mem(ADDR, _FLAG, 1)[0] & _FLAG_VLF:
        return False
    r = i2c.readfrom_mem(ADDR, _SEC, 7)
    if any((b & 0x0F) > 9 for b in r[:3] + r[4:]):
        return False
    month, day = _bcd(r[5] & 0x1F), _bcd(r[4] & 0x3F)
    return 1 <= month <= 12 and 1 <= day <= 31 and _bcd(r[2] & 0x3F) < 24


def datetime(dt=None):
    """Get the chip's time, as machine.RTC().datetime() gives it (None if the
    chip doesn't hold one), or set the chip and the system clock to dt."""
    i2c = _bus()
    if dt is None:
        if not valid():
            return None
        r = i2c.readfrom_mem(ADDR, _SEC, 7)
        y, mo, d = 2000 + _bcd(r[6]), _bcd(r[5] & 0x1F), _bcd(r[4] & 0x3F)
        h, mi, s = _bcd(r[2] & 0x3F), _bcd(r[1] & 0x7F), _bcd(r[0] & 0x7F)
        wd = time.localtime(time.mktime((y, mo, d, 0, 0, 0, 0, 0)))[6]
        return (y, mo, d, wd, h, mi, s, 0)
    y, mo, d, _, h, mi, s = dt[:7]
    if not 2000 <= y <= 2099:
        raise ValueError("year")
    # Normalise (and get the weekday) through mktime.
    y, mo, d, h, mi, s, wd = time.localtime(time.mktime((y, mo, d, h, mi, s, 0, 0)))[:7]
    regs = bytes(
        (
            _tobcd(s),
            _tobcd(mi),
            _tobcd(h),
            1 << ((wd + 1) % 7),  # the chip's week register: bit 0 Sunday
            _tobcd(d),
            _tobcd(mo),
            _tobcd(y - 2000),
        )
    )
    ctrl0 = i2c.readfrom_mem(ADDR, _CTRL0, 1)[0]
    i2c.writeto_mem(ADDR, _CTRL0, bytes((ctrl0 | _CTRL0_STOP,)))
    i2c.writeto_mem(ADDR, _SEC, regs)
    i2c.writeto_mem(ADDR, _CTRL0, bytes((ctrl0 & ~_CTRL0_STOP,)))
    flag = i2c.readfrom_mem(ADDR, _FLAG, 1)[0]
    i2c.writeto_mem(ADDR, _FLAG, bytes((flag & ~_FLAG_VLF,)))
    ctrl1 = i2c.readfrom_mem(ADDR, _CTRL1, 1)[0]
    if ctrl1 & _CTRL1_BATTERY != _CTRL1_BATTERY:
        i2c.writeto_mem(ADDR, _CTRL1, bytes((ctrl1 | _CTRL1_BATTERY,)))
    RTC().datetime((y, mo, d, wd, h, mi, s, 0))


def load():
    """Set the system clock from the chip; False if the chip has no time."""
    dt = datetime()
    if dt is None:
        return False
    RTC().datetime(dt)
    return True


def save():
    """Set the chip to the system clock."""
    # Wait for the next second to begin, so the chip starts it on time.
    t = time.time()
    while time.time() == t:
        time.sleep_ms(5)
    datetime(RTC().datetime())


def ntp(host=None):
    """Set the system clock and the chip from an NTP server (UTC)."""
    import ntptime

    if host:
        ntptime.host = host
    ntptime.settime()
    save()
