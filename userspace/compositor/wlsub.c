/* wlsub: exercise wl_subcompositor. Create a parent window and a small red
 * subsurface at an offset; the box must draw above the parent. Prints a
 * marker on the serial console when the subsurface is created, so the
 * end-to-end harness can check it without the display. */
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

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_subcompositor *subcomp;

static struct wl_buffer *make_buf(int w, int h, uint32_t color, int *out_fd)
{
    int stride = w * 4, size = stride * h;
    int fd = memfd_create("wlsub", 0);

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

static void reg_global(void *d, struct wl_registry *r, uint32_t name,
                       const char *iface, uint32_t v)
{
    (void) d; (void) v;
    if (!strcmp(iface, wl_compositor_interface.name))
        comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    else if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, wl_subcompositor_interface.name))
        subcomp = wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
}

static void reg_remove(void *d, struct wl_registry *r, uint32_t n)
{
    (void) d; (void) r; (void) n;
}

static const struct wl_registry_listener rl = { reg_global, reg_remove };

int main(void)
{
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    for (int i = 0; i < 200 && dpy == NULL; i++) {
        dpy = wl_display_connect("/tmp/wl0");
        if (dpy == NULL)
            usleep(50 * 1000);
    }
    if (dpy == NULL) {
        printf("wlsub: connect FAIL\n");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);

    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(dpy);
    if (comp == NULL || shm == NULL) {
        printf("wlsub: globals FAIL\n");
        return 1;
    }
    if (subcomp == NULL) {
        printf("wlsub: no wl_subcompositor\n");
        return 1;
    }

    int pfd = -1, cfd = -1;
    struct wl_buffer *pb = make_buf(240, 160, 0xFF3050C0, &pfd);
    struct wl_buffer *cb = make_buf(48, 48, 0xFFE03030, &cfd);

    if (pb == NULL || cb == NULL) {
        printf("wlsub: buffer FAIL\n");
        return 1;
    }
    struct wl_surface *parent = wl_compositor_create_surface(comp);
    struct wl_surface *child = wl_compositor_create_surface(comp);
    struct wl_subsurface *sub = wl_subcompositor_get_subsurface(subcomp,
                                                                child, parent);

    wl_subsurface_set_position(sub, 24, 24);
    wl_surface_attach(parent, pb, 0, 0);
    wl_surface_damage_buffer(parent, 0, 0, 240, 160);
    wl_surface_commit(parent);
    wl_surface_attach(child, cb, 0, 0);
    wl_surface_damage_buffer(child, 0, 0, 48, 48);
    wl_surface_commit(child);
    wl_display_flush(dpy);

    printf("wlsub: ready sub=%p\n", (void *) sub);
    fflush(stdout);

    /* Stay mapped so the box is visible; pump events for about eight seconds. */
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
    printf("wlsub: done\n");
    fflush(stdout);
    if (pfd >= 0)
        close(pfd);
    if (cfd >= 0)
        close(cfd);
    return 0;
}
