/**-----------------------------------------------------------------------------

 @file    protocol.h
 @brief   IPC protocol tags shared by the kernel and the userspace servers
 @details
 @verbatim

   Message tags for the service protocols. Payloads travel in the message's
   inline words; bulk data (block/FS I/O) travels in a memory object whose
   handle is moved into the receiver via ipc_msg_t.xfer.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

/* Block server */
#define BLOCK_GET_INFO      0x22        /* reply: words[0]=sector_size,
                                           words[1]=sector_count */
#define BLOCK_READ          0x20        /* words[0]=lba, words[1]=count;
                                           xfer[0]=memobj to fill */
#define BLOCK_WRITE         0x21        /* words[0]=lba, words[1]=count;
                                           xfer[0]=memobj holding data */
#define BLOCK_GET_PART      0x23        /* words[0]=index; reply: words[1]=start
                                           lba, words[2]=sector count */

/* Reply status carried in words[0] of a BLOCK_READ/WRITE reply. */
#define BLOCK_OK            0
#define BLOCK_ERR           (-1)

/* VFS server. A request that carries a path puts "cwd\0path\0" at offset 0 of a
 * memory object in xfer[1]; the reply endpoint is always xfer[0]. Replies put 0
 * or -errno in words[0] (and e.g. the server fd in words[1]). When the path is
 * under the FAT mount the server writes the mount-relative path back into the
 * object and replies VFS_REDIRECT_FAT; the caller then issues the FAT request. */
#define VFS_REDIRECT_FAT    100         /* path belongs to the FAT mount */
#define VFS_OPENAT          0x30        /* words[0]=flags; in: cwd+path; out: fd */
#define VFS_READ            0x31        /* words[0]=fd, words[1]=len;
                                           out: words[1]=bytes, xfer[1]=data */
#define VFS_WRITE           0x32        /* words[0]=fd, words[1]=len;
                                           in: xfer[1]=data */
#define VFS_CLOSE           0x33        /* words[0]=fd */
#define VFS_SEEK            0x34        /* words[0]=fd, words[1]=pos, words[2]=whence;
                                           out: words[1]=new position */
#define VFS_READDIR         0x35        /* words[0]=fd; out: words[0]=0 or -1 (end);
                                           xfer[1]=buffer, dirent at VFS_IO_DATA_OFF */
#define VFS_UNLINK          0x36        /* in: cwd+path */
#define VFS_MKDIRAT         0x37        /* in: cwd+path */
#define VFS_FSTATAT         0x38        /* words[0]=flags; in: cwd+path in xfer[1];
                                           out: stat at VFS_IO_DATA_OFF */
#define VFS_FACCESSAT       0x39        /* words[0]=mode; in: cwd+path */
#define VFS_FSTAT           0x3A        /* words[0]=fd; out: stat at
                                           VFS_IO_DATA_OFF */
#define VFS_RENAMEAT        0x3B        /* in: cwd+oldpath+newpath */
#define VFS_FD_FORK         0x3C        /* words[0]=fd; add a reference (fork) */
#define VFS_SYMLINKAT       0x3D        /* in: cwd+linkpath+target */
#define VFS_READLINK        0x3E        /* words[0]=bufsize; in: cwd+path;
                                           out: target at VFS_IO_DATA_OFF */

/* Buffer size and where a stat/dirent result is written inside the shared
 * buffer memory object. Inputs (such as a path) go at offset 0. */
#define VFS_IO_BUF_SIZE     8192
#define VFS_READ_CHUNK      (4 * 1024 * 1024)
#define VFS_IO_DATA_OFF     4096

#define VFS_FD_PATH         0x40        /* words[0]=fd; out: path in xfer[1] */
#define VFS_RMDIR           0x41        /* in: cwd+path */
#define VFS_TRUNC           0x47        /* words[0]=fd, words[1]=size */
#define VFS_LINKAT          0x48        /* in: cwd+oldpath+newpath */
#define VFS_STATFS          0x49        /* in: cwd+path; out: statfs at
                                           VFS_IO_DATA_OFF */
#define VFS_MKNODAT         0x4A        /* words[0]=mode; in: cwd+path */
#define VFS_POLL            0x4B        /* words[0]=fd; out: words[1]=readable,
                                           words[2]=writable */
#define VFS_CHMOD           0x4D        /* words[0]=mode; in: cwd+path */
#define VFS_CHOWN           0x4E        /* words[0]=uid, words[1]=gid; in: cwd+path */
#define VFS_MAP_FILE        0x4F        /* words[0]=fd; out: words[1]=size,
                                           xfer[0]=shared file memory object */
#define VFS_POLL_REG        0x4C        /* words[0]=fd, words[1]=key,
                                           words[2]=events */
#define VFS_PING            0x3F        /* reply: words[0] = VFS_PONG */
#define VFS_PONG            0x504f4e47ULL       /* "PONG" */

/* Process server. It owns the per-process file-descriptor table; requests name
 * the process by pid (words[0]) and replies carry 0 or -errno in words[0]. */
#define PROC_PING           0x80        /* reply: words[0] = PROC_PONG */
#define PROC_PONG           0x504f4e47ULL       /* "PONG" */

/* fd table. PROC_FD_OPEN registers a new descriptor (svc/server_fd/size in
 * words[1..3], flags in words[4]) and returns the fd in words[1]. PROC_FD_GET
 * resolves a fd: out words[1]=kind (0 server, 1 kernel), words[2]=svc,
 * words[3]=server_fd, words[4]=size, words[5]=seek_pos. PROC_FD_CLOSE removes
 * it and returns the same fields so the caller can close the server side.
 * PROC_FD_DUP duplicates fd words[1] (or a free one when words[2] is -1). */
#define PROC_FD_OPEN        0x81
#define PROC_FD_CLOSE       0x82
#define PROC_FD_DUP         0x83
#define PROC_FD_GET         0x84
#define PROC_FD_SEEK        0x85        /* words[1]=pos, words[2]=whence */
#define PROC_FD_FORK        0x86        /* words[1]=child pid */
#define PROC_FD_EXIT        0x88
#define PROC_EXEC           0x89        /* words[0]=caller pid; xfer[1]=packed
                                           path/cwd/argv/envp and ELF bytes */
#define PROC_EXIT           0x8A        /* words[0]=pid, words[1]=status */
#define PROC_WAIT           0x8B        /* words[0]=parent, words[1]=target pid
                                           (-1 or 0 for any), words[2]=nohang;
                                           out words[0]=child pid, words[1]=status.
                                           Returns PROC_WAIT_BLOCK when a child
                                           exists but has not exited. */
#define PROC_WAIT_BLOCK     (-2)
#define PROC_FD_FCNTL       0x8C
#define PROC_FD_CLOEXEC     0x8D        /* close every fd marked close-on-exec */        /* words[1]=fd, words[2]=cmd, words[3]=arg;
                                           out words[1]=flags. cmd 1=F_GETFD,
                                           2=F_SETFD */

/* fcntl commands and descriptor flags handled by PROC_FD_FCNTL. */
#define F_DUPFD             0
#define F_DUPFD_CLOEXEC     1030
#define F_GETFD             1
#define F_SETFD             2
#define F_GETFL             3
#define F_SETFL             4
#define FD_CLOEXEC          1

/* PROC_FD_GET/CLOSE kind. */
#define PROC_FD_SERVER      0
#define PROC_FD_KERNEL      1

/* poll() event bits (match Linux). Servers receive them with a wake key and
 * only wake the key when the requested condition holds. */
#define POLLIN_BIT          0x001
#define POLLOUT_BIT         0x004

/* GPU server. The console asks for the surface it draws and receives a memory
 * object it maps. words[1..4] carry width, height, pitch and stride; the
 * memory object handle arrives in xfer[1]. Cursor moves carry dx/dy in
 * words[0..1] and need no reply. */
#define GPU_CONSOLE_SURFACE 0xC0
#define GPU_CURSOR_MOVE     0xC1
#define GPU_PRESENT         0xC2   /* words[0..3]=x,y,w,h; xfer memobj ARGB */
#define GPU_INFO            0xC3   /* out: words[1]=width, words[2]=height */
#define GPU_PRESENT_REUSE   0xC4   /* words[0..3]=x,y,w,h; reuse the kept mapping */
#define GPU_CONSOLE_FLUSH   0xC5   /* the console redrew its background buffer */
#define GPU_WINDOW_SURFACE  0xC6   /* out: words[1..3]=w,h,stride; xfer[0..1]=two layers */
#define GPU_WINDOW_FRAME    0xC7   /* words[0]=layer index; reply after compose */
#define GPU_PANELS          0xC8   /* words[0]=n; words[1..4]=packed panel rects */
#define GPU_CURSOR_SHAPE    0xC9   /* words[0]=cursor_shape */
#define GPU_CURSOR_POS      0xCA   /* words[0..1]=desktop x,y (absolute) */
#define GPU_BACKDROP        0xCB   /* words[0]=1 show wallpaper/rain planes */


/* MM server (SVC_MM). The allocator stays in the kernel; the server answers
 * meminfo from a read-only stats primitive. */
#define MM_MEMINFO          0xB0        /* out: words[1]=total, words[2]=free */

/** @brief Memory totals returned by the MM server. */
typedef struct {
    uint64_t total;             /* bytes */
    uint64_t free;              /* bytes */
} mm_stats_t;

/* Eventfd server (SVC_EVENT). Object ids are server-side; the kernel keeps
 * only the fd table entry and forwards reads, writes, polling and reference
 * counts here. */
#define EVENT_CREATE        0xD0        /* words[0]=initval, words[1]=semaphore;
                                           out: words[1]=id */
#define EVENT_READ          0xD1        /* words[0]=id; out: words[1]=value */
#define EVENT_WRITE         0xD2        /* words[0]=id, words[1]=value */
#define EVENT_CLOSE         0xD3        /* words[0]=id; drop a reference */
#define EVENT_REF           0xD4        /* words[0]=id; add a reference */
#define EVENT_POLL          0xD5        /* words[0]=id, words[1]=events;
                                           out: words[1]=revents */
#define EVENT_POLL_WAIT     0xD6        /* words[0]=id, words[1]=wake key,
                                           words[2]=events */

/* Signalfd server (SVC_SIGNALFD). Owns descriptor masks and references; the
 * kernel keeps pending signal state and reads the mask here when filtering. */
#define SIGNALFD_CREATE     0xE0        /* words[0]=mask; out: words[1]=id */
#define SIGNALFD_SET_MASK   0xE1        /* words[0]=id, words[1]=mask */
#define SIGNALFD_GET_MASK   0xE2        /* words[0]=id; out: words[1]=mask */
#define SIGNALFD_REF        0xE3        /* words[0]=id; add a reference */
#define SIGNALFD_CLOSE      0xE4        /* words[0]=id; drop a reference */

/* Epoll server (SVC_EPOLL). Owns epoll objects and watched fd entries; the
 * kernel supplies readiness and wakeups for the calling process's fd table. */
#define EPOLL_CREATE        0xF0        /* out: words[1]=id */
#define EPOLL_CTL           0xF1        /* words[0]=id, words[1]=op,
                                           words[2]=fd, words[3]=events,
                                           words[4]=data */
#define EPOLL_LIST          0xF2        /* words[0]=id; xfer[1]=item buffer;
                                           out: words[1]=item count */
#define EPOLL_REF           0xF3        /* words[0]=id; add a reference */
#define EPOLL_CLOSE         0xF4        /* words[0]=id; drop a reference */
#define EPOLL_ITEM_MAX      32
#define EPOLL_ITEM_SIZE     16

/* Memfd server (SVC_MEMFD). Owns memfd sizes, refs and memory-object
 * handles; GET_MEM transfers a duplicate backing handle to the kernel. */
#define MEMFD_CREATE        0xF8        /* out: words[1]=id */
#define MEMFD_REF           0xF9        /* words[0]=id; add a reference */
#define MEMFD_CLOSE         0xFA        /* words[0]=id; drop a reference */
#define MEMFD_TRUNCATE      0xFB        /* words[0]=id, words[1]=length */
#define MEMFD_SIZE          0xFC        /* words[0]=id; out: words[1]=size */
#define MEMFD_GET_MEM       0xFD        /* words[0]=id; out: words[1]=size,
                                           xfer[0]=memory-object handle */

/* Pipe server. Transfers up to PIPE_INLINE_MAX bytes travel inline in
 * words[2..]; larger ones in a memory object in xfer[1]. A read or write that
 * cannot make progress returns PIPE_EAGAIN in words[0]. */
#define PIPE_INLINE_MAX     32
#define PIPE_CREATE         0x43        /* out: words[1]=read fd, words[2]=write fd */
#define PIPE_READ           0x40        /* words[0]=fd, words[1]=len;
                                           out: words[1]=bytes (0 at EOF) */
#define PIPE_WRITE          0x41        /* words[0]=fd, words[1]=len */
#define PIPE_CLOSE          0x42        /* words[0]=fd */
#define PIPE_POLL           0x44        /* words[0]=fd; out: words[1]=readable,
                                           words[2]=writable */
#define PIPE_POLL_WAIT      0x45        /* words[0]=fd, words[1]=wake key,
                                           words[2]=events */
#define PIPE_EAGAIN         (-11)

/* TTY server. There is a single tty, so reads and writes carry no fd. Data up
 * to TTY_INLINE_MAX bytes travels inline in words[2..], larger data in a
 * memory object in xfer[1]; a read with no pending key returns TTY_EAGAIN. */
#define TTY_INLINE_MAX      32
#define TTY_READ            0x60        /* words[0]=len; out: words[1]=n */
#define TTY_WRITE           0x61        /* words[0]=len; out: words[1]=n */
#define TTY_KEY             0x62        /* kernel relay: words[0]=key byte */
#define TTY_POLL            0x63        /* out: words[1]=pending key count */
#define TTY_SETMODE         0x64        /* words[0]=echo, words[1]=canonical */
#define TTY_KEY_SUBSCRIBE   0x65        /* xfer: subscriber endpoint */
#define TTY_MOUSE           0x66        /* kernel relay: words[0]=dx, words[1]=dy, words[2]=buttons, words[3]=wheel */
#define TTY_GUI_KEY         0x67        /* words[0]=key, words[1]=pressed, words[2]=super */
#define TTY_OUT_SUBSCRIBE   0x68        /* xfer: subscriber endpoint */
#define TTY_OUT_DATA        0x69        /* words[5]=len; bytes in words[0..4] */
#define TTY_KEY_ROUTE       0x6A        /* words[0]=feed key ring */
#define TTY_FLUSH           0x6B        /* clear the key ring */
#define TTY_INJECT          0x6C        /* words[0]=key byte */
#define TTY_EAGAIN          (-11)

/* FAT32 server (a block-server client). File descriptors are server state:
 * FAT_OPEN returns a fd, FAT_READ advances its offset. The path goes at offset
 * 0 and file data at VFS_IO_DATA_OFF of a buffer memory object in xfer[1];
 * FAT_STAT (path) and FAT_FSTAT (fd) report size/is_dir. */
#define FAT_READ            0x70        /* words[0]=fd, words[1]=len;
                                           out: words[1]=bytes, words[2]=size */
#define FAT_STAT            0x71        /* in: path; out: words[1]=size, words[2]=is_dir */
#define FAT_READDIR         0x72        /* words[0]=fd, words[1]=index; out: -1 at
                                           end, else words[1]=size, words[2]=is_dir
                                           and the name at VFS_IO_DATA_OFF */
#define FAT_OPEN            0x73        /* in: path; out: words[1]=fd, words[2]=size */
#define FAT_CLOSE           0x74        /* words[0]=fd */
#define FAT_SEEK            0x75        /* words[0]=fd, words[1]=off, words[2]=whence;
                                           out: words[1]=pos */
#define FAT_FSTAT           0x76        /* words[0]=fd; out: words[1]=size, words[2]=is_dir */
#define FAT_CREATE          0x77        /* in: path; out: words[1]=fd, words[2]=size */
#define FAT_WRITE           0x78        /* words[0]=fd, words[1]=len;
                                           xfer[1]=buffer; out: words[1]=n,
                                           words[2]=size */
#define FAT_TRUNC           0x79        /* words[0]=fd, words[1]=new size */
#define FAT_UNLINK          0x7a        /* in: path */
#define FAT_STATFS          0x7b        /* out: words[1]=bsize,
                                           words[2]=blocks, words[3]=bfree */

/* ext2 server. The path and data layout matches the FAT server: the path sits
 * at offset 0 and file data or a directory name at VFS_IO_DATA_OFF of the
 * buffer in xfer[1]. STAT/FSTAT also report the inode mode in words[3]. */
#define EXT2_OPEN           0x80        /* in: path; out: words[1]=fd, words[2]=size,
                                           words[3]=is_dir */
#define EXT2_READ           0x81        /* words[0]=fd, words[1]=len;
                                           xfer[1]=buffer; out: words[1]=n */
#define EXT2_READDIR        0x82        /* words[0]=fd, words[1]=index; out: 0 or
                                           -1, name at VFS_IO_DATA_OFF */
#define EXT2_STAT           0x83        /* in: path; out: words[1]=size,
                                           words[2]=is_dir, words[3]=mode */
#define EXT2_CLOSE          0x84        /* words[0]=fd */
#define EXT2_SEEK           0x85        /* words[0]=fd, words[1]=off, words[2]=whence */
#define EXT2_FSTAT          0x86        /* words[0]=fd; out: words[1]=size,
                                           words[2]=is_dir, words[3]=mode */
#define EXT2_CREATE         0x87        /* in: path; out: words[1]=fd, words[2]=size */
#define EXT2_WRITE          0x88        /* words[0]=fd, words[1]=len;
                                           xfer[1]=buffer; out: words[1]=n,
                                           words[2]=size */
#define EXT2_TRUNC          0x89        /* words[0]=fd, words[1]=new size */
#define EXT2_UNLINK         0x8a        /* in: path */
#define EXT2_FD_PATH        0x8b        /* words[0]=fd; out: path at
                                           EXT2_IO_DATA_OFF, words[1]=length */
#define EXT2_FD_REF         0x8c        /* words[0]=fd; add a reference */
#define EXT2_LINK           0x8d        /* in: oldpath\0newpath\0 */
#define EXT2_MKFIFO         0x8f        /* in: path */
#define EXT2_CHMOD          0x90        /* in: path, words[1]=mode */
#define EXT2_CHOWN          0x91        /* in: path, words[1]=uid, words[2]=gid */
#define EXT2_STATFS         0x8e        /* in: path; out: words[1]=bsize,
                                           words[2]=blocks, words[3]=bfree,
                                           words[4]=files, words[5]=ffree */
#define VFS_REDIRECT_EXT    101         /* path belongs to the ext2 mount */
#define EXT2_IO_BUF_SIZE    (256 * 1024) /* request buffer for a bulk transfer */
#define EXT2_IO_DATA_OFF    4096        /* payload offset inside it */
#define EXT2_PATH_MAX       512

/* Network server. Datagram sockets only; traffic to the loopback address is
 * delivered to the matching bound socket. A data buffer travels in xfer[1];
 * the reply endpoint is xfer[0]. A recvfrom with no data is held and answered
 * when a datagram arrives. */
#define AF_INET             2
#define AF_UNIX             1
#define SOCK_STREAM         1
#define SOCK_DGRAM          2
#define SOCK_NONBLOCK       0x800
#define SOL_SOCKET          1
#define SO_REUSEADDR        2
#define SO_RCVTIMEO         20
#define NET_IP_LOOPBACK     0x7f000001U /* 127.0.0.1 */
#define NET_PING            0x90
#define NET_SOCKET          0x91        /* words[0]=domain, words[1]=type;
                                           out words[1]=sock fd */
#define NET_BIND            0x92        /* words[0]=sock, words[1]=ip, words[2]=port */
#define NET_SENDTO          0x93        /* words[0]=sock, words[1]=ip, words[2]=port,
                                           words[3]=len; in xfer[1]=data;
                                           out words[1]=sent */
#define NET_RECVFROM        0x94        /* words[0]=sock, words[1]=len; in xfer[1]=buf;
                                           out words[1]=n, words[2]=src ip,
                                           words[3]=src port */
#define NET_CLOSE           0x95        /* words[0]=sock */
#define NET_CONNECT         0x96        /* words[0]=sock, words[1]=ip, words[2]=port;
                                           out words[0]=status */
#define NET_LISTEN          0x97        /* words[0]=sock */
#define NET_ACCEPT          0x98        /* words[0]=sock; out words[1]=new sock fd */
#define NET_GETSOCKNAME     0x99        /* words[0]=sock; out words[1]=ip, words[2]=port */
#define NET_GETPEERNAME     0x9A        /* words[0]=sock; out words[1]=ip, words[2]=port */
#define NET_POLL            0x9B        /* words[0]=sock; out words[1]=readable,
                                           words[2]=writable */
#define NET_SETOPT          0x9C        /* words[0]=sock, words[1]=level,
                                           words[2]=name, words[3]=value */
#define NET_GETOPT          0x9D        /* words[0]=sock, words[1]=level,
                                           words[2]=name; out words[1]=value */
#define NET_RESOLVE         0x9E        /* words[0]=name length, name inline in
                                           words[1..]; out words[1]=ipv4 */
#define NET_POLL_WAIT       0x9F        /* words[0]=sock, words[1]=wake key,
                                           words[2]=events */
#define NET_BIND_UNIX       0xA0        /* words[0]=sock, words[1]=path len;
                                           xfer[1]=path memory object */
#define NET_CONNECT_UNIX    0xA1        /* words[0]=sock, words[1]=path len;
                                           xfer[1]=path memory object */
#define NET_PEER            0xA2        /* words[0]=sock; out words[1]=peer sock */
#define NET_FD_REF          0xA3        /* words[0]=sock; add a reference (fork) */

/* Every VFS request carries the reply endpoint handle in xfer[0] (moved by the
 * kernel's service_forward); the server replies on it and closes it. */
