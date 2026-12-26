/**
 * @file terminal.c
 * @brief Graphical terminal Wayland client for HanOS.
 * @details Renders libvterm cells with FreeType and attaches to the system tty.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sysfunc.h>
#include <wayland-client.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <vterm.h>
#include "xdg-shell-client-protocol.h"
#include "hanos-appmenu-client-protocol.h"
#include "evdev_ascii.h"
#include "../servers/gpu_rain_font.h"

#define INIT_W 720
#define INIT_H 500
#define FONT_W 8
#define FONT_H 15
#define PAD_X 4
#define PAD_Y 7
#define DEF_FG 0xE6E6E6u
#define DEF_BG 0x1E1E22u

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm_base;
static struct hanos_appmenu_v1 *appmenu;
static struct wl_surface *surf;
static struct xdg_surface *xdg_surf;
static struct xdg_toplevel *xdg_top;
static struct wl_buffer *buf;
static int shm_fd = -1;
static uint32_t *px;
static int buf_size;
static volatile int configured;
static volatile int closed;
static volatile int buf_busy;
static int dirty = 1;
static int term_w = INIT_W, term_h = INIT_H;
static int term_cols, term_rows;
static int pending_w, pending_h, pending_resize;
static uint32_t mods;

static VTerm *vt;
static VTermScreen *vs;
static int cur_row, cur_col;
static bool cursor_visible = true;
static bool cursor_blink = true;

static int64_t tty_ep = -1;
static int64_t tty_out = -1;
static int shell_pid = -1;

static FT_Library g_ft;
static FT_Face g_face;

/** @brief Cached FreeType glyph bitmap and metrics for the terminal. */
struct glyph {
    bool used;
    uint32_t cp;
    int w, h, pitch, left, top, adv;
    uint8_t *bm;
};

#define GLYPH_N 1024
static struct glyph g_gc[GLYPH_N];
static int g_gc_next;

static void reset_tty_defaults(void)
{
    struct termios t;

    memset(&t, 0, sizeof(t));
    t.c_iflag = ICRNL | IXON;
    t.c_oflag = OPOST | ONLCR;
    t.c_cflag = 0x00bf;
    t.c_lflag = ICANON | ECHO | ISIG;
    t.c_cc[VINTR] = 3;
    t.c_cc[VQUIT] = 28;
    t.c_cc[VERASE] = 127;
    t.c_cc[VKILL] = 21;
    t.c_cc[VEOF] = 4;
    t.c_cc[VTIME] = 0;
    t.c_cc[VMIN] = 1;
    tcsetattr(0, TCSANOW, &t);
}

static void slog(const char *s)
{
    sys_serial_write(s, strlen(s));
}

static uint32_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t) (ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void tty_send(uint64_t tag, uint64_t w0, uint64_t w1)
{
    if (tty_ep < 0)
        return;
    sys_ipc_msg_t m;

    memset(&m, 0, sizeof(m));
    m.tag = tag;
    m.words[0] = w0;
    m.words[1] = w1;
    sys_ipc_send(tty_ep, &m);
}

static const uint32_t ansi16[16] = {
    0x1C1C1E, 0xE05555, 0x6FCF7F, 0xE5C07B,
    0x61AFEF, 0xC678DD, 0x56B6C2, 0xD0D0D0,
    0x5C6370, 0xFF6B6B, 0x98C379, 0xFFD866,
    0x7CC4FF, 0xD79BFF, 0x7FDBE5, 0xFFFFFF
};

static uint32_t color_of(const VTermColor *c, uint32_t def, bool is_fg)
{
    if ((is_fg && VTERM_COLOR_IS_DEFAULT_FG(c))
        || (!is_fg && VTERM_COLOR_IS_DEFAULT_BG(c)))
        return def;
    if (VTERM_COLOR_IS_INDEXED(c) && c->indexed.idx < 16)
        return ansi16[c->indexed.idx];
    VTermColor t = *c;

    vterm_screen_convert_color_to_rgb(vs, &t);
    if (VTERM_COLOR_IS_RGB(&t))
        return ((uint32_t) t.rgb.red << 16) | ((uint32_t) t.rgb.green << 8)
            | (uint32_t) t.rgb.blue;
    return def;
}

static void put_px(int x, int y, uint32_t rgb)
{
    if (x < 0 || x >= term_w || y < 0 || y >= term_h)
        return;
    px[y * term_w + x] = 0xFF000000u | (rgb & 0xFFFFFFu);
}

static void fill_rect(int x, int y, int w, int h, uint32_t rgb)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            put_px(x + i, y + j, rgb);
}

static uint32_t blend_rgb(uint32_t fg, uint32_t bg, uint32_t cov)
{
    uint32_t r = (((fg >> 16) & 0xff) * cov
                  + ((bg >> 16) & 0xff) * (255 - cov)) / 255;
    uint32_t g = (((fg >> 8) & 0xff) * cov
                  + ((bg >> 8) & 0xff) * (255 - cov)) / 255;
    uint32_t b = ((fg & 0xff) * cov + (bg & 0xff) * (255 - cov)) / 255;

    return (r << 16) | (g << 8) | b;
}

static struct glyph *glyph_get(uint32_t cp)
{
    for (int i = 0; i < GLYPH_N; i++)
        if (g_gc[i].used && g_gc[i].cp == cp)
            return &g_gc[i];
    if (g_face == NULL)
        return NULL;
    if (FT_Set_Pixel_Sizes(g_face, 0, FONT_H - 2) != 0)
        return NULL;
    int flags = FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL;

    if (FT_Load_Char(g_face, cp, flags) != 0)
        return NULL;
    FT_GlyphSlot g = g_face->glyph;
    FT_Bitmap *bm = &g->bitmap;
    struct glyph *e = &g_gc[g_gc_next];

    g_gc_next = (g_gc_next + 1) % GLYPH_N;
    if (e->used && e->bm != NULL)
        free(e->bm);
    e->used = true;
    e->cp = cp;
    e->w = (int) bm->width;
    e->h = (int) bm->rows;
    e->pitch = (int) bm->pitch;
    e->left = g->bitmap_left;
    e->top = g->bitmap_top;
    e->adv = g->advance.x >> 6;
    e->bm = NULL;
    if (bm->pixel_mode == FT_PIXEL_MODE_GRAY && e->w > 0 && e->h > 0
        && e->pitch > 0 && bm->buffer != NULL) {
        size_t sz = (size_t) e->pitch * (size_t) e->h;

        e->bm = malloc(sz);
        if (e->bm != NULL)
            memcpy(e->bm, bm->buffer, sz);
    }
    return e;
}

static void draw_cell(int row, int col, uint32_t cp, int width,
                      uint32_t fg, uint32_t bg)
{
    int x = PAD_X + col * FONT_W;
    int y = PAD_Y + row * FONT_H;
    int w = width * FONT_W;

    fill_rect(x, y, w, FONT_H, bg);
    if (cp < 0x20)
        return;
    struct glyph *e = glyph_get(cp);

    if (e != NULL && e->bm != NULL) {
        int gx = x + e->left;
        int gy = y + (FONT_H - 3) - e->top;

        for (int ty = 0; ty < e->h; ty++)
            for (int tx = 0; tx < e->w; tx++) {
                uint32_t cov = e->bm[ty * e->pitch + tx];

                if (cov)
                    put_px(gx + tx, gy + ty, blend_rgb(fg, bg, cov));
            }
        return;
    }
    if (cp < 0x7f) {
        const unsigned char *g = gpu_font_ascii[cp - 0x20];

        for (int gy = 0; gy < GPU_FONT_H && gy < FONT_H; gy++)
            for (int gx = 0; gx < GPU_FONT_W && gx < w; gx++)
                if (g[gy] & (0x80 >> gx))
                    put_px(x + gx, y + gy, fg);
    }
}

static int on_damage(VTermRect rect, void *user)
{
    (void) rect; (void) user;
    dirty = 1;
    return 1;
}

static int on_movecursor(VTermPos pos, VTermPos oldpos, int visible, void *user)
{
    (void) oldpos; (void) user;
    cur_row = pos.row;
    cur_col = pos.col;
    if (visible >= 0)
        cursor_visible = visible != 0;
    return 1;
}

static int on_settermprop(VTermProp prop, VTermValue *val, void *user)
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

static int on_sb_pushline(int cols_a, const VTermScreenCell *cells, void *user)
{
    (void) cols_a; (void) cells; (void) user;
    return 0;
}

static int on_sb_popline(int cols_a, VTermScreenCell *cells, void *user)
{
    (void) cols_a; (void) cells; (void) user;
    return 0;
}

static void paint(void)
{
    fill_rect(0, 0, term_w, term_h, DEF_BG);
    for (int r = 0; r < term_rows; r++) {
        for (int c = 0; c < term_cols; c++) {
            VTermPos pos = { r, c };
            VTermScreenCell cell;

            if (!vterm_screen_get_cell(vs, pos, &cell)) {
                fill_rect(PAD_X + c * FONT_W, PAD_Y + r * FONT_H,
                          FONT_W, FONT_H, DEF_BG);
                continue;
            }
            uint32_t fg = color_of(&cell.fg, DEF_FG, true);
            uint32_t bg = color_of(&cell.bg, DEF_BG, false);

            if (cell.attrs.reverse) {
                uint32_t t = fg;

                fg = bg;
                bg = t;
            }
            if (cell.attrs.conceal)
                fg = bg;
            bool invert = cursor_visible && cursor_blink
                && r == cur_row && c == cur_col;

            if (invert) {
                uint32_t t = fg;

                fg = bg;
                bg = t;
            }
            if (cell.width == 0) {
                fill_rect(PAD_X + c * FONT_W, PAD_Y + r * FONT_H,
                          FONT_W, FONT_H, bg);
                continue;
            }
            int cw = cell.width > 1 ? 2 : 1;

            draw_cell(r, c, cell.chars[0], cw, fg, bg);
        }
    }
}

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial)
{
    (void) d;
    xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void xs_configure(void *d, struct xdg_surface *s, uint32_t serial)
{
    (void) d;
    xdg_surface_ack_configure(s, serial);
    configured = 1;
}

static const struct xdg_surface_listener xs_listener = { xs_configure };

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h,
                          struct wl_array *states)
{
    (void) d; (void) t; (void) states;
    if (w > 0 && h > 0) {
        pending_w = w;
        pending_h = h;
        pending_resize = 1;
    }
}

static void top_close(void *d, struct xdg_toplevel *t)
{
    (void) d; (void) t;
    closed = 1;
}

static void top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h)
{
    (void) d; (void) t; (void) w; (void) h;
}

static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c)
{
    (void) d; (void) t; (void) c;
}

static const struct xdg_toplevel_listener top_listener = {
    top_configure, top_close, top_bounds, top_caps
};

static void buf_rel(void *d, struct wl_buffer *b)
{
    (void) d; (void) b;
    buf_busy = 0;
}

static const struct wl_buffer_listener bl = { buf_rel };

static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd,
                      uint32_t size)
{
    (void) d; (void) k; (void) fmt; (void) size;
    if (fd >= 0 && (dpy == NULL || fd != wl_display_get_fd(dpy)))
        close(fd);
}

static void kb_enter(void *d, struct wl_keyboard *k, uint32_t s,
                     struct wl_surface *sf, struct wl_array *keys)
{
    (void) d; (void) k; (void) s; (void) sf; (void) keys;
    slog("terminal: focused\n");
}

static void kb_leave(void *d, struct wl_keyboard *k, uint32_t s,
                     struct wl_surface *sf)
{
    (void) d; (void) k; (void) s; (void) sf;
}

static void kb_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t,
                   uint32_t key, uint32_t st)
{
    (void) d; (void) k; (void) s; (void) t; (void) key; (void) st;
}

static void kb_mod(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a,
                   uint32_t b, uint32_t c, uint32_t g)
{
    (void) d; (void) k; (void) s;
    mods = a;
    (void) b; (void) c; (void) g;
}

static void kb_rep(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay)
{
    (void) d; (void) k; (void) rate; (void) delay;
}

static const struct wl_keyboard_listener kbl = {
    kb_keymap, kb_enter, kb_leave, kb_key, kb_mod, kb_rep
};

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
    (void) d;
    if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
        struct wl_keyboard *kb = wl_seat_get_keyboard(s);

        wl_keyboard_add_listener(kb, &kbl, NULL);
    }
}

static void seat_name(void *d, struct wl_seat *s, const char *n)
{
    (void) d; (void) s; (void) n;
}

static const struct wl_seat_listener sl = { seat_caps, seat_name };

static void menu_activated(void *d, struct hanos_menu_v1 *m, uint32_t id)
{
    (void) d; (void) m;
    if (id == 11 || id == 30) {
        closed = 1;
    } else if (id == 20) {
        if (vt != NULL && vs != NULL) {
            vterm_input_write(vt, "\x1b[2J\x1b[H", 7);
            vterm_screen_flush_damage(vs);
            dirty = 1;
        }
        tty_send(TTY_INJECT, 0x0c, 0);
    }
}

static const struct hanos_menu_v1_listener menu_listener = { menu_activated };

static void g(void *d, struct wl_registry *r, uint32_t name, const char *iface,
              uint32_t v)
{
    (void) d; (void) v;
    if (!strcmp(iface, wl_compositor_interface.name))
        comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_seat_interface.name))
        seat = wl_registry_bind(r, name, &wl_seat_interface, 7);
    else if (!strcmp(iface, xdg_wm_base_interface.name))
        wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
    else if (!strcmp(iface, hanos_appmenu_v1_interface.name))
        appmenu = wl_registry_bind(r, name, &hanos_appmenu_v1_interface, 1);
}

static void rm(void *d, struct wl_registry *r, uint32_t n)
{
    (void) d; (void) r; (void) n;
}

static const struct wl_registry_listener rl = { g, rm };

static const char *pick_shell(void)
{
    if (access("/bin/bash", X_OK) == 0)
        return "/bin/bash";
    if (access("/data/bin/bash", X_OK) == 0)
        return "/data/bin/bash";
    return "/bin/hansh";
}

static void spawn_shell(void)
{
    int32_t pid = sys_fork();

    if (pid == 0) {
        int wfd = wl_display_get_fd(dpy);

        if (wfd > 2)
            close(wfd);
        if (shm_fd > 2)
            close(shm_fd);
        close(0);
        close(1);
        close(2);
        if (chdir("/data/root") != 0)
            chdir("/root");
        setenv("HOME", "/data/root", 1);
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("PATH", "/bin:/usr/bin", 1);
        const char *sh = pick_shell();
        char *av[3] = { (char *) sh, NULL, NULL };

        if (strstr(sh, "bash") != NULL)
            av[1] = (char *) "-i";
        sys_exec(sh, av);
        sys_exit(127);
    }
    shell_pid = (int) pid;
}

static int make_buffer(int w, int h)
{
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("terminal", 0);

    if (fd < 0 || ftruncate(fd, size) != 0)
        return -1;
    uint32_t *p = mmap(0, (size_t) size, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, 0);

    if (p == MAP_FAILED) {
        close(fd);
        return -1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                                    WL_SHM_FORMAT_ARGB8888);

    wl_shm_pool_destroy(pool);
    if (b == NULL) {
        munmap(p, (size_t) size);
        close(fd);
        return -1;
    }
    wl_buffer_add_listener(b, &bl, NULL);
    if (px != NULL && buf_size > 0)
        munmap(px, (size_t) buf_size);
    if (buf != NULL)
        wl_buffer_destroy(buf);
    if (shm_fd >= 0)
        close(shm_fd);
    buf = b;
    px = p;
    shm_fd = fd;
    buf_size = size;
    buf_busy = 0;
    return 0;
}

static void apply_resize(int w, int h)
{
    if (w < 120)
        w = 120;
    if (h < 80)
        h = 80;
    term_w = w;
    term_h = h;
    term_cols = (term_w - PAD_X * 2) / FONT_W;
    term_rows = (term_h - PAD_Y * 2) / FONT_H;
    if (term_cols < 1)
        term_cols = 1;
    if (term_rows < 1)
        term_rows = 1;
    if (vt != NULL)
        vterm_set_size(vt, term_rows, term_cols);
    struct winsize ws = { (unsigned short) term_rows,
        (unsigned short) term_cols, 0, 0 };

    ioctl(0, TIOCSWINSZ, &ws);
    if (shell_pid > 0)
        kill(shell_pid, SIGWINCH);
    if (make_buffer(term_w, term_h) != 0) {
        slog("terminal: resize FAIL\n");
        closed = 1;
        return;
    }
    dirty = 1;
}

static void commit_frame(void)
{
    if (!buf || buf_busy || vs == NULL)
        return;
    dirty = 0;
    paint();
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, term_w, term_h);
    buf_busy = 1;
    wl_surface_commit(surf);
    wl_display_flush(dpy);
}

static uint8_t tty_prev = '\n';

static void tty_handle_msg(const sys_ipc_msg_t * m)
{
    if (m->tag != TTY_OUT_DATA)
        return;
    uint64_t n = m->words[5];
    uint8_t raw[40], out[80];
    int o = 0;

    if (n > 40)
        n = 40;
    for (uint64_t i = 0; i < n; i++)
        raw[i] = (uint8_t) (m->words[i / 8] >> ((i % 8) * 8));
    sys_serial_write((const char *) raw, n);
    for (uint64_t i = 0; i < n; i++) {
        uint8_t c = raw[i];

        if (c == '\n' && tty_prev != '\r')
            out[o++] = '\r';
        out[o++] = c;
        tty_prev = c;
    }
    if (o > 0 && vt != NULL) {
        vterm_input_write(vt, (const char *) out, (size_t) o);
        vterm_screen_flush_damage(vs);
        dirty = 1;
    }
}

static void tty_drain(void)
{
    if (tty_out < 0)
        return;
    for (int budget = 64; budget > 0; budget--) {
        sys_ipc_msg_t m;

        if (sys_ipc_recv_timeout(tty_out, &m, 0) != 0)
            break;
        tty_handle_msg(&m);
    }
}

int main(void)
{
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    for (int i = 0; i < 600 && dpy == NULL; i++) {
        dpy = wl_display_connect("/tmp/wl0");
        if (dpy == NULL)
            usleep(50 * 1000);
    }
    if (dpy == NULL) {
        slog("terminal: connect FAIL\n");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);

    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(dpy);
    if (comp == NULL || shm == NULL || wm_base == NULL) {
        slog("terminal: globals FAIL\n");
        return 1;
    }
    if (seat != NULL)
        wl_seat_add_listener(seat, &sl, NULL);
    xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
    wl_display_roundtrip(dpy);

    surf = wl_compositor_create_surface(comp);
    xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, surf);
    xdg_surface_add_listener(xdg_surf, &xs_listener, NULL);
    xdg_top = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(xdg_top, &top_listener, NULL);
    xdg_toplevel_set_title(xdg_top, "Terminal");
    xdg_toplevel_set_app_id(xdg_top, "terminal");
    if (appmenu != NULL) {
        struct hanos_menu_v1 *menu = hanos_appmenu_v1_get_menu(appmenu, surf);

        hanos_menu_v1_add_listener(menu, &menu_listener, NULL);
        hanos_menu_v1_set_title(menu, "Terminal");
        hanos_menu_v1_add_menu(menu, "Shell");
        hanos_menu_v1_add_item(menu, 11, "Close Window");
        hanos_menu_v1_add_menu(menu, "Edit");
        hanos_menu_v1_add_item(menu, 20, "Clear");
        hanos_menu_v1_add_menu(menu, "Terminal");
        hanos_menu_v1_add_item(menu, 30, "Quit");
        hanos_menu_v1_commit(menu);
    }
    wl_surface_commit(surf);
    wl_display_flush(dpy);
    for (int i = 0; i < 600 && !configured; i++) {
        struct pollfd p = {.fd = wl_display_get_fd(dpy), .events = POLLIN };

        if (poll(&p, 1, 50) > 0)
            wl_display_dispatch(dpy);
    }
    if (!configured) {
        slog("terminal: configure FAIL\n");
        return 1;
    }

    if (FT_Init_FreeType(&g_ft) == 0) {
        if (FT_New_Face(g_ft, "/usr/share/fonts/JetBrainsMono.ttf", 0,
                        &g_face) != 0
            && FT_New_Face(g_ft, "/data/usr/share/fonts/JetBrainsMono.ttf", 0,
                           &g_face) != 0)
            g_face = NULL;
    }
    term_cols = (term_w - PAD_X * 2) / FONT_W;
    term_rows = (term_h - PAD_Y * 2) / FONT_H;
    struct winsize ws = { (unsigned short) term_rows,
        (unsigned short) term_cols, 0, 0 };

    ioctl(0, TIOCSWINSZ, &ws);
    vt = vterm_new(term_rows, term_cols);
    if (vt != NULL) {
        vterm_set_utf8(vt, 1);
        vs = vterm_obtain_screen(vt);
    }
    if (vs == NULL) {
        slog("terminal: vterm FAIL\n");
        return 1;
    }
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
    if (make_buffer(term_w, term_h) != 0) {
        slog("terminal: buffer FAIL\n");
        return 1;
    }
    tty_ep = sys_service_endpoint(6);
    if (tty_ep >= 0) {
        tty_out = sys_ep_create();
        if (tty_out >= 0) {
            int64_t sh = sys_handle_dup(tty_out);
            sys_ipc_msg_t m;

            memset(&m, 0, sizeof(m));
            m.tag = TTY_OUT_SUBSCRIBE;
            m.xfer[0] = (uint64_t) sh;
            m.xfer_count = 1;
            sys_ipc_send(tty_ep, &m);
        }
        tty_send(TTY_FLUSH, 0, 0);
    }
    slog("terminal: ready\n");
    dirty = 1;
    commit_frame();
    reset_tty_defaults();
    spawn_shell();
    uint32_t last_blink = now_ms();

    for (;;) {
        if (closed)
            break;
        uint32_t now = now_ms();

        if (now - last_blink >= 530) {
            last_blink = now;
            cursor_blink = !cursor_blink;
            dirty = 1;
        }
        if (configured && pending_resize && !buf_busy) {
            pending_resize = 0;
            apply_resize(pending_w, pending_h);
        }
        tty_drain();
        if (dirty && !buf_busy)
            commit_frame();
        if (!buf_busy)
            wl_display_flush(dpy);
        struct pollfd p = {.fd = wl_display_get_fd(dpy), .events = POLLIN };

        if (poll(&p, 1, 0) > 0) {
            if (wl_display_dispatch(dpy) < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
        } else if (wl_display_dispatch_pending(dpy) < 0) {
            break;
        }
        if (dirty || buf_busy) {
            if (poll(&p, 1, 2) > 0 && wl_display_dispatch(dpy) < 0)
                break;
        } else if (tty_out >= 0) {
            sys_ipc_msg_t m;

            if (sys_ipc_recv_timeout(tty_out, &m, 16) == 0)
                tty_handle_msg(&m);
        } else if (poll(&p, 1, 16) > 0
                   && wl_display_dispatch(dpy) < 0) {
            break;
        }
    }
    tty_send(TTY_SETMODE, 1, 1);
    if (shell_pid > 0)
        kill(shell_pid, 9);
    if (shm_fd >= 0)
        close(shm_fd);
    if (dpy != NULL)
        wl_display_disconnect(dpy);
    return 0;
}
