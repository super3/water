#!/usr/bin/env python3
"""Generate the TapSip action-bar icons: white plus / more (...) / minus glyphs
on a transparent background. Pure stdlib (no PIL) so it runs anywhere.

The icons are 20x20. Pebble's ActionBarLayer reserves roughly a 20px-tall slot
per button and clips anything larger, so the previous 25x25 icons lost their
bottoms (the plus and gear glyphs reached rows 20/23). Drawing at 20x20 with a
1px margin keeps every glyph fully inside the visible slot.

Regenerate with:  python3 tools/make_action_icons.py
"""
import zlib
import struct
import math

W = H = 20
C = W / 2.0                # symmetric center of the 20px tile (10.0)
SS = 4                     # supersampling factor per axis for anti-aliasing

# Plus / minus bar geometry.
ARM_HALF = 7.0             # half-length of an arm (reach from center)
ARM_THICK = 2.0           # half-thickness of an arm (4px-wide strokes)

# "More" (...) geometry: three dots in a horizontal row.
DOT_R = 2.2              # dot radius
DOT_GAP = 6.0           # spacing between adjacent dot centers


def plus_inside(x, y):
    dx, dy = x - C, y - C
    horizontal = abs(dy) <= ARM_THICK and abs(dx) <= ARM_HALF
    vertical = abs(dx) <= ARM_THICK and abs(dy) <= ARM_HALF
    return horizontal or vertical


def minus_inside(x, y):
    dx, dy = x - C, y - C
    return abs(dy) <= ARM_THICK and abs(dx) <= ARM_HALF


def more_inside(x, y):
    # Three dots, centers symmetric about C so each samples identically.
    for cx in (C - DOT_GAP, C, C + DOT_GAP):
        if math.hypot(x - cx, y - C) <= DOT_R:
            return True
    return False


def render(inside):
    """Supersample each pixel SSxSS and store coverage as the alpha channel, so
    edges (round dots especially) are anti-aliased rather than jagged."""
    raw = bytearray()
    for y in range(H):
        raw.append(0)                     # PNG scanline filter: none
        for x in range(W):
            hits = 0
            for sy in range(SS):
                for sx in range(SS):
                    px = x + (sx + 0.5) / SS
                    py = y + (sy + 0.5) / SS
                    if inside(px, py):
                        hits += 1
            alpha = (hits * 255) // (SS * SS)
            raw += bytes((255, 255, 255, alpha))   # white, coverage as alpha
    return bytes(raw)


def write_png(path, raw):
    def chunk(typ, data):
        return (struct.pack(">I", len(data)) + typ + data
                + struct.pack(">I", zlib.crc32(typ + data) & 0xffffffff))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))  # RGBA
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)
    print("wrote", path, len(png), "bytes")


def main():
    write_png("resources/images/ab_plus.png", render(plus_inside))
    write_png("resources/images/ab_more.png", render(more_inside))
    write_png("resources/images/ab_minus.png", render(minus_inside))


if __name__ == "__main__":
    main()
