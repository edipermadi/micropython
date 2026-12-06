include("$(PORT_DIR)/boards/manifest.py")
module("tab5audio.py", base_path="$(BOARD_DIR)/modules")
module("tab5_boot.py", base_path="$(BOARD_DIR)/modules")
module("curses.py", base_path="$(BOARD_DIR)/modules")
