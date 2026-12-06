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

// On-screen terminal for the M5Stack Tab5.
//
// REPL output is parsed (a VT100 subset: the cursor movement and erase
// sequences that MicroPython's readline emits, plus SGR colours) into a grid of
// character cells. Writers only touch the grid, which is cheap; a low priority
// task compares the grid against what is on screen and redraws the cells that
// changed straight into the DPI frame buffer, then writes the cache back so the
// DSI DMA sees it. Scrolling therefore costs one memmove of the grid, and a burst
// of output is drawn at most once per frame.

#include <string.h>
#include "tab5_board.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_task.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "tab5_font.h"

#ifndef MICROPY_HW_TAB5_TERM_ROTATION
#define MICROPY_HW_TAB5_TERM_ROTATION (3)
#endif

// Anti-aliased glyphs from tab5_font.h (see make_font.py).
#define CELL_W          (FONT_W)
#define CELL_H          (FONT_H)
#define CELLS_PORTRAIT  ((TAB5_LCD_H_RES / CELL_W) * (TAB5_LCD_V_RES / CELL_H))
#define CELLS_LANDSCAPE ((TAB5_LCD_V_RES / CELL_W) * (TAB5_LCD_H_RES / CELL_H))
#define CELLS_MAX       (CELLS_PORTRAIT > CELLS_LANDSCAPE ? CELLS_PORTRAIT : CELLS_LANDSCAPE)

#define FRAME_MS        (20)
#define BLINK_MS        (500)

#define DEFAULT_FG      (7)
#define DEFAULT_BG      (0)
#define ATTR(fg, bg)    ((uint8_t)(((bg) << 4) | (fg)))
#define CELL(ch, attr)  ((uint16_t)(((attr) << 8) | (ch)))
#define CH_BOLD         (0x80)   // set in a cell's character byte for bold
#define CELL_DIRTY      (0xffff) // never a valid cell, forces a redraw

#define CSI_MAX_PARAMS  (4)

static const char *TAG = "tab5_term";

// xterm's 16 colour palette, RGB565.
static const uint16_t palette[16] = {
    0x0000, 0xc000, 0x0600, 0xc600, 0x0018, 0xc018, 0x0618, 0xc618,
    0x7bef, 0xf800, 0x07e0, 0xffe0, 0x001f, 0xf81f, 0x07ff, 0xffff,
};

typedef enum {
    ST_NORMAL,
    ST_ESC,
    ST_CSI,
} parse_state_t;

static struct {
    SemaphoreHandle_t lock;
    uint16_t *fb;
    bool enabled;
    int rotation;
    int cols, rows;
    // Text grid, rows * cols cells of (attr << 8 | bold << 7 | char).
    uint16_t *cells;
    // What is currently on screen, and a snapshot taken by the render task.
    uint16_t *shown;
    uint16_t *snap;
    int cx, cy;          // cursor; cx == cols means a wrap is pending
    int saved_cx, saved_cy;
    uint8_t fg, bg;
    bool bold, reverse;
    bool cursor_visible;
    parse_state_t state;
    int params[CSI_MAX_PARAMS];
    int nparams;
    bool csi_private;
    uint32_t generation; // bumped by every change to the grid
} term;

// ---------------------------------------------------------------------------
// Grid operations; the caller holds term.lock.

static uint8_t cur_attr(void) {
    uint8_t fg = term.fg, bg = term.bg;
    if (term.reverse) {
        uint8_t t = fg;
        fg = bg;
        bg = t;
    }
    return ATTR(fg, bg);
}

static void fill_cells(int from, int to) {
    // Erased cells take the current background colour, as on a VT100.
    uint16_t blank = CELL(' ', ATTR(DEFAULT_FG, term.reverse ? term.fg : term.bg));
    for (int i = from; i < to; i++) {
        term.cells[i] = blank;
    }
}

static void scroll_up(void) {
    int n = term.cols * (term.rows - 1);
    memmove(term.cells, term.cells + term.cols, n * sizeof(uint16_t));
    fill_cells(n, n + term.cols);
}

static void line_feed(void) {
    if (++term.cy >= term.rows) {
        term.cy = term.rows - 1;
        scroll_up();
    }
}

static void put_char(uint8_t c) {
    if (term.cx >= term.cols) {
        term.cx = 0;
        line_feed();
    }
    term.cells[term.cy * term.cols + term.cx] = CELL(c | (term.bold ? CH_BOLD : 0), cur_attr());
    term.cx++;
}

static void clamp_cursor(void) {
    if (term.cx >= term.cols) {
        term.cx = term.cols - 1;
    }
    if (term.cx < 0) {
        term.cx = 0;
    }
    if (term.cy >= term.rows) {
        term.cy = term.rows - 1;
    }
    if (term.cy < 0) {
        term.cy = 0;
    }
}

static void reset_state(void) {
    term.cx = term.cy = 0;
    term.saved_cx = term.saved_cy = 0;
    term.fg = DEFAULT_FG;
    term.bg = DEFAULT_BG;
    term.bold = term.reverse = false;
    term.state = ST_NORMAL;
    fill_cells(0, term.cols * term.rows);
}

static void set_geometry(int rotation) {
    term.rotation = rotation & 3;
    int w = (term.rotation & 1) ? TAB5_LCD_V_RES : TAB5_LCD_H_RES;
    int h = (term.rotation & 1) ? TAB5_LCD_H_RES : TAB5_LCD_V_RES;
    term.cols = w / CELL_W;
    term.rows = h / CELL_H;
    reset_state();
}

static void sgr(void) {
    if (term.nparams == 0) {
        term.params[0] = 0;
        term.nparams = 1;
    }
    for (int i = 0; i < term.nparams; i++) {
        int p = term.params[i];
        if (p == 0) {
            term.fg = DEFAULT_FG;
            term.bg = DEFAULT_BG;
            term.bold = term.reverse = false;
        } else if (p == 1) {
            term.bold = true;
        } else if (p == 22) {
            term.bold = false;
        } else if (p == 7) {
            term.reverse = true;
        } else if (p == 27) {
            term.reverse = false;
        } else if (p >= 30 && p <= 37) {
            term.fg = p - 30;
        } else if (p == 39) {
            term.fg = DEFAULT_FG;
        } else if (p >= 40 && p <= 47) {
            term.bg = p - 40;
        } else if (p == 49) {
            term.bg = DEFAULT_BG;
        } else if (p >= 90 && p <= 97) {
            term.fg = p - 90 + 8;
        } else if (p >= 100 && p <= 107) {
            term.bg = p - 100 + 8;
        }
    }
}

static void csi_dispatch(uint8_t c) {
    int p0 = term.nparams > 0 ? term.params[0] : 0;
    int p1 = term.nparams > 1 ? term.params[1] : 0;
    int n = p0 > 0 ? p0 : 1;
    int cur = term.cy * term.cols + (term.cx < term.cols ? term.cx : term.cols - 1);
    if (term.csi_private) {
        // DEC private modes; only cursor visibility is honoured.
        if (p0 == 25 && (c == 'h' || c == 'l')) {
            term.cursor_visible = c == 'h';
        }
        return;
    }
    switch (c) {
        case 'A':
            term.cy -= n;
            clamp_cursor();
            break;
        case 'B':
            term.cy += n;
            clamp_cursor();
            break;
        case 'C':
            clamp_cursor();
            term.cx += n;
            clamp_cursor();
            break;
        case 'D':
            clamp_cursor();
            term.cx -= n;
            clamp_cursor();
            break;
        case 'G':
            term.cx = n - 1;
            clamp_cursor();
            break;
        case 'H':
        case 'f':
            term.cy = (p0 > 0 ? p0 : 1) - 1;
            term.cx = (p1 > 0 ? p1 : 1) - 1;
            clamp_cursor();
            break;
        case 'J':
            if (p0 == 0) {
                fill_cells(cur, term.cols * term.rows);
            } else if (p0 == 1) {
                fill_cells(0, cur + 1);
            } else {
                fill_cells(0, term.cols * term.rows);
            }
            break;
        case 'K': {
            int line = term.cy * term.cols;
            if (p0 == 0) {
                fill_cells(cur, line + term.cols);
            } else if (p0 == 1) {
                fill_cells(line, cur + 1);
            } else {
                fill_cells(line, line + term.cols);
            }
            break;
        }
        case 'm':
            sgr();
            break;
        case 's':
            term.saved_cx = term.cx;
            term.saved_cy = term.cy;
            break;
        case 'u':
            term.cx = term.saved_cx;
            term.cy = term.saved_cy;
            break;
        default:
            break;
    }
}

static void feed(uint8_t c) {
    switch (term.state) {
        case ST_NORMAL:
            if (c >= 0x20 && c < 0x7f) {
                put_char(c);
            } else if (c == '\r') {
                term.cx = 0;
            } else if (c == '\n') {
                line_feed();
            } else if (c == '\b') {
                if (term.cx >= term.cols) {
                    term.cx = term.cols - 1;
                }
                if (term.cx > 0) {
                    term.cx--;
                }
            } else if (c == '\t') {
                term.cx = (term.cx / 8 + 1) * 8;
                if (term.cx >= term.cols) {
                    term.cx = term.cols - 1;
                }
            } else if (c == 0x1b) {
                term.state = ST_ESC;
            } else if (c >= 0xc0) {
                // Start of a multi-byte UTF-8 sequence: the font has ASCII only.
                put_char('?');
            }
            // Other control characters and UTF-8 continuation bytes are dropped.
            break;
        case ST_ESC:
            term.state = ST_NORMAL;
            if (c == '[') {
                term.state = ST_CSI;
                term.nparams = 0;
                term.params[0] = 0;
                term.csi_private = false;
            } else if (c == '7') {
                term.saved_cx = term.cx;
                term.saved_cy = term.cy;
            } else if (c == '8') {
                term.cx = term.saved_cx;
                term.cy = term.saved_cy;
            } else if (c == 'c') {
                reset_state();
            }
            break;
        case ST_CSI:
            if (c >= '0' && c <= '9') {
                if (term.nparams == 0) {
                    term.nparams = 1;
                }
                int *p = &term.params[term.nparams - 1];
                if (*p < 10000) {
                    *p = *p * 10 + (c - '0');
                }
            } else if (c == ';') {
                if (term.nparams == 0) {
                    term.nparams = 1;
                }
                if (term.nparams < CSI_MAX_PARAMS) {
                    term.params[term.nparams++] = 0;
                }
            } else if (c == '?') {
                term.csi_private = true;
            } else if (c >= 0x40 && c <= 0x7e) {
                csi_dispatch(c);
                term.state = ST_NORMAL;
            } else if (c < 0x20 || c > 0x7e) {
                // Malformed sequence.
                term.state = ST_NORMAL;
            }
            break;
    }
}

// ---------------------------------------------------------------------------
// Rendering, done by the render task only.

static void draw_cell(int col, int row, uint16_t cell, intptr_t *lo, intptr_t *hi) {
    // Frame buffer index of logical pixel (x, y) is base + x * dx + y * dy.
    const int W = TAB5_LCD_H_RES, H = TAB5_LCD_V_RES;
    intptr_t base, dx, dy;
    switch (term.rotation) {
        case 0:
            base = 0;
            dx = 1;
            dy = W;
            break;
        case 1:
            base = W - 1;
            dx = W;
            dy = -1;
            break;
        case 2:
            base = (intptr_t)(H - 1) * W + (W - 1);
            dx = -1;
            dy = -W;
            break;
        default:
            base = (intptr_t)(H - 1) * W;
            dx = -W;
            dy = 1;
            break;
    }
    bool bold = cell & CH_BOLD;
    uint8_t ch = cell & 0x7f;
    uint8_t attr = cell >> 8;
    if (ch < FONT_FIRST || ch > FONT_LAST) {
        ch = '?';
    }
    const uint8_t *glyph = (bold ? font_bold : font_regular)[ch - FONT_FIRST];

    // Blend the foreground over the background for each of the 16 coverage
    // levels, per RGB565 channel.
    uint16_t fg = palette[attr & 0x0f];
    uint16_t bg = palette[attr >> 4];
    uint16_t lut[16];
    int fr = fg >> 11, fgn = (fg >> 5) & 0x3f, fb_ = fg & 0x1f;
    int br = bg >> 11, bgn = (bg >> 5) & 0x3f, bb = bg & 0x1f;
    for (int a = 0; a < 16; a++) {
        int r = br + (fr - br) * a / 15;
        int g = bgn + (fgn - bgn) * a / 15;
        int b = bb + (fb_ - bb) * a / 15;
        lut[a] = (uint16_t)((r << 11) | (g << 5) | b);
    }

    int x0 = col * CELL_W;
    int y0 = row * CELL_H;
    uint16_t *fb = term.fb;
    for (int y = 0; y < CELL_H; y++) {
        const uint8_t *src = glyph + y * FONT_STRIDE;
        intptr_t idx = base + (intptr_t)x0 * dx + (intptr_t)(y0 + y) * dy;
        for (int x = 0; x < CELL_W; x++, idx += dx) {
            uint8_t b = src[x >> 1];
            fb[idx] = lut[(x & 1) ? (b & 0x0f) : (b >> 4)];
        }
    }

    // Track the touched span of the frame buffer for the cache write-back.
    intptr_t c[4] = {
        base + (intptr_t)x0 * dx + (intptr_t)y0 * dy,
        base + (intptr_t)(x0 + CELL_W - 1) * dx + (intptr_t)y0 * dy,
        base + (intptr_t)x0 * dx + (intptr_t)(y0 + CELL_H - 1) * dy,
        base + (intptr_t)(x0 + CELL_W - 1) * dx + (intptr_t)(y0 + CELL_H - 1) * dy,
    };
    for (int i = 0; i < 4; i++) {
        if (c[i] < *lo) {
            *lo = c[i];
        }
        if (c[i] > *hi) {
            *hi = c[i];
        }
    }
}

static void render_task(void *arg) {
    uint32_t drawn_generation = 0;
    int drawn_rotation = -1;
    bool blink_on = true;
    TickType_t last_blink = xTaskGetTickCount();

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(FRAME_MS));

        TickType_t now = xTaskGetTickCount();
        bool blink_changed = false;
        if (now - last_blink >= pdMS_TO_TICKS(BLINK_MS)) {
            last_blink = now;
            blink_on = !blink_on;
            blink_changed = true;
        }

        xSemaphoreTake(term.lock, portMAX_DELAY);
        if (!term.enabled || (term.generation == drawn_generation && !blink_changed)) {
            xSemaphoreGive(term.lock);
            continue;
        }
        if (term.generation != drawn_generation) {
            // Keep the cursor steady while output is arriving.
            blink_on = true;
            last_blink = now;
        }
        drawn_generation = term.generation;
        int n = term.cols * term.rows;
        int cols = term.cols;
        memcpy(term.snap, term.cells, n * sizeof(uint16_t));
        int cursor = -1;
        if (term.cursor_visible && blink_on) {
            int cx = term.cx < term.cols ? term.cx : term.cols - 1;
            cursor = term.cy * term.cols + cx;
        }
        if (term.rotation != drawn_rotation) {
            drawn_rotation = term.rotation;
            memset(term.fb, 0, TAB5_LCD_H_RES * TAB5_LCD_V_RES * sizeof(uint16_t));
            for (int i = 0; i < CELLS_MAX; i++) {
                term.shown[i] = CELL_DIRTY;
            }
            esp_cache_msync(term.fb, TAB5_LCD_H_RES * TAB5_LCD_V_RES * sizeof(uint16_t),
                ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        }
        xSemaphoreGive(term.lock);

        // The cursor is drawn as the cell with its colours swapped.
        if (cursor >= 0) {
            uint16_t c = term.snap[cursor];
            uint8_t a = c >> 8;
            term.snap[cursor] = CELL(c & 0xff, (uint8_t)((a << 4) | (a >> 4)));
        }

        intptr_t lo = INTPTR_MAX, hi = -1;
        for (int i = 0; i < n; i++) {
            if (term.snap[i] != term.shown[i]) {
                draw_cell(i % cols, i / cols, term.snap[i], &lo, &hi);
                term.shown[i] = term.snap[i];
            }
        }
        if (hi >= lo) {
            esp_cache_msync(term.fb + lo, (hi - lo + 1) * sizeof(uint16_t),
                ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        }
    }
}

// ---------------------------------------------------------------------------
// Public API.

esp_err_t tab5_term_init(uint16_t *fb) {
    term.cells = heap_caps_malloc(CELLS_MAX * sizeof(uint16_t), MALLOC_CAP_8BIT);
    term.shown = heap_caps_malloc(CELLS_MAX * sizeof(uint16_t), MALLOC_CAP_8BIT);
    term.snap = heap_caps_malloc(CELLS_MAX * sizeof(uint16_t), MALLOC_CAP_8BIT);
    term.lock = xSemaphoreCreateMutex();
    if (!term.cells || !term.shown || !term.snap || !term.lock) {
        ESP_LOGE(TAG, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    term.fb = fb;
    term.cursor_visible = true;
    set_geometry(MICROPY_HW_TAB5_TERM_ROTATION);
    term.generation = 1;
    term.enabled = true;
    // Below the MicroPython task's priority would starve the display while
    // Python runs a busy loop, so run just above it; it sleeps between frames.
    if (xTaskCreate(render_task, "tab5_term", 3072, NULL, ESP_TASK_PRIO_MIN + 2, NULL) != pdPASS) {
        term.enabled = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void tab5_term_tx_strn(const char *str, size_t len) {
    if (term.lock == NULL || !term.enabled) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    for (size_t i = 0; i < len; i++) {
        feed((uint8_t)str[i]);
    }
    term.generation++;
    xSemaphoreGive(term.lock);
}

void tab5_term_clear(void) {
    if (term.lock == NULL) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    reset_state();
    term.generation++;
    xSemaphoreGive(term.lock);
}

void tab5_term_set_enabled(bool enabled) {
    if (term.lock == NULL) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    term.enabled = enabled;
    term.generation++;
    xSemaphoreGive(term.lock);
}

void tab5_term_set_rotation(int rotation) {
    if (term.lock == NULL) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    set_geometry(rotation);
    term.generation++;
    xSemaphoreGive(term.lock);
}

int tab5_term_get_rotation(void) {
    return term.rotation;
}

void tab5_term_get_size(int *cols, int *rows) {
    *cols = term.cols;
    *rows = term.rows;
}
