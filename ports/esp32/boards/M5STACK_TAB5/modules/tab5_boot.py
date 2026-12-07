# Frozen boot code for the M5Stack Tab5, run before boot.py instead of the
# port's _boot.py. The flash is all app partition, so the filesystem is the
# microSD card, mounted at /.
import gc
import machine
import vfs
import _tab5

# A soft reset gives the screen back to the terminal if a script had it, and
# frees the internal RAM tab5.ui (LVGL) drew in.
_tab5.display.close()
_tab5.display._strip(0)

try:
    vfs.mount(machine.SDCard(), "/")
except OSError as e:
    # No card, or not formatted. A card can be formatted with
    # vfs.VfsFat.mkfs(machine.SDCard()); then press Ctrl-D.
    print("microSD card not mounted:", e)

# The system clock starts at 2000-01-01 when the chip is powered or reset;
# set it from the battery-backed RTC chip. (A soft reset or waking from deep
# sleep keeps the system clock running, and it may have been set since.)
import time

if time.localtime()[0] < 2020:
    try:
        from tab5 import rtc

        rtc.load()
        del rtc
    except Exception as e:
        print("RTC:", e)

# Join the Wi-Fi network saved with tab5.setup() (or tab5.config.wifi()),
# then set the system clock and the RTC chip from NTP. Neither waits: the
# connection is made, and the time fetched, in the background
# (tab5.config.ntp_state says how it went).
try:
    import _tab5

    if _tab5._setting_str("wifi_ssid") is not None:
        from tab5 import config

        config.connect(wait=0)
        config.sync_time_background()
        del config
    del _tab5
except Exception as e:
    print("Wi-Fi:", e)

gc.collect()
