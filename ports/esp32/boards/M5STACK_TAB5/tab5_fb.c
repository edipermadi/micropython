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

// The tab5.display module: the screen as a framebuf.FrameBuffer.
//
// Scripts draw into a buffer of their own (RGB565, in PSRAM), the size of
// the screen as tab5.rotation() turns it, eg 1280x720 in landscape, or a
// half (third...) of that with open(scale=2). show() copies it, or a part
// of it, to the panel's frame buffer through the PPA, which turns it the
// right way round (the panel itself is 720x1280 portrait) and enlarges it
// by scale. The terminal stops drawing while the display is open.
//
// The display closes by itself (the terminal comes back) when the program
// that opened it ends with an exception, Ctrl-C included, so the traceback
// can be seen; and on Ctrl+L, or a soft reset. A program that ends normally
// leaves its picture on the screen until then, or until display.close().

#include <string.h>

#include "py/runtime.h"
#include "py/mperrno.h"
#include "tab5_board.h"

#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "esp_log.h"
#include "driver/ppa.h"

#if MICROPY_HW_TAB5_TERM

static const char *TAG = "tab5_fb";

#define PANEL_W     (TAB5_LCD_H_RES)    // 720
#define PANEL_H     (TAB5_LCD_V_RES)    // 1280
#define FB_BYTES    (PANEL_W * PANEL_H * 2)
#define FB_ALIGN    (128)               // a cache line, at least

static ppa_client_handle_t ppa;
// The scripts' buffer. Allocated on first use and kept: FrameBuffers made
// from it may outlive a close() or a soft reset.
static uint16_t *buf;
static int rotation;            // that the buffer is drawn in
static int scale = 1;           // each buffer pixel is scale x scale on the screen
static int canvas_w, canvas_h;  // the buffer's size, in its pixels
static volatile bool is_open;   // the terminal is paused for us

static void check(esp_err_t err, const char *what) {
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: %s", what, esp_err_to_name(err));
        if (err == ESP_ERR_NO_MEM) {
            mp_raise_type(&mp_type_MemoryError);
        }
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s: %s"), what, esp_err_to_name(err));
    }
}

static void logical_size(int r, int *w, int *h) {
    *w = (r & 1) ? PANEL_H : PANEL_W;
    *h = (r & 1) ? PANEL_W : PANEL_H;
}

// Give the screen back to the terminal. Safe from any task.
void tab5_display_release(void) {
    if (is_open) {
        is_open = false;
        tab5_term_pause(false);
    }
}

// After code run by the REPL (or boot.py, main.py): close if it failed.
void tab5_display_after_exec(bool failed) {
    if (failed) {
        tab5_display_release();
    }
}

bool tab5_display_is_open(void) {
    return is_open;
}

// Pause the terminal. Done again for each show(), as jpeg.show() and the
// camera preview hand the screen back to the terminal when they end.
static void take_screen(void) {
    tab5_term_pause(true);
    is_open = true;
}

// display.open(rotation=None, scale=1) -> FrameBuffer: the screen, rotated
// as the terminal is (or as rotation says, 0..3), with each of its pixels
// scale x scale on the screen (1..8): drawing a smaller buffer is faster.
// Its contents are kept from the last time; the screen shows the terminal
// until the first show().
static mp_obj_t display_open(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_rotation, ARG_scale };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_rotation, MP_ARG_OBJ, {.u_obj = mp_const_none} },
        { MP_QSTR_scale, MP_ARG_INT, {.u_int = 1} },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed), allowed, a);
    int r = tab5_term_get_rotation();
    if (a[ARG_rotation].u_obj != mp_const_none) {
        r = mp_obj_get_int(a[ARG_rotation].u_obj);
        if (r < 0 || r > 3) {
            mp_raise_ValueError(MP_ERROR_TEXT("rotation must be 0..3"));
        }
    }
    int sc = a[ARG_scale].u_int;
    if (sc < 1 || sc > 8) {
        mp_raise_ValueError(MP_ERROR_TEXT("scale must be 1..8"));
    }
    if (tab5_term_framebuffer() == NULL) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no display"));
    }
    if (buf == NULL) {
        buf = heap_caps_aligned_calloc(FB_ALIGN, 1, FB_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == NULL) {
            mp_raise_type(&mp_type_MemoryError);
        }
    }
    if (ppa == NULL) {
        ppa_client_config_t cfg = { .oper_type = PPA_OPERATION_SRM };
        check(ppa_register_client(&cfg, &ppa), "PPA");
    }
    rotation = r;
    scale = sc;
    int w, h;
    logical_size(r, &w, &h);
    canvas_w = w / sc;
    canvas_h = h / sc;
    // framebuf.FrameBuffer(bytearray over buf, w, h, framebuf.RGB565)
    mp_obj_t framebuf = mp_import_name(MP_QSTR_framebuf, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
    mp_obj_t fb_args[4] = {
        mp_obj_new_bytearray_by_ref(canvas_w * canvas_h * 2, buf),
        MP_OBJ_NEW_SMALL_INT(canvas_w),
        MP_OBJ_NEW_SMALL_INT(canvas_h),
        mp_load_attr(framebuf, MP_QSTR_RGB565),
    };
    mp_obj_t fb = mp_call_function_n_kw(mp_load_attr(framebuf, MP_QSTR_FrameBuffer), 4, 0, fb_args);
    take_screen();
    return fb;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(display_open_obj, 0, display_open);

// Copy a w x h block at (bx, by) of the picture src (pic_w x pic_h, RGB565)
// to the screen rectangle (x, y, w, h) of the canvas, turned and enlarged as
// the display is open; the rectangle is already clipped and not empty.
static void to_panel(const void *src, int pic_w, int pic_h, int bx, int by,
    int x, int y, int w, int h) {
    // Where the block lands on the panel, as the terminal draws it (see
    // draw_cell in tab5_term.c), and the PPA's (counter-clockwise) angle;
    // in screen pixels.
    int sx = x * scale, sy = y * scale, sw = w * scale, sh = h * scale;
    int px, py;
    ppa_srm_rotation_angle_t angle;
    switch (rotation) {
        case 0:
            px = sx;
            py = sy;
            angle = PPA_SRM_ROTATION_ANGLE_0;
            break;
        case 1:
            px = PANEL_W - sy - sh;
            py = sx;
            angle = PPA_SRM_ROTATION_ANGLE_270;
            break;
        case 2:
            px = PANEL_W - sx - sw;
            py = PANEL_H - sy - sh;
            angle = PPA_SRM_ROTATION_ANGLE_180;
            break;
        default:
            px = sy;
            py = PANEL_H - sx - sw;
            angle = PPA_SRM_ROTATION_ANGLE_90;
            break;
    }
    ppa_srm_oper_config_t op = {
        .in = {
            .buffer = src,
            .pic_w = pic_w,
            .pic_h = pic_h,
            .block_w = w,
            .block_h = h,
            .block_offset_x = bx,
            .block_offset_y = by,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = tab5_term_framebuffer(),
            .buffer_size = FB_BYTES,
            .pic_w = PANEL_W,
            .pic_h = PANEL_H,
            .block_offset_x = px,
            .block_offset_y = py,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = angle,
        .scale_x = (float)scale,
        .scale_y = (float)scale,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    // The PPA writes the source back from the cache itself.
    MP_THREAD_GIL_EXIT();
    esp_err_t err = ppa_do_scale_rotate_mirror(ppa, &op);
    MP_THREAD_GIL_ENTER();
    check(err, "PPA");
}

// Clip (x, y, w, h) to the canvas; false if nothing is left.
static bool clip(int *x, int *y, int *w, int *h) {
    if (*x < 0) {
        *w += *x;
        *x = 0;
    }
    if (*y < 0) {
        *h += *y;
        *y = 0;
    }
    if (*x + *w > canvas_w) {
        *w = canvas_w - *x;
    }
    if (*y + *h > canvas_h) {
        *h = canvas_h - *y;
    }
    return *w > 0 && *h > 0;
}

// display.show(x=0, y=0, w=None, h=None): copy the buffer (or that part of
// it) to the screen. Takes the screen back if Ctrl+L gave it away.
static mp_obj_t display_show(size_t n_args, const mp_obj_t *args) {
    if (buf == NULL || ppa == NULL) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("display not open"));
    }
    // In the buffer's pixels.
    int x = n_args > 0 ? mp_obj_get_int(args[0]) : 0;
    int y = n_args > 1 ? mp_obj_get_int(args[1]) : 0;
    int w = n_args > 2 && args[2] != mp_const_none ? mp_obj_get_int(args[2]) : canvas_w - x;
    int h = n_args > 3 && args[3] != mp_const_none ? mp_obj_get_int(args[3]) : canvas_h - y;
    take_screen();
    if (clip(&x, &y, &w, &h)) {
        to_panel(buf, canvas_w, canvas_h, x, y, x, y, w, h);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(display_show_obj, 0, 4, display_show);

// For tab5.ui (LVGL's "partial" mode): a buffer in internal RAM, which the
// CPU draws in faster than in PSRAM and the PPA can read. One, kept, made
// bigger when asked; nbytes is rounded up to a cache line. _strip(0) frees
// it (at a soft reset, when nothing can be using it any more).
static uint8_t *strip;
static size_t strip_size;

static mp_obj_t display_strip(mp_obj_t nbytes_in) {
    mp_int_t want = mp_obj_get_int(nbytes_in);
    if (want <= 0) {
        heap_caps_free(strip);
        strip = NULL;
        strip_size = 0;
        return mp_const_none;
    }
    size_t n = (want + FB_ALIGN - 1) & ~(size_t)(FB_ALIGN - 1);
    if (n > strip_size) {
        heap_caps_free(strip);
        strip_size = 0;
        strip = heap_caps_aligned_calloc(FB_ALIGN, 1, n,
            MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        if (strip == NULL) {
            mp_raise_type(&mp_type_MemoryError);
        }
        strip_size = n;
    }
    return mp_obj_new_bytearray_by_ref(want, strip);
}
static MP_DEFINE_CONST_FUN_OBJ_1(display_strip_obj, display_strip);

// display._blit(src, x, y, w, h): src (w x h pixels, RGB565, from its start)
// to the canvas rectangle (x, y, w, h) on the screen, turned and enlarged as
// open() said. Takes the screen as show() does.
static mp_obj_t display_blit(size_t n_args, const mp_obj_t *args) {
    if (ppa == NULL || !canvas_w) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("display not open"));
    }
    mp_buffer_info_t src;
    mp_get_buffer_raise(args[0], &src, MP_BUFFER_READ);
    int x = mp_obj_get_int(args[1]), y = mp_obj_get_int(args[2]);
    int w = mp_obj_get_int(args[3]), h = mp_obj_get_int(args[4]);
    if (w <= 0 || h <= 0 || (size_t)w * h * 2 > src.len) {
        mp_raise_ValueError(MP_ERROR_TEXT("buffer too small"));
    }
    take_screen();
    // The source is clipped as the rectangle is.
    int x1 = x, y1 = y;
    int pw = w, ph = h;
    if (clip(&x, &y, &w, &h)) {
        to_panel(src.buf, pw, ph, x - x1, y - y1, x, y, w, h);
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(display_blit_obj, 5, 5, display_blit);

// display.close(): the terminal comes back. The buffer is kept.
static mp_obj_t display_close(void) {
    tab5_display_release();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(display_close_obj, display_close);

// display.size() -> (width, height) of the buffer open() gave, or while
// the display isn't open, of the screen as the terminal is turned.
static mp_obj_t display_size(void) {
    int w = canvas_w, h = canvas_h;
    if (!is_open) {
        logical_size(tab5_term_get_rotation(), &w, &h);
    }
    mp_obj_t t[2] = { MP_OBJ_NEW_SMALL_INT(w), MP_OBJ_NEW_SMALL_INT(h) };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(display_size_obj, display_size);

// display.is_open() -> whether the display has the screen.
static mp_obj_t display_is_open(void) {
    return mp_obj_new_bool(is_open);
}
static MP_DEFINE_CONST_FUN_OBJ_0(display_is_open_obj, display_is_open);

// display.rgb(r, g, b) -> the RGB565 colour (0..255 each) for FrameBuffer.
static mp_obj_t display_rgb(mp_obj_t r_in, mp_obj_t g_in, mp_obj_t b_in) {
    int r = mp_obj_get_int(r_in) & 0xff, g = mp_obj_get_int(g_in) & 0xff, b = mp_obj_get_int(b_in) & 0xff;
    return MP_OBJ_NEW_SMALL_INT(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}
static MP_DEFINE_CONST_FUN_OBJ_3(display_rgb_obj, display_rgb);

// display._peek(x, y) -> the RGB565 pixel at (x, y) of the panel itself
// (720x1280, portrait), as it is shown. For testing.
static mp_obj_t display_peek(mp_obj_t x_in, mp_obj_t y_in) {
    uint16_t *fb = tab5_term_framebuffer();
    int x = mp_obj_get_int(x_in), y = mp_obj_get_int(y_in);
    if (fb == NULL || x < 0 || x >= PANEL_W || y < 0 || y >= PANEL_H) {
        mp_raise_ValueError(NULL);
    }
    uint16_t *p = fb + y * PANEL_W + x;
    uintptr_t line = (uintptr_t)p & ~(uintptr_t)(FB_ALIGN - 1);
    esp_cache_msync((void *)line, FB_ALIGN, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    return MP_OBJ_NEW_SMALL_INT(*p);
}
static MP_DEFINE_CONST_FUN_OBJ_2(display_peek_obj, display_peek);

static const mp_rom_map_elem_t display_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_display) },
    { MP_ROM_QSTR(MP_QSTR_open), MP_ROM_PTR(&display_open_obj) },
    { MP_ROM_QSTR(MP_QSTR_show), MP_ROM_PTR(&display_show_obj) },
    { MP_ROM_QSTR(MP_QSTR_close), MP_ROM_PTR(&display_close_obj) },
    { MP_ROM_QSTR(MP_QSTR_size), MP_ROM_PTR(&display_size_obj) },
    { MP_ROM_QSTR(MP_QSTR_is_open), MP_ROM_PTR(&display_is_open_obj) },
    { MP_ROM_QSTR(MP_QSTR_rgb), MP_ROM_PTR(&display_rgb_obj) },
    { MP_ROM_QSTR(MP_QSTR__peek), MP_ROM_PTR(&display_peek_obj) },
    { MP_ROM_QSTR(MP_QSTR__strip), MP_ROM_PTR(&display_strip_obj) },
    { MP_ROM_QSTR(MP_QSTR__blit), MP_ROM_PTR(&display_blit_obj) },
    { MP_ROM_QSTR(MP_QSTR_WHITE), MP_ROM_INT(0xffff) },
    { MP_ROM_QSTR(MP_QSTR_BLACK), MP_ROM_INT(0x0000) },
    { MP_ROM_QSTR(MP_QSTR_RED), MP_ROM_INT(0xf800) },
    { MP_ROM_QSTR(MP_QSTR_GREEN), MP_ROM_INT(0x07e0) },
    { MP_ROM_QSTR(MP_QSTR_BLUE), MP_ROM_INT(0x001f) },
    { MP_ROM_QSTR(MP_QSTR_YELLOW), MP_ROM_INT(0xffe0) },
    { MP_ROM_QSTR(MP_QSTR_CYAN), MP_ROM_INT(0x07ff) },
    { MP_ROM_QSTR(MP_QSTR_MAGENTA), MP_ROM_INT(0xf81f) },
};
static MP_DEFINE_CONST_DICT(display_module_globals, display_module_globals_table);

const mp_obj_module_t tab5_display_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&display_module_globals,
};

#endif // MICROPY_HW_TAB5_TERM
