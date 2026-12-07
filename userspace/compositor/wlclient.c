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
static struct wl_seat *seat;
static struct wl_surface *surf;
static struct wl_buffer *buf;
static uint32_t *px;
static int W, H;
static const char *role = "X";
static uint32_t fill_c, edge_c;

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
    for (int i = 0; i < 200 && dpy == NULL; i++) {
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
    wl_seat_add_listener(seat, &sl, NULL);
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
    wl_display_roundtrip(dpy);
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
        if (f >= frames) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long elapsed = (now.tv_sec - t0.tv_sec) * 1000
                + (now.tv_nsec - t0.tv_nsec) / 1000000;
            if (elapsed >= 10000)
                break;
        }
        /* Wait for the compositor to release the buffer from the previous
         * frame before repainting it. The compositor copies the shm buffer into
         * its own snapshot on commit, then sends wl_buffer.release; repainting
         * earlier let that copy catch a half-drawn frame and tore the window.
         * A bounded poll keeps the client from hanging if the compositor stops. */
        while (buf_busy) {
            struct pollfd pfd = { .fd = wl_display_get_fd(dpy),
                .events = POLLIN };

            if (poll(&pfd, 1, 200) <= 0)
                break;
            if (wl_display_dispatch(dpy) < 0) {
                printf("wlc: %s dispatch FAIL\n", role);
                return 1;
            }
        }

        paint(f);
        wl_surface_attach(surf, buf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, W, H);
        buf_busy = 1;
        wl_surface_commit(surf);
        wl_display_flush(dpy);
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
