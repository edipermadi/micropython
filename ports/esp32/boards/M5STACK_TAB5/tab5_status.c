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

// Status bar for the Tab5 terminal: date and time, battery, microSD card and
// Wi-Fi, shown
// over the top row for a few seconds by Ctrl+Alt+S or tab5.status(). Also
// the brightness and volume keys, which show their level in the same bar.
//
// The information is gathered in the MicroPython task (the key press
// schedules a callback), because the battery monitor is on the system I2C
// bus that Python code shares through machine.I2C(1), and the SD card check
// goes through machine.SDCard.

#include <stdio.h>
#include "py/runtime.h"
#include "py/mphal.h"
#include "extmod/vfs.h"
#include "extmod/vfs_fat.h"
#include "shared/timeutils/timeutils.h"
#include "shared/runtime/interrupt_char.h"
#include "shared/runtime/pyexec.h"
#include "tab5_board.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#if MICROPY_HW_TAB5_TERM

#define STATUS_MS       (5000)

// INA226 on the battery (2S Li-ion pack), 5 mOhm shunt.
#define INA226_ADDR     (0x41)
#define INA226_SHUNT    (0x01) // 2.5 uV per bit
#define INA226_BUS      (0x02) // 1.25 mV per bit
#define SHUNT_MOHM      (5)
#define CHARGE_MA       (10)   // more than this into the battery is charging
#define LOW_PERCENT     (20)   // below this the status bar shows a low battery

extern const mp_obj_type_t machine_sdcard_type;

// A dotted module name is made with qstr_from_str(): MP_QSTR_a_dot_b isn't
// turned into "a.b" unless the string is declared in a qstrdefs file.
static mp_obj_t import_attr(qstr module, qstr attr) {
    // A non-empty fromlist makes it return the module itself, not its package.
    mp_obj_t m = mp_import_name(module, mp_const_true, MP_OBJ_NEW_SMALL_INT(0));
    return mp_load_attr(m, attr);
}

static int ina226_read(mp_obj_t i2c, uint8_t reg) {
    mp_obj_t args[5];
    mp_load_method(i2c, MP_QSTR_readfrom_mem, args);
    args[2] = MP_OBJ_NEW_SMALL_INT(INA226_ADDR);
    args[3] = MP_OBJ_NEW_SMALL_INT(reg);
    args[4] = MP_OBJ_NEW_SMALL_INT(2);
    mp_buffer_info_t bufinfo;
    mp_get_buffer_raise(mp_call_method_n_kw(3, 0, args), &bufinfo, MP_BUFFER_READ);
    const uint8_t *b = bufinfo.buf;
    return (int16_t)((b[0] << 8) | b[1]);
}

// Battery voltage in mV, current in mA (positive while charging) and level
// in percent, the way M5Unified works them out for the Tab5.
static void battery_read(int *mv, int *ma, int *percent) {
    mp_obj_t i2c = mp_call_function_1(import_attr(MP_QSTR_machine, MP_QSTR_I2C), MP_OBJ_NEW_SMALL_INT(1));
    *mv = ina226_read(i2c, INA226_BUS) * 5 / 4;
    // The shunt is wired so that charging reads negative.
    *ma = -ina226_read(i2c, INA226_SHUNT) * 5 / 2 / SHUNT_MOHM;
    int level = (*mv / 2 - 3300) * 100 / 800;
    *percent = level < 0 ? 0 : level > 100 ? 100 : level;
}

// tab5.battery() -> (percent, volts, mA); mA is positive while charging.
static mp_obj_t tab5_battery(void) {
    int mv, ma, percent;
    battery_read(&mv, &ma, &percent);
    mp_obj_t t[3] = {
        MP_OBJ_NEW_SMALL_INT(percent),
        mp_obj_new_float(mv / 1000.0f),
        MP_OBJ_NEW_SMALL_INT(ma),
    };
    return mp_obj_new_tuple(3, t);
}
MP_DEFINE_CONST_FUN_OBJ_0(tab5_battery_obj, tab5_battery);

static void append_battery(vstr_t *out) {
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        int mv, ma, percent;
        battery_read(&mv, &ma, &percent);
        // U+1F50B battery, U+1FAAB low battery; U+26A1 (high voltage) while
        // charging.
        vstr_printf(out, "%s %d%% %d.%02dV", percent < LOW_PERCENT ? "\U0001faab" : "\U0001f50b",
            percent, mv / 1000, mv % 1000 / 10);
        if (ma > CHARGE_MA) {
            vstr_add_str(out, " \u26a1");
        }
        nlr_pop();
    } else {
        vstr_add_str(out, "\U0001f50b ?");
    }
}

// Card size from SDCard.info(), as "15.9GB".
static void append_card_size(vstr_t *out, mp_obj_t card) {
    mp_obj_t info = mp_call_method_n_kw(0, 0, (mp_obj_t[]) {
        mp_load_attr(card, MP_QSTR_info), MP_OBJ_NULL
    });
    mp_obj_t *items;
    mp_obj_get_array_fixed_n(info, 2, &items);
    uint64_t mb = mp_obj_get_float(items[0]) / 1000000;
    vstr_printf(out, " %u.%uGB", (unsigned)(mb / 1000), (unsigned)(mb % 1000 / 100));
}

// A mounted SD card shows where it is mounted. There is no card detect
// switch, so otherwise the card is looked for with a temporary SDCard.
static void append_sd(vstr_t *out) {
    for (mp_vfs_mount_t *vfs = MP_STATE_VM(vfs_mount_table); vfs != NULL; vfs = vfs->next) {
        if (!mp_obj_is_type(vfs->obj, &mp_fat_vfs_type)) {
            continue;
        }
        fs_user_mount_t *fat = MP_OBJ_TO_PTR(vfs->obj);
        mp_obj_t dev = fat->blockdev.readblocks[1];
        if (mp_obj_is_type(dev, &machine_sdcard_type)) {
            vstr_add_str(out, "\U0001f4be");
            nlr_buf_t nlr;
            if (nlr_push(&nlr) == 0) {
                append_card_size(out, dev);
                nlr_pop();
            }
            vstr_printf(out, " %s", vfs->str);
            return;
        }
    }

    // volatile: it is read after a jump out of nlr_push.
    mp_obj_t volatile card = MP_OBJ_NULL;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        card = mp_call_function_0(import_attr(MP_QSTR_machine, MP_QSTR_SDCard));
        size_t len = out->len;
        vstr_add_str(out, "\U0001f4be");
        if (nlr_push(&nlr) == 0) {
            append_card_size(out, card);
            vstr_add_str(out, " not mounted");
            nlr_pop();
        } else {
            out->len = len;
            vstr_add_str(out, "\U0001f4be no card");
        }
        mp_call_method_n_kw(0, 0, (mp_obj_t[]) { mp_load_attr(card, MP_QSTR_deinit), MP_OBJ_NULL });
        nlr_pop();
    } else if (card == MP_OBJ_NULL) {
        // The SD host is in use by an SDCard that Python made.
        vstr_add_str(out, "\U0001f4be in use");
    }
}

// U+1F4BE (floppy disk) is the card, U+1F6DC (wireless) Wi-Fi.
//
// Read straight from the network interfaces that network.WLAN creates, so
// that looking does not start Wi-Fi.
static void append_wifi(vstr_t *out) {
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (sta != NULL && esp_netif_is_netif_up(sta)) {
        wifi_ap_record_t rec;
        if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) {
            vstr_printf(out, "\U0001f6dc %.20s %ddBm", (const char *)rec.ssid, rec.rssi);
        } else {
            vstr_add_str(out, "\U0001f6dc connected");
        }
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
            vstr_printf(out, " " IPSTR, IP2STR(&ip.ip));
        }
    } else if (sta != NULL) {
        vstr_add_str(out, "\U0001f6dc not connected");
    } else {
        vstr_add_str(out, "\U0001f6dc off");
    }
    if (ap != NULL && esp_netif_is_netif_up(ap)) {
        vstr_add_str(out, ", AP on");
    }
}

// The local time (tab5.timezone()) by the system clock, which is set from
// the RTC chip at power-up.
static void append_clock(vstr_t *out) {
    timeutils_struct_time_t tm;
    tab5_local_time(&tm);
    if (tm.tm_year < 2020) {
        vstr_add_str(out, "Clock not set");
        return;
    }
    static const char days[7][4] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    static const char months[12][4] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    vstr_printf(out, "%s %d %s %02d:%02d", days[tm.tm_wday], tm.tm_mday, months[tm.tm_mon - 1],
        tm.tm_hour, tm.tm_min);
}

static mp_obj_t show_status(void) {
    vstr_t out;
    vstr_init(&out, 96);
    append_clock(&out);
    vstr_add_str(&out, " │ ");
    append_battery(&out);
    vstr_add_str(&out, " │ ");
    append_sd(&out);
    vstr_add_str(&out, " │ ");
    append_wifi(&out);
    tab5_term_show_status(vstr_null_terminated_str(&out), STATUS_MS);
    return mp_obj_new_str_from_vstr(&out);
}

// tab5.status(): show the status bar, and return its text.
static mp_obj_t tab5_status(void) {
    return show_status();
}
MP_DEFINE_CONST_FUN_OBJ_0(tab5_status_obj, tab5_status);

static mp_obj_t tab5_status_cb(mp_obj_t arg) {
    show_status();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(tab5_status_cb_obj, tab5_status_cb);

void tab5_status_key_pressed(void) {
    mp_sched_schedule(MP_OBJ_FROM_PTR(&tab5_status_cb_obj), mp_const_none);
    mp_hal_wake_main_task();
}

// ---------------------------------------------------------------------------
// Brightness and volume keys. Each press shows the new level in the bar.

#define LEVEL_MS        (2000)
#define LEVEL_STEP      (10)
#define BRIGHTNESS_MIN  (10)    // the keys never switch the backlight off

static void show_level(const char *name, int percent) {
    char text[64];
    int len = snprintf(text, sizeof(text), "%s ", name);
    for (int i = 0; i < 10; i++) {
        // Full block, or light shade for the rest.
        len += snprintf(text + len, sizeof(text) - len, "%s", i < (percent + 5) / 10 ? "\u2588" : "\u2591");
    }
    snprintf(text + len, sizeof(text) - len, " %d%%", percent);
    tab5_term_show_status(text, LEVEL_MS);
}

// Called from the keyboard task; the backlight doesn't need the MicroPython
// task.
void tab5_brightness_key_pressed(int step) {
    int p = tab5_backlight_get();
    p = (p + LEVEL_STEP / 2) / LEVEL_STEP * LEVEL_STEP + step * LEVEL_STEP;
    p = p < BRIGHTNESS_MIN ? BRIGHTNESS_MIN : p > 100 ? 100 : p;
    tab5_backlight_set(p);
    show_level("Brightness", p);
}

// tab5.brightness([percent]): get, or set the backlight, 0 (off) .. 100.
static mp_obj_t tab5_brightness(size_t n_args, const mp_obj_t *args) {
    if (n_args == 0) {
        return MP_OBJ_NEW_SMALL_INT(tab5_backlight_get());
    }
    tab5_backlight_set(mp_obj_get_int(args[0]));
    return mp_const_none;
}
MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(tab5_brightness_obj, 0, 1, tab5_brightness);

// The volume belongs to tab5.audio (frozen Python), so it is changed from the
// MicroPython task.
static mp_obj_t tab5_volume_cb(mp_obj_t step_in) {
    mp_obj_t vol = import_attr(qstr_from_str("tab5.audio"), MP_QSTR_volume);
    int v = mp_obj_get_int(mp_call_function_0(vol));
    v = (v + LEVEL_STEP / 2) / LEVEL_STEP * LEVEL_STEP + mp_obj_get_int(step_in) * LEVEL_STEP;
    v = v < 0 ? 0 : v > 100 ? 100 : v;
    mp_call_function_1(vol, MP_OBJ_NEW_SMALL_INT(v));
    show_level(v ? "Volume" : "Volume (muted)", v);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(tab5_volume_cb_obj, tab5_volume_cb);

void tab5_volume_key_pressed(int step) {
    mp_sched_schedule(MP_OBJ_FROM_PTR(&tab5_volume_cb_obj), MP_OBJ_NEW_SMALL_INT(step));
    mp_hal_wake_main_task();
}

// ---------------------------------------------------------------------------
// Ctrl+Alt+C: the settings screen (tab5._setup, frozen Python, curses).
//
// It reads the keyboard itself, so it is only opened at the >>> prompt: in
// the friendly REPL with Ctrl-C not set to interrupt (it is while a program
// runs). The callback then runs inside the REPL's wait for a key, and the
// line being typed is still there afterwards (curses draws on the alternate
// screen).

#define SETTINGS_BUSY_MS    (3000)

// Set from the key press until the screen has closed, so pressing the key
// again while it is open doesn't open it again afterwards.
static volatile bool settings_busy;

static mp_obj_t tab5_settings_cb(mp_obj_t arg) {
    (void)arg;
    bool shown = false;
    if (pyexec_mode_kind == PYEXEC_MODE_FRIENDLY_REPL && mp_interrupt_char == -1) {
        nlr_buf_t nlr;
        if (nlr_push(&nlr) == 0) {
            mp_obj_t key = import_attr(qstr_from_str("tab5._setup"), MP_QSTR_key);
            shown = mp_obj_is_true(mp_call_function_0(key));
            nlr_pop();
        } else {
            settings_busy = false;
            nlr_jump(nlr.ret_val);
        }
    }
    settings_busy = false;
    if (!shown) {
        tab5_term_show_status("Settings: at the >>> prompt (or tab5.setup())", SETTINGS_BUSY_MS);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(tab5_settings_cb_obj, tab5_settings_cb);

void tab5_settings_key_pressed(void) {
    if (settings_busy) {
        return;
    }
    settings_busy = true;
    if (!mp_sched_schedule(MP_OBJ_FROM_PTR(&tab5_settings_cb_obj), mp_const_none)) {
        settings_busy = false;
        return;
    }
    mp_hal_wake_main_task();
}

#endif // MICROPY_HW_TAB5_TERM
