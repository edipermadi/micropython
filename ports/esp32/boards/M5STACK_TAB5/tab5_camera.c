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

// The tab5.camera module: the Tab5's 2 MP camera.
//
// The SmartSens SC202CS sensor (I2C 0x36 on the system bus, 24 MHz clock on
// GPIO36) sends RAW8 Bayer frames over one MIPI-CSI lane. The P4's ISP turns
// them into RGB565 (demosaic, colour matrix, gamma) and the CSI DMA writes
// them into one of three frame buffers in PSRAM, so there is always a whole,
// recent frame to read while the next one arrives. From there the PPA scales
// and rotates frames (for frame() and the preview) and the JPEG engine
// compresses them.
//
// The ISP of this P4 revision has no white balance gains or black level
// correction, so white balance is done in the colour matrix and the black
// level is taken off in the gamma curve. Exposure and white balance are
// measured in software on the output frames and adjusted whenever Python asks
// for a frame. The sensor's registers are written through machine.I2C(1),
// which Python may also be using, so all of this runs in the MicroPython task.

#include <math.h>
#include <string.h>

#include "py/builtin.h"
#include "py/runtime.h"
#include "py/mperrno.h"
#include "py/mphal.h"
#include "py/stream.h"
#include "extmod/modmachine.h"
#include "mphalport.h"
#include "tab5_board.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_clock_output.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_task.h"
#include "esp_timer.h"
#include "esp_cam_ctlr.h"
#include "esp_cam_ctlr_csi.h"
#include "driver/isp.h"
#include "driver/jpeg_encode.h"
#include "driver/ppa.h"

#if MICROPY_HW_TAB5_TERM

#include "tab5_camera_regs.h"

#define CAM_W               (1280)
#define CAM_H               (720)
#define CAM_FB_SIZE         (CAM_W * CAM_H * 2)
#define CAM_NBUF            (3)
#define CAM_XCLK_GPIO       (36)
#define CAM_LANE_MBPS       (576)
#define CAM_ISP_CLK_HZ      (80 * 1000 * 1000)
#define CAM_JPEG_OUT_SIZE   (1024 * 1024)
#define CAM_ALIGN           (128)
#define ALIGN_UP(n)         (((n) + CAM_ALIGN - 1) & ~(CAM_ALIGN - 1))

#define SC202CS_ADDR        (0x36)
#define SC202CS_CHIP_ID     (0xeb52)
#define SC202CS_EXP_MAX     (1250 - 6) // lines, VTS - 6
#define SC202CS_GAIN_MAX    (32.0f)    // 16x analog, 2x digital

#define AE_TARGET           (0.45f) // mean brightness of the output, 0..1
#define BLACK_LEVEL         (16)    // sensor black level in 8-bit RAW

static const char *TAG = "tab5_camera";

static struct {
    bool running;
    mp_obj_base_t *i2c;
    esp_clock_output_mapping_handle_t xclk;
    esp_cam_ctlr_handle_t csi;
    isp_proc_handle_t isp;
    ppa_client_handle_t ppa;
    jpeg_encoder_handle_t jpeg;
    uint8_t *jpeg_out;
    size_t jpeg_out_size;
    uint8_t *small;      // PPA output for frame()
    size_t small_size;

    // Frame buffers. Written by the CSI DMA; index of the one being written,
    // the newest complete one and the one Python is reading (or -1).
    uint8_t *buf[CAM_NBUF];
    int writing, ready, locked;
    volatile uint32_t frames;
    SemaphoreHandle_t frame_sem;
    portMUX_TYPE spin;

    // Exposure in lines, total gain, white balance gains (red, blue).
    uint32_t exposure;
    float gain;
    float wb_r, wb_b;
    bool auto_exposure, auto_wb;
    uint32_t tuned_frame; // frame number of the last adjustment
    int64_t tuned_at;     // and when it was made
} cam = {
    .writing = -1, .ready = -1, .locked = -1,
    .spin = portMUX_INITIALIZER_UNLOCKED,
};

// ---------------------------------------------------------------------------
// Sensor registers, through machine.I2C(1).

static void sensor_i2c_open(void) {
    mp_obj_t machine = mp_import_name(MP_QSTR_machine, mp_const_none, MP_OBJ_NEW_SMALL_INT(0));
    mp_obj_t i2c = mp_call_function_1(mp_load_attr(machine, MP_QSTR_I2C), MP_OBJ_NEW_SMALL_INT(1));
    cam.i2c = MP_OBJ_TO_PTR(i2c);
}

static int sensor_transfer(size_t n, mp_machine_i2c_buf_t *bufs, unsigned int flags) {
    const mp_machine_i2c_p_t *p = MP_OBJ_TYPE_GET_SLOT(cam.i2c->type, protocol);
    return p->transfer(cam.i2c, SC202CS_ADDR, n, bufs, flags);
}

static void sensor_write(uint16_t reg, uint8_t val) {
    uint8_t b[3] = { reg >> 8, reg & 0xff, val };
    mp_machine_i2c_buf_t buf = { .len = 3, .buf = b };
    if (sensor_transfer(1, &buf, MP_MACHINE_I2C_FLAG_STOP) < 0) {
        mp_raise_OSError(MP_EIO);
    }
}

static int sensor_read(uint16_t reg) {
    uint8_t a[2] = { reg >> 8, reg & 0xff }, v = 0;
    mp_machine_i2c_buf_t bufs[2] = { { .len = 2, .buf = a }, { .len = 1, .buf = &v } };
    if (sensor_transfer(2, bufs, MP_MACHINE_I2C_FLAG_WRITE1 | MP_MACHINE_I2C_FLAG_READ | MP_MACHINE_I2C_FLAG_STOP) < 0) {
        return -1;
    }
    return v;
}

// Exposure in lines (1 .. SC202CS_EXP_MAX); the register holds 1/16 lines.
static void sensor_set_exposure(uint32_t lines) {
    uint32_t v = lines << 4;
    sensor_write(0x3e00, (v >> 16) & 0x0f);
    sensor_write(0x3e01, (v >> 8) & 0xff);
    sensor_write(0x3e02, v & 0xf0);
}

// Total gain 1 .. SC202CS_GAIN_MAX: analog gain in powers of two up to 16x,
// the rest digital (coarse 2x steps, fine 1/128 steps up to 1.97x).
static void sensor_set_gain(float gain) {
    static const uint8_t again_reg[] = { 0x00, 0x01, 0x03, 0x07, 0x0f };
    int a = 0;
    while (a < 4 && gain >= 2.0f * (1 << a)) {
        a++;
    }
    float rest = gain / (1 << a);
    uint8_t coarse = 0x00;
    if (rest >= 2.0f) {
        coarse = 0x01;
        rest /= 2.0f;
    }
    int fine = (int)(rest * 128.0f + 0.5f);
    fine = fine < 0x80 ? 0x80 : fine > 0xfc ? 0xfc : fine;
    sensor_write(0x3812, 0x00); // group hold
    sensor_write(0x3e09, again_reg[a]);
    sensor_write(0x3e06, coarse);
    sensor_write(0x3e07, fine);
    sensor_write(0x3812, 0x30);
}

// ---------------------------------------------------------------------------
// Frame buffers, filled by the CSI DMA.

static int buf_index(const void *p) {
    for (int i = 0; i < CAM_NBUF; i++) {
        if (cam.buf[i] == p) {
            return i;
        }
    }
    return -1;
}

static bool IRAM_ATTR on_get_new_trans(esp_cam_ctlr_handle_t h, esp_cam_ctlr_trans_t *trans, void *arg) {
    portENTER_CRITICAL_ISR(&cam.spin);
    // Any buffer that is neither the one just completed nor being read;
    // rather not the newest complete one, unless there is no other.
    int next = -1;
    for (int i = 0; i < CAM_NBUF; i++) {
        if (i != cam.writing && i != cam.locked) {
            if (next < 0 || i != cam.ready) {
                next = i;
            }
        }
    }
    if (next == cam.ready) {
        cam.ready = -1;
    }
    cam.writing = next;
    portEXIT_CRITICAL_ISR(&cam.spin);
    trans->buffer = cam.buf[next];
    trans->buflen = CAM_FB_SIZE;
    return false;
}

static bool IRAM_ATTR on_trans_finished(esp_cam_ctlr_handle_t h, esp_cam_ctlr_trans_t *trans, void *arg) {
    int i = buf_index(trans->buffer);
    portENTER_CRITICAL_ISR(&cam.spin);
    if (i >= 0) {
        cam.ready = i;
        cam.frames++;
    }
    portEXIT_CRITICAL_ISR(&cam.spin);
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(cam.frame_sem, &woken);
    return woken == pdTRUE;
}

// Waits for a frame newer than frame number `after`, and holds on to it until
// frame_release(). Returns the buffer.
static uint8_t *frame_acquire(uint32_t after) {
    int64_t deadline = esp_timer_get_time() + 1000000;
    for (;;) {
        portENTER_CRITICAL(&cam.spin);
        if (cam.frames > after && cam.ready >= 0) {
            cam.locked = cam.ready;
            portEXIT_CRITICAL(&cam.spin);
            return cam.buf[cam.locked];
        }
        portEXIT_CRITICAL(&cam.spin);
        if (esp_timer_get_time() > deadline) {
            mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("camera: no frames"));
        }
        MP_THREAD_GIL_EXIT();
        xSemaphoreTake(cam.frame_sem, pdMS_TO_TICKS(50));
        MP_THREAD_GIL_ENTER();
        mp_handle_pending(true);
    }
}

static void frame_release(void) {
    portENTER_CRITICAL(&cam.spin);
    cam.locked = -1;
    portEXIT_CRITICAL(&cam.spin);
}

// ---------------------------------------------------------------------------
// Image processing settings.

static float clampf(float v, float lo, float hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

// Black level of the channel whose gamma curve is being made.
static float gamma_black;

static uint32_t gamma_curve(uint32_t x) {
    // Black level off, then sRGB-like gamma 1/2.2.
    if (x <= gamma_black) {
        return 0;
    }
    float v = (x - gamma_black) / (255.0f - gamma_black);
    uint32_t y = (uint32_t)(255.0f * powf(v, 1.0f / 2.2f) + 0.5f);
    return y > 255 ? 255 : y;
}

static void apply_colour_matrix(void) {
    // White balance gains, then a little more saturation: the sensor's raw
    // colours are washed out.
    const float s = 1.3f;
    const float lr = 0.299f, lg = 0.587f, lb = 0.114f;
    float sat[3][3] = {
        { lr + s * (1 - lr), lg * (1 - s), lb * (1 - s) },
        { lr * (1 - s), lg + s * (1 - lg), lb * (1 - s) },
        { lr * (1 - s), lg * (1 - s), lb + s * (1 - lb) },
    };
    float wb[3] = { cam.wb_r, 1.0f, cam.wb_b };
    esp_isp_ccm_config_t cfg = { .saturation = true };
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            cfg.matrix[r][c] = sat[r][c] * wb[c];
        }
    }
    esp_isp_ccm_configure(cam.isp, &cfg);

    // The sensor's black level goes through the matrix too, so each output
    // channel's gamma curve takes off its own share of it.
    for (int r = 0; r < 3; r++) {
        gamma_black = 0;
        for (int c = 0; c < 3; c++) {
            gamma_black += BLACK_LEVEL * cfg.matrix[r][c];
        }
        gamma_black = clampf(gamma_black, 0, 64);
        isp_gamma_curve_points_t pts;
        if (esp_isp_gamma_fill_curve_points(gamma_curve, &pts) == ESP_OK) {
            esp_isp_gamma_configure(cam.isp, COLOR_COMPONENT_R + r, &pts);
        }
    }
}

// Averages of the output frame over a grid of samples: brightness and the
// red, green and blue of the not-too-dark, not-clipped pixels, all 0..1.
typedef struct {
    float luma, clipped, r, g, b;
} frame_stats_t;

static void measure(const uint8_t *frame, frame_stats_t *st) {
    const uint16_t *px = (const uint16_t *)frame;
    uint32_t n = 0, sum_y = 0, clipped = 0, nwb = 0, sr = 0, sg = 0, sb = 0;
    for (int y = 8; y < CAM_H; y += 16) {
        for (int x = 8; x < CAM_W; x += 16) {
            uint16_t p = px[y * CAM_W + x];
            uint32_t r = (p >> 11) << 3, g = ((p >> 5) & 0x3f) << 2, b = (p & 0x1f) << 3;
            uint32_t l = (r * 77 + g * 150 + b * 29) >> 8;
            sum_y += l;
            n++;
            if (r >= 248 || g >= 252 || b >= 248) {
                clipped++;
            } else if (l > 40) {
                sr += r;
                sg += g;
                sb += b;
                nwb++;
            }
        }
    }
    st->luma = sum_y / (255.0f * n);
    st->clipped = (float)clipped / n;
    st->r = nwb ? sr / (255.0f * nwb) : 0;
    st->g = nwb ? sg / (255.0f * nwb) : 0;
    st->b = nwb ? sb / (255.0f * nwb) : 0;
}

// One step of auto exposure and white balance, from the given frame.
// Returns true if anything changed.
static bool tune(const uint8_t *frame, uint32_t frame_no) {
    cam.tuned_frame = frame_no;
    cam.tuned_at = esp_timer_get_time();
    if (!cam.auto_exposure && !cam.auto_wb) {
        return false;
    }
    frame_stats_t st;
    measure(frame, &st);
    bool changed = false;

    if (cam.auto_exposure) {
        // Compare in linear light; aim lower when much of the frame clips.
        float target = AE_TARGET - (st.clipped > 0.05f ? 0.1f : 0.0f);
        float lin = powf(clampf(st.luma, 0.005f, 1.0f), 2.2f);
        float ratio = powf(target, 2.2f) / lin;
        if (ratio < 0.9f || ratio > 1.1f) {
            ratio = clampf(powf(ratio, 0.7f), 0.25f, 4.0f);
            float total = clampf(cam.exposure * cam.gain * ratio, 1.0f, SC202CS_EXP_MAX * SC202CS_GAIN_MAX);
            uint32_t exp = total > SC202CS_EXP_MAX ? SC202CS_EXP_MAX : (uint32_t)total;
            exp = exp < 1 ? 1 : exp;
            float gain = clampf(total / exp, 1.0f, SC202CS_GAIN_MAX);
            if (exp != cam.exposure) {
                cam.exposure = exp;
                sensor_set_exposure(exp);
                changed = true;
            }
            if (fabsf(gain - cam.gain) > 0.01f) {
                cam.gain = gain;
                sensor_set_gain(gain);
                changed = true;
            }
        }
    }

    if (cam.auto_wb && st.g > 0.05f && st.r > 0.01f && st.b > 0.01f) {
        // Grey world, damped: move the red and blue gains half way.
        float kr = clampf(sqrtf(st.g / st.r), 0.8f, 1.25f);
        float kb = clampf(sqrtf(st.g / st.b), 0.8f, 1.25f);
        if (fabsf(kr - 1) > 0.01f || fabsf(kb - 1) > 0.01f) {
            cam.wb_r = clampf(cam.wb_r * kr, 0.5f, 4.0f);
            cam.wb_b = clampf(cam.wb_b * kb, 0.5f, 4.0f);
            apply_colour_matrix();
            changed = true;
        }
    }
    return changed;
}

// Gets a fresh frame with exposure settled: if nothing was adjusted for a
// while, first run a few adjustment rounds (changes take effect two frames
// later). Release it with frame_release().
static uint8_t *frame_get(void) {
    if (esp_timer_get_time() - cam.tuned_at > 1000000) {
        for (int i = 0; i < 12; i++) {
            uint8_t *f = frame_acquire(cam.tuned_frame + 2);
            uint32_t no = cam.frames;
            bool changed = tune(f, no);
            frame_release();
            if (!changed && i >= 2) {
                break;
            }
        }
    }
    uint8_t *f = frame_acquire(cam.frames);
    if (cam.frames >= cam.tuned_frame + 2) {
        tune(f, cam.frames);
    }
    return f;
}

// ---------------------------------------------------------------------------
// Start and stop.

static void camera_stop(void) {
    if (cam.csi) {
        if (cam.running) {
            esp_cam_ctlr_stop(cam.csi);
        }
        esp_cam_ctlr_disable(cam.csi);
        esp_cam_ctlr_del(cam.csi);
        cam.csi = NULL;
    }
    if (cam.isp) {
        esp_isp_disable(cam.isp);
        esp_isp_del_processor(cam.isp);
        cam.isp = NULL;
    }
    if (cam.xclk) {
        esp_clock_output_stop(cam.xclk);
        cam.xclk = NULL;
    }
    if (cam.ppa) {
        ppa_unregister_client(cam.ppa);
        cam.ppa = NULL;
    }
    if (cam.jpeg) {
        jpeg_del_encoder_engine(cam.jpeg);
        cam.jpeg = NULL;
    }
    heap_caps_free(cam.jpeg_out);
    cam.jpeg_out = NULL;
    heap_caps_free(cam.small);
    cam.small = NULL;
    cam.small_size = 0;
    for (int i = 0; i < CAM_NBUF; i++) {
        heap_caps_free(cam.buf[i]);
        cam.buf[i] = NULL;
    }
    cam.running = false;
    cam.writing = cam.ready = cam.locked = -1;
}

static void check(esp_err_t err, const char *what) {
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s: %s", what, esp_err_to_name(err));
        camera_stop();
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("camera: %s failed (%s)"), what, esp_err_to_name(err));
    }
}

// The CSI DMA shares its interrupt with the display's DMA, which was set up
// on core 0 at boot; a shared interrupt lives on one core, so the CSI
// controller is created there too, by a short-lived task.
typedef struct {
    SemaphoreHandle_t done;
    esp_err_t err;
    const char *what;
} csi_setup_t;

static void csi_setup_task(void *arg) {
    csi_setup_t *job = arg;
    esp_cam_ctlr_csi_config_t csi_cfg = {
        .ctlr_id = 0,
        .h_res = CAM_W,
        .v_res = CAM_H,
        .lane_bit_rate_mbps = CAM_LANE_MBPS,
        // The ISP sits in front of the CSI bridge and already makes RGB565.
        .input_data_color_type = CAM_CTLR_COLOR_RGB565,
        .output_data_color_type = CAM_CTLR_COLOR_RGB565,
        .data_lane_num = 1,
        .queue_items = 1,
        .bk_buffer_dis = 1,
    };
    esp_cam_ctlr_evt_cbs_t cbs = {
        .on_get_new_trans = on_get_new_trans,
        .on_trans_finished = on_trans_finished,
    };
    job->what = "CSI";
    job->err = esp_cam_new_csi_ctlr(&csi_cfg, &cam.csi);
    if (job->err == ESP_OK) {
        job->what = "CSI callbacks";
        job->err = esp_cam_ctlr_register_event_callbacks(cam.csi, &cbs, NULL);
    }
    if (job->err == ESP_OK) {
        job->what = "CSI enable";
        job->err = esp_cam_ctlr_enable(cam.csi);
    }
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

static void camera_start(void) {
    if (cam.running) {
        return;
    }
    sensor_i2c_open();

    // The sensor needs its clock before it answers on I2C: 480 MHz / 20.
    check(esp_clock_output_start(CLKOUT_SIG_SPLL, CAM_XCLK_GPIO, &cam.xclk), "clock");
    check(esp_clock_output_set_divider(cam.xclk, 20), "clock divider");
    mp_hal_delay_ms(10);
    int hi = sensor_read(0x3107), lo = sensor_read(0x3108);
    if (hi < 0 || lo < 0 || ((hi << 8) | lo) != SC202CS_CHIP_ID) {
        camera_stop();
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("camera: SC202CS not found"));
    }
    for (size_t i = 0; i < MP_ARRAY_SIZE(sc202cs_720p_regs); i++) {
        sensor_write(sc202cs_720p_regs[i][0], sc202cs_720p_regs[i][1]);
        if (i == 0) {
            mp_hal_delay_ms(10); // after the software reset
        }
    }

    if (cam.frame_sem == NULL) {
        cam.frame_sem = xSemaphoreCreateBinary();
    }
    for (int i = 0; i < CAM_NBUF; i++) {
        cam.buf[i] = heap_caps_aligned_calloc(CAM_ALIGN, 1, CAM_FB_SIZE, MALLOC_CAP_SPIRAM);
        if (cam.buf[i] == NULL || cam.frame_sem == NULL) {
            camera_stop();
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("camera: no memory for frames"));
        }
    }
    cam.frames = 0;

    csi_setup_t job = { .done = xSemaphoreCreateBinary(), .err = ESP_ERR_NO_MEM, .what = "CSI" };
    if (job.done != NULL) {
        if (xTaskCreatePinnedToCore(csi_setup_task, "cam_setup", 4096, &job, ESP_TASK_PRIO_MIN + 5, NULL, 0) == pdPASS) {
            xSemaphoreTake(job.done, portMAX_DELAY);
        }
        vSemaphoreDelete(job.done);
    }
    check(job.err, job.what);

    esp_isp_processor_cfg_t isp_cfg = {
        .clk_hz = CAM_ISP_CLK_HZ,
        .input_data_source = ISP_INPUT_DATA_SOURCE_CSI,
        .input_data_color_type = ISP_COLOR_RAW8,
        .output_data_color_type = ISP_COLOR_RGB565,
        .h_res = CAM_W,
        .v_res = CAM_H,
        .bayer_order = COLOR_RAW_ELEMENT_ORDER_BGGR,
    };
    check(esp_isp_new_processor(&isp_cfg, &cam.isp), "ISP");
    check(esp_isp_enable(cam.isp), "ISP enable");
    if (cam.wb_r == 0) {
        cam.wb_r = 1.6f;
        cam.wb_b = 1.6f;
        cam.exposure = 600;
        cam.gain = 2.0f;
        cam.auto_exposure = cam.auto_wb = true;
    }
    apply_colour_matrix(); // and the gamma curves
    check(esp_isp_ccm_enable(cam.isp), "colour matrix");
    check(esp_isp_gamma_enable(cam.isp), "gamma");

    check(esp_cam_ctlr_start(cam.csi), "CSI start");
    cam.running = true;
    sensor_set_exposure(cam.exposure);
    sensor_set_gain(cam.gain);
    sensor_write(0x0100, 0x01); // stream on
    cam.tuned_frame = 0;
    cam.tuned_at = 0;
}

static void ppa_start(void) {
    if (cam.ppa == NULL) {
        ppa_client_config_t cfg = { .oper_type = PPA_OPERATION_SRM };
        check(ppa_register_client(&cfg, &cam.ppa), "PPA");
    }
}

// Scale (and rotate, mirror) the camera frame into a picture with the PPA.
// in_w x in_h is the part of the frame used, centred.
static esp_err_t ppa_copy(const uint8_t *frame, uint32_t in_w, uint32_t in_h,
    void *out, size_t out_size, uint32_t out_w, uint32_t out_h, uint32_t off_x, uint32_t off_y,
    float scale_x, float scale_y, ppa_srm_rotation_angle_t rot, bool mirror) {
    ppa_srm_oper_config_t op = {
        .in = {
            .buffer = frame,
            .pic_w = CAM_W,
            .pic_h = CAM_H,
            .block_w = in_w,
            .block_h = in_h,
            .block_offset_x = (CAM_W - in_w) / 2,
            .block_offset_y = (CAM_H - in_h) / 2,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = out,
            .buffer_size = out_size,
            .pic_w = out_w,
            .pic_h = out_h,
            .block_offset_x = off_x,
            .block_offset_y = off_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = rot,
        .scale_x = scale_x,
        .scale_y = scale_y,
        .mirror_x = mirror,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_scale_rotate_mirror(cam.ppa, &op);
}

// ---------------------------------------------------------------------------
// Python API.

// camera.init(): power up the camera. The other functions do it too.
static mp_obj_t camera_init(void) {
    camera_start();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(camera_init_obj, camera_init);

// camera.deinit(): stop the camera and free its memory.
static mp_obj_t camera_deinit(void) {
    if (cam.running && cam.i2c) {
        sensor_write(0x0100, 0x00); // stream off
    }
    camera_stop();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(camera_deinit_obj, camera_deinit);

// Scale factor for `out` pixels from at most `in` pixels, in the PPA's 1/16
// steps, and how many input pixels that uses.
static float fit_scale(uint32_t out, uint32_t in, uint32_t *used) {
    uint32_t k = (out * 16 + in - 1) / in; // round up so the input fits
    float s = k / 16.0f;
    *used = (uint32_t)(out / s);
    if (*used > in) {
        *used = in;
    }
    return s;
}

// camera.frame(width=320, height=240, buf=None) -> RGB565 pixels
// The camera picture scaled to width x height (cropped to fit if the aspect
// ratio differs), as little-endian RGB565 like framebuf.RGB565. Into `buf`
// if given (a writable buffer of width * height * 2 bytes).
static mp_obj_t camera_frame(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_width, ARG_height, ARG_buf };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_width, MP_ARG_INT, {.u_int = 320} },
        { MP_QSTR_height, MP_ARG_INT, {.u_int = 240} },
        { MP_QSTR_buf, MP_ARG_OBJ, {.u_obj = mp_const_none} },
    };
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);
    mp_int_t w = args[ARG_width].u_int, h = args[ARG_height].u_int;
    if (w < 16 || w > CAM_W || h < 16 || h > CAM_H) {
        mp_raise_ValueError(MP_ERROR_TEXT("size must be 16x16 .. 1280x720"));
    }
    size_t len = w * h * 2;
    mp_obj_t result = args[ARG_buf].u_obj;
    mp_buffer_info_t bi = { 0 };
    if (result != mp_const_none) {
        mp_get_buffer_raise(result, &bi, MP_BUFFER_WRITE);
        if (bi.len < len) {
            mp_raise_ValueError(MP_ERROR_TEXT("buffer too small"));
        }
    }

    camera_start();
    ppa_start();
    if (cam.small_size < ALIGN_UP(len)) {
        heap_caps_free(cam.small);
        cam.small_size = ALIGN_UP(len);
        cam.small = heap_caps_aligned_calloc(CAM_ALIGN, 1, cam.small_size, MALLOC_CAP_SPIRAM);
        if (cam.small == NULL) {
            cam.small_size = 0;
            mp_raise_type(&mp_type_MemoryError);
        }
    }
    uint32_t in_w, in_h;
    float sx = fit_scale(w, CAM_W, &in_w), sy = fit_scale(h, CAM_H, &in_h);
    uint8_t *f = frame_get();
    esp_err_t err = ppa_copy(f, in_w, in_h, cam.small, cam.small_size, w, h, 0, 0, sx, sy,
        PPA_SRM_ROTATION_ANGLE_0, false);
    frame_release();
    if (err != ESP_OK) {
        mp_raise_OSError(MP_EIO);
    }
    esp_cache_msync(cam.small, cam.small_size, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    if (result == mp_const_none) {
        return mp_obj_new_bytearray(len, cam.small);
    }
    memcpy(bi.buf, cam.small, len);
    return result;
}
static MP_DEFINE_CONST_FUN_OBJ_KW(camera_frame_obj, 0, camera_frame);

static uint32_t jpeg_encode(int quality) {
    if (quality < 1 || quality > 100) {
        mp_raise_ValueError(MP_ERROR_TEXT("quality must be 1..100"));
    }
    camera_start();
    if (cam.jpeg == NULL) {
        jpeg_encode_engine_cfg_t cfg = { .timeout_ms = 1000 };
        check(jpeg_new_encoder_engine(&cfg, &cam.jpeg), "JPEG");
    }
    if (cam.jpeg_out == NULL) {
        jpeg_encode_memory_alloc_cfg_t mem = { .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER };
        cam.jpeg_out = jpeg_alloc_encoder_mem(CAM_JPEG_OUT_SIZE, &mem, &cam.jpeg_out_size);
        if (cam.jpeg_out == NULL) {
            mp_raise_type(&mp_type_MemoryError);
        }
    }
    jpeg_encode_cfg_t enc = {
        .width = CAM_W,
        .height = CAM_H,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV420,
        .image_quality = quality,
    };
    uint8_t *f = frame_get();
    uint32_t size = 0;
    MP_THREAD_GIL_EXIT();
    esp_err_t err = jpeg_encoder_process(cam.jpeg, &enc, f, CAM_FB_SIZE, cam.jpeg_out, cam.jpeg_out_size, &size);
    MP_THREAD_GIL_ENTER();
    frame_release();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "JPEG: %s", esp_err_to_name(err));
        mp_raise_OSError(MP_EIO);
    }
    return size;
}

// camera.jpeg(quality=80) -> bytes of a 1280x720 JPEG picture
static mp_obj_t camera_jpeg(size_t n_args, const mp_obj_t *args) {
    uint32_t size = jpeg_encode(n_args > 0 ? mp_obj_get_int(args[0]) : 80);
    return mp_obj_new_bytes(cam.jpeg_out, size);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(camera_jpeg_obj, 0, 1, camera_jpeg);

// camera.save(path, quality=80): take a picture into a JPEG file.
// Returns its size in bytes.
static mp_obj_t camera_save(size_t n_args, const mp_obj_t *args) {
    uint32_t size = jpeg_encode(n_args > 1 ? mp_obj_get_int(args[1]) : 80);
    mp_obj_t open_args[2] = { args[0], MP_OBJ_NEW_QSTR(MP_QSTR_wb) };
    mp_obj_t file = mp_call_function_n_kw(MP_OBJ_FROM_PTR(&mp_builtin_open_obj), 2, 0, open_args);
    int errcode = 0;
    mp_uint_t done = mp_stream_rw(file, cam.jpeg_out, size, &errcode, MP_STREAM_RW_WRITE);
    mp_stream_close(file);
    if (errcode != 0 || done != size) {
        mp_raise_OSError(errcode ? errcode : MP_ENOSPC);
    }
    return mp_obj_new_int_from_uint(size);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(camera_save_obj, 1, 2, camera_save);

// camera.preview(mirror=False): show the camera full screen until a key
// is pressed (that key is consumed) or Ctrl-C. Follows the terminal's
// rotation; in portrait the picture is scaled to the screen width.
static mp_obj_t camera_preview(size_t n_args, const mp_obj_t *args) {
    bool mirror = n_args > 0 && mp_obj_is_true(args[0]);
    uint16_t *fb = tab5_term_framebuffer();
    if (fb == NULL) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("no display"));
    }
    camera_start();
    ppa_start();

    const size_t fb_size = TAB5_LCD_H_RES * TAB5_LCD_V_RES * 2;
    int rotation = tab5_term_get_rotation();
    static const ppa_srm_rotation_angle_t angle[4] = {
        PPA_SRM_ROTATION_ANGLE_0, PPA_SRM_ROTATION_ANGLE_270,
        PPA_SRM_ROTATION_ANGLE_180, PPA_SRM_ROTATION_ANGLE_90,
    };
    // Landscape: the 1280x720 picture fills the 720x1280 panel turned.
    // Portrait: scaled by 9/16 to 720x405, centred.
    float scale = (rotation & 1) ? 1.0f : 0.5625f;
    uint32_t off_y = (rotation & 1) ? 0 : (TAB5_LCD_V_RES - 405) / 2;

    tab5_term_pause(true);
    memset(fb, 0, fb_size);
    esp_cache_msync(fb, fb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0) {
        uint32_t last = 0;
        for (;;) {
            uint8_t *f = frame_acquire(last);
            last = cam.frames;
            esp_err_t err = ppa_copy(f, CAM_W, CAM_H, fb, fb_size, TAB5_LCD_H_RES, TAB5_LCD_V_RES,
                0, off_y, scale, scale, angle[rotation], mirror);
            if (err == ESP_OK && last >= cam.tuned_frame + 3) {
                tune(f, last);
            }
            frame_release();
            if (err != ESP_OK) {
                mp_raise_OSError(MP_EIO);
            }
            if (ringbuf_peek(&stdin_ringbuf) >= 0) {
                ringbuf_get(&stdin_ringbuf);
                break;
            }
            // Ctrl-C; the next frame is often ready at once, so frame_acquire()
            // doesn't get to check.
            mp_handle_pending(true);
        }
        nlr_pop();
    } else {
        frame_release();
        tab5_term_pause(false);
        nlr_jump(nlr.ret_val);
    }
    tab5_term_pause(false);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(camera_preview_obj, 0, 1, camera_preview);

// camera.exposure([lines]): get, or set and turn auto exposure off.
// One line is about 27 us; 1244 lines (33 ms) is the most at 30 fps.
static mp_obj_t camera_exposure(size_t n_args, const mp_obj_t *args) {
    camera_start();
    if (n_args == 0) {
        return MP_OBJ_NEW_SMALL_INT(cam.exposure);
    }
    mp_int_t v = mp_obj_get_int(args[0]);
    cam.exposure = v < 1 ? 1 : v > SC202CS_EXP_MAX ? SC202CS_EXP_MAX : v;
    cam.auto_exposure = false;
    sensor_set_exposure(cam.exposure);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(camera_exposure_obj, 0, 1, camera_exposure);

// camera.gain([x]): get, or set (1.0 .. 32.0) and turn auto exposure off.
static mp_obj_t camera_gain(size_t n_args, const mp_obj_t *args) {
    camera_start();
    if (n_args == 0) {
        return mp_obj_new_float(cam.gain);
    }
    cam.gain = clampf(mp_obj_get_float(args[0]), 1.0f, SC202CS_GAIN_MAX);
    cam.auto_exposure = false;
    sensor_set_gain(cam.gain);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(camera_gain_obj, 0, 1, camera_gain);

// camera.white_balance([(red, blue)]): get, or set the red and blue gains
// and turn auto white balance off.
static mp_obj_t camera_white_balance(size_t n_args, const mp_obj_t *args) {
    camera_start();
    if (n_args == 0) {
        mp_obj_t t[2] = { mp_obj_new_float(cam.wb_r), mp_obj_new_float(cam.wb_b) };
        return mp_obj_new_tuple(2, t);
    }
    mp_obj_t *rb;
    mp_obj_get_array_fixed_n(args[0], 2, &rb);
    cam.wb_r = clampf(mp_obj_get_float(rb[0]), 0.25f, 4.0f);
    cam.wb_b = clampf(mp_obj_get_float(rb[1]), 0.25f, 4.0f);
    cam.auto_wb = false;
    apply_colour_matrix();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(camera_white_balance_obj, 0, 1, camera_white_balance);

// camera.auto(exposure=True, white_balance=True): turn the automatic
// adjustments on or off. Returns the settings as (exposure, white_balance).
static mp_obj_t camera_auto(size_t n_args, const mp_obj_t *pos_args, mp_map_t *kw_args) {
    enum { ARG_exposure, ARG_white_balance };
    static const mp_arg_t allowed_args[] = {
        { MP_QSTR_exposure, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
        { MP_QSTR_white_balance, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL} },
    };
    mp_arg_val_t args[MP_ARRAY_SIZE(allowed_args)];
    mp_arg_parse_all(n_args, pos_args, kw_args, MP_ARRAY_SIZE(allowed_args), allowed_args, args);
    camera_start();
    if (args[ARG_exposure].u_obj != MP_OBJ_NULL) {
        cam.auto_exposure = mp_obj_is_true(args[ARG_exposure].u_obj);
    }
    if (args[ARG_white_balance].u_obj != MP_OBJ_NULL) {
        cam.auto_wb = mp_obj_is_true(args[ARG_white_balance].u_obj);
    }
    cam.tuned_at = 0; // settle again before the next picture
    mp_obj_t t[2] = { mp_obj_new_bool(cam.auto_exposure), mp_obj_new_bool(cam.auto_wb) };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(camera_auto_obj, 0, camera_auto);

// camera.frames() -> number of frames received since init()
static mp_obj_t camera_frames(void) {
    return mp_obj_new_int_from_uint(cam.frames);
}
static MP_DEFINE_CONST_FUN_OBJ_0(camera_frames_obj, camera_frames);

static const mp_rom_map_elem_t camera_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_camera) },
    { MP_ROM_QSTR(MP_QSTR_init), MP_ROM_PTR(&camera_init_obj) },
    { MP_ROM_QSTR(MP_QSTR_deinit), MP_ROM_PTR(&camera_deinit_obj) },
    { MP_ROM_QSTR(MP_QSTR_frame), MP_ROM_PTR(&camera_frame_obj) },
    { MP_ROM_QSTR(MP_QSTR_jpeg), MP_ROM_PTR(&camera_jpeg_obj) },
    { MP_ROM_QSTR(MP_QSTR_save), MP_ROM_PTR(&camera_save_obj) },
    { MP_ROM_QSTR(MP_QSTR_preview), MP_ROM_PTR(&camera_preview_obj) },
    { MP_ROM_QSTR(MP_QSTR_exposure), MP_ROM_PTR(&camera_exposure_obj) },
    { MP_ROM_QSTR(MP_QSTR_gain), MP_ROM_PTR(&camera_gain_obj) },
    { MP_ROM_QSTR(MP_QSTR_white_balance), MP_ROM_PTR(&camera_white_balance_obj) },
    { MP_ROM_QSTR(MP_QSTR_auto), MP_ROM_PTR(&camera_auto_obj) },
    { MP_ROM_QSTR(MP_QSTR_frames), MP_ROM_PTR(&camera_frames_obj) },
    { MP_ROM_QSTR(MP_QSTR_WIDTH), MP_ROM_INT(CAM_W) },
    { MP_ROM_QSTR(MP_QSTR_HEIGHT), MP_ROM_INT(CAM_H) },
};
static MP_DEFINE_CONST_DICT(camera_module_globals, camera_module_globals_table);

// Reached as tab5.camera (see modtab5.c).
const mp_obj_module_t tab5_camera_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&camera_module_globals,
};

#endif // MICROPY_HW_TAB5_TERM
