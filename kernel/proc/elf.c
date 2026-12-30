/**-----------------------------------------------------------------------------

 @file    elf.c
 @brief   Implementation of ELF file loading and handling functions
 @details
 @verbatim

  This file contains the implementation of functions required to load and handle
  ELF (Executable and Linkable Format) files within the HanOS Kernel. It includes
  functions to read ELF headers, program headers, section headers, and symbols.
  It also handles memory mapping and dynamic linking where necessary.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <string.h>

#include <proc/elf.h>
#include <proc/process.h>
#include <lib/klib.h>
#include <lib/klog.h>
#include <fs/vfs.h>
#include <mm/mm.h>
#include <arch/x64/panic.h>

#define RTDL_ADDR       0x40000000

#define IS_TEXT(p)      (p.flags & PF_X)
#define IS_DATA(p)      (p.flags & PF_W)
#define IS_BSS(p)       (p.filesz < p.memsz)

static bool debug_info = false;

int32_t elf_find_symbol_table(elf_hdr_t * hdr, elf_shdr_t * shdr)
{
    for (uint64_t i = 0; i < hdr->shnum; i++) {
        if (shdr[i].type == SHT_SYMTAB) {
            return i;
        }
    }

    return -1;
}

void *elf_find_sym(const char *name, elf_shdr_t * shdr,
                   elf_shdr_t * shdr_sym, const char *src, char *dst)
{
    elf_sym_t *syms = (elf_sym_t *) (src + shdr_sym->offset);
    const char *strings = src + shdr[shdr_sym->link].offset;

    for (uint64_t i = 0; i < shdr_sym->size / sizeof(elf_sym_t); i += 1) {
        if (strcmp(name, strings + syms[i].name) == 0) {
            return dst + syms[i].value;
        }
    }

    return NULL;
}

static int access_ok_elf_range(vma_map_t * vmap, uint64_t start, uint64_t end)
{
    uint64_t aligned_end = (end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    if (end == start)
        return 0;
    for (uint32_t i = 0; i < vmap->len; i++)
        if (start < vmap->tab[i].end && aligned_end > vmap->tab[i].start)
            return -1;
    return 0;
}

/* Need to free aux->phaddr after calling elf_load()  ... */
int64_t elf_load(process_t * process, const char *path_name, uint64_t * entry,
                 auxval_t * aux)
{
    uint8_t *elf_buff = NULL;
    uint64_t elf_len = 0;
    void *elf_tok = NULL;

    bool has_dynamic_linking = false;
    auxval_t dynamic_aux = { 0 };

    elf_phdr_t *phdr = NULL;
    elf_shdr_t *shdr = NULL;
    uint64_t *phaddr = NULL;
    bool load_failed = false;
    bool keep_token = false;

    mem_map_t m;
    m.flags = VMM_FLAGS_DEFAULT | VMM_FLAGS_USERMODE;

    const char *fn = path_name;

    if (vfs_load_file_ref(fn, &elf_buff, &elf_len, &elf_tok) != 0
        || elf_buff == NULL) {
        /* The image could not be read (for example the /data drive dropped).
         * Keep this distinct from a malformed ELF header. */
        load_failed = true;
        goto err_exit;
    }

    if (debug_info && elf_len >= 3) {
        klogd("ELF(%s): read %ld bytes [0x%02lx 0x%02lx 0x%02lx ...] "
              "from %s\n", path_name, elf_len,
              elf_buff[0], elf_buff[1], elf_buff[2], fn);
    }

    elf_hdr_t hdr = { 0 };
    memcpy(&hdr, elf_buff, sizeof(elf_hdr_t));

    if (hdr.magic != ELF_MAGIC)
        goto err_exit;
    if (hdr.elf[EI_CLASS] != 0x02)
        goto err_exit;
    if (hdr.elf[EI_DATA] != BITS_LE)
        goto err_exit;
    if (hdr.elf[EI_OSABI] != ABI_SYSV)
        goto err_exit;
    if (hdr.machine != ARCH_X86_64)
        goto err_exit;

    aux->entry = hdr.entry;
    aux->shdr = 0;
    aux->base = 0;
    if (hdr.type == ET_SHARED)
        aux->entry += RTDL_ADDR;
    aux->phdr = 0;
    aux->phnum = hdr.phnum;
    aux->phentsize = hdr.phentsize;

    if (debug_info) {
        klogd("ELF(%s): entry address 0x%016lx, type %ld, size %ld (%ld)\n",
              path_name, hdr.entry, hdr.type, hdr.phentsize,
              sizeof(elf_phdr_t));
    }

    phdr =
        kmalloc_pages(hdr.phnum * sizeof(elf_phdr_t), __func__, __LINE__);
    if (!phdr)
        goto err_exit;
    memcpy(phdr, elf_buff + hdr.phoff, hdr.phnum * sizeof(elf_phdr_t));

    m.vaddr = (uint64_t) phdr;
    m.paddr = VIRT_TO_PHYS(phdr);
    m.np = NUM_PAGES(hdr.phnum * sizeof(elf_phdr_t));
    m.kind = 1;

    addrspace_owned_add(process->addrspace, &m);

    phaddr =
        (uint64_t *) kmalloc_pages(hdr.phnum * sizeof(uint64_t), __func__,
                                   __LINE__);
    if (phaddr == NULL)
        goto err_exit;
    aux->phaddr = (uint64_t) phaddr;

    m.vaddr = (uint64_t) phaddr;
    m.paddr = VIRT_TO_PHYS(phaddr);
    m.np = NUM_PAGES(hdr.phnum * sizeof(uint64_t));
    m.kind = 1;

    addrspace_owned_add(process->addrspace, &m);

    for (uint64_t i = 0; i < hdr.phnum; i++) {
        phaddr[i] = (uint64_t) NULL;

        if (phdr[i].type == PT_INTERP && phdr[i].filesz > 0
            && !has_dynamic_linking) {
            char *rdtl_path = (char *) kmalloc(phdr[i].filesz + 1);
            if (rdtl_path != NULL) {
                memcpy(rdtl_path, &(elf_buff[phdr[i].offset]),
                       phdr[i].filesz);
                rdtl_path[phdr[i].filesz] = '\0';
                if (debug_info) {
                    klogd("ELF(%s): %ld hdr has dynamic linking from %s\n",
                          path_name, i, rdtl_path);
                }
                has_dynamic_linking = true;
                if (elf_load(process, rdtl_path, NULL, &dynamic_aux) != 0)
                    has_dynamic_linking = false;
                aux->base = RTDL_ADDR;
                kmfree(rdtl_path);
            }
            continue;
        }

        if (phdr[i].type == PT_PHDR) {
            if (debug_info) {
                klogd("ELF(%s): %ld hdr is entry for header table itself "
                      "(paddr 0x%016lx, vaddr 0x%016lx)\n",
                      path_name, i, phdr[i].paddr, phdr[i].vaddr);
            }
            aux->phdr = phdr[i].vaddr;
            if (hdr.type == ET_SHARED)
                aux->phdr += RTDL_ADDR;
            continue;
        }

        if (phdr[i].type != PT_LOAD) {
            if (debug_info) {
                klogd("ELF(%s): %ld hdr is not load header (type 0x%016lx)\n",
                      path_name, i, phdr[i].type);
            }
            continue;
        }

        /* In the below part of this loop, only PT_LOAD will be processed. */
        if (debug_info) {
            if (IS_TEXT(phdr[i])) {
                klogd("ELF(%s): %ld hdr is text program header <<<\n",
                      path_name, i);
            } else if (IS_DATA(phdr[i])) {
                klogd("ELF(%s): %ld hdr is data program header <<<\n",
                      path_name, i);
            }

            if (IS_BSS(phdr[i])) {
                klogd("ELF(%s): %ld hdr is bss program header <<<\n",
                      path_name, i);
            }
        }

        uint64_t misalign = phdr[i].vaddr & (PAGE_SIZE - 1);
        uint64_t page_count =
            DIV_ROUNDUP(misalign + phdr[i].memsz, PAGE_SIZE);

        uint64_t pf = VMM_FLAGS_DEFAULT | VMM_FLAGS_USERMODE;
        if (phdr[i].flags & PF_W)
            pf |= VMM_FLAG_READWRITE;
        else
            pf &= ~VMM_FLAG_READWRITE;

        uint64_t virt = phdr[i].vaddr - misalign;
        if (hdr.type == ET_SHARED)
            virt += RTDL_ADDR;

        uint64_t delta = (hdr.type == ET_SHARED) ? RTDL_ADDR : 0;
        vma_map_t *vmap = &process->addrspace->vmas;

        /* A read-only segment from a cached executable can map the cache pages
         * directly, avoiding a full allocate/zero/copy of the image text. */
        if (elf_tok != NULL
            && (hdr.type == ET_EXEC || hdr.type == ET_SHARED)
            && !(phdr[i].flags & PF_W)
            && phdr[i].filesz == phdr[i].memsz
            && (phdr[i].offset & (PAGE_SIZE - 1)) == 0
            && (phdr[i].vaddr & (PAGE_SIZE - 1)) == 0
            && phdr[i].filesz > 0
            && ((uint64_t) elf_buff & (PAGE_SIZE - 1)) == 0
            && phdr[i].offset + phdr[i].filesz <= elf_len
            && access_ok_elf_range(vmap, virt,
                                   virt + phdr[i].filesz) == 0) {
            bool have_slot = keep_token;

            if (!have_slot) {
                for (int j = 0; j < 4; j++) {
                    if (process->addrspace->exec_cache_refs[j] == NULL) {
                        process->addrspace->exec_cache_refs[j] = elf_tok;
                        keep_token = true;
                        have_slot = true;
                        break;
                    }
                }
            }
            if (have_slot) {
                uint64_t full = phdr[i].filesz / PAGE_SIZE;
                uint64_t tail = phdr[i].filesz % PAGE_SIZE;
                uint64_t cphys = VIRT_TO_PHYS((uint64_t) elf_buff)
                    + phdr[i].offset;

                if (full > 0) {
                    uint64_t start = virt;
                    uint64_t end = start + full * PAGE_SIZE;

                    vmm_map(process->addrspace, start, cphys, full, pf);
                    if (vma_add(vmap, start, end, cphys, pf) == 0) {
                        for (uint32_t k = 0; k < vmap->len; k++)
                            if (vmap->tab[k].start == start)
                                vmap->tab[k].owns_alloc = 0;
                    }
                }
                if (tail > 0) {
                    uint64_t start = virt + full * PAGE_SIZE;
                    uint8_t *page = kmalloc_pages(PAGE_SIZE,
                                                  __func__, __LINE__);

                    if (page == NULL)
                        kpanic("ELF(%s): cannot alloc tail page",
                               path_name);
                    memcpy(page, elf_buff + phdr[i].offset + full * PAGE_SIZE,
                           tail);
                    uint64_t tphys = VIRT_TO_PHYS((uint64_t) page);

                    vmm_map(process->addrspace, start, tphys, 1, pf);
                    vma_add(vmap, start, start + PAGE_SIZE, tphys, pf);
                }
                phaddr[i] = cphys;
                continue;
            }
        }

        /* Two PT_LOAD segments can share a boundary page: a BSS segment's
         * page-aligned vaddr can fall on the last page of the preceding data
         * segment. Preserve the existing mapping of that page and back with
         * fresh zero pages only the pages that no earlier segment mapped. */
        uint64_t pre = 0;

        while (pre < page_count) {
            uint64_t va = virt + pre * PAGE_SIZE;
            bool mapped = false;

            for (uint32_t vi = 0; vi < vmap->len; vi++) {
                if (va >= vmap->tab[vi].start && va < vmap->tab[vi].end) {
                    mapped = true;
                    break;
                }
            }
            if (!mapped)
                break;
            pre++;
        }

        uint64_t new_count = page_count - pre;
        uint64_t addr = 0;

        if (new_count > 0) {
            addr = VIRT_TO_PHYS(kmalloc_pages(new_count * PAGE_SIZE,
                                              __func__, __LINE__));
            if (!addr) {
                kpanic("ELF(%s): cannot alloc %ld bytes memory",
                       path_name, new_count * PAGE_SIZE);
            }
            memset((void *) PHYS_TO_VIRT(addr), 0,
                   PAGE_SIZE * new_count);
            vmm_map(process->addrspace, virt + pre * PAGE_SIZE, addr,
                    new_count, pf);
            vma_add(vmap, virt + pre * PAGE_SIZE,
                    virt + page_count * PAGE_SIZE, addr, pf);
        }
        phaddr[i] = addr;

        if (debug_info) {
            klogd("ELF(%s): as 0x%016lx - %ld bytes, map 0x%lx to virt 0x%016lx, "
                  "PML4 0x%016lx, pages %ld pre %ld\n",
                  path_name, process->addrspace, phdr[i].memsz, addr, virt,
                  process->addrspace == NULL ? NULL : process->addrspace->PML4,
                  page_count, pre);
        }

        uint64_t dst = phdr[i].vaddr + delta;
        uint64_t copied = 0;

        while (copied < phdr[i].filesz) {
            uint64_t va = dst & ~(PAGE_SIZE - 1);
            uint64_t off = dst & (PAGE_SIZE - 1);
            uint64_t chunk = PAGE_SIZE - off;
            uint64_t phys = 0;

            if (chunk > phdr[i].filesz - copied)
                chunk = phdr[i].filesz - copied;
            if (new_count > 0 && dst >= virt + pre * PAGE_SIZE
                && dst < virt + page_count * PAGE_SIZE)
                phys = addr + (dst - (virt + pre * PAGE_SIZE));
            else {
                for (uint32_t vi = 0; vi < vmap->len; vi++) {
                    if (va >= vmap->tab[vi].start && va < vmap->tab[vi].end) {
                        phys = vmap->tab[vi].paddr
                            + (va - vmap->tab[vi].start);
                        break;
                    }
                }
            }
            if (phys != 0)
                memcpy((void *) PHYS_TO_VIRT(phys),
                       elf_buff + phdr[i].offset + copied, chunk);
            dst += chunk;
            copied += chunk;
        }

        if (debug_info) {
            klogd("ELF(%s): %ld hdr's process binary file size %ld "
                  "(mem size %ld) bytes >>>\n",
                  path_name, i, phdr[i].filesz, phdr[i].memsz);
        }
        /* Need to free in some other places */
    }

    if (debug_info) {
        shdr =
            kmalloc_pages(hdr.shnum * sizeof(elf_shdr_t), __func__, __LINE__);
        if (!shdr)
            goto err_exit;

        memset(shdr, 0, hdr.shnum * sizeof(elf_shdr_t));
        m.vaddr = (uint64_t) shdr;
        m.paddr = VIRT_TO_PHYS(shdr);
        m.np = NUM_PAGES(hdr.shnum * sizeof(elf_shdr_t));
        m.kind = 1;

        addrspace_owned_add(process->addrspace, &m);

        aux->shdr = (uint64_t) shdr;
        memcpy(shdr, elf_buff + hdr.shoff, hdr.shnum * sizeof(elf_shdr_t));

        char *header_strs = (char *) &elf_buff[shdr[hdr.shstrndx].offset];
        if (debug_info) {
            for (uint64_t k = 0; k < hdr.shnum; k++) {
                klogd("ELF(%s): %ld 0x%016lx type %ld \"%s\", offset %ld, size %ld\n",
                      path_name, k, shdr[k].addr, shdr[k].type,
                      &header_strs[shdr[k].name], shdr[k].offset,
                      shdr[k].size);
            }
            klogd("ELF(%s): dumping headers finished\n", path_name);
        }

        int32_t symbol_table_index = elf_find_symbol_table(&hdr, shdr);

        if (debug_info) {
            klogd("ELF(%s): symbol table index is %ld (0x%016lx)\n", path_name,
                  symbol_table_index, symbol_table_index);
        }

        if ((uint32_t) symbol_table_index != (uint32_t) 0xFFFFFFFF) {
            elf_shdr_t *shdr_sym = (elf_shdr_t *) (shdr + symbol_table_index);
            elf_sym_t *syms =
                (elf_sym_t *) ((uint8_t *) elf_buff + shdr_sym->offset);

            if (debug_info) {
                klogd("ELF(%s): shdr=0x%016lx (%ld*%ld), shdr_sym->link=%ld\n",
                      path_name, shdr, hdr.shnum, sizeof(elf_shdr_t),
                      shdr_sym->link);
            }

            const char *strings =
                (char *) elf_buff + shdr[shdr_sym->link].offset;

            if (debug_info) {
                klogd("ELF(%s): shdr_sym=0x%016lx, syms=0x%016lx, strings=0x%016lx\n",
                      path_name, shdr_sym, syms, strings);
            }

            for (uint64_t i = 0; i < shdr_sym->size / sizeof(elf_sym_t);
                 i += 1) {
                if (strcmp("main", strings + syms[i].name) == 0) {
                    klogd("ELF(%s): Found entry function (main) with len %ld, "
                          "session idx %ld, value 0x%016lx\n",
                          path_name, syms[i].size, syms[i].shndx,
                          syms[i].value);
                }
            }
        }
    }

    if (has_dynamic_linking) {
        if (entry != NULL)
            *entry = dynamic_aux.entry;
    } else {
        if (entry != NULL)
            *entry = aux->entry;
    }

    klogd("ELF(%s): Read header with phnum %ld, shnum %ld, entry 0x%016lx\n",
          path_name, hdr.phnum, hdr.shnum, hdr.entry);

    if (!keep_token)
        vfs_file_release(elf_tok, elf_buff);
    /* phdr, phaddr and shdr live until the process address space is freed. */
    return 0;

  err_exit:
    if (load_failed)
        kloge("ELF(%s): cannot read image (I/O error)\n", path_name);
    else
        kloge("ELF(%s): File header error\n", path_name);

    if (phdr)
        kmfree(phdr);
    if (phaddr)
        kmfree(phaddr);
    if (shdr)
        kmfree(shdr);
    if (!keep_token)
        vfs_file_release(elf_tok, elf_buff);

    return -1;
}
