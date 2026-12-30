/**-----------------------------------------------------------------------------

 @file    process.h
 @brief   Definition of process related functions
 @details
 @verbatim

  Create and return process data structure which contains registers and other process
  related information.

  Below is interrupt related information.

  When the CPU calls the interrupt handlers, it changes the value in the RSP
  register to the value specified in the IST, and if there is none, the stack
  stays the same. Onto the new stack, the CPU pushes these values in this order:

    SS:RSP (original RSP) -> RFLAGS -> CS -> RIP

  CS is padded to form a quadword. RIP stores code address.

  If the interrupt is called from a different ring, SS is set to 0, indicating a
  null selector. The CPU will modify the RFLAGS register, setting the TF, NT, and
  RF bits to 0. If the gate type is a trap gate, the CPU will clear the interrupt
  flag.

  The CPU will load the segment-selector value from the associated IDT descriptor
  into CS, and check to ensure that CS is a valid code segment selector.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <lib/time.h>
#include <lib/vector.h>
#include <arch/x64/smp.h>
#include <mm/mm.h>
#include <fs/vfs.h>
#include <proc/signal.h>
#include <ipc/object.h>
#include <bootinfo.h>

#define DEFAULT_KMODE_CODE      0b00101000      /* 0x28 */
#define DEFAULT_KMODE_DATA      0b00110000      /* 0x30 */

/*
 * User Mode Refer:
 *  http://jamesmolloy.co.uk/tutorial_html/10.-User%20Mode.html
 *
 * The x86 is strange in that there is no direct way to switch to user mode. The
 * only way one can reach user mode is to return from an exception that began in
 * user mode. The only method of getting there in the first place is to set up the
 * stack as if an exception in user mode had occurred, then executing an exception
 * return instruction (IRET).
 *
 *  - The instruction to continue execution at - the value of EIP.
 *  - The code segment selector to change to.
 *  - The value of the EFLAGS register to load.
 *  - The stack pointer to load.
 *  - The stack segment selector to change to.
 *
 * The EIP, EFLAGS and ESP register values should be easy to work out, but the
 * CS and SS values are slightly more difficult.
 *
 * When we set up our GDT we set up 5 selectors - the NULL selector, a code segment
 * selector for kernel mode, a data segment selector for kernel mode, a code
 * segment selector for user mode, and a data segment selector for user mode.
 *
 * They are all 8 bytes in size, so the selector indices are:
 *
 *  - 0x00: Null descriptor
 *  - 0x08: Kernel code segment
 *  - 0x10: Kernel data segment
 *  - 0x18: User code segment
 *  - 0x20: User data segment
 *
 * For user mode we want to use selectors 0x18 and 0x20. However, it's not quite
 * that straightforward. Because the selectors are all 8 bytes in size, the two
 * least significant bits of the selector will always be zero. Intel use these
 * two bits to represent the RPL - the Requested Privilege Level. These have
 * currently been zero because we were operating in ring 0, but now that we want
 * to move to ring three we must set them to '3'. If you wish to know more about
 * the RPL and segmentation in general, you should read the intel manuals. There
 * is far too much information for me to explain everything here.
 *
 * So, this means that our code segment selector will be (0x18 | 0x3 = 0x1b), and
 * our data segment selector will be (0x20 | 0x3 = 0x23).
 *
 */
#define DEFAULT_UMODE_DATA      0b00111011      /* 0x3b */
#define DEFAULT_UMODE_CODE      0b01000011      /* 0x43 */

/* ----- EFLAGS Register -----
 * 0        CF  Carry flag
 * 2        PF  Parity flag
 * 4        AF  Auxiliary flag
 * 6        ZF  Zero flag
 * 7        SF  Sign flag
 * 8        TF  Trap flag
 * 9        IF  Interrupt enable flag
 * 10       DF  Direction flag
 * 11       OF  Overflow flag
 * 12-13    IOPL    I/O privilege level
 * 14       NT  Nested process flag
 * 16       RF  Resume flag
 * 17       VM  Virtual 8086 mode flag
 * 18       AC  Alignment check
 * 19       VIF Virtual interrupt flag
 * 20       VIP Virtual interrupt pending
 * 21       ID  Able to use CPUID instruction
 *
 * You may notice that we disabled interrupts before starting the mode switch. A
 * problem now occurs - how do we re-enable interrupts? You'll find that
 * executing sti in user mode will cause a general protection fault, however if
 * we enable interrupts before we do our IRET, we may be interrupted at a bad
 * time.
 *
 * A solution presents itself if you know how the sti and cli instructions work
 * - they just set the 'IF' flag in EFLAGS. Wikipedia tells us that the IF flag
 * has a mask of 0x200, so what you could do, is insert these lines just after
 * the 'pushf' in the asm above:
 *
 *  pop %eax  ; Get EFLAGS back into EAX. The only way to read EFLAGS is to pushf
 *            ; then pop.
 *  or %eax, $0x200 ; Set the IF flag.
 *  push %eax ; Push the new EFLAGS value back onto the stack. 
 *
 */
#define DEFAULT_RFLAGS          0b0000001000000010      /* 0x0202 */

#define PID_MAX                 UINT64_MAX
#define PID_NONE                0

typedef uint64_t pid_t;
typedef uint8_t process_priority_t;

typedef struct[[gnu::packed]] {
    uint64_t entry;
    uint64_t phdr;
    uint64_t phaddr;
    uint16_t phentsize;
    uint16_t phnum;
    uint64_t shdr;
    uint16_t shnum;
    uint64_t base;              /* interpreter load base for AT_BASE */
} auxval_t;

typedef enum {
    PROC_KERNEL_MODE,
    PROC_USER_MODE
} process_mode_t;

typedef enum {
    PROC_READY,
    PROC_RUNNING,
    PROC_SLEEPING,
    PROC_DEAD,
    PROC_UNKNOWN
} process_status_t;

typedef struct[[gnu::packed]] {
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rbp;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} process_regs_t;

typedef enum {
    EVENT_UNDEFINED = 1,
    EVENT_KEY_PRESSED,
    EVENT_CHILD_EXIT,
    EVENT_IPC
} event_type_t;

typedef uint64_t event_para_t;

/**
 * @brief Typed event together with its argument, used to wake a process
 */
typedef struct {
    event_type_t type;
    event_para_t para;
} event_t;

/**
 * @brief Signal dispositions and mask of a process
 */
typedef struct {
    spinlock_t lock;
    sigaction_t actions[NSIG];
    sigset_t mask;
    sigset_t pending;
} signal_state_t;

/**
 * @brief Kernel process control block
 *
 * Holds the saved CPU context, scheduling state, parent/child links,
 * granted capability handles and the address space of a process.
 */
typedef struct {
    int32_t fd;
    int32_t kind;
    int32_t svc;
    int64_t sfd;
    uint64_t size;
    uint64_t seek;
} fd_cache_entry_t;

typedef struct process {
    /* Saved CPU context (restored by exit_context_switch) and the kernel and
     * user stacks the process uses. */
    void *context;
    void *fpu_state;            /* 512-byte FXSAVE area, 16-byte aligned */
    void *kstack_top;
    void *kstack_limit;
    void *ustack_top;
    void *ustack_limit;

    /* Identity and scheduling state. */
    pid_t pid;
    pid_t ppid;
    pid_t tgid;                 /* thread group id; equals pid for a leader */
    uint32_t uid;               /* effective user id; 0 is root */
    uint32_t gid;               /* effective group id; 0 is root */
    uint32_t umask;             /* mode bits cleared on create */
    bool is_thread;
    int32_t *clear_child_tid;   /* CLONE_CHILD_CLEARTID target */
    pid_t fork_retval;          /* set by do_context_switch for fork */
    process_priority_t priority;
    uint64_t last_tick;
    uint64_t wakeup_time;
    event_t wakeup_event;
    void *wakeup_key;               /* opaque wake key for EVENT_IPC */
    bool wakeup_pending;            /* a wake arrived before the process slept */
    void *poll_key;                 /* wake key while blocked in poll() */
    process_status_t status;
    process_mode_t mode;
    bool forked;
    bool fds_ready;                 /* child's fd table cloned after fork */
    bool vfork_request;             /* parent asks fork to create a vfork child */
    pid_t vfork_parent;             /* parent pid while a vfork child shares space */
    pid_t vfork_child;              /* child pid the vfork parent is waiting for */

    /* Global process table chain (pid -> process lookup). */
    struct process *table_next;

    /* Capability handles and resources granted by the kernel. */
    handle_table_t handles;         /* per-process capability handles */
    bootinfo_t *bootinfo;           /* server startup resources */
    io_port_range_t io_ports[BOOTINFO_MAX_IO_RANGES];
    uint8_t io_port_count;

    int64_t errno;
    int64_t exit_status;            /* status to hand to the parent's wait */
    bool exit_recorded;             /* process server already holds the status */

    /* Address space. */
    addrspace_t *addrspace;
    uint64_t fs_base;
    uint64_t brk;               /* current program break */

    char *cwd;
    int32_t at_dirfd;           /* cached dirfd for at_resolve */
    char at_path[512];          /* cached absolute directory path */
    char name[64];

    /* Scratch descriptor for the current VFS fd lookup. Per process so a
     * blocking server call cannot overwrite it from another process. */
    vfs_node_desc_t fd_scratch;

    /* Recently resolved fds. Repeated reads, seeks and mmaps on an open
     * descriptor skip the process-server round trip. */
    fd_cache_entry_t fd_cache[16];

    /* Cached watched-fd list for one epoll instance. Regenerated whenever a
     * ctl/create/close updates the epoll generation. */
    int64_t epoll_cache_sid;
    uint32_t epoll_cache_gen;
    int32_t epoll_cache_n;
    uint8_t epoll_cache[32 * 16];

    signal_state_t signals;
} process_t;

/* clone() flags (Linux values). */
#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID   0x01000000

/* Look a process up in the global process table by pid, or NULL if not found. */
process_t *process_lookup(pid_t pid);

/* Create a thread sharing tp's address space. frame is tp's syscall frame. */
process_t *process_clone(process_t * tp, uint64_t flags, uint64_t stack,
                         uint64_t tls, int32_t * ctid, void *frame);

/* Replace the process working directory with a copy of cwd. */
void process_set_cwd(process_t * t, const char *cwd);

void fpu_save(void *buf);
void fpu_restore(const void *buf);
void fpu_state_reset(void *buf);
void *fpu_state_alloc(void);

process_t *process_make(const char *name, void (*entry)(pid_t),
                  process_priority_t priority, process_mode_t mode,
                  addrspace_t * pas);

process_t *process_fork(process_t * tp);
void process_free(process_t * t);
void process_free_addrspace(addrspace_t * as);
void addrspace_reap(void);
