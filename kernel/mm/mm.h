/**-----------------------------------------------------------------------------

 @file    mm.h
 @brief   Definition of memory management related data structures
 @details
 @verbatim

  Memory management is a critical part of any operating system kernel.
  Providing a quick way for programs to allocate and free memory on a
  regular basis is a major responsibility of the kernel.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include <3rd-party/boot/limine.h>
#include <lib/spinlock.h>
#include <lib/vector.h>
#include <mm/vma.h>

#define PAGE_SIZE               4096
#define BMP_PAGES_PER_BYTE      8

#define MEM_VIRT_OFFSET         0xffff800000000000

#define VIRT_TO_PHYS(a)         (((uint64_t)(a)) - MEM_VIRT_OFFSET)
#define PHYS_TO_VIRT(a)         (((uint64_t)(a)) + MEM_VIRT_OFFSET)

/* This address should be same with linker.ld */
#define KERNEL_CODE_OFFSET      0xffffffff80200000

#define NUM_PAGES(num)          (((num) + PAGE_SIZE - 1) / PAGE_SIZE)
#define PAGE_ALIGN_UP(num)      (NUM_PAGES(num) * PAGE_SIZE)

#define KB                      ((uint64_t) 1024)
#define MB                      (1024 * KB)
#define GB                      (1024 * MB)

#define MAX_MEM_TOTAL_SIZE      (1024 * GB)
#define MAX_MEM_BMP_SIZE        (NUM_PAGES(MAX_MEM_TOTAL_SIZE) / BMP_PAGES_PER_BYTE)
/* Upper bound on RAM the kernel hands to the allocator. Address spaces share
 * the kernel page tables, so a larger bound costs no per-process work. */
#define MAX_MEM_USABLE_SIZE     MAX_MEM_TOTAL_SIZE

/**
 * @brief Physical memory usage counters and allocation bitmap
 */
typedef struct {
    uint64_t phys_limit;
    uint64_t total_size;
    uint64_t free_size;

    uint8_t *bitmap;
} mem_info_t;

/**
 * @brief Description of one mapped virtual memory range
 */
typedef struct {
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t flags;
    uint64_t np;
    uint32_t kind;              /* 0 user mapping, 1 kernel buffer */
} mem_map_t;

void pmm_init(struct limine_memmap_response *map, uint64_t higher_half);
uint64_t pmm_get(uint64_t numpages, uint64_t baseaddr,
                 const char *func, int64_t line);
void pmm_free(uint64_t addr, uint64_t numpages,
              const char *func, int64_t line);
bool pmm_alloc(uint64_t addr, uint64_t numpages);
void pmm_dump_usage(void);
uint64_t pmm_get_total_memory(void);
uint64_t pmm_get_total_bytes(void);
uint64_t pmm_get_free_bytes(void);
void pmm_register_bitmap_allocator(void);
void pmm_register_buddy_allocator(void);

#define VMM_FLAG_PRESENT        (1 << 0)        /* P   */
#define VMM_FLAG_READWRITE      (1 << 1)        /* R/W */
#define VMM_FLAG_USER           (1 << 2)        /* U/S */
#define VMM_FLAG_WRITETHROUGH   (1 << 3)        /* PWT */
#define VMM_FLAG_CACHE_DISABLE  (1 << 4)        /* PCD */
#define VMM_FLAG_PAT            (1 << 7)        /* PAT */

#define VMM_FLAGS_DEFAULT       (VMM_FLAG_PRESENT | VMM_FLAG_READWRITE)

/* According to Intel's manual, only when CACHE_DISABLE and WRITETHROUGH
 * are both set to 1, the MMIO will be strong uncacheable (UC) which can
 * meet requirements of some memory regions, e.g., xAPIC memory address.
 * If we only set CACHE_DISABLE value, thw writing operation will be halt
 * when running on NEC VersaPro which has a i5-6200U CPU.
 */
#define VMM_FLAGS_MMIO          (VMM_FLAGS_DEFAULT | VMM_FLAG_CACHE_DISABLE \
                                | VMM_FLAG_WRITETHROUGH)

/* Write-combining for framebuffer: PCD=1,PWT=0 selects PAT index 2.
 * After pat_init() changes index 2 to WC, fb writes become much faster.
 */
#define VMM_FLAGS_FB_WC         (VMM_FLAGS_DEFAULT | VMM_FLAG_CACHE_DISABLE)

#define VMM_FLAGS_USERMODE      (VMM_FLAGS_DEFAULT | VMM_FLAG_USER)

#define PAGE_TABLE_ENTRIES      512
#define MMAP_ANON_BASE          0x80000000000ULL

/**
 * @brief Virtual address space: top-level page table, mappings and lock
 */
typedef struct addrspace {
    uint64_t *PML4;
    vec_struct(uint64_t) page_tables;   /* physical bases of owned tables */
    vec_struct(mem_map_t) owned_list;   /* kernel buffers, never user mapped */
    vma_map_t vmas;                      /* user mappings */
    uint64_t anon_next;                  /* next free anonymous vaddr */
    uint32_t refs;
    spinlock_t lock;
    bool initialized;
    /* Borrowed executable-image cache entries mapped read-only into this space. */
    void *exec_cache_refs[4];
} addrspace_t;

extern addrspace_t kaddrspace;

void vmm_init(struct limine_memmap_response *map,
              struct limine_kernel_address_response *kernel);

void vmm_map(addrspace_t * addrspace, uint64_t vaddr, uint64_t paddr,
             uint64_t np, uint64_t flags);
void vmm_unmap(addrspace_t * addrspace, uint64_t vaddr, uint64_t np);
uint64_t vmm_get_paddr(addrspace_t * addrspace, uint64_t vaddr);
uint64_t vmm_query(addrspace_t * addrspace, uint64_t vaddr);
bool vmm_fault_remap(addrspace_t * as, uint64_t vaddr);
void vmm_set_unmap_reason(const char *why);
void vmm_map_process_phys(addrspace_t * addrspace, uint64_t vaddr,
                       uint64_t paddr, uint64_t np, uint64_t flags);
void addrspace_owned_add(addrspace_t * as, const mem_map_t * m);
int addrspace_owned_clone(addrspace_t * dst, addrspace_t * src);
void addrspace_owned_destroy(addrspace_t * as);

addrspace_t *create_addrspace(void);
