/*
 * This file is part of the MicroPython project, http://micropython.org/
 *
 * The MIT License (MIT)
 *
 * Copyright (c) 2026 Edi Permadi
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#ifndef MICROPY_INCLUDED_ESP32_BOARDS_M5STACK_TAB5_TAB5_BOARD_H
#define MICROPY_INCLUDED_ESP32_BOARDS_M5STACK_TAB5_TAB5_BOARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Native panel geometry (portrait).
#define TAB5_LCD_H_RES          (720)
#define TAB5_LCD_V_RES          (1280)

// System I2C bus: I/O expanders, touch, RTC, IMU, audio codecs.
#define TAB5_SYS_I2C_PORT       (1)
#define TAB5_SYS_I2C_SDA        (31)
#define TAB5_SYS_I2C_SCL        (32)

#define TAB5_LCD_BACKLIGHT_GPIO (22)
#define TAB5_TOUCH_INT_GPIO     (23)
#define TAB5_BOOT_BUTTON_GPIO   (35)    // active low

// Tab5 Keyboard (A164) on Ext.Port1. It is driven by the LP I2C controller so
// that both HP I2C controllers stay free for machine.I2C.
#define TAB5_KBD_I2C_SDA        (0)
#define TAB5_KBD_I2C_SCL        (1)
#define TAB5_KBD_INT_GPIO       (50)
#define TAB5_KBD_I2C_ADDR       (0x6d)

// Called from MICROPY_BOARD_STARTUP, before the MicroPython task starts.
void tab5_board_startup(void);

// Powers the panel, detects which controller is fitted, starts the video
// stream and returns its RGB565 frame buffer (TAB5_LCD_H_RES x TAB5_LCD_V_RES).
esp_err_t tab5_display_init(uint16_t **fb);
const char *tab5_display_panel_name(void);
// Backlight brightness 0..100 %, and on/off (for blanking) on top of that.
void tab5_backlight_set(int percent);

// Settings kept in NVS over restarts (tab5_settings.c).
int tab5_setting_get(const char *key, int dflt);
void tab5_setting_set(const char *key, int value);
void tab5_settings_poll(void);
void tab5_settings_flush(void);
extern const struct _mp_obj_fun_builtin_var_t tab5_setting_obj;
extern const struct _mp_obj_fun_builtin_var_t tab5_setting_str_obj;

// Time zone (tab5_tz.c).
struct _timeutils_struct_time_t;
void tab5_local_time(struct _timeutils_struct_time_t *tm);
extern const struct _mp_obj_fun_builtin_var_t tab5_timezone_obj;
extern const struct _mp_obj_fun_builtin_var_t tab5_timezones_obj;
extern const struct _mp_obj_fun_builtin_var_t tab5_localtime_obj;
int tab5_backlight_get(void);
void tab5_backlight_enable(bool on);

// On-screen VT100-subset terminal drawn into the frame buffer.
esp_err_t tab5_term_init(uint16_t *fb);
void tab5_term_tx_strn(const char *str, size_t len);
void tab5_term_clear(void);
void tab5_term_clear_keep_line(void);
void tab5_term_set_enabled(bool enabled);
bool tab5_term_get_enabled(void);
// Rotation 0..3 in steps of 90 degrees; clears the screen.
void tab5_term_set_rotation(int rotation);
int tab5_term_get_rotation(void);
void tab5_term_get_size(int *cols, int *rows);
int tab5_term_set_font(int px);
int tab5_term_get_font(void);
void tab5_term_font_step(int step);
void tab5_term_set_view(int lines);
int tab5_term_get_view(void);
void tab5_term_scroll_by(int lines, bool pages);
void tab5_term_view_live(void);
int tab5_term_cell_height(void);
// Python syntax colours for what is typed at the REPL prompt; kept over
// restarts.
void tab5_term_set_highlight(bool on);
bool tab5_term_get_highlight(void);
void tab5_touch_tick(void);

// Colour emoji (tab5_emoji.c).
int tab5_emoji_find(const uint32_t *seq, int len, bool *prefix);
bool tab5_emoji_default(int index);
const uint8_t *tab5_emoji_picture(int index, int size);
bool tab5_term_has_glyph(uint32_t cp);
extern const struct _mp_obj_fun_builtin_fixed_t tab5_segment_obj;
// Lend the frame buffer to the camera preview and give it back.
void tab5_term_pause(bool pause);
uint16_t *tab5_term_framebuffer(void);
// The screen blanks after a number of idle seconds (no output, no keys);
// 0 disables it. tab5_term_wake() returns true if the screen was blank.
bool tab5_term_wake(void);
void tab5_term_set_blank_timeout(uint32_t seconds);
uint32_t tab5_term_get_blank_timeout(void);
// A bar of text over the top row, which goes away after ms milliseconds.
void tab5_term_show_status(const char *text, uint32_t ms);

// tab5_status.c: battery, SD card and Wi-Fi in the status bar. The keyboard
// task calls tab5_status_key_pressed() for Ctrl+Alt+S.
void tab5_status_key_pressed(void);
// Ctrl+Alt+C: the settings screen, if the REPL is at its prompt.
void tab5_settings_key_pressed(void);
// Ctrl+Alt+Up/Down and Ctrl+Alt+-/+: brightness and volume in steps.
void tab5_brightness_key_pressed(int step);
void tab5_volume_key_pressed(int step);
extern const struct _mp_obj_fun_builtin_var_t tab5_brightness_obj;

// tab5_touch.c: tab5.touch().
extern const struct _mp_obj_fun_builtin_fixed_t tab5_touch_obj;
extern const struct _mp_obj_fun_builtin_fixed_t tab5_battery_obj;
extern const struct _mp_obj_fun_builtin_fixed_t tab5_status_obj;

// Called from the keyboard task when the BOOT button is pressed.
void tab5_boot_button_pressed(void);

// Keyboard poller: feeds key presses into the REPL's stdin.
esp_err_t tab5_kbd_init(void);
bool tab5_kbd_connected(void);
uint8_t tab5_kbd_fw_version(void);
// Copies up to max of the most recent raw key events (modifier byte followed
// by the characters), oldest first, and returns how many there were.
#define TAB5_KBD_EVENT_MAX      (10)
size_t tab5_kbd_get_events(uint8_t out[][TAB5_KBD_EVENT_MAX], uint8_t *lens, size_t max);
esp_err_t tab5_kbd_set_leds(uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2);

// The tab5.camera submodule.
extern const struct _mp_obj_module_t tab5_camera_module;
extern const struct _mp_obj_module_t tab5_jpeg_module;
extern const struct _mp_obj_module_t tab5_display_module;

// tab5.display (tab5_fb.c): scripts drawing on the screen.
void tab5_display_release(void);
void tab5_display_after_exec(bool failed);
bool tab5_display_is_open(void);

#endif // MICROPY_INCLUDED_ESP32_BOARDS_M5STACK_TAB5_TAB5_BOARD_H
