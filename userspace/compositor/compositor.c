/**
 * @file compositor.c
 * @brief Wayland desktop compositor for HanOS.
 * @details Handles xdg-shell clients, window management, the menu bar, Dock,
 * graphical login and composition into the shared window layer.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <wayland-server-core.h>
#include <wayland-server.h>
#include <sysfunc.h>
#include <cursor_images.h>
#include <passwd.h>
#include <evdev_ascii.h>
#include <sys/mman.h>
#include <time.h>
#include <protocol.h>
#include "xdg-shell-server-protocol.h"
#include "xdg-decoration-server-protocol.h"
#include "viewporter-server-protocol.h"
#include "hanos-appmenu-server-protocol.h"
#include <png.h>
#include <setjmp.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#define DESK_W 800
#define DESK_H 600

/* Server-side window chrome: a title bar drawn above each toplevel. */
#define TITLE_H 28
#define TITLE_RADIUS 8

/* Bottom Dock: running apps by app_id. */
#define DOCK_ICON 48
#define DOCK_GAP 10
#define DOCK_PAD 6
#define DOCK_MAG 64
#define DOCK_RESERVE (DOCK_ICON + 2 * DOCK_PAD)

/* Global menu bar height. */
#define MENUBAR_H 24
#define ABOUT_W 420
#define ABOUT_H 360
#define LOGIN_CARD_W 400
#define LOGIN_CARD_H 280
#define MENU_N 4
#define DOCK_MAX_APPS 12
#define DOCK_PINNED 2

static int g_desk_w = DESK_W;
static int g_desk_h = DESK_H;

/* Damage the presenter hands the GPU: the rects drawn this frame and last
 * frame, so a moved or closed window erases its old pixels. Packed 16 bits per
 * coordinate into up to five words. */
#define DMG_MAXR 24
static uint64_t g_dmg_words[5];
static int g_cur_r[DMG_MAXR][4];
static int g_cur_n;
static int g_prev_r[DMG_MAXR][4];
static int g_prev_n;
#define MAX_SURF 16
#define MAX_SEAT 8

/** @brief Client Wayland surface and compositor window state. */
struct surface {
    struct wl_resource *res;
    struct wl_resource *buffer;
    struct wl_resource *frame_cb;
    int fd;
    uint32_t *px;
    int w, h;
    int x, y;
    bool has;
    bool placed;
    bool want_frame;
    int slot;
    int prev_x, prev_y, prev_w, prev_h;
    bool prev_has;
    /* xdg-shell role: an xdg_surface (and its toplevel) attached to this
     * wl_surface, the window geometry and the initial configure handshake. */
    struct wl_resource *xdg_surface;
    struct wl_resource *xdg_toplevel;
    struct wl_resource *xdg_popup;
    struct wl_resource *decoration;
    struct wl_resource *viewport;
    int vp_dw, vp_dh;           /* wp_viewport destination size, 0 = unset */
    bool vp_src_set;
    int vp_sx, vp_sy, vp_sw, vp_sh;     /* wp_viewport source rect, pixels */
    bool xdg_configured;
    bool is_popup;
    int popup_rel_x, popup_rel_y;   /* popup origin in parent-local coords */
    int win_w, win_h;
    char title[64];
    char app_id[64];
    /* Subsurface: rendered above its parent at (sx,sy) in parent-local space
     * instead of as an independent window. */
    struct surface *parent;
    struct surface *child[MAX_SURF];
    int nchild;
    int sx, sy;
    bool is_subsurf;
    bool minimized;             /* collapsed to the title bar */
    bool maximized;             /* filling the desktop */
    uint8_t anim_kind;          /* 0 none, 1 minimize, 2 restore, 3 open */
    uint32_t anim_start;
    float anim_p;
    bool ghosted;               /* close ghost spawned */
    bool geom_anim;             /* maximize/restore geometry tween */
    uint32_t geom_start;
    float geom_p;
    int gx0, gy0, gw0, gh0;
    int gx1, gy1, gw1, gh1;
    int gvp1_w, gvp1_h;
    /* Menu published through hanos_appmenu, shown while this surface holds
     * focus. Built in place as the client streams set_title/add_menu/add_item
     * and committed as a unit. */
    struct wl_resource *menu_res;
    char menu_title[64];
    int menu_count;
    int menu_build_cur;
    struct {
        char label[32];
        int item_count;
        struct {
            uint32_t id;
            char label[48];
        } items[16];
    } menu_defs[8];
    int save_x, save_y;         /* geometry to restore after maximize */
    int save_vp_dw, save_vp_dh;
    int save_w, save_h;
};

/** @brief Per-client keyboard and pointer resources for the seat. */
struct seat_client {
    struct wl_client *client;
    struct wl_resource *keyboard;
    struct wl_resource *pointer;
};

/**
 * @brief xdg_positioner state filled by create and set requests.
 * @details Placement is resolved when the client builds an xdg_popup.
 */
struct positioner {
    int w, h;
    int ax, ay, aw, ah;         /* anchor rect in parent window geometry */
    uint32_t anchor;
    uint32_t gravity;
    uint32_t constraint;
    int ox, oy;                 /* offset */
};

static struct surface *g_surf[MAX_SURF];
static int g_nsurf;
static int g_next_place;

static struct seat_client g_seat[MAX_SEAT];
static int g_nseat;

static struct surface *g_focus;
static struct surface *g_drag;
static struct surface *g_resize;
static struct surface *g_hover;         /* surface under the pointer */
static struct surface *g_ptr_grab;      /* client surface holding a drag */
static int g_cursor_shape = CURSOR_ARROW;
static int g_grab_shape = CURSOR_ARROW;
static int g_dock_hover = -1;   /* dock tile under the pointer, or -1 */
static int g_apple_hover = -1;  /* Apple dropdown item under the pointer */
static int g_app_hover = -1;    /* app dropdown item under the pointer */
static bool g_menu_open;        /* Apple menu dropdown open */
static float g_dock_mag[DOCK_MAX_APPS]; /* eased Dock hover scale 0..1 */
static char g_bounce_id[DOCK_MAX_APPS][64];
static uint32_t g_bounce_t[DOCK_MAX_APPS];
static int g_bounce_n;
static bool g_dock_init_done;
#define MAX_SW 8
#define EXPOSE_MAX 12
static const char *const g_pinned_id[DOCK_PINNED] = {
    "terminal", "minesweeper"
};
/** @brief Screen rectangle assigned to a window in the Exposé overview. */
struct expose_tile {
    struct surface *s;
    int x, y, w, h;
};
static bool g_expose_open;
static bool g_hot_in;
static int g_expose_hover = -1;
static struct surface *g_sw_list[MAX_SW];
static int g_sw_n, g_sw_sel;
static bool g_switcher_open;
static bool g_super_down;
/** @brief Eased opacity of one menu-bar dropdown. */
struct menu_fade {
    float a;
};
static struct menu_fade g_apple_fade, g_app_fade;
/** @brief Cached dropdown geometry and labels for the focused app menu. */
struct appmenu_cache {
    bool valid;
    int dx;
    int rows;
    char labels[16][48];
};
static struct appmenu_cache g_app_cache;
/** @brief Fading window snapshot used by the close animation. */
struct close_ghost {
    uint32_t *px;
    int sw, sh;
    int x, y, w, h;
    uint32_t bar;
    uint32_t start;
    float p;
    bool used;
};
static struct close_ghost g_ghosts[8];

static void spawn_close_ghost(struct surface *s);
static void draw_close_ghosts(uint32_t * desk, int rw);
static bool g_desktop_up;       /* a client has driven the desktop once */
static bool g_logged_in;
static bool g_about_open;
static bool g_prev_about;
static uint32_t g_kb_mods;
enum login_state { LOGIN_PASS, LOGIN_CONFIRM };
static enum login_state g_login_state;
static char g_login_field[128];
static char g_login_first[128];
static int g_login_len;
static char g_login_msg[96];
static bool g_login_msg_bad;
static bool g_login_cursor_on = true;
static bool g_login_hover;
static bool g_login_down;
static int g_open_menu = -1;  /* focused appmenu dropdown index, -1 none */
#define MB_MAXMENU 8
static int g_mb_menux[MB_MAXMENU];  /* recorded label x from last draw */
static int g_mb_menuw[MB_MAXMENU];
static int g_mb_menucount;
static int32_t g_drag_ox, g_drag_oy;
static int32_t g_ptr_x = DESK_W / 2, g_ptr_y = DESK_H / 2;
static uint32_t g_ptr_buttons;
static bool g_ui_press;
static bool g_zh;
static uint32_t g_serial = 1;

static int64_t g_tty_ep = -1, g_notify_ep = -1;

static uint32_t *g_desk[2];
static uint32_t *g_wallpaper;
static uint32_t *g_wallpaper_blur;
static bool g_hw_rain;
static int g_desk_fd[2] = { -1, -1 };
static int g_desk_show;         /* buffer drawn and presented this frame */

/* When the GPU owns the window layer, it hands us two doubly buffered layer
 * buffers. We draw into one and hand it back by index; the GPU composes from
 * its own memory, so no external present buffer is mapped there. */
#define WIN_VADDR0 0x21000000UL
#define WIN_VADDR1 0x24000000UL
static uint32_t *g_win[2];
static int g_win_pitch;
static int g_win_back;
static bool g_win_active;
static int64_t g_gpu_ep;
static bool g_dirty;

static uint32_t now_ms(void);
static void render(void);
static int dock_hit(int32_t x, int32_t y);
static int dock_collect(struct surface **rep, char ids[][64]);
static void dock_drawn_geom(int i, int n, const char *id, uint32_t now,
                            int *ox, int *oy, int *osz);
static void draw_dock(uint32_t * desk, int rw);
static void draw_menubar(uint32_t * desk, int rw);
static struct surface *menu_focus_surface(void);
static void update_menu_hover(void);
static void draw_login(uint32_t * desk, int rw);
static void draw_about(uint32_t * desk, int rw);
static void login_key(uint8_t ch);
static void login_submit(void);
static bool login_button_hit(int32_t x, int32_t y);
static void tty_key_route(bool on);
static void update_cursor_shape(void);
static void gpu_backdrop_set(bool visible)
{
    if (!g_hw_rain || !g_win_active || g_gpu_ep <= 0)
        return;
    sys_ipc_msg_t m;

    memset(&m, 0, sizeof(m));
    m.tag = GPU_BACKDROP;
    m.words[0] = visible ? 1 : 0;
    sys_ipc_send(g_gpu_ep, &m);
}

static void gpu_cursor_pos(int32_t x, int32_t y);
/** @brief Panel rectangle sent to the GPU for background blur. */
struct panel_rect {
    int x, y, w, h, rad;
};
#define PANEL_MAX 4
static int collect_panels(struct panel_rect *out, int max);
static void win_maximize(struct surface *s);
static void window_minimize(struct surface *s);
static void window_restore(struct surface *s);
static void focus_surface(struct surface *s);
static void dock_launch(const char *id);
static void expose_open(void);
static void expose_close(void);
static bool menubar_press(int32_t x, int32_t y);
static void clear_rect(int32_t x, int32_t y, int32_t w, int32_t h);

/* Emit a short marker to the serial console; stdout is redirected to a file
 * by init, so test-visible events go through the serial syscall instead. */
static const char *tr(const char *en, const char *zh)
{
    return g_zh ? zh : en;
}

static void comp_log(const char *fmt, ...)
{
    char b[128];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0)
        sys_serial_write(b, (size_t) n < sizeof(b) ? (size_t) n : sizeof(b) - 1);
}

static int32_t clamp_i(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

static struct seat_client *seat_for(struct wl_client *c, bool create)
{
    for (int i = 0; i < g_nseat; i++)
        if (g_seat[i].client == c)
            return &g_seat[i];
    if (!create || g_nseat >= MAX_SEAT)
        return NULL;
    g_seat[g_nseat].client = c;
    g_seat[g_nseat].keyboard = NULL;
    g_seat[g_nseat].pointer = NULL;
    return &g_seat[g_nseat++];
}

static void surface_remove(struct surface *s)
{
    if (g_ptr_grab == s)
        g_ptr_grab = NULL;
    for (int i = 0; i < g_nsurf; i++) {
        if (g_surf[i] == s) {
            for (int j = i; j + 1 < g_nsurf; j++)
                g_surf[j] = g_surf[j + 1];
            g_nsurf--;
            break;
        }
    }
    if (g_focus == s) {
        struct wl_client *dying = wl_resource_get_client(s->res);

        g_focus = NULL;
        tty_key_route(false);
        for (int i = g_nsurf - 1; i >= 0; i--) {
            struct surface *c = g_surf[i];

            if (c->xdg_toplevel == NULL || c->is_subsurf || c->is_popup
                || c->minimized || !c->has)
                continue;
            if (wl_resource_get_client(c->res) == dying)
                continue;
            focus_surface(c);
            break;
        }
    }
    if (g_drag == s)
        g_drag = NULL;
    if (g_resize == s)
        g_resize = NULL;
    if (g_hover == s)
        g_hover = NULL;
    /* A closing client must not leave its app menu or an open dropdown on the
     * bar. Reset the menu state and redraw so the bar drops to the no-app
     * text. */
    g_open_menu = -1;
    g_menu_open = false;
    g_dirty = true;
}

static void window_state_save(struct surface *s);

static void surface_free(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);

    if (s == NULL)
        return;
    window_state_save(s);
    if (!s->ghosted)
        spawn_close_ghost(s);
    surface_remove(s);
    if (s->parent != NULL) {
        struct surface *p = s->parent;

        for (int i = 0; i < p->nchild; i++) {
            if (p->child[i] == s) {
                for (int j = i; j + 1 < p->nchild; j++)
                    p->child[j] = p->child[j + 1];
                p->nchild--;
                break;
            }
        }
        s->parent = NULL;
    }
    /* Orphan any children so they stop drawing once their parent is gone. */
    for (int i = 0; i < s->nchild; i++)
        s->child[i]->parent = NULL;
    /* libwayland may destroy the wl_surface before its xdg_popup / viewport /
     * decoration / xdg_surface resources. Drop their back-pointers now so
     * their destructors cannot touch this freed surface. */
    struct wl_resource **drops[] = {
        &s->xdg_popup, &s->viewport, &s->decoration,
        &s->xdg_toplevel, &s->xdg_surface
    };

    for (size_t di = 0; di < sizeof(drops) / sizeof(drops[0]); di++) {
        if (*drops[di] != NULL) {
            wl_resource_set_user_data(*drops[di], NULL);
            *drops[di] = NULL;
        }
    }
    if (s->frame_cb != NULL) {
        wl_resource_destroy(s->frame_cb);
        s->frame_cb = NULL;
    }
    if (s->px != NULL)
        munmap(s->px, (size_t) s->w * s->h * 4);
    if (s->fd >= 0)
        close(s->fd);
    free(s);
    g_dirty = true;
    comp_log("comp: free nsurf=%d focus=%d\n", g_nsurf, g_focus ? 1 : 0);
}

static void surface_raise(struct surface *s)
{
    if (g_nsurf == 0 || g_surf[g_nsurf - 1] == s)
        return;
    surface_remove(s);
    if (g_nsurf < MAX_SURF)
        g_surf[g_nsurf++] = s;
}

static void finish_geom_anim(struct surface *s)
{
    if (s == NULL || !s->geom_anim)
        return;
    s->x = s->gx1;
    s->y = s->gy1;
    s->vp_dw = s->gvp1_w;
    s->vp_dh = s->gvp1_h;
    s->geom_anim = false;
    s->geom_p = 1.0f;
}

static void window_minimize(struct surface *s)
{
    if (s == NULL || s->minimized)
        return;
    finish_geom_anim(s);
    bool was_focus = (s == g_focus);
    s->minimized = true;
    s->anim_kind = 1;
    s->anim_start = now_ms();
    s->anim_p = 0.0f;
    if (g_ptr_grab == s)
        g_ptr_grab = NULL;
    if (was_focus) {
        g_focus = NULL;
        tty_key_route(false);
        struct seat_client *old = seat_for(wl_resource_get_client(s->res),
                                          false);

        if (old != NULL && old->keyboard != NULL)
            wl_keyboard_send_leave(old->keyboard, ++g_serial, s->res);
        g_open_menu = -1;
        g_menu_open = false;
        g_kb_mods = 0;
        for (int i = g_nsurf - 1; i >= 0; i--) {
            struct surface *c = g_surf[i];

            if (c == s || c->minimized || !c->has
                || c->xdg_toplevel == NULL || c->is_subsurf || c->is_popup)
                continue;
            focus_surface(c);
            break;
        }
        g_dirty = true;
    }
}

static void window_restore(struct surface *s)
{
    if (s == NULL || !s->minimized)
        return;
    s->minimized = false;
    s->anim_kind = 2;
    s->anim_start = now_ms();
    s->anim_p = 0.0f;
}

/* On-screen size: the viewport destination when scaled, else the buffer. */
static int dest_w(struct surface *s)
{
    return (s->vp_dw > 0) ? s->vp_dw : s->w;
}

static int dest_h(struct surface *s)
{
    return (s->vp_dh > 0) ? s->vp_dh : s->h;
}

static struct surface *surface_at(int32_t x, int32_t y)
{
    for (int i = g_nsurf - 1; i >= 0; i--) {
        struct surface *s = g_surf[i];
        int dw = dest_w(s), dh = dest_h(s);

        if (!s->has)
            continue;
        if (s->minimized)
            continue;
        if (x >= s->x && x < s->x + dw && y >= s->y && y < s->y + dh)
            return s;
        /* The title bar above a toplevel is part of the window. */
        if (s->xdg_toplevel != NULL && x >= s->x && x < s->x + dw
            && y >= s->y - TITLE_H && y < s->y)
            return s;
    }
    return NULL;
}

static void tty_key_route(bool on)
{
    if (g_tty_ep < 0)
        return;
    sys_ipc_msg_t m;

    memset(&m, 0, sizeof(m));
    m.tag = TTY_KEY_ROUTE;
    m.words[0] = on ? 1 : 0;
    sys_ipc_send(g_tty_ep, &m);
}

static void session_restore_key_route(void)
{
    tty_key_route(g_focus != NULL && g_focus->app_id[0]
                  && strcmp(g_focus->app_id, "terminal") == 0);
}

static void focus_surface(struct surface *s)
{
    if (s == NULL || s->minimized)
        return;
    if (s == g_focus) {
        tty_key_route(s->app_id[0] && strcmp(s->app_id, "terminal") == 0);
        return;
    }

    struct seat_client *old = g_focus ? seat_for(wl_resource_get_client
                                                (g_focus->res), false) : NULL;
    struct seat_client *nw = seat_for(wl_resource_get_client(s->res), true);
    struct wl_array keys;

    wl_array_init(&keys);
    if (old != NULL && old->keyboard != NULL)
        wl_keyboard_send_leave(old->keyboard, ++g_serial, g_focus->res);
    if (nw != NULL && nw->keyboard != NULL) {
        wl_keyboard_send_enter(nw->keyboard, ++g_serial, s->res, &keys);
        wl_keyboard_send_modifiers(nw->keyboard, ++g_serial, 0, 0, 0, 0);
    }
    wl_array_release(&keys);
    g_kb_mods = 0;
    g_focus = s;
    g_open_menu = -1;
    g_menu_open = false;
    g_dirty = true;
    tty_key_route(s->app_id[0] && strcmp(s->app_id, "terminal") == 0);
}

static int expose_layout(struct expose_tile *tiles, int max)
{
    int n = 0;

    for (int i = 0; i < g_nsurf && n < max; i++) {
        struct surface *s = g_surf[i];

        if (s->xdg_toplevel == NULL || s->is_subsurf || s->is_popup
            || s->minimized)
            continue;
        tiles[n].s = s;
        n++;
    }
    if (n == 0)
        return 0;
    int cols = 1;

    while (cols * cols < n)
        cols++;
    int rows = (n + cols - 1) / cols;
    int left = 40, right = g_desk_w - 40;
    int top = MENUBAR_H + 24, bottom = g_desk_h - 100;
    int gap = 18;
    int area_w = right - left, area_h = bottom - top;
    int cell_w = (area_w - gap * (cols - 1)) / cols;
    int cell_h = (area_h - gap * (rows - 1)) / rows;

    if (cell_w < 32)
        cell_w = 32;
    if (cell_h < 32)
        cell_h = 32;
    for (int i = 0; i < n; i++) {
        struct surface *s = tiles[i].s;
        int ww = dest_w(s), wh = TITLE_H + dest_h(s);

        if (ww < 1)
            ww = 1;
        if (wh < 1)
            wh = 1;
        float sx = (float) cell_w / (float) ww;
        float sy = (float) cell_h / (float) wh;
        float sc = sx < sy ? sx : sy;
        int tw = (int) (ww * sc), th = (int) (wh * sc);

        if (tw < 32)
            tw = 32;
        if (th < 32)
            th = 32;
        int cx = left + (i % cols) * (cell_w + gap);
        int cy = top + (i / cols) * (cell_h + gap);

        tiles[i].x = cx + (cell_w - tw) / 2;
        tiles[i].y = cy + (cell_h - th) / 2;
        tiles[i].w = tw;
        tiles[i].h = th;
    }
    return n;
}

static int expose_hit(int32_t x, int32_t y)
{
    struct expose_tile tiles[EXPOSE_MAX];
    int n = expose_layout(tiles, EXPOSE_MAX);

    for (int i = 0; i < n; i++)
        if (x >= tiles[i].x && x < tiles[i].x + tiles[i].w
            && y >= tiles[i].y && y < tiles[i].y + tiles[i].h)
            return i;
    return -1;
}

static void expose_open(void)
{
    struct expose_tile tiles[EXPOSE_MAX];

    if (expose_layout(tiles, EXPOSE_MAX) == 0)
        return;
    g_expose_open = true;
    g_expose_hover = -1;
    g_switcher_open = false;
    g_open_menu = -1;
    g_menu_open = false;
    g_dirty = true;
    comp_log("compositor: expose open\n");
    fflush(stdout);
}

static void expose_close(void)
{
    if (!g_expose_open)
        return;
    g_expose_open = false;
    g_expose_hover = -1;
    g_dirty = true;
    comp_log("compositor: expose close\n");
    fflush(stdout);
}

static void switcher_collect(void)
{
    g_sw_n = 0;
    for (int i = 0; i < g_nsurf && g_sw_n < MAX_SW; i++) {
        struct surface *s = g_surf[i];

        if (s->xdg_toplevel == NULL || s->is_subsurf || s->is_popup
            || s->minimized)
            continue;
        g_sw_list[g_sw_n++] = s;
    }
}

static void focus_top_window(void)
{
    if (g_focus != NULL)
        return;
    for (int i = g_nsurf - 1; i >= 0; i--) {
        struct surface *s = g_surf[i];

        if (s->xdg_toplevel == NULL || s->is_subsurf || s->is_popup
            || s->minimized)
            continue;
        surface_raise(s);
        focus_surface(s);
        break;
    }
}

static void super_close(bool same_app)
{
    if (g_focus == NULL || g_focus->xdg_toplevel == NULL)
        return;
    if (!same_app) {
        struct surface *s = g_focus;

        xdg_toplevel_send_close(s->xdg_toplevel);
        spawn_close_ghost(s);
        s->ghosted = true;
        surface_remove(s);
        focus_top_window();
        comp_log("compositor: super close\n");
        fflush(stdout);
        return;
    }
    char app[64];

    snprintf(app, sizeof(app), "%s", g_focus->app_id);
    for (int i = g_nsurf - 1; i >= 0; i--) {
        struct surface *s = g_surf[i];

        if (s->xdg_toplevel == NULL || s->is_subsurf || s->is_popup)
            continue;
        if (strcmp(s->app_id, app) == 0) {
            xdg_toplevel_send_close(s->xdg_toplevel);
            spawn_close_ghost(s);
            s->ghosted = true;
            surface_remove(s);
        }
    }
    focus_top_window();
    comp_log("compositor: super quit %s\n", app);
    fflush(stdout);
}

static void handle_gui_key(uint32_t key, uint32_t pressed, uint32_t super)
{
    if (key != 0 && g_expose_open) {
        expose_close();
        return;
    }
    if (key == 0) {
        g_super_down = super != 0;
        if (!g_super_down && g_switcher_open) {
            g_switcher_open = false;
            g_dirty = true;
        }
        return;
    }
    if (!super || !pressed)
        return;
    if (key >= 'A' && key <= 'Z')
        key = key - 'A' + 'a';
    if (key == '\t' || key == 9) {
        if (!g_switcher_open) {
            switcher_collect();
            if (g_sw_n == 0)
                return;
            int cur = 0;

            for (int i = 0; i < g_sw_n; i++)
                if (g_sw_list[i] == g_focus)
                    cur = i;
            g_sw_sel = (cur + 1) % g_sw_n;
            g_switcher_open = true;
            comp_log("compositor: super tab open\n");
        } else {
            g_sw_sel = (g_sw_sel + 1) % g_sw_n;
            comp_log("compositor: super tab %d\n", g_sw_sel);
        }
        struct surface *s = g_sw_list[g_sw_sel];

        if (s != NULL) {
            surface_raise(s);
            focus_surface(s);
        }
        g_dirty = true;
    } else if (key == 'w') {
        super_close(false);
        g_dirty = true;
    } else if (key == 'q') {
        super_close(true);
        g_dirty = true;
    }
}

static void window_state_file(const char *id, char *buf, size_t n)
{
    const char *xdg = getenv("XDG_STATE_HOME");
    char safe[128];
    size_t j = 0;

    if (xdg == NULL || xdg[0] == '\0')
        xdg = "/data/root/.local/state";
    for (size_t i = 0; id[i] != '\0' && j + 1 < sizeof(safe); i++) {
        char c = id[i];

        safe[j++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                     || (c >= '0' && c <= '9') || c == '-' || c == '_'
                     || c == '.') ? c : '_';
    }
    safe[j] = '\0';
    snprintf(buf, n, "%s/compositor/%s.state", xdg, safe);
}

typedef struct {
    int nx, ny, nw, nh;
    int mx, my, mw, mh;
    bool maximized;
} window_state_t;

static bool window_state_load_full(const char *id, window_state_t * ws)
{
    if (id == NULL || id[0] == '\0')
        return false;
    char path[320];
    FILE *f;

    window_state_file(id, path, sizeof(path));
    f = fopen(path, "r");
    if (f == NULL)
        return false;
    int maximized = 0;

    if (fscanf(f, "%d %d %d %d %d %d %d %d %d", &ws->nx, &ws->ny,
               &ws->nw, &ws->nh, &ws->mx, &ws->my, &ws->mw, &ws->mh,
               &maximized) != 9) {
        fclose(f);
        return false;
    }
    fclose(f);
    ws->maximized = maximized != 0;
    return ws->nw >= 64 && ws->nh >= 64;
}

static void window_state_save(struct surface *s)
{
    if (s == NULL || s->xdg_toplevel == NULL || s->app_id[0] == '\0'
        || !s->placed || s->is_popup || s->is_subsurf)
        return;
    int w = dest_w(s), h = dest_h(s);

    if (w < 64 || h < 64)
        return;
    window_state_t ws;

    memset(&ws, 0, sizeof(ws));
    if (s->maximized) {
        ws.nx = s->save_x;
        ws.ny = s->save_y;
        ws.nw = s->save_vp_dw > 0 ? s->save_vp_dw : s->save_w;
        ws.nh = s->save_vp_dh > 0 ? s->save_vp_dh : s->save_h;
        ws.mx = s->x;
        ws.my = s->y;
        ws.mw = w;
        ws.mh = h;
        ws.maximized = true;
    } else {
        ws.nx = s->x;
        ws.ny = s->y;
        ws.nw = w;
        ws.nh = h;
        ws.mx = 0;
        ws.my = MENUBAR_H + TITLE_H;
        ws.mw = g_desk_w;
        ws.mh = g_desk_h - MENUBAR_H - TITLE_H - DOCK_RESERVE;
        ws.maximized = false;
    }
    if (ws.nw < 64 || ws.nh < 64)
        return;
    char path[320];
    FILE *f;

    window_state_file(s->app_id, path, sizeof(path));
    f = fopen(path, "w");
    if (f == NULL)
        return;
    fprintf(f, "%d %d %d %d %d %d %d %d %d\n",
            ws.nx, ws.ny, ws.nw, ws.nh, ws.mx, ws.my, ws.mw, ws.mh,
            ws.maximized ? 1 : 0);
    fclose(f);
}

static void place_surface(struct surface *s)
{
    window_state_t ws;

    if (window_state_load_full(s->app_id, &ws)) {
        if (ws.maximized) {
            int maxw = ws.mw >= 64 ? ws.mw : g_desk_w;
            int maxh = ws.mh >= 64 ? ws.mh
                : g_desk_h - MENUBAR_H - TITLE_H - DOCK_RESERVE;
            int maxx = g_desk_w - maxw;
            int maxy = g_desk_h - maxh;

            if (maxx < 0)
                maxx = 0;
            if (maxy < MENUBAR_H + TITLE_H)
                maxy = MENUBAR_H + TITLE_H;
            s->maximized = true;
            s->save_x = ws.nx;
            s->save_y = ws.ny;
            s->save_vp_dw = 0;
            s->save_vp_dh = 0;
            s->save_w = ws.nw;
            s->save_h = ws.nh;
            s->x = clamp_i(ws.mx, 0, maxx);
            s->y = clamp_i(ws.my, MENUBAR_H + TITLE_H, maxy);
            s->placed = true;
            return;
        }
        int maxx = g_desk_w - ws.nw;
        int maxy = g_desk_h - ws.nh;

        if (maxx < 0)
            maxx = 0;
        if (maxy < MENUBAR_H + TITLE_H)
            maxy = MENUBAR_H + TITLE_H;
        s->maximized = false;
        s->x = clamp_i(ws.nx, 0, maxx);
        s->y = clamp_i(ws.ny, MENUBAR_H + TITLE_H, maxy);
        s->placed = true;
        return;
    }
    int slot = s->slot % 4;

    s->x = 70 + slot * 190;
    s->y = 60 + (s->slot / 4) * 150;
    s->x = clamp_i(s->x, 0, g_desk_w - s->w);
    s->y = clamp_i(s->y, 0, g_desk_h - s->h);
    s->placed = true;
}

static void xdg_send_configure(struct surface *s);

static void s_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static void s_attach(struct wl_client *c, struct wl_resource *r,
                     struct wl_resource *buf, int32_t x, int32_t y)
{
    (void) c;
    (void) x;
    (void) y;
    struct surface *s = wl_resource_get_user_data(r);

    s->buffer = buf;
}

static void s_damage(struct wl_client *c, struct wl_resource *r, int32_t x,
                     int32_t y, int32_t w, int32_t h)
{
    (void) c; (void) r; (void) x; (void) y; (void) w; (void) h;
}

static void s_frame(struct wl_client *c, struct wl_resource *r, uint32_t cb)
{
    struct surface *s = wl_resource_get_user_data(r);
    struct wl_resource *res = wl_resource_create(c, &wl_callback_interface, 1,
                                                 cb);

    if (res == NULL)
        return;
    if (s == NULL) {
        wl_resource_destroy(res);
        return;
    }
    /* Keep the callback and answer it at the next composite, so the client
     * paces its repaint to the display instead of spinning. */
    if (s->frame_cb != NULL)
        wl_resource_destroy(s->frame_cb);
    wl_resource_set_implementation(res, NULL, NULL, NULL);
    s->frame_cb = res;
}

/* Send wl_callback.done to every surface waiting on a frame and drop the
 * callbacks. The main loop calls this about once per display frame. */
static void fire_frames(uint32_t now)
{
    for (int i = 0; i < g_nsurf; i++) {
        struct surface *s = g_surf[i];

        if (s->frame_cb != NULL) {
            wl_callback_send_done(s->frame_cb, now);
            wl_resource_destroy(s->frame_cb);
            s->frame_cb = NULL;
        }
    }
}

static void s_set_region(struct wl_client *c, struct wl_resource *r,
                         struct wl_resource *reg)
{
    (void) c; (void) r; (void) reg;
}

static void s_commit(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    /* xdg role: the first commit (normally with no buffer) asks the compositor
     * to configure the window. Send the configure and wait for the client to
     * ack and attach a buffer. */
    if (s->xdg_surface != NULL && !s->xdg_configured) {
        xdg_send_configure(s);
        s->xdg_configured = true;
        return;
    }

    if (s->buffer != NULL) {
        struct wl_shm_buffer *b = wl_shm_buffer_get(s->buffer);

        if (b != NULL) {
            int w = (int) wl_shm_buffer_get_width(b);
            int h = (int) wl_shm_buffer_get_height(b);
            int stride = (int) wl_shm_buffer_get_stride(b);

            wl_shm_buffer_begin_access(b);
            uint8_t *data = wl_shm_buffer_get_data(b);

            if (data != NULL && w > 0 && h > 0) {
                if (s->px == NULL || w != s->w || h != s->h) {
                    if (s->px != NULL)
                        munmap(s->px, (size_t) s->w * s->h * 4);
                    if (s->fd >= 0)
                        close(s->fd);
                    s->fd = memfd_create("surf", 0);
                    s->px = NULL;
                    if (s->fd >= 0
                        && ftruncate(s->fd, (size_t) w * h * 4) == 0)
                        s->px = mmap(0, (size_t) w * h * 4,
                                     PROT_READ | PROT_WRITE, MAP_SHARED,
                                     s->fd, 0);
                    if (s->px == MAP_FAILED)
                        s->px = NULL;
                    s->w = w;
                    s->h = h;
                }
                if (s->px != NULL) {
                    bool was_has = s->has;

                    for (int y = 0; y < h; y++)
                        memcpy((uint8_t *) s->px + (size_t) y * w * 4,
                               data + (size_t) y * stride, (size_t) w * 4);
                    s->has = true;
                    if (!s->geom_anim && s->vp_dw == w && s->vp_dh == h) {
                        s->vp_dw = 0;
                        s->vp_dh = 0;
                    }
                    if (!s->placed && !s->is_subsurf && !s->is_popup)
                        place_surface(s);
                    if (!was_has && s->xdg_toplevel != NULL
                        && !s->is_subsurf && !s->is_popup) {
                        s->anim_kind = 3;
                        s->anim_start = now_ms();
                        s->anim_p = 0.0f;
                        surface_raise(s);
                        focus_surface(s);
                    }
                    g_dirty = true;
                }
            }
            wl_shm_buffer_end_access(b);
            wl_buffer_send_release(s->buffer);
        }
    }
    s->want_frame = true;
}

static void s_transform(struct wl_client *c, struct wl_resource *r, int32_t t)
{
    (void) c; (void) r; (void) t;
}

static void s_scale(struct wl_client *c, struct wl_resource *r, int32_t sc)
{
    (void) c; (void) r; (void) sc;
}

static void s_damage_buffer(struct wl_client *c, struct wl_resource *r,
                            int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void) c; (void) r; (void) x; (void) y; (void) w; (void) h;
}

static void s_offset(struct wl_client *c, struct wl_resource *r, int32_t x,
                     int32_t y)
{
    (void) c; (void) r; (void) x; (void) y;
}

static const struct wl_surface_interface surface_impl = {
    s_destroy, s_attach, s_damage, s_frame, s_set_region, s_set_region,
    s_commit, s_transform, s_scale, s_damage_buffer, s_offset
};

/* ------------------------------------------------------------------ *
 * xdg-shell: give a wl_surface a standard desktop role. The window is
 * still placed and dragged by the compositor (see place_surface and the
 * pointer handler); xdg only adds the configure/ack handshake so a normal
 * Wayland client maps its surface.
 * ------------------------------------------------------------------ */

static void xdg_n0(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    (void) r;
}

static void xdg_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static void xdg_n_u(struct wl_client *c, struct wl_resource *r, uint32_t v)
{
    (void) c; (void) r; (void) v;
}

static void xdg_n_wh(struct wl_client *c, struct wl_resource *r, int32_t w,
                     int32_t h)
{
    (void) c; (void) r; (void) w; (void) h;
}

static void xdg_n_xy(struct wl_client *c, struct wl_resource *r, int32_t x,
                     int32_t y)
{
    (void) c; (void) r; (void) x; (void) y;
}

static void xdg_n_xywh(struct wl_client *c, struct wl_resource *r, int32_t x,
                       int32_t y, int32_t w, int32_t h)
{
    (void) c; (void) r; (void) x; (void) y; (void) w; (void) h;
}

static void xdg_n_obj(struct wl_client *c, struct wl_resource *r,
                      struct wl_resource *o)
{
    (void) c; (void) r; (void) o;
}

static void xdg_n_move(struct wl_client *c, struct wl_resource *r,
                       struct wl_resource *seat, uint32_t serial)
{
    (void) c; (void) r; (void) seat; (void) serial;
}

static void xdg_n_resize(struct wl_client *c, struct wl_resource *r,
                         struct wl_resource *seat, uint32_t serial,
                         uint32_t edges)
{
    (void) c; (void) r; (void) seat; (void) serial; (void) edges;
}

static void xdg_n_show(struct wl_client *c, struct wl_resource *r,
                       struct wl_resource *seat, uint32_t serial, int32_t x,
                       int32_t y)
{
    (void) c; (void) r; (void) seat; (void) serial; (void) x; (void) y;
}

static void xdg_n_str(struct wl_client *c, struct wl_resource *r,
                      const char *s)
{
    (void) c; (void) r; (void) s;
}

static void xdg_set_title(struct wl_client *c, struct wl_resource *r,
                          const char *title)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL && title != NULL)
        snprintf(s->title, sizeof(s->title), "%s", title);
}

static void xdg_set_app_id(struct wl_client *c, struct wl_resource *r,
                           const char *app_id)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL && app_id != NULL)
        snprintf(s->app_id, sizeof(s->app_id), "%s", app_id);
}

/* xdg_positioner: remember the requested geometry; get_popup turns it into a
 * parent-local origin. */
static void pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w,
                         int32_t h)
{
    (void) c;
    struct positioner *p = wl_resource_get_user_data(r);

    if (p != NULL && w > 0 && h > 0) {
        p->w = w;
        p->h = h;
    }
}

static void pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r,
                                int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void) c;
    struct positioner *p = wl_resource_get_user_data(r);

    if (p != NULL) {
        p->ax = x;
        p->ay = y;
        p->aw = w > 0 ? w : 0;
        p->ah = h > 0 ? h : 0;
    }
}

static void pos_set_anchor(struct wl_client *c, struct wl_resource *r,
                           uint32_t a)
{
    (void) c;
    struct positioner *p = wl_resource_get_user_data(r);

    if (p != NULL)
        p->anchor = a;
}

static void pos_set_gravity(struct wl_client *c, struct wl_resource *r,
                            uint32_t g)
{
    (void) c;
    struct positioner *p = wl_resource_get_user_data(r);

    if (p != NULL)
        p->gravity = g;
}

static void pos_set_constraint(struct wl_client *c, struct wl_resource *r,
                               uint32_t a)
{
    (void) c;
    struct positioner *p = wl_resource_get_user_data(r);

    if (p != NULL)
        p->constraint = a;
}

static void pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x,
                           int32_t y)
{
    (void) c;
    struct positioner *p = wl_resource_get_user_data(r);

    if (p != NULL) {
        p->ox = x;
        p->oy = y;
    }
}

static void pos_free(struct wl_resource *r)
{
    free(wl_resource_get_user_data(r));
}

static const struct xdg_positioner_interface xdg_positioner_impl = {
    .destroy = xdg_destroy,
    .set_size = pos_set_size,
    .set_anchor_rect = pos_set_anchor_rect,
    .set_anchor = pos_set_anchor,
    .set_gravity = pos_set_gravity,
    .set_constraint_adjustment = pos_set_constraint,
    .set_offset = pos_set_offset,
    .set_reactive = xdg_n0,
    .set_parent_size = xdg_n_wh,
    .set_parent_configure = xdg_n_u,
};

/* Resolve the popup top-left in parent-local coordinates: pick the anchor point
 * on the anchor rect, then offset the popup by its gravity and the positioner
 * offset. */
static void positioner_place(const struct positioner *p, int32_t * rx,
                             int32_t * ry)
{
    int w = p->w > 0 ? p->w : 0;
    int h = p->h > 0 ? p->h : 0;
    int fx, fy;                 /* anchor fraction as n/2 */

    switch (p->anchor) {
    case XDG_POSITIONER_ANCHOR_TOP:
        fx = 1; fy = 0; break;
    case XDG_POSITIONER_ANCHOR_BOTTOM:
        fx = 1; fy = 2; break;
    case XDG_POSITIONER_ANCHOR_LEFT:
        fx = 0; fy = 1; break;
    case XDG_POSITIONER_ANCHOR_RIGHT:
        fx = 2; fy = 1; break;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
        fx = 0; fy = 0; break;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
        fx = 0; fy = 2; break;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
        fx = 2; fy = 0; break;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        fx = 2; fy = 2; break;
    default:
        fx = 1; fy = 1; break;
    }
    int32_t anchor_x = p->ax + p->aw * fx / 2;
    int32_t anchor_y = p->ay + p->ah * fy / 2;
    int32_t gx, gy;             /* popup origin relative to the anchor point */

    switch (p->gravity) {
    case XDG_POSITIONER_GRAVITY_TOP:
        gx = -w / 2; gy = -h; break;
    case XDG_POSITIONER_GRAVITY_BOTTOM:
        gx = -w / 2; gy = 0; break;
    case XDG_POSITIONER_GRAVITY_LEFT:
        gx = -w; gy = -h / 2; break;
    case XDG_POSITIONER_GRAVITY_RIGHT:
        gx = 0; gy = -h / 2; break;
    case XDG_POSITIONER_GRAVITY_TOP_LEFT:
        gx = -w; gy = -h; break;
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
        gx = -w; gy = 0; break;
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
        gx = 0; gy = -h; break;
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT:
        gx = 0; gy = 0; break;
    default:
        gx = -w / 2; gy = -h / 2; break;
    }
    *rx = anchor_x + gx + p->ox;
    *ry = anchor_y + gy + p->oy;
}

static void popup_detach(struct surface *s)
{
    if (s == NULL || !s->is_popup)
        return;
    if (s->parent != NULL) {
        struct surface *p = s->parent;

        for (int i = 0; i < p->nchild; i++) {
            if (p->child[i] == s) {
                for (int j = i; j + 1 < p->nchild; j++)
                    p->child[j] = p->child[j + 1];
                p->nchild--;
                break;
            }
        }
        s->parent = NULL;
    }
    s->is_popup = false;
    s->xdg_popup = NULL;
    g_dirty = true;
}

static void popup_res_destroy(struct wl_resource *r)
{
    popup_detach(wl_resource_get_user_data(r));
}

static void popup_destroy_req(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static void popup_grab(struct wl_client *c, struct wl_resource *r,
                       struct wl_resource *seat, uint32_t serial)
{
    (void) c; (void) r; (void) seat; (void) serial;
}

static const struct xdg_popup_interface xdg_popup_impl = {
    .destroy = popup_destroy_req,
    .grab = popup_grab,
};

static void xdg_send_configure(struct surface *s)
{
    if (s->xdg_surface == NULL)
        return;

    if (s->xdg_popup != NULL) {
        int w = s->win_w > 0 ? s->win_w : s->w;
        int h = s->win_h > 0 ? s->win_h : s->h;

        xdg_popup_send_configure(s->xdg_popup, s->popup_rel_x, s->popup_rel_y,
                                 w, h);
        xdg_surface_send_configure(s->xdg_surface, ++g_serial);
        return;
    }
    if (s->xdg_toplevel == NULL)
        return;

    struct wl_array states;

    wl_array_init(&states);
    /* Restore the last size for this app; 0 lets a new app pick its natural
     * dimensions, which the compositor reads from the buffer. */
    window_state_t ws;
    int cw = 0, ch = 0;
    bool restored_max = false;

    if (window_state_load_full(s->app_id, &ws)) {
        int rw = ws.maximized ? ws.mw : ws.nw;
        int rh = ws.maximized ? ws.mh : ws.nh;

        if (rw < 64)
            rw = g_desk_w;
        if (rh < 64)
            rh = g_desk_h - MENUBAR_H - TITLE_H - DOCK_RESERVE;
        if (rw > g_desk_w)
            rw = g_desk_w;
        if (rh > g_desk_h)
            rh = g_desk_h;
        if (rw >= 64 && rh >= 64) {
            cw = rw;
            ch = rh;
            restored_max = ws.maximized;
        }
    }
    if (restored_max) {
        uint32_t *st = wl_array_add(&states, sizeof(uint32_t));

        if (st != NULL)
            *st = XDG_TOPLEVEL_STATE_MAXIMIZED;
    }
    xdg_toplevel_send_configure(s->xdg_toplevel, cw, ch, &states);
    xdg_surface_send_configure(s->xdg_surface, ++g_serial);
    wl_array_release(&states);
}

static void xdg_surface_ack_configure(struct wl_client *c,
                                      struct wl_resource *r, uint32_t serial)
{
    (void) c; (void) r; (void) serial;
}

static void xdg_surface_set_geom(struct wl_client *c, struct wl_resource *r,
                                 int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void) c; (void) x; (void) y;
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL && w > 0 && h > 0) {
        s->win_w = w;
        s->win_h = h;
    }
}

static void xdg_surface_get_popup(struct wl_client *c, struct wl_resource *r,
                                  uint32_t id, struct wl_resource *parent,
                                  struct wl_resource *positioner)
{
    struct surface *s = wl_resource_get_user_data(r);
    struct surface *ps = wl_resource_get_user_data(parent);
    struct positioner *p = wl_resource_get_user_data(positioner);

    if (s == NULL || ps == NULL)
        return;

    int32_t rx = 0, ry = 0;

    if (p != NULL) {
        positioner_place(p, &rx, &ry);
        if (p->w > 0)
            s->win_w = p->w;
        if (p->h > 0)
            s->win_h = p->h;

        /* Slide the popup back inside the desktop when the client asked for it
         * and the popup would overhang an edge. */
        int32_t px = ps->x + rx, py = ps->y + ry;

        if ((p->constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X)
            && s->win_w > 0 && g_desk_w > s->win_w)
            px = clamp_i(px, 0, g_desk_w - s->win_w);
        if ((p->constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y)
            && s->win_h > 0 && g_desk_h > s->win_h)
            py = clamp_i(py, 0, g_desk_h - s->win_h);
        rx = px - ps->x;
        ry = py - ps->y;
    }

    struct wl_resource *res = wl_resource_create(c, &xdg_popup_interface,
                                                 wl_resource_get_version(r),
                                                 id);

    if (res == NULL)
        return;
    wl_resource_set_implementation(res, &xdg_popup_impl, s, popup_res_destroy);
    s->xdg_popup = res;
    s->is_popup = true;
    s->popup_rel_x = rx;
    s->popup_rel_y = ry;
    comp_log("compositor: popup %dx%d parent %d,%d rel %d,%d\n",
             s->win_w, s->win_h, ps->x, ps->y, rx, ry);

    /* Render the popup above its parent as a child at the resolved offset. */
    surface_remove(s);
    s->parent = ps;
    s->sx = rx;
    s->sy = ry;
    if (ps->nchild < MAX_SURF)
        ps->child[ps->nchild++] = s;
    g_dirty = true;
}

static void xdg_set_maximized(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL && s->xdg_toplevel != NULL && !s->maximized)
        win_maximize(s);
}

static void xdg_unset_maximized(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL && s->xdg_toplevel != NULL && s->maximized)
        win_maximize(s);
}

static const struct xdg_toplevel_interface xdg_toplevel_impl = {
    .destroy = xdg_destroy,
    .set_parent = xdg_n_obj,
    .set_title = xdg_set_title,
    .set_app_id = xdg_set_app_id,
    .show_window_menu = xdg_n_show,
    .move = xdg_n_move,
    .resize = xdg_n_resize,
    .set_max_size = xdg_n_wh,
    .set_min_size = xdg_n_wh,
    .set_maximized = xdg_set_maximized,
    .unset_maximized = xdg_unset_maximized,
    .set_fullscreen = xdg_n_obj,
    .unset_fullscreen = xdg_n0,
    .set_minimized = xdg_n0,
};

static void xdg_surface_get_toplevel(struct wl_client *c,
                                     struct wl_resource *r, uint32_t id)
{
    struct surface *s = wl_resource_get_user_data(r);
    struct wl_resource *res = wl_resource_create(c, &xdg_toplevel_interface,
                                                 wl_resource_get_version(r),
                                                 id);

    if (res == NULL)
        return;
    wl_resource_set_implementation(res, &xdg_toplevel_impl, s, NULL);
    if (s != NULL)
        s->xdg_toplevel = res;
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_destroy,
    .get_toplevel = xdg_surface_get_toplevel,
    .get_popup = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_geom,
    .ack_configure = xdg_surface_ack_configure,
};

static void xdg_get_xdg_surface(struct wl_client *c, struct wl_resource *r,
                                uint32_t id, struct wl_resource *surface)
{
    struct surface *s = wl_resource_get_user_data(surface);

    if (s == NULL)
        return;
    struct wl_resource *res = wl_resource_create(c, &xdg_surface_interface,
                                                 wl_resource_get_version(r),
                                                 id);

    if (res == NULL)
        return;
    wl_resource_set_implementation(res, &xdg_surface_impl, s, NULL);
    s->xdg_surface = res;
}

static void xdg_create_positioner(struct wl_client *c, struct wl_resource *r,
                                  uint32_t id)
{
    struct wl_resource *res = wl_resource_create(c, &xdg_positioner_interface,
                                                 wl_resource_get_version(r),
                                                 id);

    if (res == NULL)
        return;
    struct positioner *p = calloc(1, sizeof(*p));

    if (p == NULL) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(res, &xdg_positioner_impl, p, pos_free);
}

static const struct xdg_wm_base_interface xdg_wm_base_impl = {
    .destroy = xdg_destroy,
    .create_positioner = xdg_create_positioner,
    .get_xdg_surface = xdg_get_xdg_surface,
    .pong = xdg_n_u,
};

static void bind_xdg_wm_base(struct wl_client *c, void *data, uint32_t v,
                             uint32_t id)
{
    (void) data;
    struct wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, v, id);

    if (r != NULL)
        wl_resource_set_implementation(r, &xdg_wm_base_impl, NULL, NULL);
}

/* ------------------------------------------------------------------ *
 * zxdg_decoration_manager_v1: a client asks whether it decorates its own
 * toplevel or the compositor does. Honour the requested mode; the default is
 * client-side, so a window is never left without chrome before the compositor
 * draws its own.
 * ------------------------------------------------------------------ */

static void deco_set_mode(struct wl_client *c, struct wl_resource *r,
                          uint32_t mode)
{
    (void) c;
    uint32_t m = (mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE)
        ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
        : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;

    zxdg_toplevel_decoration_v1_send_configure(r, m);
    comp_log("compositor: decoration mode %u\n", m);
}

static void deco_unset_mode(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    zxdg_toplevel_decoration_v1_send_configure(r,
        ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static void deco_res_destroy(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL && s->decoration == r)
        s->decoration = NULL;
}

static const struct zxdg_toplevel_decoration_v1_interface deco_impl = {
    .destroy = xdg_destroy,
    .set_mode = deco_set_mode,
    .unset_mode = deco_unset_mode,
};

static void deco_get_toplevel(struct wl_client *c, struct wl_resource *r,
                              uint32_t id, struct wl_resource *toplevel)
{
    struct surface *s = wl_resource_get_user_data(toplevel);

    if (s == NULL)
        return;
    struct wl_resource *res =
        wl_resource_create(c, &zxdg_toplevel_decoration_v1_interface,
                           wl_resource_get_version(r), id);

    if (res == NULL)
        return;
    wl_resource_set_implementation(res, &deco_impl, s, deco_res_destroy);
    s->decoration = res;
    /* Announce the default mode so the client knows it keeps its own chrome
     * until it asks for server-side. */
    zxdg_toplevel_decoration_v1_send_configure(res,
        ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static const struct zxdg_decoration_manager_v1_interface deco_mgr_impl = {
    .destroy = xdg_destroy,
    .get_toplevel_decoration = deco_get_toplevel,
};

static void bind_decoration(struct wl_client *c, void *data, uint32_t v,
                            uint32_t id)
{
    (void) data;
    struct wl_resource *r = wl_resource_create(c,
        &zxdg_decoration_manager_v1_interface, v, id);

    if (r != NULL)
        wl_resource_set_implementation(r, &deco_mgr_impl, NULL, NULL);
}

/* ------------------------------------------------------------------ *
 * wp_viewporter / wp_viewport: crop and scale a surface. set_destination
 * sets the on-screen size the buffer is scaled to; set_source crops a buffer
 * rectangle that is scaled to that size. The renderer applies both.
 * ------------------------------------------------------------------ */

static void vp_set_source(struct wl_client *c, struct wl_resource *r,
                          wl_fixed_t x, wl_fixed_t y, wl_fixed_t w,
                          wl_fixed_t h)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s == NULL)
        return;
    int sx = wl_fixed_to_int(x), sy = wl_fixed_to_int(y);
    int sw = wl_fixed_to_int(w), sh = wl_fixed_to_int(h);

    if (sw <= 0 || sh <= 0) {
        s->vp_src_set = false;
        return;
    }
    s->vp_sx = sx < 0 ? 0 : sx;
    s->vp_sy = sy < 0 ? 0 : sy;
    s->vp_sw = sw;
    s->vp_sh = sh;
    s->vp_src_set = true;
    g_dirty = true;
}

static void vp_set_destination(struct wl_client *c, struct wl_resource *r,
                               int32_t w, int32_t h)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s == NULL)
        return;
    if (w > 0 && h > 0) {
        s->vp_dw = w;
        s->vp_dh = h;
    } else {
        s->vp_dw = 0;
        s->vp_dh = 0;
    }
    g_dirty = true;
    comp_log("compositor: viewport dest %dx%d\n", s->vp_dw, s->vp_dh);
}

static void vp_res_destroy(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL) {
        if (s->viewport == r)
            s->viewport = NULL;
        s->vp_dw = 0;
        s->vp_dh = 0;
        s->vp_src_set = false;
    }
}

static const struct wp_viewport_interface vp_impl = {
    .destroy = xdg_destroy,
    .set_source = vp_set_source,
    .set_destination = vp_set_destination,
};

static void vp_get_viewport(struct wl_client *c, struct wl_resource *r,
                            uint32_t id, struct wl_resource *surface)
{
    struct surface *s = wl_resource_get_user_data(surface);

    if (s == NULL)
        return;
    struct wl_resource *res = wl_resource_create(c, &wp_viewport_interface,
                                                 wl_resource_get_version(r),
                                                 id);

    if (res == NULL)
        return;
    wl_resource_set_implementation(res, &vp_impl, s, vp_res_destroy);
    s->viewport = res;
}

static const struct wp_viewporter_interface vp_mgr_impl = {
    .destroy = xdg_destroy,
    .get_viewport = vp_get_viewport,
};

static void bind_viewporter(struct wl_client *c, void *data, uint32_t v,
                            uint32_t id)
{
    (void) data;
    struct wl_resource *r = wl_resource_create(c, &wp_viewporter_interface, v,
                                               id);

    if (r != NULL)
        wl_resource_set_implementation(r, &vp_mgr_impl, NULL, NULL);
}

/* ------------------------------------------------------------------ *
 * wl_subcompositor / wl_subsurface: a subsurface draws above its parent
 * at a parent-local offset, not as an independent window.
 * ------------------------------------------------------------------ */

static void sub_set_position(struct wl_client *c, struct wl_resource *r,
                             int32_t x, int32_t y)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL) {
        s->sx = x;
        s->sy = y;
        g_dirty = true;
    }
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = xdg_destroy,
    .set_position = sub_set_position,
    .place_above = xdg_n_obj,
    .place_below = xdg_n_obj,
    .set_sync = xdg_n0,
    .set_desync = xdg_n0,
};

static void sub_get_subsurface(struct wl_client *c, struct wl_resource *r,
                               uint32_t id, struct wl_resource *surface,
                               struct wl_resource *parent)
{
    (void) r;
    struct surface *cs = wl_resource_get_user_data(surface);
    struct surface *ps = wl_resource_get_user_data(parent);

    if (cs == NULL || ps == NULL)
        return;
    struct wl_resource *res = wl_resource_create(c, &wl_subsurface_interface,
                                                 1, id);

    if (res == NULL)
        return;
    wl_resource_set_implementation(res, &subsurface_impl, cs, NULL);
    surface_remove(cs);
    cs->is_subsurf = true;
    cs->parent = ps;
    cs->sx = 0;
    cs->sy = 0;
    if (ps->nchild < MAX_SURF)
        ps->child[ps->nchild++] = cs;
    g_dirty = true;
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = xdg_destroy,
    .get_subsurface = sub_get_subsurface,
};

static void bind_subcompositor(struct wl_client *c, void *data, uint32_t v,
                               uint32_t id)
{
    (void) data;
    struct wl_resource *r = wl_resource_create(c, &wl_subcompositor_interface,
                                               v, id);

    if (r != NULL)
        wl_resource_set_implementation(r, &subcompositor_impl, NULL, NULL);
}

static void comp_create_surface(struct wl_client *c, struct wl_resource *r,
                                uint32_t id)
{
    (void) r;
    if (g_nsurf >= MAX_SURF) {
        wl_client_post_no_memory(c);
        return;
    }
    struct surface *s = calloc(1, sizeof(*s));

    if (s == NULL) {
        wl_client_post_no_memory(c);
        return;
    }
    s->fd = -1;
    s->res = wl_resource_create(c, &wl_surface_interface,
                                wl_resource_get_version(r), id);
    if (s->res == NULL) {
        free(s);
        return;
    }
    wl_resource_set_implementation(s->res, &surface_impl, s, surface_free);
    s->slot = g_next_place++;
    g_surf[g_nsurf++] = s;
    g_desktop_up = true;
}

static void region_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static void region_add(struct wl_client *c, struct wl_resource *r, int32_t x,
                       int32_t y, int32_t w, int32_t h)
{
    (void) c; (void) r; (void) x; (void) y; (void) w; (void) h;
}

static const struct wl_region_interface region_impl = {
    region_destroy, region_add, region_add
};

static void comp_create_region(struct wl_client *c, struct wl_resource *r,
                               uint32_t id)
{
    (void) r;
    struct wl_resource *res = wl_resource_create(c, &wl_region_interface, 1,
                                                 id);

    if (res != NULL)
        wl_resource_set_implementation(res, &region_impl, NULL, NULL);
}

static const struct wl_compositor_interface comp_impl = {
    comp_create_surface, comp_create_region
};

static void bind_compositor(struct wl_client *c, void *data, uint32_t ver,
                            uint32_t id)
{
    (void) data;
    struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface,
                                               ver, id);

    if (r != NULL)
        wl_resource_set_implementation(r, &comp_impl, NULL, NULL);
}

static void kb_destroy(struct wl_resource *r)
{
    for (int i = 0; i < g_nseat; i++)
        if (g_seat[i].keyboard == r)
            g_seat[i].keyboard = NULL;
}

static void kb_release(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static const struct wl_keyboard_interface keyboard_impl = { kb_release };

static void ptr_destroy(struct wl_resource *r)
{
    for (int i = 0; i < g_nseat; i++)
        if (g_seat[i].pointer == r)
            g_seat[i].pointer = NULL;
}

static void ptr_release(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static void ptr_set_cursor(struct wl_client *c, struct wl_resource *r,
                           uint32_t serial, struct wl_resource *surf, int32_t hx,
                           int32_t hy)
{
    (void) c; (void) r; (void) serial; (void) surf; (void) hx; (void) hy;
}

static const struct wl_pointer_interface pointer_impl = {
    ptr_set_cursor, ptr_release
};

static uint32_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t) (ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* Send a key to the focused client's keyboard resource. */
static void kb_send_key(uint8_t ch)
{
    int shift = 0, ctrl = 0;
    uint32_t code = ascii_evdev_key(ch, &shift, &ctrl);

    if (g_focus == NULL || code == 0)
        return;
    struct seat_client *sc = seat_for(wl_resource_get_client(g_focus->res),
                                      false);

    if (sc == NULL || sc->keyboard == NULL)
        return;
    uint32_t t = now_ms();
    uint32_t mods = (shift ? 1u : 0u) | (ctrl ? 4u : 0u);

    if (mods != g_kb_mods) {
        g_kb_mods = mods;
        wl_keyboard_send_modifiers(sc->keyboard, ++g_serial, mods, 0, 0, 0);
    }
    wl_keyboard_send_key(sc->keyboard, ++g_serial, t, code,
                         WL_KEYBOARD_KEY_STATE_PRESSED);
    wl_keyboard_send_key(sc->keyboard, ++g_serial, t, code,
                         WL_KEYBOARD_KEY_STATE_RELEASED);
}

static void subscribe_keys(void)
{
    g_tty_ep = sys_service_endpoint(6);
    if (g_tty_ep < 0)
        return;
    g_notify_ep = sys_ep_create();
    if (g_notify_ep < 0)
        return;
    int64_t sh = sys_handle_dup(g_notify_ep);

    if (sh < 0)
        return;
    sys_ipc_msg_t m;

    memset(&m, 0, sizeof(m));
    m.tag = TTY_KEY_SUBSCRIBE;
    m.xfer[0] = (uint64_t) sh;
    m.xfer_count = 1;
    int r = sys_ipc_send(g_tty_ep, &m);

    memset(&m, 0, sizeof(m));
    m.tag = TTY_SETMODE;
    m.words[0] = 0;
    m.words[1] = 0;
    sys_ipc_send(g_tty_ep, &m);
    memset(&m, 0, sizeof(m));
    m.tag = TTY_KEY_ROUTE;
    m.words[0] = 0;
    sys_ipc_send(g_tty_ep, &m);
    comp_log("compositor: seat tty_ep=%d notify_ep=%d sub=%d\n",
           (int) g_tty_ep, (int) g_notify_ep, r);
    fflush(stdout);
}

static void seat_get_pointer(struct wl_client *c, struct wl_resource *r,
                             uint32_t id)
{
    struct wl_resource *res = wl_resource_create(c, &wl_pointer_interface,
                                                 wl_resource_get_version(r), id);

    if (res == NULL)
        return;
    wl_resource_set_implementation(res, &pointer_impl, NULL, ptr_destroy);
    struct seat_client *sc = seat_for(c, true);

    if (sc != NULL)
        sc->pointer = res;
}

static void seat_get_keyboard(struct wl_client *c, struct wl_resource *r,
                              uint32_t id)
{
    struct wl_resource *res = wl_resource_create(c, &wl_keyboard_interface,
                                                 wl_resource_get_version(r), id);

    if (res == NULL)
        return;
    wl_resource_set_implementation(res, &keyboard_impl, NULL, kb_destroy);
    struct seat_client *sc = seat_for(c, true);

    if (sc != NULL)
        sc->keyboard = res;
    int fd = memfd_create("keymap", 0);

    if (fd >= 0 && ftruncate(fd, 1) == 0)
        wl_keyboard_send_keymap(res, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, fd, 1);
    if (fd >= 0)
        close(fd);
    wl_keyboard_send_repeat_info(res, 25, 400);
    wl_keyboard_send_modifiers(res, ++g_serial, 0, 0, 0, 0);
    if (g_focus != NULL && wl_resource_get_client(g_focus->res) == c) {
        struct wl_array keys;

        wl_array_init(&keys);
        wl_keyboard_send_enter(res, ++g_serial, g_focus->res, &keys);
        wl_array_release(&keys);
    }
}

static void seat_get_touch(struct wl_client *c, struct wl_resource *r,
                           uint32_t id)
{
    (void) r;
    struct wl_resource *res = wl_resource_create(c, &wl_touch_interface, 1, id);

    if (res != NULL)
        wl_resource_set_implementation(res, NULL, NULL, NULL);
}

static void seat_release(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static const struct wl_seat_interface seat_impl = {
    seat_get_pointer, seat_get_keyboard, seat_get_touch, seat_release
};

static void bind_seat(struct wl_client *c, void *data, uint32_t ver,
                      uint32_t id)
{
    (void) data;
    struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, ver, id);

    if (r == NULL)
        return;
    wl_resource_set_implementation(r, &seat_impl, NULL, NULL);
    if (ver >= 2)
        wl_seat_send_name(r, "seat0");
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_KEYBOARD
                              | WL_SEAT_CAPABILITY_POINTER);
}

static void out_release(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static const struct wl_output_interface output_impl = { out_release };

static void bind_output(struct wl_client *c, void *data, uint32_t ver,
                        uint32_t id)
{
    (void) data;
    struct wl_resource *r = wl_resource_create(c, &wl_output_interface, ver, id);

    if (r == NULL)
        return;
    wl_resource_set_implementation(r, &output_impl, NULL, NULL);
    wl_output_send_geometry(r, 0, 0, g_desk_w, g_desk_h, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "HanOS", "fb", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        g_desk_w, g_desk_h, 60000);
    if (ver >= 2)
        wl_output_send_scale(r, 1);
    if (ver >= 4)
        wl_output_send_name(r, "WL-1");
    if (ver >= 4)
        wl_output_send_description(r, "HanOS framebuffer");
    wl_output_send_done(r);
}

static void surface_local_xy(struct surface *s, int32_t *ox, int32_t *oy)
{
    int32_t x = g_ptr_x - s->x, y = g_ptr_y - s->y;
    int dw = dest_w(s), dh = dest_h(s);

    if (s->vp_dw > 0 && dw > 0 && s->w > 0 && dw != s->w)
        x = (int32_t) ((int64_t) x * s->w / dw);
    if (s->vp_dh > 0 && dh > 0 && s->h > 0 && dh != s->h)
        y = (int32_t) ((int64_t) y * s->h / dh);
    *ox = x;
    *oy = y;
}

static void pointer_focus_event(struct surface *s)
{
    if (s == g_hover)
        return;
    if (g_hover != NULL) {
        struct seat_client *sc = seat_for(wl_resource_get_client(g_hover->res),
                                          false);

        if (sc != NULL && sc->pointer != NULL)
            wl_pointer_send_leave(sc->pointer, ++g_serial, g_hover->res);
    }
    if (s != NULL) {
        struct seat_client *sc = seat_for(wl_resource_get_client(s->res),
                                          false);

        if (sc != NULL && sc->pointer != NULL) {
            int32_t lx, ly;

            surface_local_xy(s, &lx, &ly);
            wl_pointer_send_enter(sc->pointer, ++g_serial, s->res,
                                  wl_fixed_from_int(lx),
                                  wl_fixed_from_int(ly));
        }
    }
    g_hover = s;
}

/* Configure a toplevel to a fixed size with the matching state. */
static void xdg_configure_size(struct surface *s, int w, int h, bool maximized)
{
    if (s->xdg_toplevel == NULL)
        return;

    struct wl_array states;

    wl_array_init(&states);
    uint32_t st = maximized ? XDG_TOPLEVEL_STATE_MAXIMIZED
        : XDG_TOPLEVEL_STATE_ACTIVATED;
    uint32_t *p = wl_array_add(&states, sizeof st);

    if (p != NULL)
        *p = st;
    xdg_toplevel_send_configure(s->xdg_toplevel, w, h, &states);
    if (s->xdg_surface != NULL)
        xdg_surface_send_configure(s->xdg_surface, ++g_serial);
    wl_array_release(&states);
}

/* Toggle maximize/restore. The destination size scales the existing buffer so
 * the window fills the desktop even before the client reacts to the configure. */
static void win_maximize(struct surface *s)
{
    int tx, ty, tw, th, fvpw, fvph;

    finish_geom_anim(s);
    if (s->anim_kind == 3) {
        s->anim_kind = 0;
        s->anim_p = 1.0f;
    }
    if (!s->maximized) {
        s->save_x = s->x;
        s->save_y = s->y;
        s->save_vp_dw = s->vp_dw;
        s->save_vp_dh = s->vp_dh;
        s->save_w = s->w;
        s->save_h = s->h;
        s->maximized = true;
        s->minimized = false;
        tx = 0;
        ty = MENUBAR_H + TITLE_H;
        tw = g_desk_w;
        th = g_desk_h - MENUBAR_H - TITLE_H - DOCK_RESERVE;
        if (th < TITLE_H)
            th = TITLE_H;
        fvpw = tw;
        fvph = th;
        xdg_configure_size(s, g_desk_w, th, true);
    } else {
        s->maximized = false;
        tx = s->save_x;
        ty = s->save_y;
        fvpw = s->save_vp_dw;
        fvph = s->save_vp_dh;
        tw = fvpw > 0 ? fvpw : s->save_w;
        th = fvph > 0 ? fvph : s->save_h;
        xdg_configure_size(s, tw, th, false);
    }
    s->gx0 = s->x;
    s->gy0 = s->y;
    s->gw0 = dest_w(s);
    s->gh0 = dest_h(s);
    s->gx1 = tx;
    s->gy1 = ty;
    s->gw1 = tw > 0 ? tw : 1;
    s->gh1 = th > 0 ? th : 1;
    s->gvp1_w = fvpw;
    s->gvp1_h = fvph;
    s->geom_anim = true;
    s->geom_start = now_ms();
    s->geom_p = 0.0f;
    g_dirty = true;
}

static void gpu_cursor_pos(int32_t x, int32_t y)
{
    if (!g_win_active || g_gpu_ep <= 0)
        return;
    sys_ipc_msg_t m;

    memset(&m, 0, sizeof(m));
    m.tag = GPU_CURSOR_POS;
    m.words[0] = (uint64_t) (int64_t) x;
    m.words[1] = (uint64_t) (int64_t) y;
    sys_ipc_send(g_gpu_ep, &m);
}

static void pointer_scroll(int32_t wheel)
{
    struct surface *under = surface_at(g_ptr_x, g_ptr_y);

    if (under == NULL || !g_logged_in)
        return;
    struct seat_client *sc = seat_for(wl_resource_get_client(under->res),
                                      false);

    if (sc == NULL || sc->pointer == NULL)
        return;
    int32_t value = -wheel * 3;

    if (wl_resource_get_version(sc->pointer) >= 5)
        wl_pointer_send_axis_source(sc->pointer,
                                    WL_POINTER_AXIS_SOURCE_WHEEL);
    wl_pointer_send_axis(sc->pointer, now_ms(),
                         WL_POINTER_AXIS_VERTICAL_SCROLL,
                         wl_fixed_from_int(value));
    if (wl_resource_get_version(sc->pointer) >= 5)
        wl_pointer_send_frame(sc->pointer);
}

static void update_menu_hover(void)
{
    int ah = -1, ph = -1;
    int y0 = MENUBAR_H + 4;
    struct surface *f = menu_focus_surface();

    if (!g_logged_in) {
        if (g_apple_hover != -1 || g_app_hover != -1) {
            g_apple_hover = -1;
            g_app_hover = -1;
            g_dirty = true;
        }
        return;
    }
    bool any_open = g_menu_open || (f != NULL && g_open_menu >= 0
                                    && g_open_menu < f->menu_count);

    if (any_open && g_ptr_y < MENUBAR_H) {
        if (g_ptr_x < 30) {
            if (!g_menu_open) {
                g_menu_open = true;
                g_open_menu = -1;
                g_apple_hover = -1;
                g_app_hover = -1;
                g_dirty = true;
            }
        } else if (f != NULL) {
            int hit = -1;

            for (int i = 0; i < g_mb_menucount && i < f->menu_count; i++) {
                if (g_ptr_x >= g_mb_menux[i] - 4
                    && g_ptr_x < g_mb_menux[i] + g_mb_menuw[i] + 8) {
                    hit = i;
                    break;
                }
            }
            if (hit >= 0 && (g_menu_open || g_open_menu != hit)) {
                g_menu_open = false;
                g_open_menu = hit;
                g_apple_hover = -1;
                g_app_hover = -1;
                g_dirty = true;
            }
        }
    }
    if (g_menu_open && g_ptr_x >= 8 && g_ptr_x < 8 + 210
        && g_ptr_y >= y0 && g_ptr_y < y0 + MENU_N * 26) {
        int r = (g_ptr_y - y0) / 26;

        if (r >= 0 && r < MENU_N)
            ah = r;
    }
    if (f != NULL && g_open_menu >= 0 && g_open_menu < f->menu_count) {
        int mi = g_open_menu;
        int dx = g_mb_menux[mi] < 8 ? 8 : g_mb_menux[mi];
        int rows = f->menu_defs[mi].item_count;

        if (rows > 16)
            rows = 16;
        if (g_ptr_x >= dx && g_ptr_x < dx + 220 && g_ptr_y >= y0
            && g_ptr_y < y0 + rows * 26) {
            int r = (g_ptr_y - y0) / 26;

            if (r >= 0 && r < rows)
                ph = r;
        }
    }
    if (ah != g_apple_hover || ph != g_app_hover) {
        g_apple_hover = ah;
        g_app_hover = ph;
        g_dirty = true;
    }
}

static void pointer_move(int32_t dx, int32_t dy, uint32_t buttons)
{
    g_ptr_x = clamp_i(g_ptr_x + dx, 0, g_desk_w - 1);
    g_ptr_y = clamp_i(g_ptr_y + dy, 0, g_desk_h - 1);
    gpu_cursor_pos(g_ptr_x, g_ptr_y);
    /* The framebuffer path and the hardware-rain path draw a software
     * cursor: Skylake plane 3 is exclusive with the legacy cursor. */
    if (!g_win_active || g_hw_rain)
        g_dirty = true;
    if (!g_logged_in) {
        uint32_t pressed = buttons & ~g_ptr_buttons;
        uint32_t released = g_ptr_buttons & ~buttons;
        bool inside = login_button_hit(g_ptr_x, g_ptr_y);

        if (inside != g_login_hover) {
            g_login_hover = inside;
            g_dirty = true;
        }
        if (pressed & 0x1) {
            g_login_down = inside;
            g_login_cursor_on = true;
            g_dirty = true;
        }
        if (released & 0x1) {
            bool fire = g_login_down && inside;

            g_login_down = false;
            g_dirty = true;
            if (fire)
                login_submit();
        }
        g_ptr_buttons = buttons;
        update_cursor_shape();
        return;
    }

    bool in_corner = (g_ptr_x < 6 && g_ptr_y < 6);

    if (in_corner && !g_hot_in && !g_expose_open && !g_switcher_open
        && !(buttons & 0x1) && !(g_ptr_buttons & 0x1))
        expose_open();
    g_hot_in = in_corner;
    if (g_expose_open) {
        int hov = expose_hit(g_ptr_x, g_ptr_y);

        if (hov != g_expose_hover) {
            g_expose_hover = hov;
            g_dirty = true;
        }
        uint32_t pressed = buttons & ~g_ptr_buttons;

        if (pressed & 0x1) {
            struct expose_tile tiles[EXPOSE_MAX];
            int n = expose_layout(tiles, EXPOSE_MAX);

            if (hov >= 0 && hov < n) {
                struct surface *s = tiles[hov].s;

                expose_close();
                surface_raise(s);
                focus_surface(s);
            } else {
                expose_close();
            }
            g_dirty = true;
        }
        g_ptr_buttons = buttons;
        return;
    }

    int dh = dock_hit(g_ptr_x, g_ptr_y);

    if (dh != g_dock_hover) {
        g_dock_hover = dh;
        g_dirty = true;
    }
    update_menu_hover();

    if (g_drag != NULL && (buttons & 0x1)) {
        g_drag->x = clamp_i(g_ptr_x - g_drag_ox, 0,
                            g_desk_w - dest_w(g_drag));
        g_drag->y = clamp_i(g_ptr_y - g_drag_oy, MENUBAR_H + TITLE_H,
                            g_desk_h - dest_h(g_drag));
        g_dirty = true;
    }
    if (g_resize != NULL && (buttons & 0x1)) {
        int nw = g_ptr_x - g_resize->x;
        int nh = g_ptr_y - g_resize->y;

        if (nw < 160)
            nw = 160;
        if (nh < 100)
            nh = 100;
        if (nw > g_desk_w - g_resize->x)
            nw = g_desk_w - g_resize->x;
        if (nh > g_desk_h - g_resize->y)
            nh = g_desk_h - g_resize->y;
        g_resize->vp_dw = nw;
        g_resize->vp_dh = nh;
        g_dirty = true;
    }

    struct surface *under = surface_at(g_ptr_x, g_ptr_y);
    struct surface *ptr_target =
        (g_ptr_grab != NULL && (g_ptr_buttons & 0x1)) ? g_ptr_grab : under;

    pointer_focus_event(ptr_target);
    if (ptr_target != NULL) {
        struct seat_client *sc = seat_for(wl_resource_get_client(ptr_target->res),
                                          false);

        if (sc != NULL && sc->pointer != NULL) {
            int32_t lx, ly;

            surface_local_xy(ptr_target, &lx, &ly);
            wl_pointer_send_motion(sc->pointer, now_ms(),
                                   wl_fixed_from_int(lx),
                                   wl_fixed_from_int(ly));
        }
    }
    static struct surface *hover_title;
    struct surface *nt = NULL;

    if (g_focus != NULL && g_focus->xdg_toplevel != NULL) {
        int ly = g_focus->y - TITLE_H / 2;

        if (g_ptr_x >= g_focus->x + 10 && g_ptr_x <= g_focus->x + 62
            && g_ptr_y >= ly - 7 && g_ptr_y <= ly + 7)
            nt = g_focus;
    }
    if (nt != hover_title) {
        hover_title = nt;
        g_dirty = true;
    }

    uint32_t pressed = buttons & ~g_ptr_buttons;
    uint32_t released = g_ptr_buttons & ~buttons;

    if (pressed & 0x1) {
        bool mhandled;

        g_ui_press = false;
        if (g_about_open) {
            g_about_open = false;
            g_dirty = true;
        }
        mhandled = menubar_press(g_ptr_x, g_ptr_y);
        if (mhandled)
            g_ui_press = true;

        if (!mhandled) {
        int di = dock_hit(g_ptr_x, g_ptr_y);

        if (di >= 0) {
            g_ui_press = true;
            struct surface *rep[DOCK_MAX_APPS];
            char ids[DOCK_MAX_APPS][64];
            int dn = dock_collect(rep, ids);

            if (di < dn) {
                struct surface *d = rep[di];

                if (d == NULL) {
                    dock_launch(ids[di]);
                } else if (d->minimized) {
                    window_restore(d);
                    surface_raise(d);
                    focus_surface(d);
                    comp_log("compositor: dock %d focus\n", di);
                    fflush(stdout);
                } else if (g_focus == d) {
                    window_minimize(d);
                    comp_log("compositor: dock %d minimize\n", di);
                    fflush(stdout);
                } else {
                    surface_raise(d);
                    focus_surface(d);
                    comp_log("compositor: dock %d focus\n", di);
                    fflush(stdout);
                }
                g_dirty = true;
            }
        } else {
        struct surface *s = surface_at(g_ptr_x, g_ptr_y);

        if (s != NULL) {
            int dw = dest_w(s), dh = dest_h(s);
            bool handled = false;

            if (s->xdg_toplevel != NULL && g_ptr_y < s->y
                && g_ptr_y >= s->y - TITLE_H) {
                int ly = s->y - TITLE_H / 2;
                int ex, ey;

                ex = g_ptr_x - (s->x + 16); ey = g_ptr_y - ly;
                if (ex * ex + ey * ey <= 49) {
                    xdg_toplevel_send_close(s->xdg_toplevel);
                    comp_log("compositor: close %dx%d\n", s->w, s->h);
                    handled = true;
                }
                ex = g_ptr_x - (s->x + 36);
                if (!handled && ex * ex + ey * ey <= 49) {
                    if (s->minimized)
                        window_restore(s);
                    else
                        window_minimize(s);
                    comp_log("compositor: minimize=%d\n", (int)s->minimized);
                    handled = true;
                }
                ex = g_ptr_x - (s->x + 56);
                if (!handled && ex * ex + ey * ey <= 49) {
                    win_maximize(s);
                    comp_log("compositor: maximize=%d\n", (int)s->maximized);
                    handled = true;
                }
            }
            /* Bottom-right corner drag to resize. */
            if (!handled && !s->minimized && !s->maximized
                && g_ptr_x >= s->x + dw - 16 && g_ptr_y >= s->y + dh - 16) {
                g_resize = s;
                handled = true;
                comp_log("compositor: resize %dx%d\n", dw, dh);
            }

            if (!s->minimized) {
                surface_raise(s);
                focus_surface(s);
            }
            if (!handled && !s->minimized) {
                bool title = s->xdg_toplevel != NULL && g_ptr_y < s->y
                    && g_ptr_y >= s->y - TITLE_H;

                if (title) {
                    g_drag = s;
                    g_drag_ox = g_ptr_x - s->x;
                    g_drag_oy = g_ptr_y - s->y;
                }
                comp_log("compositor: click focus %dx%d at %d,%d\n",
                         s->w, s->h, s->x, s->y);
            }
            if (handled || g_drag == s)
                g_ui_press = true;
            if (handled)
                fflush(stdout);
        }
        }
        }
    }
    if (released & 0x1) {
        if (g_drag != NULL) {
            comp_log("compositor: drag end at %d,%d\n", g_drag->x,
                     g_drag->y);
            window_state_save(g_drag);
            fflush(stdout);
        }
        if (g_resize != NULL) {
            xdg_configure_size(g_resize, dest_w(g_resize), dest_h(g_resize),
                               false);
            window_state_save(g_resize);
            g_resize = NULL;
        }
        g_drag = NULL;
    }
    struct surface *btn_target = (g_ptr_grab != NULL) ? g_ptr_grab : under;

    if (btn_target != NULL && !g_ui_press) {
        struct seat_client *sc = seat_for(wl_resource_get_client(btn_target->res),
                                          false);

        if (sc != NULL && sc->pointer != NULL) {
            if (pressed & 0x1) {
                wl_pointer_send_button(sc->pointer, ++g_serial, now_ms(),
                                       0x110, WL_POINTER_BUTTON_STATE_PRESSED);
                if (g_ptr_grab == NULL) {
                    update_cursor_shape();
                    g_grab_shape = g_cursor_shape;
                    g_ptr_grab = btn_target;
                }
            }
            if (released & 0x1)
                wl_pointer_send_button(sc->pointer, ++g_serial, now_ms(),
                                       0x110, WL_POINTER_BUTTON_STATE_RELEASED);
            if (pressed & 0x2)
                wl_pointer_send_button(sc->pointer, ++g_serial, now_ms(),
                                       0x111, WL_POINTER_BUTTON_STATE_PRESSED);
            if (released & 0x2)
                wl_pointer_send_button(sc->pointer, ++g_serial, now_ms(),
                                       0x111, WL_POINTER_BUTTON_STATE_RELEASED);
        }
    }
    if (released & 0x1) {
        if (g_ptr_grab != NULL) {
            g_ptr_grab = NULL;
            pointer_focus_event(surface_at(g_ptr_x, g_ptr_y));
        }
        g_ui_press = false;
    }
    g_ptr_buttons = buttons;
    update_cursor_shape();
}


static void present_win(int idx)
{
    int64_t rep = sys_ep_create();

    if (rep < 0)
        return;
    int64_t rep_send = sys_handle_dup(rep);

    if (rep_send < 0) {
        sys_handle_close(rep);
        return;
    }
    sys_ipc_msg_t m;

    memset(&m, 0, sizeof(m));
    m.tag = GPU_WINDOW_FRAME;
    m.words[0] = (uint64_t) (int64_t) idx;
    m.words[1] = g_dmg_words[0];
    m.words[2] = g_dmg_words[1];
    m.words[3] = g_dmg_words[2];
    m.words[4] = g_dmg_words[3];
    m.words[5] = g_dmg_words[4];
    m.xfer[0] = (uint64_t) rep_send;
    m.xfer_count = 1;
    if (sys_ipc_send(g_gpu_ep, &m) == 0) {
        sys_ipc_msg_t r;

        sys_ipc_recv_timeout(rep, &r, 1500);
    }
    sys_handle_close(rep);
}

static void setup_gpu_window(void)
{
    int64_t ep = sys_service_endpoint(9);

    for (int attempt = 0; ep > 0 && attempt < 10; attempt++) {
        int64_t rep = sys_ep_create();

        if (rep < 0)
            break;
        int64_t rep_send = sys_handle_dup(rep);

        if (rep_send < 0) {
            sys_handle_close(rep);
            break;
        }
        sys_ipc_msg_t m;

        memset(&m, 0, sizeof(m));
        m.tag = GPU_WINDOW_SURFACE;
        m.xfer[0] = (uint64_t) rep_send;
        m.xfer_count = 1;
        if (sys_ipc_send(ep, &m) == 0) {
            sys_ipc_msg_t r;

            if (sys_ipc_recv_timeout(rep, &r, 1000) == 0
                && (int64_t) r.words[0] == 0 && r.xfer_count >= 2) {
                int64_t h0 = (int64_t) r.xfer[0];
                int64_t h1 = (int64_t) r.xfer[1];
                int w = (int) r.words[1], h = (int) r.words[2];
                int stride = (int) r.words[3];

                if (w >= 64 && h >= 64
                    && sys_mem_map(h0, WIN_VADDR0,
                                   PROT_READ | PROT_WRITE) == 0
                    && sys_mem_map(h1, WIN_VADDR1,
                                   PROT_READ | PROT_WRITE) == 0) {
                    g_win[0] = (uint32_t *) WIN_VADDR0;
                    g_win[1] = (uint32_t *) WIN_VADDR1;
                    g_win_pitch = stride;
                    g_win_back = 0;
                    g_win_active = true;
                    g_gpu_ep = ep;
                    sys_handle_close(h0);
                    sys_handle_close(h1);
                    sys_handle_close(rep);
                    comp_log("compositor: window layer %dx%d stride %d\n",
                             w, h, stride);
                    return;
                }
                sys_handle_close(h0);
                sys_handle_close(h1);
            }
        }
        sys_handle_close(rep);
        struct timespec d = { 0, 100 * 1000 * 1000 };

        nanosleep(&d, NULL);
        if (ep <= 0)
            ep = sys_service_endpoint(9);
    }
    comp_log("compositor: window layer unavailable, framebuffer path\n");
}

/* Draw a surface at screen (bx,by), then its subsurfaces above it at their
 * parent-local offsets. */
/* ------------------------------------------------------------------ *
 * Server-side window chrome and FreeType text.
 * ------------------------------------------------------------------ */

static FT_Library g_ft;
static FT_Face g_ui, g_cjk, g_emoji;
static uint8_t *g_ui_buf, *g_cjk_buf;
static bool g_ft_ok;
static bool g_cjk_tried;

/* Read a whole font file in one large read. FreeType's stdio stream issues
 * small fread calls, and each VFS read round-trip is expensive at boot. */
static uint8_t *read_file(const char *path, uint64_t *out_len)
{
    int fd = open(path, 0);

    if (fd < 0)
        return NULL;
    long n = (long) lseek(fd, 0, SEEK_END);

    if (n <= 0) {
        close(fd);
        return NULL;
    }
    lseek(fd, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t) n);
    long got = 0;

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
    if (got != n) {
        free(buf);
        return NULL;
    }
    *out_len = (uint64_t) n;
    return buf;
}

static void cjk_load(void)
{
    if (g_cjk_tried || g_ft == NULL)
        return;
    g_cjk_tried = true;
    uint64_t n = 0;
    uint8_t *b = read_file("/data/usr/share/fonts/NotoSansSC.ttf", &n);

    if (b != NULL
        && FT_New_Memory_Face(g_ft, b, (FT_Long) n, 0, &g_cjk) != 0)
        g_cjk = NULL;
    if (g_cjk != NULL) {
        g_cjk_buf = b;
        g_ft_ok = true;
    } else if (b != NULL) {
        free(b);
    }
}

static void chrome_init(void)
{
    if (FT_Init_FreeType(&g_ft) != 0) {
        comp_log("compositor: freetype init failed\n");
        return;
    }
    uint64_t n = 0;
    uint8_t *b = read_file("/usr/share/fonts/Inter.ttf", &n);

    if (b != NULL
        && FT_New_Memory_Face(g_ft, b, (FT_Long) n, 0, &g_ui) != 0)
        g_ui = NULL;
    if (g_ui != NULL)
        g_ui_buf = b;
    else if (b != NULL)
        free(b);
    /* The CJK face lives on the data partition and is large. Defer it until a
     * title or menu actually requests a CJK glyph. */
    g_cjk = NULL;
    g_ft_ok = (g_ui != NULL || g_emoji != NULL);
    comp_log("compositor: fonts ui=%d cjk=lazy emoji=%d\n", g_ui != NULL,
             g_emoji != NULL);
}

static void chrome_px(uint32_t * desk, int rw, int x, int y, uint32_t c)
{
    if (x < 0 || x >= rw || y < 0 || y >= g_desk_h)
        return;
    desk[(size_t) y * rw + x] = c;
}

static void chrome_blend(uint32_t * desk, int rw, int x, int y,
                         uint32_t argb);
static float aa_sqrt(float v);

/* Antialiased thick line: per pixel, blend argb by its distance to the segment.
 * This keeps the traffic-light glyphs smooth instead of a hard Bresenham
 * staircase. */
static void chrome_line(uint32_t * desk, int rw, int x0, int y0, int x1,
                        int y1, uint32_t argb)
{
    float ax = x0 + 0.5f, ay = y0 + 0.5f;
    float bx = x1 + 0.5f, by = y1 + 0.5f;
    float dx = bx - ax, dy = by - ay;
    float len2 = dx * dx + dy * dy;
    const float r = 1.0f;

    if (len2 < 0.0001f)
        len2 = 0.0001f;

    int minx = (x0 < x1 ? x0 : x1) - 2;
    int maxx = (x0 > x1 ? x0 : x1) + 2;
    int miny = (y0 < y1 ? y0 : y1) - 2;
    int maxy = (y0 > y1 ? y0 : y1) + 2;
    uint32_t sa = (argb >> 24);

    for (int y = miny; y <= maxy; y++)
        for (int x = minx; x <= maxx; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float t = ((px - ax) * dx + (py - ay) * dy) / len2;

            if (t < 0.0f)
                t = 0.0f;
            else if (t > 1.0f)
                t = 1.0f;
            float cx = ax + t * dx, cy = ay + t * dy;
            float ddx = px - cx, ddy = py - cy;
            float dist = aa_sqrt(ddx * ddx + ddy * ddy);
            float cov = r + 0.5f - dist;

            if (cov <= 0.0f)
                continue;
            if (cov > 1.0f)
                cov = 1.0f;
            uint32_t a = (uint32_t) ((float) sa * cov);

            if (a != 0)
                chrome_blend(desk, rw, x, y, (a << 24) | (argb & 0xFFFFFFu));
        }
}

/* Premultiplied-alpha over of a straight-alpha colour onto the desk layer.
 * Stores premultiplied colour and alpha so translucent panels and text keep
 * a correct alpha when the GPU or framebuffer path scans the layer out. */
static void chrome_blend(uint32_t * desk, int rw, int x, int y, uint32_t argb)
{
    if (x < 0 || x >= rw || y < 0 || y >= g_desk_h)
        return;
    uint32_t sa = (argb >> 24) & 0xff;

    if (sa == 0)
        return;
    uint32_t *pp = &desk[(size_t) y * rw + x];

    if (sa >= 255) {
        *pp = argb | 0xFF000000u;
        return;
    }
    uint32_t sr = (argb >> 16) & 0xff, sg = (argb >> 8) & 0xff, sb = argb & 0xff;
    uint32_t pr = sr * sa / 255, pg = sg * sa / 255, pb = sb * sa / 255;
    uint32_t d = *pp;
    uint32_t da = d >> 24;
    uint32_t ia = 255 - sa;
    uint32_t dr = (d >> 16) & 0xff, dg = (d >> 8) & 0xff, db = d & 0xff;
    uint32_t r = pr + dr * ia / 255;
    uint32_t g = pg + dg * ia / 255;
    uint32_t b = pb + db * ia / 255;
    uint32_t a = sa + da * ia / 255;

    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    if (a > 255) a = 255;
    *pp = (a << 24) | (r << 16) | (g << 8) | b;
}

/* Blend color c at an 0..16 coverage so curved edges are antialiased. */
/* sqrt for analytic coverage; Newton iteration, no libm. */
static float aa_sqrt(float v)
{
    if (v <= 0.0f)
        return 0.0f;
    float g = v * 0.5f + 0.5f;

    for (int i = 0; i < 10; i++)
        g = 0.5f * (g + v / g);
    return g;
}

static void chrome_fill( uint32_t * desk, int rw, int x, int y, int w, int h,
                         uint32_t c)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            chrome_px(desk, rw, x + i, y + j, c);
}

static void chrome_circle( uint32_t * desk, int rw, int cx, int cy, int r,
                           uint32_t c)
{
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++) {
            /* Analytic coverage: distance to the edge, clamped to one pixel. */
            float d = aa_sqrt((float) (dx * dx + dy * dy));
            float cov = (float) r + 0.5f - d;
            uint32_t a;

            if (cov <= 0.0f)
                continue;
            if (cov > 1.0f)
                cov = 1.0f;
            a = (uint32_t) (cov * 255.0f + 0.5f);
            if (a == 0)
                continue;
            chrome_blend(desk, rw, cx + dx, cy + dy,
                         (a << 24) | (c & 0xffffffu));
        }
}

static uint32_t utf8_next(const char **ps)
{
    const uint8_t *p = (const uint8_t *) *ps;
    uint32_t c = *p++;

    if (c >= 0x80) {
        if ((c & 0xE0) == 0xC0) {
            c = ((c & 0x1F) << 6) | (*p++ & 0x3F);
        } else if ((c & 0xF0) == 0xE0) {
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
    if (g_emoji != NULL
        && ((cp >= 0x1F000 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF)
            || (cp >= 0x1F1E6 && cp <= 0x1F1FF)))
        return g_emoji;
    if ((cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF)
        || (cp >= 0x3000 && cp <= 0x30FF) || (cp >= 0xFF00 && cp <= 0xFFEF)) {
        if (g_cjk == NULL && !g_cjk_tried)
            cjk_load();
        if (g_cjk != NULL)
            return g_cjk;
    }
    return (g_ui != NULL) ? g_ui : g_cjk;
}

/* Draw a UTF-8 string with the FreeType faces. y is the top of the line. */
/* Cache of rasterised glyph bitmaps keyed by (face, codepoint, pixel size).
 * Re-rasterising menu-bar and title text every frame is a large part of the
 * software render cost, so rasterise once and blit from the copy. */
#define GLYPH_CACHE_N 512
/** @brief Rasterised FreeType glyph cache entry. */
struct glyph_ent {
    bool used;
    FT_Face face;
    uint32_t cp;
    int px;
    int mode;                   /* 0 gray, 1 bgra, -1 none */
    int w, rows, pitch, left, top, adv;
    uint8_t *bm;
};
static struct glyph_ent g_gc[GLYPH_CACHE_N];
static int g_gc_next;

static struct glyph_ent *glyph_find(FT_Face f, uint32_t cp, int px)
{
    for (int i = 0; i < GLYPH_CACHE_N; i++) {
        struct glyph_ent *e = &g_gc[i];

        if (e->used && e->face == f && e->cp == cp && e->px == px)
            return e;
    }
    return NULL;
}

static int chrome_text_alpha( uint32_t * desk, int rw, int x, int y, int px,
                              const char *s, uint32_t fg, int maxw,
                              uint32_t alpha)
{
    int pen = x;

    while (*s) {
        uint32_t cp = utf8_next(&s);

        if (cp == 0)
            break;
        FT_Face f = face_for(cp);

        if (f == NULL) {
            pen += px / 2;
            continue;
        }
        if (FT_Get_Char_Index(f, cp) == 0) {
            FT_Face alt = (f == g_ui) ? g_cjk : g_ui;

            if (alt != NULL && FT_Get_Char_Index(alt, cp) != 0)
                f = alt;
        }
        struct glyph_ent *e = glyph_find(f, cp, px);

        if (e == NULL) {
            bool emoji = (f == g_emoji);

            FT_Set_Pixel_Sizes(f, 0, (FT_UInt) px);
            FT_Int32 flags = FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL;

            if (emoji)
                flags |= FT_LOAD_COLOR;
            if (FT_Load_Char(f, cp, flags) != 0) {
                pen += px / 2;
                continue;
            }
            FT_GlyphSlot g = f->glyph;
            FT_Bitmap *bm = &g->bitmap;

            e = &g_gc[g_gc_next];
            g_gc_next = (g_gc_next + 1) % GLYPH_CACHE_N;
            if (e->used && e->bm != NULL)
                free(e->bm);
            e->used = true;
            e->face = f;
            e->cp = cp;
            e->px = px;
            e->w = (int) bm->width;
            e->rows = (int) bm->rows;
            e->pitch = (int) bm->pitch;
            e->left = g->bitmap_left;
            e->top = g->bitmap_top;
            e->adv = g->advance.x >> 6;
            e->mode = (bm->pixel_mode == FT_PIXEL_MODE_BGRA) ? 1
                : (bm->pixel_mode == FT_PIXEL_MODE_GRAY) ? 0 : -1;
            e->bm = NULL;
            if (e->mode >= 0 && e->w > 0 && e->rows > 0 && bm->buffer != NULL
                && bm->pitch > 0) {
                size_t sz = (size_t) bm->pitch * e->rows;

                e->bm = malloc(sz);
                if (e->bm != NULL)
                    memcpy(e->bm, bm->buffer, sz);
                else
                    e->mode = -1;
            }
        }

        int adv = e->adv;

        if (adv == 0)
            adv = px / 2;
        if (e->mode == 1 && e->bm != NULL && e->rows > 0) {
            int th = px, tw = (int) (e->w * (unsigned) th / e->rows);

            if (tw <= 0)
                tw = th;
            for (int ty = 0; ty < th; ty++) {
                int sy = (e->rows > 1) ? ty * e->rows / th : 0;

                for (int tx = 0; tx < tw; tx++) {
                    int sx = (e->w > 1) ? tx * e->w / tw : 0;
                    uint8_t *q = &e->bm[sy * e->pitch + sx * 4];
                    uint32_t a = (uint32_t) q[3] * alpha / 255;

                    if (a)
                        chrome_blend(desk, rw, pen + tx, y + ty,
                                     (a << 24) | (q[2] << 16) | (q[1] << 8)
                                     | q[0]);
                }
            }
        } else if (e->mode == 0 && e->bm != NULL) {
            int gx = pen + e->left, gy = y + px - e->top;

            for (int ty = 0; ty < e->rows; ty++)
                for (int tx = 0; tx < e->w; tx++) {
                    uint32_t cov = (uint32_t) e->bm[ty * e->pitch + tx]
                        * alpha / 255;

                    if (cov)
                        chrome_blend(desk, rw, gx + tx, gy + ty,
                                     (cov << 24) | (fg & 0xFFFFFF));
                }
        }
        pen += adv;
        if (maxw > 0 && pen - x > maxw)
            break;
    }
    return pen - x;
}

static int chrome_text( uint32_t * desk, int rw, int x, int y, int px,
                        const char *s, uint32_t fg, int maxw)
{
    return chrome_text_alpha(desk, rw, x, y, px, s, fg, maxw, 255);
}

static int chrome_text_width(const char *s, int px)
{
    return chrome_text_alpha(NULL, 0, 0, 0, px, s, 0, 0, 0);
}

static void draw_chrome(uint32_t * desk, int rw, struct surface *s)
{
    if (s->xdg_toplevel == NULL || s->w <= 0)
        return;

    bool active = (s == g_focus);
    int x = s->x, y = s->y - TITLE_H, w = dest_w(s);
    uint32_t bar = active ? 0xFF3B3B3D : 0xFF313136;

    /* Full bar; the window corner mask rounds all four corners afterwards.
     * The drop shadow is deferred to the blur phase so no hard strip leaks
     * past the window edge. */
    chrome_fill(desk, rw, x, y, w, TITLE_H, bar);

    int ly = y + TITLE_H / 2;
    uint32_t lc = active ? 0 : 0xFF75757C;

    chrome_circle(desk, rw, x + 16, ly, 6, active ? 0xFFFF5F57 : lc);
    chrome_circle(desk, rw, x + 36, ly, 6, active ? 0xFFFEBC2E : lc);
    chrome_circle(desk, rw, x + 56, ly, 6, active ? 0xFF28C840 : lc);

    /* macOS traffic-light glyphs appear while the pointer is over the group. */
    if (active && g_ptr_x >= x + 10 && g_ptr_x <= x + 62
        && g_ptr_y >= ly - 7 && g_ptr_y <= ly + 7) {
        uint32_t gl = 0xFFFFFFFF;    /* white glyphs */

        chrome_line(desk, rw, x + 14, ly - 2, x + 18, ly + 2, gl);
        chrome_line(desk, rw, x + 18, ly - 2, x + 14, ly + 2, gl);
        chrome_line(desk, rw, x + 34, ly, x + 38, ly, gl);
        chrome_line(desk, rw, x + 54, ly, x + 58, ly, gl);
        chrome_line(desk, rw, x + 56, ly - 2, x + 56, ly + 2, gl);
    }

    if (s->title[0] && g_ft_ok) {
        int th = TITLE_H - 12;

        if (th < 10)
            th = 10;
        chrome_text(desk, rw, x + 72, y + (TITLE_H - th) / 2 - 2, th, s->title,
                    active ? 0xFFEDEDED : 0xFFC9C9CF, w - 80);
    }
}

static void draw_surface(uint32_t *desk, int rw, struct surface *s, int bx,
                         int by)
{
    /* wp_viewport: output size and cropped source rect, in buffer pixels. */
    int ow = s->w, oh = s->h;
    int sx0 = 0, sy0 = 0, sw = s->w, sh = s->h;
    bool scaled = false;

    if (s->vp_dw > 0 && s->vp_dh > 0) {
        ow = s->vp_dw;
        oh = s->vp_dh;
        scaled = true;
    }
    if (s->vp_src_set) {
        sx0 = s->vp_sx;
        sy0 = s->vp_sy;
        sw = s->vp_sw;
        sh = s->vp_sh;
        if (sx0 < 0)
            sx0 = 0;
        if (sy0 < 0)
            sy0 = 0;
        if (sx0 + sw > s->w)
            sw = s->w - sx0;
        if (sy0 + sh > s->h)
            sh = s->h - sy0;
        if (sw < 1)
            sw = 1;
        if (sh < 1)
            sh = 1;
        scaled = true;
    }

    if (s->has && s->px != NULL) {
        if (scaled && !s->vp_src_set && sx0 == 0 && sy0 == 0
            && sw == s->w && sh == s->h && ow == s->w && oh == s->h)
            scaled = false;
        if (!scaled) {
            for (int y = 0; y < s->h; y++) {
                int ty = by + y;
                int tx = bx, sx = 0, w = s->w;

                if (ty < 0 || ty >= g_desk_h)
                    continue;
                if (tx < 0) {
                    sx = -tx;
                    w += tx;
                    tx = 0;
                }
                if (tx + w > rw)
                    w = rw - tx;
                if (w <= 0)
                    continue;
                memcpy(&desk[(size_t) ty * rw + tx],
                       &s->px[(size_t) y * s->w + sx], (size_t) w * 4);
            }
        } else {
            /* Nearest-neighbour scale of the source rect to the destination
             * size. */
            for (int oy = 0; oy < oh; oy++) {
                int ty = by + oy;
                int sy = sy0 + (oh > 0 ? oy * sh / oh : 0);

                if (ty < 0 || ty >= g_desk_h)
                    continue;
                if (sy < 0)
                    sy = 0;
                if (sy >= s->h)
                    sy = s->h - 1;
                for (int ox = 0; ox < ow; ox++) {
                    int tx = bx + ox;
                    int sx = sx0 + (ow > 0 ? ox * sw / ow : 0);

                    if (tx < 0 || tx >= rw)
                        continue;
                    if (sx < 0)
                        sx = 0;
                    if (sx >= s->w)
                        sx = s->w - 1;
                    desk[(size_t) ty * rw + tx] =
                        s->px[(size_t) sy * s->w + sx];
                }
            }
        }
    }
    for (int i = 0; i < s->nchild; i++)
        draw_surface(desk, rw, s->child[i], bx + s->child[i]->sx,
                     by + s->child[i]->sy);
}

/* Round the four corners of the whole window (title bar plus content) by
 * clearing the outside pixels to transparent, so the console shows through.
 * The GPU overlay tests alpha for zero, so this is what actually clips. */
static void window_round_mask(uint32_t * desk, int rw, struct surface *s)
{
    if (s->xdg_toplevel == NULL)
        return;

    int x = s->x, y0 = s->y - TITLE_H;
    int w = dest_w(s), h = TITLE_H + dest_h(s);
    int r = TITLE_RADIUS;
    int ox[4] = { x, x + w - r, x, x + w - r };
    int oy[4] = { y0, y0, y0 + h - r, y0 + h - r };

    for (int ci = 0; ci < 4; ci++) {
        int cx = (ci == 0 || ci == 2) ? x + r : x + w - r;
        int cy = (ci < 2) ? y0 + r : y0 + h - r;

        for (int yy = 0; yy < r; yy++)
            for (int xx = 0; xx < r; xx++) {
                int px = ox[ci] + xx, py = oy[ci] + yy;

                if (px < 0 || px >= rw || py < 0 || py >= g_desk_h)
                    continue;
                float d = aa_sqrt((float) ((px - cx) * (px - cx)
                                           + (py - cy) * (py - cy)));
                float cov = (float) r + 0.5f - d;
                uint32_t *pp = &desk[(size_t) py * rw + px];

                if (g_wallpaper != NULL && !g_hw_rain
                    && px < g_desk_w && py < g_desk_h) {
                    uint32_t bg = g_wallpaper[(size_t) py * g_desk_w + px];

                    if (cov <= 0.0f) {
                        *pp = bg;
                        continue;
                    }
                    if (cov >= 1.0f)
                        continue;
                    uint32_t c = (uint32_t) (cov * 255.0f + 0.5f);
                    uint32_t v = *pp;
                    uint32_t va = ((v >> 24) * c) / 255;
                    uint32_t ia = 255 - va;
                    uint32_t r = ((((v >> 16) & 0xff) * c) / 255)
                        + ((((bg >> 16) & 0xff) * ia) / 255);
                    uint32_t g = ((((v >> 8) & 0xff) * c) / 255)
                        + ((((bg >> 8) & 0xff) * ia) / 255);
                    uint32_t b = (((v & 0xff) * c) / 255)
                        + (((bg & 0xff) * ia) / 255);

                    *pp = 0xFF000000u | (r << 16) | (g << 8) | b;
                    continue;
                }
                if (cov <= 0.0f) {
                    *pp = 0;
                    continue;
                }
                if (cov >= 1.0f)
                    continue;   /* fully inside: keep the drawn pixel */
                uint32_t c = (uint32_t) (cov * 255.0f + 0.5f);
                uint32_t a = ((*pp >> 24) * c) / 255;
                uint32_t r = (((*pp >> 16) & 0xff) * c) / 255;
                uint32_t g = (((*pp >> 8) & 0xff) * c) / 255;
                uint32_t b = ((*pp & 0xff) * c) / 255;

                *pp = (a << 24) | (r << 16) | (g << 8) | b;
            }
    }
}

static void put_premul(uint32_t * desk, int rw, int X, int Y, int r, int g,
                       int b, int a);

/* Signed distance to a rounded rectangle for the soft window shadow. */
static float round_sdf(float px, float py, int w, int h, int rad)
{
    float hw = w * 0.5f, hh = h * 0.5f, rr = (float) rad;
    float qx = (px - hw < 0.0f ? hw - px : px - hw) - (hw - rr);
    float qy = (py - hh < 0.0f ? hh - py : py - hh) - (hh - rr);
    float ax = qx > 0.0f ? qx : 0.0f;
    float ay = qy > 0.0f ? qy : 0.0f;
    float m = qx > qy ? qx : qy;

    return aa_sqrt(ax * ax + ay * ay) + (m < 0.0f ? m : 0.0f) - rr;
}

/* Soft, low shadow around the window; evaluated per pixel near the border. */
static void draw_window_shadow(uint32_t * desk, int rw, struct surface *s)
{
    if (s->xdg_toplevel == NULL || s->w <= 0 || !s->has || s->minimized)
        return;
    int x = s->x, y0 = s->y - TITLE_H;
    int w = dest_w(s), h = TITLE_H + dest_h(s);
    const int spread = 10;

    if (w <= 0 || h <= 0)
        return;
    for (int Y = y0 - spread; Y < y0 + h + spread; Y++) {
        if (Y < 0 || Y >= g_desk_h)
            continue;
        for (int X = x - spread; X < x + w + spread; X++) {
            if (X < 0 || X >= rw)
                continue;
            if (X >= x + TITLE_RADIUS && X < x + w - TITLE_RADIUS
                && Y >= y0 + TITLE_RADIUS && Y < y0 + h - TITLE_RADIUS)
                continue;
            float px = (float) (X - x) + 0.5f;
            float py = (float) (Y - y0) + 0.5f - 2.0f;
            float d = round_sdf(px, py, w, h, TITLE_RADIUS);

            if (d <= 0.0f || d >= (float) spread)
                continue;
            float f = 1.0f - d / (float) spread;
            int a = (int) (58.0f * f * f + 0.5f);

            if (a > 0)
                put_premul(desk, rw, X, Y, 0, 0, 0, a);
        }
    }
}

/* --- Bottom Dock ------------------------------------------------------- */

static uint32_t app_color(const char *id)
{
    uint32_t h = 2166136261u;

    if (id != NULL)
        for (; *id; id++)
            h = (h ^ (uint8_t) * id) * 16777619u;

    static const uint32_t pal[] = {
        0xFF5F8BFF, 0xFF34C759, 0xFFFF9F0A, 0xFFFF5F57, 0xFFAF52DE,
        0xFF30D158, 0xFFFFD60A, 0xFF64D2FF, 0xFFFF7AB6, 0xFF9FA8B0
    };

    return pal[h % (sizeof(pal) / sizeof(pal[0]))];
}

/* Composite a straight-alpha colour over the premultiplied window layer. The
 * layer is scanned by the GPU with SW premultiply, so curved edges written this
 * way fade into the rain instead of turning into an opaque dark fringe. */
static void put_premul(uint32_t * desk, int rw, int X, int Y, int r, int g,
                       int b, int a)
{
    if (X < 0 || X >= rw || Y < 0 || Y >= g_desk_h || a <= 0)
        return;
    uint32_t *p = &desk[(size_t) Y * rw + X];

    if (a >= 255) {
        *p = 0xFF000000u | ((uint32_t) r << 16) | ((uint32_t) g << 8)
            | (uint32_t) b;
        return;
    }
    uint32_t d = *p;
    int da = (int) (d >> 24);
    int ia = 255 - a;
    int pr = r * a / 255, pg = g * a / 255, pb = b * a / 255;
    int dr = (int) ((d >> 16) & 0xff), dg = (int) ((d >> 8) & 0xff);
    int db = (int) (d & 0xff);
    int orr = pr + dr * ia / 255, og = pg + dg * ia / 255;
    int ob = pb + db * ia / 255;
    int oa = a + da * ia / 255;

    *p = ((uint32_t) oa << 24) | ((uint32_t) orr << 16)
        | ((uint32_t) og << 8) | (uint32_t) ob;
}

/* Analytic coverage of a rounded rectangle at pixel (xx, yy). */
static float round_cov(int xx, int yy, int w, int h, int rad)
{
    float hw = w * 0.5f, hh = h * 0.5f, rr = (float) rad;
    float px = (float) xx + 0.5f, py = (float) yy + 0.5f;
    float qx = (px > hw ? px - hw : hw - px) - (hw - rr);
    float qy = (py > hh ? py - hh : hh - py) - (hh - rr);
    float ax = qx > 0 ? qx : 0, ay = qy > 0 ? qy : 0;
    float m = qx > qy ? qx : qy;
    float d = aa_sqrt(ax * ax + ay * ay) + (m < 0 ? m : 0) - rr;
    float cov = 0.5f - d;

    if (cov <= 0.0f)
        return 0.0f;
    if (cov > 1.0f)
        return 1.0f;
    return cov;
}

/* Filled rounded rectangle with antialiased corners (all four). */
static void chrome_round_rect(uint32_t * desk, int rw, int x, int y, int w,
                              int h, int rad, uint32_t argb)
{
    if (w <= 0 || h <= 0)
        return;
    uint32_t base_a = (argb >> 24) & 0xff;

    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++) {
            int X = x + xx, Y = y + yy;

            if (X < 0 || X >= rw || Y < 0 || Y >= g_desk_h)
                continue;
            float cov = round_cov(xx, yy, w, h, rad);

            if (cov <= 0.0f)
                continue;
            uint32_t a = (uint32_t) ((float) base_a * cov + 0.5f);

            if (a)
                put_premul(desk, rw, X, Y, (argb >> 16) & 0xff,
                           (argb >> 8) & 0xff, argb & 0xff, (int) a);
        }
}

static void chrome_fill_alpha(uint32_t * desk, int rw, int x, int y, int w,
                              int h, uint32_t argb)
{
    int r = (argb >> 16) & 0xff, g = (argb >> 8) & 0xff, b = argb & 0xff;
    int a = (argb >> 24) & 0xff;

    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++)
            put_premul(desk, rw, x + xx, y + yy, r, g, b, a);
}

/* Downsample the desk layer under a panel, run a separable box blur on the
 * premultiplied pixels, and write the blurred backdrop back inside the panel's
 * rounded shape. The translucent panel is then composited over it. */
#define BLUR_DS 4
static uint32_t *blur_buf_a;
static uint32_t *blur_buf_b;
static int blur_buf_cap;

static void blur_ensure(int n)
{
    if (n <= blur_buf_cap)
        return;
    uint32_t *a = realloc(blur_buf_a, (size_t) n * 4);
    uint32_t *b = realloc(blur_buf_b, (size_t) n * 4);

    if (a == NULL || b == NULL)
        return;
    blur_buf_a = a;
    blur_buf_b = b;
    blur_buf_cap = n;
}

static void blur_panel_rect(uint32_t * desk, int rw, const struct panel_rect *pr)
{
    int x0 = pr->x, y0 = pr->y, w = pr->w, h = pr->h, rad = pr->rad;

    if (x0 < 0) {
        w += x0;
        x0 = 0;
    }
    if (y0 < 0) {
        h += y0;
        y0 = 0;
    }
    if (x0 + w > g_desk_w)
        w = g_desk_w - x0;
    if (y0 + h > g_desk_h)
        h = g_desk_h - y0;
    if (w < 4 || h < 4)
        return;
    int dw = (w + BLUR_DS - 1) / BLUR_DS;
    int dh = (h + BLUR_DS - 1) / BLUR_DS;

    blur_ensure(dw * dh);
    if (blur_buf_a == NULL || blur_buf_b == NULL || blur_buf_cap < dw * dh)
        return;
    uint32_t *a = blur_buf_a;
    uint32_t *b = blur_buf_b;

    for (int dy = 0; dy < dh; dy++) {
        int sy0 = dy * BLUR_DS, sy1 = sy0 + BLUR_DS;

        if (sy1 > h)
            sy1 = h;
        for (int dx = 0; dx < dw; dx++) {
            int sx0 = dx * BLUR_DS, sx1 = sx0 + BLUR_DS;

            if (sx1 > w)
                sx1 = w;
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
            int cnt = 0;

            for (int sy = sy0; sy < sy1; sy++)
                for (int sx = sx0; sx < sx1; sx++) {
                    uint32_t v = desk[(size_t) (y0 + sy) * rw + (x0 + sx)];

                    sa += v >> 24;
                    sr += (v >> 16) & 0xff;
                    sg += (v >> 8) & 0xff;
                    sb += v & 0xff;
                    cnt++;
                }
            if (cnt == 0)
                cnt = 1;
            a[dy * dw + dx] = ((sa / cnt) << 24) | ((sr / cnt) << 16)
                | ((sg / cnt) << 8) | (sb / cnt);
        }
    }
    /* horizontal box blur, radius 2 on the downsampled grid */
    const int R = 2;

    for (int dy = 0; dy < dh; dy++)
        for (int dx = 0; dx < dw; dx++) {
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
            int cnt = 0;

            for (int k = -R; k <= R; k++) {
                int sx = dx + k;

                if (sx < 0)
                    sx = 0;
                if (sx >= dw)
                    sx = dw - 1;
                uint32_t v = a[dy * dw + sx];

                sa += v >> 24;
                sr += (v >> 16) & 0xff;
                sg += (v >> 8) & 0xff;
                sb += v & 0xff;
                cnt++;
            }
            b[dy * dw + dx] = ((sa / cnt) << 24) | ((sr / cnt) << 16)
                | ((sg / cnt) << 8) | (sb / cnt);
        }
    /* vertical box blur back into a */
    for (int dy = 0; dy < dh; dy++)
        for (int dx = 0; dx < dw; dx++) {
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0;
            int cnt = 0;

            for (int k = -R; k <= R; k++) {
                int sy = dy + k;

                if (sy < 0)
                    sy = 0;
                if (sy >= dh)
                    sy = dh - 1;
                uint32_t v = b[sy * dw + dx];

                sa += v >> 24;
                sr += (v >> 16) & 0xff;
                sg += (v >> 8) & 0xff;
                sb += v & 0xff;
                cnt++;
            }
            a[dy * dw + dx] = ((sa / cnt) << 24) | ((sr / cnt) << 16)
                | ((sg / cnt) << 8) | (sb / cnt);
        }
    /* bilinear upsample and mask by the rounded shape */
    for (int yy = 0; yy < h; yy++)
        for (int xx = 0; xx < w; xx++) {
            float cov = round_cov(xx, yy, w, h, rad);

            if (cov <= 0.0f)
                continue;
            int u = ((2 * xx + 1) * dw * 128 / w) - 128;
            int v = ((2 * yy + 1) * dh * 128 / h) - 128;

            if (u < 0)
                u = 0;
            if (v < 0)
                v = 0;
            if (u > (dw - 1) * 256)
                u = (dw - 1) * 256;
            if (v > (dh - 1) * 256)
                v = (dh - 1) * 256;
            int u0 = u >> 8, v0 = v >> 8;
            int fu = u & 255, fv = v & 255;
            int u1 = u0 + 1 < dw ? u0 + 1 : dw - 1;
            int v1 = v0 + 1 < dh ? v0 + 1 : dh - 1;
            uint32_t p00 = a[v0 * dw + u0], p10 = a[v0 * dw + u1];
            uint32_t p01 = a[v1 * dw + u0], p11 = a[v1 * dw + u1];
            int w00 = (256 - fu) * (256 - fv), w10 = fu * (256 - fv);
            int w01 = (256 - fu) * fv, w11 = fu * fv;
            uint32_t ba = (((p00 >> 24) & 0xff) * w00
                           + ((p10 >> 24) & 0xff) * w10
                           + ((p01 >> 24) & 0xff) * w01
                           + ((p11 >> 24) & 0xff) * w11) >> 16;
            uint32_t br = (((p00 >> 16) & 0xff) * w00
                           + ((p10 >> 16) & 0xff) * w10
                           + ((p01 >> 16) & 0xff) * w01
                           + ((p11 >> 16) & 0xff) * w11) >> 16;
            uint32_t bg = (((p00 >> 8) & 0xff) * w00
                           + ((p10 >> 8) & 0xff) * w10
                           + ((p01 >> 8) & 0xff) * w01
                           + ((p11 >> 8) & 0xff) * w11) >> 16;
            uint32_t bb = ((p00 & 0xff) * w00 + (p10 & 0xff) * w10
                           + (p01 & 0xff) * w01 + (p11 & 0xff) * w11) >> 16;
            uint32_t *pp = &desk[(size_t) (y0 + yy) * rw + (x0 + xx)];

            if (cov >= 1.0f) {
                *pp = (ba << 24) | (br << 16) | (bg << 8) | bb;
            } else {
                uint32_t o = *pp;
                uint32_t oc = (uint32_t) (cov * 255.0f + 0.5f);
                uint32_t ic = 255 - oc;
                uint32_t na = (((ba) * oc) + ((o >> 24) & 0xff) * ic) / 255;
                uint32_t nr = (((br) * oc)
                               + ((o >> 16) & 0xff) * ic) / 255;
                uint32_t ng = (((bg) * oc)
                               + ((o >> 8) & 0xff) * ic) / 255;
                uint32_t nb = (((bb) * oc) + (o & 0xff) * ic) / 255;

                *pp = (na << 24) | (nr << 16) | (ng << 8) | nb;
            }
        }
}

static void blur_panels(uint32_t * desk, int rw, const struct panel_rect *p,
                        int n)
{
    for (int i = 0; i < n; i++)
        blur_panel_rect(desk, rw, &p[i]);
}

/* Build the frosted-glass lock-screen wallpaper once: downsample, desaturate
 * and darken, run two box-blur passes, then upsample bilinearly. */
static uint32_t *wallpaper_build_blur(const uint32_t *src, int w, int h)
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

            if (sx1 > w)
                sx1 = w;
            uint64_t sr = 0, sg = 0, sb = 0;
            int cnt = 0;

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
                    int sx = dx + k;

                    if (sx < 0)
                        sx = 0;
                    if (sx >= dw)
                        sx = dw - 1;
                    uint32_t v = a[dy * dw + sx];

                    sr += (v >> 16) & 0xff;
                    sg += (v >> 8) & 0xff;
                    sb += v & 0xff;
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
                    int sy = dy + k;

                    if (sy < 0)
                        sy = 0;
                    if (sy >= dh)
                        sy = dh - 1;
                    uint32_t v = b[sy * dw + dx];

                    sr += (v >> 16) & 0xff;
                    sg += (v >> 8) & 0xff;
                    sb += v & 0xff;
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

/* Collect pinned launcher tiles first, then one representative (topmost)
 * surface per other running app_id. */
static int dock_collect(struct surface **rep, char ids[][64])
{
    int n = 0;

    for (int p = 0; p < DOCK_PINNED && n < DOCK_MAX_APPS; p++) {
        snprintf(ids[n], 64, "%s", g_pinned_id[p]);
        rep[n] = NULL;
        n++;
    }
    for (int i = g_nsurf - 1; i >= 0 && n <= DOCK_MAX_APPS; i--) {
        struct surface *s = g_surf[i];

        if (s->xdg_toplevel == NULL || s->is_subsurf || s->is_popup)
            continue;
        const char *id = s->app_id[0] ? s->app_id
            : (s->title[0] ? s->title : "app");
        int slot = -1;

        for (int j = 0; j < n; j++)
            if (strcmp(ids[j], id) == 0) {
                slot = j;
                break;
            }
        if (slot >= 0) {
            if (rep[slot] == NULL)
                rep[slot] = s;
            continue;
        }
        if (n >= DOCK_MAX_APPS)
            continue;
        snprintf(ids[n], 64, "%s", id);
        rep[n] = s;
        n++;
    }
    return n;
}

static void dock_layout(int n, int *x0, int *y0)
{
    int total = n * DOCK_ICON + (n - 1) * DOCK_GAP;

    *x0 = (g_desk_w - total) / 2;
    *y0 = g_desk_h - DOCK_PAD - DOCK_ICON;
}

static bool dock_icon_rect(const char *app_id, int *rx, int *ry, int *rw,
                           int *rh)
{
    struct surface *rep[DOCK_MAX_APPS];
    char ids[DOCK_MAX_APPS][64];
    int n = dock_collect(rep, ids);
    int x0, y0;

    if (n <= 0)
        return false;
    dock_layout(n, &x0, &y0);
    for (int i = 0; i < n; i++)
        if (strcmp(ids[i], app_id) == 0) {
            *rx = x0 + i * (DOCK_ICON + DOCK_GAP);
            *ry = y0;
            *rw = DOCK_ICON;
            *rh = DOCK_ICON;
            return true;
        }
    return false;
}

static void bounce_start(const char *id)
{
    for (int k = 0; k < g_bounce_n; k++)
        if (strcmp(g_bounce_id[k], id) == 0) {
            g_bounce_t[k] = now_ms();
            return;
        }
    if (g_bounce_n < DOCK_MAX_APPS) {
        snprintf(g_bounce_id[g_bounce_n], sizeof(g_bounce_id[g_bounce_n]),
                 "%s", id);
        g_bounce_t[g_bounce_n] = now_ms();
        g_bounce_n++;
    }
}

static void dock_launch(const char *id)
{
    const char *path = NULL;

    if (strcmp(id, "terminal") == 0)
        path = "/bin/terminal";
    else if (strcmp(id, "minesweeper") == 0)
        path = "/bin/minesweeper";
    if (path == NULL)
        return;
    bounce_start(id);
    int32_t pid = sys_fork();

    if (pid == 0) {
        char *av[] = { (char *) path, NULL };

        for (int fd = 3; fd < 64; fd++)
            close(fd);
        sys_exec(path, av);
        sys_exit(1);
    }
    comp_log("compositor: launch %s pid=%d\n", id, (int) pid);
    fflush(stdout);
}

static int dock_hit(int32_t x, int32_t y)
{
    struct surface *rep[DOCK_MAX_APPS];
    char ids[DOCK_MAX_APPS][64];
    int n = dock_collect(rep, ids);

    if (n == 0)
        return -1;
    int x0, y0;

    dock_layout(n, &x0, &y0);
    if (y >= y0 - DOCK_PAD && y < y0 + DOCK_ICON + DOCK_PAD) {
        int best = -1, bestd = 0x7fffffff;

        for (int i = 0; i < n; i++) {
            int cx = x0 + i * (DOCK_ICON + DOCK_GAP) + DOCK_ICON / 2;
            int d = x > cx ? x - cx : cx - x;

            if (d <= (DOCK_ICON + DOCK_GAP) / 2 && d < bestd) {
                bestd = d;
                best = i;
            }
        }
        return best;
    }
    /* Keep hover on the currently magnified or bounced tile while the pointer
     * stays inside its actual drawn shape above the bar. */
    if (g_dock_hover >= 0 && g_dock_hover < n) {
        struct surface *rep[DOCK_MAX_APPS];
        char ids[DOCK_MAX_APPS][64];

        dock_collect(rep, ids);
        int ix, iy, sz;

        dock_drawn_geom(g_dock_hover, n, ids[g_dock_hover], now_ms(),
                        &ix, &iy, &sz);
        if (x >= ix && x < ix + sz && y >= iy && y < iy + sz)
            return g_dock_hover;
    }
    return -1;
}

/** @brief Loaded PNG icon and dimensions for one Dock entry. */
struct dock_icon {
    char id[64];
    uint32_t *px;
    int w, h;
};

static struct dock_icon g_icons[DOCK_MAX_APPS];
static int g_nicons;

/* Decode a PNG into a straight-alpha ARGB image. */
static bool png_load(const char *path, uint32_t **out, int *ow, int *oh)
{
    FILE *f = fopen(path, "rb");
    uint8_t *raw = NULL;
    uint8_t **rows = NULL;
    uint32_t *px = NULL;
    bool ok = false;

    if (f == NULL)
        return false;

    png_structp ps = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL,
                                            NULL);

    if (ps == NULL) {
        fclose(f);
        return false;
    }
    png_infop pi = png_create_info_struct(ps);

    if (pi == NULL) {
        png_destroy_read_struct(&ps, NULL, NULL);
        fclose(f);
        return false;
    }
    if (setjmp(png_jmpbuf(ps))) {
        goto done;
    }
    png_init_io(ps, f);
    png_read_info(ps, pi);

    int w = (int) png_get_image_width(ps, pi);
    int h = (int) png_get_image_height(ps, pi);
    png_byte ct = png_get_color_type(ps, pi);
    png_byte bd = png_get_bit_depth(ps, pi);

    if (bd == 16)
        png_set_strip_16(ps);
    if (ct == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(ps);
    if (ct == PNG_COLOR_TYPE_GRAY && bd < 8)
        png_set_expand_gray_1_2_4_to_8(ps);
    if (png_get_valid(ps, pi, PNG_INFO_tRNS))
        png_set_tRNS_to_alpha(ps);
    if (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(ps);
    if (!(ct & PNG_COLOR_MASK_ALPHA))
        png_set_filler(ps, 0xFF, PNG_FILLER_AFTER);
    png_read_update_info(ps, pi);

    size_t rb = png_get_rowbytes(ps, pi);

    raw = malloc(rb * (size_t) h);
    rows = malloc(sizeof(uint8_t *) * (size_t) h);
    if (raw == NULL || rows == NULL)
        goto done;
    for (int y = 0; y < h; y++)
        rows[y] = raw + (size_t) y * rb;
    png_read_image(ps, rows);
    png_read_end(ps, NULL);

    px = malloc(sizeof(uint32_t) * (size_t) w * (size_t) h);
    if (px == NULL)
        goto done;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *q = rows[y] + x * 4;

            px[y * w + x] = ((uint32_t) q[3] << 24) | ((uint32_t) q[0] << 16)
                | ((uint32_t) q[1] << 8) | q[2];
        }
    *out = px;
    *ow = w;
    *oh = h;
    px = NULL;
    ok = true;

  done:
    if (raw != NULL)
        free(raw);
    if (rows != NULL)
        free(rows);
    if (px != NULL)
        free(px);
    png_destroy_read_struct(&ps, &pi, NULL);
    fclose(f);
    return ok;
}

/* Area-average a loaded icon down to the Dock's largest display size, so the
 * Dock blits a prefiltered image instead of undersampling a 256px source with
 * a 2x2 bilinear tap (which aliases the glyph edges). */
static void icon_downsample(struct dock_icon *ic, int target)
{
    int sw = ic->w, sh = ic->h;

    if (target <= 0 || sw <= 0 || sh <= 0)
        return;
    uint32_t *dst = malloc(sizeof(uint32_t) * (size_t) target * (size_t) target);

    if (dst == NULL)
        return;
    for (int dy = 0; dy < target; dy++) {
        int sy0 = dy * sh / target;
        int sy1 = (dy + 1) * sh / target;

        if (sy1 <= sy0)
            sy1 = sy0 + 1;
        for (int dx = 0; dx < target; dx++) {
            int sx0 = dx * sw / target;
            int sx1 = (dx + 1) * sw / target;

            if (sx1 <= sx0)
                sx1 = sx0 + 1;
            uint64_t ar = 0, rr = 0, gg = 0, bb = 0;
            int cnt = 0;

            for (int sy = sy0; sy < sy1 && sy < sh; sy++)
                for (int sx = sx0; sx < sx1 && sx < sw; sx++) {
                    uint32_t p = ic->px[sy * sw + sx];
                    uint64_t a = p >> 24;

                    ar += a;
                    rr += ((p >> 16) & 0xff) * a;
                    gg += ((p >> 8) & 0xff) * a;
                    bb += (p & 0xff) * a;
                    cnt++;
                }
            if (cnt == 0 || ar == 0) {
                dst[dy * target + dx] = 0;
                continue;
            }
            uint32_t A = (uint32_t) (ar / (uint64_t) cnt);
            uint32_t R = (uint32_t) (rr / ar);
            uint32_t G = (uint32_t) (gg / ar);
            uint32_t B = (uint32_t) (bb / ar);

            dst[dy * target + dx] = (A << 24) | (R << 16) | (G << 8) | B;
        }
    }
    free(ic->px);
    ic->px = dst;
    ic->w = target;
    ic->h = target;
}

/* Load an app's icon from /usr/share/icons (initrd) or /data, falling back to
 * default.png. Result is cached by app_id. */
static struct dock_icon *icon_get(const char *id)
{
    for (int i = 0; i < g_nicons; i++)
        if (strcmp(g_icons[i].id, id) == 0)
            return &g_icons[i];
    if (g_nicons >= DOCK_MAX_APPS)
        return NULL;

    struct dock_icon *ic = &g_icons[g_nicons];

    snprintf(ic->id, sizeof(ic->id), "%s", id);
    ic->px = NULL;
    ic->w = ic->h = 0;

    char name[64];
    int k = 0;

    for (const char *p = id; *p && k < 63; p++) {
        char c = *p;

        name[k++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                     || (c >= '0' && c <= '9')) ? c : '_';
    }
    name[k] = '\0';

    const char *dirs[2] = { "/usr/share/icons/", "/data/usr/share/icons/" };
    char path[128];
    const char *alias = name;

    if (strcmp(name, "bash") == 0 || strcmp(name, "sh") == 0
        || strcmp(name, "shell") == 0 || strstr(name, "terminal") != NULL
        || strstr(name, "console") != NULL)
        alias = "terminal";
    else if (strstr(name, "browser") != NULL || strstr(name, "firefox") != NULL
             || strstr(name, "chrom") != NULL || strstr(name, "web") != NULL)
        alias = "browser";
    else if (strstr(name, "editor") != NULL || strstr(name, "python") != NULL
             || strstr(name, "vim") != NULL || strstr(name, "code") != NULL)
        alias = "editor";
    else if (strstr(name, "files") != NULL || strstr(name, "nautilus") != NULL
             || strstr(name, "file") != NULL)
        alias = "files";
    else if (strstr(name, "settings") != NULL || strstr(name, "config") != NULL)
        alias = "settings";

    for (int d = 0; d < 2 && ic->px == NULL; d++) {
        snprintf(path, sizeof(path), "%s%s.png", dirs[d], alias);
        png_load(path, &ic->px, &ic->w, &ic->h);
    }
    for (int d = 0; d < 2 && ic->px == NULL; d++) {
        snprintf(path, sizeof(path), "%sdefault.png", dirs[d]);
        png_load(path, &ic->px, &ic->w, &ic->h);
    }
    if (ic->px != NULL) {
        int tgt = (ic->w >= DOCK_MAG && ic->h >= DOCK_MAG) ? DOCK_MAG
            : (ic->w < ic->h ? ic->w : ic->h);

        icon_downsample(ic, tgt);
    }
    g_nicons++;
    return ic;
}

/* Memory source for the PNG wallpaper. */
typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
} png_mem_t;

static void png_mem_read(png_structp ps, png_bytep out, png_size_t n)
{
    png_mem_t *r = (png_mem_t *) png_get_io_ptr(ps);

    if (r->pos + n > r->len)
        png_error(ps, "short read");
    memcpy(out, r->data + r->pos, n);
    r->pos += n;
}

static uint32_t *wallpaper_scale(const uint32_t *src, int sw, int sh,
                                 int dw, int dh)
{
    uint32_t *dst = malloc((size_t) dw * (size_t) dh * 4);

    if (dst == NULL)
        return NULL;
    for (int dy = 0; dy < dh; dy++) {
        int sy0 = dy * sh / dh;
        int sy1 = (dy + 1) * sh / dh;

        if (sy1 <= sy0)
            sy1 = sy0 + 1;
        for (int dx = 0; dx < dw; dx++) {
            int sx0 = dx * sw / dw;
            int sx1 = (dx + 1) * sw / dw;

            if (sx1 <= sx0)
                sx1 = sx0 + 1;
            uint64_t r = 0, g = 0, b = 0;
            int cnt = 0;

            for (int sy = sy0; sy < sy1 && sy < sh; sy++)
                for (int sx = sx0; sx < sx1 && sx < sw; sx++) {
                    uint32_t v = src[(size_t) sy * sw + sx];

                    r += (v >> 16) & 0xff;
                    g += (v >> 8) & 0xff;
                    b += v & 0xff;
                    cnt++;
                }
            if (cnt == 0)
                cnt = 1;
            dst[(size_t) dy * dw + dx] = 0xFF000000u
                | ((uint32_t) (r / cnt) << 16)
                | ((uint32_t) (g / cnt) << 8) | (uint32_t) (b / cnt);
        }
    }
    return dst;
}

static uint32_t *wallpaper_decode(const char *path)
{
    uint64_t flen = 0;
    uint8_t *file = read_file(path, &flen);

    if (file == NULL || flen == 0)
        return NULL;
    png_structp ps = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL,
                                            NULL);
    png_infop pi = ps != NULL ? png_create_info_struct(ps) : NULL;

    if (ps == NULL || pi == NULL) {
        if (ps != NULL)
            png_destroy_read_struct(&ps, NULL, NULL);
        free(file);
        return NULL;
    }
    uint32_t *src = NULL;
    uint32_t *scaled = NULL;
    png_bytep row = NULL;

    if (setjmp(png_jmpbuf(ps)))
        goto done;
    png_mem_t mem = { file, (size_t) flen, 0 };

    png_set_read_fn(ps, &mem, png_mem_read);
    png_read_info(ps, pi);
    int w = (int) png_get_image_width(ps, pi);
    int h = (int) png_get_image_height(ps, pi);
    png_byte ct = png_get_color_type(ps, pi);
    png_byte bd = png_get_bit_depth(ps, pi);

    if (w <= 0 || h <= 0)
        goto done;
    if (bd == 16)
        png_set_strip_16(ps);
    if (ct == PNG_COLOR_TYPE_PALETTE)
        png_set_palette_to_rgb(ps);
    if (ct == PNG_COLOR_TYPE_GRAY && bd < 8)
        png_set_expand_gray_1_2_4_to_8(ps);
    if (png_get_valid(ps, pi, PNG_INFO_tRNS))
        png_set_tRNS_to_alpha(ps);
    if (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(ps);
    if (!(ct & PNG_COLOR_MASK_ALPHA))
        png_set_filler(ps, 0xFF, PNG_FILLER_AFTER);
    png_read_update_info(ps, pi);
    size_t rb = png_get_rowbytes(ps, pi);

    src = malloc((size_t) w * (size_t) h * 4);
    row = malloc(rb);
    if (src == NULL || row == NULL)
        goto done;
    for (int y = 0; y < h; y++) {
        png_read_row(ps, row, NULL);
        for (int x = 0; x < w; x++) {
            uint8_t *q = row + x * 4;

            src[(size_t) y * w + x] = 0xFF000000u | ((uint32_t) q[0] << 16)
                | ((uint32_t) q[1] << 8) | q[2];
        }
    }
    png_read_end(ps, NULL);
    scaled = wallpaper_scale(src, w, h, g_desk_w, g_desk_h);

  done:
    free(row);
    free(src);
    png_destroy_read_struct(&ps, &pi, NULL);
    free(file);
    return scaled;
}

static uint32_t *wallpaper_raw(const char *dir)
{
    char path[128];
    uint64_t len = 0;

    snprintf(path, sizeof(path), "%swallpaper-galaxy-%ux%u.argb", dir,
             (unsigned) g_desk_w, (unsigned) g_desk_h);
    uint8_t *data = read_file(path, &len);

    if (data == NULL)
        return NULL;
    if (len != (uint64_t) g_desk_w * (uint64_t) g_desk_h * 4) {
        free(data);
        return NULL;
    }
    return (uint32_t *) data;
}

static void wallpaper_load(void)
{
    const char *dirs[] = {
        "/usr/share/wallpapers/",
        "/data/usr/share/wallpapers/"
    };

    for (int i = 0; i < 2 && g_wallpaper == NULL; i++)
        g_wallpaper = wallpaper_raw(dirs[i]);
    if (g_wallpaper == NULL) {
        const char *paths[] = {
            "/usr/share/wallpapers/wallpaper-galaxy.png",
            "/data/usr/share/wallpapers/wallpaper-galaxy.png"
        };

        for (int i = 0; i < 2 && g_wallpaper == NULL; i++)
            g_wallpaper = wallpaper_decode(paths[i]);
    }
    if (g_wallpaper != NULL) {
        comp_log("compositor: wallpaper %dx%d\n", g_desk_w, g_desk_h);
        g_wallpaper_blur = wallpaper_build_blur(g_wallpaper, g_desk_w,
                                                g_desk_h);
    }
}

static void draw_icon_alpha(uint32_t * desk, int rw, int x, int y, int sz,
                            struct dock_icon *ic, int alpha)
{
    if (ic == NULL || ic->px == NULL || ic->w <= 0 || ic->h <= 0)
        return;
    int iw = ic->w, ih = ic->h;

    for (int dy = 0; dy < sz; dy++)
        for (int dx = 0; dx < sz; dx++) {
            /* Bilinear sample so a downscale keeps the icon shape smooth. */
            float fx = ((float) dx + 0.5f) * (float) iw / (float) sz - 0.5f;
            float fy = ((float) dy + 0.5f) * (float) ih / (float) sz - 0.5f;
            int x0 = (int) fx, y0 = (int) fy;
            float tx = fx - (float) x0, ty = fy - (float) y0;

            if (x0 < 0) {
                x0 = 0;
                tx = 0;
            }
            if (y0 < 0) {
                y0 = 0;
                ty = 0;
            }
            if (x0 >= iw)
                x0 = iw - 1;
            if (y0 >= ih)
                y0 = ih - 1;
            int x1 = (x0 + 1 < iw) ? x0 + 1 : iw - 1;
            int y1 = (y0 + 1 < ih) ? y0 + 1 : ih - 1;

            uint32_t p00 = ic->px[y0 * iw + x0], p10 = ic->px[y0 * iw + x1];
            uint32_t p01 = ic->px[y1 * iw + x0], p11 = ic->px[y1 * iw + x1];
            float w00 = (1 - tx) * (1 - ty), w10 = tx * (1 - ty);
            float w01 = (1 - tx) * ty, w11 = tx * ty;
            float ar = (float) (p00 >> 24) * w00 + (float) (p10 >> 24) * w10
                + (float) (p01 >> 24) * w01 + (float) (p11 >> 24) * w11;
            float rr = (float) ((p00 >> 16) & 0xff) * ((p00 >> 24) / 255.0f) * w00
                + (float) ((p10 >> 16) & 0xff) * ((p10 >> 24) / 255.0f) * w10
                + (float) ((p01 >> 16) & 0xff) * ((p01 >> 24) / 255.0f) * w01
                + (float) ((p11 >> 16) & 0xff) * ((p11 >> 24) / 255.0f) * w11;
            float gg = (float) ((p00 >> 8) & 0xff) * ((p00 >> 24) / 255.0f) * w00
                + (float) ((p10 >> 8) & 0xff) * ((p10 >> 24) / 255.0f) * w10
                + (float) ((p01 >> 8) & 0xff) * ((p01 >> 24) / 255.0f) * w01
                + (float) ((p11 >> 8) & 0xff) * ((p11 >> 24) / 255.0f) * w11;
            float bb = (float) (p00 & 0xff) * ((p00 >> 24) / 255.0f) * w00
                + (float) (p10 & 0xff) * ((p10 >> 24) / 255.0f) * w10
                + (float) (p01 & 0xff) * ((p01 >> 24) / 255.0f) * w01
                + (float) (p11 & 0xff) * ((p11 >> 24) / 255.0f) * w11;

            uint32_t A = (uint32_t) (ar + 0.5f), R, G, B;

            if (A == 0)
                continue;
            if (A > 255)
                A = 255;
            if (alpha < 255)
                A = (uint32_t) ((A * (uint32_t) alpha) / 255u);
            if (A == 0)
                continue;
            float inv = 255.0f / ar;

            R = (uint32_t) (rr * inv + 0.5f);
            G = (uint32_t) (gg * inv + 0.5f);
            B = (uint32_t) (bb * inv + 0.5f);
            if (R > 255)
                R = 255;
            if (G > 255)
                G = 255;
            if (B > 255)
                B = 255;
            put_premul(desk, rw, x + dx, y + dy, (int) R, (int) G, (int) B,
                       (int) A);
        }
}

static void draw_icon(uint32_t * desk, int rw, int x, int y, int sz,
                      struct dock_icon *ic)
{
    draw_icon_alpha(desk, rw, x, y, sz, ic, 255);
}

static struct surface *menu_focus_surface(void)
{
    struct surface *f = g_focus;

    if (f == NULL)
        return NULL;
    for (int i = 0; i < g_nsurf; i++)
        if (g_surf[i] == f)
            return f;
    return NULL;
}

static int collect_panels(struct panel_rect * out, int max)
{
    int n = 0;

    if (!g_logged_in)
        return 0;
    struct surface *rep[DOCK_MAX_APPS];
    char ids[DOCK_MAX_APPS][64];
    int dn = dock_collect(rep, ids);

    if (dn > 0 && n < max) {
        int x0, y0;

        dock_layout(dn, &x0, &y0);
        int total = dn * DOCK_ICON + (dn - 1) * DOCK_GAP;
        int px = x0 - DOCK_PAD, py = y0 - DOCK_PAD;
        int pw = total + 2 * DOCK_PAD, ph = DOCK_ICON + 2 * DOCK_PAD;
        bool covered = false;

        for (int i = 0; i < g_nsurf && !covered; i++) {
            struct surface *s = g_surf[i];

            if (s->xdg_toplevel == NULL || s->is_subsurf || s->is_popup
                || s->minimized || !s->has)
                continue;
            if (s->x <= px && s->y <= py && s->x + dest_w(s) >= px + pw
                && s->y + dest_h(s) >= py + ph)
                covered = true;
        }
        if (!covered) {
            out[n].x = px;
            out[n].y = py;
            out[n].w = pw;
            out[n].h = ph;
            out[n].rad = 14;
            n++;
        }
    }
    if (n < max) {
        out[n].x = 0;
        out[n].y = 0;
        out[n].w = g_desk_w;
        out[n].h = MENUBAR_H;
        out[n].rad = 0;
        n++;
    }
    if (g_apple_fade.a > 0.004f && n < max) {
        out[n].x = 8;
        out[n].y = MENUBAR_H;
        out[n].w = 210;
        out[n].h = MENU_N * 26 + 8;
        out[n].rad = 10;
        n++;
    }
    struct surface *f = menu_focus_surface();
    bool live_open = (f != NULL && g_open_menu >= 0
                      && g_open_menu < f->menu_count);

    if ((live_open || g_app_fade.a > 0.004f) && n < max) {
        int dx = 8, rows = 0;

        if (live_open) {
            int mi = g_open_menu;

            dx = g_mb_menux[mi] < 8 ? 8 : g_mb_menux[mi];
            rows = f->menu_defs[mi].item_count;
        } else if (g_app_cache.valid) {
            dx = g_app_cache.dx;
            rows = g_app_cache.rows;
        }
        if (rows > 0) {
            out[n].x = dx;
            out[n].y = MENUBAR_H;
            out[n].w = 220;
            out[n].h = rows * 26 + 8;
            out[n].rad = 10;
            n++;
        }
    }
    return n;
}

static uint64_t pack_panel_rect(const struct panel_rect *p)
{
    uint64_t x0 = (uint64_t) (p->x < 0 ? 0 : p->x) & 0xfff;
    uint64_t y0 = (uint64_t) (p->y < 0 ? 0 : p->y) & 0xfff;
    uint64_t x1 = (uint64_t) (p->x + p->w) & 0xfff;
    uint64_t y1 = (uint64_t) (p->y + p->h) & 0xfff;
    uint64_t r = (uint64_t) p->rad & 0xf;

    return x0 | (y0 << 12) | (x1 << 24) | (y1 << 36) | (r << 48);
}

static void publish_panels(const struct panel_rect *p, int n)
{
    uint64_t packed[PANEL_MAX];
    int count = n > PANEL_MAX ? PANEL_MAX : n;

    for (int i = 0; i < count; i++)
        packed[i] = pack_panel_rect(&p[i]);
    if (g_win_active) {
        if (g_gpu_ep <= 0)
            return;
        sys_ipc_msg_t m;

        memset(&m, 0, sizeof(m));
        m.tag = GPU_PANELS;
        m.words[0] = (uint64_t) count;
        for (int i = 0; i < count; i++)
            m.words[1 + i] = packed[i];
        sys_ipc_send(g_gpu_ep, &m);
    } else {
        sys_display_panels(packed, count);
    }
}

static void dock_drawn_geom(int i, int n, const char *id, uint32_t now,
                            int *ox, int *oy, int *osz)
{
    int x0, y0;

    dock_layout(n, &x0, &y0);
    int ix = x0 + i * (DOCK_ICON + DOCK_GAP), iy = y0, sz = DOCK_ICON;
    float m = (i < DOCK_MAX_APPS) ? g_dock_mag[i] : 0.0f;

    if (m > 0.0f) {
        int delta = (int) ((DOCK_MAG - DOCK_ICON) * m + 0.5f);

        sz = DOCK_ICON + delta;
        ix -= delta / 2;
        iy -= delta;
    }
    for (int k = 0; k < g_bounce_n; k++)
        if (strcmp(g_bounce_id[k], id) == 0) {
            uint32_t dt = now - g_bounce_t[k];

            if (dt < 600) {
                float p = (float) dt / 600.0f;

                iy -= (int) (4.0f * p * (1.0f - p) * 18.0f);
            }
            break;
        }
    *ox = ix;
    *oy = iy;
    *osz = sz;
}

static void draw_dock(uint32_t * desk, int rw)
{
    if (!g_logged_in)
        return;
    struct surface *rep[DOCK_MAX_APPS];
    char ids[DOCK_MAX_APPS][64];
    int n = dock_collect(rep, ids);

    if (n == 0)
        return;

    int x0, y0;

    dock_layout(n, &x0, &y0);
    int total = n * DOCK_ICON + (n - 1) * DOCK_GAP;
    uint32_t now = now_ms();

    /* Track app ids to bounce a tile when it first appears. */
    bool seen[DOCK_MAX_APPS];

    for (int i = 0; i < DOCK_MAX_APPS; i++)
        seen[i] = false;
    for (int i = 0; i < n; i++) {
        int bi = -1;

        for (int k = 0; k < g_bounce_n; k++)
            if (strcmp(g_bounce_id[k], ids[i]) == 0) {
                bi = k;
                break;
            }
        if (bi < 0 && g_bounce_n < DOCK_MAX_APPS) {
            bi = g_bounce_n++;
            snprintf(g_bounce_id[bi], sizeof(g_bounce_id[bi]), "%s", ids[i]);
            g_bounce_t[bi] = g_dock_init_done ? now : now - 600;
        }
        if (bi >= 0)
            seen[bi] = true;
    }
    int outn = 0;

    for (int k = 0; k < g_bounce_n; k++)
        if (seen[k]) {
            if (outn != k) {
                strcpy(g_bounce_id[outn], g_bounce_id[k]);
                g_bounce_t[outn] = g_bounce_t[k];
            }
            outn++;
        }
    g_bounce_n = outn;
    g_dock_init_done = true;

    chrome_round_rect(desk, rw, x0 - DOCK_PAD, y0 - DOCK_PAD,
                      total + 2 * DOCK_PAD, DOCK_ICON + 2 * DOCK_PAD, 14,
                      0xC82A2A2C);

    for (int i = 0; i < n; i++) {
        int ix, iy, sz;

        dock_drawn_geom(i, n, ids[i], now, &ix, &iy, &sz);
        struct dock_icon *ic = icon_get(ids[i]);

        if (ic != NULL && ic->px != NULL) {
            draw_icon(desk, rw, ix, iy, sz, ic);
        } else {
            chrome_round_rect(desk, rw, ix, iy, sz, sz, sz / 5,
                              app_color(ids[i]));

            char L[2] = { ids[i][0] ? ids[i][0] : '?', '\0' };
            int tp = sz * 3 / 5;

            if (L[0] >= 'a' && L[0] <= 'z')
                L[0] = (char) (L[0] - 32);
            chrome_text(desk, rw, ix + sz / 2 - tp / 4, iy + sz / 2 - tp / 2,
                        tp, L, 0xFFFFFFFF, sz);
        }

        if (rep[i] != NULL)
            chrome_circle(desk, rw,
                          x0 + i * (DOCK_ICON + DOCK_GAP) + DOCK_ICON / 2,
                          y0 + DOCK_ICON + DOCK_PAD - 2, 3,
                          (g_focus == rep[i]) ? 0xFFFFFFFF : 0xFFB0B0B4);
    }
}

/* ------------------------------------------------------------------ *
 * hanos_appmenu: a client publishes the menu shown in the top bar while
 * one of its surfaces holds focus, and receives the item the user picks.
 * ------------------------------------------------------------------ */

static void appmenu_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    wl_resource_destroy(r);
}

static void menu_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s != NULL && s->menu_res == r) {
        s->menu_res = NULL;
        s->menu_title[0] = '\0';
        s->menu_count = 0;
        s->menu_build_cur = -1;
        g_open_menu = -1;
        g_dirty = true;
    }
    wl_resource_destroy(r);
}

static void menu_set_title(struct wl_client *c, struct wl_resource *r,
                           const char *title)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s == NULL)
        return;
    snprintf(s->menu_title, sizeof(s->menu_title), "%s", title ? title : "");
    /* A title starts a fresh publish. */
    s->menu_count = 0;
    s->menu_build_cur = -1;
}

static void menu_add_menu(struct wl_client *c, struct wl_resource *r,
                          const char *label)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s == NULL || s->menu_count >= 8)
        return;
    int i = s->menu_count;

    snprintf(s->menu_defs[i].label, sizeof(s->menu_defs[i].label), "%s",
             label ? label : "");
    s->menu_defs[i].item_count = 0;
    s->menu_build_cur = i;
    s->menu_count++;
}

static void menu_add_item(struct wl_client *c, struct wl_resource *r,
                          uint32_t id, const char *label)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    if (s == NULL || s->menu_build_cur < 0)
        return;
    int i = s->menu_build_cur;

    if (s->menu_defs[i].item_count >= 16)
        return;
    int k = s->menu_defs[i].item_count;

    s->menu_defs[i].items[k].id = id;
    snprintf(s->menu_defs[i].items[k].label,
             sizeof(s->menu_defs[i].items[k].label), "%s", label ? label : "");
    s->menu_defs[i].item_count++;
}

static void menu_commit(struct wl_client *c, struct wl_resource *r)
{
    (void) c;
    struct surface *s = wl_resource_get_user_data(r);

    comp_log("comp: appmenu menus=%d nsurf=%d\n", s ? s->menu_count : -1,
             g_nsurf);
    g_open_menu = -1;
    g_dirty = true;
}

static const struct hanos_menu_v1_interface menu_impl = {
    .destroy = menu_destroy,
    .set_title = menu_set_title,
    .add_menu = menu_add_menu,
    .add_item = menu_add_item,
    .commit = menu_commit,
};

static void appmenu_get_menu(struct wl_client *c, struct wl_resource *r,
                             uint32_t id, struct wl_resource *surface)
{
    struct surface *s = wl_resource_get_user_data(surface);
    struct wl_resource *res = wl_resource_create(c, &hanos_menu_v1_interface,
                                                 wl_resource_get_version(r),
                                                 id);

    if (res == NULL) {
        wl_client_post_no_memory(c);
        return;
    }
    wl_resource_set_implementation(res, &menu_impl, s, NULL);
    if (s != NULL)
        s->menu_res = res;
}

static const struct hanos_appmenu_v1_interface appmenu_impl = {
    .destroy = appmenu_destroy,
    .get_menu = appmenu_get_menu,
};

static void bind_appmenu(struct wl_client *c, void *data, uint32_t v,
                         uint32_t id)
{
    (void) data;
    struct wl_resource *r = wl_resource_create(c, &hanos_appmenu_v1_interface, v,
                                               id);

    if (r != NULL)
        wl_resource_set_implementation(r, &appmenu_impl, NULL, NULL);
}

static const char *menu_label(int idx)
{
    static const char *const en[] = {
        "About HanOS", "Lock", "Power Off", "Language: 中文"
    };
    static const char *const zh[] = {
        "关于 HanOS", "锁定", "关机", "语言：English"
    };

    return g_zh ? zh[idx] : en[idx];
}

static void language_apply(void)
{
    setenv("HANOS_LANG", g_zh ? "zh" : "en", 1);
    setenv("LANG", g_zh ? "zh_CN.UTF-8" : "en_US.UTF-8", 1);
}

static void language_save(void)
{
    const char *xdg = getenv("XDG_STATE_HOME");

    if (xdg == NULL || xdg[0] == '\0')
        xdg = "/data/root/.local/state";
    char path[256];

    snprintf(path, sizeof(path), "%s/compositor/language", xdg);
    FILE *f = fopen(path, "w");

    if (f != NULL) {
        fprintf(f, "%s\n", g_zh ? "zh" : "en");
        fclose(f);
    }
}

static void language_toggle(void)
{
    g_zh = !g_zh;
    language_apply();
    language_save();
    g_dirty = true;
    comp_log("compositor: language %s\n", g_zh ? "zh" : "en");
}



static void session_lock(void)
{
    g_logged_in = false;
    tty_key_route(false);
    g_login_state = LOGIN_PASS;
    g_login_field[0] = '\0';
    g_login_first[0] = '\0';
    g_login_len = 0;
    g_login_msg[0] = '\0';
    g_login_msg_bad = false;
    g_login_hover = false;
    g_login_down = false;
    g_login_cursor_on = true;
    g_menu_open = false;
    g_ptr_grab = NULL;
    gpu_backdrop_set(false);
    g_dirty = true;
    comp_log("compositor: lock\n");
    fflush(stdout);
}

static void menu_action(int idx)
{
    if (idx == 0) {
        g_about_open = true;
        g_menu_open = false;
        g_dirty = true;
    } else if (idx == 1) {
        session_lock();
    } else if (idx == 2) {
        if (sys_power_off() != 0)
            comp_log("compositor: power off failed\n");
        return;
    } else if (idx == 3) {
        language_toggle();
        return;
    }
    comp_log("compositor: menu %d\n", idx);
    fflush(stdout);
}

static bool menubar_press(int32_t x, int32_t y)
{
    struct surface *f = g_focus;
    int mx = 8, my = MENUBAR_H, mw = 210, ih = 26;

    g_apple_hover = -1;
    g_app_hover = -1;

    if (y < MENUBAR_H) {
        if (x < 30) {
            g_menu_open = !g_menu_open;
            g_open_menu = -1;
            g_dirty = true;
            return true;
        }
        if (f != NULL && g_mb_menucount > 0) {
            for (int i = 0; i < g_mb_menucount; i++) {
                if (x >= g_mb_menux[i] - 4
                    && x < g_mb_menux[i] + g_mb_menuw[i] + 8) {
                    g_open_menu = (g_open_menu == i) ? -1 : i;
                    g_menu_open = false;
                    g_dirty = true;
                    return true;
                }
            }
        }
        g_menu_open = false;
        g_open_menu = -1;
        g_dirty = true;
        return true;
    }
    if (g_menu_open) {
        if (x >= mx && x < mx + mw && y >= my + 4
            && y < my + 4 + MENU_N * ih) {
            int idx = (y - (my + 4)) / ih;

            if (idx >= 0 && idx < MENU_N)
                menu_action(idx);
        }
        g_menu_open = false;
        g_dirty = true;
        return true;
    }
    if (f != NULL && g_open_menu >= 0 && g_open_menu < f->menu_count) {
        int mi = g_open_menu;
        int dx = g_mb_menux[mi] < 8 ? 8 : g_mb_menux[mi];
        int rows = f->menu_defs[mi].item_count;

        if (x >= dx && x < dx + 220 && y >= my + 4
            && y < my + 4 + rows * ih) {
            int idx = (y - (my + 4)) / ih;

            if (idx >= 0 && idx < rows && f->menu_res != NULL)
                hanos_menu_v1_send_activated(f->menu_res,
                                             f->menu_defs[mi].items[idx].id);
        }
        g_open_menu = -1;
        g_dirty = true;
        return true;
    }
    return false;
}

static void draw_apple(uint32_t * desk, int rw, int cx, int cy, uint32_t col)
{
    chrome_circle(desk, rw, cx - 3, cy + 1, 4, col);
    chrome_circle(desk, rw, cx + 3, cy + 1, 4, col);
    chrome_circle(desk, rw, cx, cy + 3, 5, col);
    chrome_circle(desk, rw, cx + 3, cy - 6, 2, col);
}

/* A tapered, antialiased brush stroke: a capsule of radius r0..r1 along the
 * segment. Coverage is analytic so a seal carved at 16 px stays smooth. */
static void brush_seg(uint32_t * desk, int rw, float x0, float y0, float x1,
                      float y1, float r0, float r1, uint32_t col)
{
    float dx = x1 - x0, dy = y1 - y0;
    float l2 = dx * dx + dy * dy;
    float rm = r0 > r1 ? r0 : r1;
    float lx = x0 < x1 ? x0 : x1, hx = x0 > x1 ? x0 : x1;
    float ly = y0 < y1 ? y0 : y1, hy = y0 > y1 ? y0 : y1;
    int minx = (int) (lx - rm - 1), maxx = (int) (hx + rm + 1);
    int miny = (int) (ly - rm - 1), maxy = (int) (hy + rm + 1);

    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float t = 0.0f;

            if (l2 > 0.0f) {
                t = ((px - x0) * dx + (py - y0) * dy) / l2;
                t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
            }
            float ex = px - (x0 + t * dx), ey = py - (y0 + t * dy);
            float q = ex * ex + ey * ey;
            float d = q <= 0.0f ? 0.0f : aa_sqrt(q);
            float r = r0 + (r1 - r0) * t;
            float cov = r + 0.5f - d;

            if (cov <= 0.0f)
                continue;
            if (cov > 1.0f)
                cov = 1.0f;
            chrome_blend(desk, rw, x, y,
                         (((uint32_t) (cov * 255)) << 24) | (col & 0xFFFFFF));
        }
    }
}

/* The Han character drawn as calligraphy: a flowing water radical on the left,
 * then on the right the top horizontal that turns into a falling sweep, closed
 * by the crossing na stroke. Tapered ends read like a brush. */
static void draw_han_scaled(uint32_t * desk, int rw, float ox, float oy,
                            float s, uint32_t col)
{
    brush_seg(desk, rw, ox + 4.0f * s, oy + 3.3f * s,
              ox + 5.0f * s, oy + 4.7f * s, 1.3f * s, 1.0f * s, col);
    brush_seg(desk, rw, ox + 4.2f * s, oy + 6.6f * s,
              ox + 5.1f * s, oy + 8.0f * s, 1.2f * s, 0.9f * s, col);
    brush_seg(desk, rw, ox + 2.7f * s, oy + 12.4f * s,
              ox + 6.9f * s, oy + 9.8f * s, 1.3f * s, 0.7f * s, col);
    brush_seg(desk, rw, ox + 8.6f * s, oy + 3.4f * s,
              ox + 12.8f * s, oy + 3.2f * s, 1.5f * s, 1.3f * s, col);
    brush_seg(desk, rw, ox + 12.8f * s, oy + 3.2f * s,
              ox + 9.4f * s, oy + 8.2f * s, 1.3f * s, 1.1f * s, col);
    brush_seg(desk, rw, ox + 9.4f * s, oy + 8.2f * s,
              ox + 7.3f * s, oy + 13.6f * s, 1.1f * s, 0.8f * s, col);
    brush_seg(desk, rw, ox + 8.2f * s, oy + 5.6f * s,
              ox + 14.6f * s, oy + 13.8f * s, 1.0f * s, 1.6f * s, col);
}

static void draw_logo_at(uint32_t * desk, int rw, int x0, int y0, int sz)
{
    int b = sz / 20;
    int r = (sz * 3 + 10) / 20;
    int ri = (sz * 2 + 10) / 20;
    float s = (float) sz / 20.0f;

    if (b < 1)
        b = 1;
    if (r < 2)
        r = 2;
    if (ri < 1)
        ri = 1;
    chrome_round_rect(desk, rw, x0, y0, sz, sz, r, 0xFF8E241A);
    chrome_round_rect(desk, rw, x0 + b, y0 + b, sz - 2 * b, sz - 2 * b,
                      ri, 0xFFC0392B);
    draw_han_scaled(desk, rw, (float) x0 + 2.0f * s, (float) y0 + 1.0f * s,
                    s, 0xFFFFFFFF);
}

/* Draw the brand mark: a vermilion seal with the Han character reversed out. */
static void draw_logo(uint32_t * desk, int rw, uint32_t col)
{
    (void) col;

    int sz = 20;
    int x0 = 16 - sz / 2;
    int y0 = MENUBAR_H / 2 - sz / 2;

    draw_logo_at(desk, rw, x0, y0, sz);
}

static void draw_menubar(uint32_t * desk, int rw)
{
    if (!g_logged_in)
        return;
    /* Opaque bar: a translucent bar lets the moving rain show through and the
     * straight-alpha text blends into it, which reads as blurry. */
    chrome_fill_alpha(desk, rw, 0, 0, g_desk_w, MENUBAR_H, 0xCCE8E9EE);
    chrome_fill_alpha(desk, rw, 0, MENUBAR_H - 1, g_desk_w, 1, 0x66B9BAC0);

    uint32_t ink = 0xFF1C1C20;
    struct surface *f = g_focus;

    /* Only read the menu from a surface that is still live. A focused surface
     * that has already left the list must not keep its app menu on the bar. */
    if (f != NULL) {
        bool live = false;

        for (int i = 0; i < g_nsurf; i++)
            if (g_surf[i] == f) {
                live = true;
                break;
            }
        if (!live)
            f = NULL;
    }

    if (g_menu_open)
        chrome_round_rect(desk, rw, 4, 2, 24, MENUBAR_H - 4, 6,
                          0x30000000);
    draw_logo(desk, rw, ink);

    const char *name =
        f ? (f->menu_title[0] ? f->menu_title
             : (f->app_id[0] ? f->app_id : (f->title[0] ? f->title : "App")))
        : "Finder";
    int ytext = (MENUBAR_H - 14) / 2;
    int namew = chrome_text(desk, rw, 32, ytext, 14, name, ink, 300);

    chrome_text(desk, rw, 33, ytext, 14, name, ink, 300);
    int pen = 32 + namew;

    bool live_open = (f != NULL && g_open_menu >= 0
                      && g_open_menu < f->menu_count);

    /* Top level menu labels published by the focused client. Record their
     * extents so a press maps back to the same slots drawn here. */
    g_mb_menucount = 0;
    if (f != NULL && f->menu_count > 0) {
        chrome_line(desk, rw, pen + 9, ytext + 2, pen + 9, ytext + 13,
                    0x33303038);
        pen += 22;
        for (int i = 0; i < f->menu_count && i < MB_MAXMENU; i++) {
            int w = chrome_text_width(f->menu_defs[i].label, 14);

            if (live_open && g_open_menu == i)
                chrome_round_rect(desk, rw, pen - 6, 2, w + 12,
                                  MENUBAR_H - 4, 6, 0x30000000);
            chrome_text(desk, rw, pen, ytext, 14, f->menu_defs[i].label, ink,
                        200);
            g_mb_menux[i] = pen;
            g_mb_menuw[i] = w;
            pen += w + 18;
            g_mb_menucount++;
        }
    }

    static time_t clock_last;
    static char cb[8] = "--:--";
    time_t now = time(NULL);

    if (now != clock_last) {
        clock_last = now;
        struct tm *tm = gmtime(&now);

        if (tm != NULL)
            snprintf(cb, sizeof(cb), "%02d:%02d", tm->tm_hour, tm->tm_min);
    }
    chrome_text(desk, rw, g_desk_w - 52, (MENUBAR_H - 14) / 2, 14, cb, ink, 48);

    if (live_open) {
        int mi = g_open_menu;
        int dx = g_mb_menux[mi] < 8 ? 8 : g_mb_menux[mi];
        int rows = f->menu_defs[mi].item_count;

        g_app_cache.valid = true;
        g_app_cache.dx = dx;
        g_app_cache.rows = rows < 16 ? rows : 16;
        for (int i = 0; i < g_app_cache.rows; i++)
            snprintf(g_app_cache.labels[i], sizeof(g_app_cache.labels[i]),
                     "%s", f->menu_defs[mi].items[i].label);
    }
    if (g_apple_fade.a > 0.004f) {
        uint32_t a = (uint32_t) (g_apple_fade.a * 255.0f + 0.5f);

        chrome_round_rect(desk, rw, 8, MENUBAR_H, 210, MENU_N * 26 + 8, 10,
                          (a << 24) | 0xF2F2F5);
        static const char *const menu_icon_ids[MENU_N] = {
            "menu_about", "menu_lock", "menu_power", "menu_language"
        };

        for (int i = 0; i < MENU_N; i++) {
            int iy = MENUBAR_H + 4 + i * 26;
            bool hov = (g_apple_hover == i);
            struct dock_icon *mic = icon_get(menu_icon_ids[i]);

            if (hov)
                chrome_round_rect(desk, rw, 12, iy + 1, 202, 24, 6,
                                  (a << 24) | 0x0A84FF);
            if (mic != NULL)
                draw_icon_alpha(desk, rw, 19, iy + 5, 16, mic, (int) a);
            chrome_text_alpha(desk, rw, 42, iy + 5, 14,
                              menu_label(i), hov ? 0xFFFFFF : ink, 170, a);
        }
    }
    if (g_app_fade.a > 0.004f && g_app_cache.valid) {
        uint32_t a = (uint32_t) (g_app_fade.a * 255.0f + 0.5f);
        int dx = g_app_cache.dx, rows = g_app_cache.rows;

        chrome_round_rect(desk, rw, dx, MENUBAR_H, 220, rows * 26 + 8, 10,
                          (a << 24) | 0xF2F2F5);
        for (int i = 0; i < rows; i++) {
            int iy = MENUBAR_H + 4 + i * 26;
            bool hov = (g_app_hover == i);

            if (hov)
                chrome_round_rect(desk, rw, dx + 4, iy + 1, 212, 24, 6,
                                  (a << 24) | 0x0A84FF);
            chrome_text_alpha(desk, rw, dx + 14, iy + 5, 14,
                              g_app_cache.labels[i], hov ? 0xFFFFFF : ink,
                              200, a);
        }
    }
}

static struct dock_icon g_avatar;
static int g_avatar_loaded;

static struct dock_icon *avatar_icon_get(void)
{
    if (g_avatar_loaded)
        return g_avatar.px != NULL ? &g_avatar : NULL;
    g_avatar_loaded = 1;
    snprintf(g_avatar.id, sizeof(g_avatar.id), "avatar-default");
    const char *dirs[2] = { "/usr/share/icons/", "/data/usr/share/icons/" };
    char path[128];

    for (int d = 0; d < 2 && g_avatar.px == NULL; d++) {
        snprintf(path, sizeof(path), "%savatar-default.png", dirs[d]);
        png_load(path, &g_avatar.px, &g_avatar.w, &g_avatar.h);
    }
    if (g_avatar.px == NULL) {
        g_avatar.w = g_avatar.h = 0;
    } else if (g_avatar.w > 84 || g_avatar.h > 84) {
        icon_downsample(&g_avatar, 84);
    }
    return g_avatar.px != NULL ? &g_avatar : NULL;
}

static void login_button_rect(int *bx, int *by, int *br)
{
    int x0 = (g_desk_w - LOGIN_CARD_W) / 2;
    int y0 = (g_desk_h - LOGIN_CARD_H) / 2;
    int fx = x0 + 52, fy = y0 + 160, fw = LOGIN_CARD_W - 104;

    *bx = fx + fw - 36;
    *by = fy + 5;
    *br = 16;
}

static bool login_button_hit(int32_t x, int32_t y)
{
    int bx, by, br;
    int dx, dy;

    login_button_rect(&bx, &by, &br);
    dx = x - bx;
    dy = y - (by + br);
    return dx * dx + dy * dy <= (br + 4) * (br + 4);
}

static void draw_login(uint32_t * desk, int rw)
{
    int cw = LOGIN_CARD_W, ch = LOGIN_CARD_H;
    int x0 = (g_desk_w - cw) / 2, y0 = (g_desk_h - ch) / 2;
    int cx = g_desk_w / 2;

    int ay = y0 + 68;
    struct dock_icon *av = avatar_icon_get();

    if (av != NULL) {
        draw_icon(desk, rw, cx - 42, ay - 42, 84, av);
    } else {
        chrome_circle(desk, rw, cx, ay, 38, 0xFF556B8E);
        chrome_text(desk, rw, cx - 7, ay - 14, 24, "r", 0xFFFFFFFF, 40);
    }
    const char *user = "root";
    int uw = chrome_text_width(user, 20);

    chrome_text(desk, rw, cx - uw / 2, y0 + 122, 20, user,
                0xFFFFFFFF, 120);
    const char *label =
        (g_login_state == LOGIN_CONFIRM) ? tr("Retype Password", "再次输入密码") : tr("Enter Password", "输入密码");
    int fx = x0 + 52, fy = y0 + 160, fw = cw - 104, fh = 42;

    chrome_round_rect(desk, rw, fx, fy, fw, fh, 11, 0xA6202430);
    uint32_t bullet = 0xFFF4F6FA;

    if (g_login_len == 0) {
        chrome_text(desk, rw, fx + 20, fy + 14, 13, label,
                    0xFFC3C9D4, fw - 64);
    } else {
        int visible = g_login_len < 18 ? g_login_len : 18;

        for (int i = 0; i < visible; i++)
            chrome_circle(desk, rw, fx + 20 + i * 13, fy + fh / 2, 3,
                          bullet);
    }
    if (g_login_cursor_on) {
        int visible = g_login_len < 18 ? g_login_len : 18;
        int cxcur = fx + (g_login_len == 0 ? 15 : 15 + visible * 13);

        chrome_fill(desk, rw, cxcur, fy + 10, 2, 22, 0xFFF4F6FA);
    }
    int bx, by, br;

    login_button_rect(&bx, &by, &br);
    uint32_t bcol = g_login_down ? 0xFF0066D6
        : (g_login_hover ? 0xFF3AA0FF : 0xFF0A84FF);

    if (g_login_hover || g_login_down) {
        chrome_circle(desk, rw, bx, by + br, br + 3,
                      g_login_down ? 0x550066D6 : 0x333AA0FF);
    }
    chrome_circle(desk, rw, bx, by + br, br, bcol);
    int glyph = g_login_down ? 1 : 0;

    chrome_line(desk, rw, bx - 5, by + br + glyph, bx + 5,
                by + br + glyph, 0xFFFFFFFF);
    chrome_line(desk, rw, bx + 1, by + br - 4 + glyph, bx + 5,
                by + br + glyph, 0xFFFFFFFF);
    chrome_line(desk, rw, bx + 1, by + br + 4 + glyph, bx + 5,
                by + br + glyph, 0xFFFFFFFF);
    if (g_login_msg[0]) {
        uint32_t col = g_login_msg_bad ? 0xFFFF6B6B : 0xFFD0D5DE;
        int tw = chrome_text_width(g_login_msg, 12);
        int tx = cx - tw / 2;

        chrome_text(desk, rw, tx, y0 + 228, 12, g_login_msg, col, 320);
    } else {
        const char *hint = tr("Press Enter to sign in", "按回车登录");
        int tw = chrome_text_width(hint, 12);
        int tx = cx - tw / 2;

        chrome_text(desk, rw, tx, y0 + 228, 12, hint, 0xFFC3C9D4, 320);
    }
}

#ifndef HANOS_VERSION
#define HANOS_VERSION "0.1.2"
#endif

static void draw_about(uint32_t * desk, int rw)
{
    if (!g_about_open)
        return;
    int w = ABOUT_W, h = ABOUT_H;
    int x0 = (g_desk_w - w) / 2, y0 = (g_desk_h - h) / 2;
    int cx = g_desk_w / 2;
    uint32_t ink = 0xFF1D1D1F;
    uint32_t muted = 0xFF6B7078;

    chrome_round_rect(desk, rw, x0 - 18, y0 - 14, w + 36, h + 40, 30,
                      0x14000000);
    chrome_round_rect(desk, rw, x0 - 10, y0 - 8, w + 20, h + 24, 24,
                      0x22000000);
    chrome_round_rect(desk, rw, x0 - 4, y0 - 3, w + 8, h + 12, 20,
                      0x38000000);
    chrome_round_rect(desk, rw, x0 - 1, y0 - 1, w + 2, h + 2, 19,
                      0x22000000);
    chrome_round_rect(desk, rw, x0, y0, w, h, 18, 0xFFF6F7F9);

    int ix = cx - 32, iy = y0 + 28;

    chrome_round_rect(desk, rw, ix - 2, iy - 2, 68, 68, 12, 0x22000000);
    draw_logo_at(desk, rw, ix, iy, 64);

    const char *name = "HanOS";
    int nw = chrome_text_width(name, 24);
    int nx = cx - nw / 2;

    chrome_text(desk, rw, nx, y0 + 100, 24, name, ink, 200);
    chrome_text(desk, rw, nx + 1, y0 + 100, 24, name, ink, 200);
    const char *sub = tr("Microkernel Operating System", "微内核操作系统");
    int sw = chrome_text_width(sub, 13);

    chrome_text(desk, rw, cx - sw / 2, y0 + 134, 13, sub, muted, 300);
    char ver[96];

    snprintf(ver, sizeof(ver), "%s %s", tr("Version", "版本"),
             HANOS_VERSION);
    int vw = chrome_text_width(ver, 12);

    chrome_round_rect(desk, rw, cx - vw / 2 - 12, y0 + 154, vw + 24, 22, 11,
                      0x12000000);
    chrome_text(desk, rw, cx - vw / 2, y0 + 159, 12, ver, 0xFF3A3A3C, 300);

    int card_x = x0 + 30, card_y = y0 + 188, card_w = w - 60, card_h = 108;

    chrome_round_rect(desk, rw, card_x, card_y, card_w, card_h, 12,
                      0x0B000000);
    const char *labels[4] = {
        tr("Version", "版本"), tr("Kernel", "内核"),
        tr("Graphics", "图形"), tr("Architecture", "架构")
    };
    const char *values[4] = {
        HANOS_VERSION, tr("HanOS Microkernel", "HanOS 微内核"),
        tr("Wayland compositor", "Wayland 合成器"), "x86_64"
    };

    for (int i = 0; i < 4; i++) {
        int ry = card_y + 4 + i * 25;

        if (i > 0)
            chrome_fill_alpha(desk, rw, card_x + 14, ry, card_w - 28, 1,
                              0x1A000000);
        chrome_text(desk, rw, card_x + 14, ry + 6, 12, labels[i], muted, 140);
        int valw = chrome_text_width(values[i], 12);

        chrome_text(desk, rw, card_x + card_w - 14 - valw, ry + 6, 12,
                    values[i], ink, 220);
    }
    const char *copy = "© HanOS Project";
    int cw = chrome_text_width(copy, 11);

    chrome_text(desk, rw, cx - cw / 2, y0 + 314, 11, copy, 0xFF8A8F98, 200);
    const char *hint = tr("Click anywhere to close", "点击任意处关闭");
    int hw = chrome_text_width(hint, 11);

    chrome_text(desk, rw, cx - hw / 2, y0 + 332, 11, hint, 0xFF9A9FA8, 220);
}

static void login_submit(void)
{
    if (g_login_state == LOGIN_CONFIRM) {
        if (strcmp(g_login_first, g_login_field) != 0) {
            snprintf(g_login_msg, sizeof(g_login_msg),
                     tr("Passwords do not match", "两次密码不一致"));
            g_login_msg_bad = true;
            g_login_state = LOGIN_PASS;
            g_login_len = 0;
            g_login_field[0] = '\0';
            comp_log("compositor: login mismatch\n");
            return;
        }
        char hash[256];

        if (g_login_first[0] == '\0') {
            snprintf(g_login_msg, sizeof(g_login_msg),
                     tr("Password cannot be empty", "密码不能为空"));
            g_login_msg_bad = true;
            g_login_state = LOGIN_PASS;
            g_login_len = 0;
            g_login_field[0] = '\0';
            return;
        }
        pw_hash_new(g_login_first, hash, sizeof(hash));
        if (!pw_shadow_set("root", hash)) {
            snprintf(g_login_msg, sizeof(g_login_msg),
                     tr("Cannot save password to data store", "无法保存密码到数据存储"));
            g_login_msg_bad = true;
            g_login_state = LOGIN_PASS;
            g_login_len = 0;
            g_login_field[0] = '\0';
            comp_log("compositor: login save failed\n");
            return;
        }
        g_logged_in = true;
        session_restore_key_route();
        gpu_backdrop_set(true);
        g_login_hover = false;
        g_login_down = false;
        g_login_field[0] = '\0';
        g_login_len = 0;
        g_login_msg[0] = '\0';
        g_dirty = true;
        comp_log("compositor: login ok\n");
        fflush(stdout);
        return;
    }
    char hash[256];

    if (!pw_shadow_get("root", hash, sizeof(hash)))
        hash[0] = '\0';
    if (pw_shadow_unavailable()) {
        snprintf(g_login_msg, sizeof(g_login_msg),
                 tr("Password store unavailable", "密码存储不可用"));
        g_login_msg_bad = true;
        g_login_len = 0;
        g_login_field[0] = '\0';
        comp_log("compositor: login unavailable\n");
        return;
    }
    if (hash[0] == '\0') {
        if (g_login_field[0] == '\0') {
            snprintf(g_login_msg, sizeof(g_login_msg),
                     "Password cannot be empty");
            g_login_msg_bad = true;
            return;
        }
        snprintf(g_login_first, sizeof(g_login_first), "%s", g_login_field);
        g_login_state = LOGIN_CONFIRM;
        g_login_len = 0;
        g_login_field[0] = '\0';
        snprintf(g_login_msg, sizeof(g_login_msg), "%s", tr("Retype new password", "请再次输入新密码"));
        g_login_msg_bad = false;
        comp_log("compositor: login confirm\n");
        fflush(stdout);
        return;
    }
    if (pw_verify(hash, g_login_field)) {
        g_logged_in = true;
        session_restore_key_route();
        gpu_backdrop_set(true);
        g_login_hover = false;
        g_login_down = false;
        g_login_field[0] = '\0';
        g_login_len = 0;
        g_login_msg[0] = '\0';
        g_dirty = true;
        comp_log("compositor: login ok\n");
        fflush(stdout);
    } else {
        snprintf(g_login_msg, sizeof(g_login_msg), "%s", tr("Incorrect password", "密码错误"));
        g_login_msg_bad = true;
        g_login_len = 0;
        g_login_field[0] = '\0';
        comp_log("compositor: login failed\n");
        fflush(stdout);
    }
}

static void login_key(uint8_t ch)
{
    g_login_cursor_on = true;
    if (ch == '\n' || ch == '\r') {
        login_submit();
    } else if (ch == '\b' || ch == 0x7f) {
        if (g_login_len > 0) {
            g_login_len--;
            g_login_field[g_login_len] = '\0';
        }
    } else if (ch >= 0x20 && ch < 0x7f) {
        if (g_login_len < (int) sizeof(g_login_field) - 1) {
            g_login_field[g_login_len++] = (char) ch;
            g_login_field[g_login_len] = '\0';
        }
    }
    g_dirty = true;
}

#define SW_TILE_W   112
#define SW_TILE_H   108
#define SW_GAP      10

static void switcher_bounds(int n, int *x0, int *y0, int *w, int *h)
{
    int total = n * SW_TILE_W + (n > 0 ? (n - 1) * SW_GAP : 0);
    int boxw = total + 28, boxh = SW_TILE_H + 28;

    *x0 = (g_desk_w - boxw) / 2;
    *y0 = (g_desk_h - boxh) / 2;
    if (*x0 < 0)
        *x0 = 0;
    if (*y0 < 0)
        *y0 = 0;
    *w = boxw;
    *h = boxh;
}

static void draw_switcher(uint32_t * desk, int rw)
{
    if (!g_switcher_open || g_sw_n <= 0)
        return;
    int bx, by, bw, bh;

    switcher_bounds(g_sw_n, &bx, &by, &bw, &bh);
    chrome_round_rect(desk, rw, bx, by, bw, bh, 16, 0xE6202028);

    for (int i = 0; i < g_sw_n; i++) {
        struct surface *s = g_sw_list[i];
        int tx = bx + 14 + i * (SW_TILE_W + SW_GAP);
        int ty = by + 14;

        if (i == g_sw_sel) {
            chrome_round_rect(desk, rw, tx, ty, SW_TILE_W, SW_TILE_H, 12,
                              0x44FFFFFF);
            chrome_round_rect(desk, rw, tx + 2, ty + 2, SW_TILE_W - 4,
                              SW_TILE_H - 4, 10, 0x33FFFFFF);
        }
        const char *id = s->app_id[0] ? s->app_id
            : (s->title[0] ? s->title : "app");
        struct dock_icon *ic = icon_get(id);
        int isz = DOCK_ICON;

        if (ic != NULL && ic->px != NULL)
            draw_icon(desk, rw, tx + (SW_TILE_W - isz) / 2, ty + 10, isz, ic);
        else {
            chrome_round_rect(desk, rw, tx + (SW_TILE_W - isz) / 2, ty + 10,
                              isz, isz, isz / 5, app_color(id));
        }
        const char *label = s->title[0] ? s->title : id;
        int tw = 0;

        for (const char *q = label; *q; q++)
            tw += 7;
        if (tw > SW_TILE_W - 8)
            tw = SW_TILE_W - 8;
        chrome_text(desk, rw, tx + (SW_TILE_W - tw) / 2, ty + 68, 13, label,
                    0xFFFFFFFF, SW_TILE_W - 8);
    }
}

/* Composite a premultiplied source pixel over the premultiplied layer. */
static void put_premul_argb(uint32_t * desk, int rw, int X, int Y, uint32_t v)
{
    if (X < 0 || X >= rw || Y < 0 || Y >= g_desk_h)
        return;
    uint32_t a = v >> 24;

    if (a == 0)
        return;
    if (a == 255) {
        desk[(size_t) Y * rw + X] = v | 0xFF000000u;
        return;
    }
    uint32_t d = desk[(size_t) Y * rw + X];
    uint32_t da = d >> 24;
    uint32_t ia = 255 - a;
    uint32_t r = ((v >> 16) & 0xff) + (((d >> 16) & 0xff) * ia) / 255;
    uint32_t g = ((v >> 8) & 0xff) + (((d >> 8) & 0xff) * ia) / 255;
    uint32_t b = (v & 0xff) + ((d & 0xff) * ia) / 255;
    uint32_t oa = a + (da * ia) / 255;

    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    if (oa > 255) oa = 255;
    desk[(size_t) Y * rw + X] = (oa << 24) | (r << 16) | (g << 8) | b;
}

/* Software cursor for the framebuffer path, matching the GPU cursor states. */
static bool g_mouse_ready;

static void draw_cursor(uint32_t * desk, int rw)
{
    if (!g_mouse_ready)
        return;
    const struct cursor_bitmap *bm = &cursor_bitmaps[g_cursor_shape];
    int ox = g_ptr_x - bm->hot_x, oy = g_ptr_y - bm->hot_y;

    for (int y = 0; y < bm->h; y++)
        for (int x = 0; x < bm->w; x++) {
            uint32_t v = bm->px[y * bm->w + x];

            if (v >> 24)
                put_premul_argb(desk, rw, ox + x, oy + y, v);
        }
}

static bool id_mentions(const char *id, const char *a, const char *b)
{
    if (id == NULL)
        return false;
    if (strstr(id, a) != NULL)
        return true;
    return b != NULL && strstr(id, b) != NULL;
}

static void update_cursor_shape(void)
{
    struct surface *s = surface_at(g_ptr_x, g_ptr_y);
    int shape = CURSOR_ARROW;
    bool over_dock = dock_hit(g_ptr_x, g_ptr_y) >= 0;
    bool over_bar = g_ptr_y < MENUBAR_H;

    if (g_ptr_grab != NULL) {
        shape = g_grab_shape;
    } else if (!g_logged_in) {
        shape = login_button_hit(g_ptr_x, g_ptr_y) ? CURSOR_HAND
            : CURSOR_ARROW;
    } else if (g_resize != NULL) {
        shape = CURSOR_RESIZE;
    } else if (s != NULL && s->xdg_toplevel != NULL && !s->minimized
               && !s->maximized
               && g_ptr_x >= s->x + dest_w(s) - 16
               && g_ptr_y >= s->y + dest_h(s) - 16) {
        shape = CURSOR_RESIZE;
    } else if (over_dock || over_bar) {
        shape = CURSOR_HAND;
    } else if (s != NULL && s->xdg_toplevel != NULL && !s->minimized
               && id_mentions(s->app_id, "term", "console")
               && g_ptr_x >= s->x + dest_w(s) - 12
               && g_ptr_x < s->x + dest_w(s)
               && g_ptr_y >= s->y && g_ptr_y < s->y + dest_h(s)) {
        shape = CURSOR_VRESIZE;
    } else if (s != NULL && s->xdg_toplevel != NULL && !s->minimized
               && g_ptr_x >= s->x && g_ptr_x < s->x + dest_w(s)
               && g_ptr_y >= s->y && g_ptr_y < s->y + dest_h(s)
               && (id_mentions(s->app_id, "term", "console")
                   || id_mentions(s->app_id, "edit", NULL)
                   || id_mentions(s->app_id, "text", NULL)
                   || id_mentions(s->title, "vim", "nano"))) {
        shape = CURSOR_TEXT;
    }
    if (shape == g_cursor_shape)
        return;
    g_cursor_shape = shape;
    if (g_win_active && !g_hw_rain && g_gpu_ep > 0) {
        sys_ipc_msg_t m;

        memset(&m, 0, sizeof(m));
        m.tag = GPU_CURSOR_SHAPE;
        m.words[0] = (uint64_t) shape;
        sys_ipc_send(g_gpu_ep, &m);
    }
}

static void cur_add(int x0, int y0, int x1, int y1)
{
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > g_desk_w)
        x1 = g_desk_w;
    if (y1 > g_desk_h)
        y1 = g_desk_h;
    if (x0 >= x1 || y0 >= y1)
        return;
    if (g_cur_n < DMG_MAXR) {
        g_cur_r[g_cur_n][0] = x0;
        g_cur_r[g_cur_n][1] = y0;
        g_cur_r[g_cur_n][2] = x1;
        g_cur_r[g_cur_n][3] = y1;
        g_cur_n++;
    } else {
        int *b = g_cur_r[0];

        if (x0 < b[0])
            b[0] = x0;
        if (y0 < b[1])
            b[1] = y0;
        if (x1 > b[2])
            b[2] = x1;
        if (y1 > b[3])
            b[3] = y1;
    }
}

static bool rect_covers(const int *a, int x0, int y0, int x1, int y1)
{
    return a[0] <= x0 && a[1] <= y0 && a[2] >= x1 && a[3] >= y1;
}

static uint64_t pack_rect(int x0, int y0, int x1, int y1)
{
    return (uint64_t) (x0 & 0xffff)
        | ((uint64_t) (y0 & 0xffff) << 16)
        | ((uint64_t) (x1 & 0xffff) << 32)
        | ((uint64_t) (y1 & 0xffff) << 48);
}

/* Pack this frame's drawn rects plus last frame's into the presenter message.
 * Over-damaging is harmless; missing one would leave a stale pixel. */
static void pack_damage(void)
{
    static bool prev_logged;
    bool animating = false;

    for (int i = 0; i < g_nsurf; i++)
        if (g_surf[i]->anim_kind != 0 || g_surf[i]->geom_anim)
            animating = true;
    bool full = !g_logged_in || prev_logged != g_logged_in
        || g_expose_open || g_switcher_open || animating
        || (g_win_active && g_nsurf > 0);

    g_cur_n = 0;
    prev_logged = g_logged_in;
    if (full) {
        cur_add(0, 0, g_desk_w, g_desk_h);
    } else {
        cur_add(0, 0, g_desk_w, MENUBAR_H);
        cur_add(0, g_desk_h - (DOCK_ICON + DOCK_PAD * 2
                              + (DOCK_MAG - DOCK_ICON) + 26), g_desk_w,
                g_desk_h);
        struct panel_rect pl[PANEL_MAX];
        int pn = collect_panels(pl, PANEL_MAX);
        int dock_top = g_desk_h - (DOCK_ICON + DOCK_PAD * 2 + 8);

        for (int i = 0; i < pn; i++) {
            if (pl[i].y <= 0 && pl[i].y + pl[i].h <= MENUBAR_H)
                continue;
            if (pl[i].y >= dock_top)
                continue;
            cur_add(pl[i].x, pl[i].y, pl[i].x + pl[i].w,
                    pl[i].y + pl[i].h);
        }
        for (int i = 0; i < g_nsurf; i++) {
            struct surface *s = g_surf[i];

            if (s->minimized && s->anim_kind != 1)
                continue;
            cur_add(s->x - 12, s->y - TITLE_H - 12, s->x + dest_w(s) + 12,
                    s->y + dest_h(s) + 12);
        }
        for (int i = 0; i < 8; i++) {
            struct close_ghost *g = &g_ghosts[i];

            if (!g->used)
                continue;
            cur_add(g->x - 12, g->y - 12, g->x + g->w + 12,
                    g->y + g->h + 12);
        }
        if (g_about_open || g_prev_about) {
            int ax = (g_desk_w - ABOUT_W) / 2 - 20;
            int ay = (g_desk_h - ABOUT_H) / 2 - 16;

            cur_add(ax, ay, ax + ABOUT_W + 40, ay + ABOUT_H + 44);
        }
    }
    if (g_mouse_ready && (!g_win_active || g_hw_rain)) {
        const struct cursor_bitmap *bm = &cursor_bitmaps[g_cursor_shape];
        int ox = g_ptr_x - bm->hot_x, oy = g_ptr_y - bm->hot_y;

        cur_add(ox, oy, ox + bm->w, oy + bm->h);
    }

    bool merged = true;

    while (merged) {
        merged = false;
        for (int i = 0; i < g_cur_n && !merged; i++) {
            for (int j = i + 1; j < g_cur_n; j++) {
                int *a = g_cur_r[i];
                int *b = g_cur_r[j];

                if (a[0] >= b[2] || b[0] >= a[2]
                    || a[1] >= b[3] || b[1] >= a[3])
                    continue;
                if (b[0] < a[0])
                    a[0] = b[0];
                if (b[1] < a[1])
                    a[1] = b[1];
                if (b[2] > a[2])
                    a[2] = b[2];
                if (b[3] > a[3])
                    a[3] = b[3];
                for (int k = j + 1; k < g_cur_n; k++)
                    for (int c = 0; c < 4; c++)
                        g_cur_r[k - 1][c] = g_cur_r[k][c];
                g_cur_n--;
                merged = true;
                break;
            }
        }
    }
    int n = g_cur_n;

    for (int i = 0; i < g_prev_n; i++) {
        int *p = g_prev_r[i];
        bool covered = false;

        for (int j = 0; j < n && !covered; j++)
            covered = rect_covers(g_cur_r[j], p[0], p[1], p[2], p[3]);
        if (covered)
            continue;
        if (n < DMG_MAXR) {
            g_cur_r[n][0] = p[0];
            g_cur_r[n][1] = p[1];
            g_cur_r[n][2] = p[2];
            g_cur_r[n][3] = p[3];
            n++;
        } else {
            int *b = g_cur_r[0];

            if (p[0] < b[0])
                b[0] = p[0];
            if (p[1] < b[1])
                b[1] = p[1];
            if (p[2] > b[2])
                b[2] = p[2];
            if (p[3] > b[3])
                b[3] = p[3];
        }
    }

    if (n > 5) {
        g_dmg_words[0] = pack_rect(0, 0, g_desk_w, g_desk_h);
        for (int i = 1; i < 5; i++)
            g_dmg_words[i] = 0;
    } else {
        for (int i = 0; i < 5; i++)
            g_dmg_words[i] = i < n
                ? pack_rect(g_cur_r[i][0], g_cur_r[i][1],
                            g_cur_r[i][2], g_cur_r[i][3]) : 0;
    }

    /* Next frame compares against this frame's drawn set. */
    g_prev_n = g_cur_n;
    g_prev_about = g_about_open;
    for (int i = 0; i < g_cur_n; i++)
        for (int k = 0; k < 4; k++)
            g_prev_r[i][k] = g_cur_r[i][k];
}

static void spawn_close_ghost(struct surface *s)
{
    if (s == NULL || s->xdg_toplevel == NULL || !s->has || s->px == NULL
        || s->w <= 0 || s->h <= 0 || s->minimized)
        return;
    int slot = -1;

    for (int i = 0; i < 8; i++)
        if (!g_ghosts[i].used) {
            slot = i;
            break;
        }
    if (slot < 0) {
        uint32_t oldest = 0xffffffffu;

        for (int i = 0; i < 8; i++)
            if (g_ghosts[i].start < oldest) {
                oldest = g_ghosts[i].start;
                slot = i;
            }
        if (slot >= 0)
            free(g_ghosts[slot].px);
    }
    if (slot < 0)
        return;
    size_t bytes = (size_t) s->w * s->h * 4;
    uint32_t *copy = malloc(bytes);

    if (copy == NULL)
        return;
    memcpy(copy, s->px, bytes);
    struct close_ghost *g = &g_ghosts[slot];

    memset(g, 0, sizeof(*g));
    g->px = copy;
    g->sw = s->w;
    g->sh = s->h;
    g->x = s->x;
    g->y = s->y - TITLE_H;
    g->w = dest_w(s);
    g->h = TITLE_H + dest_h(s);
    g->bar = (s == g_focus) ? 0x3B3B3D : 0x2A2A2C;
    g->start = now_ms();
    g->used = true;
}

static void draw_close_ghosts(uint32_t * desk, int rw)
{
    for (int gi = 0; gi < 8; gi++) {
        struct close_ghost *g = &g_ghosts[gi];

        if (!g->used || g->px == NULL)
            continue;
        float p = g->p;

        if (p < 0.0f)
            p = 0.0f;
        if (p > 1.0f)
            p = 1.0f;
        float e = p * p * (3.0f - 2.0f * p);
        float sc = 1.0f - 0.05f * e;
        int tw = (int) (g->w * sc), th = (int) (g->h * sc);
        int tx = g->x + (g->w - tw) / 2, ty = g->y + (g->h - th) / 2;
        int opacity = (int) (255.0f * (1.0f - e));

        if (tw < 8)
            tw = 8;
        if (th < 8)
            th = 8;
        int tbh = (int) ((long) TITLE_H * th / g->h);

        if (tbh < 3)
            tbh = 3;
        if (tbh > th)
            tbh = th;
        if (opacity > 0) {
            chrome_round_rect(desk, rw, tx, ty, tw, tbh,
                              tbh > 8 ? 4 : tbh / 2,
                              ((uint32_t) opacity << 24) | g->bar);
            int cy = ty + tbh, ch = th - tbh;

            if (ch > 0)
                for (int dy = 0; dy < ch; dy++) {
                    int sy = (int) ((uint64_t) dy * g->sh / ch);

                    for (int dx = 0; dx < tw; dx++) {
                        int sx = (int) ((uint64_t) dx * g->sw / tw);
                        uint32_t v = g->px[(size_t) sy * g->sw + sx];
                        uint32_t sa = (v >> 24) * (uint32_t) opacity / 255;

                        if (sa == 0)
                            continue;
                        uint32_t r = ((v >> 16) & 0xff)
                            * (uint32_t) opacity / 255;
                        uint32_t gg = ((v >> 8) & 0xff)
                            * (uint32_t) opacity / 255;
                        uint32_t b = (v & 0xff) * (uint32_t) opacity / 255;

                        put_premul_argb(desk, rw, tx + dx, cy + dy,
                                        (sa << 24) | (r << 16)
                                        | (gg << 8) | b);
                    }
                }
        }
    }
}

static void draw_expose(uint32_t * desk, int rw)
{
    chrome_fill_alpha(desk, rw, 0, 0, g_desk_w, g_desk_h, 0x99000000);
    struct expose_tile tiles[EXPOSE_MAX];
    int n = expose_layout(tiles, EXPOSE_MAX);

    for (int i = 0; i < n; i++) {
        struct surface *s = tiles[i].s;
        int x = tiles[i].x, y = tiles[i].y;
        int w = tiles[i].w, h = tiles[i].h;

        if (i == g_expose_hover)
            chrome_round_rect(desk, rw, x - 6, y - 6, w + 12, h + 12, 12,
                              0x66FFFFFF);
        int tbh = TITLE_H;

        if (tbh > h / 3)
            tbh = h / 3;
        if (tbh < 3)
            tbh = 3;
        bool active = (s == g_focus);

        chrome_round_rect(desk, rw, x, y, w, tbh, 6,
                          active ? 0xFF3B3B3D : 0xFF2A2A2C);
        if (tbh >= 14 && w >= 72) {
            int r = tbh >= 20 ? 5 : 3;
            int ly = y + tbh / 2;
            uint32_t lc = active ? 0 : 0xFF75757C;

            chrome_circle(desk, rw, x + 16, ly, r,
                          active ? 0xFFFF5F57 : lc);
            chrome_circle(desk, rw, x + 36, ly, r,
                          active ? 0xFFFEBC2E : lc);
            chrome_circle(desk, rw, x + 56, ly, r,
                          active ? 0xFF28C840 : lc);
        }
        const char *tile_title = s->title[0] ? s->title
            : (s->app_id[0] ? s->app_id : NULL);

        if (tile_title != NULL && g_ft_ok && tbh >= 14) {
            int tx = x + 72;

            if (tx + 24 < x + w) {
                int th = tbh - 12;

                if (th < 10)
                    th = 10;
                chrome_text(desk, rw, tx, y + (tbh - th) / 2 - 1, th,
                            tile_title, active ? 0xFFEDEDED : 0xFFC9C9CF,
                            x + w - 8 - tx);
            }
        }
        int cy = y + tbh, ch = h - tbh;

        if (s->has && s->px != NULL && s->w > 0 && s->h > 0 && ch > 0)
            for (int dy = 0; dy < ch; dy++) {
                int sy = (int) ((uint64_t) dy * s->h / ch);

                for (int dx = 0; dx < w; dx++) {
                    int sx = (int) ((uint64_t) dx * s->w / w);
                    uint32_t v = s->px[(size_t) sy * s->w + sx];

                    if (v >> 24)
                        put_premul_argb(desk, rw, x + dx, cy + dy, v);
                }
            }
        const char *label = s->title[0] ? s->title
            : (s->app_id[0] ? s->app_id : "Window");
        int lw = 0;

        for (const char *q = label; *q; q++)
            lw += 7;
        if (lw > w)
            lw = w;
        chrome_text_alpha(desk, rw, x + (w - lw) / 2, y + h + 6, 13, label,
                          0xFFFFFFFF, w + 40, 255);
    }
}

static void draw_window_anim(uint32_t * desk, int rw, struct surface *s)
{
    int ww = dest_w(s), wh = TITLE_H + dest_h(s);
    int wx = s->x, wy = s->y - TITLE_H;

    if (ww <= 0 || wh <= 0)
        return;
    float p = s->anim_p;

    if (p < 0.0f)
        p = 0.0f;
    if (p > 1.0f)
        p = 1.0f;
    float e = p * p * (3.0f - 2.0f * p);
    int tx, ty, tw, th, opacity = 255;

    if (s->anim_kind == 1 || s->anim_kind == 2) {
        int dx = (g_desk_w - DOCK_ICON) / 2;
        int dy = g_desk_h - DOCK_PAD - DOCK_ICON;
        int dw = DOCK_ICON, dh = DOCK_ICON;
        const char *id = s->app_id[0] ? s->app_id
            : (s->title[0] ? s->title : "app");

        dock_icon_rect(id, &dx, &dy, &dw, &dh);
        if (s->anim_kind == 1) {
            tx = wx + (int) ((dx - wx) * e);
            ty = wy + (int) ((dy - wy) * e);
            tw = ww + (int) ((dw - ww) * e);
            th = wh + (int) ((dh - wh) * e);
            if (p > 0.75f)
                opacity = (int) (255.0f
                                 * (1.0f - (p - 0.75f) / 0.25f * 0.35f));
        } else {
            tx = dx + (int) ((wx - dx) * e);
            ty = dy + (int) ((wy - dy) * e);
            tw = dw + (int) ((ww - dw) * e);
            th = dh + (int) ((wh - dh) * e);
        }
    } else {
        float sc = 0.90f + 0.10f * e;

        tw = (int) (ww * sc);
        th = (int) (wh * sc);
        tx = wx + (ww - tw) / 2;
        ty = wy + (wh - th) / 2;
        opacity = (int) (90.0f + 165.0f * e);
    }
    if (tw < 8) {
        tw = 8;
        tx = wx;
    }
    if (th < 8) {
        th = 8;
        ty = wy;
    }
    int tbh = (int) ((long) TITLE_H * th / wh);

    if (tbh < 3)
        tbh = 3;
    if (tbh > th)
        tbh = th;
    uint32_t bar = (s == g_focus) ? 0x3B3B3D : 0x2A2A2C;

    int bar_opacity = (s->anim_kind == 3) ? 255 : opacity;

    chrome_round_rect(desk, rw, tx, ty, tw, tbh, tbh > 8 ? 4 : tbh / 2,
                      ((uint32_t) bar_opacity << 24) | bar);
    bool active = (s == g_focus);
    float fsx = (ww > 0) ? (float) tw / (float) ww : 1.0f;
    float fsy = (wh > 0) ? (float) th / (float) wh : 1.0f;

    if (tbh >= 10) {
        int ly = ty + (int) ((float) (TITLE_H / 2) * fsy);
        int r = (int) (6.0f * fsx + 0.5f);

        if (r < 2)
            r = 2;
        uint32_t la = (uint32_t) bar_opacity << 24;
        uint32_t lc = active ? 0 : 0xFF75757C;

        chrome_circle(desk, rw, tx + (int) (16.0f * fsx), ly, r,
                      la | (active ? 0xFF5F57u : (lc & 0xFFFFFFu)));
        chrome_circle(desk, rw, tx + (int) (36.0f * fsx), ly, r,
                      la | (active ? 0xFEBC2Eu : (lc & 0xFFFFFFu)));
        chrome_circle(desk, rw, tx + (int) (56.0f * fsx), ly, r,
                      la | (active ? 0x28C840u : (lc & 0xFFFFFFu)));
        if (s->title[0] && g_ft_ok && tw > 96) {
            int th_px = (int) (14.0f * fsx + 0.5f);

            if (th_px < 10)
                th_px = 10;
            int text_y = ty + (tbh - th_px) / 2 - 1;

            if (text_y < ty + 1)
                text_y = ty + 1;
            chrome_text_alpha(desk, rw, tx + (int) (72.0f * fsx), text_y,
                              th_px, s->title,
                              active ? 0xFFEDEDED : 0xFFC9C9CF,
                              tw - (int) (80.0f * fsx),
                              (uint32_t) bar_opacity);
        }
    }
    int cy = ty + tbh, ch = th - tbh;

    if (s->has && s->px != NULL && s->w > 0 && s->h > 0 && ch > 0)
        for (int dy = 0; dy < ch; dy++) {
            int sy = (int) ((uint64_t) dy * s->h / ch);

            for (int dx = 0; dx < tw; dx++) {
                int sx = (int) ((uint64_t) dx * s->w / tw);
                uint32_t v = s->px[(size_t) sy * s->w + sx];
                uint32_t sa = (v >> 24) * (uint32_t) opacity / 255;

                if (sa == 0)
                    continue;
                uint32_t r = ((v >> 16) & 0xff) * (uint32_t) opacity / 255;
                uint32_t g = ((v >> 8) & 0xff) * (uint32_t) opacity / 255;
                uint32_t b = (v & 0xff) * (uint32_t) opacity / 255;

                put_premul_argb(desk, rw, tx + dx, cy + dy,
                                (sa << 24) | (r << 16) | (g << 8) | b);
            }
        }
}

static bool fade_step(struct menu_fade * f, bool target)
{
    float tgt = target ? 1.0f : 0.0f;

    if (f->a == tgt)
        return false;
    if (f->a < tgt) {
        f->a += 0.15f;
        if (f->a > tgt)
            f->a = tgt;
    } else {
        f->a -= 0.15f;
        if (f->a < tgt)
            f->a = tgt;
    }
    return true;
}

static bool anim_tick(uint32_t now)
{
    bool active = false;

    if (!g_logged_in) {
        static uint32_t last_blink;

        if (now - last_blink >= 530) {
            last_blink = now;
            g_login_cursor_on = !g_login_cursor_on;
            active = true;
        }
    }
    for (int i = 0; i < DOCK_MAX_APPS; i++) {
        float target = (i == g_dock_hover) ? 1.0f : 0.0f;
        float cur = g_dock_mag[i];
        float d = target - cur;

        if (d > 0.001f || d < -0.001f) {
            cur += d * 0.35f;
            if (d < 0.02f && d > -0.02f)
                cur = target;
            g_dock_mag[i] = cur;
            active = true;
        } else {
            g_dock_mag[i] = target;
        }
    }
    for (int k = 0; k < g_bounce_n; k++)
        if (now - g_bounce_t[k] < 600)
            active = true;
    for (int i = 0; i < g_nsurf; i++) {
        struct surface *s = g_surf[i];

        if (s->anim_kind != 0) {
            active = true;
            uint32_t dur = (s->anim_kind == 3) ? 160 : 240;
            uint32_t el = now - s->anim_start;

            if (el >= dur) {
                s->anim_p = 1.0f;
                s->anim_kind = 0;
            } else {
                s->anim_p = (float) el / (float) dur;
            }
        }
        if (s->geom_anim) {
            active = true;
            uint32_t dur = 220;
            uint32_t el = now - s->geom_start;
            float p = el >= dur ? 1.0f : (float) el / (float) dur;
            float e = p * p * (3.0f - 2.0f * p);

            if (el >= dur) {
                s->x = s->gx1;
                s->y = s->gy1;
                s->vp_dw = s->gvp1_w;
                s->vp_dh = s->gvp1_h;
                if (s->vp_dw == s->w && s->vp_dh == s->h) {
                    s->vp_dw = 0;
                    s->vp_dh = 0;
                }
                s->geom_anim = false;
                s->geom_p = 1.0f;
            } else {
                s->x = s->gx0 + (int) ((s->gx1 - s->gx0) * e);
                s->y = s->gy0 + (int) ((s->gy1 - s->gy0) * e);
                s->vp_dw = s->gw0 + (int) ((s->gw1 - s->gw0) * e);
                s->vp_dh = s->gh0 + (int) ((s->gh1 - s->gh0) * e);
                s->geom_p = p;
            }
        }
    }
    for (int i = 0; i < 8; i++) {
        struct close_ghost *g = &g_ghosts[i];

        if (!g->used)
            continue;
        active = true;
        uint32_t el = now - g->start;
        uint32_t dur = 180;

        g->p = el >= dur ? 1.0f : (float) el / (float) dur;
        if (el >= dur) {
            if (g->px != NULL)
                free(g->px);
            g->px = NULL;
            g->used = false;
        }
    }
    struct surface *f = menu_focus_surface();
    bool app_target = (f != NULL && g_open_menu >= 0
                       && g_open_menu < f->menu_count);

    if (fade_step(&g_apple_fade, g_menu_open))
        active = true;
    if (fade_step(&g_app_fade, app_target))
        active = true;
    return active;
}

static void render(void)
{
    int rw = g_desk_w;
    uint32_t *desk;

    if (g_win_active) {
        desk = g_win[g_win_back];
        rw = g_win_pitch / 4;
    } else {
        desk = g_desk[g_desk_show];
    }
    if (desk == NULL)
        return;

    /* Before login use the precomputed frosted wallpaper; after login use the
     * sharp wallpaper, or stay transparent so the GPU rain shows through. */
    const uint32_t *wp = g_wallpaper;

    if (!g_logged_in && g_wallpaper_blur != NULL)
        wp = g_wallpaper_blur;
    bool show_wp = wp != NULL && (!g_hw_rain || !g_logged_in);

    if (show_wp) {
        for (int y = 0; y < g_desk_h; y++) {
            memcpy(desk + (size_t) y * rw,
                   wp + (size_t) y * g_desk_w,
                   (size_t) g_desk_w * 4);
            if (rw > g_desk_w)
                memset(desk + (size_t) y * rw + g_desk_w, 0,
                       (size_t) (rw - g_desk_w) * 4);
        }
    } else {
        for (size_t i = 0; i < (size_t) rw * g_desk_h; i++)
            desk[i] = 0x00000000;
    }

    if (!g_logged_in) {
        draw_login(desk, rw);
        publish_panels(NULL, 0);
        if (!g_win_active || g_hw_rain)
            draw_cursor(desk, rw);
        pack_damage();
        if (g_win_active) {
            present_win(g_win_back);
            g_win_back ^= 1;
        } else if (g_desk_fd[g_desk_show] >= 0) {
            sys_display_present(g_desk_fd[g_desk_show], 0, 0, g_desk_w,
                                g_desk_h);
            g_desk_show ^= 1;
        }
        return;
    }

    if (g_expose_open) {
        draw_expose(desk, rw);
    } else {
        for (int i = 0; i < g_nsurf; i++) {
            struct surface *s = g_surf[i];

            /* A minimized window is hidden; the Dock represents it. */
            if (s->minimized && s->anim_kind != 1)
                continue;
            if (s->anim_kind != 0) {
                draw_window_anim(desk, rw, s);
                continue;
            }
            draw_chrome(desk, rw, s);
            draw_surface(desk, rw, s, s->x, s->y);
            window_round_mask(desk, rw, s);
            draw_window_shadow(desk, rw, s);
        }
        draw_close_ghosts(desk, rw);
    }
    struct panel_rect panels[PANEL_MAX];
    int np = collect_panels(panels, PANEL_MAX);

    blur_panels(desk, rw, panels, np);
    update_cursor_shape();
    draw_dock(desk, rw);
    draw_menubar(desk, rw);
    draw_switcher(desk, rw);
    draw_about(desk, rw);
    publish_panels(panels, np);
    if (!g_win_active || g_hw_rain)
        draw_cursor(desk, rw);
    pack_damage();
    if (g_win_active) {
        present_win(g_win_back);
        g_win_back ^= 1;
    } else if (g_desk_fd[g_desk_show] >= 0) {
        sys_display_present(g_desk_fd[g_desk_show], 0, 0, g_desk_w, g_desk_h);
        g_desk_show ^= 1;
    }
}

static void query_display_size(void)
{
    bootinfo_t bi;

    if (sys_bootinfo(&bi) == 0 && bi.fb_width >= 64 && bi.fb_height >= 64) {
        g_desk_w = (int) bi.fb_width;
        g_desk_h = (int) bi.fb_height;
    }
    int64_t ep = sys_service_endpoint(9);

    for (int attempt = 0; attempt < 10; attempt++) {
        if (ep <= 0)
            ep = sys_service_endpoint(9);
        if (ep <= 0)
            break;

        int64_t rep = sys_ep_create();

        if (rep < 0)
            break;
        int64_t rep_send = sys_handle_dup(rep);

        if (rep_send < 0) {
            sys_handle_close(rep);
            break;
        }
        sys_ipc_msg_t m;

        memset(&m, 0, sizeof(m));
        m.tag = GPU_INFO;
        m.xfer[0] = (uint64_t) rep_send;
        m.xfer_count = 1;
        if (sys_ipc_send(ep, &m) == 0) {
            sys_ipc_msg_t r;

            if (sys_ipc_recv_timeout(rep, &r, 500) == 0
                && (int64_t) r.words[0] == 0) {
                uint32_t w = (uint32_t) r.words[1];
                uint32_t h = (uint32_t) r.words[2];

                if (w >= 64 && h >= 64) {
                    g_desk_w = (int) w;
                    g_desk_h = (int) h;
                    g_hw_rain = ((uint32_t) r.words[3] & 1u) != 0;
                    if (g_hw_rain)
                        g_mouse_ready = true;
                    comp_log("compositor: desk %ux%u%s\n", w, h,
                             g_hw_rain ? " hw-rain" : "");
                    sys_handle_close(rep);
                    return;
                }
            }
        }
        sys_handle_close(rep);
        struct timespec d = { 0, 100 * 1000 * 1000 };
        nanosleep(&d, NULL);
    }
    comp_log("compositor: desk query failed, fallback %dx%d\n", g_desk_w,
             g_desk_h);
}

static void compositor_handle_notify(const sys_ipc_msg_t * km)
{
    if (km->tag == TTY_KEY) {
        if (!g_logged_in)
            login_key((uint8_t) km->words[0]);
        else
            kb_send_key((uint8_t) km->words[0]);
    } else if (km->tag == TTY_MOUSE) {
        g_mouse_ready = true;
        pointer_move((int32_t) (int64_t) km->words[0],
                     (int32_t) (int64_t) km->words[1],
                     (uint32_t) km->words[2]);
        int32_t wheel = (int32_t) (int64_t) km->words[3];

        if (wheel != 0)
            pointer_scroll(wheel);
    } else if (km->tag == TTY_GUI_KEY && g_logged_in) {
        handle_gui_key((uint32_t) km->words[0],
                       (uint32_t) km->words[1],
                       (uint32_t) km->words[2]);
    }
}

static void setup_session_env(void)
{
    const char *home = access("/data/root", F_OK) == 0
        ? "/data/root" : "/root";
    char path[256];

    setenv("HOME", home, 1);
    snprintf(path, sizeof(path), "%s/.config", home);
    setenv("XDG_CONFIG_HOME", path, 1);
    snprintf(path, sizeof(path), "%s/.local/share", home);
    setenv("XDG_DATA_HOME", path, 1);
    snprintf(path, sizeof(path), "%s/.local/state", home);
    setenv("XDG_STATE_HOME", path, 1);
    snprintf(path, sizeof(path), "%s/.cache", home);
    setenv("XDG_CACHE_HOME", path, 1);
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    snprintf(path, sizeof(path), "%s/.local/state/bash/history", home);
    setenv("HISTFILE", path, 0);

    const char *xdg = getenv("XDG_STATE_HOME");
    char lpath[256];
    FILE *lf;

    if (xdg == NULL || xdg[0] == '\0')
        xdg = "/data/root/.local/state";
    snprintf(lpath, sizeof(lpath), "%s/compositor/language", xdg);
    lf = fopen(lpath, "r");
    if (lf != NULL) {
        char b[16];

        if (fgets(b, sizeof(b), lf) != NULL)
            g_zh = strncmp(b, "zh", 2) == 0;
        fclose(lf);
    }
    setenv("HANOS_LANG", g_zh ? "zh" : "en", 1);
    setenv("LANG", g_zh ? "zh_CN.UTF-8" : "en_US.UTF-8", 1);
}

int main(int argc, char **argv)
{
    setup_session_env();
    struct wl_display *wd = wl_display_create();

    if (wd == NULL) {
        comp_log("compositor: create FAIL\n");
        return 1;
    }
    wl_display_init_shm(wd);
    if (!wl_global_create(wd, &wl_compositor_interface, 4, NULL, bind_compositor)
        || !wl_global_create(wd, &wl_output_interface, 4, NULL, bind_output)
        || !wl_global_create(wd, &wl_seat_interface, 7, NULL, bind_seat)
        || !wl_global_create(wd, &xdg_wm_base_interface, 1, NULL,
                             bind_xdg_wm_base)
        || !wl_global_create(wd, &zxdg_decoration_manager_v1_interface, 1, NULL,
                             bind_decoration)
        || !wl_global_create(wd, &wp_viewporter_interface, 1, NULL,
                             bind_viewporter)
        || !wl_global_create(wd, &wl_subcompositor_interface, 1, NULL,
                             bind_subcompositor)
        || !wl_global_create(wd, &hanos_appmenu_v1_interface, 1, NULL,
                             bind_appmenu)) {
        comp_log("compositor: global FAIL\n");
        return 1;
    }

    query_display_size();
    setup_gpu_window();
    gpu_backdrop_set(false);
    chrome_init();
    wallpaper_load();
    icon_get("terminal");
    icon_get("minesweeper");
    avatar_icon_get();
    g_ptr_x = g_desk_w / 2;
    g_ptr_y = g_desk_h / 2;
    gpu_cursor_pos(g_ptr_x, g_ptr_y);

    /* Two buffers: the compositor draws into one while the console's
     * display_commit reads the last presented (fully drawn) one, so it never
     * sees a half-drawn window. */
    for (int i = 0; i < 2; i++) {
        g_desk_fd[i] = memfd_create("desk", 0);
        if (g_desk_fd[i] >= 0
            && ftruncate(g_desk_fd[i], (size_t) g_desk_w * g_desk_h * 4) == 0)
            g_desk[i] = mmap(0, (size_t) g_desk_w * g_desk_h * 4,
                             PROT_READ | PROT_WRITE, MAP_SHARED, g_desk_fd[i],
                             0);
        if (g_desk[i] == MAP_FAILED)
            g_desk[i] = NULL;
    }
    g_dirty = false;

    unlink("/tmp/wl0");
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa;

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, "/tmp/wl0");
    if (sfd < 0 || bind(sfd, (struct sockaddr *) &sa, sizeof(sa)) != 0
        || listen(sfd, 128) != 0) {
        comp_log("compositor: bind FAIL\n");
        return 1;
    }
    fcntl(sfd, F_SETFD, FD_CLOEXEC);
    if (wl_display_add_socket_fd(wd, sfd) != 0) {
        comp_log("compositor: add_socket FAIL\n");
        return 1;
    }
    comp_log("compositor: ready\n");
    fflush(stdout);
    subscribe_keys();
    if (argc >= 2) {
        int rf = atoi(argv[1]);

        if (rf >= 0) {
            ssize_t wr = write(rf, "R", 1);

            (void) wr;
            close(rf);
        }
    }
    g_desktop_up = true;
    g_dirty = true;
    for (;;) {
        uint32_t now = now_ms();

        if (g_notify_ep >= 0) {
            sys_ipc_msg_t km;

            while (sys_ipc_recv_timeout(g_notify_ep, &km, 0) == 0)
                compositor_handle_notify(&km);
        }
        /* Repaint at least once a second when idle. A late or dropped present
         * otherwise leaves the last frame on screen, for example an app menu
         * after its client has already gone. */
        {
            static uint32_t idle_paint;

            if (!g_win_active && !g_dirty && g_desktop_up
                && now - idle_paint >= 1000) {
                idle_paint = now;
                g_dirty = true;
            }
        }
        {
            static uint32_t last_anim;

            if (now - last_anim >= 16) {
                last_anim = now;
                if (anim_tick(now))
                    g_dirty = true;
            }
        }
        if (g_dirty) {
            g_dirty = false;
            render();
        }
        /* Answer frame callbacks about once per display frame so clients pace
         * their repaint to the compositor. */
        {
            static uint32_t last_frame;

            if (now - last_frame >= 16) {
                last_frame = now;
                fire_frames(now);
            }
        }
        wl_display_flush_clients(wd);
        /* Drain pending client requests without blocking, then block on the
         * input endpoint for one display frame. Input wakes at once; client
         * commits arriving during the wait are served on the next frame. */
        wl_event_loop_dispatch(wl_display_get_event_loop(wd), 0);
        if (g_notify_ep >= 0) {
            sys_ipc_msg_t km;

            if (sys_ipc_recv_timeout(g_notify_ep, &km, 16) == 0)
                compositor_handle_notify(&km);
        }
        wl_event_loop_dispatch(wl_display_get_event_loop(wd), 0);
    }
    return 0;
}
