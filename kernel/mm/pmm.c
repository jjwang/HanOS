/**-----------------------------------------------------------------------------

 @file    pmm.c
 @brief   Implementation of physical memory management functions
 @details
 @verbatim

  Memory management is a critical part of any operating system kernel.
  Providing a quick way for programs to allocate and free memory on a
  regular basis is a major responsibility of the kernel.

  PMM: The method behind PMM is very simple. The memories with type -
  STIVALE2_MMAP_USABLE are devided into 4K-size pages. A bitmap array is
  used for indicated whether it is free or not. One bit for one page in
  bitmap array.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>

#include <kconfig.h>

#include <string.h>

#include <arch/x64/cpu.h>
#include <arch/x64/panic.h>
#include <mm/mm.h>
#include <mm/pmm_ops.h>
#include <lib/klog.h>
#include <lib/kmalloc.h>
#include <lib/klib.h>
#include <lib/vector.h>
#include <lib/spinlock.h>

mem_info_t kmem_info = { 0 };

/* Serialises the bitmap, free_size and hint across CPUs. */
static spinlock_t pmm_lock;

static bool debug_info = false;

static void bitmap_markused(uint64_t addr, uint64_t numpages)
{
    for (uint64_t i = addr; i < addr + (numpages * PAGE_SIZE);
         i += PAGE_SIZE) {
        kmem_info.bitmap[i / (PAGE_SIZE * BMP_PAGES_PER_BYTE)]
            &= ~((1 << ((i / PAGE_SIZE) % BMP_PAGES_PER_BYTE)));
    }
}

static bool bitmap_isfree(uint64_t addr, uint64_t numpages)
{
    bool free = true;

    for (uint64_t i = addr; i < addr + (numpages * PAGE_SIZE);
         i += PAGE_SIZE) {
        free = kmem_info.bitmap[i / (PAGE_SIZE * BMP_PAGES_PER_BYTE)]
            & (1 << ((i / PAGE_SIZE) % BMP_PAGES_PER_BYTE));
        if (!free)
            break;
    }
    return free;
}

void pmm_free(uint64_t addr, uint64_t numpages,
              const char *func, int64_t line)
{
    spinlock_acquire(&pmm_lock);
    for (uint64_t i = addr; i < addr + (numpages * PAGE_SIZE);
         i += PAGE_SIZE) {
        if (!bitmap_isfree(i, 1))
            kmem_info.free_size += PAGE_SIZE;

        kmem_info.bitmap[i / (PAGE_SIZE * BMP_PAGES_PER_BYTE)]
            |= 1 << ((i / PAGE_SIZE) % BMP_PAGES_PER_BYTE);
    }
    /* The below log is for debugging memory leaks */
    if (numpages > 8 && debug_info) {
        klogi
            ("pmm_free: %s(%ld) free 0x%lx %ld pages and available memory are "
             "%ld bytes\n", func, line, addr, numpages,
             kmem_info.free_size);
    }
    spinlock_release(&pmm_lock);
}

/* Caller must hold pmm_lock. */
static bool pmm_alloc_nolock(uint64_t addr, uint64_t numpages)
{
    if (!bitmap_isfree(addr, numpages))
        return false;

    bitmap_markused(addr, numpages);
    kmem_info.free_size -= numpages * PAGE_SIZE;
    return true;
}

bool pmm_alloc(uint64_t addr, uint64_t numpages)
{
    spinlock_acquire(&pmm_lock);
    bool ok = pmm_alloc_nolock(addr, numpages);

    spinlock_release(&pmm_lock);
    return ok;
}

/* Start of the next allocation search. Scanning from 0 every time makes each
 * allocation walk past all the low memory already in use. */
static uint64_t pmm_hint = 0;

uint64_t pmm_get(uint64_t numpages, uint64_t baseaddr,
                 const char *func, int64_t line)
{
    spinlock_acquire(&pmm_lock);

    uint64_t limit = kmem_info.phys_limit;
    uint64_t span = numpages * PAGE_SIZE;
    uint64_t hint = pmm_hint;
    uint64_t got = 0;

    if (hint < baseaddr || hint + span > limit)
        hint = baseaddr;

    /* Search from the last allocation, then wrap around once so pages freed
     * below the hint are still found. */
    for (int32_t pass = 0; pass < 2 && got == 0; pass++) {
        uint64_t from = (pass == 0) ? hint : baseaddr;
        uint64_t to = (pass == 0) ? limit : hint;

        for (uint64_t i = from; i + span <= to; i += PAGE_SIZE) {
            if (pmm_alloc_nolock(i, numpages)) {
                got = i;
                pmm_hint = i + span;
                break;
            }
        }
    }
    spinlock_release(&pmm_lock);

    if (got == 0)
        kpanic("Out of Physical Memory");
    if (numpages > 8 && debug_info)
        klogi("pmm_get: %s(%ld) gets 0x%lx with %ld pages\n", func, line,
              got, numpages);
    return got;
}

void pmm_init(struct limine_memmap_response *map, uint64_t higher_half)
{
    if (higher_half != PHYS_TO_VIRT(0x0)) {
        kpanic("pmm_init: cannot handle high half region 0x%016lx\n",
               higher_half);
    }

    spinlock_init(&pmm_lock);
    kmem_info.phys_limit = 0;
    kmem_info.total_size = 0;
    kmem_info.free_size = 0;

    klogv("Physical memory's entry number: %ld\n", map->entry_count);

    /* Only use memory less than MAX_MEM_USABLE_SIZE for all kernel and user
     * processes.
     */
    uint64_t tsize = 0;         /* Total usable size according to maximum limit */
    uint64_t lmsize = 0;        /* Last minimum usable size */
    while (true) {
        uint64_t cmsize = 0;    /* Current minimum usable size */
        uint64_t cmidx = 0;
        for (uint64_t i = 0; i < map->entry_count; i++) {
            struct limine_memmap_entry *entry = map->entries[i];
            if (entry->type != LIMINE_MEMMAP_USABLE)
                continue;
            if ((cmsize == 0 || entry->length < cmsize)
                && entry->length > lmsize) {
                cmsize = entry->length;
                cmidx = i;
            }
        }
        if (cmsize == 0)
            break;

        lmsize = cmsize;
        struct limine_memmap_entry *entry = map->entries[cmidx];
        klogd("PMM: usable memory - 0x%016lx:%ld\n", entry->base,
              entry->length);

        if (tsize + entry->length > MAX_MEM_USABLE_SIZE
            && tsize < MAX_MEM_USABLE_SIZE) {
            entry->length = MAX_MEM_USABLE_SIZE - tsize;
            tsize += entry->length;
            klogd("     -> %ld\n", entry->length);
        } else if (tsize + entry->length < MAX_MEM_USABLE_SIZE) {
            /* Do nothing */
            tsize += entry->length;
        } else {
            entry->type = LIMINE_MEMMAP_RESERVED;
            klogd("     -> Reserved\n");
        }
    }

    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *entry = map->entries[i];

        if (entry->type == LIMINE_MEMMAP_USABLE
            || entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE
            || entry->type == LIMINE_MEMMAP_KERNEL_AND_MODULES) {
            kmem_info.total_size += entry->length;
        }

        uint64_t new_limit = entry->base + entry->length;

        if (new_limit > kmem_info.phys_limit) {
            kmem_info.phys_limit = new_limit;
        }
    }

    /* look for a good place to keep our bitmap */
    uint64_t bm_size =
        kmem_info.phys_limit / (PAGE_SIZE * BMP_PAGES_PER_BYTE);
    bool gotit = false;
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *entry = map->entries[i];

        if (entry->type != LIMINE_MEMMAP_USABLE) {
            continue;
        }

        if (entry->base + entry->length <= 0x100000)
            continue;

        if (entry->length >= bm_size) {
            if (!gotit)
                kmem_info.bitmap = (uint8_t *) PHYS_TO_VIRT(entry->base);
            gotit = true;
        }
    }

    memset(kmem_info.bitmap, 0, bm_size);
    klogi("Memory bitmap address: 0x%016lx, size: %ld\n", kmem_info.bitmap,
          bm_size);

    /* now populate the bitmap */
    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *entry = map->entries[i];
        if (entry->type == LIMINE_MEMMAP_USABLE) {
            pmm_free(entry->base, NUM_PAGES(entry->length), __func__,
                     __LINE__);
        }
    }

    /* mark the bitmap as used */
    pmm_alloc(VIRT_TO_PHYS(kmem_info.bitmap), NUM_PAGES(bm_size));

    klogi("PMM initialization finished\n");
    klogi("Memory total: %ld, phys limit: %ld (0x%016lx), free: %ld, used: %ld\n",
          kmem_info.total_size, kmem_info.phys_limit, kmem_info.phys_limit,
          kmem_info.free_size, kmem_info.total_size - kmem_info.free_size);
}

uint64_t pmm_get_total_memory(void)
{
    return kmem_info.total_size / (1024 * 1024);
}

uint64_t pmm_get_total_bytes(void)
{
    return kmem_info.total_size;
}

uint64_t pmm_get_free_bytes(void)
{
    return kmem_info.free_size;
}

void pmm_dump_usage(void)
{
    uint64_t t = kmem_info.total_size, f = kmem_info.free_size, u = t - f;

    kprintf("Physical memory usage:\n"
            "  Total: %d KB (%d MB)\n"
            "  Free : %d KB (%d MB)\n"
            "  Used : %d KB (%d MB)\n",
            t / 1024, t / (1024 * 1024),
            f / 1024, f / (1024 * 1024), u / 1024, u / (1024 * 1024));

#if ENABLE_MEM_DEBUG
    kprintf("Checking #%ld\n", kmalloc_checkno);
    int64_t np = MIN(NUM_PAGES(kmem_info.phys_limit), 1024 * 256);
    for (uint64_t addr = 0; addr < (uint64_t)np * PAGE_SIZE; addr += PAGE_SIZE) {
        if (bitmap_isfree(addr, 1))
            continue;
        memory_metadata_t *alloc =
            (memory_metadata_t *) PHYS_TO_VIRT(addr);
        if (alloc->magic == MEM_MAGIC_NUM) {
            if (alloc->checkno == kmalloc_checkno && kmalloc_checkno > 0) {
                kprintf("0x%016lx %s():%ld %ld bytes\n", alloc, alloc->filename,
                        alloc->lineno, alloc->size);
            }
        }
    }
    kmalloc_checkno++;
    kprintf("Update checking point to #%ld for kmalloc()\n",
            kmalloc_checkno);
#endif
}

/* Bitmap allocator operations */
static const allocator_ops_t bitmap_allocator = {
    .init = pmm_init,
    .get = pmm_get,
    .alloc = pmm_alloc,
    .free = pmm_free,
    .get_total_memory = pmm_get_total_memory,
    .dump_usage = pmm_dump_usage,
};

void pmm_register_bitmap_allocator(void)
{
    pmm_register_allocator(&bitmap_allocator);
}
