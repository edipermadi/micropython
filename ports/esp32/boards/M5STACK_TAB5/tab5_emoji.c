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

// Colour emoji for the Tab5 terminal: every emoji of Unicode 16 that Noto
// Color Emoji draws, including skin tones, flags, keycaps and joined (ZWJ)
// sequences (see make_emoji.py).
//
// The pictures (tab5_emoji.bin, ~4 MB in flash) are kept compressed, one
// per emoji at EMOJI_SIZE pixels; one is unpacked and scaled to the font's
// size the first time it is drawn, and kept in a cache in PSRAM.

#include <string.h>
#include "py/runtime.h"
#include "tab5_board.h"
#include "esp_heap_caps.h"
#include "lib/uzlib/uzlib.h"
#include "tab5_emoji.h"

#if MICROPY_HW_TAB5_TERM

// The pictures, straight from the file into flash.
__asm__ (
    ".section .rodata.tab5_emoji_bin,\"a\"\n"
    ".balign 4\n"
    "tab5_emoji_bin:\n"
    ".incbin \"" TAB5_EMOJI_BIN "\"\n"
    ".previous\n"
    );
extern const uint8_t tab5_emoji_bin[];

#define CACHE_SLOTS     (256)   // pictures kept unpacked, by index modulo this

// a < b: -1, a == b: 0, a > b: 1, comparing code points, then lengths.
static int compare(const uint32_t *a, int alen, const emoji_t *e) {
    const uint32_t *b = emoji_cps + e->seq;
    int n = alen < e->len ? alen : e->len;
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return alen < e->len ? -1 : alen > e->len ? 1 : 0;
}

int tab5_emoji_find(const uint32_t *seq, int len, bool *prefix) {
    // The first entry not below seq.
    int lo = 0, hi = EMOJI_COUNT;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (compare(seq, len, &emoji_table[mid]) > 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    int found = lo < EMOJI_COUNT && compare(seq, len, &emoji_table[lo]) == 0 ? lo : -1;
    // A longer one starting with seq sorts right after it.
    int next = found >= 0 ? lo + 1 : lo;
    *prefix = next < EMOJI_COUNT && emoji_table[next].len > len
        && memcmp(emoji_cps + emoji_table[next].seq, seq, len * sizeof(uint32_t)) == 0;
    return found;
}

bool tab5_emoji_default(int index) {
    return emoji_table[index].flags & 1;
}

// ---------------------------------------------------------------------------
// Pictures. Only the render task calls tab5_emoji_picture().

static struct {
    int16_t index;
    uint8_t size;
    uint8_t *rgba;      // size x size, premultiplied
} cache[CACHE_SLOTS];

// Unpacked: the number of colours less one, the colours, the indices.
#define PACKED_MAX      (1 + 256 * 4 + EMOJI_SIZE * EMOJI_SIZE)
static uint8_t *unpacked;
static uint8_t *full;   // EMOJI_SIZE x EMOJI_SIZE RGBA, for scaling down
static uzlib_uncomp_t inflater;

static bool unpack(int index) {
    const emoji_t *e = &emoji_table[index];
    uzlib_uncomp_t *d = &inflater;
    memset(d, 0, sizeof(*d));
    uzlib_uncompress_init(d, NULL, 0);
    d->source = tab5_emoji_bin + e->img;
    d->source_limit = d->source + e->img_len;
    d->dest_start = d->dest = unpacked;
    d->dest_limit = unpacked + PACKED_MAX;
    int res;
    do {
        res = uzlib_uncompress(d);
    } while (res == UZLIB_OK && d->dest < d->dest_limit);
    size_t n_colours = unpacked[0] + 1;
    return (res == UZLIB_OK || res == UZLIB_DONE)
           && (size_t)(d->dest - unpacked) == 1 + n_colours * 4 + EMOJI_SIZE * EMOJI_SIZE;
}

static void expand(uint8_t *out) {
    const uint8_t *colours = unpacked + 1;
    const uint8_t *idx = colours + (unpacked[0] + 1) * 4;
    for (int i = 0; i < EMOJI_SIZE * EMOJI_SIZE; i++) {
        memcpy(out + i * 4, colours + idx[i] * 4, 4);
    }
}

// Area average (premultiplied, so the edges stay right) to size x size.
static void scale(const uint8_t *in, uint8_t *out, int size) {
    for (int y = 0; y < size; y++) {
        int y0 = y * EMOJI_SIZE / size, y1 = (y + 1) * EMOJI_SIZE / size;
        y1 = y1 > y0 ? y1 : y0 + 1;
        for (int x = 0; x < size; x++) {
            int x0 = x * EMOJI_SIZE / size, x1 = (x + 1) * EMOJI_SIZE / size;
            x1 = x1 > x0 ? x1 : x0 + 1;
            uint32_t acc[4] = {0, 0, 0, 0};
            for (int sy = y0; sy < y1; sy++) {
                const uint8_t *p = in + (sy * EMOJI_SIZE + x0) * 4;
                for (int sx = x0; sx < x1; sx++, p += 4) {
                    acc[0] += p[0];
                    acc[1] += p[1];
                    acc[2] += p[2];
                    acc[3] += p[3];
                }
            }
            uint32_t n = (y1 - y0) * (x1 - x0);
            uint8_t *o = out + (y * size + x) * 4;
            for (int c = 0; c < 4; c++) {
                o[c] = acc[c] / n;
            }
        }
    }
}

const uint8_t *tab5_emoji_picture(int index, int size) {
    if (index < 0 || index >= EMOJI_COUNT || size <= 0 || size > EMOJI_SIZE) {
        return NULL;
    }
    int slot = index % CACHE_SLOTS;
    if (cache[slot].rgba != NULL && cache[slot].index == index && cache[slot].size == size) {
        return cache[slot].rgba;
    }
    if (unpacked == NULL) {
        unpacked = heap_caps_malloc(PACKED_MAX, MALLOC_CAP_SPIRAM);
        full = heap_caps_malloc(EMOJI_SIZE * EMOJI_SIZE * 4, MALLOC_CAP_SPIRAM);
        if (unpacked == NULL || full == NULL) {
            return NULL;
        }
    }
    if (cache[slot].rgba == NULL) {
        cache[slot].rgba = heap_caps_malloc(EMOJI_SIZE * EMOJI_SIZE * 4, MALLOC_CAP_SPIRAM);
        if (cache[slot].rgba == NULL) {
            return NULL;
        }
    }
    cache[slot].index = -1;
    if (!unpack(index)) {
        return NULL;
    }
    if (size == EMOJI_SIZE) {
        expand(cache[slot].rgba);
    } else {
        expand(full);
        scale(full, cache[slot].rgba, size);
    }
    cache[slot].index = index;
    cache[slot].size = size;
    return cache[slot].rgba;
}

// ---------------------------------------------------------------------------
// _tab5._segment(s): s as the terminal puts it on the screen, for curses:
// [(text, width), ...], each text one cell (width 1), an emoji (2), or
// nothing visible (0, eg a lone U+FE0F). The same rules as put_cp() in
// tab5_term.c: what makes up an emoji, and which ones are shown as one.

#define SEQ_MAX (16)

static bool tail_drops(uint32_t cp) {
    return cp == 0x200d || cp == 0x20e3 || (cp >= 0xe0020 && cp <= 0xe007f);
}

static void seg_emit(mp_obj_t list, const byte *start, const byte *end, int width) {
    mp_obj_t t[2] = { mp_obj_new_str((const char *)start, end - start), MP_OBJ_NEW_SMALL_INT(width) };
    mp_obj_list_append(list, mp_obj_new_tuple(2, t));
}

static mp_obj_t tab5_segment(mp_obj_t s_in) {
    size_t len;
    const byte *s = (const byte *)mp_obj_str_get_data(s_in, &len);
    const byte *end = s + len;
    mp_obj_t list = mp_obj_new_list(0, NULL);
    const byte *drop_until = s; // a sequence's unused tail: joiners there vanish
    const byte *p = s;
    while (p < end) {
        const byte *q = utf8_next_char(p);
        uint32_t cp = utf8_get_char(p);
        if (cp == 0xfe0f || cp == 0xfe0e || cp == 0x200d || (p < drop_until && tail_drops(cp))) {
            seg_emit(list, p, q, 0);
            p = q;
            continue;
        }
        bool candidate = cp >= 0x80 || cp == '#' || cp == '*' || (cp >= '0' && cp <= '9');
        bool prefix = false;
        int e = candidate ? tab5_emoji_find(&cp, 1, &prefix) : -1;
        if (e < 0 && !prefix) {
            seg_emit(list, p, q, 1);
            p = q;
            continue;
        }
        int width = e >= 0 && (tab5_emoji_default(e) || !tab5_term_has_glyph(cp)) ? 2 : 1;
        uint32_t seq[SEQ_MAX] = { cp };
        int n = 1, shown = 1;
        const byte *shown_end = q; // after the code points shown
        const byte *r = q;
        while (r < end) {
            const byte *r2 = utf8_next_char(r);
            uint32_t c = utf8_get_char(r);
            if (c == 0xfe0f) {
                if (shown == n) {
                    bool pre;
                    if (width == 1 && tab5_emoji_find(seq, n, &pre) >= 0) {
                        width = 2;
                    }
                    shown_end = r2;
                }
                r = r2;
                continue;
            }
            if (n == SEQ_MAX) {
                break;
            }
            seq[n] = c;
            bool pre;
            int e2 = tab5_emoji_find(seq, n + 1, &pre);
            if (e2 < 0 && !pre) {
                break;
            }
            n++;
            r = r2;
            if (e2 >= 0) {
                width = 2;
                shown = n;
                shown_end = r;
            }
        }
        seg_emit(list, p, shown_end, width);
        // What follows the emoji is put again by itself.
        p = shown_end;
        drop_until = r;
    }
    return list;
}
MP_DEFINE_CONST_FUN_OBJ_1(tab5_segment_obj, tab5_segment);

#endif // MICROPY_HW_TAB5_TERM
