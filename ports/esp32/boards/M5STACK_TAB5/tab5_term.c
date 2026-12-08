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

#include <stdio.h>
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

// Anti-aliased glyphs from tab5_font.h (see make_font.py), in several
// sizes; term.font is the one in use. The smallest (fonts[0]) has the most
// cells, so the grids are sized for it.
#define CELL_W          (term.font->w)
#define CELL_H          (term.font->h)
// Underline: two pixel rows, starting two below the baseline.
#define UNDERLINE_H     (2)
#define CELLS_PORTRAIT  ((TAB5_LCD_H_RES / fonts[0].w) * (TAB5_LCD_V_RES / fonts[0].h))
#define CELLS_LANDSCAPE ((TAB5_LCD_V_RES / fonts[0].w) * (TAB5_LCD_H_RES / fonts[0].h))
#define CELLS_MAX       (CELLS_PORTRAIT > CELLS_LANDSCAPE ? CELLS_PORTRAIT : CELLS_LANDSCAPE)

// Scrollback: the last SB_LINES lines scrolled off the top, in PSRAM, each
// kept SB_COLS cells wide (the widest grid), padded with blanks.
#define SB_LINES        (1000)
#define SB_COLS         ((TAB5_LCD_H_RES > TAB5_LCD_V_RES ? TAB5_LCD_H_RES : TAB5_LCD_V_RES) / fonts[0].w)
#define SB_STATUS_MS    (3600000) // the scrollback bar stays while scrolled back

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
// An emoji takes two cells, each with bit 13 set: the left half, and the
// right half with bit 14 too. Bits 0-11 are then the emoji's number (see
// tab5_emoji.c) instead of a glyph, bold, italic and underline; the
// foreground colour isn't used.
#define CELL_EMOJI      (1u << 13)
#define CELL_EMOJI_RIGHT (1u << 14)
#define CELL_EMOJI_INDEX(c) ((c) & 0xfff)
#define CELL_EMOJI_MASK (0xfffu | CELL_EMOJI | CELL_EMOJI_RIGHT)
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

#define EM_SEQ_MAX      (16)    // longest emoji sequence (England's flag is 7)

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
    const font_t *font;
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
    // The emoji sequence being put together (see put_cp): its code points
    // (without U+FE0F), em_shown of which are on the screen at em_row,
    // em_col, in em_width cells (1: as a character, 2: as an emoji).
    uint32_t em_seq[EM_SEQ_MAX];
    int em_len, em_shown;
    int em_row, em_col, em_width;
    parse_state_t state;
    int params[CSI_MAX_PARAMS];
    int nparams;
    bool csi_private;
    uint32_t generation; // bumped by every change to the grid
    // Scrollback ring: sb_count lines, the newest just before sb_next.
    cell_t *sb;
    int sb_next, sb_count;
    int view;            // lines scrolled back, 0 for the live screen
    // Python syntax colours for the REPL's input line (see highlight()):
    // the row with its prompt, -1 for none; what the last committed line
    // left open (a triple-quoted string) for a "... " line to carry on.
    bool hl_enabled;
    int hl_row;
    uint8_t hl_carry;
    // Output between ESC[?7700h and ESC[?7700l is coloured as Python too
    // (help() uses it for its examples): the line so far starts at
    // code_row, code_col (code_row -1: it scrolled off the screen).
    bool code_on;
    int code_row, code_col;
    uint8_t code_carry;
} term;

static void highlight(void);
static void highlight_commit(void);
static void code_mode(bool on);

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

// Keep a row of cells (of cols) in the scrollback.
static void sb_push(const cell_t *row, int cols) {
    if (term.sb == NULL) {
        return;
    }
    int w = SB_COLS;
    cell_t *dst = term.sb + term.sb_next * w;
    int n = cols < w ? cols : w;
    memcpy(dst, row, n * sizeof(cell_t));
    cell_t blank = CELL_COLOURS(DEFAULT_FG, DEFAULT_BG) | GLYPH_SPACE;
    for (int i = n; i < w; i++) {
        dst[i] = blank;
    }
    term.sb_next = (term.sb_next + 1) % SB_LINES;
    if (term.sb_count < SB_LINES) {
        term.sb_count++;
    }
    if (term.view > 0 && term.view < term.sb_count) {
        // Stay on the same lines while scrolled back.
        term.view++;
    }
}

// Line i of the scrollback, 0 the oldest.
static const cell_t *sb_line(int i) {
    int first = (term.sb_next - term.sb_count + SB_LINES) % SB_LINES;
    return term.sb + ((first + i) % SB_LINES) * SB_COLS;
}

// Scroll rows top..bottom (inclusive) up or down by n, blanking the rows
// that come in. Rows leaving the top of the main screen go to the
// scrollback.
static void scroll_rows_up(int top, int bottom, int n) {
    int h = bottom - top + 1;
    n = n > h ? h : n;
    if (n <= 0) {
        return;
    }
    if (top == 0 && !term.alt_active) {
        for (int r = 0; r < n; r++) {
            sb_push(term.cells + r * term.cols, term.cols);
        }
    }
    cell_t *base = term.cells + top * term.cols;
    memmove(base, base + n * term.cols, (h - n) * term.cols * sizeof(cell_t));
    fill_cells((bottom + 1 - n) * term.cols, (bottom + 1) * term.cols);
    if (term.hl_row >= top && term.hl_row <= bottom) {
        term.hl_row = term.hl_row - n >= top ? term.hl_row - n : -1;
    }
    if (term.code_row >= top && term.code_row <= bottom) {
        term.code_row = term.code_row - n >= top ? term.code_row - n : -1;
    }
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
    if (term.hl_row >= top && term.hl_row <= bottom) {
        term.hl_row = term.hl_row + n <= bottom ? term.hl_row + n : -1;
    }
    if (term.code_row >= top && term.code_row <= bottom) {
        term.code_row = term.code_row + n <= bottom ? term.code_row + n : -1;
    }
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
    term.hl_row = -1;
    term.top = 0;
    term.bottom = term.rows - 1;
}

// Before a cell is overwritten: if it is half an emoji, blank the other half.
static void unpair(int i) {
    cell_t c = term.cells[i];
    if (!(c & CELL_EMOJI)) {
        return;
    }
    int col = i % term.cols;
    int j = (c & CELL_EMOJI_RIGHT) ? (col > 0 ? i - 1 : -1) : (col < term.cols - 1 ? i + 1 : -1);
    if (j >= 0 && (term.cells[j] & CELL_EMOJI)) {
        term.cells[j] = GLYPH_SPACE | (term.cells[j] & CELL_COLOURS(0, 0xff)) | CELL_COLOURS(DEFAULT_FG, 0);
    }
}

static void put_glyph(uint16_t glyph) {
    if (term.cx >= term.cols) {
        term.cx = 0;
        line_feed();
    }
    int i = term.cy * term.cols + term.cx;
    unpair(i);
    term.cells[i] = glyph | cur_attr();
    term.cx++;
}

// An emoji in the two cells from row, col; the cursor goes after it.
static void put_emoji_at(int index, int row, int col) {
    int i = row * term.cols + col;
    unpair(i);
    unpair(i + 1);
    cell_t a = (cur_attr() & (CELL_COLOURS(0xff, 0xff) | CELL_DIM)) | CELL_EMOJI | index;
    term.cells[i] = a;
    term.cells[i + 1] = a | CELL_EMOJI_RIGHT;
    term.cy = row;
    term.cx = col + 2;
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

// ---------------------------------------------------------------------------
// Emoji. A code point that can start one is shown at once (as an emoji if
// it is one by default, otherwise as a character), and kept in em_seq. The
// ones after it that make a longer emoji (U+FE0F, skin tones, the second
// regional indicator of a flag, U+20E3 of a keycap, tags, U+200D joining
// another emoji...) replace what is shown, in place; any that turn out not
// to make one are shown on their own once the sequence ends.

static void put_cp(uint32_t cp);

// Show emoji index where the sequence started (two cells).
static void em_show(int index) {
    if (term.em_col + 1 >= term.cols) {
        return; // no room for two cells: stays as it is
    }
    put_emoji_at(index, term.em_row, term.em_col);
    term.em_width = 2;
}

// The sequence is over: show the code points not shown yet, by themselves.
static void em_end(void) {
    if (term.em_len == 0) {
        return;
    }
    int n = term.em_len - term.em_shown;
    uint32_t rest[EM_SEQ_MAX];
    memcpy(rest, term.em_seq + term.em_shown, n * sizeof(uint32_t));
    term.em_len = 0;
    for (int i = 0; i < n; i++) {
        uint32_t cp = rest[i];
        // Joiners, keycap marks and tags mean nothing on their own.
        if (cp != 0x200d && cp != 0x20e3 && !(cp >= 0xe0020 && cp <= 0xe007f)) {
            put_cp(cp);
        }
    }
}

// Whether cp carries on the sequence; if so it is taken.
static bool em_continue(uint32_t cp) {
    if (term.cy != term.em_row || term.cx != term.em_col + term.em_width) {
        return false; // the cursor has moved on
    }
    if (cp == 0xfe0f) {
        // Emoji presentation: one shown as a character becomes an emoji.
        bool prefix;
        int e = term.em_shown == term.em_len && term.em_width == 1
            ? tab5_emoji_find(term.em_seq, term.em_len, &prefix) : -1;
        if (e >= 0) {
            em_show(e);
        }
        return true;
    }
    if (term.em_len == EM_SEQ_MAX) {
        return false;
    }
    term.em_seq[term.em_len] = cp;
    bool prefix;
    int e = tab5_emoji_find(term.em_seq, term.em_len + 1, &prefix);
    if (e < 0 && !prefix) {
        return false;
    }
    term.em_len++;
    if (e >= 0) {
        em_show(e);
        term.em_shown = term.em_len;
    }
    return true;
}

// Put a printable code point on the screen.
static void put_cp(uint32_t cp) {
    if (term.em_len > 0) {
        if (em_continue(cp)) {
            return;
        }
        em_end();
    }
    if (cp == 0xfe0f || cp == 0xfe0e || cp == 0x200d) {
        return; // invisible by themselves
    }
    // Most characters can't start an emoji; skip the search for them.
    bool candidate = cp >= 0x80 || cp == '#' || cp == '*' || (cp >= '0' && cp <= '9');
    bool prefix = false;
    int e = candidate ? tab5_emoji_find(&cp, 1, &prefix) : -1;
    uint16_t glyph = glyph_for_cp(cp);
    if (term.cx >= term.cols) {
        term.cx = 0;
        line_feed();
    }
    if (e >= 0 && (tab5_emoji_default(e) || (glyph == GLYPH_UNKNOWN && cp != '?'))) {
        if (term.cx + 1 >= term.cols) {
            // Not enough room left on the line for both halves.
            term.cx = 0;
            line_feed();
        }
        term.em_row = term.cy;
        term.em_col = term.cx;
        put_emoji_at(e, term.cy, term.cx);
        term.em_width = 2;
    } else {
        term.em_row = term.cy;
        term.em_col = term.cx;
        put_glyph(glyph);
        term.em_width = 1;
    }
    if (e >= 0 || prefix) {
        term.em_seq[0] = cp;
        term.em_len = term.em_shown = 1;
    }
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
    term.em_len = 0;
    term.state = ST_NORMAL;
    term.hl_row = -1;
    term.hl_carry = 0;
    term.code_on = false;
    fill_cells(0, term.cols * term.rows);
}

#define FONT_SETTING    "font"
#define ROT_SETTING     "rotation"
#define BLANK_SETTING   "blank_after"

// The biggest font size no bigger than px (the smallest if all are).
static int font_index(int px) {
    int i = 0;
    while (i + 1 < FONT_COUNT && fonts[i + 1].px <= px) {
        i++;
    }
    return i;
}

// Fit a grid of cells into a new size, keeping the rows up to the cursor's
// (as many of them as fit, the cursor row last) and cutting off columns
// that don't fit. tmp has room for the old grid.
static void regrid(cell_t *grid, cell_t *tmp, int old_cols, int old_rows, int cols, int rows, int *cx, int *cy, bool keep) {
    memcpy(tmp, grid, old_cols * old_rows * sizeof(cell_t));
    int first = *cy - (rows - 1);
    first = first < 0 ? 0 : first;
    for (int r = 0; keep && r < first; r++) {
        sb_push(tmp + r * old_cols, old_cols);
    }
    cell_t blank = CELL_COLOURS(DEFAULT_FG, DEFAULT_BG) | GLYPH_SPACE;
    for (int r = 0; r < rows; r++) {
        cell_t *dst = grid + r * cols;
        int src_row = first + r;
        int n = 0;
        if (src_row < old_rows) {
            n = old_cols < cols ? old_cols : cols;
            memcpy(dst, tmp + src_row * old_cols, n * sizeof(cell_t));
        }
        for (int c = n; c < cols; c++) {
            dst[c] = blank;
        }
    }
    *cy -= first;
    *cx = *cx > cols ? cols : *cx;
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
            } else if (p0 == 7700) {
                code_mode(c == 'h');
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
                put_cp(term.utf8_cp);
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
                if (term.dec_graphics[term.shift_out] && c >= 0x5f) {
                    em_end();
                    put_glyph(glyph_for_char(c));
                } else {
                    put_cp(c);
                }
                break;
            }
            if (c < 0x80) {
                // A control character (or ESC) ends an emoji sequence.
                em_end();
            }
            if (c == 0x0e) {
                term.shift_out = 1;
            } else if (c == 0x0f) {
                term.shift_out = 0;
            } else if (c == '\r') {
                term.cx = 0;
            } else if (c == '\n') {
                highlight_commit();
                line_feed();
                if (term.code_on) {
                    term.code_row = term.cy; // the next line starts here
                    term.code_col = 0;
                }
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
            if (c != '[' && c != '(' && c != ')') {
                term.hl_row = -1; // the cursor may leave the input line
            }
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
                // readline only moves along its line (C, D) and erases the
                // rest of it (K); anything else ends the input line.
                if (c != 'C' && c != 'D' && c != 'K' && c != 'm') {
                    term.hl_row = -1;
                }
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
// Python syntax colours for the REPL's input line. Only the grid is
// recoloured, after output has been parsed: readline and the USB REPL see
// nothing of it. The input line is the cursor's row if it starts with a
// prompt (">>> ", "... ", or "=== " in paste mode), and the rows it has
// wrapped onto since; a newline commits it, keeping its colours, and an
// unfinished triple-quoted string carries on to a following "... " line.
// The caller holds term.lock.

#define HL_PROMPT_LEN   (4)
#define HL_KEYWORD      (204) // pink
#define HL_CONSTANT     (141) // purple: True, False, None and numbers
#define HL_BUILTIN      (81)  // cyan
#define HL_STRING       (186) // yellow
#define HL_COMMENT      (245) // grey
#define HL_DEFINED      (149) // green: the name after def or class
#define HL_DECORATOR    (214) // orange
#define HL_SETTING      "highlight"

// What a line leaves open for the next one: nothing, ''' or """.
enum { HL_OPEN_NONE, HL_OPEN_SINGLE, HL_OPEN_DOUBLE };

static const char *const hl_keywords[] = {
    "and", "as", "assert", "async", "await", "break", "class", "continue",
    "def", "del", "elif", "else", "except", "finally", "for", "from",
    "global", "if", "import", "in", "is", "lambda", "nonlocal", "not", "or",
    "pass", "raise", "return", "try", "while", "with", "yield", NULL,
};

static const char *const hl_builtins[] = {
    "abs", "all", "any", "bin", "bool", "bytearray", "bytes", "callable",
    "chr", "classmethod", "compile", "complex", "delattr", "dict", "dir",
    "divmod", "enumerate", "eval", "exec", "filter", "float", "frozenset",
    "getattr", "globals", "hasattr", "hash", "help", "hex", "id", "input",
    "int", "isinstance", "issubclass", "iter", "len", "list", "locals", "map",
    "max", "memoryview", "min", "next", "object", "oct", "open", "ord", "pow",
    "print", "property", "range", "repr", "reversed", "round", "self", "set",
    "setattr", "slice", "sorted", "staticmethod", "str", "sum", "super",
    "tuple", "type", "zip", "__import__", "__name__", "__file__",
    "ArithmeticError", "AssertionError", "AttributeError", "BaseException",
    "EOFError", "Exception", "GeneratorExit", "ImportError", "IndexError",
    "KeyError", "KeyboardInterrupt", "LookupError", "MemoryError", "NameError",
    "NotImplementedError", "OSError", "OverflowError", "RuntimeError",
    "StopIteration", "SyntaxError", "SystemExit", "TypeError", "UnicodeError",
    "ValueError", "ZeroDivisionError", NULL,
};

// The input line's text, from just after the prompt to the end of the
// cursor's row: cells hl_start.. of the grid, one character each. Anything
// not ASCII (an emoji half, say) reads as 0x80, which counts as a letter.
static int hl_start, hl_len;

static uint8_t hl_char(int k) {
    if (k < 0 || k >= hl_len) {
        return 0;
    }
    cell_t c = term.cells[hl_start + k];
    if (c & CELL_EMOJI) {
        return 0x80;
    }
    uint16_t g = CELL_GLYPH(c);
    return g < FONT_ASCII_COUNT ? (uint8_t)(g + FONT_ASCII_FIRST) : 0x80;
}

static void hl_paint(int from, int to, uint8_t fg) {
    for (int k = from; k < to && k < hl_len; k++) {
        cell_t *c = &term.cells[hl_start + k];
        if (!(*c & CELL_EMOJI)) {
            *c = (*c & ~CELL_COLOURS(0xff, 0)) | CELL_COLOURS(fg, 0);
        }
    }
}

static bool hl_is_word(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c >= 0x80;
}

static bool hl_word_in(int from, int len, const char *const *list) {
    for (; *list != NULL; list++) {
        const char *w = *list;
        if ((int)strlen(w) != len) {
            continue;
        }
        int i = 0;
        while (i < len && hl_char(from + i) == (uint8_t)w[i]) {
            i++;
        }
        if (i == len) {
            return true;
        }
    }
    return false;
}

// The end of a string body from k, for quote q (three times if triple), past
// its closing quote; *closed says whether it has one.
static int hl_string_end(int k, uint8_t q, bool triple, bool *closed) {
    while (k < hl_len) {
        uint8_t c = hl_char(k);
        if (c == '\\') {
            k += 2;
        } else if (c == q && (!triple || (hl_char(k + 1) == q && hl_char(k + 2) == q))) {
            *closed = true;
            return k + (triple ? 3 : 1);
        } else {
            k++;
        }
    }
    *closed = false;
    return hl_len;
}

// Does the cell at row, col start a REPL prompt?
static bool hl_is_prompt(int row) {
    const cell_t *c = term.cells + row * term.cols;
    uint8_t p = CELL_GLYPH(c[0]) + FONT_ASCII_FIRST;
    if (term.cols <= HL_PROMPT_LEN || (p != '>' && p != '.' && p != '=')) {
        return false;
    }
    for (int i = 0; i < HL_PROMPT_LEN; i++) {
        if ((c[i] & CELL_EMOJI) || CELL_GLYPH(c[i]) + FONT_ASCII_FIRST != (i < 3 ? p : ' ')) {
            return false;
        }
    }
    return true;
}

// Colour the input line; returns what it leaves open for the next line.
static uint8_t hl_colour(uint8_t open) {
    int k = 0;
    if (open != HL_OPEN_NONE) {
        // Inside a triple-quoted string from the line before.
        bool closed;
        k = hl_string_end(0, open == HL_OPEN_SINGLE ? '\'' : '"', true, &closed);
        hl_paint(0, k, HL_STRING);
        if (!closed) {
            return open;
        }
        open = HL_OPEN_NONE;
    }
    bool line_start = k == 0; // only blanks so far: a decorator may follow
    bool after_def = false;   // the next word is a name being defined
    while (k < hl_len) {
        uint8_t c = hl_char(k);
        int from = k;
        if (c == ' ') {
            hl_paint(k, k + 1, DEFAULT_FG);
            k++;
            continue;
        }
        if (c == '#') {
            hl_paint(k, hl_len, HL_COMMENT);
            break;
        }
        int word_end = k;
        while (word_end < hl_len && hl_is_word(hl_char(word_end))) {
            word_end++;
        }
        uint8_t q = hl_char(word_end);
        int prefix = word_end - k;
        if ((q == '\'' || q == '"') && prefix <= 2) {
            // A string prefix: r, b, f, u, rb, br, fr, rf in either case.
            bool ok = true;
            for (int i = k; i < word_end; i++) {
                uint8_t p = hl_char(i) | 0x20;
                ok = ok && (p == 'r' || p == 'b' || p == 'f' || p == 'u');
            }
            if (ok) {
                bool triple = hl_char(word_end + 1) == q && hl_char(word_end + 2) == q;
                bool closed;
                k = hl_string_end(word_end + (triple ? 3 : 1), q, triple, &closed);
                hl_paint(from, k, HL_STRING);
                if (triple && !closed) {
                    open = q == '\'' ? HL_OPEN_SINGLE : HL_OPEN_DOUBLE;
                }
                line_start = after_def = false;
                continue;
            }
        }
        if ((c >= '0' && c <= '9') || (c == '.' && hl_char(k + 1) >= '0' && hl_char(k + 1) <= '9')) {
            // A number, with any exponent sign and suffixes taken along.
            bool hex = c == '0' && (hl_char(k + 1) | 0x20) == 'x';
            k++;
            for (;;) {
                uint8_t d = hl_char(k);
                uint8_t prev = hl_char(k - 1) | 0x20;
                if (hl_is_word(d) || d == '.' || ((d == '+' || d == '-') && prev == 'e' && !hex)) {
                    k++;
                } else {
                    break;
                }
            }
            hl_paint(from, k, HL_CONSTANT);
            line_start = after_def = false;
            continue;
        }
        if (prefix > 0) {
            uint8_t fg = DEFAULT_FG;
            bool was_def = after_def;
            after_def = false;
            if (was_def) {
                fg = HL_DEFINED;
            } else if (hl_word_in(k, prefix, (const char *const[]) { "True", "False", "None", NULL })) {
                fg = HL_CONSTANT;
            } else if (hl_word_in(k, prefix, hl_keywords)) {
                fg = HL_KEYWORD;
                after_def = hl_word_in(k, prefix, (const char *const[]) { "def", "class", NULL });
            } else if (hl_char(k - 1) != '.' && hl_word_in(k, prefix, hl_builtins)) {
                fg = HL_BUILTIN; // not as an attribute, eg x.print
            }
            hl_paint(k, word_end, fg);
            k = word_end;
            line_start = false;
            continue;
        }
        if (c == '@' && line_start) {
            // A decorator: the @ and the dotted name after it.
            k++;
            while (k < hl_len && (hl_is_word(hl_char(k)) || hl_char(k) == '.')) {
                k++;
            }
            hl_paint(from, k, HL_DECORATOR);
            line_start = false;
            continue;
        }
        hl_paint(k, k + 1, DEFAULT_FG);
        k++;
        line_start = after_def = false;
    }
    return open;
}

// Find the input line (setting hl_start, hl_len); false if there is none.
static bool hl_find(void) {
    if (term.alt_active || term.cy < 0 || term.cy >= term.rows) {
        term.hl_row = -1;
        return false;
    }
    if (hl_is_prompt(term.cy)) {
        term.hl_row = term.cy;
    } else if (term.hl_row > term.cy) {
        term.hl_row = -1;
    }
    if (term.hl_row < 0) {
        return false;
    }
    hl_start = term.hl_row * term.cols + HL_PROMPT_LEN;
    hl_len = (term.cy + 1) * term.cols - hl_start;
    return true;
}

// What the input line starts inside: a ">>> " line starts afresh.
static uint8_t hl_open_before(void) {
    uint8_t p = CELL_GLYPH(term.cells[term.hl_row * term.cols]) + FONT_ASCII_FIRST;
    return p == '>' ? HL_OPEN_NONE : term.hl_carry;
}

// Colour the code line so far, which ends at the cell before end (a cell
// index), or at the end of the cursor's row if end is -1.
static void code_colour(int end) {
    if (!term.hl_enabled || term.code_row < 0 || term.code_row > term.cy || term.alt_active) {
        return;
    }
    hl_start = term.code_row * term.cols + term.code_col;
    hl_len = (end < 0 ? (term.cy + 1) * term.cols : end) - hl_start;
    if (hl_len > 0) {
        uint8_t open = hl_colour(term.code_carry);
        if (end < 0) {
            term.code_carry = open;
        }
    }
}

// The cell just after the cursor: where code written so far ends.
static int cursor_end(void) {
    return term.cy * term.cols + (term.cx < term.cols ? term.cx : term.cols);
}

static void code_mode(bool on) {
    if (on && !term.code_on) {
        term.code_row = term.cy;
        term.code_col = term.cx < term.cols ? term.cx : term.cols - 1;
        term.code_carry = HL_OPEN_NONE;
    } else if (!on && term.code_on) {
        code_colour(cursor_end());
    }
    term.code_on = on;
}

// After output: colour the input line as it now stands.
static void highlight(void) {
    if (term.code_on) {
        if (term.hl_enabled && hl_find()) {
            // Back at the REPL prompt: whatever turned code colours on
            // didn't turn them off.
            term.code_on = false;
        } else {
            code_colour(cursor_end());
            return;
        }
    }
    if (term.hl_enabled && hl_find()) {
        hl_colour(hl_open_before());
    }
}

// A newline: the input line (or a line of code output) is done, and keeps
// its colours.
static void highlight_commit(void) {
    if (term.code_on) {
        code_colour(-1);
    } else if (term.hl_enabled && term.hl_row >= 0 && hl_find()) {
        term.hl_carry = hl_colour(hl_open_before());
    }
    term.hl_row = -1;
}

void tab5_term_set_highlight(bool on) {
    if (term.lock == NULL) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    if (!on && term.hl_enabled && hl_find()) {
        hl_paint(0, hl_len, DEFAULT_FG); // what is being typed goes plain
    }
    term.hl_enabled = on;
    highlight();
    term.generation++;
    xSemaphoreGive(term.lock);
    if (tab5_setting_get(HL_SETTING, 1) != on) {
        tab5_setting_set(HL_SETTING, on); // kept over restarts
    }
}

bool tab5_term_get_highlight(void) {
    return term.hl_enabled;
}

// ---------------------------------------------------------------------------
// Rendering, done by the render task only.

static void draw_emoji(const font_t *font, intptr_t base, intptr_t dx, intptr_t dy, int col, int row, cell_t cell);

// Draw a cell. paired: for half an emoji, whether the other half is there.
static void draw_cell(const font_t *font, int col, int row, cell_t cell, bool paired, intptr_t *lo, intptr_t *hi) {
    const int cw = font->w, ch = font->h;
    const int glyph_bytes = ch * font->stride;
    const int underline_y = font->baseline + 2 + UNDERLINE_H <= ch ? font->baseline + 2 : ch - UNDERLINE_H;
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
    if ((cell & CELL_EMOJI) && !paired) {
        // Half an emoji whose other half was overwritten: a blank.
        cell = GLYPH_SPACE | (cell & CELL_COLOURS(0xff, 0xff));
    }
    bool underline = (cell & CELL_UNDERLINE) && !(cell & CELL_EMOJI);
    unsigned g = (cell & CELL_EMOJI) ? GLYPH_SPACE : CELL_GLYPH(cell);
    const uint8_t *glyph;
    if (g < FONT_ASCII_COUNT) {
        int face = ((cell & CELL_BOLD) ? 1 : 0) | ((cell & CELL_ITALIC) ? 2 : 0);
        glyph = font->ascii + (face * FONT_ASCII_COUNT + g) * glyph_bytes;
    } else if (g - FONT_ASCII_COUNT < FONT_EXTRA_COUNT) {
        glyph = font->extra + (g - FONT_ASCII_COUNT) * glyph_bytes;
    } else {
        glyph = font->ascii + GLYPH_UNKNOWN * glyph_bytes;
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

    int x0 = col * cw;
    int y0 = row * ch;
    uint16_t *fb = term.fb;
    for (int y = 0; y < ch; y++) {
        const uint8_t *src = glyph + y * font->stride;
        intptr_t idx = base + (intptr_t)x0 * dx + (intptr_t)(y0 + y) * dy;
        if (underline && y >= underline_y && y < underline_y + UNDERLINE_H) {
            for (int x = 0; x < cw; x++, idx += dx) {
                fb[idx] = fg;
            }
            continue;
        }
        for (int x = 0; x < cw; x++, idx += dx) {
            uint8_t b = src[x >> 1];
            fb[idx] = lut[(x & 1) ? (b & 0x0f) : (b >> 4)];
        }
    }

    if (cell & CELL_EMOJI) {
        draw_emoji(font, base, dx, dy, col, row, cell);
    }

    // Track the touched span of the frame buffer for the cache write-back.
    intptr_t c[4] = {
        base + (intptr_t)x0 * dx + (intptr_t)y0 * dy,
        base + (intptr_t)(x0 + cw - 1) * dx + (intptr_t)y0 * dy,
        base + (intptr_t)x0 * dx + (intptr_t)(y0 + ch - 1) * dy,
        base + (intptr_t)(x0 + cw - 1) * dx + (intptr_t)(y0 + ch - 1) * dy,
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

// Half an emoji, over the cell drawn as a blank: the picture is centred in
// the two cells, as big as fits.
static void draw_emoji(const font_t *font, intptr_t base, intptr_t dx, intptr_t dy, int col, int row, cell_t cell) {
    const int cw = font->w, ch = font->h;
    int size = 2 * cw < ch ? 2 * cw : ch;
    const uint8_t *pic = tab5_emoji_picture(CELL_EMOJI_INDEX(cell), size);
    if (pic == NULL) {
        return;
    }
    uint16_t bg = palette[CELL_BG(cell)];
    int br = ((bg >> 11) << 3) | (bg >> 13);
    int bgr = (((bg >> 5) & 0x3f) << 2) | ((bg >> 9) & 3);
    int bb = ((bg & 0x1f) << 3) | ((bg >> 2) & 7);
    int ox = (2 * cw - size) / 2 - ((cell & CELL_EMOJI_RIGHT) ? cw : 0);
    int oy = (ch - size) / 2;
    int x0 = col * cw, y0 = row * ch;
    uint16_t *fb = term.fb;
    for (int y = 0; y < size; y++) {
        int cy = oy + y;
        if (cy < 0 || cy >= ch) {
            continue;
        }
        for (int x = 0; x < size; x++) {
            int cx = ox + x;
            if (cx < 0 || cx >= cw) {
                continue;
            }
            const uint8_t *p = pic + (y * size + x) * 4;
            if (p[3] == 0) {
                continue;
            }
            // Premultiplied: colour + background * (1 - alpha).
            int k = 255 - p[3];
            int r = p[0] + br * k / 255, g = p[1] + bgr * k / 255, b = p[2] + bb * k / 255;
            r = r > 255 ? 255 : r;
            g = g > 255 ? 255 : g;
            b = b > 255 ? 255 : b;
            fb[base + (intptr_t)(x0 + cx) * dx + (intptr_t)(y0 + cy) * dy] =
                (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}

// For half an emoji at snap[i] (cols to a row): whether its other half is
// next to it.
static bool emoji_paired(int i, int cols) {
    cell_t c = term.snap[i];
    if (!(c & CELL_EMOJI)) {
        return true;
    }
    if (c & CELL_EMOJI_RIGHT) {
        return i % cols > 0 && (term.snap[i - 1] & CELL_EMOJI_MASK) == (c & CELL_EMOJI_MASK & ~CELL_EMOJI_RIGHT);
    }
    return i % cols < cols - 1 && (term.snap[i + 1] & CELL_EMOJI_MASK) == ((c & CELL_EMOJI_MASK) | CELL_EMOJI_RIGHT);
}

static uint32_t drawn_generation = 0;
static int drawn_rotation = -1;
static const font_t *drawn_font;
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
        if (term.enabled && !term.paused) {
            tab5_touch_tick();
        }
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
    if (term.view == 0) {
        memcpy(term.snap, term.cells, n * sizeof(cell_t));
    } else {
        // Scrolled back: scrollback lines, then the top of the screen.
        int w = cols < SB_COLS ? cols : SB_COLS;
        for (int r = 0; r < term.rows; r++) {
            int line = term.sb_count - term.view + r;
            cell_t *dst = term.snap + r * cols;
            if (line < term.sb_count) {
                memcpy(dst, sb_line(line), w * sizeof(cell_t));
            } else {
                memcpy(dst, term.cells + (line - term.sb_count) * cols, cols * sizeof(cell_t));
            }
        }
    }
    static cell_t status_copy[STATUS_MAX];
    bool status_snap = term.status_shown;
    if (status_snap) {
        memcpy(status_copy, term.status, cols * sizeof(cell_t));
    }
    int cursor = -1;
    if (term.cursor_visible && blink_on && term.view == 0) {
        int cx = term.cx < term.cols ? term.cx : term.cols - 1;
        cursor = term.cy * term.cols + cx;
    }
    const font_t *font = term.font;
    if (term.rotation != drawn_rotation || font != drawn_font || term.force_redraw) {
        drawn_rotation = term.rotation;
        drawn_font = font;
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

    // A changed half of an emoji changes how its neighbours look too.
    for (int i = 0; i < n; i++) {
        if (term.snap[i] != term.shown[i] && ((term.snap[i] | term.shown[i]) & CELL_EMOJI)
            && term.shown[i] != CELL_DIRTY) {
            if (i % cols > 0) {
                term.shown[i - 1] = CELL_DIRTY;
            }
            if (i % cols < cols - 1) {
                term.shown[i + 1] = CELL_DIRTY;
            }
        }
    }
    intptr_t lo = INTPTR_MAX, hi = -1;
    for (int i = 0; i < n; i++) {
        if (term.snap[i] != term.shown[i]) {
            draw_cell(font, i % cols, i / cols, term.snap[i], emoji_paired(i, cols), &lo, &hi);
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
    // Without it there is just no scrollback.
    term.sb = heap_caps_malloc(SB_LINES * SB_COLS * sizeof(cell_t), MALLOC_CAP_SPIRAM);
    term.lock = xSemaphoreCreateMutex();
    term.draw_lock = xSemaphoreCreateMutex();
    if (!term.cells || !term.shown || !term.snap || !term.lock || !term.draw_lock) {
        ESP_LOGE(TAG, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    init_palette();
    term.fb = fb;
    term.cursor_visible = true;
    term.font = &fonts[font_index(tab5_setting_get(FONT_SETTING, fonts[0].px))];
    set_geometry(tab5_setting_get(ROT_SETTING, MICROPY_HW_TAB5_TERM_ROTATION) & 3);
    term.generation = 1;
    int blank_s = tab5_setting_get(BLANK_SETTING, BLANK_S_DEFAULT);
    term.blank_s = blank_s < 0 ? BLANK_S_DEFAULT : blank_s;
    term.hl_enabled = tab5_setting_get(HL_SETTING, 1) != 0;
    term.enabled = true;
    // Below the MicroPython task's priority would starve the display while
    // Python runs a busy loop, so run just above it; it sleeps between frames.
    if (xTaskCreate(render_task, "tab5_term", 4096, NULL, ESP_TASK_PRIO_MIN + 2, NULL) != pdPASS) {
        term.enabled = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

// Scrollback view. The caller holds term.lock.
static void show_view(void) {
    if (term.view == 0) {
        // The bar goes when the live screen is back.
        term.status_shown = false;
    } else {
        char text[48];
        snprintf(text, sizeof(text), "Scrollback \u2212%d / %d", term.view, term.sb_count);
        xSemaphoreGive(term.lock);
        tab5_term_show_status(text, SB_STATUS_MS);
        xSemaphoreTake(term.lock, portMAX_DELAY);
    }
    term.generation++;
}

static void view_live(void) {
    if (term.view != 0) {
        term.view = 0;
        term.status_shown = false;
    }
}

// Scroll the view to lines back (0 the live screen), as far as there is
// scrollback. Not while a full-screen program has the alternate screen.
void tab5_term_set_view(int lines) {
    if (term.lock == NULL) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    if (term.alt_active) {
        lines = 0;
    }
    lines = lines < 0 ? 0 : lines > term.sb_count ? term.sb_count : lines;
    if (lines != term.view) {
        term.view = lines;
        show_view();
    }
    xSemaphoreGive(term.lock);
}

int tab5_term_get_view(void) {
    return term.view;
}

// Scroll by lines (positive: back), or by pages if pages is set.
void tab5_term_scroll_by(int lines, bool pages) {
    int step = pages ? lines * (term.rows - 1) : lines;
    tab5_term_set_view(term.view + step);
}

void tab5_term_view_live(void) {
    tab5_term_set_view(0);
}

int tab5_term_cell_height(void) {
    return term.font != NULL ? term.font->h : 1;
}

void tab5_term_tx_strn(const char *str, size_t len) {
    if (term.lock == NULL || !term.enabled) {
        return;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    view_live();
    for (size_t i = 0; i < len; i++) {
        feed((uint8_t)str[i]);
    }
    highlight();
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
    term.hl_row = -1; // found again from the prompt on the next output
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
    if (tab5_setting_get(BLANK_SETTING, BLANK_S_DEFAULT) != (int)seconds) {
        tab5_setting_set(BLANK_SETTING, seconds); // kept over restarts
    }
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
        if (cp == 0xfe0f) {
            continue; // emoji presentation: emoji are shown as such anyway
        }
        // An emoji (one code point, by default an emoji or with U+FE0F after
        // it, or with no glyph in the font) takes two cells, as on the screen.
        bool prefix;
        int e = cp >= 0x80 ? tab5_emoji_find(&cp, 1, &prefix) : -1;
        unsigned glyph = glyph_for_cp(cp < 0x20 ? ' ' : cp);
        bool vs16 = s[0] == 0xef && s[1] == 0xb8 && s[2] == 0x8f; // U+FE0F
        if (e >= 0 && (tab5_emoji_default(e) || vs16 || glyph == GLYPH_UNKNOWN)) {
            if (n + 2 > STATUS_MAX) {
                break;
            }
            cell_t em = (blank & ~CELL_EMOJI_MASK) | CELL_EMOJI | e;
            bar[n++] = em;
            bar[n++] = em | CELL_EMOJI_RIGHT;
            continue;
        }
        bar[n++] = blank | glyph;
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
    term.view = 0;
    set_geometry(rotation);
    term.generation++;
    xSemaphoreGive(term.lock);
    if (tab5_setting_get(ROT_SETTING, MICROPY_HW_TAB5_TERM_ROTATION) != rotation) {
        tab5_setting_set(ROT_SETTING, rotation); // kept over restarts
    }
}

int tab5_term_get_rotation(void) {
    return term.rotation;
}

// Use the font size px (the biggest available no bigger than it), keeping
// what's on the screen as far as it fits; returns the size used.
int tab5_term_set_font(int px) {
    if (term.lock == NULL) {
        return 0;
    }
    const font_t *font = &fonts[font_index(px)];
    cell_t *tmp = heap_caps_malloc(CELLS_MAX * sizeof(cell_t), MALLOC_CAP_8BIT);
    if (tmp == NULL) {
        return term.font->px;
    }
    xSemaphoreTake(term.lock, portMAX_DELAY);
    if (font != term.font) {
        int old_cols = term.cols, old_rows = term.rows;
        term.font = font;
        int w = (term.rotation & 1) ? TAB5_LCD_V_RES : TAB5_LCD_H_RES;
        int h = (term.rotation & 1) ? TAB5_LCD_H_RES : TAB5_LCD_V_RES;
        term.cols = w / CELL_W;
        term.rows = h / CELL_H;
        term.view = 0;
        regrid(term.cells, tmp, old_cols, old_rows, term.cols, term.rows, &term.cx, &term.cy, !term.alt_active);
        if (term.alt != NULL && term.alt_active) {
            // The main screen, kept while a full-screen program runs.
            regrid(term.alt, tmp, old_cols, old_rows, term.cols, term.rows, &term.alt_cx, &term.alt_cy, true);
        }
        term.saved_cx = term.saved_cx >= term.cols ? term.cols - 1 : term.saved_cx;
        term.saved_cy = term.saved_cy >= term.rows ? term.rows - 1 : term.saved_cy;
        term.top = 0;
        term.bottom = term.rows - 1;
        term.hl_row = -1;
        term.generation++;
    }
    xSemaphoreGive(term.lock);
    heap_caps_free(tmp);
    tab5_setting_set(FONT_SETTING, font->px);
    return font->px;
}

int tab5_term_get_font(void) {
    return term.font != NULL ? term.font->px : 0;
}

// The font size step sizes away (+1 bigger, -1 smaller), as far as there are
// sizes; 0 goes back to the smallest. Shows the new size.
void tab5_term_font_step(int step) {
    if (term.font == NULL) {
        return;
    }
    int i = step == 0 ? 0 : (int)(term.font - fonts) + step;
    i = i < 0 ? 0 : i >= FONT_COUNT ? FONT_COUNT - 1 : i;
    int px = tab5_term_set_font(fonts[i].px);
    char text[64];
    snprintf(text, sizeof(text), "Font %d px  %d\u00d7%d%s", px, term.cols, term.rows,
        i == 0 ? "  (smallest)" : i == FONT_COUNT - 1 ? "  (largest)" : "");
    tab5_term_show_status(text, 2000);
}

// Whether the font has a glyph for cp (else the terminal shows '?', or the
// emoji if there is one).
bool tab5_term_has_glyph(uint32_t cp) {
    return cp == '?' || glyph_for_cp(cp) != GLYPH_UNKNOWN;
}

void tab5_term_get_size(int *cols, int *rows) {
    *cols = term.cols;
    *rows = term.rows;
}
