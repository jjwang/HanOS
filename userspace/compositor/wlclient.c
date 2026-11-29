#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/mman.h>
#include <wayland-client.h>

static struct wl_display *dpy;
static struct wl_compositor *comp;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_surface *surf;
static struct wl_buffer *buf;
static uint32_t *px;
static int W, H;
static const char *role = "X";
static uint32_t fill_c, edge_c;
static volatile int frame_done;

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
}

static void rm(void *d, struct wl_registry *r, uint32_t n)
{
    (void) d; (void) r; (void) n;
}

static const struct wl_registry_listener rl = { g, rm };

static void buf_rel(void *d, struct wl_buffer *b)
{
    (void) d; (void) b;
}

static const struct wl_buffer_listener bl = { buf_rel };

static void cb_done(void *d, struct wl_callback *cb, uint32_t t)
{
    (void) d; (void) t;
    frame_done = 1;
    wl_callback_destroy(cb);
}

static const struct wl_callback_listener cbl = { cb_done };

static void paint(int frame)
{
    int band = frame % (W - 8);

    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int border = (x < 4 || y < 4 || x >= W - 4 || y >= H - 4);
            int moving = (x >= band && x < band + 8 && y > 8 && y < H - 8);

            px[y * W + x] = border ? edge_c : (moving ? 0xFFFFFFFF : fill_c);
        }
    }
}

int main(int argc, char **argv)
{
    if (argc >= 2)
        role = argv[1];
    int frames = (argc >= 3) ? atoi(argv[2]) : 200;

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

    setenv("XDG_RUNTIME_DIR", "/data", 1);
    for (int i = 0; i < 200 && dpy == NULL; i++) {
        dpy = wl_display_connect("/data/wl0");
        if (dpy == NULL)
            usleep(50 * 1000);
    }
    if (dpy == NULL) {
        printf("wlc: %s connect FAIL\n", role);
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);

    wl_registry_add_listener(reg, &rl, NULL);
    wl_display_roundtrip(dpy);
    if (comp == NULL || shm == NULL || seat == NULL) {
        printf("wlc: %s globals FAIL\n", role);
        return 1;
    }
    wl_seat_add_listener(seat, &sl, NULL);
    wl_display_roundtrip(dpy);

    int stride = W * 4, size = stride * H;
    int fd = memfd_create("wlc", 0);

    if (fd < 0 || ftruncate(fd, size) != 0) {
        printf("wlc: %s memfd FAIL\n", role);
        return 1;
    }
    px = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (px == MAP_FAILED) {
        printf("wlc: %s mmap FAIL\n", role);
        return 1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);

    buf = wl_shm_pool_create_buffer(pool, 0, W, H, stride,
                                    WL_SHM_FORMAT_ARGB8888);
    wl_buffer_add_listener(buf, &bl, NULL);
    surf = wl_compositor_create_surface(comp);
    wl_display_roundtrip(dpy);
    if (argc >= 4) {
        int rfd = atoi(argv[3]);

        if (rfd >= 0) {
            ssize_t w = write(rfd, "R", 1);

            (void) w;
            close(rfd);
        }
    }
    printf("wlc: %s ready %dx%d frames=%d\n", role, W, H, frames);
    fflush(stdout);

    for (int f = 0; f < frames; f++) {
        paint(f);
        struct wl_callback *cb = wl_surface_frame(surf);

        frame_done = 0;
        wl_callback_add_listener(cb, &cbl, NULL);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, W, H);
        wl_surface_commit(surf);

        while (!frame_done) {
            if (wl_display_dispatch(dpy) < 0) {
                printf("wlc: %s dispatch FAIL\n", role);
                return 1;
            }
        }
        if ((f % 25) == 0) {
            printf("wlc: %s frame %d\n", role, f);
            fflush(stdout);
        }
        usleep(30 * 1000);
    }
    printf("wlc: %s done frames=%d\n", role, frames);
    fflush(stdout);
    return 0;
}
