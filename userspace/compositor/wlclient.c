/**
 * @file wlclient.c
 * @brief Wayland test client that maps a colored moving window.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/mman.h>
#include <poll.h>
#include <time.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "hanos-appmenu-client-protocol.h"

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_output *output;
static struct xdg_wm_base *wm_base;
static struct hanos_appmenu_v1 *appmenu;
static struct wl_surface *surf;
static struct xdg_surface *xdg_surf;
static struct xdg_toplevel *xdg_top;
static struct wl_buffer *buf;
static uint32_t *px;
static int W, H;
static const char *role = "X";
static const char *app_id = "wltest";
static uint32_t fill_c, edge_c;
static volatile int configured;
static volatile int frame_done;
static volatile int closed;

/* wl_output: read the geometry/mode so the client learns the display the way a
 * standard client does. The test only needs the events to arrive. */
static void out_geom(void *d, struct wl_output *o, int32_t x, int32_t y,
                     int32_t pw, int32_t ph, int32_t sub, const char *make,
                     const char *model, int32_t tr)
{
    (void) d; (void) o; (void) x; (void) y; (void) pw; (void) ph; (void) sub;
    (void) make; (void) model; (void) tr;
}

static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w,
                     int32_t h, int32_t refresh)
{
    (void) d; (void) o; (void) flags; (void) w; (void) h; (void) refresh;
}

static void out_done(void *d, struct wl_output *o)
{
    (void) d; (void) o;
}

static void out_scale(void *d, struct wl_output *o, int32_t f)
{
    (void) d; (void) o; (void) f;
}

static void out_name(void *d, struct wl_output *o, const char *n)
{
    (void) d; (void) o; (void) n;
}

static void out_desc(void *d, struct wl_output *o, const char *s)
{
    (void) d; (void) o; (void) s;
}

static const struct wl_output_listener outl = {
    out_geom, out_mode, out_done, out_scale, out_name, out_desc
};

static void xdgs_configure(void *d, struct xdg_surface *s, uint32_t serial)
{
    (void) d;
    xdg_surface_ack_configure(s, serial);
    configured = 1;
}

static const struct xdg_surface_listener xdgs_listener = { xdgs_configure };

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h,
                          struct wl_array *states)
{
    (void) d; (void) t; (void) w; (void) h; (void) states;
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

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial)
{
    (void) d;
    xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void frame_done_cb(void *d, struct wl_callback *cb, uint32_t t)
{
    (void) d; (void) t;
    frame_done = 1;
    wl_callback_destroy(cb);
}

static const struct wl_callback_listener frame_listener = { frame_done_cb };

static void kb_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd,
                      uint32_t size)
{
    (void) d; (void) k; (void) fmt; (void) size;
    if (fd >= 0)
        close(fd);
}

static void kb_enter(void *d, struct wl_keyboard *k, uint32_t s,
                     struct wl_surface *sf, struct wl_array *keys)
{
    (void) d; (void) k; (void) s; (void) sf; (void) keys;
    printf("wlc: %s keyboard enter\n", role);
    fflush(stdout);
}

static void kb_leave(void *d, struct wl_keyboard *k, uint32_t s,
                     struct wl_surface *sf)
{
    (void) d; (void) k; (void) s; (void) sf;
    printf("wlc: %s keyboard leave\n", role);
    fflush(stdout);
}

static void kb_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t,
                   uint32_t key, uint32_t st)
{
    (void) d; (void) k; (void) s; (void) t;
    printf("wlc: %s key code=%u state=%u\n", role, key, st);
    fflush(stdout);
}

static void kb_mod(void *d, struct wl_keyboard *k, uint32_t s, uint32_t a,
                   uint32_t b, uint32_t c, uint32_t g)
{
    (void) d; (void) k; (void) s; (void) a; (void) b; (void) c; (void) g;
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
    printf("wlc: %s menu activated %u\n", role, id);
    fflush(stdout);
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
    else if (!strcmp(iface, wl_output_interface.name))
        output = wl_registry_bind(r, name, &wl_output_interface, 4);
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

/* Set when this client still owns the single shm buffer. The compositor copies
 * it into its own snapshot on commit and then releases it; repainting before
 * the release tears the copy the compositor is making. */
static volatile int buf_busy;

static void buf_rel(void *d, struct wl_buffer *b)
{
    (void) d; (void) b;
    buf_busy = 0;
}

static const struct wl_buffer_listener bl = { buf_rel };


static void paint(int frame)
{
    int band = frame % (W - 8);

    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int moving = (x >= band && x < band + 8 && y > 8 && y < H - 8);

            px[y * W + x] = moving ? 0xFFFFFFFF : fill_c;
        }
    }
    (void) edge_c;
}

int main(int argc, char **argv)
{
    if (argc >= 2)
        role = argv[1];
    int frames = (argc >= 3) ? atoi(argv[2]) : 200;
    int rfd = (argc >= 4) ? atoi(argv[3]) : -1;

    if (argc >= 5)
        app_id = argv[4];
#define READY(ch) do { if (rfd >= 0) { ssize_t _w = write(rfd, (ch), 1); (void)_w; close(rfd); rfd = -1; } } while (0)

    if (role[0] == 'A') {
        fill_c = 0xFF5070C0;
        edge_c = 0xFFE03030;
        W = 160;
        H = 120;
    } else {
        fill_c = 0xFF3FA03F;
        edge_c = 0xFF30E0E0;
        W = 180;
        H = 140;
    }

    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    for (int i = 0; i < 600 && dpy == NULL; i++) {
        dpy = wl_display_connect("/tmp/wl0");
        if (dpy == NULL)
            usleep(50 * 1000);
    }
    if (dpy == NULL) {
        printf("wlc: %s connect FAIL\n", role);
        READY("E");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);

    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(dpy);
    if (comp == NULL || shm == NULL || seat == NULL) {
        printf("wlc: %s globals FAIL\n", role);
        READY("E");
        return 1;
    }
    if (wm_base == NULL) {
        printf("wlc: %s no xdg_wm_base\n", role);
        READY("E");
        return 1;
    }
    wl_seat_add_listener(seat, &sl, NULL);
    xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
    if (output != NULL)
        wl_output_add_listener(output, &outl, NULL);
    wl_display_roundtrip(dpy);

    int stride = W * 4, size = stride * H;
    int fd = memfd_create("wlc", 0);

    if (fd < 0 || ftruncate(fd, size) != 0) {
        printf("wlc: %s memfd FAIL\n", role);
        READY("E");
        return 1;
    }
    px = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        printf("wlc: %s mmap FAIL\n", role);
        READY("E");
        return 1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);

    buf = wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                    WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(buf, &bl, NULL);
    surf = wl_compositor_create_surface(comp);
    xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, surf);
    xdg_surface_add_listener(xdg_surf, &xdgs_listener, NULL);
    xdg_top = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(xdg_top, &top_listener, NULL);
    xdg_toplevel_set_title(xdg_top, role);
    xdg_toplevel_set_app_id(xdg_top, app_id);
    if (appmenu != NULL) {
        struct hanos_menu_v1 *menu = hanos_appmenu_v1_get_menu(appmenu, surf);

        hanos_menu_v1_add_listener(menu, &menu_listener, NULL);
        const char *mt = "Editor";

        if (strcmp(app_id, "files") == 0)
            mt = "Files";
        else if (strcmp(app_id, "browser") == 0)
            mt = "Browser";
        else if (strcmp(app_id, "terminal") == 0)
            mt = "Terminal";
        else if (strcmp(app_id, "editor") == 0)
            mt = "Editor";
        else if (role[0] == 'A')
            mt = "Files";
        hanos_menu_v1_set_title(menu, mt);
        hanos_menu_v1_add_menu(menu, "File");
        hanos_menu_v1_add_item(menu, 10, "New Window");
        hanos_menu_v1_add_item(menu, 11, "Close");
        hanos_menu_v1_add_menu(menu, "Edit");
        hanos_menu_v1_add_item(menu, 20, "Copy");
        hanos_menu_v1_add_item(menu, 21, "Paste");
        hanos_menu_v1_commit(menu);
    }
    /* Initial commit without a buffer asks the compositor to configure. */
    wl_surface_commit(surf);
    wl_display_flush(dpy);
    for (int w = 0; w < 600 && !configured; w++) {
        struct pollfd pfd = {.fd = wl_display_get_fd(dpy), .events = POLLIN };

        if (poll(&pfd, 1, 50) > 0)
            wl_display_dispatch(dpy);
    }
    if (!configured) {
        printf("wlc: %s configure FAIL\n", role);
        READY("E");
        return 1;
    }
    READY("R");
    printf("wlc: %s ready %dx%d frames=%d\n", role, W, H, frames);
    fflush(stdout);

    /* Keep drawing until the frame budget is spent AND a wall-clock floor has
     * passed, so the harness always drives the pointer while this client is
     * alive no matter how fast the frames run. */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int f = 0;
    for (;;) {
        if (closed) {
            wl_display_flush(dpy);
            printf("wlc: %s closed\n", role);
            fflush(stdout);
            return 0;
        }
        if (f >= frames) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long elapsed = (now.tv_sec - t0.tv_sec) * 1000
                + (now.tv_nsec - t0.tv_nsec) / 1000000;
            if (elapsed >= 10000)
                break;
        }
        /* Pace each frame to the compositor: ask for a frame callback, draw,
         * commit, then wait for that callback and for the buffer release before
         * touching the buffer again. The compositor answers the callback at its
         * next composite. */
        frame_done = 0;
        struct wl_callback *fcb = wl_surface_frame(surf);

        wl_callback_add_listener(fcb, &frame_listener, NULL);
        paint(f);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, W, H);
        buf_busy = 1;
        wl_surface_commit(surf);
        wl_display_flush(dpy);

        for (int guard = 0; (!frame_done || buf_busy) && guard < 400
             && !closed; guard++) {
            struct pollfd pfd = {.fd = wl_display_get_fd(dpy),
                .events = POLLIN };

            if (poll(&pfd, 1, 25) > 0 && wl_display_dispatch(dpy) < 0) {
                printf("wlc: %s dispatch FAIL\n", role);
                return 1;
            }
        }
        if (closed) {
            printf("wlc: %s closed\n", role);
            fflush(stdout);
            return 0;
        }
        if ((f % 25) == 0 && f < frames) {
            printf("wlc: %s frame %d\n", role, f);
            fflush(stdout);
        }
        f++;
    }
    printf("wlc: %s done frames=%d\n", role, frames);
    fflush(stdout);
    return 0;
}
