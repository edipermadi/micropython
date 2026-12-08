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

// The tab5 module: control of the on-screen terminal and the keyboard, and
// the tab5.camera submodule (tab5_camera.c).

#include "py/runtime.h"
#include "py/mperrno.h"
#include "py/mphal.h"
#include "tab5_board.h"
#include "esp_sleep.h"

#if MICROPY_HW_TAB5_TERM

// Called from MICROPY_BOARD_STARTUP before the MicroPython task starts.
void tab5_board_startup(void) {
    boardctrl_startup();
    uint16_t *fb = NULL;
    if (tab5_display_init(&fb) == ESP_OK) {
        tab5_term_init(fb);
    }
    tab5_kbd_init();
}

// tab5.term([enable]): get, or set whether the REPL is shown on the display.
static mp_obj_t tab5_term(size_t n_args, const mp_obj_t *args) {
    if (n_args == 0) {
        return mp_obj_new_bool(tab5_term_get_enabled());
    }
    tab5_term_set_enabled(mp_obj_is_true(args[0]));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_term_obj, 0, 1, tab5_term);

// tab5.clear()
static mp_obj_t tab5_clear(void) {
    tab5_term_clear();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(tab5_clear_obj, tab5_clear);

// tab5.rotation([r]): get, or set and clear the screen.
static mp_obj_t tab5_rotation(size_t n_args, const mp_obj_t *args) {
    if (n_args == 0) {
        return MP_OBJ_NEW_SMALL_INT(tab5_term_get_rotation());
    }
    mp_int_t r = mp_obj_get_int(args[0]);
    if (r < 0 || r > 3) {
        mp_raise_ValueError(MP_ERROR_TEXT("rotation must be 0..3"));
    }
    tab5_term_set_rotation(r);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_rotation_obj, 0, 1, tab5_rotation);

// tab5.size() -> (cols, rows)
static mp_obj_t tab5_size(void) {
    int cols, rows;
    tab5_term_get_size(&cols, &rows);
    mp_obj_t t[2] = { MP_OBJ_NEW_SMALL_INT(cols), MP_OBJ_NEW_SMALL_INT(rows) };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(tab5_size_obj, tab5_size);

// tab5.font_size([px]) -> the terminal's font size in pixels. Setting it
// uses the biggest size available no bigger than px (20, 24, 28, 32, 40),
// keeps it over restarts and returns it.
static mp_obj_t tab5_font_size(size_t n_args, const mp_obj_t *args) {
    if (n_args == 0) {
        return MP_OBJ_NEW_SMALL_INT(tab5_term_get_font());
    }
    return MP_OBJ_NEW_SMALL_INT(tab5_term_set_font(mp_obj_get_int(args[0])));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_font_size_obj, 0, 1, tab5_font_size);

// tab5.scroll([lines]) -> how many lines the screen is scrolled back (0:
// live). Setting it scrolls back that far, as far as there is scrollback;
// any output goes back to the live screen.
static mp_obj_t tab5_scroll(size_t n_args, const mp_obj_t *args) {
    if (n_args == 1) {
        tab5_term_set_view(mp_obj_get_int(args[0]));
    }
    return MP_OBJ_NEW_SMALL_INT(tab5_term_get_view());
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_scroll_obj, 0, 1, tab5_scroll);

// help('modules'), after the built-in and frozen modules: those that can be
// imported from the filesystems on sys.path (see tab5/_help.py).
void tab5_help_modules(void) {
    // A non-empty fromlist makes it return tab5._help, not its package.
    mp_obj_t m = mp_import_name(qstr_from_str("tab5._help"), mp_const_true, MP_OBJ_NEW_SMALL_INT(0));
    mp_call_function_0(mp_load_attr(m, MP_QSTR_modules));
}

// tab5.highlight([on]): get, or set whether what is typed at the REPL prompt
// is shown in Python syntax colours (kept over restarts).
static mp_obj_t tab5_highlight(size_t n_args, const mp_obj_t *args) {
    if (n_args == 0) {
        return mp_obj_new_bool(tab5_term_get_highlight());
    }
    tab5_term_set_highlight(mp_obj_is_true(args[0]));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_highlight_obj, 0, 1, tab5_highlight);

// tab5.blank_after([seconds]): get, or set how long the screen stays on with
// no output and no keys pressed. 0 keeps it on.
static mp_obj_t tab5_blank_after(size_t n_args, const mp_obj_t *args) {
    if (n_args == 0) {
        return mp_obj_new_int_from_uint(tab5_term_get_blank_timeout());
    }
    mp_int_t s = mp_obj_get_int(args[0]);
    if (s < 0 || s > 0x7fffffff / 1000) {
        mp_raise_ValueError(NULL);
    }
    tab5_term_set_blank_timeout(s);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_blank_after_obj, 0, 1, tab5_blank_after);

// tab5.panel() -> name of the detected panel controller
static mp_obj_t tab5_panel(void) {
    return mp_obj_new_str_from_cstr(tab5_display_panel_name());
}
static MP_DEFINE_CONST_FUN_OBJ_0(tab5_panel_obj, tab5_panel);

// tab5.poweroff(): switch the Tab5 off.
//
// Like M5Unified: pin 4 (PWROFF_PULSE) of the I/O expander at 0x44 is toggled
// ten times, 50 ms apart, which makes the power controller cut the battery
// supply. While USB powers the board it stays on, so it then enters deep sleep
// with no wake source, until the reset or power button is pressed.
// Before that, the 5V outputs to the accessories (Ext.Port / Grove / M5-Bus,
// and the USB-A host port) are switched off, along with the keyboard's LEDs,
// so nothing stays lit while the Tab5 is off.
// The expanders are reached through machine.I2C(1) (the system bus), so this
// works whether or not Python code has that bus open.
#define PI4IO_E1        (0x43)
#define PI4IO_E2        (0x44)
#define PI4IO_REG_OUT   (0x05)
#define E1_EXT5V_EN     (1 << 2)
#define E2_USB5V_EN     (1 << 3)
#define E2_PWROFF_PULSE (1 << 4)

static uint8_t expander_read_out(mp_obj_t i2c, uint8_t addr) {
    mp_obj_t args[5];
    mp_load_method(i2c, MP_QSTR_readfrom_mem, args);
    args[2] = MP_OBJ_NEW_SMALL_INT(addr);
    args[3] = MP_OBJ_NEW_SMALL_INT(PI4IO_REG_OUT);
    args[4] = MP_OBJ_NEW_SMALL_INT(1);
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(mp_call_method_n_kw(3, 0, args), &bufinfo, MP_BUFFER_READ);
    return ((uint8_t *)bufinfo.buf)[0];
}

static void expander_write_out(mp_obj_t i2c, uint8_t addr, uint8_t val) {
    mp_obj_t args[5];
    mp_load_method(i2c, MP_QSTR_writeto_mem, args);
    args[2] = MP_OBJ_NEW_SMALL_INT(addr);
    args[3] = MP_OBJ_NEW_SMALL_INT(PI4IO_REG_OUT);
    args[4] = mp_obj_new_bytes(&val, 1);
    mp_call_method_n_kw(3, 0, args);
}

static mp_obj_t tab5_poweroff(void) {
    mp_obj_t machine = mp_import_name(MP_QSTR_machine, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
    mp_obj_t i2c = mp_call_function_1(mp_load_attr(machine, MP_QSTR_I2C), MP_OBJ_NEW_SMALL_INT(1));

    // Backlight off first, so the screen goes dark straight away.
    tab5_backlight_enable(false);

    // Save a brightness or volume change made just before.
    tab5_settings_flush();

    // Keyboard LEDs off (no-op without a keyboard), then the accessory rails.
    tab5_kbd_set_leds(0, 0, 0, 0, 0, 0);
    uint8_t e1 = expander_read_out(i2c, PI4IO_E1);
    expander_write_out(i2c, PI4IO_E1, e1 & ~E1_EXT5V_EN);
    uint8_t e2 = expander_read_out(i2c, PI4IO_E2) & ~E2_USB5V_EN;
    expander_write_out(i2c, PI4IO_E2, e2);

    for (int i = 0; i < 10; i++) {
        expander_write_out(i2c, PI4IO_E2, (i & 1) ? (e2 | E2_PWROFF_PULSE) : (e2 & ~E2_PWROFF_PULSE));
        mp_hal_delay_ms(50);
    }

    // Still running, so powered over USB.
    esp_deep_sleep_start();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(tab5_poweroff_obj, tab5_poweroff);

// The BOOT button powers off. The keyboard task calls this; the power-off
// itself runs in the MicroPython task, as a scheduled callback.
static mp_obj_t tab5_poweroff_cb(mp_obj_t arg) {
    return tab5_poweroff();
}
static MP_DEFINE_CONST_FUN_OBJ_1(tab5_poweroff_cb_obj, tab5_poweroff_cb);

void tab5_boot_button_pressed(void) {
    mp_sched_schedule(MP_OBJ_FROM_PTR(&tab5_poweroff_cb_obj), mp_const_none);
    mp_hal_wake_main_task();
}

// tab5.keyboard() -> firmware version, or None if no keyboard is attached
static mp_obj_t tab5_keyboard(void) {
    if (!tab5_kbd_connected()) {
        return mp_const_none;
    }
    return MP_OBJ_NEW_SMALL_INT(tab5_kbd_fw_version());
}
static MP_DEFINE_CONST_FUN_OBJ_0(tab5_keyboard_obj, tab5_keyboard);

// tab5.keyboard_events() -> [(modifier, b'chars'), ...], the last few key
// events as the keyboard sent them, oldest first.
static mp_obj_t tab5_keyboard_events(void) {
    uint8_t buf[8][TAB5_KBD_EVENT_MAX];
    uint8_t lens[8];
    size_t n = tab5_kbd_get_events(buf, lens, 8);
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < n; i++) {
        mp_obj_t t[2] = {
            MP_OBJ_NEW_SMALL_INT(buf[i][0]),
            mp_obj_new_bytes(buf[i] + 1, lens[i] - 1),
        };
        mp_obj_list_append(list, mp_obj_new_tuple(2, t));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_0(tab5_keyboard_events_obj, tab5_keyboard_events);

// tab5.keyboard_leds((r, g, b), (r, g, b))
static mp_obj_t tab5_keyboard_leds(mp_obj_t led1, mp_obj_t led2) {
    uint8_t v[6];
    mp_obj_t leds[2] = { led1, led2 };
    for (int i = 0; i < 2; i++) {
        mp_obj_t *rgb;
        mp_obj_get_array_fixed_n(leds[i], 3, &rgb);
        for (int j = 0; j < 3; j++) {
            v[i * 3 + j] = mp_obj_get_int(rgb[j]) & 0xff;
        }
    }
    if (tab5_kbd_set_leds(v[0], v[1], v[2], v[3], v[4], v[5]) != ESP_OK) {
        mp_raise_OSError(MP_EIO);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(tab5_keyboard_leds_obj, tab5_keyboard_leds);

static const mp_rom_map_elem_t tab5_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR__tab5) },
    { MP_ROM_QSTR(MP_QSTR_term), MP_ROM_PTR(&tab5_term_obj) },
    { MP_ROM_QSTR(MP_QSTR_clear), MP_ROM_PTR(&tab5_clear_obj) },
    { MP_ROM_QSTR(MP_QSTR_rotation), MP_ROM_PTR(&tab5_rotation_obj) },
    { MP_ROM_QSTR(MP_QSTR_size), MP_ROM_PTR(&tab5_size_obj) },
    { MP_ROM_QSTR(MP_QSTR_blank_after), MP_ROM_PTR(&tab5_blank_after_obj) },
    { MP_ROM_QSTR(MP_QSTR_highlight), MP_ROM_PTR(&tab5_highlight_obj) },
    { MP_ROM_QSTR(MP_QSTR_status), MP_ROM_PTR(&tab5_status_obj) },
    { MP_ROM_QSTR(MP_QSTR_brightness), MP_ROM_PTR(&tab5_brightness_obj) },
    { MP_ROM_QSTR(MP_QSTR_touch), MP_ROM_PTR(&tab5_touch_obj) },
    { MP_ROM_QSTR(MP_QSTR_battery), MP_ROM_PTR(&tab5_battery_obj) },
    { MP_ROM_QSTR(MP_QSTR_panel), MP_ROM_PTR(&tab5_panel_obj) },
    { MP_ROM_QSTR(MP_QSTR_poweroff), MP_ROM_PTR(&tab5_poweroff_obj) },
    { MP_ROM_QSTR(MP_QSTR_font_size), MP_ROM_PTR(&tab5_font_size_obj) },
    { MP_ROM_QSTR(MP_QSTR_scroll), MP_ROM_PTR(&tab5_scroll_obj) },
    { MP_ROM_QSTR(MP_QSTR__setting), MP_ROM_PTR(&tab5_setting_obj) },
    { MP_ROM_QSTR(MP_QSTR__setting_str), MP_ROM_PTR(&tab5_setting_str_obj) },
    { MP_ROM_QSTR(MP_QSTR__segment), MP_ROM_PTR(&tab5_segment_obj) },
    { MP_ROM_QSTR(MP_QSTR_timezone), MP_ROM_PTR(&tab5_timezone_obj) },
    { MP_ROM_QSTR(MP_QSTR_timezones), MP_ROM_PTR(&tab5_timezones_obj) },
    { MP_ROM_QSTR(MP_QSTR_localtime), MP_ROM_PTR(&tab5_localtime_obj) },
    { MP_ROM_QSTR(MP_QSTR_keyboard), MP_ROM_PTR(&tab5_keyboard_obj) },
    { MP_ROM_QSTR(MP_QSTR_keyboard_events), MP_ROM_PTR(&tab5_keyboard_events_obj) },
    { MP_ROM_QSTR(MP_QSTR_keyboard_leds), MP_ROM_PTR(&tab5_keyboard_leds_obj) },
    { MP_ROM_QSTR(MP_QSTR_camera), MP_ROM_PTR(&tab5_camera_module) },
    { MP_ROM_QSTR(MP_QSTR_jpeg), MP_ROM_PTR(&tab5_jpeg_module) },
    { MP_ROM_QSTR(MP_QSTR_display), MP_ROM_PTR(&tab5_display_module) },
};
static MP_DEFINE_CONST_DICT(tab5_module_globals, tab5_module_globals_table);

const mp_obj_module_t tab5_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&tab5_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR__tab5, tab5_module);

#endif // MICROPY_HW_TAB5_TERM
