/**-----------------------------------------------------------------------------

 @file    vfs.c
 @brief   Forward file operations to the userspace servers

 @details
 @verbatim

   The kernel keeps no filesystem. It resolves a fd to the server-side
   descriptor through the process server, then forwards reads, writes, seeks,
   stats, directory scans and unlinks to the VFS, FAT and pipe servers. While
   the VFS server is still coming up, the ELF loader reads the boot initrd
   image directly.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <protocol.h>
#include <fs/vfs.h>
#include <fs/initrd.h>
#include <lib/kmalloc.h>
#include <lib/klog.h>
#include <printf.h>
#include <lib/spinlock.h>
#include <mm/memobj.h>
#include <mm/ipc_buf.h>
#include <mm/mm.h>
#include <ipc/object.h>
#include <srv/fat32_srv.h>
#include <srv/ext2_srv.h>
#include <srv/process_srv.h>
#include <srv/tty_srv.h>
#include <router/router.h>
#include <proc/sched.h>
#include <proc/syscall.h>
#include <arch/x64/smp.h>

/* Maximum one VFS request reads/writes. A large file reaches the caller in a
 * few requests instead of one per page. */
#define VFS_SERVER_IO_MAX   (4 * 1024 * 1024)

/* Read-only /data file cache. Opening a cached file creates a synthetic
 * negative server id bound to an inode-keyed whole-file buffer; reads, seeks,
 * fstat and close then stay in the kernel instead of round-tripping to ext2. */
#define VFS_SYNTH_MAX_FILE  (4 * 1024 * 1024)
#define VFS_SYNTH_SLOTS     4096
#define VFS_SYNTH_CACHE     1024
#define VFS_SYNTH_PATH      256

typedef struct {
    bool used;
    char rel[VFS_SYNTH_PATH];
    ext2_meta_t meta;
    uint64_t pos;
    int32_t cache;
} vfs_synth_open_t;

typedef struct {
    bool used;
    uint32_t ino;
    uint64_t size;
    int64_t mtime;
    uint8_t *data;
} vfs_synth_cache_t;

static vfs_synth_open_t vfs_synth_open[VFS_SYNTH_SLOTS];
static int32_t vfs_synth_next;
static vfs_synth_cache_t vfs_synth_cache[VFS_SYNTH_CACHE];
static spinlock_t vfs_synth_lock;

static bool vfs_synth_is(int64_t sfd)
{
    if (sfd >= 0)
        return false;
    uint64_t idx = (uint64_t) (-sfd - 1);
    return idx < VFS_SYNTH_SLOTS && vfs_synth_open[idx].used;
}

static bool vfs_synth_allowed(const char *rel)
{
    static const char *const roots[] = {
        "/include/", "/lib/", "/libexec/", "/bin/", "/usr/",
    };

    for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); i++)
        if (strncmp(rel, roots[i], strlen(roots[i])) == 0)
            return true;
    return false;
}

static int64_t vfs_synth_create(const char *rel, const ext2_meta_t *m)
{
    uint64_t n = strlen(rel);
    if (n >= VFS_SYNTH_PATH)
        return 0;
    spinlock_acquire(&vfs_synth_lock);
    if (vfs_synth_next >= VFS_SYNTH_SLOTS) {
        spinlock_release(&vfs_synth_lock);
        return 0;
    }
    int32_t idx = vfs_synth_next++;
    vfs_synth_open_t *h = &vfs_synth_open[idx];
    h->used = true;
    memcpy(h->rel, rel, n + 1);
    h->meta = *m;
    h->pos = 0;
    h->cache = -1;
    spinlock_release(&vfs_synth_lock);
    return -(int64_t)(idx + 1);
}

static uint8_t *vfs_synth_load(const char *rel, uint64_t want,
                               const ext2_meta_t *meta)
{
    uint64_t size = 0;
    bool is_dir = false;
    uint32_t mode = 0;
    int64_t fd = ext2_open_path(rel, &size, &is_dir, &mode);

    if (fd < 0)
        return NULL;
    if (is_dir || size != want || size > VFS_SYNTH_MAX_FILE) {
        ext2_close_fd(fd);
        return NULL;
    }
    uint8_t *buf = NULL;
    if (size > 0) {
        buf = (uint8_t *) kmalloc_pages(size, __func__, __LINE__);
        if (buf == NULL) {
            ext2_close_fd(fd);
            return NULL;
        }
    }
    uint64_t done = 0;
    while (done < size) {
        int64_t n = ext2_read_fd(fd, size - done, buf + done);
        if (n <= 0)
            break;
        done += (uint64_t) n;
    }
    ext2_close_fd(fd);
    if (done != size) {
        if (buf != NULL)
            kmfree_pages(buf, __func__, __LINE__);
        return NULL;
    }
    (void) meta;
    return buf;
}

static int32_t vfs_synth_get_cache(const char *rel, const ext2_meta_t *meta)
{
    spinlock_acquire(&vfs_synth_lock);
    for (int32_t i = 0; i < VFS_SYNTH_CACHE; i++) {
        vfs_synth_cache_t *c = &vfs_synth_cache[i];
        if (c->used && c->ino == meta->ino && c->size == meta->size
            && c->mtime == meta->mtime) {
            spinlock_release(&vfs_synth_lock);
            return i;
        }
    }
    spinlock_release(&vfs_synth_lock);

    uint8_t *data = vfs_synth_load(rel, meta->size, meta);
    if (data == NULL && meta->size != 0)
        return -1;

    spinlock_acquire(&vfs_synth_lock);
    for (int32_t i = 0; i < VFS_SYNTH_CACHE; i++) {
        vfs_synth_cache_t *c = &vfs_synth_cache[i];
        if (c->used && c->ino == meta->ino && c->size == meta->size
            && c->mtime == meta->mtime) {
            if (data != NULL)
                kmfree_pages(data, __func__, __LINE__);
            spinlock_release(&vfs_synth_lock);
            return i;
        }
    }
    int32_t idx = -1;
    for (int32_t i = 0; i < VFS_SYNTH_CACHE; i++) {
        if (!vfs_synth_cache[i].used) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (data != NULL)
            kmfree_pages(data, __func__, __LINE__);
        spinlock_release(&vfs_synth_lock);
        return -1;
    }
    vfs_synth_cache_t *c = &vfs_synth_cache[idx];
    c->used = true;
    c->ino = meta->ino;
    c->size = meta->size;
    c->mtime = meta->mtime;
    c->data = data;
    spinlock_release(&vfs_synth_lock);
    return idx;
}

static int64_t vfs_synth_read(int64_t sfd, uint64_t len, void *buff)
{
    uint64_t idx = (uint64_t) (-sfd - 1);
    vfs_synth_open_t *h = &vfs_synth_open[idx];
    uint64_t pos = h->pos;
    uint64_t size = h->meta.size;
    if (pos >= size || len == 0)
        return 0;
    int32_t ci = h->cache;
    if (ci < 0) {
        ci = vfs_synth_get_cache(h->rel, &h->meta);
        if (ci < 0)
            return -1;
        spinlock_acquire(&vfs_synth_lock);
        h->cache = ci;
        spinlock_release(&vfs_synth_lock);
    }
    uint64_t n = size - pos;
    if (n > len)
        n = len;
    if (n > 0 && vfs_synth_cache[ci].data != NULL)
        memcpy(buff, vfs_synth_cache[ci].data + pos, n);
    spinlock_acquire(&vfs_synth_lock);
    h->pos = pos + n;
    spinlock_release(&vfs_synth_lock);
    return (int64_t) n;
}

static int64_t vfs_synth_seek(int64_t sfd, uint64_t off, int64_t whence)
{
    uint64_t idx = (uint64_t) (-sfd - 1);
    vfs_synth_open_t *h = &vfs_synth_open[idx];
    int64_t base, target;
    spinlock_acquire(&vfs_synth_lock);
    if (whence == 0)
        base = 0;
    else if (whence == 1)
        base = (int64_t) h->pos;
    else if (whence == 2)
        base = (int64_t) h->meta.size;
    else {
        spinlock_release(&vfs_synth_lock);
        return -1;
    }
    target = base + (int64_t) off;
    if (target < 0) {
        spinlock_release(&vfs_synth_lock);
        return -1;
    }
    h->pos = (uint64_t) target;
    spinlock_release(&vfs_synth_lock);
    return target;
}

bool vfs_synth_stat(int64_t sfd, vfs_stat_t *st)
{
    if (!vfs_synth_is(sfd))
        return false;
    uint64_t idx = (uint64_t) (-sfd - 1);
    const ext2_meta_t *m = &vfs_synth_open[idx].meta;
    memset(st, 0, sizeof(*st));
    st->st_dev = 2;
    st->st_ino = (ino_t) m->ino;
    st->st_mode = (uint16_t) m->mode;
    st->st_nlink = m->nlink;
    st->st_uid = m->uid;
    st->st_gid = m->gid;
    st->st_size = (off_t) m->size;
    st->st_blksize = 512;
    st->st_blocks = (blkcnt_t) m->blocks;
    st->st_mtim.tv_sec = m->mtime;
    return true;
}

static int64_t vfs_synth_path(int64_t sfd, char *out, uint64_t outsz)
{
    if (!vfs_synth_is(sfd))
        return -1;
    uint64_t idx = (uint64_t) (-sfd - 1);
    uint64_t n = strlen(vfs_synth_open[idx].rel) + 1;
    if (n > outsz)
        return -1;
    memcpy(out, vfs_synth_open[idx].rel, n);
    return (int64_t) n;
}

/* The pipe buffer is 4 KiB, so a larger transfer only wastes a mapping. */
#define VFS_PIPE_IO_MAX     4096

/* Internal sentinel: the pipe server would block; the caller retries. */
#define VFS_IO_AGAIN        (-2)

/* Return the node descriptor for a fd */
vfs_node_desc_t *vfs_fd_to_desc(vfs_fd_t fd, const char *func)
{
    process_t *t = sched_get_current_process();
    if (t == NULL)
        return NULL;

    int32_t kind = 0, svc = 0;
    int64_t sfd = 0;
    uint64_t size = 0, seek = 0;

    if (process_fd_get((int32_t) fd, &kind, &svc, &sfd, &size, &seek) != 0) {
        klogw
            ("VFS: %s() cannot locate %ld (0x%016lx) in file list of process %ld\n",
             func, (int64_t) fd, (int64_t) fd, (int64_t) t->pid);
        return NULL;
    }

    vfs_node_desc_t *desc = &t->fd_scratch;

    memset(desc, 0, sizeof(*desc));
    desc->server = true;
    desc->svc = svc;
    desc->server_fd = sfd;
    desc->server_size = size;
    desc->seek_pos = seek;
    return desc;
}

/* Move a memory object's contents to/from a kernel buffer. */
/* Allocate a memory object of len bytes with a transferable fd in the
 * current process. The caller keeps the creation reference for its own use. */
static int64_t vfs_server_read(int64_t sfd, uint64_t len, void *buff)
{
    if (len > VFS_SERVER_IO_MAX)
        len = VFS_SERVER_IO_MAX;

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(len, &mh);
    if (mo == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_READ;
    req.words[0] = (uint64_t) sfd;
    req.words[1] = len;
    req.words[2] = (uint64_t) sched_get_pid();
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep) || (int64_t) rep.words[0] < 0) {
        memobj_unref(mo);
        return -1;
    }

    uint64_t n = rep.words[1];
    if (n > len)
        n = len;
    memobj_copy_out(mo, buff, n, 0);
    memobj_unref(mo);
    return (int64_t) n;
}

static int64_t vfs_server_write(int64_t sfd, uint64_t len, const void *buff)
{
    if (len == 0)
        return 0;
    if (len > VFS_SERVER_IO_MAX)
        len = VFS_SERVER_IO_MAX;

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(len, &mh);
    if (mo == NULL)
        return -1;

    memobj_copy_in(mo, buff, len, 0);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_WRITE;
    req.words[0] = (uint64_t) sfd;
    req.words[1] = len;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }
    if ((int64_t) rep.words[0] < 0) {
        int64_t rc = (int64_t) rep.words[0];

        memobj_unref(mo);
        return rc;
    }

    memobj_unref(mo);
    return (int64_t) rep.words[1];
}

static int64_t vfs_server_close(int32_t svc, int64_t sfd)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    if (svc == SVC_PIPE)
        req.tag = PIPE_CLOSE;
    else if (svc == SVC_NET)
        req.tag = NET_CLOSE;
    else if (svc == SVC_EVENT)
        req.tag = EVENT_CLOSE;
    else if (svc == SVC_SIGNALFD)
        req.tag = SIGNALFD_CLOSE;
    else if (svc == SVC_EPOLL)
        req.tag = EPOLL_CLOSE;
    else if (svc == SVC_MEMFD)
        req.tag = MEMFD_CLOSE;
    else
        req.tag = VFS_CLOSE;
    req.words[0] = (uint64_t) sfd;

    if (!router_forward(svc, &req, &rep))
        return -1;
    return (int64_t) rep.words[0];
}

/* One bounded read/write against the pipe server. Returns the byte count, 0 at
 * EOF (read only), VFS_IO_AGAIN when it would block, or -1 on error. Small
 * transfers travel inline in the message words to avoid a memory object (and a
 * page allocation) per byte. */
static int64_t vfs_pipe_xfer(int64_t sfd, uint64_t tag, uint64_t len,
                             void *buff)
{
    if (len > VFS_PIPE_IO_MAX)
        len = VFS_PIPE_IO_MAX;

    bool inline_data = (len <= PIPE_INLINE_MAX);
    handle_t mh = 0;
    memobj_t *mo = NULL;

    if (!inline_data) {
        mo = memobj_alloc_handle(len ? len : 1, &mh);
        if (mo == NULL)
            return -1;
        if (tag == PIPE_WRITE)
            memobj_copy_in(mo, buff, len, 0);
    }

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = tag;
    req.words[0] = (uint64_t) sfd;
    req.words[1] = len;

    if (inline_data) {
        if (tag == PIPE_WRITE && len > 0)
            memcpy(&req.words[2], buff, len);
    } else {
        req.xfer[0] = mh;
        req.xfer_count = 1;
    }

    /* A read or write blocks until the other end makes progress, so wait for
     * the deferred reply without a timeout. */
    if (!router_forward_timeout(SVC_PIPE, &req, &rep, -1)) {
        if (mo != NULL)
            memobj_unref(mo);
        return -1;
    }

    if ((int64_t) rep.words[0] < 0) {
        int64_t rc = (int64_t) rep.words[0];

        if (mo != NULL)
            memobj_unref(mo);
        return (rc == PIPE_EAGAIN) ? VFS_IO_AGAIN : rc;
    }

    int64_t n = (int64_t) rep.words[1];

    if (tag == PIPE_READ && n > 0) {
        if (inline_data)
            memcpy(buff, &rep.words[2], n);
        else
            memobj_copy_out(mo, buff, n, 0);
    }

    if (mo != NULL)
        memobj_unref(mo);
    return n;
}

/* Blocking pipe read/write. The pipe server holds a request that cannot make
 * progress and answers it once the other end moves data or closes. When its
 * deferred table is full it answers EAGAIN, so retry until a slot frees. */
static int64_t vfs_pipe_rw(int64_t sfd, uint64_t tag, uint64_t len, void *buff)
{
    for (;;) {
        int64_t r = vfs_pipe_xfer(sfd, tag, len, buff);

        if (r != VFS_IO_AGAIN)
            return r;
        sched_sleep(1);
    }
}

/* Pack "cwd\0path\0" at the start of the request buffer. */
static void memobj_pack_cwd_path(memobj_t * mo, const char *cwd,
                                 const char *path)
{
    uint64_t clen = strlen(cwd) + 1;
    uint64_t plen = strlen(path) + 1;

    if (clen > VFS_IO_DATA_OFF)
        clen = VFS_IO_DATA_OFF;
    if (clen + plen > VFS_IO_DATA_OFF)
        plen = VFS_IO_DATA_OFF - clen;

    memobj_copy_in(mo, cwd, clen, 0);
    if (plen > 1)
        memobj_copy_in(mo, path, plen, clen);
}

/* Read the index-th NUL-terminated path from a redirect buffer. The caller
 * frees it with kmfree(). */
static char *memobj_read_path_at_alloc(memobj_t * mo, uint32_t index)
{
    char *tmp = kmalloc(VFS_IO_DATA_OFF);
    char *out = NULL;
    uint64_t pos = 0;

    if (tmp == NULL)
        return NULL;
    memobj_copy_out(mo, tmp, VFS_IO_DATA_OFF - 1, 0);
    tmp[VFS_IO_DATA_OFF - 1] = '\0';

    for (uint32_t i = 0; i <= index && pos < VFS_IO_DATA_OFF; i++) {
        uint64_t n = strlen(tmp + pos);

        if (i == index) {
            out = kmalloc(n + 1);
            if (out != NULL)
                memcpy(out, tmp + pos, n + 1);
            break;
        }
        pos += n + 1;
    }

    kmfree(tmp);
    return out;
}

static char *memobj_read_path_alloc(memobj_t * mo)
{
    return memobj_read_path_at_alloc(mo, 0);
}

/* Return the ext2 mount-relative path for cwd+path, or NULL when the path is
 * outside /data. The caller supplies the result buffer. */
static const char *vfs_ext_rel(const char *cwd, const char *path, char *buf,
                               uint64_t bufsz)
{
    char joined[VFS_MAX_PATH_LEN];
    const char *abs = path;

    if (path == NULL)
        return NULL;

    if (path[0] != '/') {
        uint64_t cl = strlen(cwd);
        uint64_t pl = strlen(path);

        if (cl + pl + 2 > sizeof(joined))
            return NULL;
        memcpy(joined, cwd, cl);
        if (cl > 0 && joined[cl - 1] != '/')
            joined[cl++] = '/';
        memcpy(joined + cl, path, pl + 1);
        abs = joined;
    }

    if (strncmp(abs, "/data", 5) != 0
        || (abs[5] != '\0' && abs[5] != '/'))
        return NULL;

    const char *rel = abs + 5;

    if (*rel == '\0')
        rel = "/";
    uint64_t n = strlen(rel) + 1;

    if (n > bufsz)
        return NULL;
    memcpy(buf, rel, n);
    return buf;
}

static void ext2_meta_to_vfs(const ext2_meta_t * m, vfs_stat_t * out)
{
    memset(out, 0, sizeof(*out));
    out->st_dev = 2;
    out->st_ino = (ino_t) m->ino;
    out->st_mode = (uint16_t) m->mode;
    out->st_nlink = m->nlink;
    out->st_uid = m->uid;
    out->st_gid = m->gid;
    out->st_size = (off_t) m->size;
    out->st_blksize = 512;
    out->st_blocks = (blkcnt_t) m->blocks;
    out->st_mtim.tv_sec = m->mtime;
}

/* Cache metadata for immutable initrd paths. Compilers issue thousands of
 * repeated stat calls while searching include directories; for initrd paths
 * each miss costs a full VFS-server IPC plus memory-object map/unmap. */
#define VFS_STAT_CACHE_SIZE 1024
#define VFS_STAT_CACHE_PATH 256

typedef struct {
    uint32_t gen;
    bool ok;
    char path[VFS_STAT_CACHE_PATH];
    vfs_stat_t st;
} vfs_stat_cache_t;

static vfs_stat_cache_t vfs_stat_cache[VFS_STAT_CACHE_SIZE];
static spinlock_t vfs_stat_cache_lock;
static uint32_t vfs_stat_cache_gen = 1;

static bool vfs_stat_cache_key(const char *cwd, const char *path,
                               char *key, uint64_t cap)
{
    if (path == NULL)
        return false;
    if (path[0] == '/') {
        uint64_t n = strlen(path);

        if (n >= cap)
            return false;
        memcpy(key, path, n + 1);
        return true;
    }

    uint64_t cl = (cwd != NULL) ? strlen(cwd) : 0;
    uint64_t pl = strlen(path);
    uint64_t slash = (cl == 0 || cwd[cl - 1] != '/') ? 1 : 0;

    if (cl + slash + pl + 1 > cap)
        return false;
    if (cl > 0)
        memcpy(key, cwd, cl);
    if (slash)
        key[cl++] = '/';
    memcpy(key + cl, path, pl + 1);
    return true;
}

static bool vfs_stat_cacheable_path(const char *key)
{
    static const char *const roots[] = {
        "/usr/", "/lib/", "/bin/", "/sbin/", "/assets/",
    };

    for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); i++)
        if (strncmp(key, roots[i], strlen(roots[i])) == 0)
            return true;
    return false;
}

static uint32_t vfs_stat_cache_hash(const char *path)
{
    uint32_t h = 2166136261u;

    while (*path != '\0') {
        h ^= (uint8_t) *path++;
        h *= 16777619u;
    }
    return h & (VFS_STAT_CACHE_SIZE - 1);
}

static void vfs_stat_cache_invalidate_all(void)
{
    spinlock_acquire(&vfs_stat_cache_lock);
    vfs_stat_cache_gen++;
    if (vfs_stat_cache_gen == 0)
        vfs_stat_cache_gen = 1;
    spinlock_release(&vfs_stat_cache_lock);
}

static void vfs_stat_cache_invalidate_path(const char *cwd, const char *path)
{
    char key[VFS_STAT_CACHE_PATH];

    if (!vfs_stat_cache_key(cwd, path, key, sizeof(key))
        || !vfs_stat_cacheable_path(key))
        return;
    vfs_stat_cache_invalidate_all();
}

static bool vfs_stat_cache_lookup(const char *key, bool *ok,
                                  vfs_stat_t * out)
{
    uint32_t idx = vfs_stat_cache_hash(key);

    spinlock_acquire(&vfs_stat_cache_lock);
    vfs_stat_cache_t *c = &vfs_stat_cache[idx];
    bool hit = c->gen == vfs_stat_cache_gen
        && strcmp(c->path, key) == 0;

    if (hit) {
        *ok = c->ok;
        if (c->ok && out != NULL)
            *out = c->st;
    }
    spinlock_release(&vfs_stat_cache_lock);
    return hit;
}

static void vfs_stat_cache_store(const char *key, bool ok,
                                 const vfs_stat_t * st)
{
    uint32_t idx = vfs_stat_cache_hash(key);

    spinlock_acquire(&vfs_stat_cache_lock);
    vfs_stat_cache_t *c = &vfs_stat_cache[idx];

    c->gen = vfs_stat_cache_gen;
    c->ok = ok;
    uint64_t n = strlen(key);

    memcpy(c->path, key, n + 1);
    if (ok && st != NULL)
        c->st = *st;
    spinlock_release(&vfs_stat_cache_lock);
}

/* Stat a path. The VFS server resolves cwd+path; when the path is under the FAT
 * mount it redirects and the kernel asks the FAT server. */
int64_t vfs_stat_path(const char *cwd, const char *path, vfs_stat_t * out)
{
    char relbuf[VFS_MAX_PATH_LEN];
    const char *rel = vfs_ext_rel(cwd, path, relbuf, sizeof(relbuf));

    if (rel != NULL) {
        ext2_meta_t m;

        if (ext2_stat_path(rel, &m) < 0)
            return -1;
        ext2_meta_to_vfs(&m, out);
        return 0;
    }

    char cache_key[VFS_STAT_CACHE_PATH];
    bool cacheable = vfs_stat_cache_key(cwd, path, cache_key,
                                       sizeof(cache_key))
        && vfs_stat_cacheable_path(cache_key);
    uint32_t cache_gen = 0;
    bool cached_ok = false;

    if (cacheable) {
        if (vfs_stat_cache_lookup(cache_key, &cached_ok, out))
            return cached_ok ? 0 : -1;
        spinlock_acquire(&vfs_stat_cache_lock);
        cache_gen = vfs_stat_cache_gen;
        spinlock_release(&vfs_stat_cache_lock);
    }

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_FSTATAT;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc == VFS_REDIRECT_FAT) {
        char *rel = memobj_read_path_alloc(mo);
        uint64_t size = 0;
        bool is_dir = false;

        memobj_unref(mo);
        if (rel == NULL)
            return -1;
        int64_t r = fat32_stat_path(rel, &size, &is_dir);

        kmfree(rel);
        if (r < 0)
            return -1;
        memset(out, 0, sizeof(*out));
        out->st_mode = is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644);
        out->st_nlink = 1;
        out->st_size = size;
        return 0;
    }

    if (rc == VFS_REDIRECT_EXT) {
        char *rel = memobj_read_path_alloc(mo);
        ext2_meta_t m;

        memobj_unref(mo);
        if (rel == NULL)
            return -1;
        int64_t r = ext2_stat_path(rel, &m);

        kmfree(rel);
        if (r < 0)
            return -1;
        ext2_meta_to_vfs(&m, out);
        return 0;
    }

    if (rc < 0) {
        memobj_unref(mo);
        if (cacheable && rc == -2 && cache_gen == vfs_stat_cache_gen)
            vfs_stat_cache_store(cache_key, false, NULL);
        return rc;
    }

    memobj_copy_out(mo, out, sizeof(vfs_stat_t), VFS_IO_DATA_OFF);
    memobj_unref(mo);
    if (cacheable && cache_gen == vfs_stat_cache_gen)
        vfs_stat_cache_store(cache_key, true, out);
    return 0;
}

int64_t vfs_statfs_path(const char *cwd, const char *path, vfs_statfs_t * out)
{
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_STATFS;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc == VFS_REDIRECT_EXT) {
        char *rel = memobj_read_path_alloc(mo);

        memobj_unref(mo);
        if (rel == NULL)
            return -1;
        rc = ext2_statfs_path(rel, out);
        kmfree(rel);
        return rc;
    }

    if (rc == VFS_REDIRECT_FAT) {
        char *rel = memobj_read_path_alloc(mo);
        uint64_t bsize = 0, blocks = 0, bfree = 0;

        memobj_unref(mo);
        if (rel == NULL)
            return -1;
        rc = fat32_statfs_path(rel, &bsize, &blocks, &bfree);
        kmfree(rel);
        if (rc < 0)
            return -1;
        out->bsize = bsize;
        out->blocks = blocks;
        out->bfree = bfree;
        out->bavail = bfree;
        out->files = 0;
        out->ffree = 0;
        return 0;
    }
    if (rc < 0) {
        memobj_unref(mo);
        return rc;
    }

    uint64_t vals[6];

    memobj_copy_out(mo, vals, sizeof(vals), VFS_IO_DATA_OFF);
    memobj_unref(mo);
    out->bsize = vals[0];
    out->blocks = vals[1];
    out->bfree = vals[2];
    out->bavail = vals[3];
    out->files = vals[4];
    out->ffree = vals[5];
    return 0;
}

int64_t vfs_access_path(const char *cwd, const char *path, uint64_t mode)
{
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_FACCESSAT;
    req.words[0] = mode;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc == VFS_REDIRECT_FAT) {
        char *rel = memobj_read_path_alloc(mo);
        uint64_t size = 0;
        bool is_dir = false;
        int64_t r;

        memobj_unref(mo);
        if (rel == NULL)
            return -1;
        r = (fat32_stat_path(rel, &size, &is_dir) == 0) ? 0 : -1;
        kmfree(rel);
        return r;
    }

    if (rc == VFS_REDIRECT_EXT) {
        char *rel = memobj_read_path_alloc(mo);
        ext2_meta_t m;
        int64_t r;

        memobj_unref(mo);
        if (rel == NULL)
            return -1;
        r = (ext2_stat_path(rel, &m) == 0) ? 0 : -1;
        kmfree(rel);
        return r;
    }

    memobj_unref(mo);
    return rc;
}

int64_t vfs_unlink_path(const char *cwd, const char *path)
{
    vfs_stat_cache_invalidate_path(cwd, path);
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_UNLINK;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc == VFS_REDIRECT_EXT) {
        char *rel = memobj_read_path_alloc(mo);

        if (rel == NULL) {
            memobj_unref(mo);
            return -1;
        }
        rc = ext2_unlink_path(rel);
        kmfree(rel);
    } else if (rc == VFS_REDIRECT_FAT) {
        char *rel = memobj_read_path_alloc(mo);

        if (rel == NULL) {
            memobj_unref(mo);
            return -1;
        }
        rc = fat32_unlink_path(rel);
        kmfree(rel);
    }
    memobj_unref(mo);
    return rc;
}

/* Pack "cwd\0a\0b\0" (b may be NULL) for the path calls. */
static void memobj_pack_paths(memobj_t * mo, const char *cwd, const char *a,
                              const char *b)
{
    const char *strs[3] = { cwd, a, b };
    uint64_t off = 0;

    for (int32_t i = 0; i < 3; i++) {
        uint64_t n;

        if (strs[i] == NULL)
            continue;
        n = strlen(strs[i]) + 1;
        if (off + n > VFS_IO_DATA_OFF)
            break;
        memobj_copy_in(mo, strs[i], n, off);
        off += n;
    }
}

/* Forward a path-shaped request (mkdir, symlink, rename). */
static int64_t vfs_path_cmd(uint64_t tag, const char *cwd, const char *a,
                            const char *b)
{
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_paths(mo, cwd, a, b);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = tag;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc == VFS_REDIRECT_FAT)
        rc = -30;               /* -EROFS */
    memobj_unref(mo);
    return rc;
}

int64_t vfs_mkdir_path(const char *cwd, const char *path)
{
    vfs_stat_cache_invalidate_path(cwd, path);
    return vfs_path_cmd(VFS_MKDIRAT, cwd, path, NULL);
}

int64_t vfs_mknod_path(const char *cwd, const char *path, uint32_t mode)
{
    vfs_stat_cache_invalidate_path(cwd, path);
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_MKNODAT;
    req.words[0] = mode;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc == VFS_REDIRECT_EXT) {
        char *rel = memobj_read_path_alloc(mo);

        memobj_unref(mo);
        if (rel == NULL)
            return -1;
        rc = ext2_mkfifo_path(rel);
        kmfree(rel);
        return rc;
    }

    memobj_unref(mo);
    return rc;
}

int64_t vfs_symlink_path(const char *cwd, const char *target, const char *path)
{
    vfs_stat_cache_invalidate_path(cwd, path);
    return vfs_path_cmd(VFS_SYMLINKAT, cwd, path, target);
}

int64_t vfs_link_path(const char *oldp, const char *newp)
{
    vfs_stat_cache_invalidate_path("/", newp);
    vfs_stat_cache_invalidate_path("/", oldp);
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_paths(mo, "/", oldp, newp);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_LINKAT;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc == VFS_REDIRECT_EXT) {
        char *oldrel = memobj_read_path_at_alloc(mo, 0);
        char *newrel = memobj_read_path_at_alloc(mo, 1);

        rc = (oldrel != NULL && newrel != NULL)
            ? ext2_link_path(oldrel, newrel) : -1;
        if (oldrel != NULL)
            kmfree(oldrel);
        if (newrel != NULL)
            kmfree(newrel);
    } else if (rc == VFS_REDIRECT_FAT) {
        rc = -30;               /* -EROFS */
    }

    memobj_unref(mo);
    return rc;
}

int64_t vfs_rename_path(const char *cwd, const char *oldp, const char *newp)
{
    vfs_stat_cache_invalidate_path(cwd, oldp);
    vfs_stat_cache_invalidate_path(cwd, newp);
    return vfs_path_cmd(VFS_RENAMEAT, cwd, oldp, newp);
}

int64_t vfs_readlink_path(const char *cwd, const char *path, char *out,
                          uint64_t outsz)
{
    char relbuf[VFS_MAX_PATH_LEN];
    const char *rel = vfs_ext_rel(cwd, path, relbuf, sizeof(relbuf));

    if (rel != NULL) {
        ext2_meta_t m;

        if (ext2_stat_path(rel, &m) < 0)
            return -2;          /* -ENOENT */
        if ((m.mode & 0xF000) != 0xA000)
            return -22;         /* -EINVAL: not a symlink */
    }

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_READLINK;
    req.words[0] = outsz;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    int64_t rc = (int64_t) rep.words[0];
    uint64_t n = 0;

    if (rc == 0) {
        n = rep.words[1];
        if (n > outsz)
            n = outsz;
        if (out != NULL)
            memobj_copy_out(mo, out, n, VFS_IO_DATA_OFF);
    }
    memobj_unref(mo);
    return (rc == 0) ? (int64_t) n : rc;
}

/* Open a path; fills *svc with the service that owns the returned fd. */
static vfs_fd_t vfs_open_fifo_vfs(const char *cwd, const char *path,
                                  int32_t flags, int32_t *svc)
{
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return VFS_INVALID_FD;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_OPENAT;
    req.words[0] = (uint64_t) flags;
    req.words[2] = 1;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return VFS_INVALID_FD;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc < 0) {
        memobj_unref(mo);
        return VFS_INVALID_FD;
    }

    int64_t sfd = (int64_t) rep.words[1];
    uint64_t size = rep.words[2];

    memobj_unref(mo);
    if (svc != NULL)
        *svc = SVC_FS;
    return vfs_open_server(sfd, path, VFS_MODE_READWRITE, size);
}

vfs_fd_t vfs_open_path(const char *cwd, const char *path, int32_t flags,
                       int32_t *svc)
{
    if (flags & (O_CREAT | O_TRUNC))
        vfs_stat_cache_invalidate_path(cwd, path);
    char relbuf[VFS_MAX_PATH_LEN];
    char absbuf[VFS_MAX_PATH_LEN];
    const char *rel;

    /* Resolve a relative path in the kernel before forwarding it. The VFS
     * server's cwd join is not reliable for a root-directory cwd. */
    if (path[0] != '/') {
        uint64_t cl = strlen(cwd);
        uint64_t pl = strlen(path);

        if (cl + pl + 2 > sizeof(absbuf)) {
            return VFS_INVALID_FD;
        }
        memcpy(absbuf, cwd, cl);
        if (cl == 0 || absbuf[cl - 1] != '/')
            absbuf[cl++] = '/';
        memcpy(absbuf + cl, path, pl + 1);
        path = absbuf;
        cwd = "/";
    }

    rel = vfs_ext_rel(cwd, path, relbuf, sizeof(relbuf));

    if (rel != NULL) {
        if (((flags & O_ACCMODE) == O_RDONLY) && !(flags & (O_CREAT | O_TRUNC))) {
            ext2_meta_t sm;

            if (vfs_synth_allowed(rel)
                && ext2_stat_path(rel, &sm) == 0
                && (sm.mode & 0xF000) == 0x8000
                && sm.size <= VFS_SYNTH_MAX_FILE) {
                process_t *cp = sched_get_current_process();
                bool allowed = true;

                if (cp != NULL && cp->uid != 0) {
                    uint32_t bits = (sm.uid == cp->uid) ? ((sm.mode >> 6) & 7u)
                        : (sm.gid == cp->gid) ? ((sm.mode >> 3) & 7u)
                        : (sm.mode & 7u);
                    if ((4u & bits) != 4u)
                        allowed = false;
                }
                if (allowed) {
                    int64_t sfd = vfs_synth_create(rel, &sm);
                    if (sfd != 0) {
                        if (svc != NULL)
                            *svc = SVC_EXT;
                        return vfs_open_server_svc(sfd, rel, VFS_MODE_READ,
                                                   sm.size, SVC_EXT);
                    }
                }
            }
        }
        uint64_t size = 0;
        bool is_dir = false;
        uint32_t mode = 0;
        int64_t efd = ext2_open_path(rel, &size, &is_dir, &mode);
        bool created = false;

        if (efd < 0 && (flags & O_CREAT)) {
            efd = ext2_create_path(rel, &size);
            created = efd >= 0;
        }
        if (efd < 0)
            return VFS_INVALID_FD;

        process_t *cp = sched_get_current_process();

        /* Apply the create mask, then enforce the permission bits for anyone
         * other than root. */
        if (created && cp != NULL)
            ext2_chmod_path(rel, 0666u & ~cp->umask);
        if (cp != NULL && cp->uid != 0) {
            ext2_meta_t m;

            if (ext2_stat_path(rel, &m) == 0) {
                uint32_t acc = (uint32_t) (flags & 3);
                uint32_t want = (acc == 0) ? 4u : (acc == 1) ? 2u : 6u;
                uint32_t bits = (m.uid == cp->uid) ? ((m.mode >> 6) & 7u)
                    : (m.gid == cp->gid) ? ((m.mode >> 3) & 7u)
                    : (m.mode & 7u);

                if ((want & bits) != want) {
                    ext2_close_fd(efd);
                    return VFS_INVALID_FD;
                }
            }
        }
        if ((mode & 0xF000) == 0x1000) {
            ext2_close_fd(efd);
            return vfs_open_fifo_vfs(cwd, path, flags, svc);
        }
        if (flags & O_TRUNC) {
            if (ext2_trunc_fd(efd, 0) < 0) {
                ext2_close_fd(efd);
                return VFS_INVALID_FD;
            }
            size = 0;
        }

        vfs_openmode_t wmode = ((flags & O_ACCMODE) == O_RDONLY)
            ? VFS_MODE_READ : VFS_MODE_READWRITE;

        if (svc != NULL)
            *svc = SVC_EXT;
        return vfs_open_server_svc(efd, rel, wmode, size, SVC_EXT);
    }

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return VFS_INVALID_FD;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_OPENAT;
    req.words[0] = (uint64_t) flags;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return VFS_INVALID_FD;
    }

    int64_t rc = (int64_t) rep.words[0];

    if (rc == VFS_REDIRECT_FAT) {
        char *rel = memobj_read_path_alloc(mo);
        uint64_t size = 0;
        int64_t ffd;

        memobj_unref(mo);
        if (rel == NULL)
            return VFS_INVALID_FD;

        ffd = (flags & O_CREAT) ? fat32_create_path(rel, &size)
            : fat32_open_path(rel, &size);

        if (ffd < 0) {
            kmfree(rel);
            return VFS_INVALID_FD;
        }
        if (flags & O_TRUNC) {
            if (fat32_trunc_fd(ffd, 0) < 0) {
                fat32_close_fd(ffd);
                kmfree(rel);
                return VFS_INVALID_FD;
            }
            size = 0;
        }

        vfs_openmode_t wmode = ((flags & O_ACCMODE) == O_RDONLY)
            ? VFS_MODE_READ : VFS_MODE_READWRITE;

        if (svc != NULL)
            *svc = SVC_FAT;
        vfs_fd_t fd = vfs_open_server_svc(ffd, rel, wmode, size, SVC_FAT);
        kmfree(rel);
        return fd;
    }

    if (rc == VFS_REDIRECT_EXT) {
        char *rel = memobj_read_path_alloc(mo);
        uint64_t size = 0;
        bool is_dir = false;
        uint32_t mode = 0;
        int64_t efd;

        memobj_unref(mo);
        if (rel == NULL)
            return VFS_INVALID_FD;

        /* O_CREAT opens (and creates) through the ext2 server; a plain open
         * only resolves an existing file. */
        if (flags & O_CREAT)
            efd = ext2_create_path(rel, &size);
        else
            efd = ext2_open_path(rel, &size, &is_dir, &mode);

        if (efd < 0) {
            kmfree(rel);
            return VFS_INVALID_FD;
        }

        vfs_openmode_t wmode = ((flags & O_ACCMODE) == O_RDONLY)
            ? VFS_MODE_READ : VFS_MODE_READWRITE;

        if (svc != NULL)
            *svc = SVC_EXT;
        vfs_fd_t fd = vfs_open_server_svc(efd, rel, wmode, size, SVC_EXT);
        kmfree(rel);
        return fd;
    }

    if (rc < 0) {
        memobj_unref(mo);
        return VFS_INVALID_FD;
    }

    int64_t sfd = (int64_t) rep.words[1];
    uint64_t size = rep.words[2];

    memobj_unref(mo);
    if (svc != NULL)
        *svc = SVC_FS;
    return vfs_open_server(sfd, path, VFS_MODE_READWRITE, size);
}

/* Stat an open server fd. out must be a kernel buffer of at least
 * sizeof(vfs_stat_t). */
int64_t vfs_server_fstat(int64_t sfd, void *out)
{
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_FSTAT;
    req.words[0] = (uint64_t) sfd;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep) || (int64_t) rep.words[0] < 0) {
        memobj_unref(mo);
        return -1;
    }

    memobj_copy_out(mo, out, sizeof(vfs_stat_t), VFS_IO_DATA_OFF);
    memobj_unref(mo);
    return 0;
}

/* Read the next directory entry of a server-backed directory fd. out must be a
 * kernel buffer of at least sizeof(dirent_t). */
int64_t vfs_server_readdir(vfs_fd_t fd, void *out)
{
    vfs_node_desc_t *desc = vfs_fd_to_desc(fd, __func__);

    if (desc == NULL || !desc->server)
        return -1;

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_READDIR;
    req.words[0] = (uint64_t) desc->server_fd;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep) || (int64_t) rep.words[0] < 0) {
        memobj_unref(mo);
        return -1;
    }

    memobj_copy_out(mo, out, sizeof(dirent_t), VFS_IO_DATA_OFF);
    memobj_unref(mo);
    return 0;
}


/* Return the normalized path of an open directory fd. */
int64_t vfs_fd_path(int32_t fd, char *out, uint64_t outsz)
{
    int32_t kind = 0, svc = 0;
    int64_t sfd = 0;

    int32_t gr = process_fd_get(fd, &kind, &svc, &sfd, NULL, NULL);

    if (gr != 0)
        return -1;

    if (svc == SVC_EXT) {
        char rel[EXT2_PATH_MAX];
        int64_t n = vfs_synth_is(sfd)
            ? vfs_synth_path(sfd, rel, sizeof(rel))
            : ext2_fd_path(sfd, rel, sizeof(rel));

        if (n <= 0)
            return -1;

        /* The ext2 server sees the mount-relative path; callers need the
         * guest-visible path under /data. */
        const char *rp = rel;
        uint64_t rl = strlen(rel);
        uint64_t prefix = 5;
        uint64_t outn = prefix;

        if (rl == 1 && rel[0] == '/') {
            rl = 0;
        } else if (rl > 0 && rel[0] == '/') {
            rp++;
            rl--;
        }
        if (prefix + (rl ? rl + 1 : 0) + 1 > outsz)
            return -1;
        memcpy(out, "/data", prefix);
        if (rl) {
            out[outn++] = '/';
            memcpy(out + outn, rp, rl);
            outn += rl;
        }
        out[outn] = '\0';
        return (int64_t) outn + 1;
    }

    if (svc != SVC_FS)
        return -1;

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_FD_PATH;
    req.words[0] = (uint64_t) sfd;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep) || (int64_t) rep.words[0] < 0) {
        memobj_unref(mo);
        return -1;
    }

    uint64_t n = rep.words[1];

    if (n == 0 || n > outsz || n > VFS_IO_BUF_SIZE) {
        memobj_unref(mo);
        return -1;
    }
    memobj_copy_out(mo, out, n, 0);
    memobj_unref(mo);
    return (int64_t) n;
}

/* Move a server-backed file descriptor's read offset. */
static int64_t vfs_server_seek(int64_t sfd, uint64_t pos, int64_t whence)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_SEEK;
    req.words[0] = (uint64_t) sfd;
    req.words[1] = pos;
    req.words[2] = (uint64_t) whence;

    if (!router_forward(SVC_FS, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;
    return (int64_t) rep.words[1];
}


int64_t vfs_rmdir_path(const char *cwd, const char *path)
{
    vfs_stat_cache_invalidate_path(cwd, path);
    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_RMDIR;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep)) {
        memobj_unref(mo);
        return -1;
    }

    memobj_unref(mo);
    return (int64_t) rep.words[0];
}

/* Add a reference to a server fd's open file description (used by fork). */
void vfs_server_ref_fd(int32_t svc, int64_t sfd)
{
    if (router_lookup(svc) == NULL)
        return;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_FD_FORK;
    req.words[0] = (uint64_t) sfd;
    router_forward(svc, &req, &rep);
}

/* Buffer regular-file writes in the kernel and flush them to the VFS server
 * on close. Linkers emit an executable in many small write syscalls; batching
 * turns that into a few large transfers. */
#define VFS_WRITE_CACHE_MAX (16 * 1024 * 1024)
#define VFS_WRITE_CACHE_INIT (64 * 1024)
#define VFS_WRITE_CACHE_SLOTS 4

/** @brief Buffered writes for one server file descriptor. */
typedef struct {
    bool used;
    int64_t sfd;
    uint8_t *data;
    uint64_t cap;
    uint64_t len;
    uint64_t pos;
} vfs_write_cache_t;

static vfs_write_cache_t vfs_write_caches[VFS_WRITE_CACHE_SLOTS];
static spinlock_t vfs_write_cache_lock;

static vfs_write_cache_t *vfs_write_cache_find(int64_t sfd)
{
    for (uint32_t i = 0; i < VFS_WRITE_CACHE_SLOTS; i++) {
        if (vfs_write_caches[i].used && vfs_write_caches[i].sfd == sfd)
            return &vfs_write_caches[i];
    }
    return NULL;
}

static void vfs_write_cache_flush(int64_t sfd)
{
    spinlock_acquire(&vfs_write_cache_lock);
    vfs_write_cache_t *c = vfs_write_cache_find(sfd);

    if (c == NULL) {
        spinlock_release(&vfs_write_cache_lock);
        return;
    }

    uint8_t *data = c->data;
    uint64_t len = c->len;

    c->used = false;
    c->data = NULL;
    c->len = 0;
    spinlock_release(&vfs_write_cache_lock);

    uint64_t done = 0;

    while (data != NULL && done < len) {
        int64_t n = vfs_server_write(sfd, len - done, data + done);

        if (n <= 0)
            break;
        done += (uint64_t) n;
    }
    if (data != NULL)
        kmfree(data);
}

/* Large initrd files are read through the VFS server one small BFD read at a
 * time. Cache the whole file in the kernel on first read; the server round trip
 * then covers the file once instead of once per object header. */
#define VFS_FILE_CACHE_MIN  (1024 * 1024)
#define VFS_FILE_CACHE_SLOTS 8

/** @brief A large initrd file cached whole in the kernel. */
typedef struct {
    bool used;
    int64_t sfd;
    uint8_t *data;
    uint64_t len;
    uint64_t pos;
} vfs_file_cache_t;

static vfs_file_cache_t vfs_file_caches[VFS_FILE_CACHE_SLOTS];
static spinlock_t vfs_file_cache_lock;

static vfs_file_cache_t *vfs_file_cache_find(int64_t sfd)
{
    for (uint32_t i = 0; i < VFS_FILE_CACHE_SLOTS; i++) {
        if (vfs_file_caches[i].used && vfs_file_caches[i].sfd == sfd)
            return &vfs_file_caches[i];
    }
    return NULL;
}

static void vfs_file_cache_drop(int64_t sfd)
{
    spinlock_acquire(&vfs_file_cache_lock);
    vfs_file_cache_t *c = vfs_file_cache_find(sfd);

    if (c != NULL) {
        uint8_t *old = c->data;

        c->used = false;
        c->sfd = 0;
        c->data = NULL;
        c->len = 0;
        c->pos = 0;
        spinlock_release(&vfs_file_cache_lock);
        if (old != NULL)
            kmfree(old);
        return;
    }
    spinlock_release(&vfs_file_cache_lock);
}

static int64_t vfs_file_cache_load(int64_t sfd, uint64_t size)
{
    uint8_t *data = kmalloc(size);

    if (data == NULL)
        return -1;

    uint64_t done = 0;

    while (done < size) {
        int64_t n = vfs_server_read(sfd, size - done, data + done);

        if (n <= 0)
            break;
        done += (uint64_t) n;
    }

    if (done == 0) {
        kmfree(data);
        return -1;
    }

    spinlock_acquire(&vfs_file_cache_lock);

    vfs_file_cache_t *c = vfs_file_cache_find(sfd);

    if (c == NULL) {
        for (uint32_t i = 0; i < VFS_FILE_CACHE_SLOTS; i++) {
            if (!vfs_file_caches[i].used) {
                c = &vfs_file_caches[i];
                c->used = true;
                c->sfd = sfd;
                c->data = NULL;
                c->len = 0;
                c->pos = 0;
                break;
            }
        }
    }

    if (c == NULL) {
        spinlock_release(&vfs_file_cache_lock);
        kmfree(data);
        return -1;
    }

    if (c->data != NULL)
        kmfree(c->data);
    c->data = data;
    c->len = done;
    c->pos = 0;
    spinlock_release(&vfs_file_cache_lock);
    return 0;
}

int64_t vfs_read(vfs_fd_t fd, uint64_t len, void *buff)
{
    vfs_node_desc_t *desc = vfs_fd_to_desc(fd, __func__);
    if (!desc || !desc->server)
        return 0;

    if (desc->svc == SVC_FS && desc->server_size >= VFS_FILE_CACHE_MIN
        && desc->server_fd >= 0) {
        spinlock_acquire(&vfs_file_cache_lock);
        vfs_file_cache_t *c = vfs_file_cache_find(desc->server_fd);

        if (c != NULL && c->pos < c->len) {
            uint64_t n = c->len - c->pos;

            if (n > len)
                n = len;
            spinlock_release(&vfs_file_cache_lock);
            memcpy(buff, c->data + c->pos, n);
            spinlock_acquire(&vfs_file_cache_lock);
            c->pos += n;
            spinlock_release(&vfs_file_cache_lock);
            return (int64_t) n;
        }
        spinlock_release(&vfs_file_cache_lock);

        if (c == NULL && desc->seek_pos == 0
            && vfs_file_cache_load(desc->server_fd, desc->server_size) == 0) {
            spinlock_acquire(&vfs_file_cache_lock);
            c = vfs_file_cache_find(desc->server_fd);
            if (c != NULL && c->pos < c->len) {
                uint64_t n = c->len - c->pos;

                if (n > len)
                    n = len;
                spinlock_release(&vfs_file_cache_lock);
                memcpy(buff, c->data + c->pos, n);
                spinlock_acquire(&vfs_file_cache_lock);
                c->pos += n;
                spinlock_release(&vfs_file_cache_lock);
                return (int64_t) n;
            }
            spinlock_release(&vfs_file_cache_lock);
        }
    }

    vfs_write_cache_flush(desc->server_fd);

    if (desc->svc == SVC_PIPE)
        return vfs_pipe_rw(desc->server_fd, PIPE_READ, len, buff);
    if (desc->svc == SVC_FAT) {
        /* The FAT server keeps its own offset. */
        return fat32_read_fd(desc->server_fd, len, buff);
    }
    if (desc->svc == SVC_EXT) {
        if (vfs_synth_is(desc->server_fd))
            return vfs_synth_read(desc->server_fd, len, buff);
        /* The ext2 server keeps its own offset. */
        return ext2_read_fd(desc->server_fd, len, buff);
    }
    if (desc->svc == SVC_TTY)
        return tty_server_read(buff, len);

    /* The server moves at most VFS_SERVER_IO_MAX per request; loop so a caller
     * asking for the whole file (e.g. the ELF loader) gets it. */
    uint64_t done = 0;

    while (done < len) {
        int64_t n = vfs_server_read(desc->server_fd, len - done,
                                    (uint8_t *) buff + done);

        if (n <= 0)
            break;
        done += (uint64_t) n;
    }
    return (int64_t) done;
}

int64_t vfs_get_parent_dir(const char *path, char *parent, char *currdir)
{
    if (path == NULL || parent == NULL) {
        return -1;
    }

    snprintf(parent, VFS_MAX_PATH_LEN, "%s", path);

    uint64_t n = strlen(parent);

    while (n > 1 && parent[n - 1] == '/')
        parent[--n] = '\0';

    if (n <= 1) {
        parent[0] = '\0';
        return -1;              /* the root has no parent */
    }

    /* k lands just after the last '/'. */
    uint64_t k = n;

    while (k > 0 && parent[k - 1] != '/')
        k--;

    if (currdir != NULL)
        snprintf(currdir, VFS_MAX_PATH_LEN, "%s", parent + k);

    if (k == 1) {
        parent[0] = '/';
        parent[1] = '\0';
    } else {
        parent[k - 1] = '\0';
    }

    return 0;
}

int64_t vfs_write(vfs_fd_t fd, uint64_t len, const void *buff)
{
    vfs_node_desc_t *desc = vfs_fd_to_desc(fd, __func__);
    if (!desc || !desc->server)
        return 0;
    if (desc->svc == SVC_FS)
        vfs_stat_cache_invalidate_all();

    if (desc->svc == SVC_PIPE)
        return vfs_pipe_rw(desc->server_fd, PIPE_WRITE, len, (void *) buff);
    if (desc->svc == SVC_TTY)
        return tty_server_write(buff, len);
    if (desc->svc == SVC_FAT)
        return fat32_write_fd(desc->server_fd, len, buff);
    if (desc->svc == SVC_EXT)
        return ext2_write_fd(desc->server_fd, len, buff);

    if (desc->svc == SVC_FS && desc->server_fd >= 0) {
        spinlock_acquire(&vfs_write_cache_lock);
        vfs_write_cache_t *c = vfs_write_cache_find(desc->server_fd);

        if (c == NULL) {
            for (uint32_t i = 0; i < VFS_WRITE_CACHE_SLOTS; i++) {
                if (!vfs_write_caches[i].used) {
                    c = &vfs_write_caches[i];
                    c->used = true;
                    c->sfd = desc->server_fd;
                    c->data = kmalloc(VFS_WRITE_CACHE_INIT);
                    c->cap = (c->data != NULL) ? VFS_WRITE_CACHE_INIT : 0;
                    c->len = 0;
                    c->pos = 0;
                    break;
                }
            }
        }

        if (c != NULL && c->data != NULL
            && len <= VFS_WRITE_CACHE_MAX - c->pos) {
            uint64_t need = c->pos + len;

            if (need > c->cap) {
                uint64_t ncap = c->cap ? c->cap : VFS_WRITE_CACHE_INIT;
                uint8_t *nd;

                while (ncap < need)
                    ncap *= 2;
                nd = kmalloc(ncap);
                if (nd != NULL) {
                    if (c->len > 0)
                        memcpy(nd, c->data, c->len);
                    kmfree(c->data);
                    c->data = nd;
                    c->cap = ncap;
                }
            }
            if (need <= c->cap) {
                memcpy(c->data + c->pos, buff, len);
                c->pos += len;
                if (c->pos > c->len)
                    c->len = c->pos;
                spinlock_release(&vfs_write_cache_lock);
                return (int64_t) len;
            }
        }
        spinlock_release(&vfs_write_cache_lock);
    }

    return vfs_server_write(desc->server_fd, len, buff);
}

int64_t vfs_truncate(vfs_fd_t fd, uint64_t newsize)
{
    vfs_node_desc_t *desc = vfs_fd_to_desc(fd, __func__);

    if (!desc || !desc->server)
        return -1;
    if (desc->svc == SVC_FS)
        vfs_stat_cache_invalidate_all();
    if (desc->svc == SVC_FAT)
        return fat32_trunc_fd(desc->server_fd, newsize);
    if (desc->svc == SVC_EXT)
        return ext2_trunc_fd(desc->server_fd, newsize);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_TRUNC;
    req.words[0] = (uint64_t) desc->server_fd;
    req.words[1] = newsize;

    if (!router_forward(SVC_FS, &req, &rep)
        || (int64_t) rep.words[0] < 0)
        return -1;
    return (int64_t) rep.words[1];
}

int64_t vfs_pipe_poll(int64_t sfd, int32_t * readable, int32_t * writable)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = PIPE_POLL;
    req.words[0] = (uint64_t) sfd;

    if (!router_forward(SVC_PIPE, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;

    if (readable != NULL)
        *readable = (int32_t) rep.words[1];
    if (writable != NULL)
        *writable = (int32_t) rep.words[2];
    return 0;
}

int64_t vfs_fifo_poll(int64_t sfd, int32_t * readable, int32_t * writable)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_POLL;
    req.words[0] = (uint64_t) sfd;

    if (!router_forward(SVC_FS, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;
    if (readable != NULL)
        *readable = (int32_t) rep.words[1];
    if (writable != NULL)
        *writable = (int32_t) rep.words[2];
    return 0;
}

int64_t vfs_fifo_poll_register(int64_t sfd, void *key, int32_t events)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_POLL_REG;
    req.words[0] = (uint64_t) sfd;
    req.words[1] = (uint64_t) key;
    req.words[2] = (uint32_t) events;

    if (!router_forward(SVC_FS, &req, &rep))
        return -1;
    return (int64_t) rep.words[0];
}

int64_t vfs_pipe_poll_register(int64_t sfd, void *key, int32_t events)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = PIPE_POLL_WAIT;
    req.words[0] = (uint64_t) sfd;
    req.words[1] = (uint64_t) key;
    req.words[2] = (uint32_t) events;

    if (!router_forward(SVC_PIPE, &req, &rep))
        return -1;
    return (int64_t) rep.words[0];
}

int64_t vfs_seek(vfs_fd_t fd, uint64_t pos, int64_t whence)
{    vfs_node_desc_t *desc = vfs_fd_to_desc(fd, __func__);
    if (!desc || !desc->server)
        return -1;

    if (desc->svc == SVC_PIPE)
        return -1;              /* pipes are not seekable */
    if (desc->svc == SVC_FAT)
        return fat32_seek_fd(desc->server_fd, pos, whence);
    if (desc->svc == SVC_EXT) {
        if (vfs_synth_is(desc->server_fd))
            return vfs_synth_seek(desc->server_fd, pos, whence);
        return ext2_seek_fd(desc->server_fd, pos, whence);
    }

    vfs_write_cache_flush(desc->server_fd);

    spinlock_acquire(&vfs_file_cache_lock);
    vfs_file_cache_t *c = vfs_file_cache_find(desc->server_fd);

    if (c != NULL) {
        int64_t base = (whence == 0) ? 0
            : (whence == 1) ? (int64_t) c->pos : (int64_t) c->len;
        int64_t target = base + (int64_t) pos;

        if (target < 0)
            target = 0;
        c->pos = (uint64_t) target;
        spinlock_release(&vfs_file_cache_lock);
        return target;
    }
    spinlock_release(&vfs_file_cache_lock);

    return vfs_server_seek(desc->server_fd, pos, whence);
}

/* Set the permission bits of an existing path. The ext2 mount updates its
 * inode; other runtime files live in the VFS server. */
int64_t vfs_chmod_path(const char *cwd, const char *path, uint32_t mode)
{
    vfs_stat_cache_invalidate_path(cwd, path);
    char relbuf[VFS_MAX_PATH_LEN];
    char absbuf[VFS_MAX_PATH_LEN];
    const char *rel;

    if (path[0] != '/') {
        uint64_t cl = strlen(cwd);
        uint64_t pl = strlen(path);

        if (cl + pl + 2 > sizeof(absbuf))
            return -1;
        memcpy(absbuf, cwd, cl);
        if (cl == 0 || absbuf[cl - 1] != '/')
            absbuf[cl++] = '/';
        memcpy(absbuf + cl, path, pl + 1);
        path = absbuf;
        cwd = "/";
    }

    rel = vfs_ext_rel(cwd, path, relbuf, sizeof(relbuf));
    if (rel != NULL)
        return ext2_chmod_path(rel, mode);

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_CHMOD;
    req.words[0] = mode;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_FS, &req, &rep) && (int64_t) rep.words[0] == 0)
        rc = 0;

    memobj_unref(mo);
    return rc;
}

int64_t vfs_chown_path(const char *cwd, const char *path, uint32_t uid,
                      uint32_t gid)
{
    vfs_stat_cache_invalidate_path(cwd, path);
    char relbuf[VFS_MAX_PATH_LEN];
    char absbuf[VFS_MAX_PATH_LEN];
    const char *rel;

    if (path[0] != '/') {
        uint64_t cl = strlen(cwd);
        uint64_t pl = strlen(path);

        if (cl + pl + 2 > sizeof(absbuf))
            return -1;
        memcpy(absbuf, cwd, cl);
        if (cl == 0 || absbuf[cl - 1] != '/')
            absbuf[cl++] = '/';
        memcpy(absbuf + cl, path, pl + 1);
        path = absbuf;
        cwd = "/";
    }

    rel = vfs_ext_rel(cwd, path, relbuf, sizeof(relbuf));
    if (rel != NULL)
        return ext2_chown_path(rel, uid, gid);

    handle_t mh;
    memobj_t *mo = memobj_alloc_handle(VFS_IO_BUF_SIZE, &mh);

    if (mo == NULL)
        return -1;

    memobj_pack_cwd_path(mo, cwd, path);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_CHOWN;
    req.words[0] = uid;
    req.words[1] = gid;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    int64_t rc = -1;
    if (router_forward(SVC_FS, &req, &rep) && (int64_t) rep.words[0] == 0)
        rc = 0;

    memobj_unref(mo);
    return rc;
}

vfs_fd_t vfs_open_server_svc(int64_t server_fd, const char *path,
                             vfs_openmode_t mode, uint64_t size, int32_t svc)
{
    (void) path;

    /* The process server owns the fd table; it allocates the fd. */
    int64_t fd = process_fd_open(svc, server_fd, size, (int64_t) mode);

    return (fd < 0) ? VFS_INVALID_FD : (vfs_fd_t) fd;
}

vfs_fd_t vfs_open_server(int64_t server_fd, const char *path,
                         vfs_openmode_t mode, uint64_t size)
{
    return vfs_open_server_svc(server_fd, path, mode, size, SVC_FS);
}

/* Cache executable images loaded from /data. Compilers and linkers are large
 * and invoked repeatedly; keeping the bytes in RAM avoids a USB read through
 * the ext2/block IPC chain on every exec. Entries are validated by inode,
 * size and mtime so writes to temporary files do not evict the toolchain. */
#define VFS_EXEC_CACHE_SLOTS 8
#define VFS_EXEC_CACHE_MIN   (256 * 1024)
#define VFS_EXEC_CACHE_PATH  256

typedef struct {
    bool used;
    char path[VFS_EXEC_CACHE_PATH];
    uint32_t ino;
    uint64_t size;
    int64_t mtime;
    int32_t refs;
    uint8_t *data;
} vfs_exec_cache_t;

static vfs_exec_cache_t vfs_exec_cache[VFS_EXEC_CACHE_SLOTS];
static spinlock_t vfs_exec_cache_lock;

static int64_t ext2_load_file_ref(const char *rel, uint8_t **out_buf,
                                  uint64_t *out_len, void **out_tok)
{
    uint64_t plen = strlen(rel);
    bool cacheable = plen < VFS_EXEC_CACHE_PATH;
    ext2_meta_t before;

    *out_tok = NULL;
    if (cacheable && ext2_stat_path(rel, &before) == 0) {
        spinlock_acquire(&vfs_exec_cache_lock);
        for (int i = 0; i < VFS_EXEC_CACHE_SLOTS; i++) {
            vfs_exec_cache_t *e = &vfs_exec_cache[i];

            if (e->used && e->ino == before.ino && e->size == before.size
                && e->mtime == before.mtime && e->size >= VFS_EXEC_CACHE_MIN
                && strcmp(e->path, rel) == 0) {
                e->refs++;
                *out_buf = e->data;
                *out_len = e->size;
                *out_tok = e;
                spinlock_release(&vfs_exec_cache_lock);
                return 0;
            }
        }
        spinlock_release(&vfs_exec_cache_lock);
    }

    uint64_t size = 0;
    bool is_dir = false;
    uint32_t mode = 0;
    int64_t fd = ext2_open_path(rel, &size, &is_dir, &mode);

    (void) is_dir;
    if (fd < 0)
        return -1;
    if ((mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0) {
        ext2_close_fd(fd);
        return -1;
    }

    uint8_t *buf = NULL;

    if (size > 0) {
        buf = (uint8_t *) kmalloc_pages(size, __func__, __LINE__);
        if (buf == NULL) {
            ext2_close_fd(fd);
            return -1;
        }
    }

    uint64_t done = 0;

    while (done < size) {
        int64_t n = ext2_read_fd(fd, size - done, buf + done);

        if (n <= 0)
            break;
        done += (uint64_t) n;
    }
    ext2_close_fd(fd);

    if (done != size) {
        if (buf != NULL)
            kmfree(buf);
        return -1;
    }

    if (cacheable && size >= VFS_EXEC_CACHE_MIN) {
        ext2_meta_t after;

        if (ext2_stat_path(rel, &after) == 0 && after.ino == before.ino
            && after.size == before.size && after.mtime == before.mtime) {
            spinlock_acquire(&vfs_exec_cache_lock);
            int slot = -1;
            int victim = -1;

            for (int i = 0; i < VFS_EXEC_CACHE_SLOTS; i++) {
                if (!vfs_exec_cache[i].used) {
                    slot = i;
                    break;
                }
                if (vfs_exec_cache[i].refs == 0
                    && (victim < 0
                        || vfs_exec_cache[i].size
                           > vfs_exec_cache[victim].size))
                    victim = i;
            }
            if (slot < 0)
                slot = victim;
            if (slot >= 0) {
                vfs_exec_cache_t *e = &vfs_exec_cache[slot];

                if (e->used && e->data != NULL)
                    kmfree(e->data);
                e->used = true;
                memcpy(e->path, rel, plen + 1);
                e->ino = after.ino;
                e->size = size;
                e->mtime = after.mtime;
                e->refs = 1;
                e->data = buf;
                *out_buf = buf;
                *out_len = size;
                *out_tok = e;
                spinlock_release(&vfs_exec_cache_lock);
                return 0;
            }
            spinlock_release(&vfs_exec_cache_lock);
        }
    }

    *out_buf = buf;
    *out_len = size;
    return 0;
}

void vfs_file_release(void *tok, uint8_t *buf)
{
    if (tok != NULL) {
        spinlock_acquire(&vfs_exec_cache_lock);
        ((vfs_exec_cache_t *) tok)->refs--;
        spinlock_release(&vfs_exec_cache_lock);
    } else if (buf != NULL) {
        kmfree_pages(buf, __func__, __LINE__);
    }
}

static int64_t vfs_load_via_server(const char *path, uint8_t **out_buf,
                                   uint64_t *out_len, void **out_tok)
{
    *out_tok = NULL;
    /* Pack an empty cwd before the path, so the VFS server resolves it as a
     * path and normalizes "." and "..". */
    handle_t ph;
    uint64_t plen = strlen(path) + 1;
    char *pbuf = kmalloc(plen + 1);

    if (pbuf == NULL)
        return -1;

    pbuf[0] = '\0';
    memcpy(pbuf + 1, path, plen);

    if (ipc_buf_from_kernel(pbuf, plen + 1, &ph) != 0) {
        kmfree(pbuf);
        return -1;
    }
    kmfree(pbuf);

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = VFS_OPENAT;
    req.words[0] = 2;           /* read */
    req.xfer[0] = ph;
    req.xfer_count = 1;

    if (!router_forward(SVC_FS, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;

    /* A path on the ext2 volume is loaded through SVC_EXT instead. */
    if ((int64_t) rep.words[0] == VFS_REDIRECT_EXT) {
        const char *rel = path;

        if (strncmp(rel, "/data", 5) == 0)
            rel += 5;
        if (rel[0] == '\0')
            rel = "/";
        return ext2_load_file_ref(rel, out_buf, out_len, out_tok);
    }

    int64_t sfd = (int64_t) rep.words[1];
    uint64_t size = rep.words[2];
    uint8_t *buf = NULL;
    vfs_stat_t st;

    if (vfs_stat_path("/", path, &st) == 0
        && (st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0) {
        vfs_server_close(SVC_FS, sfd);
        return -1;
    }

    if (size > 0) {
        buf = (uint8_t *) kmalloc_pages(size, __func__, __LINE__);
        if (buf == NULL) {
            vfs_server_close(SVC_FS, sfd);
            return -1;
        }
    }

    uint64_t done = 0;

    while (done < size) {
        int64_t n = vfs_server_read(sfd, size - done, buf + done);

        if (n <= 0)
            break;
        done += (uint64_t) n;
    }
    vfs_server_close(SVC_FS, sfd);

    if (done != size) {
        if (buf != NULL)
            kmfree(buf);
        return -1;
    }

    *out_buf = buf;
    *out_len = size;
    return 0;
}

void vfs_preload_file(const char *path)
{
    uint8_t *buf = NULL;
    uint64_t len = 0;
    void *tok = NULL;

    if (vfs_load_file_ref(path, &buf, &len, &tok) == 0 && buf != NULL)
        vfs_file_release(tok, buf);
}

int64_t vfs_load_file_ref(const char *path, uint8_t **out_buf,
                          uint64_t *out_len, void **out_tok)
{
    *out_buf = NULL;
    *out_len = 0;
    *out_tok = NULL;

    char abspath[VFS_MAX_PATH_LEN];
    const char *use = path;

    /* Resolve a relative exec path against the current working directory. */
    if (path[0] != '/') {
        process_t *t = sched_get_current_process();
        const char *cwd = (t != NULL && t->cwd != NULL) ? t->cwd : "/";
        uint64_t cl = strlen(cwd);
        bool slash = (cl == 0 || cwd[cl - 1] != '/');

        if (cl + (slash ? 1 : 0) + strlen(path) + 1 > sizeof(abspath)) {
            kloge("VFS: load path too long\n");
            return -1;
        }
        memcpy(abspath, cwd, cl);
        uint64_t off = cl;

        if (slash)
            abspath[off++] = '/';
        memcpy(abspath + off, path, strlen(path) + 1);
        use = abspath;
    }

    /* The boot initrd carries the system binaries; read it directly to keep
     * process startup fast. Paths outside the initrd go through the VFS
     * server after it registers. */
    if (initrd_load(use, out_buf, out_len) == 0)
        return 0;

    if (router_lookup(SVC_FS) != NULL)
        return vfs_load_via_server(use, out_buf, out_len, out_tok);

    return -1;
}

uint64_t vfs_tell(vfs_fd_t fd)
{
    vfs_node_desc_t *desc = vfs_fd_to_desc(fd, __func__);

    if (!desc) {
        kloge("VFS: cannot get fd for file %ld\n", fd);
        return 0;
    }
    return desc->server_size;
}

/* Drop any kernel cache for a server fd that a dup or close is about to
 * replace, so buffered writes reach the server first. */
void vfs_fd_cache_drop(int32_t svc, int64_t sfd)
{
    if (svc == SVC_FS) {
        vfs_write_cache_flush(sfd);
        vfs_file_cache_drop(sfd);
    }
}

int64_t vfs_close(vfs_fd_t fd)
{
    int32_t kind = 0, svc = 0;
    int64_t sfd = 0;

    /* The process server removes the fd and returns where it lived so the
     * owning server can drop its open file description. */
    if (process_fd_close((int32_t) fd, &kind, &svc, &sfd) != 0)
        return -1;

    if (svc == SVC_TTY)
        return 0;
    if (svc == SVC_FAT)
        return fat32_close_fd(sfd);
    if (svc == SVC_EXT) {
        if (vfs_synth_is(sfd))
            return 0;
        return ext2_close_fd(sfd);
    }
    if (svc == SVC_FS) {
        vfs_write_cache_flush(sfd);
        vfs_file_cache_drop(sfd);
    }

    return vfs_server_close(svc, sfd);
}
