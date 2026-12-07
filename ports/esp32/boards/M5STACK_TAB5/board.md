The M5Stack Tab5 is an ESP32-P4 (chip revision v1.x) tablet with a 5" 720x1280
MIPI-DSI touch display, 16MiB flash, 32MiB PSRAM, an ESP32-C6 for Wi-Fi 6 and
BLE (via ESP-Hosted over SDIO), a microSD slot, a 2MP camera, a speaker,
a headphone jack and two microphones.

This firmware shows the MicroPython REPL on the display and takes input from
the Tab5 Keyboard accessory (A164) on Ext.Port1, so the Tab5 can be used
without a computer. The REPL on the USB-C port works at the same time: output
goes to both, and input is accepted from both.

- All three panels the Tab5 has shipped with (ILI9881C, ST7123, ST7121) are
  detected at start-up. `tab5.panel()` returns the one found.
- Text is drawn in Meslo LG S (anti-aliased, with a bold face), 106x27
  characters in landscape and 60x49 in portrait. It understands the
  VT100/xterm sequences full-screen programs need: cursor movement, erasing,
  colours and attributes (`ESC[...m`), scroll regions, inserting and deleting
  lines and characters, and the alternate screen (`ESC[?1049h`).
- Colour emoji: all of Unicode 16's (3790), with skin tones, flags, keycaps
  and joined (ZWJ) sequences such as 👩🏽‍💻, drawn from Noto Color Emoji
  (SIL Open Font License 1.1) two characters wide. A character that is text
  by default (❤, ©) is an emoji when U+FE0F follows it, or when the font has
  no glyph for it. `curses` knows they take two cells. The REPL's line editor
  counts an emoji as one character, so editing a line that has emoji in it
  puts the cursor in the wrong place. `make_emoji.py` makes `tab5_emoji.h` and `tab5_emoji.bin`
  (about 4 MB of flash).
- Ctrl+letter on the keyboard sends the control character, so Ctrl-C
  interrupts a running program, Ctrl-D soft-resets and Ctrl-E enters paste mode.
  Alt sends an ESC prefix.
- The keyboard can be plugged in at any time; it is looked for once a second.

The `tab5` module:

```python
import tab5
tab5.rotation(3)       # 0/2 portrait, 1/3 landscape (clears the screen); kept
tab5.size()            # (cols, rows)
tab5.font_size(28)     # 20 (default), 24, 28, 32 or 40 px; kept over restarts
tab5.scroll(100)       # scroll back 100 lines (0: live); output scrolls back down
tab5.clear()
tab5.term(False)       # stop mirroring the REPL to the display (tab5.term() tells)
tab5.blank_after(60)   # idle seconds before the screen goes off (0: never); kept
tab5.status()          # show the status bar (as Ctrl+Alt+S); returns its text
tab5.timezone('Asia/Singapore')   # kept over restarts; tab5.timezone() tells
tab5.timezones('Asia/')           # the names known (IANA), all with no argument
tab5.localtime()       # time.localtime() in that zone, + ('+08', 28800)
tab5.battery()         # (percent, volts, mA), mA > 0 while charging
tab5.brightness(60)    # backlight, 0 (off) .. 100
tab5.touch()           # [(x, y), ...] points touched, [] when none
tab5.panel()           # 'ILI9881C', 'ST7123' or 'ST7121'
tab5.keyboard()        # keyboard firmware version, or None if not attached
tab5.keyboard_leds((0, 0, 32), (32, 0, 0))   # the keyboard's two RGB LEDs
tab5.keyboard_events() # last raw key events, eg [(0, b'enter')]
tab5.poweroff()        # switch off, accessory 5V too (deep sleep while on USB)
tab5.setup()           # the settings screen (below), as Ctrl+Alt+C
```

Settings: Ctrl+Alt+C on the keyboard at the `>>>` prompt (or
`tab5.setup()`) opens a full-screen settings screen (curses), on the Tab5's
screen and over USB:

```
 Tab5 Settings
 Brightness ██████░░░░  60%
 Volume     ████░░░░░░  40%
 Font size  20 px  (106x27)
 Rotation   3  landscape
 Screen off after 5 min
 Time zone  Asia/Singapore
 Wi-Fi      MyNet  192.168.1.23
 Clock      2026-12-07 14:11  +04  synced just now
 ↑↓ choose  ←→ change  Enter open  Esc close
```

Up/Down choose, Left/Right (or -/+) change, Esc or Q closes. Each change takes
effect and is kept over restarts straight away. Enter on Time zone opens the
list of zones (type to narrow it down); on Wi-Fi it scans, and Enter on a
network asks for its password (shown as `*`) and connects. The network is
only saved if it connects (a wrong password isn't kept). "Other network..."
is for a hidden one; "Disconnect" and "Forget" are there too. A new font size
or rotation redraws the screen in its new size (a rotation clears the REPL's
screen, as `tab5.rotation()` does).

The key opens the screen only at the prompt: while a program runs, the status
bar says so instead. The line being typed at the prompt is still there
afterwards. Ctrl+Alt+Up/Down and the other keys handled by the firmware still
work while it is open, except that when it was opened with Ctrl+Alt+C the
volume keys take effect when it closes.

`tab5.config.cli()` is the same as a `config>` command prompt, for a
terminal where a full screen is awkward; `help` lists the commands:

```
config> show
config> brightness 80
config> font 28                    # 20, 24, 28, 32 or 40
config> wifi set "My Net"          # asks for the password, shown as ***
config> timezone Europe/Berlin     # "timezone list Europe/" for the names
config> quit
```

The same from a program:

```python
from tab5 import config
config.run("brightness 80")     # one command, as at the prompt
config.join("MyNet", "secret")  # connect, and save it unless that failed
config.wifi("MyNet", "secret")  # save, then connect (True once connected)
config.wifi()                   # ('MyNet', True): the network, password set?
config.connect()                # the network saved; waits up to 15 s
config.sync_time()              # clocks from NTP (waits up to 60 s for Wi-Fi)
config.wifi_forget()
config.settings()               # all of them, as a dict
config.show()
```

The network and password are kept in NVS (in flash, not encrypted). At
start-up, before `boot.py`, the Tab5 starts joining it without waiting, so
`network.WLAN(network.STA_IF).isconnected()` becomes True a few seconds later.

Once it is connected, a background thread sets the system clock (the ESP32's
RTC) and the RTC chip from NTP (`rtc.ntp()`), about 10 seconds after
power-up. It waits up to a minute for the connection and tries three times;
`config.ntp_state` tells how it went, eg `(True, 'synced', ticks_ms)`. The
Clock line of the settings screen shows the time and the last sync (Enter
syncs again), as do `time` and `time sync` at the `config>` prompt, and
`config.sync_time()` from a program.

The screen switches off after 5 minutes with no output and no key presses.
Any output or a key on the keyboard switches it back on; that key is not
typed. It stays on while `tab5.term(False)` is set or the camera preview runs.

Ctrl+Alt+S on the keyboard shows a status bar over the top line for five
seconds: the date and time (in `tab5.timezone()`), battery level and voltage
(🔋, or 🪫 below 20%, with ⚡ while charging), the microSD card (💾, its size and where it is
mounted), and Wi-Fi (🛜, network, signal strength and IP address). The board has
no card-detect switch, so a card that isn't mounted is found by trying it,
which takes a fraction of a second.

`tab5.touch()` reads the touch screen: up to 5 points (GT911, ILI9881C
panel) or 10 (ST7123/ST7121 panels), in pixels of the screen as
`tab5.rotation()` has turned it, so (0, 0) is the top-left corner of the text.
It reads the controller each time it is called (about 0.3 ms), so poll it, or
wait for the touch interrupt with `machine.Pin(23).irq(...)`.

`curses` (frozen Python) is the commonly used part of CPython's curses module,
for text-mode programs that work on the Tab5's screen and keyboard, and on a
terminal over USB, at the same time:

```python
import curses

def main(stdscr):
    curses.init_pair(1, curses.COLOR_YELLOW, curses.COLOR_BLUE)
    stdscr.box()
    stdscr.addstr(1, 2, "Hello", curses.color_pair(1) | curses.A_BOLD)
    stdscr.getch()      # refreshes the screen, then waits for a key

curses.wrapper(main)
```

Windows, subwindows and pads, colour pairs (256 colours), attributes, line
drawing (`ACS_*`), scrolling, and keys (`KEY_UP`, `KEY_F(1)`...; `getch()`,
`getkey()`, `get_wch()`, `getstr()`, `nodelay()`, `timeout()`) are there.
The screen size is `tab5.size()` while the REPL is on the display, otherwise
it is asked from the terminal. Ctrl-C still raises KeyboardInterrupt, unless
`curses.raw()` is on. Not there: terminfo, the mouse, `curses.panel` and
`curses.textpad`; `getch()` returns non-ASCII keys as their UTF-8 bytes.

`sqlite3` is SQLite 3.54.1 with the commonly used part of CPython's sqlite3
module (DB-API 2.0) on top:

```python
import sqlite3
con = sqlite3.connect('/notes.db')       # on the microSD card, or ':memory:'
con.execute('CREATE TABLE IF NOT EXISTS note(id INTEGER PRIMARY KEY, text TEXT)')
con.executemany('INSERT INTO note(text) VALUES(?)', [('one',), ('two',)])
con.commit()
for row in con.execute('SELECT id, text FROM note WHERE id > :n', {'n': 0}):
    print(row)
con.close()
```

`connect`, `Connection` (`execute`, `executemany`, `executescript`,
`commit`, `rollback`, `close`, `with con:`), `Cursor` (`fetchone`,
`fetchmany`, `fetchall`, iteration, `description`, `rowcount`,
`lastrowid`), `sqlite3.Row` and the exception classes are there, as are
`?` and `:name` parameters for int, float, str, bytes and None.
Transactions work as in CPython by default: INSERT, UPDATE, DELETE and
REPLACE begin one, `commit()` ends it. Ctrl-C stops a long query. A database
has to be on a FAT filesystem (the card) and open in one connection at a
time; SQLite's memory (1 MiB of page cache per connection at most) is in
PSRAM. Not there: user-defined functions, adapters and converters,
`backup()`, `iterdump()`, and the WAL journal mode.

Pressing the BOOT button (GPIO35) also powers off, whether the REPL is idle
or a program is running.

To sleep and wake up again after a time, use `machine.deepsleep(ms)`; the
board restarts from the beginning when it wakes.

Keys on the keyboard, besides the ones the REPL uses:

- Ctrl+L: clear the screen, keeping the line being typed (moved to the top).
  While a script has the screen (`tab5.display`), it gives it back to the
  terminal instead.
- Ctrl+Up / Ctrl+Down: scroll back or forward a line; Ctrl+Home / Ctrl+End:
  a page. The last 1000 lines that went off the top are kept (not what
  full-screen programs draw); a bar at the top shows how far back you are.
  Any other key, and any output, go back to the live screen. Dragging a
  finger down or up the screen scrolls too (not while a program reads the
  touch screen with `tab5.touch()`), and a touch wakes a blank screen.
- Ctrl+= (or Ctrl++) / Ctrl+-: bigger or smaller text, through 20, 24, 28,
  32 and 40 px (106x27 to 53x14 characters in landscape); Ctrl+0 goes back to
  20 px, the smallest. The lines up to the cursor stay on the screen, and the
  size is kept over restarts. A program already running full-screen (curses)
  doesn't see the new size until it starts again.
- Ctrl+Alt+S: the status bar (see above).
- Ctrl+Alt+C: the settings screen (see above), at the `>>>` prompt.
- Ctrl+Alt+Q: power off. The status bar asks first: Y powers off (as
  `tab5.poweroff()`), any other key cancels, as does no answer in 10 seconds.
- Ctrl+Alt+Up / Ctrl+Alt+Down: screen brightness, in steps of 10%.
- Ctrl+Alt+- / Ctrl+Alt++ (or =): speaker and headphone volume (`tab5.audio`),
  in steps of 10%; 0% mutes.

Both show the new level at the top of the screen for two seconds. Both are
kept over restarts and power off (in NVS, a second after the last change),
whether set by the keys, `tab5.brightness()` or `tab5.audio.volume()`; the
brightness comes back as at least 10%. The
backlight (GPIO22) is driven by MCPWM, so `machine.PWM` channels stay free;
set it from Python with `tab5.brightness(percent)` rather than through the pin.

The board's own functions are in the `tab5` package: `tab5` itself has the
display, terminal, touch, power and status functions, with the hardware in
submodules, `tab5.audio`, `tab5.camera`, `tab5.jpeg`, `tab5.imu` and
`tab5.rtc`, and
`tab5.display` to draw on the screen.

Audio (the `tab5.audio` module, frozen Python): the ES8388 codec drives the
speaker and the headphone jack, and the ES7210 records from the two
microphones. Both are I2S slaves on I2S 0; play and record can't run at the
same time.

```python
from tab5 import audio
audio.play_wav('/song.wav', volume=60)  # 16-bit PCM, mono or stereo
audio.volume(40)                        # 0 .. 100
audio.headphones()                      # True while plugged in
audio.record_wav('/memo.wav', 5)        # seconds, 16 kHz mono
audio.mic_gain(24)                      # dB, 0 .. 37.5
```

The speaker is switched off while headphones are plugged in.
`audio.output(rate, channels)` and `audio.mic_input(rate, channels)`
return a set-up `machine.I2S` for streaming samples directly.

Camera (`tab5.camera`): the SC202CS sensor's 1280x720 pictures at
30 frames per second go through the P4's ISP (demosaic, white balance, gamma)
into PSRAM. Exposure and white balance adjust automatically.

```python
from tab5 import camera
camera.save('/photo.jpg', 90)    # 1280x720 JPEG; returns its size
jpg = camera.jpeg(80)               # the same, as bytes
px = camera.frame(320, 240)         # RGB565 pixels (like framebuf.RGB565)
camera.frame(160, 120, buf=px)      # into an existing buffer
camera.preview()                    # on screen until a key or Ctrl-C
camera.preview(True)                # mirrored, like a selfie camera
camera.exposure(400); camera.gain(2.0)   # manual (lines, 1..32x)
camera.white_balance((1.8, 1.5))    # manual red and blue gains
camera.auto(exposure=True, white_balance=True)
camera.deinit()                     # stop and free the ~5.5MB of frames
```

`frame()` scales the picture to any size up to 1280x720, cropping the middle
if the aspect ratio isn't 16:9. `save()` and `jpeg()` compress with the
P4's JPEG encoder (about 150 ms for a picture once the camera is running).

JPEG pictures (`tab5.jpeg`) are decoded by the P4's JPEG decoder and scaled
and rotated by its PPA:

```python
from tab5 import jpeg
jpeg.show('/photo.jpg')             # full screen until a key or Ctrl-C
jpeg.show(camera.jpeg(), 3)         # bytes too; for 3 seconds
jpeg.info('/photo.jpg')             # (width, height)
w, h, px = jpeg.decode('/photo.jpg', width=320, height=240)  # fit in 320x240
fb = framebuf.FrameBuffer(px, w, h, framebuf.RGB565)
```

`show()` fits the picture to the screen in the terminal's rotation, centred
on black. `decode()` gives RGB565 pixels (as `framebuf.RGB565`), at full size
or scaled to fit `width` and/or `height`. Both turn the picture upright by
its EXIF orientation (as phones save it). Baseline JPEGs only (not
progressive ones), colour or grey, up to 16383 pixels a side; the decoded
picture (2 bytes a pixel) has to fit in PSRAM: a 4000x3000 photo takes
about 1 s. The camera starts on first use and keeps
running (about 30 frames per second into PSRAM) until `camera.deinit()`.

Drawing (`tab5.display`): the screen as a `framebuf.FrameBuffer`, for
scripts that draw their own pictures:

```python
from tab5 import display
import framebuf

fb = display.open()              # the terminal stops drawing
w, h = display.size()            # 1280x720 in landscape, 720x1280 in portrait
fb.fill(display.BLACK)
fb.fill_rect(100, 100, 400, 200, display.rgb(255, 128, 0), True)
fb.ellipse(w // 2, h // 2, 150, 100, display.CYAN, True)
fb.text("hello", 120, 180, display.WHITE)
display.show()                   # all of it to the screen
fb.rect(10, 10, 50, 50, display.RED)
display.show(10, 10, 50, 50)     # just the part that changed
display.close()                  # the terminal comes back
```

`open()` gives a FrameBuffer (RGB565) the size of the screen as
`tab5.rotation()` turns it, or as `open(rotation)` says. `open(scale=2)`
gives one half the size (640x360 in landscape; 3 gives 426x240...) whose
pixels `show()` makes 2x2 on the screen: four times less to draw, and
`text()` comes out 16 pixels high. The enlarging is smooth, so sharp edges
blend over a screen pixel. Everything
`framebuf` has works on it: `fill`, `pixel`, `hline`, `vline`, `line`,
`rect`, `ellipse`, `poly`, `text` (8x8 pixels), `scroll` and `blit`. It is
drawn on in memory; `show()` copies it, or the rectangle
`show(x, y, w, h)`, to the screen through the PPA, turned the right way, so
a frame is never seen half drawn. A full screen takes about 45 ms (17 ms at
scale 2, 12 ms at scale 3); a small part, well under a millisecond. Drawing
is done by the CPU in PSRAM: clearing the whole full-size buffer takes about
33 ms, so redraw only what changes, or use a scale. `display.rgb(r, g, b)`
makes a colour, and `BLACK`, `WHITE`, `RED`, `GREEN`, `BLUE`, `YELLOW`,
`CYAN` and `MAGENTA` are there. `tab5.touch()` gives points in the same
coordinates (with the terminal's rotation).

The terminal comes back (and shows what was printed meanwhile) on
`display.close()`, Ctrl+L on the keyboard, a soft reset, or when the
program ends with an exception (Ctrl-C included), so its traceback can be
seen. A program that ends normally leaves its picture up. Another `show()`
takes the screen again. The buffer (1.8 MB of PSRAM) is made the first time
and kept, so drawings survive a `close()`.

A JPEG picture can be drawn in with `tab5.jpeg`:

```python
from tab5 import jpeg
pw, ph, px = jpeg.decode('/photo.jpg', width=400)
fb.blit(framebuf.FrameBuffer(px, pw, ph, framebuf.RGB565), 20, 20)
display.show()
```

`examples/spectrum.py` (copy it to the card, then `import spectrum`;
`spectrum.main()` runs it again) is a spectrum analyser and audio test that
uses both: 64 bands from 50 Hz to 8 kHz, in dBFS, at 30 frames a second from
the microphone, or 20 from test signals it plays on the speaker or
headphones (a tone, a sweep, white noise). Keys: M, T, S, N for the mode,
Left/Right for the tone's frequency, Up/Down its level, G/g microphone gain,
+/- volume, Q to quit; a tap on the screen goes to the next mode. The FFT
(512 points, fixed point) is written with `@micropython.viper` and takes
about 2.5 ms.

LVGL (`lvgl`, with `tab5.ui` to set it up): LVGL 9.3 widgets on the screen,
driven by the touch screen and the keyboard.

```python
import lvgl as lv
from tab5 import ui

ui.init()                        # the screen, touch and keyboard
btn = lv.button(lv.screen_active())
btn.center()
lv.label(btn).set_text("Press me")
btn.add_event_cb(lambda e: print("pressed"), lv.EVENT.CLICKED, None)
ui.run()                         # until Ctrl+C, or ui.stop() from a callback
```

`ui.init(rotation=None, scale=1, touch=True, keyboard=True, buffer_kb=100)`
starts LVGL afresh (anything made before is gone) on the screen turned as
the terminal is, or as `rotation` says. LVGL redraws only what changes, 40
rows at a time, into 100 KB of internal RAM (where the CPU draws about twice
as fast as in PSRAM), and the PPA turns each band onto the screen: a label
or a slider takes a millisecond or two, a full-screen redraw 20 to 90 ms
(the demo's screen, 50 ms; it was 150 ms drawing the whole picture in
PSRAM). The RAM is taken on the first `init()` (less if 100 KB isn't free)
and given back at a soft reset; `buffer_kb=0` draws in `tab5.display`'s
PSRAM buffer instead, about twice as slow. `scale=2` draws a quarter of the
pixels, at 640x360 with softer edges. Touch is the pointer; the keyboard is a keypad for the default group,
which widgets made after `init()` join: Tab and Shift+Tab move between them,
arrows, Enter and Esc work them, letters type into text areas.
`ui.run(until=None)` runs timers, input, animations and drawing until
`ui.stop()`, `until()` returning true or Ctrl+C; `ui.step()` does one pass
for a program with a loop of its own. Use `lv.timer_create(cb, ms, None)`
for periodic work. When `run()` returns the picture stays up;
`display.close()` (or Ctrl+L) brings back the terminal, which a Ctrl+C or
any other exception also does. A soft reset forgets LVGL entirely.

The configuration is `lv_conf.h` in this directory: 16-bit colour, memory
from the MicroPython heap (it is collected like any other), 200 dpi for the
default theme's sizes, Montserrat 14, 16, 20, 24 (the default), 28, 32, 40
and 48. The fonts are `lv.font_montserrat_24` and so on. LVGL comes from the
`lib/lv_binding_micropython` submodule (with its own `lvgl` and `pycparser`
submodules); the build leaves it out, with a message, if they aren't checked
out, or when `TAB5_LVGL=0` is in the environment:

```
git submodule update --init --recursive lib/lv_binding_micropython
```

It adds about 1.1 MB to the firmware (fonts included). `examples/lvgl_demo.py` (copy it to
the card, then `import lvgl_demo`; `lvgl_demo.main()` runs it again) is a
small control panel: a backlight slider, a battery gauge, a live chart of
the accelerometer, a text box and a button for the keyboard and touch.

IMU (`tab5.imu`, frozen Python): the BMI270 accelerometer and gyroscope.

```python
from tab5 import imu
imu.acceleration()          # (x, y, z) in g
imu.gyro()                  # (x, y, z) in degrees per second
(ax, ay, az), (gx, gy, gz) = imu.read()   # both, from the same sample
imu.temperature()           # the chip's, in degrees Celsius
imu.init(accel_range=8, gyro_range=500, rate=200)   # g, degrees/s, Hz
imu.deinit()                # off (a few uA)
```

It is set up on first use (about 0.3 s: Bosch's 8 KB configuration is loaded
into it). The defaults are +-4 g, +-2000 degrees/s and 100 samples a second;
ranges are 2, 4, 8 or 16 g and 125, 250, 500, 1000 or 2000 degrees/s, rates
25 to 1600 Hz. The axes are the chip's: standing on its stand in landscape
(`tab5.rotation(3)`), gravity reads about +0.9 g on x and -0.5 g on z.

Real-time clock (`tab5.rtc`): the RX8130CE keeps the date and time while
the Tab5 is off, on its battery. At power-up the system clock is set from it,
so `time.time()` and `time.localtime()` are right from the start.

```python
from tab5 import rtc
rtc.datetime()          # (year, month, day, weekday, hours, minutes, seconds, 0)
rtc.datetime((2026, 12, 6, 0, 19, 30, 0, 0))   # set the chip and the system clock
rtc.ntp()               # both from the network (Wi-Fi connected), in UTC
rtc.save()              # the system clock into the chip
rtc.load()              # the chip into the system clock
rtc.valid()             # False until it has been set (or if it lost power)
```

The tuples are as `machine.RTC().datetime()`'s (weekday 0 is Monday, and is
worked out when setting). Setting `machine.RTC()` or calling
`ntptime.settime()` doesn't change the chip: call `rtc.save()` after.
Keep the chip and the system clock in UTC (as `rtc.ntp()` does):
`time.time()`, `time.localtime()` and `time.gmtime()` are UTC, and
`tab5.localtime()` and the status bar show local time, from
`tab5.timezone()` (UTC until set), daylight saving included. The 484 zone
names come from the IANA time zone database; `make_tz.py` makes
`tab5_tz.h` from `/usr/share/zoneinfo`. `rtc.datetime()` is None while the
chip has no time.

Pins and buses used by the firmware:

- System I2C (SDA 31, SCL 32): used during start-up to power the board through
  its two PI4IOE5V6408 I/O expanders and to identify the panel, then released.
  `machine.I2C(1)` uses these pins by default.
- Keyboard: LP I2C (SDA 0, SCL 1), INT on GPIO50. Both HP I2C controllers stay
  free for `machine.I2C`.
- ESP32-C6: SDIO slot 1 (CLK 12, CMD 13, D0-D3 11, 10, 9, 8), reset on GPIO15.
- microSD: SDMMC slot 0 (`machine.SDCard()` defaults), mounted at `/`.
- Battery: INA226 at 0x41 on the system I2C bus.
- IMU: BMI270 at 0x68 on the system I2C bus.
- RTC: RX8130CE at 0x32 on the system I2C bus.
- Touch: GT911 at 0x14 (or 0x5D), or the ST7123's at 0x55, on the system
  I2C bus; INT on GPIO23.
- Audio: I2S 0 (MCLK 30, BCLK 27, LRCK 29, DOUT 26, DIN 28); ES8388 at 0x10
  and ES7210 at 0x40 on the system I2C bus.
- Camera: MIPI-CSI (1 lane), 24MHz clock out on GPIO36, SC202CS at 0x36 on
  the system I2C bus.

Storage: the microSD card is the filesystem, mounted at `/` at start-up, so
`boot.py` and `main.py` are run from the card. The whole 16MiB flash is the
app partition; there is no filesystem in flash. Without a card (or with an
unformatted one) MicroPython starts with no filesystem. To format a card as
FAT32 (this erases it), then remount it with Ctrl-D:

```python
import vfs, machine
vfs.umount('/')                     # if it is mounted
vfs.VfsFat.mkfs(machine.SDCard())
```

Earlier builds of this firmware kept a filesystem in flash; its files are not
carried over, so copy them to the card first.

This build is for ESP32-P4 revision v1.x chips, as fitted to the Tab5 it was
developed on. `esptool chip-id` shows the revision of yours.
