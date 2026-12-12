#!/usr/bin/env python3
"""Generate the Dock's PNG icon set.

Each icon is drawn on an 8x supersampled canvas and box-filtered down to
128x128, so the rounded shapes and glyphs carry real antialiasing. Output is
RGBA PNG (zlib). The Dock scales these bilinearly.
"""
import os
import struct
import zlib

DESIGN = 64                     # design grid
SS = 8                          # supersample factor
CS = DESIGN * SS                # supersample canvas
OUT = 128                       # output size
BLK = CS // OUT                 # box downsample block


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


def lerp(a, b, t):
    return a + (b - a) * t


def rounded(im, x0, y0, x1, y1, rad, top, bot, a=255):
    X0, X1, Y0, Y1, R = x0 * SS, x1 * SS, y0 * SS, y1 * SS, rad * SS
    for Y in range(Y0, Y1):
        t = (Y - Y0) / max(1, Y1 - Y0)
        col = (int(lerp(top[0], bot[0], t)), int(lerp(top[1], bot[1], t)),
               int(lerp(top[2], bot[2], t)))
        for X in range(X0, X1):
            dx = X - X0
            dy = Y - Y0
            if X < X0 + R:
                dx = X0 + R - X
            elif X >= X1 - R:
                dx = X - (X1 - R)
            else:
                dx = 0
            if Y < Y0 + R:
                dy = Y0 + R - Y
            elif Y >= Y1 - R:
                dy = Y - (Y1 - R)
            else:
                dy = 0
            if dx * dx + dy * dy <= R * R:
                blend(im, X, Y, col[0], col[1], col[2], a)


def circle(im, cx, cy, rad, col, a=255):
    CX, CY, R = cx * SS, cy * SS, rad * SS
    for Y in range(CY - R, CY + R + 1):
        for X in range(CX - R, CX + R + 1):
            if (X - CX) ** 2 + (Y - CY) ** 2 <= R * R:
                blend(im, X, Y, col[0], col[1], col[2], a)


def ring(im, cx, cy, rad, w, col):
    CX, CY, R, W = cx * SS, cy * SS, rad * SS, w * SS
    for Y in range(CY - R, CY + R + 1):
        for X in range(CX - R, CX + R + 1):
            d2 = (X - CX) ** 2 + (Y - CY) ** 2
            if (R - W) ** 2 <= d2 <= R * R:
                blend(im, X, Y, col[0], col[1], col[2], 255)


def hline(im, x0, x1, y, t, col):
    for Y in range(y * SS, (y + t) * SS):
        for X in range(x0 * SS, x1 * SS):
            blend(im, X, Y, col[0], col[1], col[2], 255)


def vline(im, x, y0, y1, t, col):
    for X in range(x * SS, (x + t) * SS):
        for Y in range(y0 * SS, y1 * SS):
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


W = (245, 247, 250)


def base(im, top, bot):
    rounded(im, 5, 5, 59, 59, 14, top, bot)
    # top gloss
    rounded(im, 8, 7, 56, 22, 10, (255, 255, 255), (255, 255, 255), 46)


def icon_terminal():
    im = blank()
    base(im, (58, 62, 70), (24, 26, 30))
    seg(im, 17, 24, 27, 33, 4, (86, 226, 138))
    seg(im, 17, 42, 27, 33, 4, (86, 226, 138))
    hline(im, 32, 47, 40, 4, (86, 226, 138))
    return im


def icon_files():
    im = blank()
    base(im, (255, 214, 110), (238, 176, 58))
    rounded(im, 14, 24, 50, 48, 5, (255, 246, 205), (252, 232, 176))
    rounded(im, 14, 19, 33, 27, 4, (255, 246, 205), (252, 232, 176))
    return im


def icon_settings():
    im = blank()
    base(im, (150, 158, 172), (96, 104, 118))
    import math
    for i in range(8):
        a = i * math.pi / 4
        circle(im, int(32 + math.cos(a) * 19), int(32 + math.sin(a) * 19), 5,
               (214, 220, 230))
    circle(im, 32, 32, 15, (214, 220, 230))
    circle(im, 32, 32, 7, (96, 104, 118))
    return im


def icon_browser():
    im = blank()
    base(im, (96, 168, 248), (52, 112, 214))
    ring(im, 32, 32, 19, 3, W)
    ring(im, 32, 32, 10, 2, W)
    vline(im, 31, 14, 50, 2, W)
    hline(im, 14, 50, 31, 2, W)
    return im


def icon_editor():
    im = blank()
    base(im, (250, 251, 253), (224, 228, 236))
    for y in range(20, 46, 6):
        hline(im, 16, 48, y, 3, (128, 136, 150))
    return im


def icon_window():
    im = blank()
    base(im, (86, 152, 240), (44, 96, 196))
    rounded(im, 12, 17, 52, 50, 6, (252, 253, 255), (230, 236, 248))
    hline(im, 12, 52, 17, 6, (44, 96, 196))
    circle(im, 17, 20, 2, (255, 95, 87))
    circle(im, 23, 20, 2, (255, 189, 46))
    circle(im, 29, 20, 2, (40, 200, 64))
    for y in range(28, 46, 6):
        hline(im, 17, 46, y, 2, (150, 162, 186))
    return im


def icon_default():
    im = blank()
    base(im, (120, 130, 240), (74, 84, 200))
    circle(im, 32, 29, 10, W)
    rounded(im, 19, 39, 45, 50, 6, W, W)
    return im


def downsample(im):
    out = bytearray(OUT * OUT * 4)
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
            n = BLK * BLK
            if a == 0:
                out[o:o + 4] = bytes(4)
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
