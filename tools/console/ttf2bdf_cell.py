#!/usr/bin/env python3
# Rasterize a monospace TTF into a fixed W x H cell BDF (for vtfontcvt): ASCII, Latin-1, box drawing,
# blocks. Usage: ttf2bdf_cell.py <font.ttf> <W> <H> <pixel-size> <out.bdf>   (needs freetype-py)
import sys, freetype

ttf, W, H, px, out = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
face = freetype.Face(ttf)
face.set_pixel_sizes(0, px)
asc = face.size.ascender >> 6
desc = -(face.size.descender >> 6)
top = (H - (asc + desc)) // 2               # centre the line box in the cell
base = top + asc                            # baseline row from the top
ranges = [(0x20, 0x7e), (0xa0, 0xff), (0x2500, 0x259f), (0x2190, 0x2193), (0x25a0, 0x25cf)]
glyphs = []
for lo, hi in ranges:
    for cp in range(lo, hi + 1):
        if face.get_char_index(cp) == 0:
            continue
        face.load_char(cp, freetype.FT_LOAD_RENDER | freetype.FT_LOAD_TARGET_MONO)
        g = face.glyph
        bm = g.bitmap
        rows = [[0] * W for _ in range(H)]
        x0 = g.bitmap_left + (W - (g.advance.x >> 6)) // 2
        y0 = base - g.bitmap_top
        for y in range(bm.rows):
            for x in range(bm.width):
                if bm.buffer[y * bm.pitch + (x >> 3)] & (0x80 >> (x & 7)):
                    X, Y = x0 + x, y0 + y
                    if 0 <= X < W and 0 <= Y < H:
                        rows[Y][X] = 1
        glyphs.append((cp, rows))
nb = (W + 7) // 8
with open(out, "w") as f:
    f.write(f"STARTFONT 2.1\nFONT -misc-{face.family_name.decode().replace(' ', '')}-medium-r-normal--{H}-{H * 10}-75-75-C-{W * 10}-iso10646-1\nSIZE {H} 75 75\n"
            f"FONTBOUNDINGBOX {W} {H} 0 {-(H - base)}\nSTARTPROPERTIES 2\nFONT_ASCENT {base}\n"
            f"FONT_DESCENT {H - base}\nENDPROPERTIES\nCHARS {len(glyphs)}\n")
    for cp, rows in glyphs:
        f.write(f"STARTCHAR U+{cp:04X}\nENCODING {cp}\nSWIDTH 500 0\nDWIDTH {W} 0\n"
                f"BBX {W} {H} 0 {-(H - base)}\nBITMAP\n")
        for r in rows:
            v = 0
            for b in r:
                v = v << 1 | b
            v <<= nb * 8 - W
            f.write(f"{v:0{nb * 2}X}\n")
        f.write("ENDCHAR\n")
    f.write("ENDFONT\n")
print(f"{len(glyphs)} glyphs, ascent {asc} descent {desc}, baseline row {base}")
