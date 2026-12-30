/**-----------------------------------------------------------------------------

 @file    process.c
 @brief   Implementation of process related functions
 @details
 @verbatim

  New and fork process data structure which contains registers and other process
  related information. The key of fork operation is to make sure there is an
  entirely same stack and memory copy in the different virtual memory space
  of parent and child processes.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <stddef.h>

#include <string.h>

#include <proc/process.h>
#include <proc/sched.h>
#include <proc/syscall.h>
#include <fs/vfs.h>
#include <router/router.h>
#include <ipc/ipc.h>
#include <protocol.h>
#include <lib/kmalloc.h>
#include <lib/klog.h>
#include <srv/process_srv.h>
#include <lib/spinlock.h>
#include <arch/x64/cpu.h>
#include <arch/x64/smp.h>
#include <arch/x64/hpet.h>
#include <arch/x64/apic.h>
#include <arch/x64/panic.h>

static pid_t curr_pid = 1;

void fpu_save(void *buf)
{
    __asm__ volatile ("fxsave64 (%0)"::"r"(buf):"memory");
}

void fpu_restore(const void *buf)
{
    __asm__ volatile ("fxrstor64 (%0)"::"r"(buf):"memory");
}

void fpu_state_reset(void *buf)
{
    uint8_t *p = buf;

    memset(p, 0, 512);
    *(uint16_t *) (p + 0) = 0x037F;     /* x87 control word */
    *(uint32_t *) (p + 24) = 0x1F80;    /* MXCSR */
}

void *fpu_state_alloc(void)
{
    uint8_t *b = kmalloc_pages(512, __func__, __LINE__);

    if (b != NULL)
        fpu_state_reset(b);
    return b;
}

/* Global process table: an intrusive chained hash of every live process keyed by
 * pid. It turns pid lookups that used to scan every run queue into a single
 * bucket walk. */
#define PROCESS_TABLE_BUCKETS  256

static process_t *process_table[PROCESS_TABLE_BUCKETS] = { 0 };
static spinlock_t process_table_lock = { 0 };

static uint64_t process_table_bucket(pid_t pid)
{
    return pid % PROCESS_TABLE_BUCKETS;
}

static void process_table_add(process_t * t)
{
    spinlock_acquire(&process_table_lock);

    uint64_t b = process_table_bucket(t->pid);
    t->table_next = process_table[b];
    process_table[b] = t;

    spinlock_release(&process_table_lock);
}

static void process_table_remove(process_t * t)
{
    spinlock_acquire(&process_table_lock);

    uint64_t b = process_table_bucket(t->pid);
    process_t **pp = &process_table[b];
    while (*pp != NULL) {
        if (*pp == t) {
            *pp = t->table_next;
            break;
        }
        pp = &(*pp)->table_next;
    }

    spinlock_release(&process_table_lock);
}

process_t *process_lookup(pid_t pid)
{
    spinlock_acquire(&process_table_lock);

    process_t *t = process_table[process_table_bucket(pid)];
    while (t != NULL && t->pid != pid)
        t = t->table_next;

    spinlock_release(&process_table_lock);
    return t;
}

/* Replace the process working directory with a copy of cwd (or "/"). */
void process_set_cwd(process_t * t, const char *cwd)
{
    char *dup;

    if (cwd == NULL)
        cwd = "/";
    dup = kmalloc(strlen(cwd) + 1);
    if (dup == NULL)
        return;
    strcpy(dup, cwd);  // flawfinder: ignore
    if (t->cwd != NULL)
        kmfree(t->cwd);
    t->cwd = dup;
}

process_t *process_make(const char *name, void (*entry)(pid_t),
                  process_priority_t priority, process_mode_t mode,
                  addrspace_t * pas)
{
    pid_t new_pid = __atomic_fetch_add(&curr_pid, 1, __ATOMIC_RELAXED);
    if (new_pid >= PID_MAX) {
        klogw("Could not allocate pid\n");
        return NULL;
    }

    process_t *nproc = kmalloc(sizeof(process_t));
    memset(nproc, 0, sizeof(process_t));
    nproc->fpu_state = fpu_state_alloc();

    nproc->umask = 022;
    nproc->pid = new_pid;
    nproc->tgid = new_pid;
    nproc->forked = false;
    nproc->brk = 0x400100000000ULL;
    for (uint32_t i = 0; i < 16; i++)
        nproc->fd_cache[i].fd = -1;

    process_regs_t *nproc_regs = NULL;

    /* All kernel processes share the same address space */
    addrspace_t *as = NULL;

    if (mode == PROC_USER_MODE) {
        as = create_addrspace();

        nproc->kstack_limit =
            (void *) kmalloc_pages(STACK_SIZE, __func__, __LINE__);
        nproc->kstack_top = (void *)((uint8_t *) nproc->kstack_limit + STACK_SIZE);
        *(uint64_t *) nproc->kstack_limit = STACK_CANARY;

        nproc->ustack_limit = (void *)
            VIRT_TO_PHYS(kmalloc_pages(STACK_SIZE, __func__, __LINE__));
        nproc->ustack_top = (void *)((uint8_t *) nproc->ustack_limit + STACK_SIZE);

        klogi("PROC: %s process id %ld (0x%016lx) kstack 0x%016lx ustack 0x%016lx\n",
              name, nproc->pid, nproc, nproc->kstack_top,
              nproc->ustack_top);

        nproc->context = nproc->ustack_top;

        /* The user stack VA equals its physical address. The kernel reaches it
         * through the direct map, and the process through an identity mapping. */
        if (pas != NULL) {
            vmm_map(pas, (uint64_t) nproc->ustack_limit,
                    (uint64_t) nproc->ustack_limit,
                    NUM_PAGES(STACK_SIZE),
                    VMM_FLAGS_DEFAULT | VMM_FLAGS_USERMODE);
        }

        vmm_map(as, (uint64_t) nproc->ustack_limit,
                (uint64_t) nproc->ustack_limit,
                NUM_PAGES(STACK_SIZE),
                VMM_FLAGS_DEFAULT | VMM_FLAGS_USERMODE);

        vma_add(&as->vmas, (uint64_t) nproc->ustack_limit,
                (uint64_t) nproc->ustack_limit + STACK_SIZE,
                (uint64_t) nproc->ustack_limit,
                VMM_FLAGS_DEFAULT | VMM_FLAGS_USERMODE);

        nproc_regs = (process_regs_t *)
            PHYS_TO_VIRT((uint64_t) nproc->ustack_top
                         - sizeof(process_regs_t));

        nproc_regs->cs = DEFAULT_UMODE_CODE;
        nproc_regs->ss = DEFAULT_UMODE_DATA;
    } else {
        nproc->kstack_limit =
            kmalloc_pages(STACK_SIZE, __func__, __LINE__);
        nproc->kstack_top = (void *)((uint8_t *) nproc->kstack_limit + STACK_SIZE);
        *(uint64_t *) nproc->kstack_limit = STACK_CANARY;

        nproc->ustack_limit = NULL;
        nproc->ustack_top = NULL;

        klogi("PROC: %s 0x%016lx kstack 0x%016lx ustack 0x%016lx\n",
              name, nproc, nproc->kstack_top, nproc->ustack_top);

        nproc->context = nproc->kstack_top;

        nproc_regs = (process_regs_t *)((uint8_t *) nproc->kstack_top - sizeof(process_regs_t));

        nproc_regs->cs = DEFAULT_KMODE_CODE;
        nproc_regs->ss = DEFAULT_KMODE_DATA;
    }

    /* If temporarily set to NULL, CR3 switch will be disabled */
    nproc->addrspace = as;

    nproc_regs->rsp = (uint64_t) nproc->context;
    nproc_regs->rflags = DEFAULT_RFLAGS;
    nproc_regs->rip = (uint64_t) entry;
    nproc_regs->rdi = new_pid;

    nproc->mode = mode;
    if (mode == PROC_USER_MODE) {
        /* context holds a physical address; exit_context_switch runs on the
         * identity-mapped stack after the CR3 switch. */
        nproc->context = (void *)((uint64_t) nproc->ustack_top
                                  - sizeof(process_regs_t));
    } else {
        nproc->context = nproc_regs;
    }
    nproc->ppid = PID_MAX;
    nproc->priority = priority;
    nproc->last_tick = 0;
    nproc->status = PROC_READY;

    process_set_cwd(nproc, "/");
    strncpy(nproc->name, name, sizeof(nproc->name));

    handle_table_init(&nproc->handles);
    klogi("PROC: Create pid %ld with name \"%s\" (process 0x%016lx)\n",
          nproc->pid, name, nproc);

    if (mode == PROC_USER_MODE && pas != NULL) {
        vmm_set_unmap_reason("ustack_pas");
        vmm_unmap(pas, (uint64_t) nproc->ustack_limit,
                  NUM_PAGES(STACK_SIZE));
    }

    /* hpet and lapic_base live in the kernel half, which create_addrspace()
     * shares with every process. */

    process_table_add(nproc);

    return nproc;
}

process_t *process_fork(process_t * tp)
{
    if (tp->mode != PROC_USER_MODE) {
        kpanic("Process: cannot fork kernel process %ld\n", tp->pid);
    }

    process_t *tc = (process_t *) kmalloc(sizeof(process_t));
    if (tc == NULL)
        goto norm_exit;

    memcpy(tc, tp, sizeof(process_t));
    bool do_vfork = tp->vfork_request;

    tp->vfork_request = false;
    tc->vfork_request = false;
    tc->vfork_parent = 0;
    tc->vfork_child = 0;
    tc->fpu_state = NULL;
    tc->epoll_cache_sid = 0;
    tc->epoll_cache_gen = 0;
    tc->epoll_cache_n = 0;
    tc->fpu_state = fpu_state_alloc();
    if (tc->fpu_state != NULL && tp->fpu_state != NULL)
        memcpy(tc->fpu_state, tp->fpu_state, 512);

    handle_table_init(&tc->handles);
    tc->cwd = NULL;
    for (uint32_t i = 0; i < 16; i++)
        tc->fd_cache[i].fd = -1;
    process_set_cwd(tc, tp->cwd);

    pid_t new_pid = __atomic_fetch_add(&curr_pid, 1, __ATOMIC_RELAXED);

    tc->forked = true;
    tc->exit_status = 0;
    tc->exit_recorded = false;
    tc->signals.pending.sig = 0;    /* a child starts with no pending signal */

    if (do_vfork) {
        tc->addrspace = tp->addrspace;
        __atomic_fetch_add(&tc->addrspace->refs, 1, __ATOMIC_ACQ_REL);
        tc->vfork_parent = tp->pid;
        __atomic_store_n(&tp->vfork_child, new_pid, __ATOMIC_RELEASE);
    } else {
        tc->addrspace = create_addrspace();

        uint32_t len = vma_count(&tp->addrspace->vmas);

        klogi("process_fork: totally %u memory blocks (parent #%ld, child #%ld)\n",
              len, tp->pid, new_pid);

        if (vma_clone(tc->addrspace, &tp->addrspace->vmas,
                      &tc->addrspace->vmas) != 0
            || addrspace_owned_clone(tc->addrspace, tp->addrspace) != 0) {
            process_free(tc);
            return NULL;
        }
    }

    tc->pid = new_pid;
    tc->ppid = tp->pid;
    tc->tgid = new_pid;
    tc->status = PROC_READY;
    process_table_add(tc);

    tc->kstack_limit = kmalloc_pages(STACK_SIZE, __func__, __LINE__);
    memcpy(tc->kstack_limit, tp->kstack_limit, STACK_SIZE);

    uint64_t offset = 0;

    offset = (uint64_t) tc->kstack_top - (uint64_t) tp->kstack_limit;
    tc->kstack_top = (void *) ((uint64_t) tc->kstack_limit + offset);

    if ((uint64_t) tc->context >= (uint64_t) tp->kstack_limit
        && (uint64_t) tc->context <=
        (uint64_t) ((uintptr_t) tp->kstack_limit + STACK_SIZE)) {
        offset = (uint64_t) tc->context - (uint64_t) tp->kstack_limit;
        tc->context = (void *) ((uint64_t) tc->kstack_limit + offset);

        /* The saved frame uses the push_all layout (rax first), and the values
         * that point into the parent kernel stack must move to the child's:
         * rsp/rbp keep the C code running, r15 keeps the syscall return anchor
         * (mov rsp, [r15 - 16]) valid. */
        syscall_regs_t *tr = (syscall_regs_t *) tc->context;
        uint64_t lo = (uint64_t) tp->kstack_limit;
        uint64_t hi = lo + STACK_SIZE;

        if ((uint64_t) tr->rsp >= lo && (uint64_t) tr->rsp <= hi)
            tr->rsp = (uint64_t) tc->kstack_limit + ((uint64_t) tr->rsp - lo);
        if ((uint64_t) tr->rbp >= lo && (uint64_t) tr->rbp <= hi)
            tr->rbp = (uint64_t) tc->kstack_limit + ((uint64_t) tr->rbp - lo);
        if ((uint64_t) tr->r15 >= lo && (uint64_t) tr->r15 <= hi)
            tr->r15 = (uint64_t) tc->kstack_limit + ((uint64_t) tr->r15 - lo);
    }

    /* The process server clones the child's fd table after the fork; k_fork()
     * drives that and the child waits until it is done. */
    tc->fds_ready = false;

    /* hpet and lapic_base live in the kernel half, which create_addrspace()
     * shares with every process. */

    klogd("PROC: child pid %ld and parent pid %ld\n", tc->pid, tp->pid);

  norm_exit:
    return tc;
}

/* Create a thread that shares tp's address space. frame points at tp's saved
 * syscall register frame (rax first). */
process_t *process_clone(process_t * tp, uint64_t flags, uint64_t stack,
                         uint64_t tls, int32_t * ctid, void *frame)
{
    process_t *tc = (process_t *) kmalloc(sizeof(process_t));
    if (tc == NULL)
        return NULL;

    if (tp->fpu_state != NULL)
        fpu_save(tp->fpu_state);
    memcpy(tc, tp, sizeof(process_t));
    tc->fpu_state = NULL;
    tc->epoll_cache_sid = 0;
    tc->epoll_cache_gen = 0;
    tc->epoll_cache_n = 0;
    tc->vfork_request = false;
    tc->vfork_parent = 0;
    tc->vfork_child = 0;

    tc->cwd = NULL;
    process_set_cwd(tc, tp->cwd);

    pid_t tid = __atomic_fetch_add(&curr_pid, 1, __ATOMIC_RELAXED);
    if (tid >= PID_MAX) {
        kmfree(tc);
        return NULL;
    }

    tc->fpu_state = fpu_state_alloc();
    if (tc->fpu_state != NULL && tp->fpu_state != NULL)
        memcpy(tc->fpu_state, tp->fpu_state, 512);

    tc->pid = tid;
    tc->ppid = tp->pid;
    tc->tgid = tp->tgid;
    tc->is_thread = true;
    tc->forked = false;
    tc->exit_status = 0;
    tc->exit_recorded = false;
    tc->signals.pending.sig = 0;    /* a thread starts with no pending signal */
    tc->status = PROC_READY;
    tc->fds_ready = true;

    /* Share the address space. */
    __atomic_fetch_add(&tp->addrspace->refs, 1, __ATOMIC_ACQ_REL);
    tc->addrspace = tp->addrspace;

    /* A thread gets fresh capability handles and no bootinfo. */
    handle_table_init(&tc->handles);
    tc->bootinfo = NULL;

    tc->kstack_limit = kmalloc_pages(STACK_SIZE, __func__, __LINE__);
    tc->kstack_top = (void *)((uint8_t *) tc->kstack_limit + STACK_SIZE);
    *(uint64_t *) tc->kstack_limit = STACK_CANARY;

    /* Build the child's user-mode return frame on its kernel stack. Layout
     * matches pop_all + iretq: rax..r15, rip, cs, rflags, rsp, ss. */
    uint64_t *f = (uint64_t *) ((uint64_t) tc->kstack_top - 20 * 8);
    uint64_t *p = (uint64_t *) frame;
    uint64_t i;

    for (i = 0; i < 15; i++)
        f[i] = p[i];
    f[0] = 0;                   /* child returns 0 */
    f[15] = p[15];              /* resume after the syscall */
    f[16] = DEFAULT_UMODE_CODE;
    f[17] = p[17];
    f[18] = stack;
    f[19] = DEFAULT_UMODE_DATA;
    tc->context = f;

    tc->fs_base = (flags & CLONE_SETTLS) ? tls : tp->fs_base;
    tc->clear_child_tid = (flags & CLONE_CHILD_CLEARTID) ? ctid : NULL;

    process_table_add(tc);
    klogi("PROC: clone thread pid %ld in group %ld\n", tc->pid, tc->tgid);

    return tc;
}

/* Destroy an address space: drop its mappings and return its page tables and
 * PML4 to the allocator. */
static void addrspace_destroy(addrspace_t * as)
{
    /* Probe: match this PML4 against a later PFDBG. An address space destroyed
     * while one of its processes still runs is the source of the lost pages. */
    klogi("ASFREE pml4 0x%016lx refs %u\n",
          (uint64_t) VIRT_TO_PHYS((uint64_t) as->PML4), as->refs);

    vma_destroy(as, &as->vmas);
    for (int i = 0; i < 4; i++) {
        if (as->exec_cache_refs[i] != NULL) {
            vfs_file_release(as->exec_cache_refs[i], NULL);
            as->exec_cache_refs[i] = NULL;
        }
    }
    addrspace_owned_destroy(as);

    uint64_t table_count = vec_length(&as->page_tables);

    for (uint64_t i = 0; i < table_count; i++) {
        /* Each entry is the physical base of an 8-page table. */
        uint64_t phys = vec_at(&as->page_tables, i);

        pmm_free(phys, 8, __func__, __LINE__);
    }
    vec_erase_all(&as->page_tables);

    kmfree_pages((void *) as->PML4, __func__, __LINE__);
    kmfree((void *) as);
}

/* A retired address space waits here until every CPU has context-switched at
 * least once since it was queued. A freed PML4 physical page is handed to the
 * next create_addrspace() and zeroed; if a CPU still carried it in CR3, that
 * running process would lose its own code and stack and fault. The grace
 * period closes that window. */
#define ADDRSPACE_ZOMBIES   128

/** @brief Retired address space waiting for the cross-CPU grace period. */
typedef struct {
    addrspace_t *as;
    uint64_t seen[CPU_MAX];
    bool used;
} addrspace_zombie_t;

static addrspace_zombie_t addrspace_zombies[ADDRSPACE_ZOMBIES];
static spinlock_t addrspace_zombie_lock;

static uint16_t addrspace_cpu_count(void)
{
    smp_info_t *info = smp_get_info();

    if (info == NULL || info->num_cpus == 0)
        return 1;

    return info->num_cpus;
}

void process_free_addrspace(addrspace_t * as)
{
    if (as == NULL
        || __atomic_fetch_sub(&as->refs, 1, __ATOMIC_ACQ_REL) != 1)
        return;

    uint16_t ncpu = addrspace_cpu_count();

    spinlock_acquire(&addrspace_zombie_lock);

    for (uint32_t i = 0; i < ADDRSPACE_ZOMBIES; i++) {
        if (addrspace_zombies[i].used)
            continue;

        addrspace_zombies[i].used = true;
        addrspace_zombies[i].as = as;
        for (uint16_t c = 0; c < CPU_MAX; c++)
            addrspace_zombies[i].seen[c] =
                (c < ncpu) ? sched_cpu_switch_seq(c) : 0;
        spinlock_release(&addrspace_zombie_lock);
        return;
    }

    spinlock_release(&addrspace_zombie_lock);

    /* The queue is sized far above the number of live address spaces; if it
     * ever fills, free at once rather than leak. */
    klogw("MM: address-space zombie queue full, freeing PML4 0x%016lx\n",
          as->PML4);
    addrspace_destroy(as);
}

/* Free retired address spaces whose grace period has closed. Runs from each
 * CPU's idle loop while holding nothing else. */
void addrspace_reap(void)
{
    uint16_t ncpu = addrspace_cpu_count();

    spinlock_acquire(&addrspace_zombie_lock);

    for (uint32_t i = 0; i < ADDRSPACE_ZOMBIES; i++) {
        if (!addrspace_zombies[i].used)
            continue;

        bool safe = true;

        for (uint16_t c = 0; c < ncpu; c++) {
            if (sched_cpu_switch_seq(c) == addrspace_zombies[i].seen[c]) {
                safe = false;
                break;
            }
        }
        if (!safe)
            continue;

        addrspace_t *as = addrspace_zombies[i].as;

        addrspace_zombies[i].used = false;
        addrspace_zombies[i].as = NULL;

        spinlock_release(&addrspace_zombie_lock);
        addrspace_destroy(as);
        spinlock_acquire(&addrspace_zombie_lock);
    }

    spinlock_release(&addrspace_zombie_lock);
}

void process_free(process_t * t)
{
    if (t->mode != PROC_USER_MODE) {
        kpanic("Process: cannot free kernel process %ld\n", t->pid);
    }

    process_table_remove(t);
    tty_pgrp_forget(t->pid);

    kmfree_pages((void *) t->kstack_limit, __func__, __LINE__);
    if (t->fpu_state != NULL)
        kmfree_pages(t->fpu_state, __func__, __LINE__);

    /* Threads share the address space. Free it and its mappings only after the
     * last thread leaves. */
    if (t->addrspace != NULL)
        process_free_addrspace(t->addrspace);

    handle_table_destroy(&t->handles);

    if (t->cwd != NULL)
        kmfree(t->cwd);

    if (t->bootinfo != NULL)
        kmfree(t->bootinfo);

    kmfree(t);
}
