/* wlpop: exercise xdg_popup and xdg_positioner. Map a toplevel window, then a
 * popup anchored to its bottom-left edge through a positioner. Prints markers
 * when the toplevel and popup are configured, so the end-to-end harness can
 * check the handshake and placement without the display. */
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
#include "xdg-decoration-client-protocol.h"
#include "viewporter-client-protocol.h"

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct xdg_wm_base *wm;
static struct zxdg_decoration_manager_v1 *deco_mgr;
static struct wp_viewporter *viewporter;
static int top_cfg, pop_cfg;

static struct wl_buffer *make_buf(int w, int h, uint32_t color, int *out_fd)
{
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("wlpop", 0);

    if (fd < 0 || ftruncate(fd, size) != 0)
        return NULL;
    uint32_t *px = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (px == MAP_FAILED)
        return NULL;
    for (int i = 0; i < w * h; i++)
        px[i] = color;
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                                    WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    *out_fd = fd;
    return b;
}

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial)
{
    (void) d;
    xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wml = { wm_ping };

static void surf_cfg(void *d, struct xdg_surface *s, uint32_t serial)
{
    xdg_surface_ack_configure(s, serial);
    int *flag = d;

    if (flag != NULL)
        *flag = 1;
}

static const struct xdg_surface_listener surfl = { surf_cfg };

static void popup_cfg(void *d, struct xdg_popup *p, int32_t x, int32_t y,
                      int32_t w, int32_t h)
{
    (void) d; (void) p;
    printf("wlpop: popup configure %d,%d %dx%d\n", (int) x, (int) y, (int) w,
           (int) h);
    fflush(stdout);
}

static void popup_done(void *d, struct xdg_popup *p)
{
    (void) d; (void) p;
}

static const struct xdg_popup_listener popl = { popup_cfg, popup_done };

static void deco_configure(void *d, struct zxdg_toplevel_decoration_v1 *dec,
                           uint32_t mode)
{
    (void) d; (void) dec;
    printf("wlpop: decoration mode %u\n", (unsigned) mode);
    fflush(stdout);
}

static const struct zxdg_toplevel_decoration_v1_listener deco_l = {
    deco_configure
};

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
                       const char *iface, uint32_t v)
{
    (void) d; (void) v;
    if (!strcmp(iface, wl_compositor_interface.name))
        comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, xdg_wm_base_interface.name))
        wm = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
    else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name))
        deco_mgr = wl_registry_bind(r, name,
                                    &zxdg_decoration_manager_v1_interface, 1);
    else if (!strcmp(iface, wp_viewporter_interface.name))
        viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
}

static void reg_remove(void *d, struct wl_registry *r, uint32_t n)
{
    (void) d; (void) r; (void) n;
}

static const struct wl_registry_listener rl = { reg_global, reg_remove };

static int pump_until(int *flag, int tries)
{
    for (int i = 0; i < tries && !*flag; i++) {
        struct pollfd p = {.fd = wl_display_get_fd(dpy), .events = POLLIN };

        if (poll(&p, 1, 50) > 0)
            wl_display_dispatch(dpy);
        wl_display_flush(dpy);
    }
    return *flag;
}

int main(void)
{
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    for (int i = 0; i < 200 && dpy == NULL; i++) {
        dpy = wl_display_connect("/tmp/wl0");
        if (dpy == NULL)
            usleep(50 * 1000);
    }
    if (dpy == NULL) {
        printf("wlpop: connect FAIL\n");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);

    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(dpy);
    if (comp == NULL || shm == NULL) {
        printf("wlpop: globals FAIL\n");
        return 1;
    }
    if (wm == NULL) {
        printf("wlpop: no xdg_wm_base\n");
        return 1;
    }
    xdg_wm_base_add_listener(wm, &wml, NULL);

    int pfd = -1, cfd = -1;
    struct wl_buffer *pb = make_buf(240, 160, 0xFF2060A0, &pfd);

    if (pb == NULL) {
        printf("wlpop: buffer FAIL\n");
        return 1;
    }

    /* Toplevel: the popup's parent. Configure handshake, then map. */
    struct wl_surface *top = wl_compositor_create_surface(comp);
    struct xdg_surface *xt = xdg_wm_base_get_xdg_surface(wm, top);
    struct xdg_toplevel *tl;

    xdg_surface_add_listener(xt, &surfl, &top_cfg);
    tl = xdg_surface_get_toplevel(xt);
    xdg_toplevel_set_title(tl, "wlpop \u4e2d\u6587 \U0001F600");
    xdg_toplevel_set_app_id(tl, "wlpop");
    if (deco_mgr != NULL) {
        struct zxdg_toplevel_decoration_v1 *dec =
            zxdg_decoration_manager_v1_get_toplevel_decoration(deco_mgr, tl);

        zxdg_toplevel_decoration_v1_add_listener(dec, &deco_l, NULL);
        zxdg_toplevel_decoration_v1_set_mode(dec,
            ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    } else {
        printf("wlpop: no decoration manager\n");
    }
    if (viewporter != NULL) {
        struct wp_viewport *vp = wp_viewporter_get_viewport(viewporter, top);

        wp_viewport_set_destination(vp, 120, 80);
        printf("wlpop: viewport set\n");
        fflush(stdout);
    } else {
        printf("wlpop: no viewporter\n");
    }
    wl_surface_commit(top);
    wl_display_flush(dpy);
    if (!pump_until(&top_cfg, 200)) {
        printf("wlpop: toplevel configure FAIL\n");
        return 1;
    }
    wl_surface_attach(top, pb, 0, 0);
    wl_surface_damage_buffer(top, 0, 0, 240, 160);
    wl_surface_commit(top);
    wl_display_flush(dpy);
    printf("wlpop: toplevel ready\n");
    fflush(stdout);

    /* Popup anchored to the parent's bottom-left, opening downward. */
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(wm);

    xdg_positioner_set_size(pos, 160, 80);
    xdg_positioner_set_anchor_rect(pos, 0, 0, 240, 160);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(pos,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X
        | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);

    struct wl_surface *ps = wl_compositor_create_surface(comp);
    struct xdg_surface *xp = xdg_wm_base_get_xdg_surface(wm, ps);
    struct xdg_popup *pop;

    xdg_surface_add_listener(xp, &surfl, &pop_cfg);
    pop = xdg_surface_get_popup(xp, xt, pos);
    xdg_popup_add_listener(pop, &popl, NULL);
    xdg_positioner_destroy(pos);
    wl_surface_commit(ps);
    wl_display_flush(dpy);
    if (!pump_until(&pop_cfg, 200)) {
        printf("wlpop: popup configure FAIL\n");
        return 1;
    }

    struct wl_buffer *cb = make_buf(160, 80, 0xFFE0C020, &cfd);

    if (cb == NULL) {
        printf("wlpop: popup buffer FAIL\n");
        return 1;
    }
    wl_surface_attach(ps, cb, 0, 0);
    wl_surface_damage_buffer(ps, 0, 0, 160, 80);
    wl_surface_commit(ps);
    wl_display_flush(dpy);
    printf("wlpop: popup configured\n");
    fflush(stdout);

    /* Stay mapped so the popup is visible; pump events for about eight
     * seconds. */
    struct timespec t0;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec now;

        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - t0.tv_sec) >= 8)
            break;
        struct pollfd p = {.fd = wl_display_get_fd(dpy), .events = POLLIN };

        if (poll(&p, 1, 100) > 0)
            wl_display_dispatch(dpy);
        wl_display_flush(dpy);
    }
    printf("wlpop: done\n");
    fflush(stdout);
    if (pfd >= 0)
        close(pfd);
    if (cfd >= 0)
        close(cfd);
    return 0;
}
