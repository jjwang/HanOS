/**-----------------------------------------------------------------------------

 @file    ext2.c
 @brief   Userspace ext2 server

 @details
 @verbatim

   An ext2 client of the block server. It mounts partition index 1 through
   BLOCK_GET_PART, reads the superblock, the block group descriptors and the
   inode table, and serves OPEN / READ / READDIR / STAT / CLOSE / SEEK. The
   write path covers CREATE, WRITE, TRUNC and UNLINK. Names keep their case;
   each inode carries a mode and an owner. It parses the direct and the single,
   double and triple indirect block maps.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <bootinfo.h>
#include <protocol.h>
#include <string.h>
#include <stdlib.h>
#include <sysfunc.h>
#include <time.h>

/* Emit a diagnostic line on the serial port (the console is the framebuffer). */
static void dbg(const char *fmt, ...)
{
    char b[192];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0)
        sys_serial_write(b, (uint64_t) n < sizeof(b) ? (uint64_t) n :
                         (uint64_t) (sizeof(b) - 1));
}

#define SEC                 512
#define EXT2_BLK_ADDR       0x20000000  /* request memory-object mapping */
#define EXT2_BLKBUF_ADDR    0x30000000  /* block bounce memory-object mapping */
#define EXT2_REQ_ADDR       0x21000000  /* request/result buffer mapping */
#define EXT2_DATA_OFF       EXT2_IO_DATA_OFF
#define EXT2_DATA_MAX       (EXT2_IO_BUF_SIZE - EXT2_IO_DATA_OFF)
#define EXT2_PART_INDEX     1
#define EXT2_ROOT_INO       2
#define EXT2_FD_INIT        32
#define EXT2_MAX_GROUPS     128

static bootinfo_t bi;

static uint32_t blk_size;
static uint32_t inodes_per_group;
static uint32_t inode_count;
static uint32_t inode_size;
static uint32_t first_data_block;
static uint32_t part_lba;
static bool mounted;

static uint8_t gdt[EXT2_MAX_GROUPS * 32];
static uint8_t blk[4096];       /* one filesystem block */
static uint8_t ind[4096];       /* one indirect block */
static uint32_t ind_cached;     /* block address held in `ind`, 0 means none */
static uint8_t rrun[64 * 1024]; /* coalesced contiguous run buffer */

/* Write-path state. */
static uint8_t sb[1024];        /* superblock copy */
static uint32_t blocks_count;
static uint32_t blocks_per_group;
static uint32_t groups;
static uint32_t alloc_hint;     /* last allocated block, for a cheap search */
static uint32_t bbmp_group = 0xffffffff;        /* cached block bitmap */
static uint8_t bbmp[4096];
static uint32_t ibmp_group = 0xffffffff;        /* cached inode bitmap */
static uint8_t ibmp[4096];
static bool bbmp_dirty, ibmp_dirty, gdt_dirty, sb_dirty;

static void wr16(uint8_t * p, uint16_t v)
{
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
}

static void wr32(uint8_t * p, uint32_t v)
{
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
    p[2] = (uint8_t) (v >> 16);
    p[3] = (uint8_t) (v >> 24);
}

static uint16_t rd16(const uint8_t * p)
{
    return (uint16_t) p[0] | ((uint16_t) p[1] << 8);
}

static uint32_t rd32(const uint8_t * p)
{
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8)
        | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

/* Read `count` sectors starting at an absolute LBA through the block server. */
static int32_t blk_read(uint32_t lba, uint8_t count, uint8_t *dst)
{
    int32_t rc = blk_client_read((int64_t) bi.block_ep, lba, count, dst,
                                 EXT2_BLKBUF_ADDR);

    if (rc != 0)
        dbg("ext2: blk_read lba %u cnt %u rc %d\n", lba, count, (int) rc);
    return rc;
}

/* Ask the block server for a partition's LBA range. */
static int32_t blk_get_part(uint32_t idx, uint32_t *start, uint32_t *count)
{
    int64_t reply = sys_ep_create();
    if (reply < 0)
        return -1;

    int64_t reply_send = sys_handle_dup(reply);
    if (reply_send < 0) {
        sys_handle_close(reply);
        return -1;
    }

    sys_ipc_msg_t m;
    memset(&m, 0, sizeof(m));
    m.tag = BLOCK_GET_PART;
    m.words[0] = idx;
    m.xfer[0] = reply_send;
    m.xfer_count = 1;

    if (sys_ipc_send((int64_t) bi.block_ep, &m) != 0) {
        sys_handle_close(reply_send);
        sys_handle_close(reply);
        return -1;
    }
    sys_handle_close(reply_send);

    sys_ipc_msg_t rep;
    int32_t rc = -1;
    if (sys_ipc_recv_timeout(reply, &rep, 2000) == 0
        && (int64_t) rep.words[0] == 0) {
        *start = (uint32_t) rep.words[1];
        *count = (uint32_t) rep.words[2];
        rc = 0;
    }

    sys_handle_close(reply);
    return rc;
}

static void mount(void)
{
    uint32_t start = 0, count = 0;

    if (blk_get_part(EXT2_PART_INDEX, &start, &count) != 0)
        return;
    part_lba = start;

    /* The superblock sits at byte offset 1024 within the volume. */
    if (blk_read(part_lba + 1024 / SEC, 2, sb) != 0)
        return;
    if (rd16(sb + 56) != 0xEF53)
        return;

    inode_count = rd32(sb + 0);
    blocks_count = rd32(sb + 4);
    blocks_per_group = rd32(sb + 32);
    inodes_per_group = rd32(sb + 40);
    inode_size = rd16(sb + 88);
    if (inode_size == 0)
        inode_size = 128;
    blk_size = 1024u << rd32(sb + 24);
    first_data_block = rd32(sb + 20);
    if (blk_size < 1024 || blk_size > 4096)
        return;

    uint32_t sectors_per_block = blk_size / SEC;

    /* Block group descriptor table: block 2 for a 1 KiB block size, else 1. */
    uint32_t gdt_block = (blk_size == 1024) ? 2 : 1;

    groups = (blocks_count - first_data_block + blocks_per_group - 1)
        / blocks_per_group;

    if (groups > EXT2_MAX_GROUPS)
        groups = EXT2_MAX_GROUPS;

    uint32_t gdt_bytes = groups * 32;
    uint32_t done = 0;

    for (uint32_t b = 0; done < gdt_bytes; b++) {
        uint32_t chunk = blk_size;

        if (blk_read(part_lba + (gdt_block + b) * sectors_per_block,
                     (uint8_t) sectors_per_block, blk) != 0)
            return;
        if (chunk > gdt_bytes - done)
            chunk = gdt_bytes - done;
        memcpy(gdt + done, blk, chunk);
        done += chunk;
    }

    mounted = true;
}

#define BLOCK_CACHE_ENTRIES 256

static int32_t blk_write(uint32_t lba, uint8_t count, const uint8_t *src);

static struct {
    bool used;
    bool dirty;
    uint32_t block;
    uint8_t data[4096];
} block_cache[BLOCK_CACHE_ENTRIES];
static uint32_t block_cache_next;

static void block_cache_discard(uint32_t block)
{
    for (uint32_t i = 0; i < BLOCK_CACHE_ENTRIES; i++)
        if (block_cache[i].used && block_cache[i].block == block) {
            block_cache[i].used = false;
            block_cache[i].dirty = false;
            return;
        }
}

static int32_t block_cache_flush_index(uint32_t idx)
{
    if (!block_cache[idx].used || !block_cache[idx].dirty)
        return 0;
    if (blk_write(part_lba + (uint64_t) block_cache[idx].block *
                  (blk_size / SEC), (uint8_t) (blk_size / SEC),
                  block_cache[idx].data) != 0)
        return -1;
    block_cache[idx].dirty = false;
    return 0;
}

static int32_t read_block(uint32_t block, uint8_t *dst)
{
    for (uint32_t i = 0; i < BLOCK_CACHE_ENTRIES; i++)
        if (block_cache[i].used && block_cache[i].block == block) {
            memcpy(dst, block_cache[i].data, blk_size);
            return 0;
        }

    if (blk_read(part_lba + (uint64_t) block * (blk_size / SEC),
                 (uint8_t) (blk_size / SEC), dst) != 0)
        return -1;

    uint32_t idx = block_cache_next++ % BLOCK_CACHE_ENTRIES;

    if (block_cache_flush_index(idx) != 0)
        return -1;
    block_cache[idx].used = true;
    block_cache[idx].dirty = false;
    block_cache[idx].block = block;
    memcpy(block_cache[idx].data, dst, blk_size);
    return 0;
}

/* Read one indirect block into `ind`, skipping the read when the same block is
 * already there. A sequential walk of a single-indirect file hits this cache
 * for every block, which removes one block read per data block. */
static int32_t read_ind(uint32_t block)
{
    if (block == ind_cached)
        return 0;
    if (read_block(block, ind) != 0)
        return -1;
    ind_cached = block;
    return 0;
}

#define INODE_BLK_CACHE_ENTRIES 16

static struct {
    bool used;
    uint32_t block;
    uint8_t data[4096];
} inode_blk_cache[INODE_BLK_CACHE_ENTRIES];
static uint32_t inode_blk_next;

static void inode_blk_clear(void)
{
    memset(inode_blk_cache, 0, sizeof(inode_blk_cache));
    inode_blk_next = 0;
}

static const uint8_t *inode_blk_get(uint32_t block)
{
    for (uint32_t i = 0; i < INODE_BLK_CACHE_ENTRIES; i++)
        if (inode_blk_cache[i].used && inode_blk_cache[i].block == block)
            return inode_blk_cache[i].data;

    uint32_t idx = inode_blk_next++ % INODE_BLK_CACHE_ENTRIES;

    if (read_block(block, inode_blk_cache[idx].data) != 0)
        return NULL;
    inode_blk_cache[idx].used = true;
    inode_blk_cache[idx].block = block;
    return inode_blk_cache[idx].data;
}

static int32_t inode_read(uint32_t n, uint8_t *out)
{
    if (n == 0 || n > inode_count)
        return -1;

    uint32_t group = (n - 1) / inodes_per_group;
    uint32_t index = (n - 1) % inodes_per_group;
    uint32_t table = rd32(gdt + (uint64_t) group * 32 + 8);
    uint64_t off = (uint64_t) table * blk_size + (uint64_t) index * inode_size;
    uint32_t block = (uint32_t) (off / blk_size);
    uint32_t boff = (uint32_t) (off % blk_size);

    const uint8_t *src = inode_blk_get(block);

    if (src == NULL)
        return -1;
    if (boff + inode_size <= blk_size) {
        memcpy(out, src + boff, inode_size);
    } else {
        uint32_t first = blk_size - boff;

        memcpy(out, src + boff, first);
        src = inode_blk_get(block + 1);
        if (src == NULL)
            return -1;
        memcpy(out + first, src, inode_size - first);
    }
    return 0;
}

static uint32_t block_map(const uint8_t * inode, uint32_t lbn)
{
    uint32_t per = blk_size / 4;

    if (lbn < 12)
        return rd32(inode + 40 + lbn * 4);

    lbn -= 12;
    if (lbn < per) {
        uint32_t a = rd32(inode + 40 + 12 * 4);

        if (a == 0 || read_ind(a) != 0)
            return 0;
        return rd32(ind + lbn * 4);
    }

    lbn -= per;
    if (lbn < per * per) {
        uint32_t a = rd32(inode + 40 + 13 * 4);

        if (a == 0 || read_ind(a) != 0)
            return 0;
        uint32_t b = rd32(ind + (lbn / per) * 4);

        if (b == 0 || read_ind(b) != 0)
            return 0;
        return rd32(ind + (lbn % per) * 4);
    }

    lbn -= per * per;
    uint32_t a = rd32(inode + 40 + 14 * 4);

    if (a == 0 || read_ind(a) != 0)
        return 0;
    uint32_t b = rd32(ind + (lbn / (per * per)) * 4);

    if (b == 0 || read_ind(b) != 0)
        return 0;
    uint32_t c = rd32(ind + ((lbn / per) % per) * 4);

    if (c == 0 || read_ind(c) != 0)
        return 0;
    return rd32(ind + (lbn % per) * 4);
}

static uint64_t file_read(const uint8_t * inode, uint64_t off, uint64_t len,
                          uint8_t *dst)
{
    uint32_t size = rd32(inode + 4);

    if (off >= size)
        return 0;
    if (off + len > size)
        len = size - off;

    uint64_t done = 0;

    while (done < len) {
        uint32_t lbn = (uint32_t) ((off + done) / blk_size);
        uint32_t boff = (uint32_t) ((off + done) % blk_size);
        uint32_t chunk = blk_size - boff;
        uint32_t pblk;

        if (chunk > len - done)
            chunk = (uint32_t) (len - done);

        pblk = block_map(inode, lbn);
        if (pblk == 0) {
            memset(dst + done, 0, chunk);
            done += chunk;
            continue;
        }

        /* A block-aligned position lets us read a physically contiguous run in
         * one block-server call instead of one call per block. */
        if (boff == 0 && len - done >= blk_size) {
            uint32_t maxblk = (uint32_t) ((len - done) / blk_size);
            uint32_t run = 1;

            if (maxblk > sizeof(rrun) / blk_size)
                maxblk = sizeof(rrun) / blk_size;
            while (run < maxblk && block_map(inode, lbn + run) == pblk + run)
                run++;

            uint32_t bytes = run * blk_size;
            uint32_t lba = (uint32_t) (part_lba
                                       + (uint64_t) pblk * (blk_size / SEC));

            if (blk_read(lba, (uint8_t) (bytes / SEC), rrun) != 0)
                return done;
            memcpy(dst + done, rrun, bytes);
            done += bytes;
            continue;
        }

        if (read_block(pblk, blk) != 0)
            return done;
        memcpy(dst + done, blk + boff, chunk);
        done += chunk;
    }

    return done;
}

/* --- write path ---------------------------------------------------------- */

/* Write `count` sectors starting at an absolute LBA through the block server. */
static int32_t blk_write(uint32_t lba, uint8_t count, const uint8_t *src)
{
    return blk_client_write((int64_t) bi.block_ep, lba, count, src,
                            EXT2_BLKBUF_ADDR);
}

static int32_t write_block(uint32_t block, const uint8_t *src)
{
    if (block == ind_cached)
        ind_cached = 0;
    for (uint32_t i = 0; i < BLOCK_CACHE_ENTRIES; i++)
        if (block_cache[i].used && block_cache[i].block == block) {
            memcpy(block_cache[i].data, src, blk_size);
            block_cache[i].dirty = true;
            return 0;
        }

    uint32_t idx = block_cache_next++ % BLOCK_CACHE_ENTRIES;

    if (block_cache_flush_index(idx) != 0)
        return -1;
    block_cache[idx].used = true;
    block_cache[idx].dirty = true;
    block_cache[idx].block = block;
    memcpy(block_cache[idx].data, src, blk_size);
    return 0;
}

static int32_t flush_dirty_blocks(void)
{
    for (;;) {
        int32_t first = -1;
        uint32_t first_block = 0xffffffffu;

        for (uint32_t i = 0; i < BLOCK_CACHE_ENTRIES; i++)
            if (block_cache[i].used && block_cache[i].dirty
                && block_cache[i].block < first_block) {
                first_block = block_cache[i].block;
                first = (int32_t) i;
            }
        if (first < 0)
            return 0;

        uint32_t run = 1;
        uint32_t max_run = sizeof(rrun) / blk_size;

        if (max_run > 14)
            max_run = 14;
        while (run < max_run) {
            bool found = false;

            for (uint32_t i = 0; i < BLOCK_CACHE_ENTRIES; i++)
                if (block_cache[i].used && block_cache[i].dirty
                    && block_cache[i].block == first_block + run) {
                    found = true;
                    break;
                }
            if (!found)
                break;
            run++;
        }

        for (uint32_t j = 0; j < run; j++)
            for (uint32_t i = 0; i < BLOCK_CACHE_ENTRIES; i++)
                if (block_cache[i].used && block_cache[i].dirty
                    && block_cache[i].block == first_block + j) {
                    memcpy(rrun + j * blk_size, block_cache[i].data,
                           blk_size);
                    break;
                }

        if (blk_write(part_lba + (uint64_t) first_block *
                      (blk_size / SEC),
                      (uint8_t) (run * (blk_size / SEC)), rrun) != 0)
            return -1;
        for (uint32_t j = 0; j < run; j++)
            for (uint32_t i = 0; i < BLOCK_CACHE_ENTRIES; i++)
                if (block_cache[i].used && block_cache[i].dirty
                    && block_cache[i].block == first_block + j) {
                    block_cache[i].dirty = false;
                    break;
                }
    }
}

static uint32_t gdt_block_num(void)
{
    return (blk_size == 1024) ? 2 : 1;
}

static void sb_write(void)
{
    uint32_t block = 1024 / blk_size;
    uint32_t boff = 1024 % blk_size;

    if (read_block(block, blk) != 0)
        return;
    memcpy(blk + boff, sb, 1024);
    write_block(block, blk);
    sb_dirty = false;
}

static void gdt_write(void)
{
    uint32_t bytes = groups * 32;
    uint32_t done = 0;
    uint32_t base = gdt_block_num();

    for (uint32_t b = 0; done < bytes; b++) {
        uint32_t chunk = blk_size;

        if (chunk > bytes - done)
            chunk = bytes - done;
        if (read_block(base + b, blk) != 0)
            return;
        memcpy(blk, gdt + done, chunk);
        write_block(base + b, blk);
        done += chunk;
    }
    gdt_dirty = false;
}

static void flush_bbitmap(void);
static void flush_ibitmap(void);

static void read_bbitmap(uint32_t g)
{
    if (bbmp_group == g)
        return;
    if (bbmp_dirty)
        flush_bbitmap();
    read_block(rd32(gdt + g * 32 + 0), bbmp);
    bbmp_group = g;
    bbmp_dirty = false;
}

static void flush_bbitmap(void)
{
    if (!bbmp_dirty || bbmp_group == 0xffffffff)
        return;
    write_block(rd32(gdt + bbmp_group * 32 + 0), bbmp);
    bbmp_dirty = false;
}

static void read_ibitmap(uint32_t g)
{
    if (ibmp_group == g)
        return;
    if (ibmp_dirty)
        flush_ibitmap();
    read_block(rd32(gdt + g * 32 + 4), ibmp);
    ibmp_group = g;
    ibmp_dirty = false;
}

static void flush_ibitmap(void)
{
    if (!ibmp_dirty || ibmp_group == 0xffffffff)
        return;
    write_block(rd32(gdt + ibmp_group * 32 + 4), ibmp);
    ibmp_dirty = false;
}

static void flush_meta(void)
{
    flush_bbitmap();
    flush_ibitmap();
    if (gdt_dirty)
        gdt_write();
    if (sb_dirty)
        sb_write();
}

static void inode_write(uint32_t n, const uint8_t *inode);

/* Allocate one data block. Updates the group and superblock free counts. */
static uint32_t alloc_block(void)
{
    for (uint32_t g = 0; g < groups; g++) {
        uint32_t gstart = first_data_block + g * blocks_per_group;
        uint32_t gcount = blocks_per_group;

        if (gstart >= blocks_count)
            break;
        if (gstart + gcount > blocks_count)
            gcount = blocks_count - gstart;

        read_bbitmap(g);
        for (uint32_t i = 0; i < gcount; i++) {
            if (bbmp[i / 8] & (1u << (i % 8)))
                continue;
            bbmp[i / 8] |= (uint8_t) (1u << (i % 8));
            bbmp_dirty = true;

            uint16_t fb = rd16(gdt + g * 32 + 12);

            wr16(gdt + g * 32 + 12, (uint16_t) (fb - 1));
            wr32(sb + 12, rd32(sb + 12) - 1);
            gdt_dirty = true;
            sb_dirty = true;
            alloc_hint = gstart + i + 1;
            block_cache_discard(gstart + i);
            return gstart + i;
        }
    }
    return 0;
}

/* Allocate one inode and zero it on disk. */
static uint32_t alloc_inode(void)
{
    for (uint32_t g = 0; g < groups; g++) {
        for (uint32_t i = 0; i < inodes_per_group; i++) {
            uint32_t ino = g * inodes_per_group + i + 1;

            if (ino > inode_count)
                break;
            read_ibitmap(g);
            if (ibmp[i / 8] & (1u << (i % 8)))
                continue;
            ibmp[i / 8] |= (uint8_t) (1u << (i % 8));
            ibmp_dirty = true;

            uint16_t fi = rd16(gdt + g * 32 + 14);

            wr16(gdt + g * 32 + 14, (uint16_t) (fi - 1));
            wr32(sb + 16, rd32(sb + 16) - 1);
            gdt_dirty = true;
            sb_dirty = true;

            uint8_t z[256];

            memset(z, 0, sizeof(z));
            inode_write(ino, z);
            return ino;
        }
    }
    return 0;
}

static void inode_write(uint32_t n, const uint8_t *inode)
{
    if (n == 0 || n > inode_count)
        return;
    uint32_t g = (n - 1) / inodes_per_group;
    uint32_t index = (n - 1) % inodes_per_group;
    uint32_t table = rd32(gdt + g * 32 + 8);
    uint64_t off = (uint64_t) table * blk_size + (uint64_t) index * inode_size;
    uint32_t block = (uint32_t) (off / blk_size);
    uint32_t boff = (uint32_t) (off % blk_size);

    if (read_block(block, blk) != 0)
        return;
    if (boff + inode_size <= blk_size) {
        memcpy(blk + boff, inode, inode_size);
        write_block(block, blk);
    } else {
        uint32_t first = blk_size - boff;
        uint8_t second[4096];

        memcpy(blk + boff, inode, first);
        write_block(block, blk);
        if (read_block(block + 1, second) != 0)
            return;
        memcpy(second, inode + first, inode_size - first);
        write_block(block + 1, second);
    }
    inode_blk_clear();
}

/* Map a logical block to a physical one, allocating as needed. Handles the
 * direct blocks and the single indirect block. */
static int32_t bmap_alloc(uint8_t *inode, uint32_t lbn, uint32_t *out)
{
    uint32_t per = blk_size / 4;

    if (lbn < 12) {
        uint32_t b = rd32(inode + 40 + lbn * 4);

        if (b == 0) {
            b = alloc_block();
            if (b == 0)
                return -1;
            wr32(inode + 40 + lbn * 4, b);
        }
        *out = b;
        return 0;
    }

    lbn -= 12;
    if (lbn < per) {
        uint32_t a = rd32(inode + 40 + 12 * 4);

        if (a == 0) {
            a = alloc_block();
            if (a == 0)
                return -1;
            wr32(inode + 40 + 12 * 4, a);
            memset(ind, 0, blk_size);
        } else if (read_ind(a) != 0) {
            return -1;
        }
        uint32_t b = rd32(ind + lbn * 4);

        if (b == 0) {
            b = alloc_block();
            if (b == 0)
                return -1;
            wr32(ind + lbn * 4, b);
            ind_cached = 0;
            write_block(a, ind);
        }
        ind_cached = a;
        *out = b;
        return 0;
    }

    return -1;                  /* larger files are out of scope */
}

/* Write `len` bytes at `off`, growing the file. Returns the bytes written. */
static uint64_t file_write(uint8_t *inode, uint32_t ino, uint64_t off,
                           const uint8_t *src, uint64_t len)
{
    uint64_t end = off + len;

    for (uint64_t pos = off; pos < end;) {
        uint32_t lbn = (uint32_t) (pos / blk_size);
        uint32_t boff = (uint32_t) (pos % blk_size);
        uint32_t chunk = blk_size - boff;
        uint32_t pblk;

        if (chunk > end - pos)
            chunk = (uint32_t) (end - pos);

        if (bmap_alloc(inode, lbn, &pblk) != 0)
            return pos - off;

        if (boff == 0 && chunk == blk_size) {
            /* Merge the following physically contiguous full blocks into one
             * block-server request: one AHCI command instead of one per block. */
            uint32_t run = 1;
            uint64_t rpos = pos + blk_size;

            while (rpos < end && end - rpos >= blk_size) {
                uint32_t nblk;

                if (bmap_alloc(inode, (uint32_t) (rpos / blk_size), &nblk) != 0)
                    break;
                if (nblk != pblk + run)
                    break;
                run++;
                rpos += blk_size;
                if (run * (blk_size / SEC) > 250)
                    break;
            }
            if (run > 1) {
                for (uint32_t j = 0; j < run; j++)
                    write_block(pblk + j, src + (pos - off) + j * blk_size);
                pos = rpos;
                continue;
            }
            write_block(pblk, src + (pos - off));
        } else {
            if (read_block(pblk, blk) != 0)
                return pos - off;
            memcpy(blk + boff, src + (pos - off), chunk);
            write_block(pblk, blk);
        }
        pos += chunk;
    }

    if (end > rd32(inode + 4))
        wr32(inode + 4, (uint32_t) end);
    wr32(inode + 28, ((rd32(inode + 4) + blk_size - 1) / blk_size)
         * (blk_size / 512));
    inode_write(ino, inode);
    return len;
}

static int32_t dir_add(uint8_t *dir_inode, uint32_t dir_ino, const char *name,
                       uint32_t child, uint8_t type)
{
    uint32_t nlen = (uint32_t) strlen(name);
    uint32_t need = (8 + nlen + 3) & ~3u;
    uint32_t size = rd32(dir_inode + 4);

    for (uint32_t b = 0; b < size / blk_size; b++) {
        uint32_t pblk = block_map(dir_inode, b);
        uint32_t e = 0;

        if (pblk == 0)
            continue;
        if (read_block(pblk, blk) != 0)
            return -1;

        while (e + 8 <= blk_size) {
            uint32_t dino = rd32(blk + e);
            uint16_t rl = rd16(blk + e + 4);
            uint8_t nl = blk[e + 6];
            uint32_t real;

            if (rl < 8)
                break;
            real = (8 + nl + 3) & ~3u;

            if (dino == 0 && rl >= need) {
                wr32(blk + e, child);
                wr16(blk + e + 4, rl);
                blk[e + 6] = (uint8_t) nlen;
                blk[e + 7] = type;
                memcpy(blk + e + 8, name, nlen);
                write_block(pblk, blk);
                return 0;
            }
            if (e + rl == blk_size && dino != 0 && rl >= real + need) {
                uint32_t e2 = e + real;

                wr16(blk + e + 4, (uint16_t) real);
                wr32(blk + e2, child);
                wr16(blk + e2 + 4, (uint16_t) (rl - real));
                blk[e2 + 6] = (uint8_t) nlen;
                blk[e2 + 7] = type;
                memcpy(blk + e2 + 8, name, nlen);
                write_block(pblk, blk);
                return 0;
            }
            e += rl;
        }
    }

    /* Extend the directory with a fresh block. */
    uint32_t pblk;

    if (bmap_alloc(dir_inode, size / blk_size, &pblk) != 0)
        return -1;
    memset(blk, 0, blk_size);
    wr32(blk, child);
    wr16(blk + 4, (uint16_t) blk_size);
    blk[6] = (uint8_t) nlen;
    blk[7] = type;
    memcpy(blk + 8, name, nlen);
    if (write_block(pblk, blk) != 0)
        return -1;
    size += blk_size;
    wr32(dir_inode + 4, size);
    wr32(dir_inode + 28, (size / blk_size) * (blk_size / 512));
    inode_write(dir_ino, dir_inode);
    return 0;
}

static int32_t dir_remove(uint8_t *dir_inode, uint32_t dir_ino,
                          const char *name)
{
    uint32_t size = rd32(dir_inode + 4);
    uint32_t nlen = (uint32_t) strlen(name);

    for (uint32_t b = 0; b < size / blk_size; b++) {
        uint32_t pblk = block_map(dir_inode, b);
        uint32_t e = 0;
        uint32_t prev = 0xffffffff;

        if (pblk == 0)
            continue;
        if (read_block(pblk, blk) != 0)
            return -1;

        while (e + 8 <= blk_size) {
            uint32_t dino = rd32(blk + e);
            uint16_t rl = rd16(blk + e + 4);
            uint8_t nl = blk[e + 6];

            if (rl < 8)
                break;
            if (dino != 0 && nl == nlen
                && memcmp(blk + e + 8, name, nlen) == 0) {
                if (prev != 0xffffffff)
                    wr16(blk + prev + 4, (uint16_t) (rd16(blk + prev + 4) + rl));
                else
                    wr32(blk + e, 0);
                write_block(pblk, blk);
                return 0;
            }
            prev = e;
            e += rl;
        }
    }
    return -1;
}

/* Free every data block an inode owns and clear its block pointers. */
static void free_block(uint32_t b)
{
    if (b < first_data_block || b >= blocks_count)
        return;
    uint32_t g = (b - first_data_block) / blocks_per_group;
    uint32_t bit = (b - first_data_block) % blocks_per_group;

    block_cache_discard(b);
    read_bbitmap(g);
    bbmp[bit / 8] &= (uint8_t) ~(1u << (bit % 8));
    bbmp_dirty = true;
    wr16(gdt + g * 32 + 12, (uint16_t) (rd16(gdt + g * 32 + 12) + 1));
    wr32(sb + 12, rd32(sb + 12) + 1);
    gdt_dirty = true;
    sb_dirty = true;
}

static void free_inode(uint32_t n)
{
    if (n == 0 || n > inode_count)
        return;
    uint32_t g = (n - 1) / inodes_per_group;
    uint32_t bit = (n - 1) % inodes_per_group;

    read_ibitmap(g);
    ibmp[bit / 8] &= (uint8_t) ~(1u << (bit % 8));
    ibmp_dirty = true;
    wr16(gdt + g * 32 + 14, (uint16_t) (rd16(gdt + g * 32 + 14) + 1));
    wr32(sb + 16, rd32(sb + 16) + 1);
    gdt_dirty = true;
    sb_dirty = true;
}

static void inode_free_blocks(uint8_t *inode)
{
    for (int i = 0; i < 12; i++) {
        uint32_t b = rd32(inode + 40 + i * 4);

        if (b != 0) {
            free_block(b);
            wr32(inode + 40 + i * 4, 0);
        }
    }

    uint32_t a = rd32(inode + 40 + 12 * 4);

    if (a != 0) {
        if (read_block(a, ind) == 0) {
            for (uint32_t j = 0; j < blk_size / 4; j++) {
                uint32_t b = rd32(ind + j * 4);

                if (b != 0)
                    free_block(b);
            }
        }
        free_block(a);
        wr32(inode + 40 + 12 * 4, 0);
    }

    wr32(inode + 28, 0);
}

/* Walk a directory. With `want` set, look the name up and return its inode; with
 * `want` NULL, return the `index`-th live entry and its name. */
static int32_t dir_walk(const uint8_t * inode, const char *want, uint64_t index,
                        uint32_t * out_ino, uint8_t * out_type, char *out_name,
                        uint64_t namesz)
{
    uint32_t size = rd32(inode + 4);
    uint64_t seen = 0;
    uint32_t want_len = (want != NULL) ? (uint32_t) strlen(want) : 0;

    for (uint64_t off = 0; off < size; off += blk_size) {
        uint32_t pblk = block_map(inode, (uint32_t) (off / blk_size));
        uint32_t e = 0;

        if (pblk == 0)
            continue;
        if (read_block(pblk, blk) != 0)
            return -1;

        while (e + 8 <= blk_size) {
            uint32_t dino = rd32(blk + e);
            uint16_t rl = rd16(blk + e + 4);
            uint8_t nl = blk[e + 6];

            if (rl < 8)
                break;
            if (dino != 0 && nl > 0) {
                const char *nm = (const char *) (blk + e + 8);

                if (want != NULL) {
                    if (nl == want_len && memcmp(want, nm, nl) == 0) {
                        *out_ino = dino;
                        if (out_type != NULL)
                            *out_type = blk[e + 7];
                        return 0;
                    }
                } else if (seen == index) {
                    uint32_t n = (nl < namesz - 1) ? nl : (uint32_t) (namesz - 1);

                    memcpy(out_name, nm, n);
                    out_name[n] = '\0';
                    *out_ino = dino;
                    if (out_type != NULL)
                        *out_type = blk[e + 7];
                    return 0;
                } else {
                    seen++;
                }
            }
            e += rl;
        }
    }

    return -1;                  /* not found / end of directory */
}

#define PATH_CACHE_ENTRIES  64
#define PATH_CACHE_LEN      256

static struct {
    bool used;
    uint32_t ino;
    char path[PATH_CACHE_LEN];
} path_cache[PATH_CACHE_ENTRIES];
static uint32_t path_cache_next;

static void path_cache_clear(void)
{
    memset(path_cache, 0, sizeof(path_cache));
    path_cache_next = 0;
}

static uint32_t path_cache_find(const char *path)
{
    for (uint32_t i = 0; i < PATH_CACHE_ENTRIES; i++)
        if (path_cache[i].used && strcmp(path_cache[i].path, path) == 0)
            return path_cache[i].ino;
    return 0;
}

static void path_cache_add(const char *path, uint32_t ino)
{
    uint64_t n = strlen(path);

    if (n >= PATH_CACHE_LEN)
        return;
    uint32_t idx = path_cache_next++ % PATH_CACHE_ENTRIES;

    path_cache[idx].used = true;
    path_cache[idx].ino = ino;
    memcpy(path_cache[idx].path, path, n + 1);
}

static uint32_t path_resolve(const char *path)
{
    uint32_t cached = path_cache_find(path);

    if (cached != 0)
        return cached;
    uint32_t ino = EXT2_ROOT_INO;
    uint8_t inode[256];
    char prefix[PATH_CACHE_LEN];
    uint64_t plen = 1;

    if (path == NULL)
        return 0;
    prefix[0] = '/';
    prefix[1] = '\0';
    if (path[0] == '/')
        path++;

    while (*path != '\0') {
        char comp[256];
        uint32_t ci = 0;

        while (*path != '\0' && *path != '/' && ci < 255)
            comp[ci++] = *path++;
        comp[ci] = '\0';
        while (*path == '/')
            path++;
        if (ci == 0)
            continue;

        if (plen > 1) {
            if (plen + 1 >= sizeof(prefix))
                return 0;
            prefix[plen++] = '/';
        }
        if (plen + ci >= sizeof(prefix))
            return 0;
        memcpy(prefix + plen, comp, ci);
        plen += ci;
        prefix[plen] = '\0';

        cached = path_cache_find(prefix);
        if (cached != 0) {
            ino = cached;
            continue;
        }

        if (inode_read(ino, inode) != 0)
            return 0;
        if ((rd16(inode) & 0xF000) != 0x4000)
            return 0;
        uint32_t next = 0;

        if (dir_walk(inode, comp, 0, &next, NULL, NULL, 0) != 0)
            return 0;
        ino = next;
        path_cache_add(prefix, ino);
    }

    return ino;
}


/** @brief Open file state in the ext2 server */
typedef struct {
    bool used;
    uint32_t ino;
    uint32_t size;
    bool is_dir;
    uint32_t mode;
    uint32_t blocks;            /* i_blocks in 512-byte units */
    uint64_t meta;              /* uid | gid<<16 | nlink<<32 */
    uint32_t mtime;
    uint64_t off;
    uint64_t dir_idx;           /* readdir cursor */
    int32_t refs;
    bool writable;
    char path[EXT2_PATH_MAX];   /* path used to open this descriptor */
    uint8_t *ra;                /* readahead buffer for sequential reads */
    uint64_t ra_start;
    uint64_t ra_len;
} ext2_fd_t;

#define EXT2_RA_SIZE (64 * 1024)


static ext2_fd_t *fdtab;
static int32_t fd_cap;
static void ra_clear_all(void)
{
    for (int32_t i = 0; i < fd_cap; i++) {
        if (fdtab[i].used) {
            fdtab[i].ra_start = 0;
            fdtab[i].ra_len = 0;
        }
    }
}

static void fd_table_ensure(int32_t need)
{
    if (need <= fd_cap)
        return;

    int32_t cap = (fd_cap > 0) ? fd_cap : EXT2_FD_INIT;

    while (cap < need)
        cap *= 2;

    ext2_fd_t *nf = calloc((size_t) cap, sizeof(*fdtab));

    if (nf == NULL)
        return;
    if (fdtab != NULL) {
        memcpy(nf, fdtab, (size_t) fd_cap * sizeof(*fdtab));
        free(fdtab);
    }
    fdtab = nf;
    fd_cap = cap;
}

static int32_t fd_alloc(void)
{
    if (fd_cap == 0)
        fd_table_ensure(EXT2_FD_INIT);

    for (int32_t i = 0; i < fd_cap; i++)
        if (!fdtab[i].used)
            return i;

    fd_table_ensure(fd_cap * 2);

    for (int32_t i = 0; i < fd_cap; i++)
        if (!fdtab[i].used)
            return i;
    return -1;
}

static bool fd_ok(int32_t fd)
{
    return fd >= 0 && fd < fd_cap && fdtab[fd].used;
}

static char *read_path_at(const uint8_t * buf, uint64_t * pos)
{
    uint64_t start = *pos;
    uint64_t i = start;
    char *path;

    while (i < EXT2_DATA_OFF && buf[i] != '\0')
        i++;
    if (i >= EXT2_DATA_OFF)
        return NULL;
    path = malloc(i - start + 1);
    if (path == NULL)
        return NULL;
    memcpy(path, buf + start, i - start);
    path[i - start] = '\0';
    *pos = i + 1;
    return path;
}

static char *read_path(const uint8_t * buf)
{
    uint64_t pos = 0;

    return read_path_at(buf, &pos);
}

/* Split "/a/b/c" into parent "/a/b" and base "c". */
static void split_path(const char *path, char *parent, char *base)
{
    const char *slash = strrchr(path, '/');

    if (slash == NULL) {
        parent[0] = '\0';
        strcpy(base, path);  // flawfinder: ignore
        return;
    }

    uint64_t plen = (uint64_t) (slash - path);

    if (plen == 0) {
        strcpy(parent, "/");  // flawfinder: ignore
    } else {
        memcpy(parent, path, plen);
        parent[plen] = '\0';
    }
    strcpy(base, slash + 1);  // flawfinder: ignore
}

static void handle(sys_ipc_msg_t * m, sys_ipc_msg_t * rep)
{
    int32_t fd = (int32_t) m->words[0];
    int64_t memh = 0;
    uint8_t *buf = NULL;

    if (m->tag == EXT2_OPEN || m->tag == EXT2_STAT || m->tag == EXT2_READ
        || m->tag == EXT2_READDIR || m->tag == EXT2_CREATE
        || m->tag == EXT2_UNLINK || m->tag == EXT2_WRITE
        || m->tag == EXT2_LINK || m->tag == EXT2_MKFIFO
        || m->tag == EXT2_STATFS || m->tag == EXT2_FD_PATH
        || m->tag == EXT2_CHMOD || m->tag == EXT2_CHOWN) {
        memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        if (memh == 0 || sys_mem_map(memh, EXT2_REQ_ADDR, 3) != 0) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }
        buf = (uint8_t *) (uint64_t) EXT2_REQ_ADDR;
    }

    switch (m->tag) {
    case EXT2_OPEN:
    case EXT2_STAT:{
            char *path = read_path(buf);
            char fpath[EXT2_PATH_MAX];

            if (path == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
                break;
            }
            strncpy(fpath, path, sizeof(fpath) - 1);
            fpath[sizeof(fpath) - 1] = '\0';
            uint32_t ino = path_resolve(path);

            free(path);
            if (ino == 0) {
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }

            uint8_t inode[256];

            if (inode_read(ino, inode) != 0) {
                dbg("ext2: %s inode %u read failed\n",
                    (m->tag == EXT2_STAT) ? "STAT" : "OPEN", ino);
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            uint32_t mode = rd16(inode);
            uint32_t size = rd32(inode + 4);
            bool is_dir = (mode & 0xF000) == 0x4000;
            uint32_t uid = rd16(inode + 2);
            uint32_t gid = rd16(inode + 24);
            uint32_t nlink = rd16(inode + 26);
            uint32_t mtime = rd32(inode + 16);
            uint64_t meta = (uid & 0xffffu)
                | ((uint64_t) (gid & 0xffffu) << 16)
                | ((uint64_t) (nlink & 0xffffu) << 32);

            if (m->tag == EXT2_STAT) {
                rep->words[0] = 0;
                rep->words[1] = size;
                rep->words[2] = is_dir ? 1 : 0;
                rep->words[3] = mode;
                rep->words[4] = meta;
                rep->words[5] = mtime;
                rep->words[6] = ino;
                rep->words[7] = rd32(inode + 28);
                break;
            }

            int32_t nfd = fd_alloc();

            if (nfd < 0) {
                rep->words[0] = (uint64_t) (int64_t) -24;
                break;
            }
            fdtab[nfd].used = true;
            fdtab[nfd].ino = ino;
            fdtab[nfd].size = size;
            fdtab[nfd].is_dir = is_dir;
            fdtab[nfd].mode = mode;
            fdtab[nfd].blocks = rd32(inode + 28);
            fdtab[nfd].meta = meta;
            fdtab[nfd].mtime = mtime;
            fdtab[nfd].off = 0;
            fdtab[nfd].dir_idx = 0;
            fdtab[nfd].refs = 1;
            fdtab[nfd].writable = false;
            fdtab[nfd].ra = NULL;
            fdtab[nfd].ra_start = 0;
            fdtab[nfd].ra_len = 0;
            strncpy(fdtab[nfd].path, fpath, sizeof(fdtab[nfd].path) - 1);
            fdtab[nfd].path[sizeof(fdtab[nfd].path) - 1] = '\0';
            rep->words[0] = 0;
            rep->words[1] = (uint64_t) nfd;
            rep->words[2] = size;
            rep->words[3] = is_dir ? 1 : 0;
            rep->words[4] = mode;
            break;
        }

    case EXT2_STATFS:{
            char *path = read_path(buf);

            if (path == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
                break;
            }
            uint32_t ino = path_resolve(path);

            free(path);
            if (ino == 0) {
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }
            rep->words[0] = 0;
            rep->words[1] = blk_size;
            rep->words[2] = blocks_count;
            rep->words[3] = rd32(sb + 12);
            rep->words[4] = inode_count;
            rep->words[5] = rd32(sb + 16);
            break;
        }

    case EXT2_CLOSE:
        if (!fd_ok(fd)) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            break;
        }
        if (fdtab[fd].refs > 1) {
            fdtab[fd].refs--;
        } else {
            if (fdtab[fd].ra != NULL)
                free(fdtab[fd].ra);
            fdtab[fd].ra = NULL;
            fdtab[fd].ra_start = 0;
            fdtab[fd].ra_len = 0;
            if (fdtab[fd].writable)
                flush_dirty_blocks();
            fdtab[fd].used = false;
        }
        rep->words[0] = 0;
        break;

    case EXT2_FD_REF:
        if (!fd_ok(fd)) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            break;
        }
        fdtab[fd].refs++;
        rep->words[0] = 0;
        break;

    case EXT2_FD_PATH:{
            if (!fd_ok(fd)) {
                rep->words[0] = (uint64_t) (int64_t) -9;
                break;
            }
            uint64_t n = strlen(fdtab[fd].path) + 1;

            if (n > EXT2_DATA_MAX) {
                rep->words[0] = (uint64_t) (int64_t) -7;
                break;
            }
            memcpy(buf + EXT2_IO_DATA_OFF, fdtab[fd].path, n);
            rep->words[0] = 0;
            rep->words[1] = n;
            break;
        }

    case EXT2_FSTAT:
        if (!fd_ok(fd)) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            break;
        }
        rep->words[0] = 0;
        rep->words[1] = fdtab[fd].size;
        rep->words[2] = fdtab[fd].is_dir ? 1 : 0;
        rep->words[3] = fdtab[fd].mode;
        rep->words[4] = fdtab[fd].meta;
        rep->words[5] = fdtab[fd].mtime;
        rep->words[6] = fdtab[fd].ino;
        rep->words[7] = fdtab[fd].blocks;
        break;

    case EXT2_READ:{
            uint64_t len = m->words[1];
            uint8_t inode[256];

            if (!fd_ok(fd) || fdtab[fd].is_dir) {
                rep->words[0] = (uint64_t) (int64_t) -9;
                break;
            }
            if (len > EXT2_DATA_MAX)
                len = EXT2_DATA_MAX;
            if (inode_read(fdtab[fd].ino, inode) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            uint64_t off = fdtab[fd].off;
            uint64_t size = fdtab[fd].size;
            uint64_t n = 0;

            if (len > 0) {
                if (fdtab[fd].ra == NULL)
                    fdtab[fd].ra = malloc(EXT2_RA_SIZE);
                if (fdtab[fd].ra == NULL) {
                    n = file_read(inode, off, len, buf + EXT2_DATA_OFF);
                } else {
                    while (n < len) {
                        uint64_t pos = off + n;

                        if (pos >= size)
                            break;
                        if (pos < fdtab[fd].ra_start
                            || pos >= fdtab[fd].ra_start + fdtab[fd].ra_len) {
                            uint64_t start = pos - (pos % blk_size);
                            uint64_t l = size > start ? size - start : 0;

                            if (l > EXT2_RA_SIZE)
                                l = EXT2_RA_SIZE;
                            if (l == 0)
                                break;
                            uint64_t got = file_read(inode, start, l,
                                                     fdtab[fd].ra);
                            if (got == 0)
                                break;
                            fdtab[fd].ra_start = start;
                            fdtab[fd].ra_len = got;
                        }
                        uint64_t avail = fdtab[fd].ra_start + fdtab[fd].ra_len
                            - pos;
                        uint64_t take = len - n;

                        if (avail == 0)
                            break;
                        if (take > avail)
                            take = avail;
                        memcpy(buf + EXT2_DATA_OFF + n,
                               fdtab[fd].ra + (pos - fdtab[fd].ra_start),
                               take);
                        n += take;
                    }
                }
            }
            fdtab[fd].off = off + n;
            rep->words[0] = 0;
            rep->words[1] = n;
            rep->words[2] = fdtab[fd].size;
            break;
        }

    case EXT2_SEEK:{
            int64_t off = (int64_t) m->words[1];
            int64_t whence = (int64_t) m->words[2];
            int64_t pos;

            if (!fd_ok(fd)) {
                rep->words[0] = (uint64_t) (int64_t) -9;
                break;
            }
            if (whence == 0)
                pos = off;
            else if (whence == 1)
                pos = (int64_t) fdtab[fd].off + off;
            else
                pos = (int64_t) fdtab[fd].size + off;
            if (pos < 0) {
                rep->words[0] = (uint64_t) (int64_t) -22;
                break;
            }
            fdtab[fd].off = (uint64_t) pos;
            rep->words[0] = 0;
            rep->words[1] = (uint64_t) pos;
            break;
        }

    case EXT2_READDIR:{
            uint8_t inode[256];
            uint32_t ino;
            uint8_t type;

            if (!fd_ok(fd) || !fdtab[fd].is_dir) {
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }
            if (inode_read(fdtab[fd].ino, inode) != 0) {
                dbg("ext2: READDIR inode %u read failed\n", fdtab[fd].ino);
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            if (dir_walk(inode, NULL, fdtab[fd].dir_idx, &ino, &type,
                         (char *) (buf + EXT2_DATA_OFF), 256) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -1;
                break;
            }
            fdtab[fd].dir_idx++;
            rep->words[0] = 0;
            rep->words[1] = 0;          /* size of the entry: not needed */
            rep->words[2] = (type == 2) ? 1 : 0;
            break;
        }

    case EXT2_CREATE:{
            char *path = read_path(buf);
            char fpath[EXT2_PATH_MAX];

            if (path == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
                break;
            }
            strncpy(fpath, path, sizeof(fpath) - 1);
            fpath[sizeof(fpath) - 1] = '\0';

            uint32_t ino = path_resolve(path);

            if (ino == 0) {
                char parent[256], base[256];
                uint8_t pdir[256];

                split_path(path, parent, base);
                uint32_t pino = path_resolve(parent);

                if (pino == 0 || inode_read(pino, pdir) != 0) {
                    free(path);
                    rep->words[0] = (uint64_t) (int64_t) -2;
                    break;
                }
                uint32_t nino = alloc_inode();

                if (nino == 0) {
                    free(path);
                    rep->words[0] = (uint64_t) (int64_t) -28;
                    break;
                }

                /* Fresh inode: regular file, mode 0644, one link. */
                uint8_t ni[256];
                struct timespec ts = { 0, 0 };

                clock_gettime(CLOCK_REALTIME, &ts);
                memset(ni, 0, sizeof(ni));
                wr16(ni + 0, 0x81A4);
                wr32(ni + 8, (uint32_t) ts.tv_sec);     /* atime */
                wr32(ni + 12, (uint32_t) ts.tv_sec);    /* ctime */
                wr32(ni + 16, (uint32_t) ts.tv_sec);    /* mtime */
                wr16(ni + 26, 1);
                inode_write(nino, ni);

                if (dir_add(pdir, pino, base, nino, 1) != 0) {
                    free(path);
                    rep->words[0] = (uint64_t) (int64_t) -5;
                    break;
                }
                ino = nino;
                path_cache_clear();
                ra_clear_all();
            }
            free(path);

            uint8_t inode[256];

            if (inode_read(ino, inode) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            int32_t nfd = fd_alloc();

            if (nfd < 0) {
                rep->words[0] = (uint64_t) (int64_t) -24;
                break;
            }
            fdtab[nfd].used = true;
            fdtab[nfd].ino = ino;
            fdtab[nfd].size = rd32(inode + 4);
            fdtab[nfd].is_dir = ((rd16(inode) & 0xF000) == 0x4000);
            fdtab[nfd].mode = rd16(inode);
            fdtab[nfd].blocks = rd32(inode + 28);
            fdtab[nfd].meta = (rd16(inode + 2) & 0xffffu)
                | ((uint64_t) (rd16(inode + 24) & 0xffffu) << 16)
                | ((uint64_t) (rd16(inode + 26) & 0xffffu) << 32);
            fdtab[nfd].mtime = rd32(inode + 16);
            fdtab[nfd].off = 0;
            fdtab[nfd].dir_idx = 0;
            fdtab[nfd].refs = 1;
            fdtab[nfd].writable = false;
            fdtab[nfd].ra = NULL;
            fdtab[nfd].ra_start = 0;
            fdtab[nfd].ra_len = 0;
            strncpy(fdtab[nfd].path, fpath, sizeof(fdtab[nfd].path) - 1);
            fdtab[nfd].path[sizeof(fdtab[nfd].path) - 1] = '\0';
            rep->words[0] = 0;
            rep->words[1] = (uint64_t) nfd;
            rep->words[2] = fdtab[nfd].size;
            break;
        }

    case EXT2_CHMOD:{
            char *path = read_path(buf);

            if (path == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
                break;
            }
            uint32_t ino = path_resolve(path);

            free(path);
            if (ino == 0) {
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }
            uint8_t inode[256];

            if (inode_read(ino, inode) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            uint16_t type = rd16(inode) & 0xF000;
            uint32_t newmode = (uint32_t) m->words[1] & 0777u;

            wr16(inode, (uint16_t) (type | newmode));
            struct timespec ts = { 0, 0 };

            clock_gettime(CLOCK_REALTIME, &ts);
            wr32(inode + 12, (uint32_t) ts.tv_sec);
            inode_write(ino, inode);
            path_cache_clear();
            rep->words[0] = 0;
            break;
        }

    case EXT2_CHOWN:{
            char *path = read_path(buf);

            if (path == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
                break;
            }
            uint32_t ino = path_resolve(path);

            free(path);
            if (ino == 0) {
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }
            uint8_t inode[256];

            if (inode_read(ino, inode) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            wr16(inode + 2, (uint16_t) ((uint32_t) m->words[1] & 0xffffu));
            wr16(inode + 24, (uint16_t) ((uint32_t) m->words[2] & 0xffffu));
            struct timespec ts = { 0, 0 };

            clock_gettime(CLOCK_REALTIME, &ts);
            wr32(inode + 12, (uint32_t) ts.tv_sec);
            inode_write(ino, inode);
            path_cache_clear();
            rep->words[0] = 0;
            break;
        }

    case EXT2_WRITE:{
            uint64_t len = m->words[1];
            uint8_t inode[256];

            if (!fd_ok(fd) || fdtab[fd].is_dir) {
                rep->words[0] = (uint64_t) (int64_t) -9;
                break;
            }
            if (len > EXT2_DATA_MAX)
                len = EXT2_DATA_MAX;
            if (inode_read(fdtab[fd].ino, inode) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            uint64_t n = file_write(inode, fdtab[fd].ino, fdtab[fd].off,
                                    buf + EXT2_DATA_OFF, len);
            ra_clear_all();

            fdtab[fd].off += n;
            fdtab[fd].size = rd32(inode + 4);
            fdtab[fd].writable = true;
            rep->words[0] = 0;
            rep->words[1] = n;
            rep->words[2] = fdtab[fd].size;
            break;
        }

    case EXT2_TRUNC:{
            uint64_t newlen = m->words[1];
            uint8_t inode[256];

            if (!fd_ok(fd) || fdtab[fd].is_dir) {
                rep->words[0] = (uint64_t) (int64_t) -9;
                break;
            }
            if (inode_read(fdtab[fd].ino, inode) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            fdtab[fd].writable = true;
            if (newlen == 0) {
                inode_free_blocks(inode);
                wr32(inode + 4, 0);
            } else {
                wr32(inode + 4, (uint32_t) newlen);
            }
            inode_write(fdtab[fd].ino, inode);
            ra_clear_all();
            fdtab[fd].size = rd32(inode + 4);
            if (fdtab[fd].off > fdtab[fd].size)
                fdtab[fd].off = fdtab[fd].size;
            rep->words[0] = 0;
            rep->words[1] = fdtab[fd].size;
            break;
        }

    case EXT2_UNLINK:{
            char *path = read_path(buf);

            if (path == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
                break;
            }
            uint32_t ino = path_resolve(path);

            if (ino == 0) {
                free(path);
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }
            char parent[256], base[256];
            uint8_t pdir[256];
            uint8_t inode[256];

            split_path(path, parent, base);
            free(path);

            uint32_t pino = path_resolve(parent);

            if (pino == 0 || inode_read(pino, pdir) != 0
                || dir_remove(pdir, pino, base) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            if (inode_read(ino, inode) == 0) {
                uint16_t nlink = rd16(inode + 26);

                if (nlink > 1) {
                    wr16(inode + 26, nlink - 1);
                    inode_write(ino, inode);
                } else {
                    inode_free_blocks(inode);
                    wr16(inode + 26, 0);
                    wr32(inode + 20, 0);
                    inode_write(ino, inode);
                    free_inode(ino);
                }
            } else {
                free_inode(ino);
            }
            path_cache_clear();
            ra_clear_all();
            rep->words[0] = 0;
            break;
        }

    case EXT2_MKFIFO:{
            char *path = read_path(buf);

            if (path == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
                break;
            }
            if (path_resolve(path) != 0) {
                free(path);
                rep->words[0] = (uint64_t) (int64_t) -17;
                break;
            }
            char parent[256], base[256];

            split_path(path, parent, base);
            free(path);
            uint32_t pino = path_resolve(parent);
            uint8_t pdir[256];

            if (pino == 0 || inode_read(pino, pdir) != 0
                || (rd16(pdir) & 0xF000) != 0x4000) {
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }
            uint32_t nino = alloc_inode();

            if (nino == 0) {
                rep->words[0] = (uint64_t) (int64_t) -28;
                break;
            }
            uint8_t ni[256];

            if (inode_read(nino, ni) != 0) {
                free_inode(nino);
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            wr16(ni + 0, 0x11A4);
            wr16(ni + 26, 1);
            inode_write(nino, ni);
            if (dir_add(pdir, pino, base, nino, 5) != 0) {
                free_inode(nino);
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            rep->words[0] = 0;
            break;
        }

    case EXT2_LINK:{
            uint64_t pos = 0;
            char *oldp = read_path_at(buf, &pos);
            char *newp = read_path_at(buf, &pos);

            if (oldp == NULL || newp == NULL) {
                free(oldp);
                free(newp);
                rep->words[0] = (uint64_t) (int64_t) -12;
                break;
            }

            uint32_t ino = path_resolve(oldp);

            if (ino == 0) {
                free(oldp);
                free(newp);
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }
            if (path_resolve(newp) != 0) {
                free(oldp);
                free(newp);
                rep->words[0] = (uint64_t) (int64_t) -17;
                break;
            }

            uint8_t inode[256];

            if (inode_read(ino, inode) != 0) {
                free(oldp);
                free(newp);
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            if ((rd16(inode) & 0xF000) == 0x4000) {
                free(oldp);
                free(newp);
                rep->words[0] = (uint64_t) (int64_t) -1;
                break;
            }

            char parent[256], base[256];

            split_path(newp, parent, base);
            free(oldp);
            free(newp);

            uint32_t pino = path_resolve(parent);
            uint8_t pdir[256];

            if (pino == 0 || inode_read(pino, pdir) != 0) {
                rep->words[0] = (uint64_t) (int64_t) -2;
                break;
            }
            if ((rd16(pdir) & 0xF000) != 0x4000) {
                rep->words[0] = (uint64_t) (int64_t) -20;
                break;
            }
            if (rd16(inode + 26) == 0xffff) {
                rep->words[0] = (uint64_t) (int64_t) -31;
                break;
            }

            wr16(inode + 26, rd16(inode + 26) + 1);
            inode_write(ino, inode);
            if (dir_add(pdir, pino, base, ino, 1) != 0) {
                wr16(inode + 26, rd16(inode + 26) - 1);
                inode_write(ino, inode);
                rep->words[0] = (uint64_t) (int64_t) -5;
                break;
            }
            path_cache_clear();
            rep->words[0] = 0;
            break;
        }

    default:
        rep->words[0] = (uint64_t) (int64_t) -38;
        break;
    }

    flush_meta();

    if (memh != 0) {
        sys_mem_unmap(memh, EXT2_REQ_ADDR);
        sys_handle_close(memh);
    }
}

int32_t main(void)
{
    while (sys_bootinfo(&bi) < 0 || bi.magic != BOOTINFO_MAGIC) {
        /* The kernel sets the bootinfo before the process is runnable. */
    }

    /* The block server may still be waiting for the USB bring-up. Retry the
     * mount instead of leaving /data unavailable for the rest of the boot. */
    for (int32_t i = 0; i < 10 && !mounted; i++) {
        struct timespec ts = { 0, 100000000L };

        mount();
        if (!mounted)
            nanosleep(&ts, NULL);
    }

    for (;;) {
        sys_ipc_msg_t m;

        if (sys_ipc_recv_timeout((int64_t) bi.service_ep, &m, 100) != 0) {
            if (mounted)
                flush_dirty_blocks();
            continue;
        }

        sys_ipc_msg_t rep;

        memset(&rep, 0, sizeof(rep));
        rep.tag = m.tag;
        handle(&m, &rep);

        int64_t reply = (int64_t) m.xfer[0];

        if (reply != 0) {
            sys_ipc_send(reply, &rep);
            sys_handle_close(reply);
        }
    }

    return 0;
}
