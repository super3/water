#!/usr/bin/env python3
"""Generate the TapSip Pebble menu icon: a 25x25 black water droplet on a
transparent background. Pure stdlib (no PIL) so it runs anywhere. The Pebble
SDK reduces this to the launcher's bit depth at build time; hard edges are fine.

The droplet is black, not white: the system launcher draws the menu icon over a
light/white row background, so a white droplet was invisible unless highlighted.

Regenerate with:  python3 tools/make_menu_icon.py
"""
import zlib
import struct

W = H = 25
CX = 12.5      # horizontal center (true center of a 0..24 grid; keeps the
               # narrow tip on the same axis as the wider body)
TOP = 2.0      # tip of the droplet
CY = 15.0      # center line of the rounded bottom
R = 8.0        # radius of the rounded bottom


def inside(x, y):
    """True if the pixel center (x, y) is within the droplet silhouette."""
    if y >= CY:                       # rounded bottom = lower half of a circle
        dx, dy = x - CX, y - CY
        return dx * dx + dy * dy <= R * R
    t = (y - TOP) / (CY - TOP)        # 0 at the tip, 1 at the circle's center line
    if t < 0:
        return False
    half_width = R * (t ** 1.4)       # >1 exponent gives the concave, pointed top
    return abs(x - CX) <= half_width


def main():
    raw = bytearray()
    for y in range(H):
        raw.append(0)                 # PNG scanline filter: none
        for x in range(W):
            if inside(x + 0.5, y + 0.5):
                raw += bytes((0, 0, 0, 255))         # opaque black
            else:
                raw += bytes((0, 0, 0, 0))           # transparent

    def chunk(typ, data):
        return (struct.pack(">I", len(data)) + typ + data
                + struct.pack(">I", zlib.crc32(typ + data) & 0xffffffff))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))  # RGBA
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    png += chunk(b"IEND", b"")

    out = "resources/images/menu_icon.png"
    with open(out, "wb") as f:
        f.write(png)
    print("wrote", out, len(png), "bytes")


if __name__ == "__main__":
    main()
