/**-----------------------------------------------------------------------------

 @file    vma.h
 @brief   Virtual memory areas
 @details
 @verbatim

  One sorted area per user mapping. A VMA owns the physical allocation behind
  its pages; kernel buffers stay in the address space owned list.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stdint.h>

/**
 * @brief One user virtual memory area
 */
typedef struct {
    uint64_t start;
    uint64_t end;
    uint64_t paddr;
    uint64_t flags;
    /* 1 when paddr is the base of the kmalloc_pages chunk backing this VMA, so
     * a full unmap may free it. A VMA produced by splitting a partial overlap
     * shares its chunk with a sibling and sets this to 0 (the chunk is left to
     * leak rather than freed twice or freed under a live mapping). */
    uint8_t owns_alloc;
    /* Non-NULL for a mapping backed by a shared memory object (VFS file cache).
     * mobj_off is the byte offset in that object corresponding to start. */
    void *mobj;
    uint64_t mobj_off;
} vma_t;

/**
 * @brief Sorted VMA table
 */
typedef struct {
    vma_t *tab;
    uint32_t len;
    uint32_t cap;
} vma_map_t;

struct addrspace;
struct mem_map;

void vma_init(vma_map_t * map);
void vma_destroy(struct addrspace *as, vma_map_t * map);
uint32_t vma_count(const vma_map_t * map);
int vma_add(vma_map_t * map, uint64_t start, uint64_t end, uint64_t paddr,
            uint64_t flags);
int vma_set_memobj(vma_map_t * map, uint64_t start, void *mobj,
                   uint64_t off);
void vma_remove_range(struct addrspace *as, vma_map_t * map, uint64_t start,
                      uint64_t end);
int vma_clone(struct addrspace *dst_as, const vma_map_t * src,
              vma_map_t * dst);
