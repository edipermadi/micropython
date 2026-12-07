# The M5Stack Tab5 board package.
#
# tab5 itself has the display, keyboard terminal, touch, power and status
# functions (from the built-in _tab5 module); its submodules hold the rest:
#
#   tab5.audio   speaker, headphones and microphones (ES8388, ES7210)
#   tab5.config  settings kept over restarts, and the config> prompt
#   tab5.display the screen as a framebuf.FrameBuffer, for drawing
#
# Submodules load on first use, so "import tab5" stays cheap.

from _tab5 import *


_SUBMODULES = ("audio", "config", "imu", "rtc")


def __getattr__(name):
    # "from tab5 import audio" would ask this again: import it by full name.
    if name in _SUBMODULES:
        import sys

        __import__("tab5." + name)
        return sys.modules["tab5." + name]
    raise AttributeError(name)


def setup():
    """The settings screen (as Ctrl+Alt+C at the prompt); Esc closes it.
    tab5.config.cli() is a command prompt for the same settings."""
    import sys

    __import__("tab5._setup")
    sys.modules["tab5._setup"].run()
