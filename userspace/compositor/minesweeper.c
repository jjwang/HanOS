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
#include "evdev_ascii.h"
#include <ft2build.h>
#include FT_FREETYPE_H

#define INIT_W 360
#define INIT_H 400
#define HEADER_H 46
#define GPU_FONT_H 14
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
static bool g_zh;
static void slog(const char *s);
static const char *tr(const char *en, const char *zh) { return g_zh ? zh : en; }

static FT_Library g_ft;
static FT_Face g_face;
static FT_Face g_cjk;

struct mglyph {
    bool used;
    FT_Face face;
    uint32_t cp;
    int px;
    int w, h, pitch, left, top, adv;
    uint8_t *bm;
};

#define MGLYPH_N 512
static struct mglyph g_glyphs[MGLYPH_N];
static int g_glyph_next;

static void font_init(void)
{
    if (FT_Init_FreeType(&g_ft) != 0)
        return;
    if (FT_New_Face(g_ft, "/usr/share/fonts/Inter.ttf", 0, &g_face) != 0
        && FT_New_Face(g_ft, "/data/usr/share/fonts/Inter.ttf", 0,
                       &g_face) != 0)
        g_face = NULL;
    if (FT_New_Face(g_ft, "/data/usr/share/fonts/NotoSansSC.ttf", 0,
                    &g_cjk) != 0
        && FT_New_Face(g_ft, "/usr/share/fonts/NotoSansSC.ttf", 0,
                       &g_cjk) != 0)
        g_cjk = NULL;
}

static uint32_t utf8_next(const char **ps)
{
    const uint8_t *p = (const uint8_t *) *ps;
    uint32_t c = *p++;

    if (c >= 0x80) {
        if ((c & 0xE0) == 0xC0)
            c = ((c & 0x1F) << 6) | (*p++ & 0x3F);
        else if ((c & 0xF0) == 0xE0) {
            c = ((c & 0x0F) << 12) | ((*p++ & 0x3F) << 6);
            c |= *p++ & 0x3F;
        } else if ((c & 0xF8) == 0xF0) {
            c = ((c & 0x07) << 18) | ((*p++ & 0x3F) << 12);
            c |= (*p++ & 0x3F) << 6;
            c |= *p++ & 0x3F;
        } else {
            c = 0xFFFD;
        }
    }
    *ps = (const char *) p;
    return c;
}

static FT_Face face_for(uint32_t cp)
{
    if ((cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0x3000 && cp <= 0x30FF)
        || (cp >= 0xFF00 && cp <= 0xFFEF))
        return g_cjk != NULL ? g_cjk : g_face;
    return g_face != NULL ? g_face : g_cjk;
}

static struct mglyph *glyph_get(uint32_t cp, int px)
{
    for (int i = 0; i < MGLYPH_N; i++)
        if (g_glyphs[i].used && g_glyphs[i].cp == cp
            && g_glyphs[i].px == px)
            return &g_glyphs[i];
    FT_Face f = face_for(cp);

    if (f == NULL)
        return NULL;
    if (FT_Set_Pixel_Sizes(f, 0, (FT_UInt) px) != 0)
        return NULL;
    if (FT_Load_Char(f, cp, FT_LOAD_RENDER) != 0)
        return NULL;
    FT_GlyphSlot g = f->glyph;
    FT_Bitmap *bm = &g->bitmap;
    struct mglyph *e = &g_glyphs[g_glyph_next];

    g_glyph_next = (g_glyph_next + 1) % MGLYPH_N;
    if (e->used && e->bm != NULL)
        free(e->bm);
    e->used = true;
    e->face = f;
    e->cp = cp;
    e->px = px;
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

static void put_px_blend(int x, int y, uint32_t fg, uint32_t cov)
{
    if (x < 0 || x >= win_w || y < 0 || y >= win_h || cov == 0)
        return;
    uint32_t bg = px[y * win_w + x];
    uint32_t r = (((fg >> 16) & 0xff) * cov
                  + ((bg >> 16) & 0xff) * (255 - cov)) / 255;
    uint32_t g = (((fg >> 8) & 0xff) * cov
                  + ((bg >> 8) & 0xff) * (255 - cov)) / 255;
    uint32_t b = ((fg & 0xff) * cov + (bg & 0xff) * (255 - cov)) / 255;

    px[y * win_w + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
}

#define MAX_SCORES 10
#define PLAYER_NAME_MAX 15

typedef struct {
    char name[PLAYER_NAME_MAX + 2];
    long score;
    long time_ms;
} score_entry_t;

static score_entry_t scores[3][MAX_SCORES];
static int score_count[3];
static bool timing;
static uint64_t start_ns;
static long elapsed_ms;
static long last_score;
static long last_time_ms;
static bool name_entry;
static bool scores_open;
static char name_buf[PLAYER_NAME_MAX + 1];
static int name_len;
static struct wl_keyboard *kbd;
static uint32_t kb_mods;
static uint64_t name_blink_ns;
static bool name_cursor_on = true;
static uint64_t mono_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

static void name_cursor_reset(void)
{
    name_blink_ns = mono_ns();
    name_cursor_on = true;
}

static void leaderboard_path(char *buf, size_t n)
{
    const char *xdg = getenv("XDG_STATE_HOME");

    if (xdg == NULL || xdg[0] == '\0')
        xdg = "/data/root/.local/state";
    snprintf(buf, n, "%s/minesweeper/leaderboard", xdg);
}

static bool lb_better(long score, long time_ms, const score_entry_t * e)
{
    return score > e->score || (score == e->score && time_ms < e->time_ms);
}

static bool lb_insert(int lv, const char *name, long score, long time_ms)
{
    if (lv < 0 || lv >= 3)
        return false;
    int old = -1;

    for (int i = 0; i < score_count[lv]; i++) {
        if (strcmp(scores[lv][i].name, name) == 0) {
            old = i;
            break;
        }
    }
    if (old >= 0) {
        if (!lb_better(score, time_ms, &scores[lv][old]))
            return false;
        for (int i = old; i + 1 < score_count[lv]; i++)
            scores[lv][i] = scores[lv][i + 1];
        score_count[lv]--;
    }
    int pos = score_count[lv];

    for (int i = 0; i < score_count[lv]; i++) {
        if (lb_better(score, time_ms, &scores[lv][i])) {
            pos = i;
            break;
        }
    }
    if (pos >= MAX_SCORES)
        return false;
    if (score_count[lv] < MAX_SCORES)
        score_count[lv]++;
    for (int i = score_count[lv] - 1; i > pos; i--)
        scores[lv][i] = scores[lv][i - 1];
    snprintf(scores[lv][pos].name, sizeof(scores[lv][pos].name), "%s",
             name);
    scores[lv][pos].score = score;
    scores[lv][pos].time_ms = time_ms;
    return true;
}

static bool lb_qualifies(int lv, long score, long time_ms)
{
    if (lv < 0 || lv >= 3)
        return false;
    if (score_count[lv] < MAX_SCORES)
        return true;
    return lb_better(score, time_ms, &scores[lv][MAX_SCORES - 1]);
}

static void leaderboard_load(void)
{
    char path[256];

    leaderboard_path(path, sizeof(path));
    FILE *f = fopen(path, "r");

    if (f == NULL)
        return;
    char line[128];

    while (fgets(line, sizeof(line), f) != NULL) {
        int mode;
        long score, time_ms;
        char nm[64];

        if (sscanf(line, "%d %ld %ld %63[^\n]", &mode, &score, &time_ms,
                   nm) == 4 && mode >= 0 && mode < 3 && score > 0) {
            size_t n = strlen(nm);

            while (n > 0 && (nm[n - 1] == '\r' || nm[n - 1] == '\n'))
                nm[--n] = '\0';
            if (n > PLAYER_NAME_MAX)
                nm[PLAYER_NAME_MAX] = '\0';
            lb_insert(mode, nm, score, time_ms);
        }
    }
    fclose(f);
}

static void leaderboard_save(void)
{
    char path[256];

    leaderboard_path(path, sizeof(path));
    FILE *f = fopen(path, "w");

    if (f == NULL) {
        slog("minesweeper: leaderboard save FAIL\n");
        return;
    }
    for (int lv = 0; lv < 3; lv++)
        for (int i = 0; i < score_count[lv]; i++)
            fprintf(f, "%d %ld %ld %s\n", lv, scores[lv][i].score,
                    scores[lv][i].time_ms, scores[lv][i].name);
    if (fclose(f) != 0)
        slog("minesweeper: leaderboard close FAIL\n");
}

static long level_base(int lv)
{
    return lv == 2 ? 6000 : (lv == 1 ? 3000 : 1000);
}

static long level_penalty(int lv)
{
    return lv == 2 ? 20 : (lv == 1 ? 10 : 5);
}

static long calc_score(int lv, long time_ms)
{
    long s = level_base(lv) - (time_ms / 1000) * level_penalty(lv);

    return s < 1 ? 1 : s;
}

static void name_commit(void)
{
    if (name_len == 0)
        snprintf(name_buf, sizeof(name_buf), "Player");
    if (lb_qualifies(level, last_score, last_time_ms)
        && lb_insert(level, name_buf, last_score, last_time_ms))
        leaderboard_save();
    name_entry = false;
    dirty = 1;
}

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
    name_entry = false;
    scores_open = false;
    timing = false;
    elapsed_ms = 0;
    last_score = 0;
    last_time_ms = 0;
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
    if (!placed) {
        start_ns = mono_ns();
        timing = true;
        place_mines(sr, sc);
    }
    if (mine[sr][sc]) {
        over = true;
        won = false;
        if (timing) {
            elapsed_ms = (long) ((mono_ns() - start_ns) / 1000000ull);
            timing = false;
        }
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
        if (timing) {
            elapsed_ms = (long) ((mono_ns() - start_ns) / 1000000ull);
            timing = false;
        }
        last_time_ms = elapsed_ms;
        last_score = calc_score(level, last_time_ms);
        if (lb_qualifies(level, last_score, last_time_ms)) {
            name_entry = true;
            name_len = 0;
            name_buf[0] = '\0';
            name_cursor_reset();
        }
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
    if (result_dialog || name_entry || scores_open) {
        result_dialog = false;
        name_entry = false;
        scores_open = false;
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
    if (scores_open) {
        if (button == 0x110) {
            scores_open = false;
            dirty = 1;
        }
        return;
    }
    if (result_dialog) {
        if (button != 0x110)
            return;
        int bx, by, bw, bh;

        if (name_entry) {
            dialog_button_rect(0, &bx, &by, &bw, &bh);
            if (ptr_x >= bx && ptr_x < bx + bw && ptr_y >= by
                && ptr_y < by + bh) {
                name_commit();
                return;
            }
            dialog_button_rect(1, &bx, &by, &bw, &bh);
            if (ptr_x >= bx && ptr_x < bx + bw && ptr_y >= by
                && ptr_y < by + bh) {
                name_entry = false;
                dirty = 1;
            }
            return;
        }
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
}

static void kb_leave(void *d, struct wl_keyboard *k, uint32_t s,
                     struct wl_surface *sf)
{
    (void) d; (void) k; (void) s; (void) sf;
}

static void kb_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t,
                   uint32_t key, uint32_t state)
{
    (void) d; (void) k; (void) s; (void) t;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED)
        return;
    int shift = (kb_mods & 1) != 0;
    int ch = evdev_key_ascii(key, shift, 0);

    if (name_entry) {
        name_cursor_reset();
        if (ch == '\n' || ch == '\r') {
            name_commit();
            return;
        }
        if (ch == '\b' || ch == 127) {
            if (name_len > 0) {
                name_buf[--name_len] = '\0';
                dirty = 1;
            }
            return;
        }
        if (ch == 27) {
            name_entry = false;
            dirty = 1;
            return;
        }
        if (ch >= 32 && ch < 127 && name_len < PLAYER_NAME_MAX) {
            name_buf[name_len++] = (char) ch;
            name_buf[name_len] = '\0';
            dirty = 1;
        }
    } else if (scores_open && (ch == 27 || ch == '\n' || ch == '\r')) {
        scores_open = false;
        dirty = 1;
    }
}

static void kb_mod(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a,
                   uint32_t b, uint32_t c, uint32_t g)
{
    (void) d; (void) k; (void) s; (void) b; (void) c; (void) g;
    kb_mods = a;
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
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && ptr == NULL) {
        ptr = wl_seat_get_pointer(s);
        wl_pointer_add_listener(ptr, &pl, NULL);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && kbd == NULL) {
        kbd = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(kbd, &kbl, NULL);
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
    else if (id == 20) {
        if (!name_entry) {
            scores_open = true;
            dirty = 1;
        }
    } else if (id == 11)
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

static int text_width(const char *s, int scale)
{
    int w = 0;
    int px = 13 * scale;

    while (*s) {
        uint32_t cp = utf8_next(&s);
        struct mglyph *e = glyph_get(cp, px);

        w += (e != NULL && e->adv > 0) ? e->adv : 8 * scale;
    }
    return w;
}

static void draw_text_scaled(int x, int y, const char *s, uint32_t fg,
                             int scale)
{
    int px = 13 * scale;
    int pen = x;

    while (*s) {
        uint32_t cp = utf8_next(&s);
        struct mglyph *e = glyph_get(cp, px);

        if (e == NULL) {
            pen += 8 * scale;
            continue;
        }
        if (e->bm != NULL) {
            int gx = pen + e->left;
            int gy = y + (14 * scale - 3 * scale) - e->top;

            for (int ty = 0; ty < e->h; ty++)
                for (int tx = 0; tx < e->w; tx++) {
                    uint32_t cov = e->bm[ty * e->pitch + tx];

                    put_px_blend(gx + tx, gy + ty, fg, cov);
                }
        }
        pen += e->adv > 0 ? e->adv : 8 * scale;
    }
}

static int digit_cell(int scale)
{
    int px = 13 * scale;
    int w = 0;

    for (int d = 0; d < 10; d++) {
        struct mglyph *e = glyph_get((uint32_t) ('0' + d), px);
        int adv = (e != NULL && e->adv > 0) ? e->adv : 8 * scale;

        if (adv > w)
            w = adv;
    }
    return w > 0 ? w : 8 * scale;
}

static int text_width_tabular(const char *s, int scale)
{
    int w = 0;
    int px = 13 * scale;
    int cell = digit_cell(scale);

    while (*s) {
        uint32_t cp = utf8_next(&s);
        struct mglyph *e = glyph_get(cp, px);

        if (cp >= '0' && cp <= '9')
            w += cell;
        else
            w += (e != NULL && e->adv > 0) ? e->adv : 8 * scale;
    }
    return w;
}

static void draw_text_tabular_scaled(int x, int y, const char *s,
                                     uint32_t fg, int scale)
{
    int px = 13 * scale;
    int cell = digit_cell(scale);
    int pen = x;

    while (*s) {
        uint32_t cp = utf8_next(&s);
        struct mglyph *e = glyph_get(cp, px);
        int digit = cp >= '0' && cp <= '9';
        int adv = digit ? cell
            : ((e != NULL && e->adv > 0) ? e->adv : 8 * scale);

        if (e == NULL) {
            pen += adv;
            continue;
        }
        if (e->bm != NULL) {
            int gx = pen + e->left + (digit ? (cell - e->adv) / 2 : 0);
            int gy = y + (14 * scale - 3 * scale) - e->top;

            for (int ty = 0; ty < e->h; ty++)
                for (int tx = 0; tx < e->w; tx++) {
                    uint32_t cov = e->bm[ty * e->pitch + tx];

                    put_px_blend(gx + tx, gy + ty, fg, cov);
                }
        }
        pen += adv;
    }
}

static void draw_text(int x, int y, const char *s, uint32_t fg)
{
    draw_text_scaled(x, y, s, fg, 1);
}

static void draw_text_bold(int x, int y, const char *s, uint32_t fg)
{
    draw_text(x, y, s, fg);
    draw_text(x + 1, y, s, fg);
}

static void draw_text_right(int xr, int y, const char *s, uint32_t fg)
{
    draw_text(xr - text_width(s, 1), y, s, fg);
}

static void draw_text_fit(int x, int y, int maxw, const char *s, uint32_t fg)
{
    char buf[PLAYER_NAME_MAX + 2];
    int pen = 0, n = 0;

    while (*s && n + 1 < (int) sizeof(buf)) {
        const char *st = s;
        uint32_t cp = utf8_next(&s);
        struct mglyph *e = glyph_get(cp, 13);
        int adv = (e != NULL && e->adv > 0) ? e->adv : 8;

        if (pen + adv > maxw)
            break;
        int bytes = (int) (s - st);

        if (n + bytes >= (int) sizeof(buf))
            break;
        memcpy(buf + n, st, (size_t) bytes);
        n += bytes;
        pen += adv;
    }
    buf[n] = '\0';
    draw_text(x, y, buf, fg);
}

static void draw_text_centered(int x, int w, int y, const char *s,
                               uint32_t fg, int scale)
{
    int tw = text_width(s, scale);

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

    if (name_entry)
        h = 190;
    else if (scores_open)
        h = 340;
    if (w > 360)
        w = 360;
    if (w < 220)
        w = 220;
    if (h > win_h - 40)
        h = win_h - 40;
    if (h < 120)
        h = 120;
    *dx = (win_w - w) / 2;
    *dy = (win_h - h) / 2;
    *dw = w;
    *dh = h;
}

static void draw_result_dialog(void);
static void draw_name_dialog(void);
static void draw_scores_dialog(void);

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

    snprintf(buf, sizeof(buf), g_zh ? "雷 %d" : "Mines %d", nmines - flags);
    draw_text_scaled(12, hy, buf, 0xFFE8ECF2, hs);
    if (won) {
        draw_text_centered(0, win_w, hy, tr("Won", "胜利"), 0xFF6FCF7F, hs);
    } else if (over) {
        draw_text_centered(0, win_w, hy, tr("Lost", "失败"), 0xFFE5484D, hs);
    } else {
        snprintf(buf, sizeof(buf), "%02ld.%ld", elapsed_ms / 1000,
                 (elapsed_ms % 1000) / 100);
        char line[64];

        snprintf(line, sizeof(line), "%s%s%s", tr("Time ", "时间 "), buf,
                 tr(" sec", "秒"));
        int tw = text_width_tabular(line, hs);

        draw_text_tabular_scaled((win_w - tw) / 2, hy, line, 0xFFB8C0CC, hs);
    }
    int bx, by, bw, bh;

    new_button_rect(&bx, &by, &bw, &bh);
    fill_rect(bx, by, bw, bh, over ? 0xFF0A84FF : 0xFF3A4150);
    fill_rect(bx + 1, by + 1, bw - 2, bh - 2,
              over ? 0xFF2F9BFF : 0xFF484F60);
    draw_text_centered(bx, bw, by + 4, tr("New", "新"), 0xFFFFFFFF, hs);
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
    if (scores_open)
        draw_scores_dialog();
    else if (result_dialog) {
        if (name_entry)
            draw_name_dialog();
        else
            draw_result_dialog();
    }
}

static float ms_sqrt(float v)
{
    if (v <= 0.0f)
        return 0.0f;
    float g = v * 0.5f + 0.5f;

    for (int i = 0; i < 10; i++)
        g = 0.5f * (g + v / g);
    return g;
}

static void blend_px(int x, int y, uint32_t rgb, uint32_t alpha)
{
    if (x < 0 || x >= win_w || y < 0 || y >= win_h || alpha == 0)
        return;
    if (alpha > 255)
        alpha = 255;
    uint32_t d = px[y * win_w + x];
    uint32_t ia = 255 - alpha;
    uint32_t r = (((rgb >> 16) & 0xff) * alpha
                  + ((d >> 16) & 0xff) * ia) / 255;
    uint32_t g = (((rgb >> 8) & 0xff) * alpha
                  + ((d >> 8) & 0xff) * ia) / 255;
    uint32_t b = ((rgb & 0xff) * alpha + (d & 0xff) * ia) / 255;

    px[y * win_w + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void fill_round_rect(int x, int y, int w, int h, int r, uint32_t rgb,
                            uint32_t alpha)
{
    float rf = (float) r;

    if (w <= 0 || h <= 0)
        return;
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++) {
            float cx = i + 0.5f, cy = j + 0.5f;
            float qx = 0.0f, qy = 0.0f;

            if (cx < x + rf)
                qx = x + rf - cx;
            else if (cx > x + w - rf)
                qx = cx - (x + w - rf);
            if (cy < y + rf)
                qy = y + rf - cy;
            else if (cy > y + h - rf)
                qy = cy - (y + h - rf);
            float dist = ms_sqrt(qx * qx + qy * qy);
            float cov = rf + 0.5f - dist;

            if (cov <= 0.0f)
                continue;
            if (cov > 1.0f)
                cov = 1.0f;
            blend_px(i, j, rgb, (uint32_t) (cov * (float) alpha + 0.5f));
        }
}

static void draw_dialog_panel(int dx, int dy, int dw, int dh)
{
    fill_round_rect(dx - 12, dy - 9, dw + 24, dh + 27, 24, 0x000000, 28);
    fill_round_rect(dx - 7, dy - 5, dw + 14, dh + 17, 20, 0x000000, 44);
    fill_round_rect(dx - 3, dy - 2, dw + 6, dh + 9, 17, 0x000000, 64);
    fill_round_rect(dx - 1, dy - 1, dw + 2, dh + 2, 15, 0x454C59, 255);
    fill_round_rect(dx, dy, dw, dh, 14, 0x2C323F, 255);
    fill_round_rect(dx + 1, dy + 1, dw - 2, 18, 12, 0x353C4A, 140);
}

static void draw_dialog_button(int bx, int by, int bw, int bh,
                               const char *label, bool primary)
{
    fill_round_rect(bx, by, bw, bh, 8,
                    primary ? 0x0A84FF : 0x454D5C, 255);
    fill_round_rect(bx + 1, by + 1, bw - 2, bh - 2, 7,
                    primary ? 0x2F9BFF : 0x5A6475, 255);
    draw_text_centered(bx, bw, by + 9, label, 0xFFFFFFFF, 1);
}

static void draw_result_dialog(void)
{
    int dx, dy, dw, dh, bx, by, bw, bh;
    const char *title = won ? tr("You Won!", "你赢了！") : tr("Game Over", "游戏结束");

    dialog_rect(&dx, &dy, &dw, &dh);
    draw_dialog_panel(dx, dy, dw, dh);
    draw_text_centered(dx, dw, dy + 20, title,
                       won ? 0xFF6FCF7F : 0xFFE5484D, 1);
    char info[64];

    if (won) {
        snprintf(info, sizeof(info), g_zh ? "得分 %ld  时间 %ld.%03ld秒" : "Score %ld  Time %ld.%03ld sec",
                 last_score, last_time_ms / 1000, last_time_ms % 1000);
    } else {
        snprintf(info, sizeof(info), g_zh ? "时间 %ld.%03ld秒" : "Time %ld.%03ld sec", elapsed_ms / 1000,
                 elapsed_ms % 1000);
    }
    draw_text_centered(dx, dw, dy + 48, info, 0xFFB8C0CC, 1);
    dialog_button_rect(0, &bx, &by, &bw, &bh);
    draw_dialog_button(bx, by, bw, bh, tr("New Game", "新游戏"), true);
    dialog_button_rect(1, &bx, &by, &bw, &bh);
    draw_dialog_button(bx, by, bw, bh, tr("Close", "关闭"), false);
}

static void draw_name_dialog(void)
{
    int dx, dy, dw, dh, bx, by, bw, bh;

    dialog_rect(&dx, &dy, &dw, &dh);
    draw_dialog_panel(dx, dy, dw, dh);
    draw_text_centered(dx, dw, dy + 18, tr("New High Score!", "新纪录！"),
                       0xFF6FCF7F, 1);
    char info[64];

    snprintf(info, sizeof(info), g_zh ? "得分 %ld  时间 %ld.%03ld秒" : "Score %ld  Time %ld.%03ld sec", last_score,
             last_time_ms / 1000, last_time_ms % 1000);
    draw_text_centered(dx, dw, dy + 42, info, 0xFFB8C0CC, 1);
    int ix = dx + 20, iy = dy + 66, iw = dw - 40, ih = 28;

    fill_round_rect(ix - 1, iy - 1, iw + 2, ih + 2, 8, 0x4A5262, 255);
    fill_round_rect(ix, iy, iw, ih, 7, 0x1E222B, 255);
    int tx = ix + 6;

    if (name_len > 0) {
        draw_text(tx, iy + 8, name_buf, 0xFFFFFFFF);
        tx += text_width(name_buf, 1);
    } else {
        draw_text(tx + 6, iy + 8, tr("Enter name", "输入名字"), 0xFF8A93A3);
    }
    if (name_cursor_on)
        fill_rect(tx, iy + 6, 2, ih - 12, 0xFFFFFFFF);
    dialog_button_rect(0, &bx, &by, &bw, &bh);
    draw_dialog_button(bx, by, bw, bh, tr("Save", "保存"), true);
    dialog_button_rect(1, &bx, &by, &bw, &bh);
    draw_dialog_button(bx, by, bw, bh, tr("Skip", "跳过"), false);
}

static void fill_alpha_rect(int x, int y, int w, int h, uint32_t rgb,
                            uint32_t alpha)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            blend_px(x + i, y + j, rgb, alpha);
}

static uint32_t rgb_lerp(uint32_t a, uint32_t b, float t)
{
    if (t < 0.0f)
        t = 0.0f;
    if (t > 1.0f)
        t = 1.0f;
    uint32_t ar = (a >> 16) & 0xff, ag = (a >> 8) & 0xff, ab = a & 0xff;
    uint32_t br = (b >> 16) & 0xff, bg = (b >> 8) & 0xff, bb = b & 0xff;
    uint32_t r = (uint32_t) (ar + (float) ((int) br - (int) ar) * t);
    uint32_t g = (uint32_t) (ag + (float) ((int) bg - (int) ag) * t);
    uint32_t bl = (uint32_t) (ab + (float) ((int) bb - (int) ab) * t);

    return (r << 16) | (g << 8) | bl;
}

static bool trophy_inside(float x, float y)
{
    float ax = x < 0.0f ? -x : x;
    float hx = (ax - 6.3f) / 2.7f;
    float hy = (y + 4.4f) / 2.8f;
    float rho2 = hx * hx + hy * hy;

    if (rho2 >= 0.4624f && rho2 <= 1.0f)
        return true;
    if (y >= -9.0f && y <= -7.7f && ax <= 6.6f)
        return true;
    if (y > -7.7f && y <= 1.3f) {
        float t = (y + 7.7f) / 9.0f;
        float hw = 6.2f - 3.1f * t;

        if (ax <= hw)
            return true;
    }
    if (y > 1.3f && y <= 4.9f) {
        float hw = 1.15f + (y - 1.3f) * 0.08f;

        if (ax <= hw)
            return true;
    }
    float dx = ax - (5.4f - 1.1f);

    if (dx < 0.0f)
        dx = 0.0f;
    float dy = y - 6.5f;

    if (dy < 0.0f)
        dy = -dy;
    dy -= (1.75f - 1.1f);
    if (dy < 0.0f)
        dy = 0.0f;
    return dx * dx + dy * dy <= 1.21f;
}

static void draw_trophy(int cx, int cy, int place)
{
    uint32_t top, base, lo;

    if (place == 1) {
        top = 0xFFFFF0A6;
        base = 0xFFE8B93A;
        lo = 0xFFA86B08;
    } else if (place == 2) {
        top = 0xFFFFFFFF;
        base = 0xFFDCE3EA;
        lo = 0xFF8F9AA8;
    } else {
        top = 0xFFFFD6AE;
        base = 0xFFD28E55;
        lo = 0xFF8E4F22;
    }
    for (int y = cy - 11; y <= cy + 11; y++)
        for (int x = cx - 11; x <= cx + 11; x++) {
            int hits = 0;

            for (int sy = 0; sy < 3; sy++)
                for (int sx = 0; sx < 3; sx++) {
                    float px = (float) x + ((float) sx + 0.5f) / 3.0f
                        - (float) cx;
                    float py = (float) y + ((float) sy + 0.5f) / 3.0f
                        - (float) cy;

                    if (trophy_inside(px, py))
                        hits++;
                }
            if (hits == 0)
                continue;
            float ly = (float) y + 0.5f - (float) cy;
            float lx = (float) x + 0.5f - (float) cx;
            float t = (ly + 9.2f) / 17.6f;

            if (t < 0.0f)
                t = 0.0f;
            if (t > 1.0f)
                t = 1.0f;
            uint32_t c = t < 0.5f
                ? rgb_lerp(top, base, t * 2.0f)
                : rgb_lerp(base, lo, (t - 0.5f) * 2.0f);
            float spec = 0.52f - lx * 0.035f - ly * 0.02f;

            if (spec < 0.0f)
                spec = 0.0f;
            if (spec > 1.0f)
                spec = 1.0f;
            c = rgb_lerp(c, 0xFFFFFF, spec * 0.22f);
            blend_px(x, y, c, (uint32_t) (hits * 255 / 9 + 1));
        }
}

static const char *mode_names(int lv)
{
    if (g_zh)
        return lv == 2 ? "高级" : (lv == 1 ? "中级" : "初级");
    return lv == 2 ? "Expert" : (lv == 1 ? "Intermediate" : "Beginner");
}

static void draw_scores_dialog(void)
{
    int dx, dy, dw, dh;
    char title[64], line[64];

    dialog_rect(&dx, &dy, &dw, &dh);
    draw_dialog_panel(dx, dy, dw, dh);
    snprintf(title, sizeof(title), g_zh ? "%s 排行榜" : "%s High Scores", mode_names(level));
    int ttw = text_width(title, 1);

    draw_text_bold(dx + (dw - ttw) / 2, dy + 14, title, 0xFFF0F3F8);
    int tx = dx + 16, tw = dw - 32;
    int ty = dy + 44;
    int hh = 26;
    int avail = dh - 44 - 28;
    int rh = (avail - hh) / MAX_SCORES;

    if (rh > 22)
        rh = 22;
    if (rh < 18)
        rh = 18;
    int th = hh + rh * MAX_SCORES;

    fill_round_rect(tx, ty, tw, th, 10, 0x222730, 255);
    fill_round_rect(tx, ty, tw, hh, 10, 0x343B49, 255);
    fill_rect(tx, ty + hh - 10, tw, 10, 0xFF343B49);
    int cx1 = tx + 44;
    int cx2 = tx + tw - 70 - 76;
    int cx3 = tx + tw - 76;

    for (int i = 1; i <= MAX_SCORES; i++) {
        if (i <= score_count[level] && i <= 3) {
            uint32_t tint = i == 1 ? 0xF2C94C : (i == 2 ? 0xD9DEE5 : 0xD08B52);

            fill_alpha_rect(tx + 1, ty + hh + (i - 1) * rh, tw - 2, rh - 1,
                            tint, 14);
        } else if (i % 2 == 0 && i <= score_count[level]) {
            fill_alpha_rect(tx + 1, ty + hh + (i - 1) * rh, tw - 2, rh - 1,
                            0xFFFFFF, 9);
        }
    }
    int hy = ty + (hh - 13) / 2;
    const char *hrank = "#";
    const char *hname = tr("Name", "名字");
    const char *hscore = tr("Score", "得分");
    const char *htime = tr("Time", "时间");
    int rw = text_width(hrank, 1);

    draw_text_bold(tx + (cx1 - tx - rw) / 2, hy, hrank, 0xFFC8D0DC);
    draw_text_bold(cx1 + 8, hy, hname, 0xFFC8D0DC);
    int sw = text_width(hscore, 1);
    draw_text_bold(cx2 + 70 - 8 - sw, hy, hscore, 0xFFC8D0DC);
    int tmw = text_width(htime, 1);
    draw_text_bold(cx3 + 76 - 8 - tmw, hy, htime, 0xFFC8D0DC);

    for (int i = 0; i < score_count[level]; i++) {
        score_entry_t *e = &scores[level][i];
        int ry = ty + hh + i * rh;
        int cy = ry + rh / 2;
        int ytext = ry + (rh - 13) / 2;

        if (i < 3) {
            draw_trophy(tx + 22, cy, i + 1);
        } else {
            snprintf(line, sizeof(line), "%d", i + 1);
            int w = text_width(line, 1);

            draw_text(tx + (44 - w) / 2, ytext, line, 0xFF9AA4B2);
        }
        draw_text_fit(cx1 + 8, ytext, cx2 - cx1 - 16, e->name,
                      0xFFF0F3F8);
        snprintf(line, sizeof(line), "%ld", e->score);
        draw_text_right(cx2 + 70 - 8, ytext, line,
                        i == 0 ? 0xFFFFD86B : 0xFFE8ECF2);
        snprintf(line, sizeof(line), "%ld.%03ld", e->time_ms / 1000,
                 e->time_ms % 1000);
        draw_text_right(cx3 + 76 - 8, ytext, line, 0xFFB8C2D0);
    }
    if (score_count[level] == 0) {
        const char *msg = tr("No scores yet", "暂无记录");
        int mw = text_width(msg, 1);
        int my = ty + hh + (th - hh - 13) / 2;

        draw_text(tx + (tw - mw) / 2, my, msg, 0xFF9AA4B2);
    }
    draw_text_centered(dx, dw, dy + dh - 22, tr("Click to close", "点击关闭"),
                       0xFF9AA4B2, 1);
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
    const char *lang = getenv("HANOS_LANG");

    if (lang == NULL)
        lang = getenv("LANG");
    g_zh = lang != NULL && strncmp(lang, "zh", 2) == 0;
    font_init();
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
    xdg_toplevel_set_title(xdg_top, tr("Minesweeper", "扫雷"));
    xdg_toplevel_set_app_id(xdg_top, "minesweeper");
    if (appmenu != NULL) {
        struct hanos_menu_v1 *menu = hanos_appmenu_v1_get_menu(appmenu, surf);

        hanos_menu_v1_add_listener(menu, &menu_listener, NULL);
        hanos_menu_v1_set_title(menu, tr("Minesweeper", "扫雷"));
        hanos_menu_v1_add_menu(menu, tr("Game", "游戏"));
        hanos_menu_v1_add_item(menu, 10, tr("New Game", "新游戏"));
        hanos_menu_v1_add_item(menu, 20, tr("High Scores", "排行榜"));
        hanos_menu_v1_add_item(menu, 30, tr("Quit", "退出"));
        hanos_menu_v1_add_menu(menu, tr("Level", "难度"));
        hanos_menu_v1_add_item(menu, 11, tr("Beginner", "初级"));
        hanos_menu_v1_add_item(menu, 12, tr("Intermediate", "中级"));
        hanos_menu_v1_add_item(menu, 13, tr("Expert", "高级"));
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
    leaderboard_load();
    if (pending_resize) {
        pending_resize = 0;
        if (pending_w >= 240 && pending_h >= 280) {
            win_w = pending_w;
            win_h = pending_h;
            layout_board();
        }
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
        if (timing) {
            long t = (long) ((mono_ns() - start_ns) / 1000000ull);

            if (t / 100 != elapsed_ms / 100)
                dirty = 1;
            elapsed_ms = t;
        }
        if (name_entry) {
            bool on = ((mono_ns() - name_blink_ns) / 500000000ull) % 2 == 0;

            if (on != name_cursor_on) {
                name_cursor_on = on;
                dirty = 1;
            }
        } else if (!name_cursor_on) {
            name_cursor_on = true;
        }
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
