# Board settings for the M5Stack Tab5, all kept over restarts (in NVS):
# screen brightness, volume, font size, rotation, screen-off time, time zone
# and the Wi-Fi network to join at start-up.
#
#   import tab5
#   tab5.setup()                        # the settings screen (curses)
#   tab5.config.cli()                   # a config> prompt; "help" lists
#   tab5.config.run("brightness 60")    # one command, as typed at the prompt
#   tab5.config.wifi("MyNet", "secret") # save, and connect
#   tab5.config.show()
#
# The Wi-Fi network and password are written to NVS straight away; the other
# settings a second after the last change (see tab5_settings.c).

import sys
import time
import _tab5

_SSID = "wifi_ssid"
_PASS = "wifi_pass"
FONT_SIZES = (20, 24, 28, 32, 40)

_HELP = """\
Commands (with no value, a setting shows what it is):
  show                       all settings
  brightness [0-100]         screen backlight, %
  volume [0-100]             speaker and headphones, % (0 mutes)
  font [20|24|28|32|40]      text size, px
  rotation [0-3]             0/2 portrait, 1/3 landscape (clears the screen)
  blank [seconds]            screen off after this long idle (0: never)
  timezone [name]            eg Asia/Singapore; "timezone list Asia/"
  wifi                       the network saved, and the connection
  wifi scan                  networks in range
  wifi set SSID [PASSWORD]   save and connect (password asked if left out;
                             "quotes" for names with spaces)
  wifi connect               connect to the network saved
  wifi off                   disconnect (stays saved)
  wifi forget                disconnect and forget the network
  help                       this
  quit                       leave (or Ctrl-D)"""


def _split(line):
    # Words separated by spaces; "double" or 'single' quotes keep spaces.
    words = []
    word = None
    quote = None
    for c in line:
        if quote:
            if c == quote:
                quote = None
            else:
                word += c
        elif c in "\"'" and word is None:
            quote = c  # only at the start of a word: Cafe's is one word
            word = ""
        elif c in " \t":
            if word is not None:
                words.append(word)
                word = None
        else:
            word = (word or "") + c
    if quote:
        raise ValueError("unclosed quote")
    if word is not None:
        words.append(word)
    return words


def _int(s, lo, hi, what):
    try:
        v = int(s)
    except ValueError:
        v = None
    if v is None or not lo <= v <= hi:
        raise ValueError("%s must be %d..%d" % (what, lo, hi))
    return v


def getpass(prompt="Password: "):
    """Read a line without showing it (a * for each character)."""
    sys.stdout.write(prompt)
    buf = bytearray()
    stdin = sys.stdin.buffer
    while True:
        b = stdin.read(1)
        if not b:
            raise EOFError
        c = b[0]
        if c in (0x0D, 0x0A):
            break
        if c == 0x03:
            sys.stdout.write("\n")
            raise KeyboardInterrupt
        if c == 0x04 and not buf:
            sys.stdout.write("\n")
            raise EOFError
        if c in (0x08, 0x7F):
            if buf:
                # Remove one character: its UTF-8 continuation bytes too.
                while buf and buf[-1] & 0xC0 == 0x80:
                    buf.pop()
                if buf:
                    buf.pop()
                sys.stdout.write("\b \b")
            continue
        if c < 0x20:
            continue
        buf.append(c)
        if c & 0xC0 != 0x80:
            sys.stdout.write("*")
    sys.stdout.write("\n")
    return buf.decode()


# Wi-Fi.


def _wlan():
    import network

    return network.WLAN(network.STA_IF)


def wifi(ssid=None, password=None, connect=True):
    """Get the network saved (ssid, has_password), or None. With ssid, save
    it and the password (None for an open network) and, unless connect is
    False, connect to it."""
    if ssid is None:
        saved = _tab5._setting_str(_SSID)
        return None if saved is None else (saved, bool(_tab5._setting_str(_PASS)))
    if not 1 <= len(ssid.encode()) <= 32:
        raise ValueError("network name must be 1..32 bytes")
    if password and not 8 <= len(password.encode()) <= 64:
        raise ValueError("password must be 8..64 characters")
    _tab5._setting_str(_SSID, ssid)
    _tab5._setting_str(_PASS, password or None)
    if connect:
        return globals()["connect"]()


def wifi_forget():
    """Disconnect, and forget the network saved."""
    wifi_off()
    _tab5._setting_str(_SSID, None)
    _tab5._setting_str(_PASS, None)


def wifi_off():
    """Disconnect and switch the station interface off."""
    w = _wlan()
    if w.active():
        try:
            w.disconnect()
        except OSError:
            pass
        w.active(False)


def connect(wait=15):
    """Connect to the network saved. Waits up to wait seconds (0: return
    straight away, the connection goes on in the background). Returns True
    once connected, False if not (yet); None if no network is saved."""
    ssid = _tab5._setting_str(_SSID)
    if ssid is None:
        return None
    return join(ssid, _tab5._setting_str(_PASS), wait, save=False)


def join(ssid, password=None, wait=15, save=True):
    """Connect to a network, waiting up to wait seconds; with save, keep it as
    the network joined at start-up, unless it failed (OSError: wrong password,
    network not found...). Returns True once connected, False if not yet."""
    import network

    w = network.WLAN(network.STA_IF)
    w.active(True)
    if w.isconnected() and w.config("ssid") == ssid and not save:
        return True
    try:
        w.disconnect()
    except OSError:
        pass
    if password:
        w.connect(ssid, password)
    else:
        w.connect(ssid)
    ok = False
    if wait:
        failed = {
            getattr(network, "STAT_WRONG_PASSWORD", None): "wrong password",
            getattr(network, "STAT_NO_AP_FOUND", None): "network not found",
            getattr(network, "STAT_CONNECT_FAIL", None): "connection failed",
        }
        failed.pop(None, None)
        t0 = time.ticks_ms()
        while time.ticks_diff(time.ticks_ms(), t0) < wait * 1000:
            if w.isconnected():
                break
            why = failed.get(w.status())
            if why:
                raise OSError(why)
            time.sleep_ms(100)
        ok = w.isconnected()
    if save:
        wifi(ssid, password, connect=False)
    return ok


def _wifi_state():
    saved = wifi()
    if saved is None:
        return "not set"
    ssid, has_password = saved
    text = "%r (%s)" % (ssid, "password set" if has_password else "open")
    try:
        w = _wlan()
        if w.active() and w.isconnected():
            text += ", connected, " + w.ifconfig()[0]
        elif w.active():
            text += ", not connected"
        else:
            text += ", off"
    except Exception as e:
        text += ", " + str(e)
    return text


def scan():
    """Networks in range, strongest first: [(ssid, rssi, open), ...]."""
    w = _wlan()
    w.active(True)
    seen = {}
    for net in w.scan():
        ssid = net[0].decode("utf-8", "replace") if isinstance(net[0], bytes) else net[0]
        if ssid and (ssid not in seen or net[3] > seen[ssid][0]):
            seen[ssid] = (net[3], net[4] == 0)
    nets = [(s, r, o) for s, (r, o) in seen.items()]
    nets.sort(key=lambda n: -n[1])
    return nets


# All settings.


def _volume(v=None):
    from tab5 import audio

    return audio.volume(v)


def settings():
    """All settings, as a dict."""
    return {
        "brightness": _tab5.brightness(),
        "volume": _volume(),
        "font": _tab5.font_size(),
        "rotation": _tab5.rotation(),
        "blank": _tab5.blank_after(),
        "timezone": _tab5.timezone(),
        "wifi": wifi(),
    }


def show():
    """Print all settings."""
    cols, rows = _tab5.size()
    blank = _tab5.blank_after()
    print("brightness  %d %%" % _tab5.brightness())
    print("volume      %d %%" % _volume())
    print("font        %d px (%dx%d characters)" % (_tab5.font_size(), cols, rows))
    print("rotation    %d (%s)" % (_tab5.rotation(), ("portrait", "landscape")[_tab5.rotation() & 1]))
    print("blank       %s" % ("%d s" % blank if blank else "never"))
    print("timezone    %s" % _tab5.timezone())
    print("wifi        %s" % _wifi_state())


def _cmd_wifi(args):
    sub = args[0].lower() if args else ""
    if not sub:
        print(_wifi_state())
    elif sub == "scan":
        print("Scanning...")
        nets = scan()
        if not nets:
            print("no networks found")
        for ssid, rssi, is_open in nets:
            print("%4d dBm  %s%s" % (rssi, ssid, "  (open)" if is_open else ""))
    elif sub == "set":
        if len(args) < 2 or len(args) > 3:
            raise ValueError("wifi set SSID [PASSWORD]")
        if len(args) == 3:
            password = args[2]
        else:
            password = getpass("Password for %r (Enter for an open network): " % args[1])
        print("Connecting...")
        try:
            ok = join(args[1], password or None)
        except OSError as e:
            print("Not connected, not saved:", e.args[0] if e.args else e)
            return
        if ok:
            print("Connected and saved,", _wlan().ifconfig()[0])
        else:
            print("Saved; not connected yet, it keeps trying in the background")
    elif sub == "connect":
        if wifi() is None:
            raise ValueError("no network saved: wifi set SSID")
        print("Connecting...")
        _report_connect()
    elif sub == "off":
        wifi_off()
        print("Wi-Fi off (still saved: connects at the next start)")
    elif sub == "forget":
        wifi_forget()
        print("Network forgotten")
    else:
        raise ValueError("wifi [scan|set|connect|off|forget]")


def _report_connect():
    try:
        ok = connect()
    except OSError as e:
        print("Not connected:", e.args[0] if e.args else e)
        return
    if ok:
        print("Connected,", _wlan().ifconfig()[0])
    else:
        print("Not connected yet; it keeps trying in the background")


def run(line):
    """Run one command, as typed at the config> prompt. Returns False for
    quit."""
    words = _split(line)
    if not words:
        return True
    cmd, args = words[0].lower(), words[1:]
    if cmd in ("quit", "exit", "q"):
        return False
    if cmd in ("help", "?"):
        print(_HELP)
    elif cmd == "show":
        show()
    elif cmd == "wifi":
        _cmd_wifi(args)
    elif cmd == "timezone" and args and args[0].lower() == "list":
        print(" ".join(_tab5.timezones(args[1] if len(args) > 1 else "")))
    elif len(args) > 1:
        raise ValueError("%s takes one value" % cmd)
    elif cmd == "brightness":
        if args:
            _tab5.brightness(_int(args[0], 0, 100, "brightness"))
        print("brightness %d %%" % _tab5.brightness())
    elif cmd == "volume":
        if args:
            _volume(_int(args[0], 0, 100, "volume"))
        print("volume %d %%" % _volume())
    elif cmd in ("font", "font_size"):
        if args:
            px = _int(args[0], 1, 1000, "font")
            if px not in FONT_SIZES:
                raise ValueError("font must be one of %s" % ", ".join(str(s) for s in FONT_SIZES))
            _tab5.font_size(px)
        cols, rows = _tab5.size()
        print("font %d px (%dx%d characters)" % (_tab5.font_size(), cols, rows))
    elif cmd == "rotation":
        if args:
            _tab5.rotation(_int(args[0], 0, 3, "rotation"))
        print("rotation %d" % _tab5.rotation())
    elif cmd in ("blank", "blank_after"):
        if args:
            _tab5.blank_after(_int(args[0], 0, 2000000, "blank"))
        blank = _tab5.blank_after()
        print("blank %s" % ("%d s" % blank if blank else "never"))
    elif cmd == "timezone":
        if args:
            _tab5.timezone(args[0])
        print("timezone %s" % _tab5.timezone())
    else:
        raise ValueError("unknown command %r: try help" % cmd)
    return True


def cli():
    """The config> prompt: type help for the commands, quit to leave."""
    print('Tab5 settings: "help" for commands, "quit" or Ctrl-D to leave')
    while True:
        try:
            line = input("config> ")
        except EOFError:
            print()
            break
        except KeyboardInterrupt:
            print()
            continue
        try:
            if not run(line):
                break
        except KeyboardInterrupt:
            print()
        except Exception as e:
            print("Error:", e.args[0] if len(e.args) == 1 else e)
