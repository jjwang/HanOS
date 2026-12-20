/**
 * @file minesweeper.c
 * @brief Graphical Minesweeper client for HanOS.
 * @details Standard xdg-shell wayland client with shm rendering and menus.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <sys/mman.h>
#include <sysfunc.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "hanos-appmenu-client-protocol.h"
#include "../servers/gpu_rain_font.h"

#define INIT_W 360
#define INIT_H 400
#define HEADER_H 46
static int win_w = INIT_W, win_h = INIT_H;
#define MAXB 16

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm_base;
static struct hanos_appmenu_v1 *appmenu;
static struct wl_surface *surf;
static struct xdg_surface *xdg_surf;
static struct xdg_toplevel *xdg_top;
static struct wl_pointer *ptr;
static struct wl_buffer *buf;
static int shm_fd = -1;
static uint32_t *px;
static volatile int configured;
static volatile int closed;
static volatile int buf_busy;
static int pending_w, pending_h, pending_resize;
static int dirty = 1;

static int cols = 9, rows = 9, nmines = 10, level;
static uint8_t mine[MAXB][MAXB], open_cell[MAXB][MAXB];
static uint8_t flag[MAXB][MAXB], adj[MAXB][MAXB];
static bool placed, over, won, result_dialog;
static int opened, lost_r = -1, lost_c = -1;
static int cell = 32, board_x, board_y;
static int ptr_x = INIT_W / 2, ptr_y = INIT_H / 2;
static void new_button_rect(int *bx, int *by, int *bw, int *bh);
static void dialog_rect(int *dx, int *dy, int *dw, int *dh);
static void dialog_button_rect(int which, int *bx, int *by, int *bw, int *bh);
static uint32_t rng = 0x12345678;

static void slog(const char *s)
{
    sys_serial_write(s, strlen(s));
}

static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static bool in_board(int r, int c)
{
    return r >= 0 && r < rows && c >= 0 && c < cols;
}

static void layout_board(void)
{
    int avail_w = win_w - 16, avail_h = win_h - HEADER_H - 16;

    cell = avail_w / cols;
    if (avail_h / rows < cell)
        cell = avail_h / rows;
    if (cell > 48)
        cell = 48;
    if (cell < 12)
        cell = 12;
    board_x = (win_w - cell * cols) / 2;
    board_y = HEADER_H + (win_h - HEADER_H - cell * rows) / 2;
}

static void new_game(int lv)
{
    level = lv;
    if (level == 1) {
        rows = cols = 12;
        nmines = 22;
    } else if (level == 2) {
        rows = cols = 16;
        nmines = 40;
    } else {
        rows = cols = 9;
        nmines = 10;
    }
    result_dialog = false;
    memset(mine, 0, sizeof(mine));
    memset(open_cell, 0, sizeof(open_cell));
    memset(flag, 0, sizeof(flag));
    memset(adj, 0, sizeof(adj));
    placed = false;
    over = false;
    won = false;
    opened = 0;
    lost_r = lost_c = -1;
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    rng = (uint32_t) ts.tv_nsec ^ ((uint32_t) ts.tv_sec << 13) ^ 0x9e3779b9u;
    if (rng == 0)
        rng = 1;
    layout_board();
    dirty = 1;
    char b[64];

    snprintf(b, sizeof(b), "minesweeper: new %dx%d %d\n", rows, cols, nmines);
    slog(b);
}

static void count_adj(void)
{
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) {
            int n = 0;

            for (int dr = -1; dr <= 1; dr++)
                for (int dc = -1; dc <= 1; dc++) {
                    if (!dr && !dc)
                        continue;
                    int rr = r + dr, cc = c + dc;

                    if (in_board(rr, cc) && mine[rr][cc])
                        n++;
                }
            adj[r][c] = (uint8_t) n;
        }
}

static void place_mines(int sr, int sc)
{
    int placed_m = 0;

    while (placed_m < nmines) {
        int r = (int) (rnd() % (uint32_t) rows);
        int c = (int) (rnd() % (uint32_t) cols);

        if (r == sr && c == sc)
            continue;
        if (mine[r][c])
            continue;
        mine[r][c] = 1;
        placed_m++;
    }
    placed = true;
    count_adj();
}

static void reveal(int sr, int sc)
{
    if (over || !in_board(sr, sc))
        return;
    if (open_cell[sr][sc] || flag[sr][sc])
        return;
    if (!placed)
        place_mines(sr, sc);
    if (mine[sr][sc]) {
        over = true;
        won = false;
        open_cell[sr][sc] = 1;
        lost_r = sr;
        lost_c = sc;
        slog("minesweeper: lost\n");
        result_dialog = true;
        dirty = 1;
        return;
    }
    int stack_r[MAXB * MAXB], stack_c[MAXB * MAXB], top = 0;

    stack_r[top] = sr;
    stack_c[top] = sc;
    top++;
    while (top > 0) {
        top--;
        int r = stack_r[top], c = stack_c[top];

        if (!in_board(r, c))
            continue;
        if (open_cell[r][c] || flag[r][c] || mine[r][c])
            continue;
        open_cell[r][c] = 1;
        opened++;
        if (adj[r][c] == 0) {
            for (int dr = -1; dr <= 1; dr++)
                for (int dc = -1; dc <= 1; dc++) {
                    if (!dr && !dc)
                        continue;
                    int rr = r + dr, cc = c + dc;

                    if (in_board(rr, cc) && !open_cell[rr][cc]
                        && !flag[rr][cc] && top < MAXB * MAXB) {
                        stack_r[top] = rr;
                        stack_c[top] = cc;
                        top++;
                    }
                }
        }
    }
    if (opened >= rows * cols - nmines) {
        over = true;
        won = true;
        slog("minesweeper: won\n");
        result_dialog = true;
    }
    dirty = 1;
}

static void toggle_flag(int r, int c)
{
    if (over || !in_board(r, c) || open_cell[r][c])
        return;
    flag[r][c] = !flag[r][c];
    dirty = 1;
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
    if (result_dialog) {
        result_dialog = false;
        dirty = 1;
        return;
    }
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

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t s,
                      struct wl_surface *sf, wl_fixed_t x, wl_fixed_t y)
{
    (void) d; (void) p; (void) s; (void) sf;
    ptr_x = wl_fixed_to_int(x);
    ptr_y = wl_fixed_to_int(y);
}

static void ptr_leave(void *d, struct wl_pointer *p, uint32_t s,
                      struct wl_surface *sf)
{
    (void) d; (void) p; (void) s; (void) sf;
}

static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t,
                       wl_fixed_t x, wl_fixed_t y)
{
    (void) d; (void) p; (void) t;
    ptr_x = wl_fixed_to_int(x);
    ptr_y = wl_fixed_to_int(y);
}

static void ptr_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t,
                       uint32_t button, uint32_t state)
{
    (void) d; (void) p; (void) s; (void) t;
    if (state != WL_POINTER_BUTTON_STATE_PRESSED)
        return;
    if (result_dialog) {
        if (button != 0x110)
            return;
        int bx, by, bw, bh;

        dialog_button_rect(0, &bx, &by, &bw, &bh);
        if (ptr_x >= bx && ptr_x < bx + bw && ptr_y >= by
            && ptr_y < by + bh) {
            new_game(level);
            return;
        }
        dialog_button_rect(1, &bx, &by, &bw, &bh);
        if (ptr_x >= bx && ptr_x < bx + bw && ptr_y >= by
            && ptr_y < by + bh) {
            result_dialog = false;
            dirty = 1;
        }
        return;
    }
    if (ptr_y < HEADER_H) {
        int bx, by, bw, bh;

        new_button_rect(&bx, &by, &bw, &bh);
        if (ptr_x >= bx && ptr_x < bx + bw && ptr_y >= by
            && ptr_y < by + bh)
            new_game(level);
        return;
    }
    int bx = ptr_x - board_x, by = ptr_y - board_y;

    if (bx < 0 || by < 0)
        return;
    int c = bx / cell, r = by / cell;

    if (!in_board(r, c))
        return;
    if (button == 0x110)
        reveal(r, c);
    else if (button == 0x111)
        toggle_flag(r, c);
}

static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a,
                     wl_fixed_t v)
{
    (void) d; (void) p; (void) t; (void) a; (void) v;
}

static void ptr_frame(void *d, struct wl_pointer *p)
{
    (void) d; (void) p;
}

static void ptr_axis_source(void *d, struct wl_pointer *p, uint32_t s)
{
    (void) d; (void) p; (void) s;
}

static void ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a)
{
    (void) d; (void) p; (void) t; (void) a;
}

static void ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t a,
                              int32_t v)
{
    (void) d; (void) p; (void) a; (void) v;
}

static void ptr_axis_value120(void *d, struct wl_pointer *p, uint32_t a,
                              int32_t v)
{
    (void) d; (void) p; (void) a; (void) v;
}

static void ptr_axis_rel_dir(void *d, struct wl_pointer *p, uint32_t a,
                             uint32_t dir)
{
    (void) d; (void) p; (void) a; (void) dir;
}

static const struct wl_pointer_listener pl = {
    ptr_enter, ptr_leave, ptr_motion, ptr_button, ptr_axis, ptr_frame,
    ptr_axis_source, ptr_axis_stop, ptr_axis_discrete, ptr_axis_value120,
    ptr_axis_rel_dir
};

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps)
{
    (void) d;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && ptr == NULL) {
        ptr = wl_seat_get_pointer(s);
        wl_pointer_add_listener(ptr, &pl, NULL);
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
    if (id == 10)
        new_game(level);
    else if (id == 11)
        new_game(0);
    else if (id == 12)
        new_game(1);
    else if (id == 13)
        new_game(2);
    else if (id == 30)
        closed = 1;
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

static void put_px(int x, int y, uint32_t c)
{
    if (x < 0 || x >= win_w || y < 0 || y >= win_h)
        return;
    px[y * win_w + x] = c;
}

static void fill_rect(int x, int y, int w, int h, uint32_t c)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            put_px(x + i, y + j, c);
}

static void draw_char(int x, int y, char ch, uint32_t fg)
{
    uint8_t c = (uint8_t) ch;

    if (c < 0x20 || c > 0x7e)
        c = '?';
    const unsigned char *g = gpu_font_ascii[c - 0x20];

    for (int row = 0; row < GPU_FONT_H; row++)
        for (int col = 0; col < GPU_FONT_W; col++)
            if (g[row] & (0x80 >> col))
                put_px(x + col, y + row, fg);
}

static void draw_char_scaled(int x, int y, char ch, uint32_t fg, int scale)
{
    uint8_t c = (uint8_t) ch;

    if (c < 0x20 || c > 0x7e)
        c = '?';
    const unsigned char *g = gpu_font_ascii[c - 0x20];

    for (int row = 0; row < GPU_FONT_H; row++)
        for (int col = 0; col < GPU_FONT_W; col++)
            if (g[row] & (0x80 >> col))
                for (int sy = 0; sy < scale; sy++)
                    for (int sx = 0; sx < scale; sx++)
                        put_px(x + col * scale + sx, y + row * scale + sy,
                               fg);
}

static void draw_text(int x, int y, const char *s, uint32_t fg)
{
    for (int i = 0; s[i]; i++)
        draw_char(x + i * 8, y, s[i], fg);
}

static void draw_text_scaled(int x, int y, const char *s, uint32_t fg,
                             int scale)
{
    for (int i = 0; s[i]; i++)
        draw_char_scaled(x + i * 8 * scale, y, s[i], fg, scale);
}

static void draw_text_centered(int x, int w, int y, const char *s,
                               uint32_t fg, int scale)
{
    int tw = (int) strlen(s) * 8 * scale;

    draw_text_scaled(x + (w - tw) / 2, y, s, fg, scale);
}

static int ui_scale(void)
{
    return win_w >= 560 ? 2 : 1;
}

static void new_button_rect(int *bx, int *by, int *bw, int *bh)
{
    int hs = ui_scale();

    *bw = 3 * 8 * hs + 18;
    *bh = GPU_FONT_H * hs + 8;
    *bx = win_w - *bw - 10;
    *by = (HEADER_H - *bh) / 2;
}

static void draw_circle(int cx, int cy, int r, uint32_t c)
{
    for (int y = -r; y <= r; y++)
        for (int x = -r; x <= r; x++)
            if (x * x + y * y <= r * r)
                put_px(cx + x, cy + y, c);
}

static const char *const mine_bmp[16] = {
    "................",
    ".......##.......",
    ".......##.......",
    "...#...##...#...",
    "....#.####.#....",
    ".....#o####.....",
    "....#ooo####....",
    ".#####o########.",
    ".##############.",
    "....########....",
    ".....######.....",
    "....#.####.#....",
    "...#...##...#...",
    ".......##.......",
    ".......##.......",
    "................",
};

/* Classic Minesweeper mine: black spiked ball with a white shine. */
static void draw_mine(int x, int y, int sz, uint32_t bg)
{
    int size = sz - 2;
    int ox = x + 1, oy = y + 1;

    if (size < 8)
        size = 8;
    for (int ty = 0; ty < size; ty++) {
        int sy = ty * 16 / size;

        for (int tx = 0; tx < size; tx++) {
            int sx = tx * 16 / size;
            char c = mine_bmp[sy][sx];

            if (c == '#')
                put_px(ox + tx, oy + ty, 0xFF101010);
            else if (c == 'o')
                put_px(ox + tx, oy + ty, 0xFFF4F6FA);
        }
    }
    (void) bg;
}

static void draw_flag(int x, int y, int sz)
{
    int cx = x + sz / 2, cy = y + sz / 2;
    int top = cy - sz / 4, bot = cy + sz / 3;

    for (int yy = top; yy <= bot; yy++)
        put_px(cx - 1, yy, 0xFF444A54);
    for (int row = 0; row < sz / 3; row++) {
        int len = sz / 3 - row / 2;

        for (int k = 0; k < len; k++)
            put_px(cx + k, top + row, 0xFFE5484D);
    }
    for (int k = -sz / 5; k <= sz / 5; k++)
        put_px(cx + k, bot, 0xFF444A54);
}

static void draw_cross(int x, int y, int sz)
{
    for (int k = 0; k < sz; k++) {
        put_px(x + k, y + k, 0xFFD83A3A);
        put_px(x + k, y + sz / 2, 0xFFD83A3A);
        put_px(x + sz - 1 - k, y + k, 0xFFD83A3A);
    }
}

static void dialog_rect(int *dx, int *dy, int *dw, int *dh)
{
    int w = win_w - 40, h = 150;

    if (w > 320)
        w = 320;
    if (w < 200)
        w = 200;
    if (h > win_h - 40)
        h = win_h - 40;
    if (h < 120)
        h = 120;
    *dx = (win_w - w) / 2;
    *dy = (win_h - h) / 2;
    *dw = w;
    *dh = h;
}

static void dialog_button_rect(int which, int *bx, int *by, int *bw, int *bh)
{
    int dx, dy, dw, dh;

    dialog_rect(&dx, &dy, &dw, &dh);
    *bw = (dw - 36) / 2;
    *bh = 32;
    *bx = (which == 0) ? dx + 12 : dx + 24 + *bw;
    *by = dy + dh - *bh - 12;
}

static void paint(void)
{
    fill_rect(0, 0, win_w, win_h, 0xFF1D2026);
    fill_rect(0, 0, win_w, HEADER_H, 0xFF272B33);
    char buf[64];
    int flags = 0;

    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++)
            flags += flag[r][c] ? 1 : 0;
    int hs = ui_scale();
    int hy = (HEADER_H - GPU_FONT_H * hs) / 2;

    snprintf(buf, sizeof(buf), "Mines %d", nmines - flags);
    draw_text_scaled(12, hy, buf, 0xFFE8ECF2, hs);
    if (won) {
        const char *msg = "Won";
        int tw = (int) strlen(msg) * 8 * hs;

        draw_text_scaled((win_w - tw) / 2, hy, msg, 0xFF6FCF7F, hs);
    } else if (over) {
        const char *msg = "Lost";
        int tw = (int) strlen(msg) * 8 * hs;

        draw_text_scaled((win_w - tw) / 2, hy, msg, 0xFFE5484D, hs);
    }
    int bx, by, bw, bh;

    new_button_rect(&bx, &by, &bw, &bh);
    fill_rect(bx, by, bw, bh, over ? 0xFF0A84FF : 0xFF3A4150);
    fill_rect(bx + 1, by + 1, bw - 2, bh - 2,
              over ? 0xFF2F9BFF : 0xFF484F60);
    draw_text_scaled(bx + 9, by + 4, "New", 0xFFFFFFFF, hs);
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) {
            int x = board_x + c * cell, y = board_y + r * cell;
            bool shown = open_cell[r][c] || (over && mine[r][c]);

            if (!shown) {
                fill_rect(x + 1, y + 1, cell - 2, cell - 2, 0xFF565D6A);
                fill_rect(x + 2, y + 2, cell - 4, cell - 4, 0xFF7C8594);
                if (flag[r][c]) {
                    draw_flag(x, y, cell);
                    if (over && !won && !mine[r][c])
                        draw_cross(x + cell / 4, y + cell / 4, cell / 2);
                }
                continue;
            }
            uint32_t bg = 0xFF2F343D;

            if (mine[r][c] && over && !won && r == lost_r && c == lost_c)
                bg = 0xFFD83A3A;
            fill_rect(x + 1, y + 1, cell - 2, cell - 2, bg);
            if (mine[r][c]) {
                draw_mine(x, y, cell, bg);
                continue;
            }
            int n = adj[r][c];

            if (n > 0) {
                uint32_t col = 0xFF9FC3FF;

                if (n == 1) col = 0xFF7FB2FF;
                else if (n == 2) col = 0xFF6FD08C;
                else if (n == 3) col = 0xFFE58484;
                else if (n == 4) col = 0xFFC38CE0;
                else if (n == 5) col = 0xFFE2A36F;
                else col = 0xFFE8D47A;
                char nb[2] = { (char) ('0' + n), 0 };
                int ns = cell >= 40 ? 3 : (cell >= 26 ? 2 : 1);
                int gx = x + (cell - 8 * ns) / 2;
                int gy = y + (cell - GPU_FONT_H * ns) / 2;

                draw_text_scaled(gx, gy, nb, col, ns);
            }
        }
    if (result_dialog) {
        int dx, dy, dw, dh, bx, by, bw, bh;
        const char *title = won ? "You Won!" : "Game Over";

        dialog_rect(&dx, &dy, &dw, &dh);
        fill_rect(dx - 6, dy - 6, dw + 12, dh + 12, 0xFF0E1117);
        fill_rect(dx, dy, dw, dh, 0xFF2C323F);
        fill_rect(dx, dy, dw, 1, 0xFF4A5262);
        draw_text_centered(dx, dw, dy + 20, title,
                           won ? 0xFF6FCF7F : 0xFFE5484D, 1);
        draw_text_centered(dx, dw, dy + 48, "Minesweeper",
                           0xFFB8C0CC, 1);
        dialog_button_rect(0, &bx, &by, &bw, &bh);
        fill_rect(bx, by, bw, bh, 0xFF0A84FF);
        fill_rect(bx + 1, by + 1, bw - 2, bh - 2, 0xFF2F9BFF);
        draw_text_centered(bx, bw, by + 9, "New Game", 0xFFFFFFFF, 1);
        dialog_button_rect(1, &bx, &by, &bw, &bh);
        fill_rect(bx, by, bw, bh, 0xFF4A5262);
        fill_rect(bx + 1, by + 1, bw - 2, bh - 2, 0xFF5A6475);
        draw_text_centered(bx, bw, by + 9, "Close", 0xFFFFFFFF, 1);
    }
}

static int old_size_cache;

static int make_buffer(int w, int h)
{
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("minesweeper", 0);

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
    if (px != NULL && shm_fd >= 0 && buf != NULL) {
        /* Old mapping is replaced; the old buffer was released. */
        munmap(px, (size_t) old_size_cache);
    }
    if (buf != NULL)
        wl_buffer_destroy(buf);
    if (shm_fd >= 0)
        close(shm_fd);
    buf = b;
    px = p;
    shm_fd = fd;
    old_size_cache = size;
    buf_busy = 0;
    return 0;
}

static void apply_resize(int w, int h)
{
    if (w < 240)
        w = 240;
    if (h < 280)
        h = 280;
    win_w = w;
    win_h = h;
    layout_board();
    if (make_buffer(win_w, win_h) != 0) {
        slog("minesweeper: resize FAIL\n");
        closed = 1;
        return;
    }
    dirty = 1;
}

static void commit_frame(void)
{
    if (!buf || buf_busy)
        return;
    dirty = 0;
    paint();
    wl_surface_attach(surf, buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, win_w, win_h);
    buf_busy = 1;
    wl_surface_commit(surf);
    wl_display_flush(dpy);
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
        slog("minesweeper: connect FAIL\n");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);

    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(dpy);
    if (comp == NULL || shm == NULL || wm_base == NULL) {
        slog("minesweeper: globals FAIL\n");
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
    xdg_toplevel_set_title(xdg_top, "Minesweeper");
    xdg_toplevel_set_app_id(xdg_top, "minesweeper");
    if (appmenu != NULL) {
        struct hanos_menu_v1 *menu = hanos_appmenu_v1_get_menu(appmenu, surf);

        hanos_menu_v1_add_listener(menu, &menu_listener, NULL);
        hanos_menu_v1_set_title(menu, "Minesweeper");
        hanos_menu_v1_add_menu(menu, "Game");
        hanos_menu_v1_add_item(menu, 10, "New Game");
        hanos_menu_v1_add_item(menu, 30, "Quit");
        hanos_menu_v1_add_menu(menu, "Level");
        hanos_menu_v1_add_item(menu, 11, "Beginner");
        hanos_menu_v1_add_item(menu, 12, "Intermediate");
        hanos_menu_v1_add_item(menu, 13, "Expert");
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
        slog("minesweeper: configure FAIL\n");
        return 1;
    }

    if (make_buffer(win_w, win_h) != 0) {
        slog("minesweeper: buffer FAIL\n");
        return 1;
    }
    new_game(0);
    slog("minesweeper: ready\n");

    for (;;) {
        if (closed)
            break;
        if (configured && pending_resize && !buf_busy) {
            pending_resize = 0;
            apply_resize(pending_w, pending_h);
        }
        if (dirty && !buf_busy)
            commit_frame();
        if (!buf_busy)
            wl_display_flush(dpy);
        struct pollfd p = {.fd = wl_display_get_fd(dpy), .events = POLLIN };
        int pr = poll(&p, 1, 30);

        if (pr > 0 && wl_display_dispatch(dpy) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (wl_display_dispatch_pending(dpy) < 0)
            break;
    }
    if (shm_fd >= 0)
        close(shm_fd);
    return 0;
}
