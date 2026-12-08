# M5Stack Tab5: ESP32-P4 (revision v1.x) with an ESP32-C6 for Wi-Fi/BLE over
# SDIO, a 5" 720x1280 MIPI-DSI display and the optional Tab5 Keyboard.
include(boards/mpconfigboard_esp32p4_common.cmake)

list(APPEND SDKCONFIG_DEFAULTS
    boards/sdkconfig.p4_pre_rev3
    boards/sdkconfig.p4_wifi_common
    boards/sdkconfig.p4_wifi_c6
    ${MICROPY_BOARD_DIR}/sdkconfig.board
)

set(MICROPY_SOURCE_BOARD
    ${MICROPY_BOARD_DIR}/modtab5.c
    ${MICROPY_BOARD_DIR}/tab5_help.c
    ${MICROPY_BOARD_DIR}/tab5_display.c
    ${MICROPY_BOARD_DIR}/tab5_kbd.c
    ${MICROPY_BOARD_DIR}/tab5_term.c
    ${MICROPY_BOARD_DIR}/tab5_camera.c
    ${MICROPY_BOARD_DIR}/tab5_jpeg.c
    ${MICROPY_BOARD_DIR}/tab5_fb.c
    ${MICROPY_BOARD_DIR}/tab5_status.c
    ${MICROPY_BOARD_DIR}/tab5_touch.c
    ${MICROPY_BOARD_DIR}/tab5_sqlite.c
    ${MICROPY_BOARD_DIR}/tab5_settings.c
    ${MICROPY_BOARD_DIR}/tab5_sqlite_lib.c
    ${MICROPY_BOARD_DIR}/tab5_emoji.c
    ${MICROPY_BOARD_DIR}/tab5_tz.c
)

# The emoji pictures (made by make_emoji.py) go into flash as they are.
list(APPEND MICROPY_DEF_BOARD TAB5_EMOJI_BIN="${MICROPY_BOARD_DIR}/tab5_emoji.bin")

set(MICROPY_FROZEN_MANIFEST ${MICROPY_BOARD_DIR}/manifest.py)

# LVGL (the lvgl module), from the lib/lv_binding_micropython submodule with
# this board's lv_conf.h. Left out if the submodule isn't checked out (with
# its own lvgl and pycparser submodules), or with TAB5_LVGL=0:
#   git submodule update --init --recursive lib/lv_binding_micropython
get_filename_component(TAB5_LVGL_DIR ${MICROPY_BOARD_DIR}/../../../../lib/lv_binding_micropython ABSOLUTE)
if(NOT "$ENV{TAB5_LVGL}" STREQUAL "0" AND EXISTS ${TAB5_LVGL_DIR}/lvgl/lvgl.h)
    set(LV_CONF_PATH ${MICROPY_BOARD_DIR}/lv_conf.h)
    list(APPEND USER_C_MODULES ${TAB5_LVGL_DIR}/micropython.cmake)
    list(APPEND MICROPY_DEF_BOARD MICROPY_TAB5_LVGL=1)
else()
    message(STATUS "Tab5: building without LVGL")
endif()
