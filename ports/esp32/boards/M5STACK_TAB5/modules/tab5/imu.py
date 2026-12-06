# The Tab5's IMU: a Bosch BMI270 (accelerometer and gyroscope) at I2C 0x68
# on the system bus.
#
#   from tab5 import imu
#   imu.acceleration()    # (x, y, z) in g
#   imu.gyro()            # (x, y, z) in degrees per second
#   imu.read()            # both at once (from the same sample)
#   imu.temperature()     # the chip's, in degrees Celsius
#   imu.init(accel_range=8, gyro_range=500, rate=200)
#
# The axes are the chip's own; see board.md for how they lie on the Tab5.
# The sensor is set up on first use, which takes about 0.3 s (its 8 KB
# configuration is loaded into it each time it is powered).

from machine import I2C
import struct
import time

ADDR = 0x68

_CHIP_ID = 0x00
_DATA_ACC = 0x0C  # acc x, y, z, then gyr x, y, z: int16 little-endian
_INTERNAL_STATUS = 0x21
_TEMPERATURE = 0x22
_ACC_CONF = 0x40
_ACC_RANGE = 0x41
_GYR_CONF = 0x42
_GYR_RANGE = 0x43
_INIT_CTRL = 0x59
_INIT_ADDR = 0x5B
_INIT_DATA = 0x5E
_PWR_CONF = 0x7C
_PWR_CTRL = 0x7D
_CMD = 0x7E

_ACC_RANGES = {2: 0, 4: 1, 8: 2, 16: 3}  # g
_GYR_RANGES = {2000: 0, 1000: 1, 500: 2, 250: 3, 125: 4}  # degrees/s
_RATES = {25: 6, 50: 7, 100: 8, 200: 9, 400: 10, 800: 11, 1600: 12}  # Hz

_i2c = None
_acc_scale = None  # g per count
_gyr_scale = None  # degrees/s per count
_buf = bytearray(12)


def _wr(reg, val):
    _i2c.writeto_mem(ADDR, reg, bytes((val,)))


def _rd(reg):
    return _i2c.readfrom_mem(ADDR, reg, 1)[0]


def _load_config():
    from tab5._bmi270 import CONFIG

    _wr(_PWR_CONF, 0)  # advanced power save off, to write the configuration
    time.sleep_us(450)
    _wr(_INIT_CTRL, 0)
    chunk = 256
    for i in range(0, len(CONFIG), chunk):
        w = i // 2  # INIT_ADDR counts 16-bit words
        _i2c.writeto_mem(ADDR, _INIT_ADDR, bytes((w & 0x0F, w >> 4)))
        _i2c.writeto_mem(ADDR, _INIT_DATA, CONFIG[i : i + chunk])
    _wr(_INIT_CTRL, 1)
    for _ in range(30):
        time.sleep_ms(5)
        if _rd(_INTERNAL_STATUS) & 0x0F == 1:
            return
    raise OSError("BMI270 initialisation failed")


def init(accel_range=4, gyro_range=2000, rate=100):
    """Set up the IMU: ranges in g (2, 4, 8, 16) and degrees/s (125, 250,
    500, 1000, 2000), and how many samples a second (25 .. 1600)."""
    global _i2c, _acc_scale, _gyr_scale
    if accel_range not in _ACC_RANGES:
        raise ValueError("accel_range")
    if gyro_range not in _GYR_RANGES:
        raise ValueError("gyro_range")
    if rate not in _RATES:
        raise ValueError("rate")
    if _i2c is None:
        _i2c = I2C(1)
    if _rd(_CHIP_ID) != 0x24:
        raise OSError("no BMI270")
    if _rd(_INTERNAL_STATUS) & 0x0F != 1:
        # Not configured since it was powered: soft reset, then load.
        _wr(_CMD, 0xB6)
        time.sleep_ms(2)
        _load_config()
    odr = _RATES[rate]
    _wr(_ACC_CONF, 0x80 | 0x20 | odr)  # performance mode, normal filter
    _wr(_ACC_RANGE, _ACC_RANGES[accel_range])
    _wr(_GYR_CONF, 0xC0 | 0x20 | odr)  # performance mode (filter and noise)
    _wr(_GYR_RANGE, _GYR_RANGES[gyro_range])
    _wr(_PWR_CTRL, 0x0E)  # accelerometer, gyroscope and temperature on
    _wr(_PWR_CONF, 0x02)  # advanced power save stays off
    _acc_scale = accel_range / 32768
    _gyr_scale = gyro_range / 32768
    time.sleep_ms(50)  # the gyroscope starts up in about 45 ms


def deinit():
    """Switch the accelerometer and gyroscope off (the chip then draws a few uA)."""
    global _acc_scale
    if _i2c is not None and _acc_scale is not None:
        _wr(_PWR_CTRL, 0)
        _wr(_PWR_CONF, 0x03)  # advanced power save
        _acc_scale = None


def _sample():
    if _acc_scale is None:
        init()
    _i2c.readfrom_mem_into(ADDR, _DATA_ACC, _buf)
    return struct.unpack("<6h", _buf)


def read():
    """((ax, ay, az), (gx, gy, gz)): acceleration in g, rotation in degrees/s."""
    v = _sample()
    a, g = _acc_scale, _gyr_scale
    return (v[0] * a, v[1] * a, v[2] * a), (v[3] * g, v[4] * g, v[5] * g)


def acceleration():
    """(x, y, z) in g."""
    return read()[0]


def gyro():
    """(x, y, z) in degrees per second."""
    return read()[1]


def temperature():
    """The chip's temperature, degrees Celsius."""
    if _acc_scale is None:
        init()
    t = struct.unpack("<h", _i2c.readfrom_mem(ADDR, _TEMPERATURE, 2))[0]
    return None if t == -32768 else 23 + t / 512
