/**-----------------------------------------------------------------------------

 @file    gpu_cursor.c
 @brief   Hardware cursor surface for the userspace GPU server

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <gpu/gfx.h>
#include <gpu_reg.h>
#include <gpu/gpu_log.h>
#include <cursor_images.h>

/* 64x64 ARGB cursor surface. The tip is the hotspot at (x, y). */
#define CURSOR_SIZE     64
#define CURSOR_SLOT     (CURSOR_SIZE * CURSOR_SIZE * 4)

static struct {
    gfx_pci_t *pci;
    gfx_object_t obj;
    uint32_t width;
    uint32_t height;
    int32_t x;
    int32_t y;
    int32_t hot_x;
    int32_t hot_y;
    int32_t shape;
    uint32_t slot;
    bool ready;
    bool visible;
} cursor = { 0 };

/* Copy the selected cursor bitmap into the top-left of the 64x64 ARGB
 * surface. */
static void cursor_draw(volatile uint8_t * base, int shape)
{
    const struct cursor_bitmap *bm = &cursor_bitmaps[shape];

    memset((void *) base, 0, CURSOR_SLOT);
    for (int y = 0; y < bm->h; y++) {
        volatile uint32_t *row =
            (volatile uint32_t *) (base + (uint64_t) y * CURSOR_SIZE * 4);

        for (int x = 0; x < bm->w; x++)
            row[x] = bm->px[y * bm->w + x];
    }
}

static uint32_t cursor_pos(int32_t x, int32_t y)
{
    uint32_t pos = 0;

    if (x < 0) {
        pos |= CURSOR_POS_SIGN_X;
        x = -x;
    }
    if (y < 0) {
        pos |= CURSOR_POS_SIGN_Y;
        y = -y;
    }
    return pos | ((uint32_t) x & CURSOR_POS_X_MASK)
        | (((uint32_t) y & CURSOR_POS_Y_MASK) << CURSOR_POS_Y_SHIFT);
}

static uint32_t cursor_base(void)
{
    return (uint32_t) cursor.obj.gfx_addr + cursor.slot * CURSOR_SLOT;
}

bool skl_cursor_init(gfx_pci_t * pci, gfx_mem_manager_t * mgr, gfx_gtt_t * gtt,
                     uint32_t width, uint32_t height)
{
    uint32_t size = CURSOR_SLOT * 2;

    if (cursor.ready)
        return true;

    if (!gfx_alloc(mgr, gtt, &cursor.obj, size, 64)) {
        kloge("GFX: cursor: allocation (%u bytes) failed\n", size);
        return false;
    }

    cursor.shape = CURSOR_ARROW;
    cursor.slot = 0;
    cursor.hot_x = cursor_bitmaps[CURSOR_ARROW].hot_x;
    cursor.hot_y = cursor_bitmaps[CURSOR_ARROW].hot_y;
    cursor_draw((volatile uint8_t *) cursor.obj.cpu_addr, cursor.shape);
    gpu_flush((const void *)cursor.obj.cpu_addr, CURSOR_SLOT);

    cursor.pci = pci;
    cursor.width = width;
    cursor.height = height;
    cursor.x = (int32_t) width / 2;
    cursor.y = (int32_t) height / 2;

    if (pci->gen9) {
        /* A small data-buffer allocation and watermark so the cursor fetch is
         * not starved; the primary plane uses blocks 0..445. */
        gfx_outd(pci, CUR_BUF_CFG, PLANE_BUF_END(477) | PLANE_BUF_START(446));
        for (uint32_t lvl = 0; lvl < 8; lvl++)
            gfx_outd(pci, CUR_WM_0 + lvl * 4,
                     PLANE_WM_EN | PLANE_WM_IGNORE_LINES
                     | PLANE_WM_BLOCKS(32));
        gfx_outd(pci, CUR_WM_TRANS,
                 PLANE_WM_EN | PLANE_WM_IGNORE_LINES | PLANE_WM_BLOCKS(32));
    }

    /* Square 64x64 ARGB: FBC off, keep the plane disabled until the first
     * pointer report, then position and base. */
    gfx_outd(pci, CUR_FBC_CTL_A, 0);
    gfx_outd(pci, CURACNTR, 0);
    gfx_outd(pci, CURAPOS,
             cursor_pos(cursor.x - cursor.hot_x, cursor.y - cursor.hot_y));
    gfx_outd(pci, CURABASE, cursor_base());

    cursor.ready = true;
    cursor.visible = false;
    klogi("GFX: cursor: 64x64 ARGB at %d,%d (gpu 0x%08x)\n", cursor.x,
          cursor.y, (uint32_t) cursor.obj.gfx_addr);
    return true;
}

void skl_cursor_show(void)
{
    if (!cursor.ready || cursor.visible)
        return;
    cursor.visible = true;
    gfx_outd(cursor.pci, CURACNTR, CURSOR_MODE_64_ARGB_AX);
    gfx_outd(cursor.pci, CURAPOS,
             cursor_pos(cursor.x - cursor.hot_x, cursor.y - cursor.hot_y));
    gfx_outd(cursor.pci, CURABASE, cursor_base());
}

void skl_cursor_set(int32_t x, int32_t y)
{
    if (!cursor.ready)
        return;

    if (x < 0)
        x = 0;
    else if (x > (int32_t) cursor.width - 1)
        x = (int32_t) cursor.width - 1;
    if (y < 0)
        y = 0;
    else if (y > (int32_t) cursor.height - 1)
        y = (int32_t) cursor.height - 1;

    cursor.x = x;
    cursor.y = y;

    /* CURPOS then CURBASE: the base write arms the update. (x, y) is the
     * hotspot, so the surface top-left is offset by it. */
    gfx_outd(cursor.pci, CURAPOS,
             cursor_pos(cursor.x - cursor.hot_x, cursor.y - cursor.hot_y));
    gfx_outd(cursor.pci, CURABASE, cursor_base());
}

void skl_cursor_move(int32_t dx, int32_t dy)
{
    skl_cursor_set(cursor.x + dx, cursor.y + dy);
}

void skl_cursor_set_shape(int shape)
{
    if (!cursor.ready)
        return;
    if (shape < 0 || shape >= CURSOR_SHAPE_COUNT)
        shape = CURSOR_ARROW;
    if (shape == cursor.shape)
        return;
    cursor.shape = shape;
    cursor.slot ^= 1;
    cursor.hot_x = cursor_bitmaps[shape].hot_x;
    cursor.hot_y = cursor_bitmaps[shape].hot_y;
    volatile uint8_t *base = (volatile uint8_t *) cursor.obj.cpu_addr
        + cursor.slot * CURSOR_SLOT;

    cursor_draw(base, shape);
    gpu_flush((const void *)base, CURSOR_SLOT);
    skl_cursor_set(cursor.x, cursor.y);
}
