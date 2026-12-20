#!/usr/bin/env python3
"""Generate the Dock's PNG icon set.

Glyph-only icons on a transparent background (no coloured square), drawn on an
8x supersampled canvas and box-filtered down to 128x128 for real antialiasing.
"""
import os
import struct
import zlib

DESIGN = 64
SS = 8
CS = DESIGN * SS
OUT = 128
BLK = CS // OUT


def blank():
    return bytearray(CS * CS * 4)


def blend(im, x, y, r, g, b, a):
    if not (0 <= x < CS and 0 <= y < CS) or a <= 0:
        return
    i = (y * CS + x) * 4
    da = im[i + 3]
    na = a + da * (255 - a) // 255
    if na == 0:
        return
    for k, v in enumerate((r, g, b)):
        im[i + k] = (v * a + im[i + k] * da * (255 - a) // 255) // na
    im[i + 3] = na


def circle(im, cx, cy, rad, col, a=255):
    CX, CY, R = round(cx * SS), round(cy * SS), rad * SS
    for Y in range(CY - R, CY + R + 1):
        for X in range(CX - R, CX + R + 1):
            if (X - CX) ** 2 + (Y - CY) ** 2 <= R * R:
                blend(im, X, Y, col[0], col[1], col[2], a)


def ring(im, cx, cy, rad, w, col):
    CX, CY, R, W = round(cx * SS), round(cy * SS), rad * SS, w * SS
    for Y in range(CY - R, CY + R + 1):
        for X in range(CX - R, CX + R + 1):
            d2 = (X - CX) ** 2 + (Y - CY) ** 2
            if (R - W) ** 2 <= d2 <= R * R:
                blend(im, X, Y, col[0], col[1], col[2], 255)


def hline(im, x0, x1, y, t, col):
    for Y in range(round(y * SS), round((y + t) * SS)):
        for X in range(round(x0 * SS), round(x1 * SS)):
            blend(im, X, Y, col[0], col[1], col[2], 255)


def vline(im, x, y0, y1, t, col):
    for X in range(round(x * SS), round((x + t) * SS)):
        for Y in range(round(y0 * SS), round(y1 * SS)):
            blend(im, X, Y, col[0], col[1], col[2], 255)


def seg(im, x0, y0, x1, y1, t, col):
    n = max(abs(x1 - x0), abs(y1 - y0), 1) * SS
    r = t * SS // 2
    for i in range(n + 1):
        x = (x0 * SS) + ((x1 - x0) * SS) * i // n
        y = (y0 * SS) + ((y1 - y0) * SS) * i // n
        for yy in range(-r, r + 1):
            for xx in range(-r, r + 1):
                if xx * xx + yy * yy <= r * r:
                    blend(im, x + xx, y + yy, col[0], col[1], col[2], 255)


def frame(im, x0, y0, x1, y1, t, col, rad=0):
    hline(im, x0, x1, y0, t, col)
    hline(im, x0, x1, y1 - t, t, col)
    vline(im, x0, y0, y1, t, col)
    vline(im, x1 - t, y0, y1, t, col)


GREEN = (86, 226, 138)
BLUE = (120, 176, 255)


def icon_terminal():
    im = blank()
    seg(im, 14, 16, 34, 32, 7, GREEN)
    seg(im, 14, 48, 34, 32, 7, GREEN)
    hline(im, 40, 58, 42, 7, GREEN)
    return im


def icon_window():
    im = blank()
    frame(im, 8, 14, 56, 50, 4, BLUE)
    hline(im, 8, 56, 24, 3, BLUE)
    circle(im, 13, 19, 2, (255, 95, 87))
    circle(im, 19, 19, 2, (255, 189, 46))
    circle(im, 25, 19, 2, (40, 200, 64))
    for y in range(30, 46, 6):
        hline(im, 14, 50, y, 2, (150, 170, 210))
    return im


def icon_files():
    im = blank()
    hline(im, 10, 30, 16, 6, (238, 176, 58))
    frame(im, 10, 22, 54, 50, 5, (250, 205, 100))
    hline(im, 12, 52, 24, 5, (238, 190, 70))
    return im


def icon_settings():
    im = blank()
    import math
    for i in range(8):
        a = i * math.pi / 4
        circle(im, 32 + math.cos(a) * 20, 32 + math.sin(a) * 20, 6,
               (210, 216, 226))
    ring(im, 32, 32, 17, 6, (150, 158, 172))
    circle(im, 32, 32, 7, (150, 158, 172))
    return im


def icon_browser():
    im = blank()
    ring(im, 32, 32, 21, 4, BLUE)
    ring(im, 32, 32, 11, 3, BLUE)
    vline(im, 30, 12, 52, 4, BLUE)
    hline(im, 12, 52, 30, 4, BLUE)
    return im


def icon_editor():
    im = blank()
    frame(im, 14, 10, 50, 54, 4, (235, 238, 245))
    for y in range(20, 48, 6):
        hline(im, 20, 44, y, 3, (150, 160, 178))
    return im


def icon_minesweeper():
    im = blank()
    circle(im, 31, 37, 18, (72, 80, 94))
    circle(im, 25, 31, 5, (168, 176, 192))
    seg(im, 39, 22, 48, 13, 5, (230, 170, 80))
    circle(im, 51, 10, 3, (255, 95, 87))
    return im


def icon_default():
    im = blank()
    ring(im, 32, 32, 22, 5, BLUE)
    circle(im, 32, 32, 7, BLUE)
    return im


def downsample(im):
    out = bytearray(OUT * OUT * 4)
    n = BLK * BLK
    for oy in range(OUT):
        for ox in range(OUT):
            r = g = b = a = 0
            for by in range(BLK):
                for bx in range(BLK):
                    i = ((oy * BLK + by) * CS + (ox * BLK + bx)) * 4
                    aa = im[i + 3]
                    r += im[i] * aa
                    g += im[i + 1] * aa
                    b += im[i + 2] * aa
                    a += aa
            o = (oy * OUT + ox) * 4
            if a == 0:
                continue
            out[o] = r // a
            out[o + 1] = g // a
            out[o + 2] = b // a
            out[o + 3] = a // n
    return out


def png(im, path):
    raw = bytearray()
    for y in range(OUT):
        raw.append(0)
        raw += im[y * OUT * 4:(y + 1) * OUT * 4]

    def chunk(t, data):
        c = struct.pack(">I", len(data)) + t + data
        return c + struct.pack(">I", zlib.crc32(t + data) & 0xFFFFFFFF)

    out = b"\x89PNG\r\n\x1a\n"
    out += chunk(b"IHDR", struct.pack(">IIBBBBB", OUT, OUT, 8, 6, 0, 0, 0))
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
        "minesweeper": icon_minesweeper(),
        "files": icon_files(),
        "settings": icon_settings(),
        "browser": icon_browser(),
        "editor": icon_editor(),
        "wltest": icon_window(),
        "wlpop": icon_window(),
        "wlclient": icon_window(),
    }
    for name, im in set_.items():
        png(downsample(im), os.path.join(d, name + ".png"))
        print("wrote", name + ".png")


if __name__ == "__main__":
    main()
