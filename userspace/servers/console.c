/**-----------------------------------------------------------------------------

 @file    console.c
 @brief   Userspace framebuffer console server

 @details
 @verbatim

   The kernel grants this server the framebuffer mapping and an endpoint for
   console bytes. The server feeds the bytes to libvterm, renders the resulting
   VTermScreen cells with the shared gohufont glyphs into a back buffer, and
   blits only the changed rows to the framebuffer.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include <bootinfo.h>
#include <protocol.h>
#include <string.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sysfunc.h>
#include <ustar.h>

#include <vterm.h>

#ifdef CONSOLE_FT
#include <ft2build.h>
#include FT_FREETYPE_H
#endif


static void clog(const char *fmt, ...);

/* FreeType faces for the terminal grid. The PSF bitmap stays as a fallback if
 * the fonts are missing, so the terminal never goes blank. */
#ifdef CONSOLE_FT
static FT_Library cft;
static FT_Face f_mono, f_cjk, f_emoji;
static const uint8_t *g_mono;    /* JetBrains Mono bytes in the initrd mapping */
static uint64_t g_mono_sz;
static const uint8_t *g_wp;      /* ARGB wallpaper pixels in the initrd mapping */
static uint64_t g_wp_sz;
static bool g_wp_ready;

/* Frosted wallpaper for the pre-login console background on non-Gen9 GPUs. */
static uint32_t *console_wallpaper_blur(const uint32_t *src, int w, int h)
{
    const int ds = 8;
    int dw = (w + ds - 1) / ds;
    int dh = (h + ds - 1) / ds;
    uint32_t *a = malloc((size_t) dw * dh * 4);
    uint32_t *b = malloc((size_t) dw * dh * 4);
    uint32_t *out = malloc((size_t) w * h * 4);

    if (a == NULL || b == NULL || out == NULL) {
        free(a);
        free(b);
        free(out);
        return NULL;
    }
    for (int dy = 0; dy < dh; dy++) {
        int sy0 = dy * ds, sy1 = sy0 + ds;

        if (sy1 > h)
            sy1 = h;
        for (int dx = 0; dx < dw; dx++) {
            int sx0 = dx * ds, sx1 = sx0 + ds;
            uint64_t sr = 0, sg = 0, sb = 0;
            int cnt = 0;

            if (sx1 > w)
                sx1 = w;
            for (int sy = sy0; sy < sy1; sy++)
                for (int sx = sx0; sx < sx1; sx++) {
                    uint32_t v = src[(size_t) sy * w + sx];

                    sr += (v >> 16) & 0xff;
                    sg += (v >> 8) & 0xff;
                    sb += v & 0xff;
                    cnt++;
                }
            if (cnt == 0)
                cnt = 1;
            int r = (int) (sr / cnt), g = (int) (sg / cnt);
            int bl = (int) (sb / cnt);
            int l = (r * 77 + g * 150 + bl * 29) >> 8;

            r = (r * 6 + l * 4) / 10;
            g = (g * 6 + l * 4) / 10;
            bl = (bl * 6 + l * 4) / 10;
            r = r * 180 / 255;
            g = g * 180 / 255;
            bl = bl * 180 / 255;
            a[dy * dw + dx] = (uint32_t) ((r << 16) | (g << 8) | bl);
        }
    }
    const int R = 4;

    for (int pass = 0; pass < 2; pass++) {
        for (int dy = 0; dy < dh; dy++)
            for (int dx = 0; dx < dw; dx++) {
                int sr = 0, sg = 0, sb = 0, cnt = 0;

                for (int k = -R; k <= R; k++) {
                    int sx = dx + k, val;

                    if (sx < 0)
                        sx = 0;
                    if (sx >= dw)
                        sx = dw - 1;
                    val = (int) a[dy * dw + sx];
                    sr += (val >> 16) & 0xff;
                    sg += (val >> 8) & 0xff;
                    sb += val & 0xff;
                    cnt++;
                }
                b[dy * dw + dx] = (uint32_t) (((sr / cnt) << 16)
                                              | ((sg / cnt) << 8)
                                              | (sb / cnt));
            }
        for (int dy = 0; dy < dh; dy++)
            for (int dx = 0; dx < dw; dx++) {
                int sr = 0, sg = 0, sb = 0, cnt = 0;

                for (int k = -R; k <= R; k++) {
                    int sy = dy + k, val;

                    if (sy < 0)
                        sy = 0;
                    if (sy >= dh)
                        sy = dh - 1;
                    val = (int) b[sy * dw + dx];
                    sr += (val >> 16) & 0xff;
                    sg += (val >> 8) & 0xff;
                    sb += val & 0xff;
                    cnt++;
                }
                a[dy * dw + dx] = (uint32_t) (((sr / cnt) << 16)
                                              | ((sg / cnt) << 8)
                                              | (sb / cnt));
            }
    }
    for (int y = 0; y < h; y++) {
        int v = ((2 * y + 1) * dh * 128) / h - 128;

        if (v < 0)
            v = 0;
        if (v > (dh - 1) * 256)
            v = (dh - 1) * 256;
        int v0 = v >> 8, fv = v & 255;
        int v1 = v0 + 1 < dh ? v0 + 1 : dh - 1;

        for (int x = 0; x < w; x++) {
            int u = ((2 * x + 1) * dw * 128) / w - 128;

            if (u < 0)
                u = 0;
            if (u > (dw - 1) * 256)
                u = (dw - 1) * 256;
            int u0 = u >> 8, fu = u & 255;
            int u1 = u0 + 1 < dw ? u0 + 1 : dw - 1;
            uint32_t p00 = a[v0 * dw + u0], p10 = a[v0 * dw + u1];
            uint32_t p01 = a[v1 * dw + u0], p11 = a[v1 * dw + u1];
            int w00 = (256 - fu) * (256 - fv), w10 = fu * (256 - fv);
            int w01 = (256 - fu) * fv, w11 = fu * fv;
            int r = (int) ((((p00 >> 16) & 0xff) * w00
                            + ((p10 >> 16) & 0xff) * w10
                            + ((p01 >> 16) & 0xff) * w01
                            + ((p11 >> 16) & 0xff) * w11) >> 16);
            int g = (int) ((((p00 >> 8) & 0xff) * w00
                            + ((p10 >> 8) & 0xff) * w10
                            + ((p01 >> 8) & 0xff) * w01
                            + ((p11 >> 8) & 0xff) * w11) >> 16);
            int bl = (int) (((p00 & 0xff) * w00
                             + (p10 & 0xff) * w10
                             + (p01 & 0xff) * w01
                             + (p11 & 0xff) * w11) >> 16);

            out[(size_t) y * w + x] = 0xFF000000u | (r << 16) | (g << 8) | bl;
        }
    }
    free(a);
    free(b);
    return out;
}
static const uint8_t *g_initrd;
static uint64_t g_initrd_sz;
static uint8_t *cjk_buf;
static uint64_t cjk_buf_sz;
static bool cft_ok;

static uint8_t *load_file(const char *path, uint64_t * out)
{
    int fd = open(path, 0);
    long n, got = 0;
    uint8_t *buf;

    if (fd < 0)
        return NULL;
    n = (long) lseek(fd, 0, SEEK_END);
    if (n <= 0) {
        close(fd);
        return NULL;
    }
    lseek(fd, 0, SEEK_SET);
    buf = sys_malloc((uint64_t) n);
    if (buf == NULL) {
        close(fd);
        return NULL;
    }
    while (got < n) {
        long r = read(fd, buf + got, (size_t) (n - got));

        if (r <= 0)
            break;
        got += r;
    }
    close(fd);
    if (got != n)
        return NULL;
    *out = (uint64_t) n;
    return buf;
}

static bool ft_inited;
static uint32_t ft_throttle;
/* The large /data CJK face loads on demand: the terminal opens at once with the
 * initrd mono face and pays the /data read only when the first CJK glyph is
 * drawn. */

/* Load the terminal fonts. JetBrains Mono (the grid) comes from the initrd,
 * which the kernel maps into us immediately. The CJK and colour-emoji faces
 * live on the data partition and are retried until /data mounts. */
static void ft_ensure(void)
{
    if (!ft_inited) {
        ft_inited = true;
        if (FT_Init_FreeType(&cft) != 0 || cft == NULL) {
            cft = NULL;
            clog("console: FT_Init_FreeType failed\n");
        }
    }
    if (cft == NULL) {
        cft_ok = false;
        return;
    }
    if (f_mono == NULL) {
        /* Use the kernel-mapped font for an instant first frame; fall back to
         * the VFS copy when the kernel did not provide one. */
        if (g_mono != NULL && g_mono_sz > 0) {
            if (FT_New_Memory_Face(cft, g_mono, (FT_Long) g_mono_sz, 0,
                                   &f_mono) != 0)
                f_mono = NULL;
        }
        if (f_mono == NULL) {
            uint64_t n = 0;
            uint8_t *b = load_file("/usr/share/fonts/JetBrainsMono.ttf", &n);

            if (b == NULL)
                b = load_file("/data/usr/share/fonts/JetBrainsMono.ttf", &n);
            if (b != NULL
                && FT_New_Memory_Face(cft, b, (FT_Long) n, 0, &f_mono) != 0) {
                b = NULL;
                f_mono = NULL;
            }
        }
        if (f_mono != NULL)
            clog("console: mono loaded\n");
    }
    cft_ok = (f_mono != NULL || f_cjk != NULL || f_emoji != NULL);
}

/* Load the large CJK face from /data on first use. Throttled so a failed read
 * (for example before /data is up) is retried later instead of per glyph. */
static void ft_cjk_ready(void)
{
    if (f_cjk != NULL || (ft_throttle++ & 0x3f) != 0)
        return;

    uint64_t n = 0;
    uint8_t *b = load_file("/data/usr/share/fonts/NotoSansSC.ttf", &n);

    if (b != NULL
        && FT_New_Memory_Face(cft, b, (FT_Long) n, 0, &f_cjk) != 0) {
        b = NULL;
        f_cjk = NULL;
    }
    if (b != NULL) {
        cjk_buf = b;
        cjk_buf_sz = n;
        clog("console: cjk loaded %lu bytes\n", (unsigned long) n);
    }
}

#endif

#define FONT_W      8
#define FONT_H      15

#define COLOR_BLACK     0x000000
#define COLOR_RED       0xAA0000
#define COLOR_GREEN     0x00AA00
#define COLOR_YELLOW    0xAAAA00
#define COLOR_BLUE      0x0000AA
#define COLOR_MAGENTA   0xAA00AA
#define COLOR_CYAN      0x00AAAA
#define COLOR_GREY      0xAAAAAA
#define COLOR_WHITE     0xFFFFFF

#define ROW_MAX     512
#define COL_MAX     192
#define STATUS_H        20
#define STATUS_BG       0x00101820
#define STATUS_FG       0x00ddffdd
#define STATUS_LINE     0x0000ff88
#define STATUS_ALPHA    0xD0
#define BG_ALPHA        0xCC    /* 80% opaque */

static uint8_t *fbio;
static uint8_t *back;
static uint32_t fb_w;
static uint32_t fb_h;
static uint32_t fb_pitch;
static uint32_t cols;
static uint32_t rows;
static uint32_t term_x;         /* top-left pixel of the terminal grid */
static uint32_t term_y;
static bool console_desktop;
static bool gui_desktop;

static bool ports_image_present(void)
{
    int fd = open("/etc/ports-image", O_RDONLY);

    if (fd < 0)
        return false;
    close(fd);
    return true;
}
static int64_t gpu_msg_ep;
static bool gen9;             /* Skylake Gen9 software-alpha sprite */
static uint64_t status_last_sec;

static VTerm *vt;
static VTermScreen *vs;

static bool cell_dirty[ROW_MAX][COL_MAX];
/* Bounding box of cells touched since the last render, so a keystroke only
 * repaints the affected cells instead of scanning the whole grid. */
static int32_t dmg_rmin = ROW_MAX;
static int32_t dmg_rmax = -1;
static int32_t dmg_cmin = COL_MAX;
static int32_t dmg_cmax = -1;

/* Cursor state reported by libvterm and the cell currently drawn as a block. */
static int32_t vterm_cur_row;
static int32_t vterm_cur_col;
static bool cursor_visible = true;
static int32_t drawn_row = -1;
static int32_t drawn_col = -1;

/* The terminal and the rain margins keep separate dirty rows. The fallback
 * flush copies the terminal box and the margin strips, not whole rows. */
static int32_t term_dirty_min = -1;
static int32_t term_dirty_max = -1;
static int32_t rain_dirty_min = -1;
static int32_t rain_dirty_max = -1;
static bool drawing_rain;

static void mark_row(uint32_t y)
{
    int32_t v = (int32_t) y;

    if (drawing_rain) {
        if (rain_dirty_min < 0 || v < rain_dirty_min)
            rain_dirty_min = v;
        if (rain_dirty_max < 0 || v > rain_dirty_max)
            rain_dirty_max = v;
    } else {
        if (term_dirty_min < 0 || v < term_dirty_min)
            term_dirty_min = v;
        if (term_dirty_max < 0 || v > term_dirty_max)
            term_dirty_max = v;
    }
}

/* Write the dirty rows back and invalidate the lines: the display engine
 * reads the sprite surface, so cached writes need a flush to become visible. */
static void cache_flush(const void *addr, uint64_t len)
{
    uintptr_t p = (uintptr_t) addr & ~(uintptr_t) 63;
    uintptr_t end = ((uintptr_t) addr + len + 63) & ~(uintptr_t) 63;

    for (; p < end; p += 64)
        __asm__ volatile ("clflush (%0)"::"r"((void *) p):"memory");
    __asm__ volatile ("sfence":::"memory");
}

static void flush(void)
{
    /* Rows touched this flush, so the framebuffer path recomposes only this
     * band instead of the whole screen. */
    int32_t dmin = 1 << 30, dmax = -1;

    if (term_dirty_min >= 0) {
        dmin = term_dirty_min;
        dmax = term_dirty_max;
    }
    if (rain_dirty_min >= 0) {
        if (rain_dirty_min < dmin)
            dmin = rain_dirty_min;
        if (rain_dirty_max > dmax)
            dmax = rain_dirty_max;
    }

    if (term_dirty_min >= 0) {
        uint32_t x0 = (console_desktop || gui_desktop) ? 0 : term_x;
        uint32_t x1 = (console_desktop || gui_desktop) ? fb_w
            : term_x + cols * FONT_W;
        uint64_t len = (uint64_t) (x1 - x0) * 4;

        int32_t y0 = term_dirty_min;
        int32_t y1 = term_dirty_max;

        for (int32_t y = y0; y <= y1; y++) {
            uint64_t off = (uint64_t) y * fb_pitch + (uint64_t) x0 * 4;

            memcpy(fbio + off, back + off, len);
        }
        term_dirty_min = -1;
        term_dirty_max = -1;
        cache_flush(fbio + (uint64_t) y0 * fb_pitch,
                    (uint64_t) (y1 - y0 + 1) * fb_pitch);
    }

    if (rain_dirty_min >= 0) {
        uint32_t ty1 = term_y + rows * FONT_H;
        uint32_t rx = term_x + cols * FONT_W;

        for (int32_t y = rain_dirty_min; y <= rain_dirty_max; y++) {
            uint64_t off = (uint64_t) y * fb_pitch;

            if (gui_desktop || (uint32_t) y < term_y || (uint32_t) y >= ty1) {
                memcpy(fbio + off, back + off, fb_pitch);
            } else {
                if (term_x > 0)
                    memcpy(fbio + off, back + off,
                           (uint64_t) term_x * 4);
                if (rx < fb_w)
                    memcpy(fbio + off + (uint64_t) rx * 4,
                           back + off + (uint64_t) rx * 4,
                           (uint64_t) (fb_w - rx) * 4);
            }
        }
        {
            int32_t ry0 = rain_dirty_min;
            int32_t ry1 = rain_dirty_max;

            rain_dirty_min = -1;
            rain_dirty_max = -1;
            cache_flush(fbio + (uint64_t) ry0 * fb_pitch,
                        (uint64_t) (ry1 - ry0 + 1) * fb_pitch);
        }
    }
    /* Publish the background. On the GPU the server recomposes its scan-out
     * from this background buffer and the window layer; on the framebuffer
     * the kernel composites the background with the last presented window. */
    if (console_desktop && gpu_msg_ep > 0) {
        sys_ipc_msg_t fm;

        memset(&fm, 0, sizeof(fm));
        fm.tag = GPU_CONSOLE_FLUSH;
        sys_ipc_send(gpu_msg_ep, &fm);
    } else if (dmax >= dmin) {
        sys_display_commit_rect(0, dmin, (int32_t) fb_w, dmax + 1);
    }
}

static void putpixel(uint32_t x, uint32_t y, uint32_t c)
{
    if (x >= fb_w || y >= fb_h)
        return;
    *(uint32_t *) (back + (uint64_t) y * fb_pitch + (uint64_t) x * 4) = c;
}

#ifdef CONSOLE_FT
static uint32_t cft_over(uint32_t fg, uint32_t bg, uint32_t a)
{
    uint32_t r = ((((fg >> 16) & 0xff) * a + ((bg >> 16) & 0xff) * (255 - a))
                  / 255);
    uint32_t g = ((((fg >> 8) & 0xff) * a + ((bg >> 8) & 0xff) * (255 - a))
                  / 255);
    uint32_t b = (((fg & 0xff) * a + (bg & 0xff) * (255 - a)) / 255);

    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static FT_Face cft_face_for(uint32_t cp)
{
    if (f_emoji != NULL
        && ((cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF)))
        return f_emoji;
    if (f_cjk != NULL
        && ((cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0x3000 && cp <= 0x30FF)
            || (cp >= 0xFF00 && cp <= 0xFFEF)))
        return f_cjk;
    return (f_mono != NULL) ? f_mono : f_cjk;
}

/* Render one codepoint into a cell pixw pixels wide and FONT_H tall, with a
 * filled background. Wide CJK/emoji glyphs use pixw == 2 * FONT_W. */
static void draw_glyph_ft(uint32_t x, uint32_t y, uint32_t pixw, uint32_t cp,
                          uint32_t fgc, uint32_t bgc)
{
    for (uint32_t i = 0; i < FONT_H; i++) {
        for (uint32_t k = 0; k < pixw; k++)
            putpixel(x + k, y + i, bgc);
        mark_row(y + i);
    }
    if (f_cjk == NULL
        && ((cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0x3000 && cp <= 0x30FF)
            || (cp >= 0xFF00 && cp <= 0xFFEF)))
        ft_cjk_ready();
    FT_Face f = cft_face_for(cp);

    if (f == NULL)
        return;
    if (FT_Get_Char_Index(f, cp) == 0 && f != f_mono && f_mono != NULL
        && FT_Get_Char_Index(f_mono, cp) != 0)
        f = f_mono;
    FT_Set_Pixel_Sizes(f, 0, FONT_H - 2);
    FT_Int32 flags = FT_LOAD_DEFAULT;

    if (f == f_emoji)
        flags |= FT_LOAD_COLOR;
    if (FT_Load_Char(f, cp, flags) != 0)
        return;
    FT_GlyphSlot g = f->glyph;

    /* A corrupt glyph can carry an outline with points == NULL but n_points
     * > 0; rasterising it faults. Skip it. */
    if (g->format == FT_GLYPH_FORMAT_OUTLINE) {
        if (g->outline.n_points > 0 && g->outline.points == NULL)
            return;
        if (FT_Render_Glyph(g, FT_RENDER_MODE_NORMAL) != 0)
            return;
    }
    FT_Bitmap *bm = &g->bitmap;

    if (bm->pixel_mode == FT_PIXEL_MODE_BGRA && bm->rows > 0) {
        uint32_t th = FONT_H;
        uint32_t tw = (uint32_t) (bm->width * (uint64_t) th / bm->rows);
        uint32_t ox;

        if (tw == 0)
            tw = th;
        ox = (pixw > tw) ? (pixw - tw) / 2 : 0;
        for (uint32_t ty = 0; ty < th; ty++) {
            uint32_t sy = (bm->rows > 1) ? ty * bm->rows / th : 0;

            for (uint32_t tx = 0; tx < tw; tx++) {
                uint32_t sx = (bm->width > 1) ? tx * bm->width / tw : 0;
                uint8_t *q = &bm->buffer[sy * bm->pitch + sx * 4];
                uint32_t col = ((uint32_t) q[2] << 16) | ((uint32_t) q[1] << 8)
                    | q[0];

                putpixel(x + ox + tx, y + ty, cft_over(col, bgc, q[3]));
            }
        }
    } else if (bm->pixel_mode == FT_PIXEL_MODE_GRAY) {
        int32_t gx = (int32_t) x + ((int32_t) pixw - (int32_t) bm->width) / 2;
        int32_t gy = (int32_t) (y + FONT_H - 3) - g->bitmap_top;

        for (uint32_t ty = 0; ty < bm->rows; ty++)
            for (uint32_t tx = 0; tx < bm->width; tx++) {
                uint32_t cov = bm->buffer[ty * bm->pitch + tx];

                if (cov)
                    putpixel(gx + tx, gy + ty, cft_over(fgc, bgc, cov));
            }
    }
}

#endif
/* Draw one glyph at an absolute pixel position (ASCII convenience path). */
static void draw_glyph_px(uint32_t x, uint32_t y, uint8_t ch, uint32_t fgc,
                          uint32_t bgc, bool bold)
{
#ifdef CONSOLE_FT
    ft_ensure();
    if (cft_ok) {
        draw_glyph_ft(x, y, FONT_W, ch, fgc, bgc);
        return;
    }
#endif

    (void) fgc;
    (void) bold;
    /* Fonts load only once the VFS is up; before that, fill the cell. */
    for (uint32_t i = 0; i < FONT_H; i++) {
        for (uint32_t k = 0; k < FONT_W; k++)
            putpixel(x + k, y + i, bgc);
        mark_row(y + i);
    }
}

/* Draw one glyph cell, relative to the terminal grid origin. */
static void draw_glyph(uint32_t col, uint32_t row, uint8_t ch, uint32_t fgc,
                       uint32_t bgc, bool bold)
{
    if (col >= cols || row >= rows)
        return;
    draw_glyph_px(term_x + col * FONT_W, term_y + row * FONT_H, ch, fgc, bgc,
                  bold);
}

/* Draw a codepoint cell; width is 1 or 2 grid columns. */
static void draw_glyph_cp(uint32_t col, uint32_t row, uint32_t cp,
                          uint32_t width, uint32_t fgc, uint32_t bgc,
                          bool bold)
{
    if (col >= cols || row >= rows)
        return;
    uint32_t x = term_x + col * FONT_W, y = term_y + row * FONT_H;
    uint32_t pixw = width * FONT_W;

#ifdef CONSOLE_FT
    ft_ensure();
    if (cft_ok) {
        draw_glyph_ft(x, y, pixw, cp, fgc, bgc);
        return;
    }
#endif
    (void) fgc;
    (void) bold;
    for (uint32_t i = 0; i < FONT_H; i++) {
        for (uint32_t k = 0; k < pixw; k++)
            putpixel(x + k, y + i, bgc);
        mark_row(y + i);
    }
}

static void fill_cell(uint32_t col, uint32_t row, uint32_t color)
{
    if (col >= cols || row >= rows)
        return;

    for (uint32_t i = 0; i < FONT_H; i++) {
        for (uint32_t k = 0; k < FONT_W; k++)
            putpixel(term_x + col * FONT_W + k, term_y + row * FONT_H + i,
                     color);
        mark_row(term_y + row * FONT_H + i);
    }
}

/* Animated Matrix-like rain behind the terminal. Each column owns a stream:
 * a bright head, a fading tail, its own speed and length, and an idle delay
 * after the tail leaves the screen. The random idle gaps keep the rain
 * intermittent instead of a uniform waterfall. */
#define RAIN_COL_MAX    512
#define RAIN_TICK_MS    33

/** @brief State of one matrix-rain column. */
typedef struct {
    int32_t head;               /* head row; -1 while waiting */
    int32_t len;                /* tail length in rows */
    int32_t speed;              /* rows per tick */
    int32_t delay;              /* idle ticks before the next stream */
    uint32_t seed;              /* per-stream glyph seed */
} rain_col_t;

static rain_col_t rain[RAIN_COL_MAX];
static uint32_t rain_ncol;
static uint32_t rain_nrow;
static uint32_t bg_rng = 0x9e3779b9u;

static uint32_t bg_rand(void)
{
    bg_rng = bg_rng * 1103515245u + 12345u;
    return bg_rng >> 8;
}

static uint32_t rain_hash(uint32_t seed, uint32_t row)
{
    uint32_t x = seed + row * 0x9e3779b9u;

    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    return x;
}

static void rain_start(rain_col_t * col)
{
    col->len = 4 + (int32_t) (bg_rand() % 14);
    col->speed = 1 + (int32_t) (bg_rand() % 3);
    col->seed = bg_rand() | 1;
    col->head = -(int32_t) (bg_rand() % (uint32_t) (col->len + 1));
    col->delay = 0;
}

/* A rain cell is visible only outside the terminal grid; the centre belongs
 * to the terminal and must not be overwritten. */
static bool rain_visible(uint32_t col, uint32_t row)
{
    if (gui_desktop)
        return true;
    int32_t x0 = (int32_t) (col * FONT_W);
    int32_t y0 = (int32_t) (row * FONT_H);
    int32_t tx0 = (int32_t) term_x;
    int32_t ty0 = (int32_t) term_y;
    int32_t tx1 = tx0 + (int32_t) (cols * FONT_W);
    int32_t ty1 = ty0 + (int32_t) (rows * FONT_H);

    if (x0 + FONT_W <= tx0 || x0 >= tx1)
        return true;
    if (y0 + FONT_H <= ty0 || y0 >= ty1)
        return true;
    return false;
}

static uint32_t rain_color(int32_t d, int32_t len)
{
    uint32_t lvl;

    if (d <= 0)
        return 0xddffdd;
    lvl = (uint32_t) (len - d) * 255u / (uint32_t) len;
    if (lvl > 150)
        return 0x55ff88;
    if (lvl > 90)
        return 0x22cc55;
    if (lvl > 40)
        return 0x00aa33;
    return 0x004411;
}

static void rain_draw_col(uint32_t c)
{
    static const char set[] =
        "01010101010101011123456789ABCDEF#$%&*<>[]{}()/=+-:.";
    rain_col_t *col = &rain[c];
    uint32_t ns = sizeof(set) - 1;

    drawing_rain = true;
    for (uint32_t r = 0; r < rain_nrow; r++) {
        if (!rain_visible(c, r))
            continue;
        if (col->head >= 0 && (int32_t) r <= col->head
            && (int32_t) r > col->head - col->len) {
            int32_t d = col->head - (int32_t) r;
            uint8_t ch = (uint8_t) set[rain_hash(col->seed, r) % ns];

            draw_glyph_px(c * FONT_W, r * FONT_H, ch,
                          rain_color(d, col->len), COLOR_BLACK, false);
        } else {
            draw_glyph_px(c * FONT_W, r * FONT_H, ' ',
                          COLOR_BLACK, COLOR_BLACK, false);
        }
    }
    drawing_rain = false;
}

/* Redraw only the rows touched by the head move: the new stream plus the
 * tail rows the previous tick left behind. */
static void rain_draw_span(uint32_t c, int32_t old_head, int32_t new_head)
{
    rain_col_t *col = &rain[c];
    int32_t old_lo = old_head - col->len + 1;
    int32_t new_lo = new_head - col->len + 1;
    int32_t lo = old_lo < new_lo ? old_lo : new_lo;
    int32_t hi = old_head > new_head ? old_head : new_head;

    if (lo < 0)
        lo = 0;
    if (hi >= (int32_t) rain_nrow)
        hi = (int32_t) rain_nrow - 1;

    drawing_rain = true;
    for (int32_t r = lo; r <= hi; r++) {
        if (!rain_visible(c, (uint32_t) r))
            continue;
        if (new_head >= 0 && r <= new_head && r > new_head - col->len) {
            static const char set[] =
                "01010101010101011123456789ABCDEF#$%&*<>[]{}()/=+-:.";
            int32_t d = new_head - r;
            uint8_t ch = (uint8_t) set[rain_hash(col->seed, (uint32_t) r)
                                       % (sizeof(set) - 1)];

            draw_glyph_px(c * FONT_W, (uint32_t) r * FONT_H, ch,
                          rain_color(d, col->len), COLOR_BLACK, false);
        } else {
            draw_glyph_px(c * FONT_W, (uint32_t) r * FONT_H, ' ',
                          COLOR_BLACK, COLOR_BLACK, false);
        }
    }
    drawing_rain = false;
}

static void rain_tick(void)
{
    for (uint32_t c = 0; c < rain_ncol; c++) {
        rain_col_t *col = &rain[c];

        if (col->head < 0) {
            if (col->delay > 0) {
                col->delay--;
                continue;
            }
            rain_start(col);
            rain_draw_col(c);
            continue;
        }

        int32_t old_head = col->head;

        col->head += col->speed;
        if (col->head - col->len >= (int32_t) rain_nrow) {
            rain_draw_span(c, old_head, col->head);
            col->head = -1;
            col->delay = 15 + (int32_t) (bg_rand() % 120);
            continue;
        }
        rain_draw_span(c, old_head, col->head);
    }
}

static void rain_init(void)
{
    rain_ncol = fb_w / FONT_W;
    if (rain_ncol > RAIN_COL_MAX)
        rain_ncol = RAIN_COL_MAX;
    rain_nrow = fb_h / FONT_H;

    for (uint32_t c = 0; c < rain_ncol; c++) {
        rain_col_t *col = &rain[c];

        col->seed = bg_rand() | 1;
        col->head = -1;
        col->delay = (int32_t) (bg_rand() % 120);
        if (bg_rand() % 2) {
            rain_start(col);
            if (bg_rand() % 2)
                col->head = (int32_t) (bg_rand() % rain_nrow);
        }
    }
}

/* A light theme: the terminal sits on white, so the palette darkens the
 * colours that a program picked for a dark background. */
static const uint32_t ansi_light[16] = {
    0x000000,                   /* black   */
    0xAA0000,                   /* red     */
    0x008800,                   /* green   */
    0x806000,                   /* yellow  */
    0x0000AA,                   /* blue    */
    0xAA00AA,                   /* magenta */
    0x006666,                   /* cyan    */
    0x333333,                   /* white   */
    0x555555,                   /* bright black   */
    0xCC0000,                   /* bright red     */
    0x00AA00,                   /* bright green   */
    0xAA8800,                   /* bright yellow  */
    0x0000EE,                   /* bright blue    */
    0xCC00CC,                   /* bright magenta */
    0x008888,                   /* bright cyan    */
    0x000000,                   /* bright white   */
};

static uint32_t color_of(const VTermColor * c, uint32_t def, bool is_fg)
{
    if ((is_fg && VTERM_COLOR_IS_DEFAULT_FG(c))
        || (!is_fg && VTERM_COLOR_IS_DEFAULT_BG(c)))
        return def;

    if (VTERM_COLOR_IS_INDEXED(c) && c->indexed.idx < 16)
        return ansi_light[c->indexed.idx];

    VTermColor t = *c;

    vterm_screen_convert_color_to_rgb(vs, &t);
    if (VTERM_COLOR_IS_RGB(&t))
        return ((uint32_t) t.rgb.red << 16) | ((uint32_t) t.rgb.green << 8)
            | (uint32_t) t.rgb.blue;
    return def;
}

/* Premultiplied ARGB for the sprite plane's software alpha mode. */
static uint32_t premul(uint32_t rgb, uint32_t a)
{
    uint32_t r = (((rgb >> 16) & 0xff) * a) / 255;
    uint32_t g = (((rgb >> 8) & 0xff) * a) / 255;
    uint32_t b = ((rgb & 0xff) * a) / 255;

    return (a << 24) | (r << 16) | (g << 8) | b;
}

static void render_cell(uint32_t row, uint32_t col)
{
    if (gui_desktop)
        return;
    VTermScreenCell cell;
    VTermPos pos;
    uint32_t cp;
    uint32_t width;
    uint32_t f;
    uint32_t b;

    pos.row = (int) row;
    pos.col = (int) col;
    if (!vterm_screen_get_cell(vs, pos, &cell))
        return;

    /* The right half of a wide glyph is a continuation; its left cell already
     * drew the whole glyph. */
    if (cell.width == 0)
        return;
    width = (cell.width > 1) ? (uint32_t) cell.width : 1;

    cp = cell.chars[0];
    if (cp < 0x20)
        cp = ' ';

    f = color_of(&cell.fg, COLOR_BLACK, true);
    b = color_of(&cell.bg, COLOR_WHITE, false);
    if (cell.attrs.reverse) {
        uint32_t t = f;

        f = b;
        b = t;
    }
    if (cell.attrs.conceal) {
        f = b;
    }
    if (console_desktop && gen9) {
        f = premul(f, 0xFF);
        b = premul(b, BG_ALPHA);
    } else {
        f |= 0xFF000000u;
        b |= 0xFF000000u;
    }
    draw_glyph_cp(col, row, cp, width, f, b, cell.attrs.bold);

    if (cell.attrs.underline) {
        uint32_t y = term_y + row * FONT_H + FONT_H - 1;

        for (uint32_t k = 0; k < width * FONT_W; k++)
            putpixel(term_x + col * FONT_W + k, y, f);
        mark_row(y);
    }
}

static void render_dirty(void)
{
    int rmax = (int) rows - 1;
    int cmax = (int) cols - 1;

    if (dmg_rmin > dmg_rmax)
        return;
    if (dmg_rmax < rmax)
        rmax = dmg_rmax;
    if (dmg_cmax < cmax)
        cmax = dmg_cmax;
    if (rmax >= ROW_MAX)
        rmax = ROW_MAX - 1;
    if (cmax >= COL_MAX)
        cmax = COL_MAX - 1;

    for (int r = dmg_rmin; r <= rmax; r++)
        for (int c = dmg_cmin; c <= cmax; c++)
            if (cell_dirty[r][c]) {
                render_cell((uint32_t) r, (uint32_t) c);
                cell_dirty[r][c] = false;
            }

    dmg_rmin = ROW_MAX;
    dmg_rmax = -1;
    dmg_cmin = COL_MAX;
    dmg_cmax = -1;
}

/* Repaint the previous cursor cell and draw the block when show is set. */
static void put_cursor(bool show)
{
    if (drawn_row >= 0 && drawn_row < (int32_t) rows)
        render_cell((uint32_t) drawn_row, (uint32_t) drawn_col);
    drawn_row = -1;

    if (show && cursor_visible && vterm_cur_row >= 0
        && vterm_cur_row < (int32_t) rows && vterm_cur_col >= 0
        && vterm_cur_col < (int32_t) cols) {
        fill_cell((uint32_t) vterm_cur_col, (uint32_t) vterm_cur_row,
                  0xFF000000);
        drawn_row = vterm_cur_row;
        drawn_col = vterm_cur_col;
    }
}

static int on_damage(VTermRect rect, void *user)
{
    (void) user;
    for (int r = rect.start_row; r < rect.end_row && r < (int) rows
         && r < ROW_MAX; r++) {
        if (r < 0)
            continue;
        for (int c = rect.start_col;
             c < rect.end_col && c < (int) cols && c < COL_MAX; c++)
            if (c >= 0) {
                cell_dirty[r][c] = true;
                if (r < dmg_rmin)
                    dmg_rmin = r;
                if (r > dmg_rmax)
                    dmg_rmax = r;
                if (c < dmg_cmin)
                    dmg_cmin = c;
                if (c > dmg_cmax)
                    dmg_cmax = c;
            }
    }
    return 1;
}

static int on_movecursor(VTermPos pos, VTermPos oldpos, int visible, void *user)
{
    (void) oldpos;
    (void) user;
    vterm_cur_row = pos.row;
    vterm_cur_col = pos.col;
    cursor_visible = visible != 0;
    return 1;
}

static int on_settermprop(VTermProp prop, VTermValue * val, void *user)
{
    (void) user;
    if (prop == VTERM_PROP_CURSORVISIBLE)
        cursor_visible = val->boolean != 0;
    return 1;
}

static int on_bell(void *user)
{
    (void) user;
    return 1;
}

static int on_sb_pushline(int cols, const VTermScreenCell * cells, void *user)
{
    (void) cols;
    (void) cells;
    (void) user;
    return 0;
}

static int on_sb_popline(int cols, VTermScreenCell * cells, void *user)
{
    (void) cols;
    (void) cells;
    (void) user;
    return 0;
}

static void feed_msg(sys_ipc_msg_t * m)
{
    uint64_t n = m->words[5];
    /* The tty sends a bare LF; a real terminal maps NL to CR-NL on output. */
    static uint8_t prev = '\n';
    char buf[96];
    int32_t o = 0;

    if (n > 40)
        n = 40;

    for (uint64_t i = 0; i < n; i++) {
        uint8_t c = (uint8_t) (m->words[i / 8] >> ((i % 8) * 8));

        if (c == '\n' && prev != '\r')
            buf[o++] = '\r';
        buf[o++] = (char) c;
        prev = c;
    }

    if (o > 0)
        vterm_input_write(vt, buf, (size_t) o);
}

/* Desktop status bar: version, wall clock and the rain source. */
static void draw_status(void)
{
    /* The desktop leaves the top edge to the rain; the compositor menu bar owns
     * it while an app runs. Only the framebuffer fallback draws this bar. */
    if (console_desktop)
        return;

    struct utsname u;
    struct timespec ts;
    char buf[96];
    uint32_t sec;
    int h;
    int m;
    int s;

    if (uname(&u) != 0)
        u.version[0] = '\0';
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        ts.tv_sec = 0;
    sec = (uint32_t) (ts.tv_sec % 86400);
    h = (int) (sec / 3600);
    m = (int) ((sec / 60) % 60);
    s = (int) (sec % 60);
    snprintf(buf, sizeof(buf), "HanOS %s  %02d:%02d:%02d  rain:gpu",
             u.release, h, m, s);

    uint32_t bg = (console_desktop && gen9) ? premul(STATUS_BG, STATUS_ALPHA)
        : (STATUS_BG | 0xFF000000u);
    uint32_t line = (console_desktop && gen9) ? premul(STATUS_LINE, 0xFF)
        : (STATUS_LINE | 0xFF000000u);
    uint32_t fg = (console_desktop && gen9) ? premul(STATUS_FG, 0xFF)
        : (STATUS_FG | 0xFF000000u);

    for (uint32_t y = 0; y < STATUS_H; y++) {
        for (uint32_t x = 0; x < fb_w; x++)
            putpixel(x, y, (y == STATUS_H - 1) ? line : bg);
        mark_row(y);
    }
    for (uint32_t i = 0; buf[i] != '\0'; i++)
        draw_glyph_px(8 + i * 8, 2, (uint8_t) buf[i], fg, bg, false);
}

static void status_tick(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return;
    if ((uint64_t) ts.tv_sec != status_last_sec) {
        status_last_sec = (uint64_t) ts.tv_sec;
        draw_status();
    }
}

#define CONSOLE_SURFACE_ADDR 0x21000000UL

/* Ask the GPU server for the surface to draw. It returns a memory object with
 * the console sprite (desktop) or the primary scan-out (fallback). */
static void clog(const char *fmt, ...)
{
    char b[192];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0)
        sys_libc_log(b);
}

static bool gpu_console_surface(const bootinfo_t *bi)
{
    /* The display server can crash and get restarted, which registers a new
     * endpoint and clears the old one. Re-resolve the service every attempt
     * and keep asking until the GPU hands over the console sprite. */
    bool have_gpu = bi->gpu_ep != 0;

    for (int attempt = 0; attempt < 12; attempt++) {
        int64_t ep = sys_service_endpoint(9);

        if (ep <= 0)
            ep = (int64_t) bi->gpu_ep;
        if (ep <= 0) {
            if (!have_gpu)
                break;
        } else {
            int64_t rep = sys_ep_create();

            if (rep < 0)
                return false;
            int64_t rep_send = sys_handle_dup(rep);

            if (rep_send < 0) {
                sys_handle_close(rep);
                return false;
            }

            sys_ipc_msg_t m;

            memset(&m, 0, sizeof(m));
            m.tag = GPU_CONSOLE_SURFACE;
            m.xfer[0] = (uint64_t)rep_send;
            m.xfer_count = 1;

            if (sys_ipc_send(ep, &m) != 0) {
                clog("console: surface send failed\n");
                sys_handle_close(rep);
            } else {
                sys_ipc_msg_t r;
                int32_t rc = sys_ipc_recv_timeout(rep, &r, 1500);

                if (rc == 0 && (int64_t)r.words[0] == 0
                    && r.xfer_count >= 1) {
                    int64_t memh = (int64_t)r.xfer[0];

                    if (sys_mem_map(memh, CONSOLE_SURFACE_ADDR,
                                    PROT_READ | PROT_WRITE) == 0) {
                        fbio = (uint8_t *)CONSOLE_SURFACE_ADDR;
                        fb_w = (uint32_t)r.words[1];
                        fb_h = (uint32_t)r.words[2];
                        fb_pitch = (uint32_t)r.words[3];
                        console_desktop = r.words[4] != 0;
                        gpu_msg_ep = ep;
                        clog("console: surface ok desktop=%d %ux%u after %d\n",
                             (int)console_desktop, (unsigned)fb_w,
                             (unsigned)fb_h, attempt);
                        sys_handle_close(rep);
                        return true;
                    }
                    clog("console: surface map failed\n");
                    sys_handle_close(memh);
                    sys_handle_close(rep);
                } else {
                    clog("console: surface wait %d rc=%d\n", attempt, (int)rc);
                    sys_handle_close(rep);
                }
            }
        }
        {
            struct timespec ts = { 0, 50 * 1000 * 1000 };

            nanosleep(&ts, NULL);
        }
    }
    clog("console: surface gave up\n");
    return false;
}int32_t main(void)
{
    bootinfo_t bi;

    while (sys_bootinfo(&bi) < 0 || bi.magic != BOOTINFO_MAGIC) {
        /* The kernel sets bootinfo before the process is runnable. */
    }
    g_initrd = (const uint8_t *) (uintptr_t) bi.initrd_vaddr;
    g_initrd_sz = bi.initrd_size;
    const uint8_t *id = NULL;
    uint64_t il = 0;

    if (g_initrd != NULL) {
        if (ustar_find(g_initrd, g_initrd_sz,
                       "/usr/share/fonts/JetBrainsMono.ttf", &id, &il)) {
            g_mono = id;
            g_mono_sz = il;
        }
        char wp_path[96];

        snprintf(wp_path, sizeof(wp_path),
                 "/usr/share/wallpapers/wallpaper-galaxy-%ux%u.argb",
                 (unsigned) bi.fb_width, (unsigned) bi.fb_height);
        if (ustar_find(g_initrd, g_initrd_sz, wp_path, &id, &il)) {
            g_wp = id;
            g_wp_sz = il;
        }
    }

#ifdef CONSOLE_FT
    /* Fonts load lazily once the VFS is up; see ft_ensure(). */
#endif

    if (!gpu_console_surface(&bi)) {
        fbio = (uint8_t *) bi.fb_vaddr;
        fb_w = bi.fb_width;
        fb_h = bi.fb_height;
        fb_pitch = bi.fb_pitch;
        console_desktop = bi.desktop != 0;
    }
    g_wp_ready = (g_wp != NULL
                  && g_wp_sz == (uint64_t) fb_w * (uint64_t) fb_h * 4);
    gen9 = bi.gpu_gen9 != 0;
    gui_desktop = g_initrd != NULL
        && ustar_find(g_initrd, g_initrd_sz, "/etc/ports-image", NULL, NULL);
    if (!gui_desktop) {
        struct timespec gd = { 0, 10 * 1000 * 1000 };

        for (int i = 0; i < 500; i++) {
            int fd = open("/bin/hansh", O_RDONLY);

            if (fd >= 0) {
                close(fd);
                gui_desktop = ports_image_present();
                break;
            }
            nanosleep(&gd, NULL);
            gui_desktop = ports_image_present();
            if (gui_desktop)
                break;
        }
    }
    clog("console: gen9=%d desktop=%d gui=%d %ux%u pitch=%u\n", (int)gen9,
         (int)console_desktop, (int)gui_desktop, (unsigned)fb_w,
         (unsigned)fb_h, (unsigned)fb_pitch);

    /* The terminal grid fills the middle four fifths; the margins show the
     * rain. The compositor draws the full-width menu bar and dock over the
     * margins. */
    cols = (fb_w / FONT_W) * 4 / 5;
    rows = (fb_h / FONT_H) * 4 / 5;
    if (rows > ROW_MAX)
        rows = ROW_MAX;
    term_x = (fb_w - cols * FONT_W) / 2;
    term_y = (fb_h - rows * FONT_H) / 2;

    /* Publish the grid so a program can size and centre its output. */
    struct winsize ws = { (unsigned short) rows, (unsigned short) cols, 0, 0 };

    ioctl(STDOUT_FILENO, TIOCSWINSZ, &ws);

    back = sys_malloc((uint64_t) fb_pitch * fb_h);
    if (back == NULL)
        return 1;

    memset(back, 0, (uint64_t) fb_pitch * fb_h);
    if (!console_desktop)
        rain_init();
    if (gui_desktop) {
        if (console_desktop && gen9) {
            /* Gen9 GPU owns wallpaper and rain on hardware planes. */
            memset(back, 0, (uint64_t) fb_pitch * fb_h);
        } else if (g_wp_ready) {
            uint32_t *wp = console_wallpaper_blur((const uint32_t *) g_wp,
                                                  (int) fb_w, (int) fb_h);

            if (wp == NULL)
                wp = (uint32_t *) g_wp;
            for (uint64_t y = 0; y < fb_h; y++)
                memcpy(back + y * fb_pitch, wp + y * fb_w,
                       (size_t) fb_w * 4);
            if (wp != (const uint32_t *) g_wp)
                free(wp);
        } else if (!console_desktop || !gen9) {
            uint32_t *bp = (uint32_t *) back;

            for (uint64_t i = 0; i < (uint64_t) fb_w * fb_h; i++)
                bp[i] = 0xFF000000u;
            rain_tick();
        }
        memcpy(fbio, back, (uint64_t) fb_pitch * fb_h);
        term_dirty_min = 0;
        term_dirty_max = (int32_t) fb_h - 1;
        flush();
    } else {
        if (console_desktop)
            draw_status();
        else
            rain_tick();
        memcpy(fbio, back, (uint64_t) fb_pitch * fb_h);
    }

    vt = vterm_new((int) rows, (int) cols);
    if (vt == NULL)
        return 1;
    vterm_set_utf8(vt, 1);

    vs = vterm_obtain_screen(vt);
    if (vs == NULL)
        return 1;

    static VTermScreenCallbacks callbacks = {
        .damage = on_damage,
        .movecursor = on_movecursor,
        .settermprop = on_settermprop,
        .bell = on_bell,
        .sb_pushline = on_sb_pushline,
        .sb_popline = on_sb_popline,
    };

    vterm_screen_set_callbacks(vs, &callbacks, NULL);
    vterm_screen_set_damage_merge(vs, VTERM_DAMAGE_CELL);
    vterm_screen_enable_altscreen(vs, 1);
    vterm_screen_reset(vs, 1);

    /* Paint the empty terminal over the centre; the margins keep the
     * background. */
    if (!gui_desktop) {
        for (uint32_t r = 0; r < rows && r < ROW_MAX; r++)
            for (uint32_t c = 0; c < cols && c < COL_MAX; c++)
                cell_dirty[r][c] = true;
        dmg_rmin = 0;
        dmg_rmax = (int32_t) rows - 1;
        dmg_cmin = 0;
        dmg_cmax = (int32_t) cols - 1;
        render_dirty();
        flush();
    }

    bool blink_on = true;
    uint32_t blink_ticks = 0;
    uint32_t rain_div = 0;
    uint32_t status_ticks = 0;

    for (;;) {
        ft_ensure();
        sys_ipc_msg_t m;
        int64_t sync_reply = 0;
        int32_t r = sys_ipc_recv_timeout((int64_t) bi.console_ep, &m,
                                         RAIN_TICK_MS);

        if (r == 0) {
            if (m.tag == CONSOLE_SYNC_TAG)
                sync_reply = (int64_t) m.xfer[0];
            else if (!gui_desktop)
                feed_msg(&m);
            while (sys_ipc_recv_nb((int64_t) bi.console_ep, &m) == 0) {
                if (m.tag == CONSOLE_SYNC_TAG)
                    sync_reply = (int64_t) m.xfer[0];
                else if (!gui_desktop)
                    feed_msg(&m);
            }

            if (!gui_desktop) {
                vterm_screen_flush_damage(vs);
                render_dirty();
                blink_on = true;        /* solid while output flows */
                blink_ticks = 0;
                put_cursor(true);
                flush();
            }
            if (sync_reply != 0) {
                sys_ipc_msg_t rep;

                memset(&rep, 0, sizeof(rep));
                sys_ipc_send(sync_reply, &rep);
                sys_handle_close(sync_reply);
            }
        } else {
            if (gui_desktop) {
                if (!(console_desktop && gen9) && !g_wp_ready
                    && (!console_desktop || !gen9) && (rain_div++ & 1) == 0) {
                    rain_tick();
                    flush();
                }
                continue;
            }
            if (console_desktop) {
                if (++status_ticks >= 30) {
                    status_ticks = 0;
                    status_tick();
                }
            } else if ((rain_div++ & 1) == 0) {
                rain_tick();
            }
            blink_ticks++;
            if (blink_ticks >= 500 / RAIN_TICK_MS) {
                blink_ticks = 0;
                blink_on = !blink_on;
                put_cursor(blink_on);
            }
            flush();
        }
    }

    return 0;
}
