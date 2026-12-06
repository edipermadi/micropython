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

// The tab5.jpeg module: JPEG pictures through the P4's hardware decoder.
//
// The JPEG engine decodes a (baseline) picture into RGB565 in PSRAM; the PPA
// then scales and rotates it onto the screen, or to the size asked for. A
// picture's EXIF orientation (as phones and cameras save it) is followed.

#include <string.h>

#include "py/builtin.h"
#include "py/runtime.h"
#include "py/mperrno.h"
#include "py/mphal.h"
#include "py/stream.h"
#include "py/ringbuf.h"
#include "mphalport.h"
#include "tab5_board.h"

#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"

#if MICROPY_HW_TAB5_TERM

static const char *TAG = "tab5_jpeg";

static jpeg_decoder_handle_t decoder;
static ppa_client_handle_t ppa;
static void *scaled; // decode()'s PPA output, freed if an exception comes

// A decoded picture: RGB565, stride x rows (padded to whole MCUs), of which
// width x height is the picture.
typedef struct {
    uint16_t *px;
    size_t size;
    uint32_t width, height, stride, rows;
    int orientation; // EXIF: 1 upright, 3 upside down, 6 turned left, 8 right
} picture_t;

static void check(esp_err_t err, const char *what) {
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: %s", what, esp_err_to_name(err));
        if (err == ESP_ERR_NO_MEM) {
            mp_raise_type(&mp_type_MemoryError);
        }
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("%s: %s"), what, esp_err_to_name(err));
    }
}

// The JPEG file (a path) or data (bytes-like), in a buffer the decoder can
// read; *len its size. Free with heap_caps_free().
static uint8_t *load(mp_obj_t src, size_t *len) {
    jpeg_decode_memory_alloc_cfg_t mem = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    size_t got;
    uint8_t *buf;
    if (mp_obj_is_str(src)) {
        mp_obj_t open_args[2] = { src, MP_OBJ_NEW_QSTR(MP_QSTR_rb) };
        mp_obj_t file = mp_call_function_n_kw(MP_OBJ_FROM_PTR(&mp_builtin_open_obj), 2, 0, open_args);
        int errcode = 0;
        mp_off_t size = mp_stream_seek(file, 0, MP_SEEK_END, &errcode);
        if (errcode == 0) {
            mp_stream_seek(file, 0, MP_SEEK_SET, &errcode);
        }
        if (errcode != 0) {
            mp_stream_close(file);
            mp_raise_OSError(errcode);
        }
        buf = size > 0 ? jpeg_alloc_decoder_mem(size, &mem, &got) : NULL;
        if (buf == NULL) {
            mp_stream_close(file);
            if (size == 0) {
                mp_raise_ValueError(MP_ERROR_TEXT("empty file"));
            }
            mp_raise_type(&mp_type_MemoryError);
        }
        mp_uint_t done = mp_stream_rw(file, buf, size, &errcode, MP_STREAM_RW_READ);
        mp_stream_close(file);
        if (errcode != 0 || done != (mp_uint_t)size) {
            heap_caps_free(buf);
            mp_raise_OSError(errcode ? errcode : MP_EIO);
        }
        *len = size;
    } else {
        mp_buffer_info_t bi;
        mp_get_buffer_raise(src, &bi, MP_BUFFER_READ);
        buf = bi.len > 0 ? jpeg_alloc_decoder_mem(bi.len, &mem, &got) : NULL;
        if (buf == NULL) {
            if (bi.len == 0) {
                mp_raise_ValueError(MP_ERROR_TEXT("no data"));
            }
            mp_raise_type(&mp_type_MemoryError);
        }
        memcpy(buf, bi.buf, bi.len);
        *len = bi.len;
    }
    return buf;
}

// The EXIF orientation (1 if there is none).
static int exif_orientation(const uint8_t *d, size_t len) {
    size_t i = 2;
    while (i + 4 <= len && d[i] == 0xff) {
        uint8_t marker = d[i + 1];
        size_t seg = (d[i + 2] << 8) | d[i + 3];
        if (marker == 0xda || marker == 0xd9) {
            break; // the picture data: no EXIF before it
        }
        if (marker == 0xe1 && seg >= 16 && i + 2 + seg <= len && !memcmp(d + i + 4, "Exif\0\0", 6)) {
            const uint8_t *t = d + i + 10;
            size_t tlen = seg - 8;
            bool le = t[0] == 'I';
            #define U16(p) (le ? (p)[0] | (p)[1] << 8 : (p)[0] << 8 | (p)[1])
            #define U32(p) (le ? (p)[0] | (p)[1] << 8 | (p)[2] << 16 | (uint32_t)(p)[3] << 24 \
    : (uint32_t)(p)[0] << 24 | (p)[1] << 16 | (p)[2] << 8 | (p)[3])
            uint32_t ifd = U32(t + 4);
            if (ifd + 2 > tlen) {
                return 1;
            }
            int n = U16(t + ifd);
            for (int k = 0; k < n && ifd + 2 + k * 12 + 12 <= tlen; k++) {
                const uint8_t *e = t + ifd + 2 + k * 12;
                if (U16(e) == 0x0112) {
                    int o = U16(e + 8);
                    return o >= 1 && o <= 8 ? o : 1;
                }
            }
            #undef U16
            #undef U32
            return 1;
        }
        i += 2 + seg;
    }
    return 1;
}

// Make the frame header (SOF0) say the size in whole MCUs. A JPEG holds
// whole MCUs anyway, and the decoder driver turns down sizes whose area isn't
// a multiple of 8 pixels (1001 x 667, say); the padding is cropped after.
static void pad_frame_size(uint8_t *d, size_t len, uint32_t w, uint32_t h) {
    size_t i = 2;
    while (i + 9 <= len && d[i] == 0xff) {
        uint8_t marker = d[i + 1];
        if (marker == 0xc0) {
            d[i + 5] = h >> 8;
            d[i + 6] = h;
            d[i + 7] = w >> 8;
            d[i + 8] = w;
            return;
        }
        if (marker == 0xda || marker == 0xd9) {
            return;
        }
        i += 2 + ((d[i + 2] << 8) | d[i + 3]);
    }
}

static void decode(mp_obj_t src, picture_t *pic) {
    size_t len;
    uint8_t *data = load(src, &len);
    jpeg_decode_picture_info_t info;
    esp_err_t err = jpeg_decoder_get_info(data, len, &info);
    if (err != ESP_OK) {
        heap_caps_free(data);
        mp_raise_ValueError(MP_ERROR_TEXT("not a baseline JPEG"));
    }
    pic->width = info.width;
    pic->height = info.height;
    pic->orientation = exif_orientation(data, len);
    // Whole MCUs: 16 x 16 pixels (4:2:0), 16 x 8 (4:2:2), else 8 x 8.
    uint32_t mx = 8, my = 8;
    if (info.sample_method == JPEG_DOWN_SAMPLING_YUV420) {
        mx = my = 16;
    } else if (info.sample_method == JPEG_DOWN_SAMPLING_YUV422) {
        mx = 16;
    }
    pic->stride = (info.width + mx - 1) / mx * mx;
    pic->rows = (info.height + my - 1) / my * my;
    bool gray = info.sample_method == JPEG_DOWN_SAMPLING_GRAY;
    pad_frame_size(data, len, pic->stride, pic->rows);

    if (decoder == NULL) {
        jpeg_decode_engine_cfg_t cfg = { .timeout_ms = 10000 };
        err = jpeg_new_decoder_engine(&cfg, &decoder);
        if (err != ESP_OK) {
            heap_caps_free(data);
            check(err, "JPEG decoder");
        }
    }
    jpeg_decode_memory_alloc_cfg_t mem = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    pic->px = jpeg_alloc_decoder_mem((size_t)pic->stride * pic->rows * 2, &mem, &pic->size);
    if (pic->px == NULL) {
        heap_caps_free(data);
        mp_raise_msg_varg(&mp_type_MemoryError, MP_ERROR_TEXT("%ux%u picture too big"),
            (unsigned)info.width, (unsigned)info.height);
    }
    // Grey pictures only decode to grey: one byte a pixel, at the start of
    // the buffer, widened to RGB565 below.
    jpeg_decode_cfg_t cfg = {
        .output_format = gray ? JPEG_DECODE_OUT_FORMAT_GRAY : JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t out_len = 0;
    MP_THREAD_GIL_EXIT();
    err = jpeg_decoder_process(decoder, &cfg, data, len, (uint8_t *)pic->px, pic->size, &out_len);
    MP_THREAD_GIL_ENTER();
    heap_caps_free(data);
    if (err != ESP_OK) {
        heap_caps_free(pic->px);
        pic->px = NULL;
        check(err, "JPEG decode");
    }
    if (gray) {
        const uint8_t *g = (const uint8_t *)pic->px;
        for (size_t i = (size_t)pic->stride * pic->rows; i-- > 0;) {
            uint8_t v = g[i];
            pic->px[i] = ((v >> 3) << 11) | ((v >> 2) << 5) | (v >> 3);
        }
        esp_cache_msync(pic->px, pic->size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
}

static void ppa_start(void) {
    if (ppa == NULL) {
        ppa_client_config_t cfg = { .oper_type = PPA_OPERATION_SRM };
        check(ppa_register_client(&cfg, &ppa), "PPA");
    }
}

// Rotation (PPA angles are counter-clockwise) that makes the picture upright.
static int exif_angle(int orientation) {
    return orientation == 3 ? 180 : orientation == 6 ? 270 : orientation == 8 ? 90 : 0;
}

static ppa_srm_rotation_angle_t ppa_angle(int degrees) {
    switch (degrees % 360) {
        case 90:
            return PPA_SRM_ROTATION_ANGLE_90;
        case 180:
            return PPA_SRM_ROTATION_ANGLE_180;
        case 270:
            return PPA_SRM_ROTATION_ANGLE_270;
        default:
            return PPA_SRM_ROTATION_ANGLE_0;
    }
}

// The biggest scale, in the PPA's 1/16 steps, at which w x h fits in
// box_w x box_h.
static float fit(uint32_t w, uint32_t h, uint32_t box_w, uint32_t box_h) {
    uint32_t kx = box_w * 16 / w, ky = box_h * 16 / h;
    uint32_t k = kx < ky ? kx : ky;
    if (k > 255) {
        k = 255; // the PPA scales up to just under 16x
    }
    if (k == 0) {
        mp_raise_ValueError(MP_ERROR_TEXT("picture too big to scale down"));
    }
    return k / 16.0f;
}

// Scale and rotate pic into out (out_w x out_h pixels), centred.
static void place(const picture_t *pic, void *out, size_t out_size, uint32_t out_w, uint32_t out_h,
    float scale, int degrees) {
    uint32_t w = (uint32_t)(pic->width * scale), h = (uint32_t)(pic->height * scale);
    if (degrees % 180) {
        uint32_t t = w;
        w = h;
        h = t;
    }
    ppa_srm_oper_config_t op = {
        .in = {
            .buffer = pic->px,
            .pic_w = pic->stride,
            .pic_h = pic->rows,
            .block_w = pic->width,
            .block_h = pic->height,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = out,
            .buffer_size = out_size,
            .pic_w = out_w,
            .pic_h = out_h,
            .block_offset_x = w < out_w ? (out_w - w) / 2 : 0,
            .block_offset_y = h < out_h ? (out_h - h) / 2 : 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = ppa_angle(degrees),
        .scale_x = scale,
        .scale_y = scale,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    MP_THREAD_GIL_EXIT();
    esp_err_t err = ppa_do_scale_rotate_mirror(ppa, &op);
    MP_THREAD_GIL_ENTER();
    check(err, "PPA");
}

// ---------------------------------------------------------------------------
// Python API.

// jpeg.info(src) -> (width, height), upright (EXIF orientation applied).
static mp_obj_t jpeg_info(mp_obj_t src) {
    size_t len;
    uint8_t *data = load(src, &len);
    jpeg_decode_picture_info_t info;
    esp_err_t err = jpeg_decoder_get_info(data, len, &info);
    int o = exif_orientation(data, len);
    heap_caps_free(data);
    if (err != ESP_OK) {
        mp_raise_ValueError(MP_ERROR_TEXT("not a baseline JPEG"));
    }
    bool turned = exif_angle(o) % 180;
    mp_obj_t t[2] = {
        mp_obj_new_int(turned ? info.height : info.width),
        mp_obj_new_int(turned ? info.width : info.height),
    };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_1(jpeg_info_obj, jpeg_info);

// jpeg.show(src, seconds=None): the picture full screen (scaled to fit,
// following the terminal's rotation) until a key is pressed (that key is
// consumed), Ctrl-C, or for `seconds`.
static mp_obj_t jpeg_show(size_t n_args, const mp_obj_t *args) {
    uint16_t *fb = tab5_term_framebuffer();
    if (fb == NULL) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no display"));
    }
    mp_int_t ms = n_args > 1 && args[1] != mp_const_none ? (mp_int_t)(mp_obj_get_float(args[1]) * 1000) : -1;
    picture_t pic;
    decode(args[0], &pic);
    const size_t fb_size = TAB5_LCD_H_RES * TAB5_LCD_V_RES * 2;
    // The panel is portrait; the terminal's rotation turns it (as the
    // camera preview does), then the picture's own orientation.
    int rotation = tab5_term_get_rotation();
    static const int screen_angle[4] = { 0, 270, 180, 90 };
    int degrees = (screen_angle[rotation] + exif_angle(pic.orientation)) % 360;
    uint32_t sw = (rotation & 1) ? TAB5_LCD_V_RES : TAB5_LCD_H_RES;
    uint32_t sh = (rotation & 1) ? TAB5_LCD_H_RES : TAB5_LCD_V_RES;
    bool turned = exif_angle(pic.orientation) % 180;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        float scale = turned ? fit(pic.height, pic.width, sw, sh) : fit(pic.width, pic.height, sw, sh);
        ppa_start();
        tab5_term_pause(true);
        memset(fb, 0, fb_size);
        esp_cache_msync(fb, fb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        place(&pic, fb, fb_size, TAB5_LCD_H_RES, TAB5_LCD_V_RES, scale, degrees);
        heap_caps_free(pic.px);
        pic.px = NULL;
        mp_uint_t start = mp_hal_ticks_ms();
        while (ms < 0 || (mp_int_t)(mp_hal_ticks_ms() - start) < ms) {
            if (ringbuf_peek(&stdin_ringbuf) >= 0) {
                ringbuf_get(&stdin_ringbuf);
                break;
            }
            mp_hal_delay_ms(20); // Ctrl-C raises here
        }
        nlr_pop();
    } else {
        heap_caps_free(pic.px);
        tab5_term_pause(false);
        nlr_jump(nlr.ret_val);
    }
    tab5_term_pause(false);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(jpeg_show_obj, 1, 2, jpeg_show);

// jpeg.decode(src, width=None, height=None) -> (width, height, pixels):
// RGB565 pixels (as framebuf.RGB565), upright. With width and/or height,
// scaled down (or up) to fit in them, keeping the aspect ratio.
static mp_obj_t jpeg_decode(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_src, ARG_width, ARG_height };
    static const mp_arg_t allowed[] = {
        { MP_QSTR_src, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_width, MP_ARG_OBJ, {.u_obj = mp_const_none} },
        { MP_QSTR_height, MP_ARG_OBJ, {.u_obj = mp_const_none} },
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed), allowed, a);
    picture_t pic;
    decode(a[ARG_src].u_obj, &pic);
    int degrees = exif_angle(pic.orientation);
    bool turned = degrees % 180;
    uint32_t w = turned ? pic.height : pic.width, h = turned ? pic.width : pic.height;
    mp_obj_t result = mp_const_none;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        bool resize = a[ARG_width].u_obj != mp_const_none || a[ARG_height].u_obj != mp_const_none;
        if (!resize && degrees == 0) {
            // As decoded, less the padding.
            uint8_t *px = m_new(uint8_t, w * h * 2);
            for (uint32_t y = 0; y < h; y++) {
                memcpy(px + y * w * 2, pic.px + y * pic.stride, w * 2);
            }
            result = mp_obj_new_bytearray_by_ref(w * h * 2, px);
        } else {
            float scale = 1.0f;
            if (resize) {
                uint32_t bw = a[ARG_width].u_obj != mp_const_none ? mp_obj_get_int(a[ARG_width].u_obj) : 0xffff;
                uint32_t bh = a[ARG_height].u_obj != mp_const_none ? mp_obj_get_int(a[ARG_height].u_obj) : 0xffff;
                if (bw == 0 || bh == 0) {
                    mp_raise_ValueError(MP_ERROR_TEXT("size"));
                }
                scale = fit(w, h, bw, bh);
            }
            uint32_t ow = (uint32_t)(pic.width * scale), oh = (uint32_t)(pic.height * scale);
            if (turned) {
                uint32_t t = ow;
                ow = oh;
                oh = t;
            }
            ppa_start();
            size_t size = ow * oh * 2, got;
            jpeg_decode_memory_alloc_cfg_t mem = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
            scaled = jpeg_alloc_decoder_mem(size, &mem, &got);
            if (scaled == NULL) {
                mp_raise_type(&mp_type_MemoryError);
            }
            place(&pic, scaled, got, ow, oh, scale, degrees);
            esp_cache_msync(scaled, got, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            mp_obj_t buf = mp_obj_new_bytearray(size, scaled);
            heap_caps_free(scaled);
            scaled = NULL;
            w = ow;
            h = oh;
            result = buf;
        }
        nlr_pop();
    } else {
        heap_caps_free(pic.px);
        heap_caps_free(scaled);
        scaled = NULL;
        nlr_jump(nlr.ret_val);
    }
    heap_caps_free(pic.px);
    mp_obj_t t[3] = { mp_obj_new_int(w), mp_obj_new_int(h), result };
    return mp_obj_new_tuple(3, t);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(jpeg_decode_obj, 1, jpeg_decode);

static const mp_rom_map_elem_t jpeg_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_jpeg) },
    { MP_ROM_QSTR(MP_QSTR_show), MP_ROM_PTR(&jpeg_show_obj) },
    { MP_ROM_QSTR(MP_QSTR_decode), MP_ROM_PTR(&jpeg_decode_obj) },
    { MP_ROM_QSTR(MP_QSTR_info), MP_ROM_PTR(&jpeg_info_obj) },
};
static MP_DEFINE_CONST_DICT(jpeg_module_globals, jpeg_module_globals_table);

const mp_obj_module_t tab5_jpeg_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&jpeg_module_globals,
};

#endif // MICROPY_HW_TAB5_TERM
