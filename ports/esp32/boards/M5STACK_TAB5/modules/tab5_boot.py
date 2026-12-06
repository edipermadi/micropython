# Frozen boot code for the M5Stack Tab5, run before boot.py instead of the
# port's _boot.py. The flash is all app partition, so the filesystem is the
# microSD card, mounted at /.
import gc
import machine
import vfs

try:
    vfs.mount(machine.SDCard(), "/")
except OSError as e:
    # No card, or not formatted. A card can be formatted with
    # vfs.VfsFat.mkfs(machine.SDCard()); then press Ctrl-D.
    print("microSD card not mounted:", e)

gc.collect()
