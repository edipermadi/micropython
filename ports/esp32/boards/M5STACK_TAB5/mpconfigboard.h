#define MICROPY_HW_BOARD_NAME               "M5Stack Tab5"
#define MICROPY_HW_MCU_NAME                 "ESP32P4"

#define MICROPY_PY_ESPNOW                   (0)

#define MICROPY_PY_MACHINE_SDCARD           (1)
#define MICROPY_HW_SDMMC_LDO_CHAN_ID        (4)
// microSD on SDMMC slot 0 with a 4-bit bus; slot 1 talks to the ESP32-C6.
#define MICROPY_HW_SDMMC_DEFAULT_SLOT       (0)
#define MICROPY_HW_SDMMC_DEFAULT_WIDTH      (4)
// No filesystem in flash: tab5_boot.py mounts the microSD card at /.
#define MICROPY_BOARD_FROZEN_BOOT_FILE      "tab5_boot.py"

#define MICROPY_PY_MACHINE_I2S              (1)

// Wi-Fi and Bluetooth through the ESP32-C6 (ESP-Hosted).
#define MICROPY_PY_NETWORK_WLAN             (1)
#define MICROPY_PY_BLUETOOTH                (1)

// The USB-C socket is wired to the USB Serial/JTAG controller, which carries
// the REPL. The high-speed OTG controller is not on that socket, and there is
// no USB-UART bridge.
#define MICROPY_HW_ENABLE_USBDEV            (0)
#define MICROPY_HW_ENABLE_UART_REPL         (0)
#ifndef USB_SERIAL_JTAG_PACKET_SZ_BYTES
#define USB_SERIAL_JTAG_PACKET_SZ_BYTES     (64)
#endif

// System I2C bus (RTC, IMU, touch, codecs), free once the display is up.
#define MICROPY_HW_I2C1_SCL                 (32)
#define MICROPY_HW_I2C1_SDA                 (31)

// REPL on the display, typed on the Tab5 Keyboard. The USB REPL keeps working.
#define MICROPY_HW_TAB5_TERM                (1)
// Terminal orientation: 0/2 portrait, 1/3 landscape. tab5.rotation() changes it.
#define MICROPY_HW_TAB5_TERM_ROTATION       (3)

// So that "import tab5.camera" works as well as "from tab5 import camera".
#define MICROPY_MODULE_BUILTIN_SUBPACKAGES  (1)

#include <stddef.h>
void tab5_board_startup(void);
void tab5_term_tx_strn(const char *str, size_t len);
#define MICROPY_BOARD_STARTUP               tab5_board_startup
#define MICROPY_BOARD_STDOUT_TX_STRN        tab5_term_tx_strn

// help(): esp32's text, with its examples in Python syntax colours on the
// display (tab5_help.c).
extern const char tab5_help_text[];
#define MICROPY_PY_BUILTINS_HELP_TEXT       tab5_help_text

// help('modules') also lists the modules on the microSD card (tab5._help).
void tab5_help_modules(void);
#define MICROPY_PY_BUILTINS_HELP_MODULES_EXTRA tab5_help_modules

// tab5.display gives the screen back to the terminal when the code that had
// it ends with an exception (Ctrl-C included), so the traceback is seen.
#include <stdbool.h>
void tab5_display_after_exec(bool failed);
#define MICROPY_BOARD_AFTER_PYTHON_EXEC(input_kind, exec_flags, ret_val, ret) \
    tab5_display_after_exec(*(ret) != PYEXEC_NORMAL_EXIT)

#if MICROPY_TAB5_LVGL
// LVGL keeps all its state in the MicroPython heap, through root pointers
// that a soft reset doesn't clear: forget it then (the heap is about to be
// emptied), so the next "import lvgl" starts LVGL afresh.
void mp_lv_deinit_gc(void);
#define MICROPY_PORT_DEINIT_FUNC mp_lv_deinit_gc()

// lv_binding_micropython (at 032dda4) still calls the old name of
// mp_obj_int_to_bytes(), whose arguments are now in another order.
#define mp_obj_int_to_bytes_impl(obj, big_endian, len, buf) \
    mp_obj_int_to_bytes(obj, len, buf, big_endian, false, false)
#endif
