/**-----------------------------------------------------------------------------

 @file    ext2_srv.c
 @brief   Spawn the userspace ext2 server

 @details
 @verbatim

  The ext2 server is a read-only client of the block server; the kernel hands it
  the block server's endpoint and its own service endpoint. This file spawns it,
  registers it with the router as SVC_EXT, and forwards the filesystem calls.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <string.h>
#include <bootinfo.h>
#include <protocol.h>

#include <kconfig.h>
#include <lib/kmalloc.h>
#include <lib/klog.h>
#include <lib/spinlock.h>
#include <srv/ext2_srv.h>
#include <srv/svc_monitor.h>
#include <srv/block_srv.h>
#include <ipc/ipc.h>
#include <mm/memobj.h>
#include <mm/ipc_buf.h>
#include <mm/mm.h>
#include <router/router.h>
#include <proc/sched.h>
#include <fs/vfs.h>

static endpoint_t *ext2_ep = NULL;
static pid_t ext2_spawner = PID_MAX;
static bool ext2_active = false;

/* Path metadata cache: compilers issue thousands of repeated stat/lstat calls
 * while searching include directories, and each miss costs an IPC round trip
 * and a memory-object map. Cache positive and negative results per path; any
 * mutation bumps the generation so stale entries are ignored. */
#define EXT2_STAT_CACHE_SETS    4096
#define EXT2_STAT_CACHE_WAYS    2
#define EXT2_STAT_CACHE_SIZE    (EXT2_STAT_CACHE_SETS * EXT2_STAT_CACHE_WAYS)
#define EXT2_STAT_CACHE_PATH    256

typedef struct {
    uint32_t gen;
    bool ok;
    uint32_t age;
    char path[EXT2_STAT_CACHE_PATH];
    ext2_meta_t meta;
} ext2_stat_cache_t;

static ext2_stat_cache_t ext2_stat_cache[EXT2_STAT_CACHE_SIZE];
static spinlock_t ext2_stat_cache_lock;
static uint32_t ext2_stat_cache_gen = 1;
static uint32_t ext2_stat_cache_age = 1;

static uint32_t ext2_stat_hash(const char *path)
{
    uint32_t h = 2166136261u;

    while (*path != '\0') {
        h ^= (uint8_t) *path++;
        h *= 16777619u;
    }
    return h & (EXT2_STAT_CACHE_SETS - 1);
}

uint32_t ext2_fs_generation(void)
{
    return __atomic_load_n(&ext2_stat_cache_gen, __ATOMIC_ACQUIRE);
}

static void ext2_stat_cache_remove(const char *path)
{
    if (path == NULL || path[0] == '\0')
        return;
    uint32_t base = ext2_stat_hash(path) * EXT2_STAT_CACHE_WAYS;

    spinlock_acquire(&ext2_stat_cache_lock);
    for (uint32_t w = 0; w < EXT2_STAT_CACHE_WAYS; w++) {
        ext2_stat_cache_t *c = &ext2_stat_cache[base + w];

        if (c->gen == ext2_stat_cache_gen && strcmp(c->path, path) == 0) {
            c->gen = 0;
            c->ok = false;
        }
    }
    spinlock_release(&ext2_stat_cache_lock);
}

static void ext2_stat_cache_invalidate_path(const char *path)
{
    if (path == NULL)
        return;
    char buf[EXT2_STAT_CACHE_PATH];
    uint64_t n = strlen(path);

    if (n >= sizeof(buf)) {
        spinlock_acquire(&ext2_stat_cache_lock);
        ext2_stat_cache_gen++;
        if (ext2_stat_cache_gen == 0)
            ext2_stat_cache_gen = 1;
        spinlock_release(&ext2_stat_cache_lock);
        return;
    }
    memcpy(buf, path, n + 1);
    ext2_stat_cache_remove(buf);
    uint64_t i = n;

    while (i > 1 && buf[i - 1] != '/')
        i--;
    if (i > 1)
        buf[i - 1] = '\0';
    else
        strcpy(buf, "/");
    ext2_stat_cache_remove(buf);
}

static void ext2_spawn_attach(process_t * tc)
{
    if (sched_get_pid() != ext2_spawner || ext2_ep == NULL)
        return;

    endpoint_t *blk = block_server_endpoint();
    if (blk == NULL)
        return;

    handle_t h = handle_alloc(&tc->handles, endpoint_object(ext2_ep),
                              HANDLE_RIGHT_RECV);
    handle_t hb = handle_alloc(&tc->handles, endpoint_object(blk),
                               HANDLE_RIGHT_SEND);
    if (h == HANDLE_INVALID || hb == HANDLE_INVALID)
        return;

    bootinfo_t *bi = kmalloc(sizeof(bootinfo_t));
    if (bi == NULL)
        return;

    memset(bi, 0, sizeof(bootinfo_t));
    bi->magic = BOOTINFO_MAGIC;
    bi->service_ep = h;
    bi->block_ep = hb;
    tc->bootinfo = bi;

    klogi("ext2: attached service endpoint to pid %ld\n", (int64_t) tc->pid);
}

bool ext2_server_start(void)
{
    ext2_ep = endpoint_create();
    if (ext2_ep == NULL)
        return false;

    const char *argv[] = { "ext2", NULL };

    ext2_spawner = sched_get_pid();
    sched_set_spawn_hook(ext2_spawn_attach);
    process_t *tc = sched_execve(DEFAULT_EXT2_SVR, argv, NULL, "/");
    sched_set_spawn_hook(NULL);

    if (tc == NULL)
        return false;

    router_register(SVC_EXT, ext2_ep, tc->pid);
    svc_monitor_set(SVC_EXT, ext2_server_start, "ext2");
    ext2_active = true;
    klogi("ext2: server started and registered as SVC_EXT\n");
    return true;
}

bool ext2_server_active(void)
{
    return ext2_active;
}

endpoint_t *ext2_server_endpoint(void)
{
    return ext2_ep;
}

static int64_t ext2_path_call(uint64_t tag, const char *path, uint64_t *size,
                              bool *is_dir, uint32_t *mode)
{
    if (!ext2_active)
        return -1;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF, &h);
    if (mo == NULL)
        return -1;

    strncpy((char *) PHYS_TO_VIRT(memobj_page(mo, 0)), path, 255);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = tag;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_EXT, &req, &rep) && (int64_t) rep.words[0] == 0) {
        if (tag == EXT2_OPEN || tag == EXT2_CREATE) {
            rc = (int64_t) rep.words[1];
            if (size != NULL)
                *size = rep.words[2];
            if (is_dir != NULL)
                *is_dir = rep.words[3] != 0;
            if (mode != NULL)
                *mode = (uint32_t) rep.words[4];
        } else {
            if (size != NULL)
                *size = rep.words[1];
            if (is_dir != NULL)
                *is_dir = rep.words[2] != 0;
            if (mode != NULL)
                *mode = (uint32_t) rep.words[3];
            rc = 0;
        }
    }

    memobj_unref(mo);
    return rc;
}

int64_t ext2_create_path(const char *path, uint64_t *size)
{
    int64_t rc = ext2_path_call(EXT2_CREATE, path, size, NULL, NULL);

    ext2_stat_cache_invalidate_path(path);
    return rc;
}

int64_t ext2_chmod_path(const char *path, uint32_t mode)
{
    if (!ext2_active)
        return -1;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF, &h);
    if (mo == NULL)
        return -1;

    strncpy((char *) PHYS_TO_VIRT(memobj_page(mo, 0)), path, 255);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_CHMOD;
    req.words[1] = mode;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_EXT, &req, &rep) && (int64_t) rep.words[0] == 0)
        rc = 0;

    ext2_stat_cache_invalidate_path(path);
    memobj_unref(mo);
    return rc;
}

int64_t ext2_chown_path(const char *path, uint32_t uid, uint32_t gid)
{
    if (!ext2_active)
        return -1;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF, &h);
    if (mo == NULL)
        return -1;

    strncpy((char *) PHYS_TO_VIRT(memobj_page(mo, 0)), path, 255);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_CHOWN;
    req.words[1] = uid;
    req.words[2] = gid;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_EXT, &req, &rep) && (int64_t) rep.words[0] == 0)
        rc = 0;

    ext2_stat_cache_invalidate_path(path);
    memobj_unref(mo);
    return rc;
}

int64_t ext2_mkfifo_path(const char *path)
{
    int64_t rc = ext2_path_call(EXT2_MKFIFO, path, NULL, NULL, NULL);

    ext2_stat_cache_invalidate_path(path);
    return rc;
}

int64_t ext2_unlink_path(const char *path)
{
    int64_t rc = ext2_path_call(EXT2_UNLINK, path, NULL, NULL, NULL);

    ext2_stat_cache_invalidate_path(path);
    return rc;
}

int64_t ext2_link_path(const char *oldp, const char *newp)
{
    if (!ext2_active)
        return -1;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF, &h);
    uint64_t n1 = strlen(oldp) + 1;
    uint64_t n2 = strlen(newp) + 1;

    if (mo == NULL)
        return -1;
    if (n1 + n2 > EXT2_IO_DATA_OFF) {
        memobj_unref(mo);
        return -1;
    }

    memobj_copy_in(mo, oldp, n1, 0);
    memobj_copy_in(mo, newp, n2, n1);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_LINK;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_EXT, &req, &rep))
        rc = (int64_t) rep.words[0];

    ext2_stat_cache_invalidate_path(oldp);
    ext2_stat_cache_invalidate_path(newp);
    memobj_unref(mo);
    return rc;
}

int64_t ext2_write_fd(int64_t fd, uint64_t len, const void *buf)
{
    if (!ext2_active)
        return -1;
    if (len == 0)
        return 0;
    if (len > EXT2_IO_BUF_SIZE - EXT2_IO_DATA_OFF)
        len = EXT2_IO_BUF_SIZE - EXT2_IO_DATA_OFF;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF + len, &h);
    if (mo == NULL)
        return -1;

    memobj_copy_in(mo, buf, len, EXT2_IO_DATA_OFF);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_WRITE;
    req.words[0] = (uint64_t) fd;
    req.words[1] = len;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t n = -1;
    if (router_forward(SVC_EXT, &req, &rep) && (int64_t) rep.words[0] == 0)
        n = (int64_t) rep.words[1];

    memobj_unref(mo);
    if (n >= 0) {
        char pbuf[EXT2_STAT_CACHE_PATH];

        if (ext2_fd_path(fd, pbuf, sizeof(pbuf)) > 0)
            ext2_stat_cache_invalidate_path(pbuf);
        else {
            spinlock_acquire(&ext2_stat_cache_lock);
            ext2_stat_cache_gen++;
            if (ext2_stat_cache_gen == 0)
                ext2_stat_cache_gen = 1;
            spinlock_release(&ext2_stat_cache_lock);
        }
    }
    return n;
}

int64_t ext2_trunc_fd(int64_t fd, uint64_t newsize)
{
    if (!ext2_active)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_TRUNC;
    req.words[0] = (uint64_t) fd;
    req.words[1] = newsize;

    if (!router_forward(SVC_EXT, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;

    char pbuf[EXT2_STAT_CACHE_PATH];

    if (ext2_fd_path(fd, pbuf, sizeof(pbuf)) > 0)
        ext2_stat_cache_invalidate_path(pbuf);
    return (int64_t) rep.words[1];
}

static void ext2_fill_meta(ext2_meta_t * m, const ipc_msg_t * rep)
{
    uint64_t meta = rep->words[4];

    m->size = rep->words[1];
    m->ino = rep->words[6];
    m->is_dir = rep->words[2] != 0;
    m->mode = (uint32_t) rep->words[3];
    m->blocks = (uint32_t) rep->words[7];
    m->uid = (uint32_t) (meta & 0xffff);
    m->gid = (uint32_t) ((meta >> 16) & 0xffff);
    m->nlink = (uint32_t) ((meta >> 32) & 0xffff);
    m->mtime = (int64_t) rep->words[5];
}

int64_t ext2_stat_path(const char *path, ext2_meta_t * m)
{
    if (!ext2_active)
        return -1;
    if (path == NULL)
        return -1;

    uint64_t plen = strlen(path);
    bool cacheable = plen > 0 && plen < EXT2_STAT_CACHE_PATH
        && strncmp(path, "/.vfs-store", 11) != 0;

    if (cacheable) {
        uint32_t base = ext2_stat_hash(path) * EXT2_STAT_CACHE_WAYS;

        spinlock_acquire(&ext2_stat_cache_lock);
        for (uint32_t w = 0; w < EXT2_STAT_CACHE_WAYS; w++) {
            ext2_stat_cache_t *c = &ext2_stat_cache[base + w];

            if (c->gen == ext2_stat_cache_gen
                && strcmp(c->path, path) == 0) {
                bool ok = c->ok;

                c->age = ++ext2_stat_cache_age;
                if (ok && m != NULL)
                    *m = c->meta;
                spinlock_release(&ext2_stat_cache_lock);
                return ok ? 0 : -1;
            }
        }
        spinlock_release(&ext2_stat_cache_lock);
    }

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF, &h);
    if (mo == NULL)
        return -1;

    strncpy((char *) PHYS_TO_VIRT(memobj_page(mo, 0)), path, 255);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_STAT;
    req.xfer[0] = h;
    req.xfer_count = 1;

    uint32_t gen;
    spinlock_acquire(&ext2_stat_cache_lock);
    gen = ext2_stat_cache_gen;
    spinlock_release(&ext2_stat_cache_lock);

    int64_t rc = -1;
    ext2_meta_t tmp;

    if (router_forward(SVC_EXT, &req, &rep) && (int64_t) rep.words[0] == 0) {
        ext2_fill_meta(&tmp, &rep);
        if (m != NULL)
            *m = tmp;
        rc = 0;
    }

    memobj_unref(mo);

    if (cacheable) {
        uint32_t base = ext2_stat_hash(path) * EXT2_STAT_CACHE_WAYS;

        spinlock_acquire(&ext2_stat_cache_lock);
        if (gen == ext2_stat_cache_gen) {
            uint32_t slot = base;
            uint32_t oldest = 0xffffffffu;

            for (uint32_t w = 0; w < EXT2_STAT_CACHE_WAYS; w++) {
                ext2_stat_cache_t *c = &ext2_stat_cache[base + w];

                if (c->gen != gen) {
                    slot = base + w;
                    break;
                }
                if (c->age < oldest) {
                    oldest = c->age;
                    slot = base + w;
                }
            }
            ext2_stat_cache_t *c = &ext2_stat_cache[slot];

            c->gen = gen;
            c->ok = (rc == 0);
            c->age = ++ext2_stat_cache_age;
            memcpy(c->path, path, plen + 1);
            if (rc == 0)
                c->meta = tmp;
        }
        spinlock_release(&ext2_stat_cache_lock);
    }
    return rc;
}

int64_t ext2_statfs_path(const char *path, vfs_statfs_t * out)
{
    if (!ext2_active)
        return -1;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF, &h);

    if (mo == NULL)
        return -1;
    memobj_copy_in(mo, path, strlen(path) + 1, 0);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_STATFS;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_EXT, &req, &rep) && (int64_t) rep.words[0] == 0) {
        out->bsize = rep.words[1];
        out->blocks = rep.words[2];
        out->bfree = rep.words[3];
        out->bavail = rep.words[3];
        out->files = rep.words[4];
        out->ffree = rep.words[5];
        rc = 0;
    }

    memobj_unref(mo);
    return rc;
}

int64_t ext2_open_path(const char *path, uint64_t *size, bool *is_dir,
                       uint32_t *mode)
{
    return ext2_path_call(EXT2_OPEN, path, size, is_dir, mode);
}

int64_t ext2_read_fd(int64_t fd, uint64_t len, void *buf)
{
    if (!ext2_active)
        return -1;
    if (len == 0)
        return 0;
    if (len > EXT2_IO_BUF_SIZE - EXT2_IO_DATA_OFF)
        len = EXT2_IO_BUF_SIZE - EXT2_IO_DATA_OFF;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF + len, &h);
    if (mo == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_READ;
    req.words[0] = (uint64_t) fd;
    req.words[1] = len;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t n = -1;
    if (router_forward(SVC_EXT, &req, &rep) && (int64_t) rep.words[0] == 0) {
        n = (int64_t) rep.words[1];
        if (n > (int64_t) len)
            n = (int64_t) len;
        if (n > 0)
            memobj_copy_out(mo, buf, (uint64_t) n, EXT2_IO_DATA_OFF);
    }

    memobj_unref(mo);
    return n;
}

int64_t ext2_seek_fd(int64_t fd, uint64_t off, int64_t whence)
{
    if (!ext2_active)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_SEEK;
    req.words[0] = (uint64_t) fd;
    req.words[1] = off;
    req.words[2] = (uint64_t) whence;

    if (!router_forward(SVC_EXT, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;

    return (int64_t) rep.words[1];
}

int64_t ext2_close_fd(int64_t fd)
{
    if (!ext2_active)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_CLOSE;
    req.words[0] = (uint64_t) fd;

    if (!router_forward(SVC_EXT, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;

    return 0;
}

int64_t ext2_fstat_fd(int64_t fd, ext2_meta_t * m)
{
    if (!ext2_active)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_FSTAT;
    req.words[0] = (uint64_t) fd;

    if (!router_forward(SVC_EXT, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;

    ext2_fill_meta(m, &rep);
    return 0;
}

int64_t ext2_fd_path(int64_t fd, char *out, uint64_t outsz)
{
    if (!ext2_active)
        return -1;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF + 4096, &h);
    if (mo == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_FD_PATH;
    req.words[0] = (uint64_t) fd;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_EXT, &req, &rep)) {
        uint64_t n = rep.words[1];

        if ((int64_t) rep.words[0] == 0 && n > 0 && n <= outsz) {
            const char *src = (const char *)
                (PHYS_TO_VIRT(memobj_page(mo, EXT2_IO_DATA_OFF / PAGE_SIZE))
                 + (EXT2_IO_DATA_OFF % PAGE_SIZE));

            memcpy(out, src, n);
            rc = (int64_t) n;
        }
    }

    memobj_unref(mo);
    return rc;
}

int64_t ext2_readdir_fd(int64_t fd, uint64_t index, char *name,
                        uint64_t namesz, uint64_t *size, bool *is_dir)
{
    if (!ext2_active)
        return -1;

    handle_t h;
    memobj_t *mo = memobj_alloc_handle(EXT2_IO_DATA_OFF + 4096, &h);
    if (mo == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = EXT2_READDIR;
    req.words[0] = (uint64_t) fd;
    req.words[1] = index;
    req.xfer[0] = h;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_EXT, &req, &rep)) {
        if ((int64_t) rep.words[0] == 0) {
            const char *src = (const char *)
                (PHYS_TO_VIRT(memobj_page(mo, EXT2_IO_DATA_OFF / PAGE_SIZE))
                 + (EXT2_IO_DATA_OFF % PAGE_SIZE));
            uint64_t i = 0;

            while (i + 1 < namesz && src[i] != '\0') {
                name[i] = src[i];
                i++;
            }
            name[i] = '\0';
            if (size != NULL)
                *size = rep.words[1];
            if (is_dir != NULL)
                *is_dir = rep.words[2] != 0;
            rc = 0;
        } else if ((int64_t) rep.words[0] == -1) {
            rc = -2;
        }
    }

    memobj_unref(mo);
    return rc;
}

/* Read a short file through the server at boot to verify the mount. */
static void ext2_probe_read(const char *path)
{
    uint64_t size = 0;
    bool is_dir = false;
    uint32_t mode = 0;
    int64_t fd = ext2_open_path(path, &size, &is_dir, &mode);

    if (fd < 0) {
        klogw("ext2: open %s failed\n", path);
        return;
    }

    uint8_t preview[24];
    int64_t n = ext2_read_fd(fd, sizeof(preview) - 1, preview);

    if (n > 0) {
        preview[n] = '\0';
        klogi("ext2: read %s %ld/%lu mode %o: %s\n", path, (int64_t) n,
              (unsigned long) size, (unsigned) mode, preview);
    } else {
        klogw("ext2: read %s failed\n", path);
    }

    ext2_close_fd(fd);
}

void ext2_server_probe(void)
{
    ext2_probe_read("/assets/readme.txt");
}
