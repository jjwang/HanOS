/**-----------------------------------------------------------------------------

 @file    vmm.c
 @brief   Implementation of virtual memory management functions
 @details
 @verbatim

  High Half Kernel: To setup a higher half kernel, you have to map your
  kernel to the appropriate virtual address. Without a boot loader help,
  you'll need a small trampoline code which runs in lower half, sets up
  higher half paging and jumps.

  If page protection is not enabled, virtual address is equal with physical
  address. The highest bit of CR0 indicates whether paging is enabled or
  not: mov cr0,8000000 can enable paging.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>

#include <kconfig.h>
#include <string.h>
#include <arch/x64/cpu.h>
#include <arch/x64/panic.h>
#include <arch/x64/mtrr.h>
#include <mm/mm.h>
#include <mm/memobj.h>
#include <lib/klog.h>
#include <lib/kmalloc.h>
#include <lib/klib.h>
#include <lib/vector.h>
#include <lib/spinlock.h>

#define MAKE_TABLE_ENTRY(address, flags)    ((address & ~(0xfff)) | flags)

extern mem_info_t kmem_info;

addrspace_t kaddrspace = { 0 };

static bool debug_info = false;


vec_new_static(mem_map_t, global_mmap_list);
static spinlock_t global_mmap_lock;

/* Diagnostics: the call site that triggered the current unmap, read by the
 * UNMAP probe. Best effort across CPUs; it only annotates a log line. */
static const char *vmm_unmap_reason = "?";

void vmm_set_unmap_reason(const char *why)
{
    vmm_unmap_reason = why;
}

static bool table_owned(addrspace_t * as, uint64_t phys)
{
    uint64_t n = vec_length(&as->page_tables);

    for (uint64_t i = 0; i < n; i++)
        if (vec_at(&as->page_tables, i) == phys)
            return true;

    return false;
}

static uint64_t *alloc_table(addrspace_t * as)
{
    uint64_t phys = pmm_get(8, 0x0, __func__, __LINE__);

    if (phys == 0)
        kpanic("VMM: out of memory for a page table of PML4 0x%016lx\n",
               as->PML4);

    uint64_t *t = (uint64_t *) PHYS_TO_VIRT(phys);
    memset(t, 0, PAGE_SIZE * 8);
    vec_push_back(&as->page_tables, phys);
    return t;
}

/* Copy-on-write of a page-table branch shared with the kernel. */
static uint64_t *clone_table(addrspace_t * as, uint64_t src_phys)
{
    uint64_t phys = pmm_get(8, 0x0, __func__, __LINE__);

    if (phys == 0)
        kpanic("VMM: out of memory for a page table of PML4 0x%016lx\n",
               as->PML4);

    uint64_t *dst = (uint64_t *) PHYS_TO_VIRT(phys);
    memcpy(dst, (void *)PHYS_TO_VIRT(src_phys), PAGE_SIZE * 8);
    vec_push_back(&as->page_tables, phys);
    return dst;
}

/* Return the next-level table for entry, allocating it when absent. A kernel
 * address space keeps its tables; a process clones a branch it still shares
 * with the kernel before modifying it. flags receives the entry's flags. */
static uint64_t *next_table(addrspace_t * as, uint64_t * entry, uint64_t * flags)
{
    if (!(*entry & VMM_FLAG_PRESENT)) {
        *flags = VMM_FLAGS_USERMODE;
        return alloc_table(as);
    }

    *flags = *entry & 0xfff;
    uint64_t phys = *entry & ~(0xfffULL);

    if (as != &kaddrspace && !table_owned(as, phys))
        return clone_table(as, phys);

    return (uint64_t *) PHYS_TO_VIRT(phys);
}

static void unmap_page(addrspace_t * addrspace, uint64_t vaddr)
{
    addrspace_t *as = (addrspace == NULL ? &kaddrspace : addrspace);

    uint16_t pte = (vaddr >> 12) & 0x1ff;
    uint16_t pde = (vaddr >> 21) & 0x1ff;
    uint16_t pdpe = (vaddr >> 30) & 0x1ff;
    uint16_t pml4e = (vaddr >> 39) & 0x1ff;

    uint64_t *pml4 = as->PML4;
    if (!(pml4[pml4e] & VMM_FLAG_PRESENT))
        goto done;

    uint64_t *pdpt = (uint64_t *) PHYS_TO_VIRT(pml4[pml4e] & ~(0x1ff));
    if (!(pdpt[pdpe] & VMM_FLAG_PRESENT))
        goto done;

    uint64_t *pd = (uint64_t *) PHYS_TO_VIRT(pdpt[pdpe] & ~(0x1ff));
    if (!(pd[pde] & VMM_FLAG_PRESENT))
        goto done;

    uint64_t *pt = (uint64_t *) PHYS_TO_VIRT(pd[pde] & ~(0x1ff));
    if (!(pt[pte] & VMM_FLAG_PRESENT))
        goto done;

    pt[pte] = 0;

    if (as->initialized) {
        uint64_t cr3val;
        read_cr("cr3", &cr3val);
        if (cr3val == (uint64_t) (VIRT_TO_PHYS(as->PML4)))
            asm volatile ("invlpg (%0)"::"r" (vaddr));
    }

    /* Keep the table until the address space is destroyed. Reusing it after
     * an unmap races stale TLB entries and corrupts unrelated mappings. */
  done:
    return;
}

uint64_t vmm_get_paddr(addrspace_t * addrspace, uint64_t vaddr)
{
    addrspace_t *as = (addrspace == NULL ? &kaddrspace : addrspace);

    uint16_t pte = (vaddr >> 12) & 0x1ff;
    uint16_t pde = (vaddr >> 21) & 0x1ff;
    uint16_t pdpe = (vaddr >> 30) & 0x1ff;
    uint16_t pml4e = (vaddr >> 39) & 0x1ff;

    uint64_t *pml4 = as->PML4;
    if (!(pml4[pml4e] & VMM_FLAG_PRESENT))
        return (uint64_t) NULL;

    uint64_t *pdpt = (uint64_t *) PHYS_TO_VIRT(pml4[pml4e] & ~(0x1ff));
    if (!(pdpt[pdpe] & VMM_FLAG_PRESENT))
        return (uint64_t) NULL;

    uint64_t *pd = (uint64_t *) PHYS_TO_VIRT(pdpt[pdpe] & ~(0x1ff));
    if (!(pd[pde] & VMM_FLAG_PRESENT))
        return (uint64_t) NULL;

    uint64_t *pt = (uint64_t *) PHYS_TO_VIRT(pd[pde] & ~(0x1ff));
    if (!(pt[pte] & VMM_FLAG_PRESENT))
        return (uint64_t) NULL;

    return (pt[pte] & 0xFFFFFFFFFFFFF000);
}

/* Return the raw leaf PTE (physical address plus flag bits) for vaddr, or 0
 * when the page is not mapped. Used by the user-access helpers to check that
 * a range is present and user-accessible.
 */
uint64_t vmm_query(addrspace_t * addrspace, uint64_t vaddr)
{
    addrspace_t *as = (addrspace == NULL ? &kaddrspace : addrspace);

    uint16_t pte = (vaddr >> 12) & 0x1ff;
    uint16_t pde = (vaddr >> 21) & 0x1ff;
    uint16_t pdpe = (vaddr >> 30) & 0x1ff;
    uint16_t pml4e = (vaddr >> 39) & 0x1ff;

    uint64_t *pml4 = as->PML4;
    if (!(pml4[pml4e] & VMM_FLAG_PRESENT))
        return 0;

    uint64_t *pdpt = (uint64_t *) PHYS_TO_VIRT(pml4[pml4e] & ~(0xfff));
    if (!(pdpt[pdpe] & VMM_FLAG_PRESENT))
        return 0;

    uint64_t *pd = (uint64_t *) PHYS_TO_VIRT(pdpt[pdpe] & ~(0xfff));
    if (!(pd[pde] & VMM_FLAG_PRESENT))
        return 0;

    uint64_t *pt = (uint64_t *) PHYS_TO_VIRT(pd[pde] & ~(0xfff));
    if (!(pt[pte] & VMM_FLAG_PRESENT))
        return 0;

    return pt[pte];
}

/* Resolve a user page fault from the process's own VMA table. A page whose VMA
 * still owns its physical range is remapped from that range when the leaf is
 * absent or lost its writable bit; the fault then retries successfully. This
 * covers code, stack and heap, and keeps a server alive through a lost mapping
 * instead of killing it. Returns false when the page is genuinely unmapped (no
 * VMA) or already correct, which lets the fault path kill the process. */
bool vmm_fault_remap(addrspace_t * as, uint64_t vaddr)
{
    if (as == NULL)
        return false;

    uint64_t pg = vaddr & ~0xfffULL;

    for (uint32_t i = 0; i < as->vmas.len; i++) {
        vma_t *v = &as->vmas.tab[i];

        if (pg < v->start || pg >= v->end)
            continue;

        uint64_t cur = vmm_query(as, pg);

        bool lost = (cur == 0);
        bool readonly = !(cur & VMM_FLAG_READWRITE);

        if (!lost && !(readonly && (v->flags & VMM_FLAG_READWRITE)))
            return false;

        uint64_t phys;

        if (v->mobj != NULL) {
            uint64_t off = v->mobj_off + (pg - v->start);

            phys = memobj_page((memobj_t *) v->mobj, off / 4096)
                & ~0xfffULL;
        } else {
            phys = (v->paddr + (pg - v->start)) & ~0xfffULL;
        }
        vmm_map(as, pg, phys, 1, v->flags);
        return true;
    }

    return false;
}

/* Map a physical range into a process address space. Intended for device MMIO and
 * memory-object grants; the caller is responsible for the rights (flags). */
void vmm_map_process_phys(addrspace_t * addrspace, uint64_t vaddr,
                       uint64_t paddr, uint64_t np, uint64_t flags)
{
    vmm_map(addrspace, vaddr, paddr, np, flags);
}

void vmm_unmap(addrspace_t * addrspace, uint64_t vaddr, uint64_t np)
{
    if (addrspace == NULL) {
        /* We must unmap the corresponding vaddr in vmm_map() function */
        spinlock_acquire(&global_mmap_lock);
        int64_t len = vec_length(&global_mmap_list);
        for (int64_t i = 0; i < len; i++) {
            mem_map_t m = vec_at(&global_mmap_list, i);
            if (m.vaddr == vaddr) {
                vec_erase(&global_mmap_list, i);
                break;
            }
        }
        spinlock_release(&global_mmap_lock);
    }

    /* Probe: an unmap that covers a low user page (the ELF code at
     * 0x4000000000 and above) must not happen for a live process. Correlate
     * this line with a following PFDBG to name the call site that dropped a
     * live mapping. */
    addrspace_t *uas = (addrspace == NULL ? &kaddrspace : addrspace);

    if (uas->initialized && uas != &kaddrspace
        && vaddr + np * PAGE_SIZE > 0x4000000000ULL
        && vaddr < 0x80000000000ULL)
        klogi("UNMAP %s pml4 0x%016lx va 0x%016lx np %ld\n", vmm_unmap_reason,
              (uint64_t) VIRT_TO_PHYS((uint64_t) uas->PML4), vaddr, np);

    for (uint64_t i = 0; i < np * PAGE_SIZE; i += PAGE_SIZE)
        unmap_page(addrspace, vaddr + i);

    if (debug_info) {
        klogd("VMM: PML4 0x%016lx un-mapped virt 0x%016lx (%ld pages)\n",
              (addrspace == NULL ? kaddrspace.PML4 : addrspace->PML4),
              vaddr, np);
    }
}

void vmm_map(addrspace_t * addrspace, uint64_t vaddr, uint64_t paddr,
             uint64_t np, uint64_t flags)
{
    if (addrspace == NULL) {
        mem_map_t mm = {
            .vaddr = vaddr,.paddr = paddr,.flags = flags,.np = np
        };
        spinlock_acquire(&global_mmap_lock);
        vec_push_back(&global_mmap_list, mm);
        spinlock_release(&global_mmap_lock);
    }

    addrspace_t *as = (addrspace == NULL ? &kaddrspace : addrspace);
    bool current = false;

    if (as->initialized) {
        uint64_t cr3val;
        read_cr("cr3", &cr3val);
        current = (cr3val == (uint64_t) (VIRT_TO_PHYS(as->PML4)));
    }

    uint64_t done = 0;

    while (done < np) {
        uint64_t va = vaddr + done * PAGE_SIZE;
        uint16_t pml4e = (va >> 39) & 0x1ff;
        uint16_t pdpe = (va >> 30) & 0x1ff;
        uint16_t pde = (va >> 21) & 0x1ff;
        uint16_t pte = (va >> 12) & 0x1ff;
        uint64_t f;

        uint64_t *pml4 = as->PML4;
        uint64_t *pdpt = next_table(as, &pml4[pml4e], &f);
        pml4[pml4e] = MAKE_TABLE_ENTRY(VIRT_TO_PHYS(pdpt), f);
        uint64_t *pd = next_table(as, &pdpt[pdpe], &f);
        pdpt[pdpe] = MAKE_TABLE_ENTRY(VIRT_TO_PHYS(pd), f);
        uint64_t *pt = next_table(as, &pd[pde], &f);
        pd[pde] = MAKE_TABLE_ENTRY(VIRT_TO_PHYS(pt), f);

        uint64_t chunk = 512 - pte;

        if (chunk > np - done)
            chunk = np - done;
        for (uint64_t i = 0; i < chunk; i++) {
            uint64_t old = pt[pte + i];

            pt[pte + i] = MAKE_TABLE_ENTRY((paddr + (done + i) * PAGE_SIZE)
                                           & ~(0xfff), flags);
            if (current && (old & VMM_FLAG_PRESENT))
                asm volatile ("invlpg (%0)"::"r" (va + i * PAGE_SIZE));
        }
        done += chunk;
    }

    if (debug_info) {
        klogd("VMM: PML4 0x%016lx mapped phys 0x%016lx to virt 0x%016lx (%ld pages)\n",
              (addrspace == NULL ? kaddrspace.PML4 : addrspace->PML4),
              paddr, vaddr, np);
    }
}

void vmm_init(struct limine_memmap_response *map,
              struct limine_kernel_address_response *kernel)
{
    kaddrspace.PML4 =
        (void *) PHYS_TO_VIRT(pmm_get(8, 0x0, __func__, __LINE__));
    klogd("VMM: PML4 of kernel address space - 0x%016lx\n", kaddrspace.PML4);
    memset(kaddrspace.PML4, 0, PAGE_SIZE * 8);

    /* Map the direct map (HHDM) only over memory that is RAM. Mapping the whole
     * span up to phys_limit would also map the MMIO holes in between; drivers
     * map their device windows separately. Low 1 MiB holds the BIOS, the EBDA
     * and the ACPI RSDP; ACPI tables in reserved memory are mapped on demand. */
    vmm_map(NULL, PHYS_TO_VIRT(0), 0, NUM_PAGES(0x100000), VMM_FLAGS_DEFAULT);

    for (uint64_t i = 0; i < map->entry_count; i++) {
        struct limine_memmap_entry *entry = map->entries[i];

        if (entry->type == LIMINE_MEMMAP_KERNEL_AND_MODULES) {
            uint64_t vaddr = kernel->virtual_base
                + entry->base - kernel->physical_base;
            /* vmm_map: this should share for all processes */
            vmm_map(NULL, vaddr, entry->base, NUM_PAGES(entry->length),
                    VMM_FLAGS_DEFAULT);
            klogi("[K] Mapped kernel 0x%09x to 0x%016lx (len: %ld, #%ld)\n",
                  entry->base, vaddr, entry->length, i);
        } else if (entry->type == LIMINE_MEMMAP_FRAMEBUFFER) {
            /* vmm_map: this should share for all processes */
            vmm_map(NULL, PHYS_TO_VIRT(entry->base), entry->base,
                    NUM_PAGES(entry->length), VMM_FLAGS_FB_WC);
            klogi("[F] Mapped framebuffer 0x%09x to 0x%016lx (len: %ld, #%ld)\n",
                  entry->base, PHYS_TO_VIRT(entry->base), entry->length,
                  i);
            fb_set_wc(entry->base, entry->length);
        } else if (entry->type == LIMINE_MEMMAP_USABLE
                   || entry->type == LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE
                   || entry->type == LIMINE_MEMMAP_ACPI_RECLAIMABLE
                   || entry->type == LIMINE_MEMMAP_ACPI_NVS) {
            bool is_mem_bitmap_loc = false;
            if (VIRT_TO_PHYS(kmem_info.bitmap) >= entry->base
                && VIRT_TO_PHYS(kmem_info.bitmap) <
                entry->base + entry->length) {
                is_mem_bitmap_loc = true;
            }
            vmm_map(NULL, PHYS_TO_VIRT(entry->base), entry->base,
                    NUM_PAGES(entry->length), VMM_FLAGS_DEFAULT);
            klogi("[U] Mapped 0x%09x to 0x%016lx(len: %ld, type %ld, #%ld, %s)\n",
                  entry->base, PHYS_TO_VIRT(entry->base), entry->length,
                  entry->type, i,
                  is_mem_bitmap_loc ? "all processes [bitmap]" :
                  "kernel only");
        }
    }

    kaddrspace.initialized = true;
    write_cr("cr3", VIRT_TO_PHYS(kaddrspace.PML4));
    klogi("VMM initialization finished\n");
}

addrspace_t *create_addrspace(void)
{
    klogd("VMM: create a new address space\n");

    addrspace_t *as = kmalloc(sizeof(addrspace_t));

    if (!as) {
        kpanic("VMM: cannot allocate addrspace\n");
        return NULL;
    }

    memset(as, 0, sizeof(addrspace_t));

    as->PML4 = kmalloc_pages(PAGE_SIZE * 8, __func__, __LINE__);
    if (!as->PML4) {
        kmfree(as);
        return NULL;
    }

    memset(as->PML4, 0, PAGE_SIZE * 8);

    spinlock_init(&as->lock);

    /* Share the kernel half of the top-level table. Kernel mappings live in
     * PML4 entries 256..511; copying those entries shares the kernel page
     * tables instead of rebuilding them for every process. vmm_map() clones
     * a branch when the process maps into one. */
    for (uint64_t i = 256; i < 512; i++)
        as->PML4[i] = kaddrspace.PML4[i];

    as->anon_next = MMAP_ANON_BASE;
    as->initialized = true;
    as->refs = 1;
    klogd("VMM: creating address space 0x%016lx finished\n", as);

    return as;
}
