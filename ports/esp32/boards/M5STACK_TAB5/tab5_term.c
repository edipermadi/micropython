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
// sequences that MicroPython's readline emits, SGR colours and attributes,
// UTF-8 and the DEC line drawing character set) into a grid of character
// cells. Writers only touch the grid, which is cheap; a low priority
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
// Underline: two pixel rows, starting two below the baseline.
#define UNDERLINE_H     (2)
#define UNDERLINE_Y     (FONT_BASELINE + 2 + UNDERLINE_H <= CELL_H ? FONT_BASELINE + 2 : CELL_H - UNDERLINE_H)
#define CELLS_PORTRAIT  ((TAB5_LCD_H_RES / CELL_W) * (TAB5_LCD_V_RES / CELL_H))
#define CELLS_LANDSCAPE ((TAB5_LCD_V_RES / CELL_W) * (TAB5_LCD_H_RES / CELL_H))
#define CELLS_MAX       (CELLS_PORTRAIT > CELLS_LANDSCAPE ? CELLS_PORTRAIT : CELLS_LANDSCAPE)

#define FRAME_MS        (20)
#define BLINK_MS        (500)
#define BLANK_S_DEFAULT (300) // switch the screen off after 5 idle minutes
#define STATUS_MAX      (128)   // status bar cells, more than the widest row
#define STATUS_FG       (15)    // bright white
#define STATUS_BG       (17)    // dark blue from the colour cube

#define DEFAULT_FG      (7)
#define DEFAULT_BG      (0)

// A cell is 32 bits: glyph index (bits 0-8), bold (9), italic (10),
// underline (11), dim (12), foreground colour index (16-23), background colour
// index (24-31). Glyph indices 0..94 are ASCII from the space, in the face
// picked by bold/italic; the extra glyphs of tab5_font.h follow.
typedef uint32_t cell_t;
#define CELL_GLYPH(c)   ((c) & 0x1ff)
#define CELL_BOLD       (1u << 9)
#define CELL_ITALIC     (1u << 10)
#define CELL_UNDERLINE  (1u << 11)
#define CELL_DIM        (1u << 12)
#define CELL_FG(c)      (((c) >> 16) & 0xff)
#define CELL_BG(c)      (((c) >> 24) & 0xff)
#define CELL_COLOURS(fg, bg) (((cell_t)(fg) << 16) | ((cell_t)(bg) << 24))
#define CELL_DIRTY      (0xffffffffu) // never a valid cell (bits 13-15 set)

#define GLYPH_SPACE     (0)
#define GLYPH_UNKNOWN   ('?' - FONT_ASCII_FIRST)

// DEC special graphics (selected with ESC ( 0), characters 0x5f..0x7e.
static const uint16_t dec_graphics[32] = {
    0x00a0, // _ blank
    0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0, 0x00b1, // ` a b c d e f g
    0x2424, 0x240b, 0x2518, 0x2510, 0x250c, 0x2514, 0x253c, 0x23ba, // h i j k l m n o
    0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c, 0x2524, 0x2534, 0x252c, // p q r s t u v w
    0x2502, 0x2264, 0x2265, 0x03c0, 0x2260, 0x00a3, 0x00b7,         // x y z { | } ~
};

// Enough for several SGR attributes in one sequence, eg 1;4;38;2;r;g;b;48;5;n.
#define CSI_MAX_PARAMS  (16)

static const char *TAG = "tab5_term";

// xterm's 256 colour palette, RGB565: the 16 basic colours here, the 6x6x6
// colour cube and the grey ramp filled in by init_palette().
static uint16_t palette[256] = {
    0x0000, 0xc000, 0x0600, 0xc600, 0x0018, 0xc018, 0x0618, 0xc618,
    0x7bef, 0xf800, 0x07e0, 0xffe0, 0x001f, 0xf81f, 0x07ff, 0xffff,
};

// Intensity of the six levels of each axis of xterm's colour cube.
static const uint8_t cube_level[6] = { 0, 95, 135, 175, 215, 255 };

static uint16_t rgb565(int r, int g, int b) {
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static void init_palette(void) {
    for (int i = 0; i < 216; i++) {
        palette[16 + i] = rgb565(cube_level[i / 36], cube_level[(i / 6) % 6], cube_level[i % 6]);
    }
    for (int i = 0; i < 24; i++) {
        int v = 8 + 10 * i;
        palette[232 + i] = rgb565(v, v, v);
    }
}

// Nearest palette entry to a 24-bit colour, for ESC[38;2;r;g;bm: the closer of
// the best colour cube entry and the best grey.
static uint8_t nearest_colour(int r, int g, int b) {
    int idx[3], rgb[3] = { r, g, b };
    for (int k = 0; k < 3; k++) {
        int v = rgb[k];
        idx[k] = v < 48 ? 0 : v < 115 ? 1 : (v - 35) / 40;
    }
    int cr = cube_level[idx[0]], cg = cube_level[idx[1]], cb = cube_level[idx[2]];
    int cube_err = (cr - r) * (cr - r) + (cg - g) * (cg - g) + (cb - b) * (cb - b);
    int avg = (r + g + b) / 3;
    int gi = avg > 238 ? 23 : (avg < 8 ? 0 : (avg - 3) / 10);
    int gv = 8 + 10 * gi;
    int grey_err = (gv - r) * (gv - r) + (gv - g) * (gv - g) + (gv - b) * (gv - b);
    if (grey_err < cube_err) {
        return 232 + gi;
    }
    return 16 + 36 * idx[0] + 6 * idx[1] + idx[2];
}

typedef enum {
    ST_NORMAL,
    ST_ESC,
    ST_CSI,
    ST_CHARSET, // after ESC ( or ESC )
} parse_state_t;

static struct {
    SemaphoreHandle_t lock;
    SemaphoreHandle_t draw_lock; // held by the render task while it draws
    uint16_t *fb;
    bool enabled;
    bool paused;       // someone else (the camera preview) owns the screen
    bool force_redraw; // repaint everything on the next frame
    bool blanked;      // idle: backlight off and frame buffer black
    bool wake;         // a key was pressed: count as activity
    uint32_t blank_s;  // idle seconds before blanking, 0 for never
    bool status_shown;    // the status bar covers the top row
    TickType_t status_until;
    cell_t status[STATUS_MAX];
    int rotation;
    int cols, rows;
    // Text grid, rows * cols cells (see cell_t).
    cell_t *cells;
    // What is currently on screen, and a snapshot taken by the render task.
    cell_t *shown;
    cell_t *snap;
    int cx, cy;          // cursor; cx == cols means a wrap is pending
    int saved_cx, saved_cy;
    int top, bottom;     // scroll region, rows top..bottom inclusive
    // Alternate screen (ESC[?1049h): the main screen is kept here meanwhile.
    cell_t *alt;
    bool alt_active;
    int alt_cx, alt_cy;
    uint8_t fg, bg;
    bool bold, italic, underline, dim, reverse;
    bool cursor_visible;
    bool dec_graphics[2]; // G0 and G1 hold the DEC line drawing set
    int shift_out;        // 1 after SO selects G1, 0 after SI
    int charset_slot;     // G0 or G1, being designated by ESC ( or ESC )
    uint32_t utf8_cp;     // UTF-8 sequence being decoded
    int utf8_left;        // continuation bytes still expected
    parse_state_t state;
    int params[CSI_MAX_PARAMS];
    int nparams;
    bool csi_private;
    uint32_t generation; // bumped by every change to the grid
} term;

// ---------------------------------------------------------------------------
// Grid operations; the caller holds term.lock.

// Colours and flags for newly written characters.
static cell_t cur_attr(void) {
    cell_t a = term.reverse ? CELL_COLOURS(term.bg, term.fg) : CELL_COLOURS(term.fg, term.bg);
    if (term.bold) {
        a |= CELL_BOLD;
    }
    if (term.italic) {
        a |= CELL_ITALIC;
    }
    if (term.underline) {
        a |= CELL_UNDERLINE;
    }
    if (term.dim) {
        a |= CELL_DIM;
    }
    return a;
}

static void fill_cells(int from, int to) {
    // Erased cells take the current background colour, as on a VT100.
    cell_t blank = GLYPH_SPACE | CELL_COLOURS(DEFAULT_FG, term.reverse ? term.fg : term.bg);
    for (int i = from; i < to; i++) {
        term.cells[i] = blank;
    }
}

// Scroll rows top..bottom (inclusive) up or down by n, blanking the rows
// that come in.
static void scroll_rows_up(int top, int bottom, int n) {
    int h = bottom - top + 1;
    n = n > h ? h : n;
    if (n <= 0) {
        return;
    }
    cell_t *base = term.cells + top * term.cols;
    memmove(base, base + n * term.cols, (h - n) * term.cols * sizeof(cell_t));
    fill_cells((bottom + 1 - n) * term.cols, (bottom + 1) * term.cols);
}

static void scroll_rows_down(int top, int bottom, int n) {
    int h = bottom - top + 1;
    n = n > h ? h : n;
    if (n <= 0) {
        return;
    }
    cell_t *base = term.cells + top * term.cols;
    memmove(base + n * term.cols, base, (h - n) * term.cols * sizeof(cell_t));
    fill_cells(top * term.cols, (top + n) * term.cols);
}

// Down a line, scrolling the scroll region when at its bottom.
static void line_feed(void) {
    if (term.cy == term.bottom) {
        scroll_rows_up(term.top, term.bottom, 1);
    } else if (term.cy < term.rows - 1) {
        term.cy++;
    }
}

// Up a line (ESC M), scrolling the region down when at its top.
static void reverse_index(void) {
    if (term.cy == term.top) {
        scroll_rows_down(term.top, term.bottom, 1);
    } else if (term.cy > 0) {
        term.cy--;
    }
}

// Switch to or from the alternate screen. The main screen and its cursor
// are kept while the alternate one, which starts blank, is in use.
static void alt_screen(bool on) {
    if (on == term.alt_active || term.alt == NULL) {
        return;
    }
    int n = term.cols * term.rows;
    if (on) {
        memcpy(term.alt, term.cells, n * sizeof(cell_t));
        term.alt_cx = term.cx;
        term.alt_cy = term.cy;
        fill_cells(0, n);
    } else {
        memcpy(term.cells, term.alt, n * sizeof(cell_t));
        term.cx = term.alt_cx;
        term.cy = term.alt_cy;
    }
    term.alt_active = on;
    term.top = 0;
    term.bottom = term.rows - 1;
}

static void put_glyph(uint16_t glyph) {
    if (term.cx >= term.cols) {
        term.cx = 0;
        line_feed();
    }
    term.cells[term.cy * term.cols + term.cx] = glyph | cur_attr();
    term.cx++;
}

// Glyph index for a Unicode code point; characters the font lacks show as '?'.
static uint16_t glyph_for_cp(uint32_t cp) {
    if (cp >= FONT_ASCII_FIRST && cp < FONT_ASCII_FIRST + FONT_ASCII_COUNT) {
        return cp - FONT_ASCII_FIRST;
    }
    int lo = 0, hi = FONT_EXTRA_COUNT - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (font_extra_cp[mid] == cp) {
            return FONT_ASCII_COUNT + mid;
        } else if (font_extra_cp[mid] < cp) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return GLYPH_UNKNOWN;
}

// Glyph index for a printable ASCII byte, through the active character set.
static uint16_t glyph_for_char(uint8_t c) {
    if (term.dec_graphics[term.shift_out] && c >= 0x5f) {
        return glyph_for_cp(dec_graphics[c - 0x5f]);
    }
    return c - FONT_ASCII_FIRST;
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
    term.top = 0;
    term.bottom = term.rows - 1;
    term.alt_active = false;
    term.fg = DEFAULT_FG;
    term.bg = DEFAULT_BG;
    term.bold = term.italic = term.underline = term.dim = term.reverse = false;
    term.dec_graphics[0] = term.dec_graphics[1] = false;
    term.shift_out = 0;
    term.utf8_left = 0;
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
            term.bold = term.italic = term.underline = term.dim = term.reverse = false;
        } else if (p == 1) {
            term.bold = true;
        } else if (p == 2) {
            term.dim = true;
        } else if (p == 22) {
            term.bold = term.dim = false;
        } else if (p == 3) {
            term.italic = true;
        } else if (p == 23) {
            term.italic = false;
        } else if (p == 4 || p == 21) {
            // 21 is double underline; drawn as a single one.
            term.underline = true;
        } else if (p == 24) {
            term.underline = false;
        } else if (p == 38 || p == 48) {
            // Extended colour: 38;5;n / 48;5;n (256 colours) or
            // 38;2;r;g;b / 48;2;r;g;b (24-bit, mapped to the nearest of those).
            int colour = -1;
            if (i + 2 < term.nparams && term.params[i + 1] == 5) {
                colour = term.params[i + 2] & 0xff;
                i += 2;
            } else if (i + 4 < term.nparams && term.params[i + 1] == 2) {
                int r = term.params[i + 2], g = term.params[i + 3], b = term.params[i + 4];
                colour = nearest_colour(r > 255 ? 255 : r, g > 255 ? 255 : g, b > 255 ? 255 : b);
                i += 4;
            } else {
                // Malformed; the rest of the parameters are its arguments.
                break;
            }
            if (p == 38) {
                term.fg = colour;
            } else {
                term.bg = colour;
            }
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
        // DEC private modes: cursor visibility and the alternate screen.
        if (c == 'h' || c == 'l') {
            if (p0 == 25) {
                term.cursor_visible = c == 'h';
            } else if (p0 == 47 || p0 == 1047 || p0 == 1049) {
                alt_screen(c == 'h');
            }
        }
        return;
    }
    int col = term.cx < term.cols ? term.cx : term.cols - 1;
    int line = term.cy * term.cols;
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
        case 'E': // next / previous line
        case 'F':
            term.cy += c == 'E' ? n : -n;
            term.cx = 0;
            clamp_cursor();
            break;
        case 'G':
            term.cx = n - 1;
            clamp_cursor();
            break;
        case 'd': // line, absolute
            term.cy = n - 1;
            clamp_cursor();
            break;
        case 'r': // scroll region; the cursor goes home
            p0 = p0 > 0 ? p0 - 1 : 0;
            p1 = p1 > 0 && p1 <= term.rows ? p1 - 1 : term.rows - 1;
            if (p0 < p1) {
                term.top = p0;
                term.bottom = p1;
            }
            term.cx = term.cy = 0;
            break;
        case 'S': // scroll the region up / down
            scroll_rows_up(term.top, term.bottom, n);
            break;
        case 'T':
            scroll_rows_down(term.top, term.bottom, n);
            break;
        case 'L': // insert / delete lines at the cursor, within the region
        case 'M':
            if (term.cy >= term.top && term.cy <= term.bottom) {
                if (c == 'L') {
                    scroll_rows_down(term.cy, term.bottom, n);
                } else {
                    scroll_rows_up(term.cy, term.bottom, n);
                }
                term.cx = 0;
            }
            break;
        case '@': // insert / delete characters at the cursor
        case 'P': {
            int rest = term.cols - col;
            n = n > rest ? rest : n;
            cell_t *at = term.cells + line + col;
            if (c == '@') {
                memmove(at + n, at, (rest - n) * sizeof(cell_t));
                fill_cells(line + col, line + col + n);
            } else {
                memmove(at, at + n, (rest - n) * sizeof(cell_t));
                fill_cells(line + term.cols - n, line + term.cols);
            }
            break;
        }
        case 'X': { // erase characters
            int end = line + col + n;
            fill_cells(line + col, end > line + term.cols ? line + term.cols : end);
            break;
        }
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
    if (term.utf8_left > 0) {
        if ((c & 0xc0) == 0x80) {
            term.utf8_cp = (term.utf8_cp << 6) | (c & 0x3f);
            if (--term.utf8_left == 0) {
                put_glyph(glyph_for_cp(term.utf8_cp));
            }
            return;
        }
        // Truncated sequence; then handle this byte as usual.
        term.utf8_left = 0;
        put_glyph(GLYPH_UNKNOWN);
    }
    switch (term.state) {
        case ST_NORMAL:
            if (c >= 0x20 && c < 0x7f) {
                put_glyph(glyph_for_char(c));
            } else if (c == 0x0e) {
                term.shift_out = 1;
            } else if (c == 0x0f) {
                term.shift_out = 0;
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
            } else if (c >= 0xc2 && c <= 0xf4) {
                // Start of a multi-byte UTF-8 sequence.
                term.utf8_left = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
                term.utf8_cp = c & (0x3f >> term.utf8_left);
            } else if (c >= 0x80) {
                // Stray continuation byte, or not UTF-8 at all.
                put_glyph(GLYPH_UNKNOWN);
            }
            // Other control characters are ignored.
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
            } else if (c == 'M') {
                reverse_index();
            } else if (c == 'D') {
                line_feed();
            } else if (c == 'E') {
                term.cx = 0;
                line_feed();
            } else if (c == 'c') {
                reset_state();
            } else if (c == '(' || c == ')') {
                term.charset_slot = c == ')';
                term.state = ST_CHARSET;
            }
            break;
        case ST_CHARSET:
            // '0' is DEC special graphics; anything else ('B' etc) is ASCII.
            term.dec_graphics[term.charset_slot] = c == '0';
            term.state = ST_NORMAL;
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

static void draw_cell(int col, int row, cell_t cell, intptr_t *lo, intptr_t *hi) {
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
    bool underline = cell & CELL_UNDERLINE;
    unsigned g = CELL_GLYPH(cell);
    const uint8_t *glyph;
    if (g < FONT_ASCII_COUNT) {
        int face = ((cell & CELL_BOLD) ? 1 : 0) | ((cell & CELL_ITALIC) ? 2 : 0);
        glyph = font_ascii[face][g];
    } else if (g - FONT_ASCII_COUNT < FONT_EXTRA_COUNT) {
        glyph = font_extra[g - FONT_ASCII_COUNT];
    } else {
        glyph = font_ascii[0][GLYPH_UNKNOWN];
    }

    // Blend the foreground over the background for each of the 16 coverage
    // levels, per RGB565 channel.
    uint16_t fg = palette[CELL_FG(cell)];
    uint16_t bg = palette[CELL_BG(cell)];
    if (cell & CELL_DIM) {
        // Dim (faint): the foreground half way to the background.
        fg = (uint16_t)((((fg >> 11) + (bg >> 11)) / 2 << 11)
            | ((((fg >> 5) & 0x3f) + ((bg >> 5) & 0x3f)) / 2 << 5)
            | (((fg & 0x1f) + (bg & 0x1f)) / 2));
    }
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
        if (underline && y >= UNDERLINE_Y && y < UNDERLINE_Y + UNDERLINE_H) {
            for (int x = 0; x < CELL_W; x++, idx += dx) {
                fb[idx] = fg;
            }
            continue;
        }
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

static uint32_t drawn_generation = 0;
static int drawn_rotation = -1;
static bool blink_on = true;
static TickType_t last_blink;

static void render_pass(void);

static void render_task(void *arg) {
    last_blink = xTaskGetTickCount();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
        xSemaphoreTake(term.draw_lock, portMAX_DELAY);
        render_pass();
        xSemaphoreGive(term.draw_lock);
    }
}

// Blanking: the backlight goes off and the frame buffer black (in case
// Python took over the backlight pin). The caller holds term.lock.
static TickType_t last_activity;

static void blank(void) {
    term.blanked = true;
    tab5_backlight_enable(false);
    memset(term.fb, 0, TAB5_LCD_H_RES * TAB5_LCD_V_RES * sizeof(uint16_t));
    esp_cache_msync(term.fb, TAB5_LCD_H_RES * TAB5_LCD_V_RES * sizeof(uint16_t),
        ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

static void render_pass(void) {
    TickType_t now = xTaskGetTickCount();
    bool blink_changed = false;
    if (now - last_blink >= pdMS_TO_TICKS(BLINK_MS)) {
        last_blink = now;
        blink_on = !blink_on;
        blink_changed = true;
    }

    xSemaphoreTake(term.lock, portMAX_DELAY);
    // Output, a key, or someone else using the screen counts as activity.
    // On waking, the text is repainted before the backlight comes back on.
    bool waking = false;
    if (term.status_shown && (int32_t)(now - term.status_until) >= 0) {
        term.status_shown = false;
        term.generation++;
    }
    if (!term.enabled || term.paused || term.wake || term.generation != drawn_generation) {
        term.wake = false;
        last_activity = now;
        if (term.blanked) {
            term.blanked = false;
            term.force_redraw = true;
            waking = true;
        }
    } else if (!term.blanked && term.blank_s != 0
               && now - last_activity >= (TickType_t)term.blank_s * configTICK_RATE_HZ) {
        blank();
    }
    if (!term.enabled || term.paused || term.blanked
        || (term.generation == drawn_generation && !blink_changed && !term.force_redraw)) {
        xSemaphoreGive(term.lock);
        if (waking) {
            tab5_backlight_enable(true);
        }
        return;
    }
    if (term.generation != drawn_generation) {
        // Keep the cursor steady while output is arriving.
        blink_on = true;
        last_blink = now;
    }
    drawn_generation = term.generation;
    int n = term.cols * term.rows;
    int cols = term.cols;
    memcpy(term.snap, term.cells, n * sizeof(cell_t));
    static cell_t status_copy[STATUS_MAX];
    bool status_snap = term.status_shown;
    if (status_snap) {
        memcpy(status_copy, term.status, cols * sizeof(cell_t));
    }
    int cursor = -1;
    if (term.cursor_visible && blink_on) {
        int cx = term.cx < term.cols ? term.cx : term.cols - 1;
        cursor = term.cy * term.cols + cx;
    }
    if (term.rotation != drawn_rotation || term.force_redraw) {
        drawn_rotation = term.rotation;
        term.force_redraw = false;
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
        cell_t c = term.snap[cursor];
        term.snap[cursor] = (c & ~CELL_COLOURS(0xff, 0xff)) | CELL_COLOURS(CELL_BG(c), CELL_FG(c));
    }
    // The status bar goes over the top row.
    if (status_snap) {
        memcpy(term.snap, status_copy, cols * sizeof(cell_t));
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
    if (waking) {
        tab5_backlight_enable(true);
    }
}

// ---------------------------------------------------------------------------
// Public API.

esp_err_t tab5_term_init(uint16_t *fb) {
    term.cells = heap_caps_malloc(CELLS_MAX * sizeof(cell_t), MALLOC_CAP_8BIT);
    term.shown = heap_caps_malloc(CELLS_MAX * sizeof(cell_t), MALLOC_CAP_8BIT);
    term.snap = heap_caps_malloc(CELLS_MAX * sizeof(cell_t), MALLOC_CAP_8BIT);
    term.alt = heap_caps_malloc(CELLS_MAX * sizeof(cell_t), MALLOC_CAP_8BIT);
    term.lock = xSemaphoreCreateMutex();
    term.draw_lock = xSemaphoreCreateMutex();
    if (!term.cells || !term.shown || !term.snap || !term.lock || !term.draw_lock) {
        ESP_LOGE(TAG, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    init_palette();
    term.fb = fb;
    term.cursor_visible = true;
    set_geometry(MICROPY_HW_TAB5_TERM_ROTATION);
    term.generation = 1;
    term.blank_s = BLANK_S_DEFAULT;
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

// Ctrl+L: clear the screen but keep the cursor's line, moved to the top, so
// that the REPL prompt and what has been typed so far stay.
void tab5_term_clear_keep_line(void) {
    if (term.lock == NULL) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    if (term.cy > 0) {
        memcpy(term.cells, term.cells + term.cy * term.cols, term.cols * sizeof(cell_t));
        term.cy = 0;
    }
    fill_cells(term.cols, term.cols * term.rows);
    term.generation++;
    xSemaphoreGive(term.lock);
}

bool tab5_term_get_enabled(void) {
    return term.enabled;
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

// Hand the frame buffer to someone else (pause) and take it back (resume).
// Text output keeps going into the grid while paused, and everything is
// repainted on resume. Pausing waits for a frame being drawn to finish.
void tab5_term_pause(bool pause) {
    if (term.lock == NULL) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    term.paused = pause;
    if (!pause) {
        term.force_redraw = true;
        term.generation++;
    }
    xSemaphoreGive(term.lock);
    if (pause) {
        xSemaphoreTake(term.draw_lock, portMAX_DELAY);
        xSemaphoreGive(term.draw_lock);
    }
}

// A key was pressed on the Tab5 Keyboard. Returns true if the screen was
// blank, in which case the key only wakes it up.
bool tab5_term_wake(void) {
    if (term.lock == NULL) {
        return false;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    bool was_blank = term.blanked;
    term.wake = true;
    xSemaphoreGive(term.lock);
    return was_blank;
}

void tab5_term_set_blank_timeout(uint32_t seconds) {
    if (term.lock == NULL) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    term.blank_s = seconds;
    term.wake = true; // restart the idle time
    xSemaphoreGive(term.lock);
}

uint32_t tab5_term_get_blank_timeout(void) {
    return term.blank_s;
}

// Show text (UTF-8) in a bar over the top row for ms milliseconds. It also
// wakes the screen.
void tab5_term_show_status(const char *text, uint32_t ms) {
    if (term.lock == NULL) {
        return;
    }
    cell_t blank = CELL_COLOURS(STATUS_FG, STATUS_BG) | GLYPH_SPACE;
    cell_t bar[STATUS_MAX];
    int n = 0;
    bar[n++] = blank;
    const uint8_t *s = (const uint8_t *)text;
    while (*s && n < STATUS_MAX) {
        uint32_t cp = *s++;
        int more = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : cp >= 0xc0 ? 1 : 0;
        cp &= more == 3 ? 0x07 : more == 2 ? 0x0f : more == 1 ? 0x1f : 0x7f;
        for (; more > 0 && (*s & 0xc0) == 0x80; more--) {
            cp = (cp << 6) | (*s++ & 0x3f);
        }
        bar[n++] = blank | glyph_for_cp(cp < 0x20 ? ' ' : cp);
    }
    while (n < STATUS_MAX) {
        bar[n++] = blank;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    memcpy(term.status, bar, sizeof(bar));
    term.status_shown = true;
    term.status_until = xTaskGetTickCount() + pdMS_TO_TICKS(ms);
    term.generation++;
    xSemaphoreGive(term.lock);
}

uint16_t *tab5_term_framebuffer(void) {
    return term.fb;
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
