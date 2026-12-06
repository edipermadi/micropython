#!/usr/bin/env python3
"""Render a monospaced TTF font into tab5_font.h for the Tab5 terminal.

Usage:
  make_font.py REGULAR.ttf BOLD.ttf ITALIC.ttf BOLDITALIC.ttf PIXEL_SIZE... > tab5_font.h

Each size becomes one entry of fonts[], smallest first; the terminal starts
with the first and the font size keys step through them.

Glyphs are rendered anti-aliased into fixed cells and stored as 4 bits per
pixel (coverage 0..15), row by row, high nibble first. Needs Pillow
(pip install pillow).

- ASCII 32..126 in all four faces.
- Extra characters (Latin-1, box drawing, block elements, the DEC special
  graphics symbols and a few common ones) in the regular face only. The block
  elements and the DEC scan lines are drawn here to fill the cell exactly, so
  they tile without gaps; the rest come from the font.
- The line height is what the ASCII and Latin-1 glyphs need (accented
  capitals included, so nothing is cut or squashed); box drawing strokes are
  carried on to the cell's edges, so they still join up.

The committed tab5_font.h was made from Meslo LG S (Nerd Font Mono patch) at
20, 24, 28, 32 and 40 px:
  make_font.py MesloLGSNerdFontMono-{Regular,Bold,Italic,BoldItalic}.ttf 20 24 28 32 40
"""

import os
import sys

from PIL import Image, ImageDraw, ImageFont

ASCII_FIRST, ASCII_LAST = 32, 126

EXTRA = sorted(
    set(range(0xA0, 0x100))  # Latin-1 supplement
    | set(range(0x2500, 0x2580))  # box drawing
    | set(range(0x2580, 0x25A0))  # block elements
    | {0x25C6, 0x2264, 0x2265, 0x03C0, 0x2260}  # DEC special graphics
    | {0x23BA, 0x23BB, 0x23BC, 0x23BD}  # DEC scan lines 1, 3, 7, 9
    | {0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026, 0x20AC}
    | set(range(0x2190, 0x2194))  # arrows
)


def render(font, cp, w, h, asc):
    img = Image.new("L", (w, h), 0)
    ImageDraw.Draw(img).text((0, asc), chr(cp), font=font, fill=255, anchor="ls")
    return img


def ink_rows(images):
    rows = [y for img in images for y in range(img.height)
            if any(img.getpixel((x, y)) for x in range(img.width))]
    return min(rows), max(rows)


# Block elements as (coverage 0..1, list of rectangles in cell fractions).
def block_shape(cp):
    full = [(0, 0, 1, 1)]
    if 0x2581 <= cp <= 0x2588:  # lower 1/8 .. full block
        return 1, [(0, 1 - (cp - 0x2580) / 8, 1, 1)]
    if 0x2589 <= cp <= 0x258F:  # left 7/8 .. left 1/8
        return 1, [(0, 0, (0x2590 - cp) / 8, 1)]
    q = {  # quadrants: UL, UR, LL, LR
        0x2596: "LL", 0x2597: "LR", 0x2598: "UL", 0x2599: "UL LL LR",
        0x259A: "UL LR", 0x259B: "UL UR LL", 0x259C: "UL UR LR", 0x259D: "UR",
        0x259E: "UR LL", 0x259F: "UR LL LR",
    }
    rects = {"UL": (0, 0, .5, .5), "UR": (.5, 0, 1, .5), "LL": (0, .5, .5, 1), "LR": (.5, .5, 1, 1)}
    if cp in q:
        return 1, [rects[k] for k in q[cp].split()]
    return {
        0x2580: (1, [(0, 0, 1, .5)]),  # upper half
        0x2590: (1, [(.5, 0, 1, 1)]),  # right half
        0x2591: (.25, full),  # light shade
        0x2592: (.5, full),  # medium shade
        0x2593: (.75, full),  # dark shade
        0x2594: (1, [(0, 0, 1, 1 / 8)]),  # upper 1/8
        0x2595: (1, [(1 - 1 / 8, 0, 1, 1)]),  # right 1/8
    }.get(cp)


def draw_block(cp, w, h):
    shape = block_shape(cp)
    if shape is None:
        return None
    level, rects = shape
    img = Image.new("L", (w, h), 0)
    for x0, y0, x1, y1 in rects:
        box = (round(x0 * w), round(y0 * h), round(x1 * w) - 1, round(y1 * h) - 1)
        if box[2] >= box[0] and box[3] >= box[1]:
            ImageDraw.Draw(img).rectangle(box, fill=round(255 * level))
    return img


def draw_scan_line(cp, w, h):
    # Horizontal lines at 1/10, 3/10, 7/10 and 9/10 of the cell height.
    frac = {0x23BA: .1, 0x23BB: .3, 0x23BC: .7, 0x23BD: .9}.get(cp)
    if frac is None:
        return None
    img = Image.new("L", (w, h), 0)
    y = min(h - 2, int(frac * h))
    ImageDraw.Draw(img).rectangle((0, y, w - 1, y + 1), fill=255)
    return img


def pack(img, w, top, h):
    px = img.load()
    data = bytearray()
    for y in range(top, top + h):
        for x in range(0, w, 2):
            hi = (px[x, y] + 8) // 17
            lo = (px[x + 1, y] + 8) // 17 if x + 1 < w else 0
            data.append((hi << 4) | lo)
    return data


def reach_edges(img, top, h):
    """Box drawing: strokes that stop a pixel or two short of the top or
    bottom of the cell are carried on to it, so vertical lines join up."""
    px = img.load()
    for edge, step in ((top, 1), (top + h - 1, -1)):
        for x in range(img.width):
            for k in (1, 2):
                v = px[x, edge + k * step]
                if v > 128:
                    for j in range(k):
                        px[x, edge + j * step] = max(px[x, edge + j * step], v)
                    break
    return img


def write_glyph(out, data, stride, h, comment):
    out.write("    { // %s\n" % comment)
    for y in range(h):
        out.write("        " + " ".join("0x%02x," % b for b in data[y * stride:(y + 1) * stride]) + "\n")
    out.write("    },\n")


def write_size(out, paths, px):
    """Writes font<px>_ascii and font<px>_extra; returns the fonts[] entry."""
    fonts = [ImageFont.truetype(p, px) for p in paths]
    asc, desc = fonts[0].getmetrics()
    w = round(fonts[0].getlength("M"))
    full_h = asc + desc
    stride = (w + 1) // 2

    ascii_faces = [[render(f, c, w, full_h, asc) for c in range(ASCII_FIRST, ASCII_LAST + 1)] for f in fonts]
    # The font's ascent includes line spacing; crop every cell to the rows
    # that any ASCII or Latin-1 glyph uses (accented capitals reach highest),
    # plus one blank row above and below.
    latin1 = [render(fonts[0], c, w, full_h, asc) for c in range(0xA0, 0x100)]
    top, bottom = ink_rows([img for face in ascii_faces for img in face] + latin1)
    top = max(0, top - 1)
    h = min(full_h, bottom + 2) - top
    glyph_bytes = h * stride

    out.write("// %d px: %d x %d pixel cells.\n" % (px, w, h))
    out.write("// ASCII in four faces: regular, bold, italic, bold italic.\n")
    out.write("static const uint8_t font%d_ascii[4][FONT_ASCII_COUNT][%d] = {\n" % (px, glyph_bytes))
    for face in ascii_faces:
        out.write("{\n")
        for i, img in enumerate(face):
            write_glyph(out, pack(img, w, top, h), stride, h, repr(chr(ASCII_FIRST + i)))
        out.write("},\n")
    out.write("};\n\n")

    out.write("static const uint8_t font%d_extra[FONT_EXTRA_COUNT][%d] = {\n" % (px, glyph_bytes))
    for cp in EXTRA:
        cell = draw_block(cp, w, h) or draw_scan_line(cp, w, h)
        if cell is not None:
            data = pack(cell, w, 0, h)
        elif 0x2500 <= cp < 0x2580:
            data = pack(reach_edges(render(fonts[0], cp, w, full_h, asc), top, h), w, top, h)
        else:
            data = pack(render(fonts[0], cp, w, full_h, asc), w, top, h)
        write_glyph(out, data, stride, h, "U+%04X" % cp)
    out.write("};\n\n")
    return "    { %d, %d, %d, %d, %d, &font%d_ascii[0][0][0], &font%d_extra[0][0] },\n" % (
        px, w, h, stride, asc - top, px, px)


def main():
    if len(sys.argv) < 6:
        sys.exit(__doc__)
    paths = sys.argv[1:5]
    sizes = sorted(int(a) for a in sys.argv[5:])

    out = sys.stdout
    out.write("// Generated by make_font.py from %s at %s px; do not edit.\n" % (
        ", ".join(os.path.basename(p) for p in paths), ", ".join(str(px) for px in sizes)))
    out.write("// Meslo LG is Apache-2.0 licensed (c) 2009-2013 Andre Berg, derived from\n")
    out.write("// Bitstream Vera; Nerd Fonts patches are MIT licensed.\n")
    out.write("#pragma once\n\n")
    out.write("#define FONT_ASCII_FIRST  (%d)\n" % ASCII_FIRST)
    out.write("#define FONT_ASCII_COUNT  (%d)\n" % (ASCII_LAST - ASCII_FIRST + 1))
    out.write("#define FONT_EXTRA_COUNT  (%d)\n" % len(EXTRA))
    out.write("#define FONT_COUNT        (%d)\n\n" % len(sizes))

    out.write("// One size of the font. Glyphs are h rows of stride bytes, 4 bits per\n")
    out.write("// pixel (coverage 0..15), high nibble first; ascii holds the four faces\n")
    out.write("// one after the other, extra the glyphs of font_extra_cp.\n")
    out.write("typedef struct {\n")
    out.write("    uint8_t px, w, h, stride;\n")
    out.write("    uint8_t baseline; // first pixel row below the baseline\n")
    out.write("    const uint8_t *ascii;\n")
    out.write("    const uint8_t *extra;\n")
    out.write("} font_t;\n\n")

    out.write("// Code points of the extra glyphs, ascending.\n")
    out.write("static const uint16_t font_extra_cp[FONT_EXTRA_COUNT] = {\n")
    for i in range(0, len(EXTRA), 8):
        out.write("    " + " ".join("0x%04x," % c for c in EXTRA[i:i + 8]) + "\n")
    out.write("};\n\n")

    entries = [write_size(out, paths, px) for px in sizes]
    out.write("// Smallest first.\n")
    out.write("static const font_t fonts[FONT_COUNT] = {\n")
    for e in entries:
        out.write(e)
    out.write("};\n")


main()
