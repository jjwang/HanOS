/**-----------------------------------------------------------------------------

 @file    kconfig.h
 @brief   Kernel configuration header
 @details
 @verbatim

  This header file contains configuration macros and type definitions used in 
  the HanOS kernel. It includes standard headers and defines various
  configuration options and default values for the kernel.

@endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define ENABLE_KLOG_DEBUG       false   /* default: false */
#define ENABLE_MEM_DEBUG        false   /* default: false */

/* Microkernel self-test: IPC endpoints and handles at boot. */
#define ENABLE_MICROKERNEL_SELFTEST true

/* The input, console, block and file servers (block, VFS, pipe, tty, FAT32)
 * always run in userspace; there is no in-kernel fallback any more. */

/* Memory allocator selection */
#define USE_BUDDY_ALLOCATOR     true    /* true: buddy, false: bitmap */

#define DEFAULT_INPUT_SVR       "/sbin/input"
#define DEFAULT_GPU_SVR         "/sbin/gpu"
#define DEFAULT_CONSOLE_SVR     "/sbin/console"
#define DEFAULT_BLOCK_SVR       "/sbin/block"
#define DEFAULT_VFS_SVR         "/sbin/vfs"
#define DEFAULT_PIPE_SVR        "/sbin/pipe"
#define DEFAULT_TTY_SVR         "/sbin/tty"
#define DEFAULT_FAT32_SVR       "/sbin/fat32"
#define DEFAULT_EXT2_SVR        "/sbin/ext2"
#define DEFAULT_PROC_SVR        "/sbin/process"
#define DEFAULT_NET_SVR         "/sbin/net"
#define DEFAULT_MISC_SVR        "/sbin/misc"
#define DEFAULT_MM_SVR          "/sbin/mm"
#define DEFAULT_EVENT_SVR       "/sbin/event"
#define DEFAULT_SIGNALFD_SVR    "/sbin/signalfd"
#define DEFAULT_EPOLL_SVR       "/sbin/epoll"
#define DEFAULT_MEMFD_SVR       "/sbin/memfd"

#define DEFAULT_TZ_SEC_SHIFT    (8 * 60 * 60)

/**
 * @brief Display geometry and resolution of the computer
 *
 * Records the physical screen size, the preferred resolution and the
 * resolution the kernel actually selected at boot.
 */
typedef struct {
    uint64_t screen_hor_size;
    uint64_t screen_ver_size;
    uint64_t prefer_res_x;
    uint64_t prefer_res_y;
    uint64_t actual_res_x;
    uint64_t actual_res_y;
} computer_info_t;
