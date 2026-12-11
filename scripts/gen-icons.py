#!/usr/bin/env python3
"""Generate the Dock's PNG icon set.

Flat 64x64 RGBA icons: a rounded square base with a distinct glyph, encoded as
PNG with zlib. Run once; the result lives in userspace/compositor/icons and is
copied into the images by the build.
"""
import os
import struct
import zlib

S = 64


def blank():
    return bytearray(S * S * 4)


def px(im, x, y, r, g, b, a=255):
    if 0 <= x < S and 0 <= y < S:
        i = (y * S + x) * 4
        im[i], im[i + 1], im[i + 2], im[i + 3] = r, g, b, a


def blend(im, x, y, r, g, b, a):
    if not (0 <= x < S and 0 <= y < S):
        return
    i = (y * S + x) * 4
    da = im[i + 3]
    na = a + da * (255 - a) // 255
    if na == 0:
        return
    for k, v in enumerate((r, g, b)):
        im[i + k] = (v * a + im[i + k] * da * (255 - a) // 255) // na
    im[i + 3] = na


def rounded(im, x0, y0, x1, y1, rad, col, a=255):
    for y in range(y0, y1):
        for x in range(x0, x1):
            dx = 0
            dy = 0
            if x < x0 + rad:
                dx = x0 + rad - x
            elif x >= x1 - rad:
                dx = x - (x1 - rad - 1)
            if y < y0 + rad:
                dy = y0 + rad - y
            elif y >= y1 - rad:
                dy = y - (y1 - rad - 1)
            if dx * dx + dy * dy <= rad * rad:
                blend(im, x, y, col[0], col[1], col[2], a)


def circle(im, cx, cy, rad, col, a=255):
    for y in range(cy - rad, cy + rad + 1):
        for x in range(cx - rad, cx + rad + 1):
            if (x - cx) ** 2 + (y - cy) ** 2 <= rad * rad:
                blend(im, x, y, col[0], col[1], col[2], a)


def ring(im, cx, cy, rad, w, col):
    for y in range(cy - rad, cy + rad + 1):
        for x in range(cx - rad, cx + rad + 1):
            d2 = (x - cx) ** 2 + (y - cy) ** 2
            if (rad - w) ** 2 <= d2 <= rad * rad:
                blend(im, x, y, col[0], col[1], col[2], 255)


def hline(im, x0, x1, y, t, col):
    for y2 in range(y, y + t):
        for x in range(x0, x1):
            blend(im, x, y2, col[0], col[1], col[2], 255)


def vline(im, x, y0, y1, t, col):
    for x2 in range(x, x + t):
        for y in range(y0, y1):
            blend(im, x2, y, col[0], col[1], col[2], 255)


def seg(im, x0, y0, x1, y1, t, col):
    n = max(abs(x1 - x0), abs(y1 - y0), 1)
    for i in range(n + 1):
        x = x0 + (x1 - x0) * i // n
        y = y0 + (y1 - y0) * i // n
        for yy in range(-t // 2, t // 2 + 1):
            for xx in range(-t // 2, t // 2 + 1):
                blend(im, x + xx, y + yy, col[0], col[1], col[2], 255)


W = (245, 247, 250)
DARK = (28, 30, 34)


def icon_terminal():
    im = blank()
    rounded(im, 4, 4, 60, 60, 14, DARK)
    seg(im, 18, 24, 28, 33, 4, (86, 226, 138))
    seg(im, 18, 42, 28, 33, 4, (86, 226, 138))
    hline(im, 33, 47, 40, 4, (86, 226, 138))
    return im


def icon_files():
    im = blank()
    rounded(im, 4, 4, 60, 60, 14, (247, 200, 92))
    rounded(im, 14, 22, 50, 48, 6, (255, 236, 170))
    rounded(im, 14, 18, 34, 26, 5, (255, 236, 170))
    return im


def icon_settings():
    im = blank()
    rounded(im, 4, 4, 60, 60, 14, (120, 128, 140))
    for i in range(8):
        import math
        a = i * math.pi / 4
        x = int(32 + math.cos(a) * 20)
        y = int(32 + math.sin(a) * 20)
        circle(im, x, y, 5, (200, 206, 214))
    circle(im, 32, 32, 15, (200, 206, 214))
    circle(im, 32, 32, 7, (120, 128, 140))
    return im


def icon_browser():
    im = blank()
    rounded(im, 4, 4, 60, 60, 14, (72, 150, 240))
    ring(im, 32, 32, 20, 3, W)
    ring(im, 32, 32, 11, 2, W)
    vline(im, 31, 13, 51, 2, W)
    hline(im, 13, 51, 31, 2, W)
    return im


def icon_editor():
    im = blank()
    rounded(im, 4, 4, 60, 60, 14, (240, 242, 246))
    for y in range(20, 48, 7):
        hline(im, 16, 48, y, 3, (150, 156, 166))
    return im


def icon_default():
    im = blank()
    rounded(im, 4, 4, 60, 60, 16, (90, 100, 220))
    circle(im, 32, 30, 11, W)
    rounded(im, 18, 40, 46, 52, 6, W)
    return im


def icon_window():
    im = blank()
    rounded(im, 4, 4, 60, 60, 14, (60, 120, 220))
    rounded(im, 12, 16, 52, 50, 6, (235, 240, 250))
    hline(im, 12, 52, 16, 6, (60, 120, 220))
    circle(im, 17, 19, 2, (255, 95, 87))
    circle(im, 23, 19, 2, (255, 189, 46))
    circle(im, 29, 19, 2, (40, 200, 64))
    return im


def png(im, path):
    raw = bytearray()
    for y in range(S):
        raw.append(0)
        raw += im[y * S * 4:(y + 1) * S * 4]

    def chunk(t, data):
        c = struct.pack(">I", len(data)) + t + data
        return c + struct.pack(">I", zlib.crc32(t + data) & 0xFFFFFFFF)

    out = b"\x89PNG\r\n\x1a\n"
    out += chunk(b"IHDR", struct.pack(">IIBBBBB", S, S, 8, 6, 0, 0, 0))
    out += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    out += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(out)


def main():
    d = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..",
                     "userspace", "compositor", "icons")
    os.makedirs(d, exist_ok=True)
    set_ = {
        "default": icon_default(),
        "terminal": icon_terminal(),
        "files": icon_files(),
        "settings": icon_settings(),
        "browser": icon_browser(),
        "editor": icon_editor(),
        "wltest": icon_window(),
        "wlpop": icon_window(),
        "wlclient": icon_window(),
    }
    for name, im in set_.items():
        png(im, os.path.join(d, name + ".png"))
        print("wrote", name + ".png")


if __name__ == "__main__":
    main()
