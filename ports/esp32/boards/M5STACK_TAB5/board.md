The M5Stack Tab5 is an ESP32-P4 (chip revision v1.x) tablet with a 5" 720x1280
MIPI-DSI touch display, 16MiB flash, 32MiB PSRAM, an ESP32-C6 for Wi-Fi 6 and
BLE (via ESP-Hosted over SDIO), a microSD slot and audio codecs.

This firmware shows the MicroPython REPL on the display and takes input from
the Tab5 Keyboard accessory (A164) on Ext.Port1, so the Tab5 can be used
without a computer. The REPL on the USB-C port works at the same time: output
goes to both, and input is accepted from both.

- All three panels the Tab5 has shipped with (ILI9881C, ST7123, ST7121) are
  detected at start-up. `tab5.panel()` returns the one found.
- Text is drawn in Meslo LG S (anti-aliased, with a bold face), 106x31
  characters in landscape and 60x55 in portrait. It
  understands the VT100 sequences the REPL uses, plus colours (`ESC[...m`).
- Ctrl+letter on the keyboard sends the control character, so Ctrl-C
  interrupts a running program, Ctrl-D soft-resets and Ctrl-E enters paste mode.
  Alt sends an ESC prefix.
- The keyboard can be plugged in at any time; it is looked for once a second.

The `tab5` module:

```python
import tab5
tab5.rotation(3)       # 0/2 portrait, 1/3 landscape (clears the screen)
tab5.size()            # (cols, rows)
tab5.clear()
tab5.term(False)       # stop mirroring the REPL to the display
tab5.panel()           # 'ILI9881C', 'ST7123' or 'ST7121'
tab5.keyboard()        # keyboard firmware version, or None if not attached
tab5.keyboard_leds((0, 0, 32), (32, 0, 0))   # the keyboard's two RGB LEDs
tab5.keyboard_events() # last raw key events, eg [(0, b'enter')]
tab5.poweroff()        # switch off, accessory 5V too (deep sleep while on USB)
```

Pressing the BOOT button (GPIO35) also powers off, whether the REPL is idle
or a program is running.

To sleep and wake up again after a time, use `machine.deepsleep(ms)`; the
board restarts from the beginning when it wakes.

The backlight (GPIO22) is switched fully on at start-up. To dim it:

```python
from machine import Pin, PWM
bl = PWM(Pin(22), freq=5000, duty_u16=20000)
```

Pins and buses used by the firmware:

- System I2C (SDA 31, SCL 32): used during start-up to power the board through
  its two PI4IOE5V6408 I/O expanders and to identify the panel, then released.
  `machine.I2C(1)` uses these pins by default.
- Keyboard: LP I2C (SDA 0, SCL 1), INT on GPIO50. Both HP I2C controllers stay
  free for `machine.I2C`.
- ESP32-C6: SDIO slot 1 (CLK 12, CMD 13, D0-D3 11, 10, 9, 8), reset on GPIO15.
- microSD: SDMMC slot 0 (`machine.SDCard()` defaults).

This build is for ESP32-P4 revision v1.x chips, as fitted to the Tab5 it was
developed on. `esptool chip-id` shows the revision of yours.
