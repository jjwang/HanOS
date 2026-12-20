/* wlstd: standard xdg-shell client sample. It speaks only wl_shm,
 * xdg_wm_base, xdg_surface and xdg_toplevel, ignores hanos_appmenu, accepts
 * configure sizes and opens a context popup through xdg_positioner. */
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

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct wl_surface *surf;
static struct xdg_surface *xdg_surf;
static struct xdg_toplevel *xdg_top;
static struct wl_buffer *buf;
static struct wl_shm_pool *pool;
static uint32_t *px;
static int fd = -1;
static int W = 140, H = 110;
static volatile int configured;
static volatile int closed;
static volatile int frame_done;
static volatile int buf_busy;
static volatile int pending_w, pending_h;
static struct wl_surface *pop_surf;
static struct xdg_surface *pop_xdg;
static struct xdg_popup *popup;
static struct wl_buffer *pop_buf;
static struct wl_shm_pool *pop_pool;
static int pop_fd = -1;
static uint32_t *pop_px;
static volatile int pop_configured;
static volatile int popup_started;
static volatile int popup_attached;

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
    }
}

static void top_close(void *d, struct xdg_toplevel *t)
{
    (void) d; (void) t;
    closed = 1;
    printf("wls: closed\n");
    fflush(stdout);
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

static void frame_cb(void *d, struct wl_callback *cb, uint32_t t)
{
    (void) d; (void) t;
    frame_done = 1;
    wl_callback_destroy(cb);
}

static const struct wl_callback_listener frame_listener = { frame_cb };

static void buf_rel(void *d, struct wl_buffer *b)
{
    (void) d; (void) b;
    buf_busy = 0;
}

static const struct wl_buffer_listener bl = { buf_rel };

static void pop_cfg(void *d, struct xdg_popup *p, int32_t x, int32_t y,
                    int32_t w, int32_t h)
{
    (void) d; (void) p; (void) x; (void) y; (void) w; (void) h;
    pop_configured = 1;
}

static void pop_done(void *d, struct xdg_popup *p)
{
    (void) d; (void) p;
}

static const struct xdg_popup_listener pop_listener = { pop_cfg, pop_done };

static void popup_xs_cfg(void *d, struct xdg_surface *s, uint32_t serial)
{
    (void) d;
    xdg_surface_ack_configure(s, serial);
}

static const struct xdg_surface_listener pop_xs_listener = { popup_xs_cfg };

static void g(void *d, struct wl_registry *r, uint32_t name, const char *iface,
              uint32_t v)
{
    (void) d; (void) v;
    if (!strcmp(iface, wl_compositor_interface.name))
        comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name))
        wm_base = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
}

static void rm(void *d, struct wl_registry *r, uint32_t n)
{
    (void) d; (void) r; (void) n;
}

static const struct wl_registry_listener rl = { g, rm };

static struct wl_buffer *make_buf(int w, int h, int *ofd, uint32_t **opx,
                                  struct wl_shm_pool **opool, int color)
{
    int stride = w * 4, size = stride * h;
    int lfd = memfd_create("wls", 0);

    if (lfd < 0 || ftruncate(lfd, size) != 0)
        return NULL;
    uint32_t *p = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, lfd, 0);

    if (p == MAP_FAILED) {
        close(lfd);
        return NULL;
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            p[y * w + x] = (x < 3 || y < 3 || x >= w - 3 || y >= h - 3)
                ? 0xFF202020 : (uint32_t) color;
    struct wl_shm_pool *pl = wl_shm_create_pool(shm, lfd, size);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pl, 0, w, h, stride,
                                                    WL_SHM_FORMAT_ARGB8888);

    wl_buffer_add_listener(b, &bl, NULL);
    *ofd = lfd;
    *opx = p;
    *opool = pl;
    return b;
}

static int pump(int want_frame, int ms)
{
    struct timespec t0;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (!closed) {
        if (want_frame ? (frame_done && !buf_busy) : configured)
            return 0;
        struct pollfd pfd = {.fd = wl_display_get_fd(dpy), .events = POLLIN };

        if (poll(&pfd, 1, 20) > 0 && wl_display_dispatch(dpy) < 0)
            return -1;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long el = (now.tv_sec - t0.tv_sec) * 1000
            + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (el >= ms)
            return -1;
    }
    return 0;
}

static void open_popup(void)
{
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm_base);

    xdg_positioner_set_size(pos, 110, 64);
    xdg_positioner_set_anchor_rect(pos, 0, 0, W, H);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(pos,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
        | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);
    pop_surf = wl_compositor_create_surface(comp);
    pop_xdg = xdg_wm_base_get_xdg_surface(wm_base, pop_surf);
    xdg_surface_add_listener(pop_xdg, &pop_xs_listener, NULL);
    popup = xdg_surface_get_popup(pop_xdg, xdg_surf, pos);
    xdg_popup_add_listener(popup, &pop_listener, NULL);
    xdg_positioner_destroy(pos);
    wl_surface_commit(pop_surf);
    wl_display_flush(dpy);
    printf("wls: popup request\n");
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int frames = (argc >= 2) ? atoi(argv[1]) : 120;

    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    for (int i = 0; i < 600 && dpy == NULL; i++) {
        dpy = wl_display_connect("/tmp/wl0");
        if (dpy == NULL)
            usleep(50 * 1000);
    }
    if (dpy == NULL) {
        printf("wls: connect FAIL\n");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);

    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(dpy);
    if (comp == NULL || shm == NULL || wm_base == NULL) {
        printf("wls: globals FAIL\n");
        return 1;
    }
    xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);
    wl_display_roundtrip(dpy);

    buf = make_buf(W, H, &fd, &px, &pool, 0xFF8A55D7);
    if (buf == NULL) {
        printf("wls: buffer FAIL\n");
        return 1;
    }
    surf = wl_compositor_create_surface(comp);
    xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, surf);
    xdg_surface_add_listener(xdg_surf, &xs_listener, NULL);
    xdg_top = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(xdg_top, &top_listener, NULL);
    xdg_toplevel_set_title(xdg_top, "Standard");
    xdg_toplevel_set_app_id(xdg_top, "wlstd");
    wl_surface_commit(surf);
    wl_display_flush(dpy);
    if (pump(0, 5000) != 0) {
        printf("wls: configure FAIL\n");
        return 1;
    }
    printf("wls: ready %dx%d\n", W, H);
    fflush(stdout);

    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int f = 0;; f++) {
        if (closed)
            break;
        if (pending_w > 0 && pending_h > 0 && !buf_busy
            && (pending_w != W || pending_h != H)) {
            int old_w = W, old_h = H;

            W = pending_w;
            H = pending_h;
            pending_w = pending_h = 0;
            wl_buffer_destroy(buf);
            wl_shm_pool_destroy(pool);
            munmap(px, (size_t) old_w * old_h * 4);
            close(fd);
            buf = make_buf(W, H, &fd, &px, &pool, 0xFF8A55D7);
            if (buf == NULL)
                break;
            printf("wls: resized %dx%d\n", W, H);
            fflush(stdout);
        }
        if (f == 5 && !popup_started) {
            open_popup();
            popup_started = 1;
        }
        if (f == 12) {
            xdg_toplevel_set_maximized(xdg_top);
            wl_display_flush(dpy);
            printf("wls: maximize request\n");
            fflush(stdout);
        }
        if (popup_started && pop_configured && !popup_attached) {
            pop_buf = make_buf(110, 64, &pop_fd, &pop_px, &pop_pool,
                               0xFFD7A055);
            if (pop_buf != NULL) {
                wl_surface_attach(pop_surf, pop_buf, 0, 0);
                wl_surface_damage_buffer(pop_surf, 0, 0, 110, 64);
                wl_surface_commit(pop_surf);
                wl_display_flush(dpy);
                popup_attached = 1;
                printf("wls: popup committed\n");
                fflush(stdout);
            }
        }
        if (f >= frames) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long el = (now.tv_sec - t0.tv_sec) * 1000
                + (now.tv_nsec - t0.tv_nsec) / 1000000;
            if (el >= 5000)
                break;
        }
        frame_done = 0;
        struct wl_callback *cb = wl_surface_frame(surf);

        wl_callback_add_listener(cb, &frame_listener, NULL);
        /* repaint the moving band */
        int band = f % (W - 8);

        for (int y = 3; y < H - 3; y++)
            for (int x = 3; x < W - 3; x++)
                px[y * W + x] = (x >= band && x < band + 8)
                    ? 0xFFFFFFFF : 0xFF8A55D7;
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, W, H);
        buf_busy = 1;
        wl_surface_commit(surf);
        wl_display_flush(dpy);
        if (pump(1, 400) != 0 && closed)
            break;
        if ((f % 25) == 0) {
            printf("wls: frame %d\n", f);
            fflush(stdout);
        }
    }
    printf("wls: done frames=%d\n", frames);
    fflush(stdout);
    return 0;
}
