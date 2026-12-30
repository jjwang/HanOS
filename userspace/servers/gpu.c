/**-----------------------------------------------------------------------------

 @file    gpu.c
 @brief   Userspace Intel display driver and desktop compositor

 @details
 @verbatim

   The kernel grants the GTTMMADR and GMADR BARs plus the boot timing. This
   server sets the eDP mode, owns the GTT allocations, composes the rain
   desktop and hardware cursor, and hands its console surface to the console
   server through a memory object.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <stdlib.h>
#include <pthread.h>

#include <bootinfo.h>
#include <protocol.h>
#include <sysfunc.h>

#include <gpu/gfx.h>
#include <gpu_reg.h>
#include <ustar.h>
#include <gpu/gpu_log.h>
#include <gpu/gpu_cursor.h>

#define GPU_GTT_BASE        0x05000000UL
#define GPU_FENCE_BASE      0x00100000UL
#define GPU_FENCE_COUNT     16
#define GPU_HEAP_VADDR      0x60000000UL
#define GPU_HEAP_LIMIT      0x80000000UL

#define LAYER_UI_W          480
#define LAYER_UI_H          180
#define LAYER_UI_X          80
#define LAYER_UI_Y          80
#define LAYER_SCROLL_SPEED      5   /* Gen7.5 / Gen8 */
#define LAYER_SCROLL_SPEED_GEN9 1   /* kept for reference; rain uses px/s */
/* Rain speed in pixels per second. This is the real knob: the scroll advances
 * by wall-clock time, so loop rate and frame pacing do not change the speed. */
#define RAIN_PX_PER_SEC     150
#define RAIN_PX_PER_SEC_HW   45
#define LAYER_PERIOD_SCREENS 4

#include "gpu_rain_font.h"

static gfx_pci_t gpu_pci;
static gfx_gtt_t gpu_gtt;
static gfx_mem_manager_t gpu_mgr;
static gfx_fb_t gpu_primary;
static uint64_t gpu_heap_next = GPU_HEAP_VADDR;

static bool desktop_active;
/* Set once the decoupled rain thread runs; the main tick then only paces. */
static bool rain_started;
static gfx_fb_t desktop_tex;
static gfx_fb_t desktop_sprite;     /* console-sized; names the composed size */
/* The console/window scan-out is triple buffered. The plane surface is latched
 * at vertical blank, and the compose always targets the buffer that is two
 * frames old, so it never writes a buffer the display is scanning or that is
 * queued for the next flip. This removes the tear a double buffer shows when a
 * compose lands before the previous flip latches. */
static gfx_fb_t spr_buf[3];
static int spr_wr;
static uint32_t compose_frame;
/* Window layer owned by the GPU and double buffered. The compositor draws
 * into one through a shared mapping; the GPU composes from the other. No
 * external present buffer is mapped into the GPU, so there is no remap and
 * no write/read race. */
static gfx_fb_t win_bo[2];
static int win_active;
/* Hardware cursor position in desktop coordinates. The compositor tracks its
 * pointer in the same space and clamps to the desktop, so the cursor and the
 * hit test stay aligned. */
static int32_t cursor_desk_x, cursor_desk_y;
/* Reply endpoint of the window presenter waiting for the compose. */
static int64_t ack_window_ep;
static int64_t present_keep = 0;
static bool present_mapped;

/* Present bounds of the last buffer the compositor handed over. The compose
 * reads that buffer through its mapping, so a present does no copy. */
static bool window_active;
static int32_t window_x, window_y, window_w, window_h;
/* The console draws into this background buffer; the GPU composes it with the
 * window layer into desktop_sprite, which the display scans out. */
static gfx_fb_t console_bg;
static bool desktop_dirty;
static bool console_bg_transparent = true;
static const uint8_t *g_wp;
static uint32_t *g_wp_blur;
static uint64_t g_wp_sz;
static bool g_wp_ready;
static bool hw_rain_mode;
static bool backdrop_visible;
static bool cursor_abs_driven;
static gfx_fb_t desktop_wall;
static gfx_fb_t prelogin_wall;

/* Panel rectangles sent by the compositor: the background under them is
 * downsampled, box-blurred and composited beneath the translucent panel. */
#define GPU_PANEL_MAX 4
/** @brief Blurred panel rectangle sent by the compositor. */
struct gpu_panel {
    int x0, y0, x1, y1, rad;
};
static struct gpu_panel gpu_panels[GPU_PANEL_MAX];
static int gpu_panel_n;
static uint32_t *panel_bg_buf;
static uint32_t *panel_blur_a;
static uint32_t *panel_blur_b;
static int panel_blur_cap;

static uint32_t desktop_period;
static uint32_t desktop_scroll;
static uint32_t layer_rng = 0x9e3779b9u;

void gpu_log(const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    sys_libc_log(buf);
}

void pit_wait(uint32_t ms)
{
    usleep(ms * 1000);
}

void gpu_flush(const void *addr, uint64_t len)
{
    uintptr_t p = (uintptr_t) addr & ~63ULL;
    uintptr_t end = (uintptr_t) addr + len;

    for (; p < end; p += 64)
        __asm__ volatile ("clflush (%0)"::"r"((void *)p):"memory");
    __asm__ volatile ("mfence":::"memory");
}

void gfx_gtt_write_entry(gfx_gtt_t *gtt, uint32_t index, uint64_t phys)
{
    if (gtt->pte64) {
        uint64_t entry = phys & ~(uint64_t)(GPU_PAGE_SIZE - 1);

        entry |= GTT_ENTRY_VALID;
        gtt->entries[index] = entry;
    } else {
        uint32_t entry = (uint32_t)(phys & 0xffffffffu)
            & ~(uint32_t)(GPU_PAGE_SIZE - 1);

        entry |= GTT_ENTRY_VALID;
        ((volatile uint32_t *)gtt->entries)[index] = entry;
    }
}

uint32_t gfx_gtt_map(gfx_gtt_t *gtt, uint64_t gpu_addr, uint64_t phys,
                     uint64_t size)
{
    uint32_t start = (uint32_t)(gpu_addr >> GPU_PAGE_SHIFT);
    uint32_t pages = (uint32_t)GPU_NUM_PAGES(size);

    if (start + pages > gtt->num_total_entries)
        return 0;

    for (uint32_t i = 0; i < pages; i++)
        gfx_gtt_write_entry(gtt, start + i, phys + (uint64_t)i * GPU_PAGE_SIZE);

    (void)gtt->entries[start];
    return pages;
}

static bool gpu_alloc_pages(uint64_t size, uint64_t align, uint64_t *out_vaddr,
                            int64_t *out_handle, uint64_t *out_first_phys,
                            uint32_t *out_pages)
{
    size = PAGE_ALIGN_UP(size);
    uint64_t vaddr = gpu_heap_next;

    if (align > GPU_PAGE_SIZE)
        vaddr = (vaddr + align - 1) & ~(align - 1);
    if (vaddr + size > GPU_HEAP_LIMIT)
        return false;

    int64_t memh = sys_mem_alloc(size);

    if (memh < 0)
        return false;
    if (sys_mem_map(memh, vaddr, 3) != 0)
        return false;

    uint64_t first = (uint64_t)sys_mem_phys(memh, 0);

    if (first == (uint64_t)-1)
        return false;

    gpu_heap_next = vaddr + size;
    *out_vaddr = vaddr;
    *out_handle = memh;
    *out_first_phys = first;
    *out_pages = (uint32_t)(size / GPU_PAGE_SIZE);
    return true;
}

bool gfx_alloc(gfx_mem_manager_t *mgr, gfx_gtt_t *gtt, gfx_object_t *obj,
               uint64_t size, uint64_t align)
{
    uint64_t gpu_addr = mgr->shared.current;
    uint64_t vaddr, first;
    int64_t memh;
    uint32_t pages;

    if (align > GPU_PAGE_SIZE)
        gpu_addr = (gpu_addr + align - 1) & ~(align - 1);
    if (gpu_addr + PAGE_ALIGN_UP(size) > mgr->shared.top)
        return false;
    if (!gpu_alloc_pages(size, align, &vaddr, &memh, &first, &pages))
        return false;

    for (uint32_t i = 0; i < pages; i++) {
        uint64_t phys = (uint64_t)sys_mem_phys(memh, (uint64_t)i * GPU_PAGE_SIZE);

        if (phys == (uint64_t)-1)
            return false;
        gfx_gtt_write_entry(gtt, (uint32_t)((gpu_addr >> GPU_PAGE_SHIFT) + i),
                            phys);
    }
    (void)gtt->entries[gpu_addr >> GPU_PAGE_SHIFT];

    memset(obj, 0, sizeof(*obj));
    obj->cpu_addr = (volatile uint8_t *)vaddr;
    obj->gfx_addr = gpu_addr;
    obj->phys = first;
    obj->size = PAGE_ALIGN_UP(size);
    obj->pages = pages;
    obj->mem_handle = memh;
    mgr->shared.current = gpu_addr + PAGE_ALIGN_UP(size);
    return true;
}

static bool gpu_fb_alloc_align(uint32_t width, uint32_t height,
                               uint64_t align, gfx_fb_t *out)
{
    uint64_t stride = (width * 4 + align - 1) & ~(align - 1);

    memset(out, 0, sizeof(*out));
    if (!gfx_alloc(&gpu_mgr, &gpu_gtt, &out->obj, stride * height, 64))
        return false;
    out->width = width;
    out->height = height;
    out->stride = (uint32_t)stride;
    out->format = DISPPLANE_BGRX888;
    out->mem_handle = out->obj.mem_handle;
    memset((void *)out->obj.cpu_addr, 0, (uint64_t)out->stride * out->height);
    gpu_flush((const void *)out->obj.cpu_addr, (uint64_t)out->stride * out->height);
    return true;
}

static bool gpu_fb_alloc(uint32_t width, uint32_t height, gfx_fb_t *out)
{
    return gpu_fb_alloc_align(width, height, 64, out);
}

bool gfx_fb_alloc(uint32_t width, uint32_t height, gfx_fb_t *out_fb)
{
    return gpu_fb_alloc(width, height, out_fb);
}

void gfx_fb_free(gfx_fb_t *fb)
{
    (void)fb;
}

uint32_t gfx_pipe_frame(void)
{
    return gfx_ind(&gpu_pci, 0x70040);
}

bool gfx_wait_vblank_frame(void)
{
    uint32_t start = gfx_pipe_frame();

    for (int i = 0; i < 100; i++) {
        if (gfx_pipe_frame() != start)
            return true;
        usleep(500);
    }
    return false;
}

static bool gpu_init(const bootinfo_t *bi)
{
    memset(&gpu_pci, 0, sizeof(gpu_pci));
    memset(&gpu_gtt, 0, sizeof(gpu_gtt));
    memset(&gpu_mgr, 0, sizeof(gpu_mgr));

    gpu_pci.device_id = (uint32_t)bi->gpu_device_id;
    gpu_pci.gen9 = bi->gpu_gen9 != 0;
    gpu_pci.pte64 = bi->gpu_pte64 != 0;
    gpu_pci.mmio_bar = (volatile void *)bi->gpu_mmio_vaddr;
    gpu_pci.gtt_offset = (uint32_t)bi->gpu_gtt_offset;
    gpu_pci.gtt_size = (uint32_t)bi->gpu_gtt_size;
    gpu_pci.gtt_addr = (volatile uint64_t *)
        ((uint8_t *)gpu_pci.mmio_bar + gpu_pci.gtt_offset);
    gpu_pci.aperture_bar = (volatile void *)bi->gpu_aperture_vaddr;
    gpu_pci.aperture_size = (uint32_t)bi->gpu_aperture_size;

    gpu_gtt.gtt_mem_size = gpu_pci.gtt_size;
    gpu_gtt.pte64 = gpu_pci.pte64;
    gpu_gtt.num_total_entries = gpu_gtt.gtt_mem_size
        / (gpu_gtt.pte64 ? sizeof(uint64_t) : sizeof(uint32_t));
    gpu_gtt.num_mappable_entries = gpu_pci.aperture_size >> GPU_PAGE_SHIFT;
    gpu_gtt.entries = gpu_pci.gtt_addr;

    gpu_mgr.shared.base = GPU_GTT_BASE;
    if (bi->gpu_stolen_size > gpu_mgr.shared.base)
        gpu_mgr.shared.base = bi->gpu_stolen_size;
    gpu_mgr.shared.current = gpu_mgr.shared.base;
    gpu_mgr.shared.top = (uint64_t)gpu_gtt.num_mappable_entries << GPU_PAGE_SHIFT;
    if (gpu_mgr.shared.top > GPU_HEAP_VADDR)
        gpu_mgr.shared.top = GPU_HEAP_VADDR;
    gpu_mgr.priv.base = gpu_mgr.shared.top;
    gpu_mgr.priv.current = gpu_mgr.priv.base;
    gpu_mgr.priv.top = (uint64_t)gpu_gtt.num_total_entries << GPU_PAGE_SHIFT;
    gpu_mgr.gfx_mem_base = gpu_pci.aperture_bar;

    return true;
}

static uint32_t layer_rand(void)
{
    layer_rng = layer_rng * 1103515245u + 12345u;
    return layer_rng >> 8;
}

static uint32_t layer_hash(uint32_t seed, uint32_t row)
{
    uint32_t x = seed + row * 0x9e3779b9u;

    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    return x;
}

static void layer_pixel(gfx_fb_t *fb, int32_t x, int32_t y, uint32_t color)
{
    if (x < 0 || y < 0 || (uint32_t)x >= fb->width
        || (uint32_t)y >= fb->height)
        return;
    *(uint32_t *)(fb->obj.cpu_addr + (uint64_t)y * fb->stride
                  + (uint64_t)x * 4) = color;
}

static uint32_t layer_get(gfx_fb_t *fb, int32_t x, int32_t y)
{
    return *(uint32_t *)(fb->obj.cpu_addr + (uint64_t)y * fb->stride
                         + (uint64_t)x * 4);
}

static void layer_glyph(gfx_fb_t *fb, int32_t x, int32_t y, uint8_t ch,
                        uint32_t color)
{
    if (ch < 0x20 || ch > 0x7e)
        ch = ' ';
    const unsigned char *glyph = gpu_font_ascii[ch - 0x20];

    for (uint32_t i = 0; i < GPU_FONT_H; i++) {
        uint8_t bits = glyph[i];

        for (uint32_t k = 0; k < GPU_FONT_W; k++)
            if (bits & (0x80u >> k))
                layer_pixel(fb, x + (int32_t)k, y + (int32_t)i, color);
    }
}

static void layer_blend_pixel(gfx_fb_t *fb, int32_t x, int32_t y,
                              uint32_t color)
{
    if (x < 0 || y < 0 || (uint32_t)x >= fb->width
        || (uint32_t)y >= fb->height)
        return;
    uint32_t a = color >> 24;

    if (a == 0)
        return;
    uint32_t *p = (uint32_t *)(fb->obj.cpu_addr + (uint64_t)y * fb->stride
                               + (uint64_t)x * 4);
    uint32_t d = *p;
    uint32_t da = d >> 24;
    uint32_t ia = 255 - a;
    uint32_t r = ((color >> 16) & 0xff) + (((d >> 16) & 0xff) * ia) / 255;
    uint32_t g = ((color >> 8) & 0xff) + (((d >> 8) & 0xff) * ia) / 255;
    uint32_t b = (color & 0xff) + ((d & 0xff) * ia) / 255;
    uint32_t oa = a + da * ia / 255;

    if (r > 255)
        r = 255;
    if (g > 255)
        g = 255;
    if (b > 255)
        b = 255;
    if (oa > 255)
        oa = 255;
    *p = (oa << 24) | (r << 16) | (g << 8) | b;
}

static uint32_t layer_premul(uint32_t rgb, uint32_t a)
{
    uint32_t r = ((rgb >> 16) & 0xff) * a / 255;
    uint32_t g = ((rgb >> 8) & 0xff) * a / 255;
    uint32_t b = (rgb & 0xff) * a / 255;

    return (a << 24) | (r << 16) | (g << 8) | b;
}

static uint32_t layer_rain_color(int32_t d, int32_t len)
{
    uint32_t lvl;

    if (!hw_rain_mode) {
        if (d <= 0)
            return layer_premul(0xddffdd, 0xe6);
        lvl = (uint32_t)(len - d) * 255u / (uint32_t)len;
        if (lvl > 150)
            return layer_premul(0x55ff88, 0xd0);
        if (lvl > 90)
            return layer_premul(0x22cc55, 0xb0);
        if (lvl > 40)
            return layer_premul(0x00aa33, 0x90);
        return layer_premul(0x004411, 0x70);
    }
    if (d <= 0)
        return layer_premul(0xe6f8ff, 0x9a);
    lvl = (uint32_t)(len - d) * 255u / (uint32_t)len;
    if (lvl > 170)
        return layer_premul(0xb0e6ff, 0x58);
    if (lvl > 110)
        return layer_premul(0x7fc4ec, 0x44);
    if (lvl > 55)
        return layer_premul(0x4f96c8, 0x30);
    return layer_premul(0x2c668f, 0x20);
}

static void layer_glyph_glow(gfx_fb_t *fb, int32_t x, int32_t y, uint8_t ch,
                             uint32_t color)
{
    if (ch < 0x20 || ch > 0x7e)
        ch = ' ';
    const unsigned char *glyph = gpu_font_ascii[ch - 0x20];
    uint8_t cov[GPU_FONT_H + 4][GPU_FONT_W + 4];

    memset(cov, 0, sizeof(cov));
    for (uint32_t i = 0; i < GPU_FONT_H; i++) {
        uint8_t bits = glyph[i];

        for (uint32_t k = 0; k < GPU_FONT_W; k++) {
            if (!(bits & (0x80u >> k)))
                continue;
            for (int32_t dy = -2; dy <= 2; dy++)
                for (int32_t dx = -2; dx <= 2; dx++) {
                    int32_t d2 = dx * dx + dy * dy;
                    uint32_t v;

                    if (d2 == 0 || d2 > 4)
                        continue;
                    v = d2 == 1 ? 190u : (d2 == 2 ? 130u : 70u);
                    int32_t ix = (int32_t)k + dx + 2;
                    int32_t iy = (int32_t)i + dy + 2;

                    if ((uint32_t) cov[iy][ix] + v > 255)
                        cov[iy][ix] = 255;
                    else
                        cov[iy][ix] += (uint8_t)v;
                }
        }
    }
    for (uint32_t i = 0; i < GPU_FONT_H + 4; i++)
        for (uint32_t k = 0; k < GPU_FONT_W + 4; k++) {
            if (cov[i][k] == 0)
                continue;
            uint32_t a = (uint32_t) cov[i][k] * 0x34 / 255;

            layer_blend_pixel(fb, x + (int32_t)k - 2, y + (int32_t)i - 2,
                              layer_premul(0x8fd4ff, a));
        }
    for (uint32_t i = 0; i < GPU_FONT_H; i++) {
        uint8_t bits = glyph[i];

        for (uint32_t k = 0; k < GPU_FONT_W; k++)
            if (bits & (0x80u >> k))
                layer_blend_pixel(fb, x + (int32_t)k, y + (int32_t)i,
                                  color);
    }
}

static void layer_tex_build(gfx_fb_t *tex, uint32_t period_rows,
                            uint32_t screen_rows)
{
    static const char set[] =
        "01010101010101011123456789ABCDEF#$%&*<>[]{}()/=+-:.";
    uint32_t ns = sizeof(set) - 1;
    uint32_t ncol = tex->width / 8;
    uint32_t fh = GPU_FONT_H;

    memset((void *)tex->obj.cpu_addr, 0, (uint64_t)tex->stride * tex->height);

    for (uint32_t c = 0; c < ncol; c++) {
        if (hw_rain_mode && (layer_rand() % 100) >= 28)
            continue;
        uint32_t seed = layer_rand() | 1;
        int32_t pos = (int32_t)(layer_rand() % period_rows);

        while (pos < (int32_t)period_rows) {
            int32_t len = hw_rain_mode
                ? 5 + (int32_t)(layer_rand() % 18)
                : 3 + (int32_t)(layer_rand() % 14);
            int32_t gap = hw_rain_mode
                ? 18 + (int32_t)(layer_rand() % 58)
                : 10 + (int32_t)(layer_rand() % 50);

            for (int32_t i = 0; i < len; i++) {
                int32_t r = (pos + i) % (int32_t)period_rows;
                int32_t d = (len - 1) - i;
                uint8_t ch = (uint8_t)set[layer_hash(seed, (uint32_t)r) % ns];

                if (hw_rain_mode)
                    layer_glyph_glow(tex, (int32_t)c * 8,
                                     r * (int32_t)fh, ch,
                                     layer_rain_color(d, len));
                else
                    layer_glyph(tex, (int32_t)c * 8, r * (int32_t)fh, ch,
                                layer_rain_color(d, len));
            }
            pos += len + gap;
        }
    }

    for (uint32_t r = 0; r < screen_rows; r++)
        for (uint32_t y = 0; y < fh; y++)
            for (uint32_t x = 0; x < tex->width; x++)
                layer_pixel(tex, (int32_t)x,
                            (int32_t)((period_rows + r) * fh + y),
                            layer_get(tex, (int32_t)x,
                                      (int32_t)(r * fh + y)));

    gpu_flush((const void *)tex->obj.cpu_addr,
              (uint64_t)tex->stride * tex->height);
}

static uint32_t desktop_width;
static uint32_t desktop_height;
static uint32_t desktop_period_rows;
static uint32_t desktop_spr_w;
static uint32_t desktop_spr_h;
static uint32_t desktop_pos_x;
static uint32_t desktop_pos_y;
static bool desktop_prepared;

/* Per-scanout damage. Every rect handed to the compose is added to all three
 * buffers; each buffer applies and clears its own list when it is composed, so
 * a change reaches a buffer whatever turn it holds in the triple-buffer
 * rotation. Over-damage only costs time; it never leaves a stale pixel. */
#define DMG_MAX 12
/** @brief One damage rectangle in scanout pixel coordinates. */
struct dmg_rect {
    int16_t x0, y0, x1, y1;
};
static struct dmg_rect dmg[3][DMG_MAX];
static int dmg_n[3];

static void dmg_add(int x0, int y0, int x1, int y1)
{
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int) desktop_spr_w)
        x1 = (int) desktop_spr_w;
    if (y1 > (int) desktop_spr_h)
        y1 = (int) desktop_spr_h;
    if (x0 >= x1 || y0 >= y1)
        return;
    for (int b = 0; b < 3; b++) {
        int n = dmg_n[b];
        bool covered = false;

        for (int i = 0; i < n && !covered; i++) {
            struct dmg_rect *r = &dmg[b][i];

            if (r->x0 <= x0 && r->y0 <= y0 && r->x1 >= x1 && r->y1 >= y1)
                covered = true;
            else if (x0 <= r->x0 && y0 <= r->y0 && x1 >= r->x1
                     && y1 >= r->y1) {
                r->x0 = x0;
                r->y0 = y0;
                r->x1 = x1;
                r->y1 = y1;
                covered = true;
            }
        }
        if (covered)
            continue;
        if (n < DMG_MAX) {
            dmg[b][n].x0 = (int16_t) x0;
            dmg[b][n].y0 = (int16_t) y0;
            dmg[b][n].x1 = (int16_t) x1;
            dmg[b][n].y1 = (int16_t) y1;
            dmg_n[b] = n + 1;
        } else {
            /* Coalesce to one bounding box rather than overflow. */
            int ax0 = x0, ay0 = y0, ax1 = x1, ay1 = y1;

            for (int i = 0; i < n; i++) {
                if (dmg[b][i].x0 < ax0)
                    ax0 = dmg[b][i].x0;
                if (dmg[b][i].y0 < ay0)
                    ay0 = dmg[b][i].y0;
                if (dmg[b][i].x1 > ax1)
                    ax1 = dmg[b][i].x1;
                if (dmg[b][i].y1 > ay1)
                    ay1 = dmg[b][i].y1;
            }
            dmg[b][0].x0 = (int16_t) ax0;
            dmg[b][0].y0 = (int16_t) ay0;
            dmg[b][0].x1 = (int16_t) ax1;
            dmg[b][0].y1 = (int16_t) ay1;
            dmg_n[b] = 1;
        }
    }
}

/* Mark the whole sprite for all buffers, replacing any finer damage. */
static void dmg_full(void)
{
    for (int b = 0; b < 3; b++) {
        dmg[b][0].x0 = 0;
        dmg[b][0].y0 = 0;
        dmg[b][0].x1 = (int16_t) desktop_spr_w;
        dmg[b][0].y1 = (int16_t) desktop_spr_h;
        dmg_n[b] = 1;
    }
}

/* Allocate and bake every surface before the mode set touches the pipe. The
 * firmware frame stays visible while the 21 MB texture is built instead of
 * leaving a blank native frame on screen. */
static bool gpu_desktop_prepare(uint32_t width, uint32_t height)
{
    uint32_t screen_rows;
    uint32_t tex_h;

    if (desktop_prepared)
        return true;
    if (width == 0 || height == 0)
        return false;

    screen_rows = (height + GPU_FONT_H - 1) / GPU_FONT_H;
    desktop_period_rows = LAYER_PERIOD_SCREENS * screen_rows;
    tex_h = (desktop_period_rows + screen_rows) * GPU_FONT_H;

    if (!gpu_fb_alloc(width, tex_h, &desktop_tex)) {
        kloge("gpu: rain texture allocation failed\n");
        return false;
    }
    layer_tex_build(&desktop_tex, desktop_period_rows, screen_rows);

    if (hw_rain_mode) {
        if (!gpu_fb_alloc(width, height, &desktop_wall)) {
            kloge("gpu: wallpaper primary allocation failed\n");
            hw_rain_mode = false;
        } else {
            const uint32_t *wp = (const uint32_t *) g_wp;

            for (uint32_t y = 0; y < height; y++) {
                const uint32_t *src = wp + (uint64_t) y * width;
                uint32_t *dst = (uint32_t *)((uint8_t *) desktop_wall.obj.cpu_addr
                                             + (uint64_t) y
                                             * desktop_wall.stride);

                for (uint32_t x = 0; x < width; x++) {
                    uint32_t p = src[x];
                    uint32_t r = (p >> 16) & 0xff;
                    uint32_t g = (p >> 8) & 0xff;
                    uint32_t b = p & 0xff;
                    uint32_t l = (r * 77 + g * 150 + b * 29) >> 8;

                    r = (r * 25 + l * 75) * 52 / 10000;
                    g = (g * 25 + l * 75) * 52 / 10000;
                    b = ((b * 25 + l * 75) * 52 / 10000) + 5;
                    if (b > 255)
                        b = 255;
                    dst[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                }
            }
            gpu_flush((const void *) desktop_wall.obj.cpu_addr,
                      (uint64_t) desktop_wall.stride * desktop_wall.height);
        }
        if (g_wp_blur != NULL
            && gpu_fb_alloc(width, height, &prelogin_wall)) {
            for (uint32_t y = 0; y < height; y++) {
                const uint32_t *src = g_wp_blur + (uint64_t) y * width;
                uint32_t *dst = (uint32_t *) ((uint8_t *)
                                              prelogin_wall.obj.cpu_addr
                                              + (uint64_t) y
                                              * prelogin_wall.stride);

                memcpy(dst, src, (size_t) width * 4);
            }
            gpu_flush((const void *) prelogin_wall.obj.cpu_addr,
                      (uint64_t) prelogin_wall.stride * prelogin_wall.height);
        }
    }

    /* Full-width desktop on every generation: the chrome scan-out sprite
     * covers the whole screen and the rain primary shows through the bars and
     * the terminal's translucent background on Gen9. */
    desktop_spr_w = width;
    desktop_spr_h = height;
    if (!gpu_fb_alloc_align(desktop_spr_w, desktop_spr_h, 256,
                           &desktop_sprite)) {
        kloge("gpu: console sprite allocation failed\n");
        return false;
    }
    gpu_flush((const void *)desktop_sprite.obj.cpu_addr,
              (uint64_t)desktop_sprite.stride * desktop_sprite.height);
    /* Allocate the console background early, before the optional buffers, so
     * it always gets GPU address space. Without it the desktop must not take
     * the display, or the terminal would be hidden. */
    if (!gpu_fb_alloc_align(desktop_spr_w, desktop_spr_h, 256,
                           &console_bg))
        kloge("gpu: console background allocation failed\n");
    else
        gpu_flush((const void *)console_bg.obj.cpu_addr,
                  (uint64_t)console_bg.stride * console_bg.height);
    /* Double buffer the scan-out on every generation so the display never
     * scans a buffer while it is being composed. Allocate the console
     * background first (above) so it wins the GPU address space; if the second
     * scan-out buffer does not fit the compositor falls back to the single
     * buffered path below. */
    for (int i = 0; i < 3; i++) {
        if (!gpu_fb_alloc_align(desktop_spr_w, desktop_spr_h, 256,
                               &spr_buf[i])) {
            kloge("gpu: scan-out buffer %d allocation failed\n", i);
            return false;
        }
        gpu_flush((const void *)spr_buf[i].obj.cpu_addr,
                  (uint64_t)spr_buf[i].stride * spr_buf[i].height);
    }

    desktop_width = width;
    desktop_height = height;
    desktop_pos_x = (width - desktop_spr_w) / 2;
    desktop_pos_y = (height - desktop_spr_h) / 2;
    desktop_prepared = true;
    return true;
}

/* Build the frosted wallpaper used as the pre-login desktop seed so the
 * display never flashes the sharp wallpaper while the compositor starts. */
static uint32_t *gpu_wallpaper_blur(const uint32_t *src, int w, int h)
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
            uint64_t sr = 0, sg = 0, sb = 0;
            int cnt = 0;

            if (sx1 > w)
                sx1 = w;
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
                    int sx = dx + k, val;

                    if (sx < 0)
                        sx = 0;
                    if (sx >= dw)
                        sx = dw - 1;
                    val = (int) a[dy * dw + sx];
                    sr += (val >> 16) & 0xff;
                    sg += (val >> 8) & 0xff;
                    sb += val & 0xff;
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
                    int sy = dy + k, val;

                    if (sy < 0)
                        sy = 0;
                    if (sy >= dh)
                        sy = dh - 1;
                    val = (int) b[sy * dw + dx];
                    sr += (val >> 16) & 0xff;
                    sg += (val >> 8) & 0xff;
                    sb += val & 0xff;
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

/* Clear the console surface before its first compose. A transparent seed keeps
 * the initial frame free of a full-screen terminal flash; the rain primary
 * shows through until the console paints its first frame. */
static void seed_console_surface(gfx_fb_t *fb)
{
    if (!hw_rain_mode && g_wp_ready && fb->width == gpu_primary.width
        && fb->height == gpu_primary.height) {
        const uint32_t *wp = g_wp_blur != NULL ? g_wp_blur
            : (const uint32_t *) g_wp;

        for (uint32_t y = 0; y < fb->height; y++)
            memcpy((uint8_t *) fb->obj.cpu_addr + (uint64_t) y * fb->stride,
                   wp + (uint64_t) y * fb->width, (size_t) fb->width * 4);
    } else {
        memset((void *) fb->obj.cpu_addr, 0,
               (size_t) fb->stride * fb->height);
    }
    gpu_flush((const void *) fb->obj.cpu_addr,
              (uint64_t) fb->stride * fb->height);
}

static bool gpu_desktop_commit(void)
{
    uint32_t ctl;

    if (desktop_active)
        return true;
    if (!desktop_prepared
        || gpu_primary.width != desktop_width
        || gpu_primary.height != desktop_height)
        return false;

    /* Never take the display without a console background: otherwise the GPU
     * desktop covers the console and the terminal goes black. Try again (the
     * main loop retries) and leave the firmware/kernel framebuffer in place
     * until it fits. */
    if (console_bg.mem_handle <= 0)
        gpu_fb_alloc_align(desktop_spr_w, desktop_spr_h, 256, &console_bg);
    if (console_bg.mem_handle <= 0)
        return false;

    if (gpu_pci.gen9) {
        if (hw_rain_mode) {
            /* Plane 3 shares hardware with the legacy cursor on Skylake. Keep
             * the cursor disabled and draw it in the compositor so all three
             * planes carry wallpaper, rain and UI. */
            gfx_outd(&gpu_pci, CURACNTR, 0);
            gfx_outd(&gpu_pci, PLANE_BUF_CFG_1A,
                     PLANE_BUF_END(445) | PLANE_BUF_START(0));
            gfx_outd(&gpu_pci, PLANE_BUF_CFG_2A,
                     PLANE_BUF_END(478) | PLANE_BUF_START(446));
            gfx_outd(&gpu_pci, PLANE_BUF_CFG_3A,
                     PLANE_BUF_END(511) | PLANE_BUF_START(479));
        } else {
            gfx_outd(&gpu_pci, PLANE_BUF_CFG_1A,
                     PLANE_BUF_END(445) | PLANE_BUF_START(0));
            gfx_outd(&gpu_pci, CUR_BUF_CFG,
                     PLANE_BUF_END(477) | PLANE_BUF_START(446));
            gfx_outd(&gpu_pci, PLANE_BUF_CFG_2A,
                     PLANE_BUF_END(511) | PLANE_BUF_START(478));
        }
    } else {
        uint32_t wm = HSW_WM0_PRIMARY(0) | HSW_WM0_SPRITE(0x3f)
            | HSW_WM0_CURSOR(0x3f);

        gfx_outd(&gpu_pci, HSW_WM0_PIPE_A, wm);
        gfx_outd(&gpu_pci, HSW_WM1_PIPE_A, wm);
        gfx_outd(&gpu_pci, HSW_WM2_PIPE_A, wm);
        gfx_outd(&gpu_pci, HSW_WM3_PIPE_A, wm);
    }

    uint32_t primary_ctl = gpu_pci.gen9 ? PLANE_CTL_1_A : DSPACNTR;
    uint32_t primary_stride = gpu_pci.gen9 ? PLANE_STRIDE_1_A : DSP_STRIDE(0);
    uint32_t primary_pos = gpu_pci.gen9 ? PLANE_POS_1_A : DSPACNTR + 0x0C;
    uint32_t primary_size = gpu_pci.gen9 ? PLANE_SIZE_1_A : DSPACNTR + 0x10;
    uint32_t primary_surf = gpu_pci.gen9 ? PLANE_SURF_1_A : DSP_SURF(0);
    uint32_t primary_offset = PLANE_OFFSET_1_A;
    uint32_t sprite_ctl = gpu_pci.gen9 ? PLANE_CTL_2_A : HSW_SPR_CTL_A;
    uint32_t sprite_stride = gpu_pci.gen9 ? PLANE_STRIDE_2_A : HSW_SPR_STRIDE_A;
    uint32_t sprite_pos = gpu_pci.gen9 ? PLANE_POS_2_A : HSW_SPR_POS_A;
    uint32_t sprite_size = gpu_pci.gen9 ? PLANE_SIZE_2_A : HSW_SPR_SIZE_A;
    uint32_t sprite_surf = gpu_pci.gen9 ? PLANE_SURF_2_A : HSW_SPR_SURF_A;
    uint32_t sprite_offset = gpu_pci.gen9 ? PLANE_OFFSET_2_A : HSW_SPR_OFFSET_A;
    uint32_t plane_format = gpu_pci.gen9 ? PLANE_CTL_FORMAT_XRGB
        : DISPPLANE_BGRX888;
    uint32_t sprite_format = PLANE_CTL_FORMAT_XRGB;

    ctl = gfx_ind(&gpu_pci, primary_ctl);
    gfx_outd(&gpu_pci, primary_ctl, 0);
    desktop_scroll = desktop_period_rows * GPU_FONT_H;
    desktop_period = desktop_scroll;
    if (hw_rain_mode) {
        /* Plane 1: static wallpaper. Plane 2: hardware-scrolled rain overlay
         * with alpha. Plane 3: UI composite with alpha. */
        for (uint32_t lvl = 0; lvl < 8; lvl++)
            gfx_outd(&gpu_pci, PLANE_WM_1A(lvl),
                     PLANE_WM_EN | PLANE_WM_IGNORE_LINES
                     | PLANE_WM_BLOCKS(32));
        gfx_outd(&gpu_pci, PLANE_WM_TRANS_1A,
                 PLANE_WM_EN | PLANE_WM_IGNORE_LINES | PLANE_WM_BLOCKS(32));
        gfx_outd(&gpu_pci, PLANE_POS_1_A, 0);
        gfx_outd(&gpu_pci, PLANE_SIZE_1_A,
                 (desktop_height - 1) << 16 | (desktop_width - 1));
        gfx_outd(&gpu_pci, PLANE_STRIDE_1_A, desktop_wall.stride / 64);
        gfx_outd(&gpu_pci, PLANE_OFFSET_1_A, 0);
        gfx_outd(&gpu_pci, PLANE_CTL_1_A,
                 PLANE_CTL_ENABLE | PLANE_CTL_FORMAT_XRGB
                 | PLANE_CTL_TILED_LINEAR);
        gfx_outd(&gpu_pci, PLANE_SURF_1_A,
                 (uint32_t) ((!backdrop_visible
                              && prelogin_wall.mem_handle > 0)
                             ? prelogin_wall.obj.gfx_addr
                             : desktop_wall.obj.gfx_addr));

        gfx_outd(&gpu_pci, PLANE_CTL_2_A, 0);
        gfx_outd(&gpu_pci, PS_CTRL_2A, 0);
        gfx_outd(&gpu_pci, PLANE_OFFSET_2_A, desktop_scroll << 16);
        gfx_outd(&gpu_pci, PLANE_POS_2_A, 0);
        gfx_outd(&gpu_pci, PLANE_SIZE_2_A,
                 (desktop_height - 1) << 16 | (desktop_width - 1));
        gfx_outd(&gpu_pci, PLANE_STRIDE_2_A, desktop_tex.stride / 64);
        for (uint32_t lvl = 0; lvl < 8; lvl++)
            gfx_outd(&gpu_pci, PLANE_WM_2A(lvl),
                     PLANE_WM_EN | PLANE_WM_IGNORE_LINES
                     | PLANE_WM_BLOCKS(16));
        gfx_outd(&gpu_pci, PLANE_WM_TRANS_2A,
                 PLANE_WM_EN | PLANE_WM_IGNORE_LINES | PLANE_WM_BLOCKS(16));
        gfx_outd(&gpu_pci, PLANE_CTL_2_A,
                 backdrop_visible
                 ? (PLANE_CTL_ENABLE | plane_format
                    | PLANE_CTL_ALPHA_SW_PREMULTIPLY
                    | PLANE_CTL_TILED_LINEAR) : 0);
        gfx_outd(&gpu_pci, PLANE_SURF_2_A,
                 (uint32_t) desktop_tex.obj.gfx_addr);

        gfx_outd(&gpu_pci, PLANE_CTL_3_A, 0);
        gfx_outd(&gpu_pci, PS_CTRL_3A, 0);
        gfx_outd(&gpu_pci, PLANE_OFFSET_3_A, 0);
        gfx_outd(&gpu_pci, PLANE_POS_3_A, 0);
        gfx_outd(&gpu_pci, PLANE_SIZE_3_A,
                 (desktop_sprite.height - 1) << 16
                 | (desktop_sprite.width - 1));
        gfx_outd(&gpu_pci, PLANE_STRIDE_3_A, desktop_sprite.stride / 64);
        for (uint32_t lvl = 0; lvl < 8; lvl++)
            gfx_outd(&gpu_pci, PLANE_WM_3A(lvl),
                     PLANE_WM_EN | PLANE_WM_IGNORE_LINES
                     | PLANE_WM_BLOCKS(16));
        gfx_outd(&gpu_pci, PLANE_WM_TRANS_3A,
                 PLANE_WM_EN | PLANE_WM_IGNORE_LINES | PLANE_WM_BLOCKS(16));
        gfx_outd(&gpu_pci, PLANE_CTL_3_A,
                 PLANE_CTL_ENABLE | sprite_format
                 | PLANE_CTL_ALPHA_SW_PREMULTIPLY
                 | PLANE_CTL_TILED_LINEAR);
        spr_wr = 0;
        gfx_outd(&gpu_pci, PLANE_SURF_3_A,
                 (uint32_t) spr_buf[0].obj.gfx_addr);
        (void) gfx_ind(&gpu_pci, PLANE_SURF_3_A);
    } else {
        gfx_outd(&gpu_pci, primary_pos, 0);
        gfx_outd(&gpu_pci, primary_size,
                 (desktop_height - 1) << 16 | (desktop_width - 1));
        gfx_outd(&gpu_pci, primary_stride,
                 gpu_pci.gen9 ? desktop_tex.stride / 64 : desktop_tex.stride);
        gfx_outd(&gpu_pci, primary_offset, desktop_scroll << 16);
        if (gpu_pci.gen9) {
            gfx_outd(&gpu_pci, primary_ctl,
                     PLANE_CTL_ENABLE | plane_format | PLANE_CTL_TILED_LINEAR);
            gfx_outd(&gpu_pci, primary_surf, (uint32_t)desktop_tex.obj.gfx_addr);
        } else {
            gfx_outd(&gpu_pci, primary_ctl, 0);
            (void) primary_surf;
            (void) plane_format;
        }

        gfx_outd(&gpu_pci, sprite_ctl, 0);
        if (gpu_pci.gen9)
            gfx_outd(&gpu_pci, PS_CTRL_2A, 0);
        gfx_outd(&gpu_pci, sprite_offset, 0);
        gfx_outd(&gpu_pci, sprite_pos, (desktop_pos_y << 16) | desktop_pos_x);
        gfx_outd(&gpu_pci, sprite_size,
                 (desktop_sprite.height - 1) << 16 | (desktop_sprite.width - 1));
        gfx_outd(&gpu_pci, sprite_stride,
                 gpu_pci.gen9 ? desktop_sprite.stride / 64
                 : desktop_sprite.stride);
        if (gpu_pci.gen9) {
            for (uint32_t lvl = 0; lvl < 8; lvl++)
                gfx_outd(&gpu_pci, PLANE_WM_2A(lvl),
                         PLANE_WM_EN | PLANE_WM_IGNORE_LINES
                         | PLANE_WM_BLOCKS(16));
            gfx_outd(&gpu_pci, PLANE_WM_TRANS_2A,
                     PLANE_WM_EN | PLANE_WM_IGNORE_LINES | PLANE_WM_BLOCKS(16));
        }
        gfx_outd(&gpu_pci, sprite_ctl,
                 PLANE_CTL_ENABLE | sprite_format
                 | (gpu_pci.gen9 ? PLANE_CTL_ALPHA_SW_PREMULTIPLY : 0)
                 | PLANE_CTL_TILED_LINEAR);
        spr_wr = 0;
        gfx_outd(&gpu_pci, sprite_surf, (uint32_t)spr_buf[0].obj.gfx_addr);
        (void)gfx_ind(&gpu_pci, sprite_surf);
    }

    desktop_active = true;

    /* Every buffer needs a full first compose after the mode set. */
    dmg_full();
    desktop_dirty = true;

    /* Keep the first scanned frame dark instead of flashing a white terminal
     * box before the console server draws its first frame. */
    if (console_bg.obj.cpu_addr != NULL)
        seed_console_surface(&console_bg);
    for (int i = 0; i < 3; i++)
        if (spr_buf[i].obj.cpu_addr != NULL)
            seed_console_surface(&spr_buf[i]);

    cursor_desk_x = (int32_t) desktop_spr_w / 2;
    cursor_desk_y = (int32_t) desktop_spr_h / 2;
    if (!hw_rain_mode)
        skl_cursor_set(desktop_pos_x + cursor_desk_x,
                       desktop_pos_y + cursor_desk_y);

    klogi("gpu: desktop %ux%u period %u, console %ux%u at %u,%u\n",
          desktop_width, desktop_height, desktop_period, desktop_spr_w,
          desktop_spr_h, desktop_pos_x, desktop_pos_y);
    return true;
}

static uint64_t mono_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

/* Scroll the rain by wall-clock time at RAIN_PX_PER_SEC. The sub-pixel
 * remainder is carried so the exact rate holds whatever the cadence. Shared by
 * the fallback and the thread; only one is active at a time. */
static uint64_t rain_last_ns;
static uint64_t rain_acc;

static void rain_advance(uint64_t now)
{
    if (rain_last_ns != 0 && now > rain_last_ns && desktop_period > 0) {
        uint64_t speed = hw_rain_mode ? RAIN_PX_PER_SEC_HW : RAIN_PX_PER_SEC;
        uint64_t num = speed * (now - rain_last_ns) + rain_acc;
        uint64_t px = num / 1000000000ull;

        rain_acc = num % 1000000000ull;
        if (px > 0) {
            /* Decrease the offset so the rain falls top to bottom. */
            if ((uint64_t) desktop_scroll >= px) {
                desktop_scroll -= (uint32_t) px;
            } else {
                uint64_t s = (uint64_t) desktop_scroll + desktop_period - px;

                desktop_scroll = (uint32_t) (s % desktop_period);
            }
            if (hw_rain_mode) {
                gfx_outd(&gpu_pci, PLANE_OFFSET_2_A, desktop_scroll << 16);
                gfx_outd(&gpu_pci, PLANE_SURF_2_A,
                         (uint32_t) desktop_tex.obj.gfx_addr);
            } else {
                gfx_outd(&gpu_pci, PLANE_OFFSET_1_A, desktop_scroll << 16);
                gfx_outd(&gpu_pci, gpu_pci.gen9 ? PLANE_SURF_1_A : DSP_SURF(0),
                         (uint32_t) desktop_tex.obj.gfx_addr);
            }
        }
    }
    rain_last_ns = now;
}

/* Fallback path, used only until the rain thread is up. The receive timeout
 * already paces the idle loop, so do not poll the frame counter here. */
static void gpu_desktop_tick(void)
{
    if (!desktop_active)
        return;
    if (!rain_started)
        rain_advance(mono_ns());
}

/* Decoupled rain scroll: wall-clock pixels/second, independent of compose, so
 * a window launch never freezes the characters. */
static void *rain_scroll_thread(void *arg)
{
    (void) arg;

    for (;;) {
        usleep(16000);
        if (desktop_active)
            rain_advance(mono_ns());
    }
    return NULL;
}

static void gpu_console_reply(sys_ipc_msg_t *m, sys_ipc_msg_t *rep)
{
    gfx_fb_t *src = NULL;

    if (desktop_active && console_bg.mem_handle > 0) {
        /* Hand the console its own background buffer. The GPU keeps composing
         * it with the window layer, so a console repaint cannot cover a
         * window. */
        src = &console_bg;
        desktop_dirty = true;
    }

    if (src == NULL || src->mem_handle <= 0) {
        rep->words[0] = (uint64_t)(int64_t)-1;
    } else {
        int64_t dup = sys_handle_dup(src->mem_handle);

        if (dup < 0) {
            rep->words[0] = (uint64_t)(int64_t)-1;
        } else {
            rep->words[0] = 0;
            rep->words[1] = src->width;
            rep->words[2] = src->height;
            rep->words[3] = src->stride;
            rep->words[4] = desktop_active ? 1 : 0;
            rep->xfer[0] = (uint64_t)dup;
            rep->xfer_count = 1;
            klogi("gpu: console surface desktop=%d %ux%u stride %u\n",
                  (int)desktop_active, src->width, src->height, src->stride);
        }
    }

    if (m->xfer[0] != 0) {
        sys_ipc_send((int64_t)m->xfer[0], rep);
        sys_handle_close((int64_t)m->xfer[0]);
    }
}


#define GPU_PRESENT_VADDR  0x90000000UL

static int panel_inside(const struct gpu_panel *p, int x, int y)
{
    if (x < p->x0 || x >= p->x1 || y < p->y0 || y >= p->y1)
        return 0;
    int r = p->rad;

    if (r <= 0)
        return 1;
    int cx = x, cy = y;

    if (x < p->x0 + r)
        cx = p->x0 + r;
    else if (x >= p->x1 - r)
        cx = p->x1 - r - 1;
    if (y < p->y0 + r)
        cy = p->y0 + r;
    else if (y >= p->y1 - r)
        cy = p->y1 - r - 1;
    int dx = x - cx, dy = y - cy;

    return dx * dx + dy * dy <= r * r;
}

static uint32_t gpu_bg_pixel(int x, int y)
{
    if (hw_rain_mode && desktop_wall.mem_handle > 0 && x >= 0 && y >= 0
        && (uint32_t) x < desktop_spr_w && (uint32_t) y < desktop_spr_h)
        return *(const uint32_t *)((const uint8_t *) desktop_wall.obj.cpu_addr
                                   + (uint64_t) y * desktop_wall.stride
                                   + (uint64_t) x * 4) | 0xFF000000u;
    uint32_t rain = 0xFF000000u;

    if (gpu_pci.gen9 && desktop_tex.mem_handle > 0 && desktop_period > 0) {
        uint32_t ty = desktop_scroll + (uint32_t) y;

        if (ty < desktop_tex.height)
            rain = 0xFF000000u
                | (layer_get(&desktop_tex, x, (int) ty) & 0xffffffu);
    }
    if (console_bg.mem_handle <= 0)
        return rain;
    uint32_t cb = *(uint32_t *) ((uint8_t *) console_bg.obj.cpu_addr
                                 + (uint64_t) y * console_bg.stride
                                 + (uint64_t) x * 4);
    uint32_t a = cb >> 24;

    if (!gpu_pci.gen9)
        return 0xFF000000u | (cb & 0xffffffu);
    if (a == 255)
        return cb | 0xFF000000u;
    uint32_t ia = 255 - a;
    uint32_t r = ((cb >> 16) & 0xff)
        + (((rain >> 16) & 0xff) * ia) / 255;
    uint32_t g = ((cb >> 8) & 0xff)
        + (((rain >> 8) & 0xff) * ia) / 255;
    uint32_t b = (cb & 0xff) + ((rain & 0xff) * ia) / 255;

    if (r > 255)
        r = 255;
    if (g > 255)
        g = 255;
    if (b > 255)
        b = 255;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void panel_blur_ensure(int n)
{
    if (n <= panel_blur_cap)
        return;
    uint32_t *a = realloc(panel_blur_a, (size_t) n * 4);
    uint32_t *b = realloc(panel_blur_b, (size_t) n * 4);

    if (a == NULL || b == NULL)
        return;
    panel_blur_a = a;
    panel_blur_b = b;
    panel_blur_cap = n;
}

static void compute_panel_bg(void)
{
    if (gpu_panel_n <= 0 || desktop_spr_w == 0 || desktop_spr_h == 0)
        return;
    size_t need = (size_t) desktop_spr_w * desktop_spr_h * 4;

    if (panel_bg_buf == NULL) {
        panel_bg_buf = malloc(need);
        if (panel_bg_buf == NULL)
            return;
    }
    for (int pi = 0; pi < gpu_panel_n; pi++) {
        struct gpu_panel p = gpu_panels[pi];

        if (p.x0 < 0)
            p.x0 = 0;
        if (p.y0 < 0)
            p.y0 = 0;
        if (p.x1 > (int) desktop_spr_w)
            p.x1 = (int) desktop_spr_w;
        if (p.y1 > (int) desktop_spr_h)
            p.y1 = (int) desktop_spr_h;
        int w = p.x1 - p.x0, h = p.y1 - p.y0;

        if (w < 4 || h < 4)
            continue;
        int dw = (w + 3) / 4, dh = (h + 3) / 4;

        panel_blur_ensure(dw * dh);
        if (panel_blur_a == NULL || panel_blur_b == NULL
            || panel_blur_cap < dw * dh)
            continue;
        uint32_t *a = panel_blur_a;
        uint32_t *b = panel_blur_b;

        for (int dy = 0; dy < dh; dy++) {
            int sy0 = p.y0 + dy * 4, sy1 = sy0 + 4;

            if (sy1 > p.y1)
                sy1 = p.y1;
            for (int dx = 0; dx < dw; dx++) {
                int sx0 = p.x0 + dx * 4, sx1 = sx0 + 4;

                if (sx1 > p.x1)
                    sx1 = p.x1;
                uint32_t sr = 0, sg = 0, sb = 0;
                int cnt = 0;

                for (int sy = sy0; sy < sy1; sy++)
                    for (int sx = sx0; sx < sx1; sx++) {
                        uint32_t v = gpu_bg_pixel(sx, sy);

                        sr += (v >> 16) & 0xff;
                        sg += (v >> 8) & 0xff;
                        sb += v & 0xff;
                        cnt++;
                    }
                if (cnt == 0)
                    cnt = 1;
                a[dy * dw + dx] = 0xFF000000u | ((sr / cnt) << 16)
                    | ((sg / cnt) << 8) | (sb / cnt);
            }
        }
        const int R = 2;

        for (int dy = 0; dy < dh; dy++)
            for (int dx = 0; dx < dw; dx++) {
                uint32_t sr = 0, sg = 0, sb = 0;
                int cnt = 0;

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
                b[dy * dw + dx] = 0xFF000000u | ((sr / cnt) << 16)
                    | ((sg / cnt) << 8) | (sb / cnt);
            }
        for (int dy = 0; dy < dh; dy++)
            for (int dx = 0; dx < dw; dx++) {
                uint32_t sr = 0, sg = 0, sb = 0;
                int cnt = 0;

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
                a[dy * dw + dx] = 0xFF000000u | ((sr / cnt) << 16)
                    | ((sg / cnt) << 8) | (sb / cnt);
            }
        for (int yy = 0; yy < h; yy++)
            for (int xx = 0; xx < w; xx++) {
                int u = ((2 * xx + 1) * dw * 128) / w - 128;
                int v = ((2 * yy + 1) * dh * 128) / h - 128;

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
                int w00 = (256 - fu) * (256 - fv);
                int w10 = fu * (256 - fv);
                int w01 = (256 - fu) * fv;
                int w11 = fu * fv;
                uint32_t r = (((p00 >> 16) & 0xff) * w00
                              + ((p10 >> 16) & 0xff) * w10
                              + ((p01 >> 16) & 0xff) * w01
                              + ((p11 >> 16) & 0xff) * w11) >> 16;
                uint32_t g = (((p00 >> 8) & 0xff) * w00
                              + ((p10 >> 8) & 0xff) * w10
                              + ((p01 >> 8) & 0xff) * w01
                              + ((p11 >> 8) & 0xff) * w11) >> 16;
                uint32_t bl = ((p00 & 0xff) * w00
                               + (p10 & 0xff) * w10
                               + (p01 & 0xff) * w01
                               + (p11 & 0xff) * w11) >> 16;

                panel_bg_buf[(size_t) (p.y0 + yy) * desktop_spr_w
                             + (p.x0 + xx)] = 0xFF000000u | (r << 16)
                    | (g << 8) | bl;
            }
    }
}

/* Premultiplied source over premultiplied destination. */
static uint32_t blend_premul(uint32_t v, uint32_t d)
{
    uint32_t a = v >> 24;

    if (a == 255)
        return v | 0xFF000000u;
    uint32_t da = d >> 24;
    uint32_t ia = 255 - a;
    uint32_t r = ((v >> 16) & 0xff) + (((d >> 16) & 0xff) * ia) / 255;
    uint32_t g = ((v >> 8) & 0xff) + (((d >> 8) & 0xff) * ia) / 255;
    uint32_t b = (v & 0xff) + ((d & 0xff) * ia) / 255;
    uint32_t oa = a + (da * ia) / 255;

    if (r > 255)
        r = 255;
    if (g > 255)
        g = 255;
    if (b > 255)
        b = 255;
    if (oa > 255)
        oa = 255;
    return (oa << 24) | (r << 16) | (g << 8) | b;
}

static void console_bg_rescan(void)
{
    const uint8_t *bg = (const uint8_t *) console_bg.obj.cpu_addr;
    bool clear = true;

    if (bg == NULL || console_bg.mem_handle <= 0) {
        console_bg_transparent = true;
        return;
    }
    for (uint32_t y = 0; y < console_bg.height && clear; y++) {
        const uint32_t *row = (const uint32_t *) (bg + (uint64_t) y
                                                  * console_bg.stride);

        for (uint32_t x = 0; x < console_bg.width; x++)
            if ((row[x] >> 24) != 0) {
                clear = false;
                break;
            }
    }
    console_bg_transparent = clear;
}

/* Restamp the remembered surface over the console sprite. The terminal writes
 * the same surface on every output burst, so this runs once per frame. */
static void compose_rect(uint8_t *dst, uint64_t dstride,
                         int x0, int y0, int x1, int y1)
{
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int) desktop_spr_w)
        x1 = (int) desktop_spr_w;
    if (y1 > (int) desktop_spr_h)
        y1 = (int) desktop_spr_h;
    if (x0 >= x1 || y0 >= y1)
        return;
    int w = x1 - x0;

    if (console_bg_transparent && panel_bg_buf != NULL
        && win_bo[win_active].mem_handle > 0
        && x0 == 0 && y0 == 0 && x1 == (int) desktop_spr_w
        && y1 == (int) desktop_spr_h) {
        const uint8_t *src = (const uint8_t *) win_bo[win_active].obj.cpu_addr;
        uint64_t sstride = win_bo[win_active].stride;

        for (int y = 0; y < y1; y++)
            memcpy(dst + (uint64_t) y * dstride,
                   src + (uint64_t) y * sstride, (size_t) desktop_spr_w * 4);
        for (int pi = 0; pi < gpu_panel_n; pi++) {
            const struct gpu_panel *p = &gpu_panels[pi];
            int px0 = p->x0 < 0 ? 0 : p->x0;
            int py0 = p->y0 < 0 ? 0 : p->y0;
            int px1 = p->x1 > (int) desktop_spr_w ? (int) desktop_spr_w
                : p->x1;
            int py1 = p->y1 > (int) desktop_spr_h ? (int) desktop_spr_h
                : p->y1;

            for (int y = py0; y < py1; y++)
                for (int x = px0; x < px1; x++) {
                    if (!panel_inside(p, x, y))
                        continue;
                    uint32_t *pp = (uint32_t *) (dst + (uint64_t) y * dstride
                                                 + (uint64_t) x * 4);
                    uint32_t base = panel_bg_buf[(size_t) y * desktop_spr_w
                                                 + x];

                    *pp = (*pp >> 24) ? blend_premul(*pp, base) : base;
                }
        }
        gpu_flush(dst, (uint64_t) y1 * dstride);
        return;
    }

    /* Console background under the rect (the rain margins are transparent). */
    if (console_bg.mem_handle > 0) {
        const uint8_t *bg = (const uint8_t *) console_bg.obj.cpu_addr;

        for (int y = y0; y < y1; y++)
            memcpy(dst + (uint64_t) y * dstride + (uint64_t) x0 * 4,
                   bg + (uint64_t) y * console_bg.stride + (uint64_t) x0 * 4,
                   (size_t) w * 4);
    }

    if (gpu_panel_n > 0 && panel_bg_buf != NULL) {
        for (int pi = 0; pi < gpu_panel_n; pi++) {
            const struct gpu_panel *p = &gpu_panels[pi];
            int ix0 = x0 > p->x0 ? x0 : p->x0;
            int iy0 = y0 > p->y0 ? y0 : p->y0;
            int ix1 = x1 < p->x1 ? x1 : p->x1;
            int iy1 = y1 < p->y1 ? y1 : p->y1;

            if (ix0 >= ix1 || iy0 >= iy1)
                continue;
            for (int y = iy0; y < iy1; y++)
                for (int x = ix0; x < ix1; x++) {
                    if (!panel_inside(p, x, y))
                        continue;
                    *(uint32_t *) (dst + (uint64_t) y * dstride
                                   + (uint64_t) x * 4) =
                        panel_bg_buf[(size_t) y * desktop_spr_w + x];
                }
        }
    }

    /* Window layer over the rect. */
    if (win_bo[win_active].mem_handle > 0) {
        const uint8_t *src = (const uint8_t *) win_bo[win_active].obj.cpu_addr;
        uint64_t sstride = win_bo[win_active].stride;

        for (int y = y0; y < y1; y++) {
            uint32_t *d = (uint32_t *) (dst + (uint64_t) y * dstride
                                        + (uint64_t) x0 * 4);
            const uint32_t *s = (const uint32_t *) (src
                                                   + (uint64_t) y * sstride
                                                   + (uint64_t) x0 * 4);

            for (int c = 0; c < w; c++) {
                uint32_t v = s[c];

                if (v >> 24)
                    d[c] = blend_premul(v, d[c]);
            }
        }
    } else if (window_active && present_mapped) {
        int ix0 = x0 > window_x ? x0 : window_x;
        int iy0 = y0 > window_y ? y0 : window_y;
        int ix1 = x1 < window_x + window_w ? x1 : window_x + window_w;
        int iy1 = y1 < window_y + window_h ? y1 : window_y + window_h;

        if (ix0 < ix1 && iy0 < iy1) {
            const uint8_t *src = (const uint8_t *) GPU_PRESENT_VADDR;
            uint64_t sstride = (uint64_t) window_w * 4;

            for (int y = iy0; y < iy1; y++) {
                uint32_t *d = (uint32_t *) (dst + (uint64_t) y * dstride
                                            + (uint64_t) ix0 * 4);
                const uint32_t *s = (const uint32_t *)
                    (src + (uint64_t) (y - window_y) * sstride
                     + (uint64_t) (ix0 - window_x) * 4);

                for (int c = 0; c < ix1 - ix0; c++) {
                    uint32_t v = s[c];

                    if (v >> 24)
                        d[c] = blend_premul(v, d[c]);
                }
            }
        }
    }

    gpu_flush(dst + (uint64_t) y0 * dstride, (uint64_t) (y1 - y0) * dstride);
}

static void gpu_compose_desktop(void)
{
    if (!desktop_active)
        return;

    /* Compose into the oldest of the three buffers, which the display is not
     * scanning and which is not queued for the next flip. Only the damage this
     * buffer accumulated since its last turn is rebuilt. */
    gfx_fb_t *dst_fb = &spr_buf[spr_wr];
    uint8_t *dst = (uint8_t *) dst_fb->obj.cpu_addr;
    uint64_t dstride = dst_fb->stride;
    int n = dmg_n[spr_wr];

    if (gpu_panel_n > 0)
        compute_panel_bg();

    if (n <= 0) {
        /* No damage tracked for this buffer: fall back to a full rebuild so a
         * stale frame can never reach the display. */
        compose_rect(dst, dstride, 0, 0,
                     (int) dst_fb->width, (int) dst_fb->height);
    } else {
        for (int i = 0; i < n; i++)
            compose_rect(dst, dstride, dmg[spr_wr][i].x0, dmg[spr_wr][i].y0,
                         dmg[spr_wr][i].x1, dmg[spr_wr][i].y1);
    }
    dmg_n[spr_wr] = 0;

    /* The buffer is composed and flushed. Arm the plane to it; the display
     * latches the surface at the next vertical blank, and the buffer is three
     * frames old, so no flip ever tears. */
    gfx_outd(&gpu_pci,
             hw_rain_mode ? PLANE_SURF_3_A
             : (gpu_pci.gen9 ? PLANE_SURF_2_A : HSW_SPR_SURF_A),
             (uint32_t) dst_fb->obj.gfx_addr);
    spr_wr = (spr_wr + 1) % 3;
}


/* Record the present buffer bounds. The compose reads the mapped buffer
 * directly, so a present is O(1) and cannot starve the tick or the cursor. */
static void gpu_present_copy(int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (!desktop_active || !present_mapped || w <= 0 || h <= 0 || x < 0 || y < 0)
        return;
    window_x = x;
    window_y = y;
    window_w = w;
    window_h = h;
    window_active = true;
    desktop_dirty = true;
}

/* A new buffer: map it and keep the mapping for reuse. */
static void gpu_present_blit(int64_t memh, int32_t x, int32_t y, int32_t w,
                             int32_t h)
{
    if (!desktop_active || w <= 0 || h <= 0 || x < 0 || y < 0)
        return;
    if (present_mapped) {
        sys_mem_unmap(present_keep, GPU_PRESENT_VADDR);
        sys_handle_close(present_keep);
        present_mapped = false;
        present_keep = 0;
    }
    if (sys_mem_map(memh, GPU_PRESENT_VADDR, 3) != 0) {
        kloge("gpu: present map failed\n");
        return;
    }
    int64_t keep = sys_handle_dup(memh);

    if (keep < 0) {
        sys_mem_unmap(memh, GPU_PRESENT_VADDR);
        return;
    }
    present_keep = keep;
    present_mapped = true;
    gpu_present_copy(x, y, w, h);
}

/* Hand the compositor two GPU-owned window layer buffers. The compositor
 * draws into one and tells the GPU which layer is ready; the GPU never maps
 * an external present buffer. */
static void gpu_window_reply(sys_ipc_msg_t *m, sys_ipc_msg_t *rep)
{
    int64_t d0 = -1, d1 = -1;

    if (desktop_active) {
        for (int i = 0; i < 2; i++)
            if (win_bo[i].mem_handle <= 0)
                gpu_fb_alloc(desktop_sprite.width, desktop_sprite.height,
                             &win_bo[i]);
        if (win_bo[0].mem_handle > 0 && win_bo[1].mem_handle > 0) {
            d0 = sys_handle_dup(win_bo[0].mem_handle);
            d1 = sys_handle_dup(win_bo[1].mem_handle);
        }
        win_active = 0;
        desktop_dirty = true;
    }

    if (d0 < 0 || d1 < 0) {
        if (d0 >= 0)
            sys_handle_close(d0);
        if (d1 >= 0)
            sys_handle_close(d1);
        rep->words[0] = (uint64_t) (int64_t) -1;
    } else {
        rep->words[0] = 0;
        rep->words[1] = win_bo[0].width;
        rep->words[2] = win_bo[0].height;
        rep->words[3] = win_bo[0].stride;
        rep->xfer[0] = (uint64_t) d0;
        rep->xfer[1] = (uint64_t) d1;
        rep->xfer_count = 2;
        klogi("gpu: window surface %ux%u stride %u\n",
              win_bo[0].width, win_bo[0].height, win_bo[0].stride);
    }
    if (m->xfer[0] != 0) {
        sys_ipc_send((int64_t) m->xfer[0], rep);
        sys_handle_close((int64_t) m->xfer[0]);
    }
}

static void ack_window(void)
{
    if (ack_window_ep != 0) {
        sys_ipc_msg_t r;

        memset(&r, 0, sizeof(r));
        r.words[0] = 0;
        sys_ipc_send(ack_window_ep, &r);
        sys_handle_close(ack_window_ep);
        ack_window_ep = 0;
    }
}

static void gpu_serve(sys_ipc_msg_t *m)
{
    sys_ipc_msg_t rep;

    memset(&rep, 0, sizeof(rep));
    rep.tag = m->tag;

    if (m->tag == GPU_PRESENT) {
        gpu_present_blit((int64_t) m->xfer[0], (int32_t) m->words[0],
                         (int32_t) m->words[1], (int32_t) m->words[2],
                         (int32_t) m->words[3]);
        dmg_add((int) m->words[0], (int) m->words[1],
                (int) (m->words[0] + m->words[2]),
                (int) (m->words[1] + m->words[3]));
        if (m->xfer[0] != 0)
            sys_handle_close((int64_t) m->xfer[0]);
        return;
    }
    if (m->tag == GPU_PRESENT_REUSE) {
        gpu_present_copy((int32_t) m->words[0], (int32_t) m->words[1],
                         (int32_t) m->words[2], (int32_t) m->words[3]);
        dmg_add((int) m->words[0], (int) m->words[1],
                (int) (m->words[0] + m->words[2]),
                (int) (m->words[1] + m->words[3]));
        return;
    }
    if (m->tag == GPU_CONSOLE_FLUSH) {
        /* The console hands no rect, so rebuild the whole sprite this loop. */
        console_bg_rescan();
        dmg_full();
        desktop_dirty = true;
        return;
    }
    if (m->tag == GPU_CURSOR_POS) {
        if (hw_rain_mode)
            return;
        int32_t x = (int32_t) (int64_t) m->words[0];
        int32_t y = (int32_t) (int64_t) m->words[1];
        int32_t mw = desktop_active ? (int32_t) desktop_spr_w
            : (int32_t) gpu_primary.width;
        int32_t mh = desktop_active ? (int32_t) desktop_spr_h
            : (int32_t) gpu_primary.height;

        if (x < 0)
            x = 0;
        if (x > mw - 1)
            x = mw - 1;
        if (y < 0)
            y = 0;
        if (y > mh - 1)
            y = mh - 1;
        cursor_abs_driven = true;
        cursor_desk_x = x;
        cursor_desk_y = y;
        skl_cursor_show();
        if (desktop_active)
            skl_cursor_set((int32_t) desktop_pos_x + x,
                           (int32_t) desktop_pos_y + y);
        else
            skl_cursor_set(x, y);
        return;
    }
    if (m->tag == GPU_CURSOR_MOVE) {
        if (hw_rain_mode)
            return;
        int32_t dx = (int32_t) (int64_t) m->words[0];
        int32_t dy = (int32_t) (int64_t) m->words[1];

        skl_cursor_show();
        if (cursor_abs_driven)
            return;
        if (desktop_active) {
            cursor_desk_x += dx;
            cursor_desk_y += dy;
            if (cursor_desk_x < 0)
                cursor_desk_x = 0;
            if (cursor_desk_x > (int32_t) desktop_spr_w - 1)
                cursor_desk_x = (int32_t) desktop_spr_w - 1;
            if (cursor_desk_y < 0)
                cursor_desk_y = 0;
            if (cursor_desk_y > (int32_t) desktop_spr_h - 1)
                cursor_desk_y = (int32_t) desktop_spr_h - 1;
            skl_cursor_set(desktop_pos_x + cursor_desk_x,
                           desktop_pos_y + cursor_desk_y);
        } else {
            skl_cursor_move(dx, dy);
        }
        return;
    }
    if (m->tag == GPU_CURSOR_SHAPE) {
        if (hw_rain_mode)
            return;
        skl_cursor_set_shape((int) (int64_t) m->words[0]);
        return;
    }
    if (m->tag == GPU_PANELS) {
        int n = (int) m->words[0];

        if (n < 0)
            n = 0;
        if (n > GPU_PANEL_MAX)
            n = GPU_PANEL_MAX;
        int changed = n != gpu_panel_n;

        for (int i = 0; i < n; i++) {
            uint64_t v = m->words[1 + i];
            struct gpu_panel p;

            p.x0 = (int) (v & 0xfff);
            p.y0 = (int) ((v >> 12) & 0xfff);
            p.x1 = (int) ((v >> 24) & 0xfff);
            p.y1 = (int) ((v >> 36) & 0xfff);
            p.rad = (int) ((v >> 48) & 0xf);
            if (p.x0 != gpu_panels[i].x0 || p.y0 != gpu_panels[i].y0
                || p.x1 != gpu_panels[i].x1 || p.y1 != gpu_panels[i].y1
                || p.rad != gpu_panels[i].rad)
                changed = 1;
            gpu_panels[i] = p;
        }
        gpu_panel_n = n;
        if (changed) {
            for (int i = 0; i < n; i++)
                dmg_add(gpu_panels[i].x0, gpu_panels[i].y0,
                        gpu_panels[i].x1, gpu_panels[i].y1);
            desktop_dirty = true;
        }
        return;
    }
    if (m->tag == GPU_BACKDROP) {
        bool show = (m->words[0] != 0);

        if (show != backdrop_visible) {
            backdrop_visible = show;
            if (desktop_active && hw_rain_mode) {
                gfx_fb_t *wall = (show || prelogin_wall.mem_handle <= 0)
                    ? &desktop_wall : &prelogin_wall;

                gfx_outd(&gpu_pci, PLANE_CTL_1_A,
                         PLANE_CTL_ENABLE | PLANE_CTL_FORMAT_XRGB
                         | PLANE_CTL_TILED_LINEAR);
                gfx_outd(&gpu_pci, PLANE_SURF_1_A,
                         (uint32_t) wall->obj.gfx_addr);
                gfx_outd(&gpu_pci, PLANE_CTL_2_A,
                         show ? (PLANE_CTL_ENABLE | PLANE_CTL_FORMAT_XRGB
                                 | PLANE_CTL_ALPHA_SW_PREMULTIPLY
                                 | PLANE_CTL_TILED_LINEAR) : 0);
                (void) gfx_ind(&gpu_pci, PLANE_SURF_2_A);
                desktop_dirty = true;
            }
        }
        return;
    }
    if (m->tag == GPU_WINDOW_SURFACE) {
        gpu_window_reply(m, &rep);
        return;
    }
    if (m->tag == GPU_WINDOW_FRAME) {
        int32_t idx = (int32_t) (int64_t) m->words[0];

        if ((idx == 0 || idx == 1) && win_bo[idx].mem_handle > 0) {
            win_active = idx;
            if (ack_window_ep != 0)
                sys_handle_close(ack_window_ep);
            ack_window_ep = (int64_t) m->xfer[0];
            m->xfer[0] = 0;
            /* The presenter packs up to five damage rects into words[1..5],
             * 16 bits per coordinate. No rect means rebuild the whole sprite. */
            bool any = false;

            for (int wi = 1; wi < 6; wi++) {
                uint64_t rw = m->words[wi];

                if (rw == 0)
                    continue;
                dmg_add((int) (rw & 0xffff),
                        (int) ((rw >> 16) & 0xffff),
                        (int) ((rw >> 32) & 0xffff),
                        (int) ((rw >> 48) & 0xffff));
                any = true;
            }
            if (!any)
                dmg_full();
            desktop_dirty = true;
        } else if (m->xfer[0] != 0) {
            rep.words[0] = (uint64_t) (int64_t) -1;
            sys_ipc_send((int64_t) m->xfer[0], &rep);
            sys_handle_close((int64_t) m->xfer[0]);
        }
        return;
    }
    if (m->tag == GPU_CONSOLE_SURFACE) {
        gpu_console_reply(m, &rep);
        return;
    }
    if (m->tag == GPU_INFO) {
        /* Report the composited desktop (the console sprite) size: the
         * compositor draws into this sprite and the cursor is centred here. */
        uint32_t iw = desktop_active ? desktop_sprite.width : gpu_primary.width;
        uint32_t ih = desktop_active ? desktop_sprite.height : gpu_primary.height;

        rep.words[0] = 0;
        rep.words[1] = iw;
        rep.words[2] = ih;
        rep.words[3] = hw_rain_mode ? 1 : 0;
        if (m->xfer[0] != 0) {
            sys_ipc_send((int64_t) m->xfer[0], &rep);
            sys_handle_close((int64_t) m->xfer[0]);
        }
        return;
    }
}

int main(void)
{
    bootinfo_t bi;

    while (sys_bootinfo(&bi) < 0 || bi.magic != BOOTINFO_MAGIC)
        ;

    gpu_log("gpu: bootinfo mmio 0x%lx/0x%lx aperture 0x%lx/0x%lx gtt 0x%lx/0x%lx\n",
            (unsigned long)bi.gpu_mmio_vaddr, (unsigned long)bi.gpu_mmio_size,
            (unsigned long)bi.gpu_aperture_vaddr,
            (unsigned long)bi.gpu_aperture_size,
            (unsigned long)bi.gpu_gtt_offset,
            (unsigned long)bi.gpu_gtt_size);

    if (!gpu_init(&bi))
        return 1;

    gpu_log("gpu: init stolen 0x%lx base 0x%lx shared 0x%lx/0x%lx\n",
            (unsigned long)bi.gpu_stolen_size,
            (unsigned long)bi.gpu_stolen_base,
            (unsigned long)gpu_mgr.shared.base,
            (unsigned long)gpu_mgr.shared.top);

    if (!bi.gpu_display_ready) {
        kloge("gpu: kernel display bootstrap did not switch the panel\n");
        return 1;
    }

    uint32_t disp_w = (uint32_t)bi.gpu_boot_fb_width;
    uint32_t disp_h = (uint32_t)bi.gpu_boot_fb_height;
    uint32_t disp_pitch = (uint32_t)bi.gpu_boot_fb_pitch;

    if (bi.initrd_vaddr != 0) {
        const uint8_t *id = NULL;
        uint64_t il = 0;
        char wp_path[96];

        snprintf(wp_path, sizeof(wp_path),
                 "/usr/share/wallpapers/wallpaper-galaxy-%ux%u.argb",
                 (unsigned) disp_w, (unsigned) disp_h);
        if (ustar_find((const void *) (uintptr_t) bi.initrd_vaddr,
                       bi.initrd_size, wp_path, &id, &il)) {
            g_wp = id;
            g_wp_sz = il;
        }
    }
    g_wp_ready = (g_wp != NULL
                  && g_wp_sz == (uint64_t) disp_w * (uint64_t) disp_h * 4);
    if (g_wp_ready)
        g_wp_blur = gpu_wallpaper_blur((const uint32_t *) g_wp,
                                       (int) disp_w, (int) disp_h);
    hw_rain_mode = gpu_pci.gen9 && g_wp_ready;
    (void)gpu_desktop_prepare(disp_w, disp_h);

    gpu_primary.width = disp_w;
    gpu_primary.height = disp_h;
    gpu_primary.stride = disp_pitch;

    if (!hw_rain_mode
        && skl_cursor_init(&gpu_pci, &gpu_mgr, &gpu_gtt,
                           gpu_primary.width, gpu_primary.height)) {
        skl_cursor_set((int32_t)gpu_primary.width / 2,
                       (int32_t)gpu_primary.height / 2);
        /* Firmware leaves CURACNTR disabled on Haswell/Broadwell. The cursor
         * must be enabled at boot, not on the first pointer report. */
        skl_cursor_show();
    }

    (void)gpu_desktop_commit();

    for (;;) {
        sys_ipc_msg_t m;

        /* Block for the first message, then drain the rest of the batch. A
         * burst of pointer moves and presents is handled before the single
         * compose below, so the cursor does not wait behind one compose per
         * message. */
        if (sys_ipc_recv_timeout((int64_t)bi.service_ep, &m, 16) == 0) {
            int n = 0;

            do {
                gpu_serve(&m);
            } while (++n < 64
                     && sys_ipc_recv_timeout((int64_t)bi.service_ep, &m, 0) == 0);
        }
        if (!desktop_active && desktop_prepared)
            (void)gpu_desktop_commit();
        if (desktop_active && !rain_started) {
            pthread_t th;

            if (pthread_create(&th, NULL, rain_scroll_thread, NULL) == 0) {
                pthread_detach(th);
                rain_started = true;
            }
        }
        /* Panel backdrops rebuild on compositor presents, which already carry
         * the panel damage rectangles. Do not rotate the sprite buffers every
         * frame while the desktop is idle: cyclic flips across buffers with a
         * stale region flicker on Skylake. */
        /* Compose at most once per display frame so the triple buffer rotates
         * one step per flip; two composes between flips would move the write
         * pointer onto a buffer the display may still scan. */
        if (desktop_dirty && desktop_active) {
            uint32_t fr = gfx_pipe_frame();

            if (fr != compose_frame) {
                gpu_compose_desktop();
                desktop_dirty = false;
                compose_frame = fr;
                ack_window();
            }
        } else if (desktop_dirty) {
            desktop_dirty = false;
            ack_window();
        }
        if (desktop_active)
            gpu_desktop_tick();
    }
}
