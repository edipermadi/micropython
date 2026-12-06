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

// Touch screen of the M5Stack Tab5: tab5.touch() returns the points being
// touched, in the coordinates of the screen as tab5.rotation() turns it.
//
// The controller depends on the panel (see tab5_display.c):
//   ILI9881C: Goodix GT911 at 0x14 (or 0x5D), up to 5 points
//   ST7123 / ST7121: the panel's own touch controller at 0x55, up to 10
// Both have 16-bit register addresses and report in the panel's native
// portrait coordinates, 720 x 1280. They are read through machine.I2C(1),
// the system bus, in the MicroPython task.

#include <string.h>
#include "py/runtime.h"
#include "py/mperrno.h"
#include "py/mphal.h"
#include "extmod/modmachine.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tab5_board.h"

#if MICROPY_HW_TAB5_TERM

#define GT911_ADDR      (0x14)
#define GT911_ADDR_ALT  (0x5d)
#define GT911_STATUS    (0x814e) // bit 7: new report, bits 0-3: points
#define GT911_POINTS    (0x814f) // 8 bytes per point
#define GT911_MAX       (5)

#define ST7123_ADDR     (0x55)
#define ST7123_ADV_INFO (0x0010) // bit 3: coordinates are reported
#define ST7123_MAX_REG  (0x0009)
#define ST7123_POINTS   (0x0014) // 7 bytes per point
#define ST7123_MAX      (10)

#define TOUCH_MAX       (10)

static struct {
    mp_obj_base_t *i2c;
    uint8_t addr;           // 0 until the controller is found
    bool gt911;
    // The GT911 only flags new reports, so the last one is kept.
    int n;
    uint16_t x[TOUCH_MAX], y[TOUCH_MAX];
} touch;

static int transfer(size_t n, mp_machine_i2c_buf_t *bufs, unsigned int flags) {
    const mp_machine_i2c_p_t *p = MP_OBJ_TYPE_GET_SLOT(touch.i2c->type, protocol);
    return p->transfer(touch.i2c, touch.addr, n, bufs, flags);
}

static bool reg_read(uint16_t reg, uint8_t *data, size_t len) {
    uint8_t a[2] = { reg >> 8, reg & 0xff };
    mp_machine_i2c_buf_t bufs[2] = { { .len = 2, .buf = a }, { .len = len, .buf = data } };
    return transfer(2, bufs, MP_MACHINE_I2C_FLAG_WRITE1 | MP_MACHINE_I2C_FLAG_READ | MP_MACHINE_I2C_FLAG_STOP) >= 0;
}

static bool reg_write(uint16_t reg, uint8_t val) {
    uint8_t b[3] = { reg >> 8, reg & 0xff, val };
    mp_machine_i2c_buf_t buf = { .len = 3, .buf = b };
    return transfer(1, &buf, MP_MACHINE_I2C_FLAG_STOP) >= 0;
}

static void touch_open(void) {
    // machine.I2C(1) is a static object, so it can be kept between calls.
    mp_obj_t machine = mp_import_name(MP_QSTR_machine, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
    touch.i2c = MP_OBJ_TO_PTR(mp_call_function_1(mp_load_attr(machine, MP_QSTR_I2C), MP_OBJ_NEW_SMALL_INT(1)));
    touch.gt911 = strcmp(tab5_display_panel_name(), "ILI9881C") == 0;
    uint8_t v;
    touch.addr = touch.gt911 ? GT911_ADDR : ST7123_ADDR;
    if (touch.gt911 && !reg_read(GT911_STATUS, &v, 1)) {
        touch.addr = GT911_ADDR_ALT;
    }
    touch.n = 0;
}

static bool read_gt911(void) {
    uint8_t status;
    if (!reg_read(GT911_STATUS, &status, 1)) {
        return false;
    }
    if (!(status & 0x80)) {
        return true; // nothing new: the last report stands
    }
    int n = status & 0x0f;
    uint8_t b[GT911_MAX * 8];
    if (n > GT911_MAX || (n > 0 && !reg_read(GT911_POINTS, b, n * 8))) {
        n = 0;
    }
    reg_write(GT911_STATUS, 0);
    for (int i = 0; i < n; i++) {
        touch.x[i] = b[i * 8 + 1] | (b[i * 8 + 2] << 8);
        touch.y[i] = b[i * 8 + 3] | (b[i * 8 + 4] << 8);
    }
    touch.n = n;
    return true;
}

static bool read_st7123(void) {
    uint8_t adv, max;
    if (!reg_read(ST7123_ADV_INFO, &adv, 1)) {
        return false;
    }
    touch.n = 0;
    if (!(adv & 0x08)) {
        return true;
    }
    if (!reg_read(ST7123_MAX_REG, &max, 1)) {
        return false;
    }
    max = max > ST7123_MAX ? ST7123_MAX : max;
    uint8_t b[ST7123_MAX * 7];
    if (max == 0 || !reg_read(ST7123_POINTS, b, max * 7)) {
        return max == 0;
    }
    for (int i = 0; i < max; i++) {
        const uint8_t *p = b + i * 7;
        if (p[0] & 0x80) {
            touch.x[touch.n] = ((p[0] & 0x3f) << 8) | p[1];
            touch.y[touch.n] = (p[2] << 8) | p[3];
            touch.n++;
        }
    }
    return true;
}

// Native portrait coordinates to those of the rotated screen; the inverse of
// the mapping in tab5_term.c's draw_cell().
static void map_point(int px, int py, int *x_out, int *y_out) {
    const int W = TAB5_LCD_H_RES, H = TAB5_LCD_V_RES;
    px = px < 0 ? 0 : px >= W ? W - 1 : px;
    py = py < 0 ? 0 : py >= H ? H - 1 : py;
    int x, y;
    switch (tab5_term_get_rotation()) {
        case 0:
            x = px;
            y = py;
            break;
        case 1:
            x = py;
            y = W - 1 - px;
            break;
        case 2:
            x = W - 1 - px;
            y = H - 1 - py;
            break;
        default:
            x = H - 1 - py;
            y = px;
            break;
    }
    *x_out = x;
    *y_out = y;
}

static mp_obj_t point(int px, int py) {
    int x, y;
    map_point(px, py, &x, &y);
    mp_obj_t t[2] = { MP_OBJ_NEW_SMALL_INT(x), MP_OBJ_NEW_SMALL_INT(y) };
    return mp_obj_new_tuple(2, t);
}

// Read the controller into touch.n/x/y; false if it doesn't answer. May
// raise (opening machine.I2C(1)).
static bool touch_read(void) {
    bool ok = false;
    // Try twice: machine.I2C(1) may have been deinitialised (soft reset).
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (touch.i2c == NULL || attempt > 0) {
            touch_open();
        }
        ok = touch.gt911 ? read_gt911() : read_st7123();
    }
    return ok;
}

// ---------------------------------------------------------------------------
// Scrolling the terminal by dragging a finger up or down; a touch also wakes
// a blank screen. The render task asks for a read every TOUCH_POLL_MS
// (tab5_touch_tick); it is done in the MicroPython task, as a scheduled
// callback, because that is where machine.I2C(1) is used. While Python
// itself reads the touch screen (tab5.touch()), the terminal leaves it alone.

#define TOUCH_POLL_MS       (50)
#define APP_QUIET_MS        (2000)  // after tab5.touch(), no scrolling for this long
#define QUEUED_TIMEOUT_MS   (1000)  // a callback lost (soft reset) doesn't block polling

static volatile TickType_t app_touch_at;
static volatile TickType_t queued_at;
static volatile bool queued;
static struct {
    bool down;          // a finger is on the screen
    bool ignore;        // ...but it woke the screen up
    int y0, view0;      // where the drag began
} drag;

static void scroll_gesture(void) {
    if (touch.n == 0) {
        drag.down = false;
        return;
    }
    int x, y;
    map_point(touch.x[0], touch.y[0], &x, &y);
    if (!drag.down) {
        drag.down = true;
        drag.ignore = tab5_term_wake();
        drag.y0 = y;
        drag.view0 = tab5_term_get_view();
        return;
    }
    if (!drag.ignore) {
        // Dragging down shows older lines, as on a phone.
        tab5_term_set_view(drag.view0 + (y - drag.y0) / tab5_term_cell_height());
    }
}

static mp_obj_t touch_scroll_cb(mp_obj_t arg) {
    queued = false;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        bool ok = touch_read();
        nlr_pop();
        if (ok) {
            scroll_gesture();
        }
    } else {
        touch.i2c = NULL;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(touch_scroll_cb_obj, touch_scroll_cb);

// Called by the terminal's render task every frame while the REPL is shown.
void tab5_touch_tick(void) {
    static TickType_t last;
    TickType_t now = xTaskGetTickCount();
    if (now - last < pdMS_TO_TICKS(TOUCH_POLL_MS)) {
        return;
    }
    last = now;
    if (now - app_touch_at < pdMS_TO_TICKS(APP_QUIET_MS)) {
        return;
    }
    if (queued && now - queued_at < pdMS_TO_TICKS(QUEUED_TIMEOUT_MS)) {
        return;
    }
    queued = true;
    queued_at = now;
    if (mp_sched_schedule(MP_OBJ_FROM_PTR(&touch_scroll_cb_obj), mp_const_none)) {
        mp_hal_wake_main_task();
    } else {
        queued = false;
    }
}

// tab5.touch() -> [(x, y), ...], empty when nothing touches the screen.
static mp_obj_t tab5_touch(void) {
    app_touch_at = xTaskGetTickCount();
    drag.down = false;
    if (!touch_read()) {
        mp_raise_OSError(MP_EIO);
    }
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (int i = 0; i < touch.n; i++) {
        mp_obj_list_append(list, point(touch.x[i], touch.y[i]));
    }
    return list;
}
MP_DEFINE_CONST_FUN_OBJ_0(tab5_touch_obj, tab5_touch);

#endif // MICROPY_HW_TAB5_TERM
