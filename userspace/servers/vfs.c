/**-----------------------------------------------------------------------------

 @file    vfs.c
 @brief   Userspace VFS/name server over the boot initrd

 @details
 @verbatim

   The kernel forwards FS syscalls here through the service router. The server
   parses the ustar initrd it is handed in bootinfo and serves the paths it
   contains: access checks, open, read, directory listing, stat and unlink. It
   also keeps a small set of files created at runtime in RAM.

   Bulk data (a path in, or a read buffer, stat or dirent out) travels in a
   memory object the kernel moved to the server in xfer[1]; the server maps it,
   fills or reads it, and unmaps it.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include <bootinfo.h>
#include <protocol.h>
#include <string.h>
#include <sysfunc.h>
#include <time.h>

/* Where the server maps an incoming memory object (path or data). */
#define VFS_BUF_VADDR       0x20000000
#define VFS_MAP_VADDR       0x24000000
#define VFS_NAME_MAX        100
#define VFS_FD_INIT         16
#define VFS_MAX_ENTS        16384
#define VFS_MAX_DYN         256
#define VFS_DYN_CAP         (64 * 1024)
#define VFS_DYN_MAX         (16 * 1024 * 1024)

/* ustar header field offsets. */
#define USTAR_MODE_OFF      100
#define USTAR_SIZE_OFF      124
#define USTAR_MTIME_OFF     136
#define USTAR_TYPE_OFF      156
#define USTAR_MAGIC_OFF     257
#define USTAR_BLOCK         512

/* whence values, matching kernel/fs/vfs.h. */
#define VFS_SEEK_SET        0
#define VFS_SEEK_CUR        1
#define VFS_SEEK_END        2

/* resolve() returns this for the root directory. */
#define ROOT_INDEX          (-2)

/**
 * @brief A file or directory entry from the initrd
 */
typedef struct {
    char name[VFS_NAME_MAX + 1];
    uint64_t off;               /* data offset inside the initrd */
    uint64_t size;
    bool is_dir;
    bool deleted;               /* removed at runtime (initrd is read-only) */
    int64_t mtime;
    uint32_t mode;              /* permission bits from the ustar header */
    uint32_t uid;
    uint32_t gid;
} vfs_ent_t;

/**
 * @brief A file, directory or symlink created at runtime
 */
typedef struct vfs_dyn {
    bool used;
    bool is_dir;
    bool is_symlink;
    bool is_fifo;
    bool is_dev;
    int32_t dev_kind;           /* 1 /dev/zero, 2 /dev/null */
    char *name;
    char *target;               /* symlink target */
    char *data;
    uint64_t size;
    uint64_t cap;
    uint32_t mtime;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint8_t fifo_data[4096];
    uint64_t fifo_head;
    uint64_t fifo_tail;
    uint64_t fifo_count;
    uint32_t fifo_readers;
    uint32_t fifo_writers;
    bool fifo_had_writer;
    struct vfs_dyn *link;       /* hard-link canonical entry, NULL for self */
    uint32_t links;             /* names referring to this inode */
} vfs_dyn_t;

static vfs_ent_t ents[VFS_MAX_ENTS];
static int32_t ent_count;
static int64_t root_mtime;      /* newest initrd entry, used for the root */

#define ENT_HASH_SIZE 32768
static int32_t ent_hash[ENT_HASH_SIZE];

static uint32_t ent_hash_name(const char *name)
{
    uint32_t h = 2166136261u;

    while (*name != '\0') {
        h ^= (uint8_t) *name++;
        h *= 16777619u;
    }
    return h & (ENT_HASH_SIZE - 1);
}

static void ent_hash_insert(int32_t idx)
{
    uint32_t h = ent_hash_name(ents[idx].name);

    while (ent_hash[h] != 0)
        h = (h + 1) & (ENT_HASH_SIZE - 1);
    ent_hash[h] = idx + 1;
}

static int32_t ent_hash_find(const char *name)
{
    uint32_t h = ent_hash_name(name);

    while (ent_hash[h] != 0) {
        int32_t idx = ent_hash[h] - 1;

        if (strcmp(ents[idx].name, name) == 0)
            return idx;
        h = (h + 1) & (ENT_HASH_SIZE - 1);
    }
    return -1;
}

static vfs_dyn_t dyns[VFS_MAX_DYN];
static uint32_t vfs_fd_gen;

/** @brief A deferred FIFO read or write waiting for the other end. */
typedef struct {
    bool used;
    bool is_write;
    int32_t ent;
    int32_t fd;
    uint32_t gen;
    int32_t pid;
    int64_t reply;
    int64_t memh;
    uint64_t len;
} fifo_wait_t;

#define VFS_FIFO_WAITS 8
static fifo_wait_t fifo_waits[VFS_FIFO_WAITS];

/** @brief A deferred FIFO open waiting for the peer end. */
typedef struct {
    bool used;
    int32_t ent;
    int32_t fd;
    int64_t reply;
} fifo_open_t;

#define VFS_FIFO_OPENS 8
static fifo_open_t fifo_opens[VFS_FIFO_OPENS];
static bool defer_reply;

static struct {
    bool in_use;
    bool is_dir;
    int32_t ent;                    /* resolved index (static or dynamic) */
    uint64_t off;               /* read offset for files */
    uint64_t dir_idx;           /* readdir cursor for directories */
    char *dir;                  /* normalized directory path */
    uint32_t refs;              /* number of forks sharing this description */
    bool fifo_write;            /* FIFO descriptor refers to the write end */
    bool nonblock;              /* O_NONBLOCK */
    int64_t poll_key;           /* FIFO poll wake key */
    int32_t poll_events;
    uint32_t gen;               /* generation, changes on reuse */
    int32_t special;            /* 0 none, 1 /dev/zero, 2 /dev/null */
} *fds;

static int32_t fd_cap;

static bootinfo_t bi;

static uint64_t idx_size(int32_t i);

#define VFS_MAP_CACHE_SLOTS 16
#define VFS_MAP_MAX_FILE    (32 * 1024 * 1024)

typedef struct {
    bool used;
    int32_t ent;
    uint64_t size;
    int64_t memh;
    uint32_t age;
} vfs_map_cache_t;

static vfs_map_cache_t map_cache[VFS_MAP_CACHE_SLOTS];
static uint32_t map_cache_age;

static int64_t map_cache_get(int32_t ent, uint64_t *size_out)
{
    uint64_t size = idx_size(ent);

    if (size == 0 || size > VFS_MAP_MAX_FILE || ent < 0 || ent >= ent_count
        || ents[ent].deleted || ents[ent].off + size > bi.initrd_size)
        return -1;
    for (int32_t i = 0; i < VFS_MAP_CACHE_SLOTS; i++) {
        vfs_map_cache_t *c = &map_cache[i];

        if (c->used && c->ent == ent && c->size == size) {
            c->age = ++map_cache_age;
            *size_out = size;
            return c->memh;
        }
    }
    int64_t memh = sys_mem_alloc(size);

    if (memh < 0)
        return -1;
    if (sys_mem_map(memh, VFS_MAP_VADDR, 3) != 0) {
        sys_handle_close(memh);
        return -1;
    }
    memcpy((void *) (uintptr_t) VFS_MAP_VADDR,
           (const uint8_t *) (uintptr_t) bi.initrd_vaddr + ents[ent].off,
           (size_t) size);
    sys_mem_unmap(memh, VFS_MAP_VADDR);

    int32_t slot = -1;
    uint32_t oldest = 0xffffffffu;

    for (int32_t i = 0; i < VFS_MAP_CACHE_SLOTS; i++) {
        if (!map_cache[i].used) {
            slot = i;
            break;
        }
        if (map_cache[i].age < oldest) {
            oldest = map_cache[i].age;
            slot = i;
        }
    }
    if (map_cache[slot].used && map_cache[slot].memh > 0)
        sys_handle_close(map_cache[slot].memh);
    map_cache[slot].used = true;
    map_cache[slot].ent = ent;
    map_cache[slot].size = size;
    map_cache[slot].memh = memh;
    map_cache[slot].age = ++map_cache_age;
    *size_out = size;
    return memh;
}

static uint64_t oct2bin(const uint8_t *p, int32_t n)
{
    uint64_t v = 0;

    for (int32_t i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '7')
            break;
        v = v * 8 + (uint64_t) (p[i] - '0');
    }
    return v;
}

static bool has_slash(const char *s)
{
    while (*s != '\0') {
        if (*s == '/')
            return true;
        s++;
    }
    return false;
}

/* Return a copy of a path without its leading and trailing slashes ('' for the
 * root). The caller frees it. */
static char *norm_dir(const char *path)
{
    uint64_t n;
    char *out;

    while (*path == '/')
        path++;

    n = strlen(path);
    while (n > 0 && path[n - 1] == '/')
        n--;

    out = malloc(n + 1);
    if (out == NULL)
        return NULL;
    memcpy(out, path, n);
    out[n] = '\0';
    return out;
}

#define VFS_MOUNT_FAT "/fat"
#define VFS_MOUNT_EXT "/data"

/* Join cwd and path into a normalized absolute path. The caller frees it. */
static char *join_path(const char *cwd, const char *path)
{
    uint64_t cap = strlen(cwd) + 2 * strlen(path) + 2;
    char *out = malloc(cap);

    if (out == NULL)
        return NULL;

    if (path[0] == '/' || strlen(cwd) == 0)
        strcpy(out, "/");  // flawfinder: ignore
    else
        strcpy(out, cwd);  // flawfinder: ignore

    uint64_t i = 0;

    while (path[i] != '\0') {
        uint64_t j;
        uint64_t clen;
        char *comp;

        while (path[i] == '/')
            i++;
        if (path[i] == '\0')
            break;

        j = i;
        while (path[j] != '\0' && path[j] != '/')
            j++;

        clen = j - i;
        comp = malloc(clen + 1);
        if (comp == NULL) {
            free(out);
            return NULL;
        }
        memcpy(comp, &path[i], clen);
        comp[clen] = '\0';
        i = j;

        if (strcmp(comp, ".") == 0) {
            free(comp);
            continue;
        }

        if (strcmp(comp, "..") == 0) {
            uint64_t n = strlen(out);

            while (n > 1 && out[n - 1] == '/')
                n--;
            if (n > 1) {
                uint64_t k = n - 1;

                while (k > 0 && out[k] != '/')
                    k--;
                out[(k == 0) ? 1 : k] = '\0';
            }
            free(comp);
            continue;
        }

        uint64_t olen = strlen(out);

        if (olen > 0 && out[olen - 1] != '/')
            strcat(out, "/");  // flawfinder: ignore
        strcat(out, comp);  // flawfinder: ignore
        free(comp);
    }

    return out;
}

/* Return the mount-relative path when abs is /fat or below it, else NULL. The
 * caller frees it. */
static char *fat_rel(const char *abs)
{
    uint64_t ml = strlen(VFS_MOUNT_FAT);
    const char *rel;

    if (strcmp(abs, VFS_MOUNT_FAT) == 0)
        rel = "/";
    else if (strncmp(abs, VFS_MOUNT_FAT, ml) == 0 && abs[ml] == '/')
        rel = abs + ml;
    else
        return NULL;

    return strdup(rel);
}

/* Return the mount-relative path when abs is under VFS_MOUNT_EXT, else NULL. */
static char *ext_rel(const char *abs)
{
    uint64_t ml = strlen(VFS_MOUNT_EXT);
    const char *rel;

    if (strcmp(abs, VFS_MOUNT_EXT) == 0)
        rel = "/";
    else if (strncmp(abs, VFS_MOUNT_EXT, ml) == 0 && abs[ml] == '/')
        rel = abs + ml;
    else
        return NULL;

    return strdup(rel);
}

/* Resolve a mount prefix for abs. Returns the redirect tag and a fresh
 * mount-relative path in *rel_out, or 0 when abs is not on a mounted volume. */
static uint64_t mount_rel(const char *abs, char **rel_out)
{
    char *r;

    if (abs == NULL)
        return 0;

    r = fat_rel(abs);
    if (r != NULL) {
        *rel_out = r;
        return VFS_REDIRECT_FAT;
    }
    r = ext_rel(abs);
    if (r != NULL) {
        *rel_out = r;
        return VFS_REDIRECT_EXT;
    }
    return 0;
}

/* Split "cwd\0path\0" read from the request buffer. Allocates both strings;
 * the caller frees them. Returns false on out of memory. */
static bool split_cwd_path(const uint8_t *buf, uint64_t buflen,
                           char **cwd_out, char **path_out)
{
    uint64_t i = 0, j;
    char *cwd;

    while (i < buflen && buf[i] != '\0')
        i++;
    cwd = malloc(i + 1);
    if (cwd == NULL)
        return false;
    memcpy(cwd, buf, i);
    cwd[i] = '\0';
    *cwd_out = cwd;

    if (i >= buflen) {
        *path_out = strdup("");
        return *path_out != NULL;
    }
    i++;
    j = i;
    while (j < buflen && buf[j] != '\0')
        j++;
    *path_out = malloc(j - i + 1);
    if (*path_out == NULL) {
        free(cwd);
        return false;
    }
    memcpy(*path_out, buf + i, j - i);
    (*path_out)[j - i] = '\0';
    return true;
}

/* Write a redirect path at the start of the request buffer, bounded by the
 * path area. */
static void buf_write_path(uint8_t *buf, const char *path)
{
    uint64_t n = strlen(path);

    if (n >= VFS_IO_DATA_OFF)
        n = VFS_IO_DATA_OFF - 1;
    memcpy(buf, path, n);
    buf[n] = '\0';
}

/* Record one archive entry, stripping a trailing '/' from directories. */
static void add_ent(const uint8_t *hdr, uint64_t data_off, uint64_t size,
                    int64_t mtime)
{
    if (ent_count >= VFS_MAX_ENTS)
        return;

    uint8_t type = hdr[USTAR_TYPE_OFF];
    bool is_dir = (type == '5');
    bool is_file = (type == '0' || type == '\0');

    if (!is_dir && !is_file)
        return;

    vfs_ent_t *e = &ents[ent_count];
    int32_t i = 0;

    while (i < VFS_NAME_MAX && hdr[i] != '\0') {
        e->name[i] = (char) hdr[i];
        i++;
    }
    e->name[i] = '\0';

    if (is_dir && i > 0 && e->name[i - 1] == '/')
        e->name[i - 1] = '\0';

    e->off = data_off;
    e->size = size;
    e->is_dir = is_dir;
    e->deleted = false;
    e->mtime = mtime;
    e->mode = (uint32_t) oct2bin(hdr + USTAR_MODE_OFF, 7) & 0777u;
    ent_hash_insert(ent_count);
    ent_count++;
}

static void parse_initrd(void)
{
    const uint8_t *base = (const uint8_t *) bi.initrd_vaddr;
    const uint8_t *p = base;

    ent_count = 0;
    memset(ent_hash, 0, sizeof(ent_hash));

    if (base == NULL || bi.initrd_size == 0)
        return;

    while ((uint64_t) (p - base) + USTAR_BLOCK <= bi.initrd_size
           && memcmp(p + USTAR_MAGIC_OFF, "ustar", 5) == 0) {
        uint64_t size = oct2bin(p + USTAR_SIZE_OFF, 11);
        uint64_t data_off = (uint64_t) (p + USTAR_BLOCK - base);
        int64_t mtime = (int64_t) oct2bin(p + USTAR_MTIME_OFF, 11);

        add_ent(p, data_off, size, mtime);
        if (mtime > root_mtime)
            root_mtime = mtime;
        p += ((size + USTAR_BLOCK - 1) / USTAR_BLOCK + 1) * USTAR_BLOCK;
    }
}

static bool idx_is_dyn(int32_t i)
{
    return i >= ent_count;
}

static bool idx_is_dir(int32_t i)
{
    if (i == ROOT_INDEX)
        return true;
    if (idx_is_dyn(i))
        return dyns[i - ent_count].is_dir;
    return ents[i].is_dir;
}

static bool idx_is_symlink(int32_t i)
{
    return idx_is_dyn(i) && dyns[i - ent_count].is_symlink;
}

static bool idx_is_fifo(int32_t i)
{
    return idx_is_dyn(i) && dyns[i - ent_count].is_fifo;
}

static bool idx_is_dev(int32_t i)
{
    return idx_is_dyn(i) && dyns[i - ent_count].is_dev;
}

static vfs_dyn_t *dyn_file(vfs_dyn_t * d)
{
    while (d->link != NULL)
        d = d->link;
    return d;
}

static int32_t dyn_inode_index(int32_t i)
{
    if (!idx_is_dyn(i))
        return i;
    vfs_dyn_t *d = dyn_file(&dyns[i - ent_count]);

    return ent_count + (int32_t) (d - dyns);
}

static void dyn_unlink(vfs_dyn_t * d)
{
    if (d->link != NULL) {
        vfs_dyn_t *home = d->link;

        if (home->links > 0)
            home->links--;
        free(d->name);
        d->name = NULL;
        d->used = false;
        if (home->links == 0) {
            free(home->name);
            home->name = NULL;
            if (home->data != NULL)
                sys_munmap(home->data, home->cap);
            home->data = NULL;
            home->used = false;
        }
        return;
    }

    if (d->links > 1) {
        d->links--;
        free(d->name);
        d->name = NULL;
        return;
    }

    free(d->name);
    d->name = NULL;
    if (d->data != NULL)
        sys_munmap(d->data, d->cap);
    d->data = NULL;
    d->used = false;
}

static uint64_t idx_size(int32_t i)
{
    if (idx_is_dyn(i)) {
        vfs_dyn_t *d = &dyns[i - ent_count];

        d = dyn_file(d);
        if (d->is_symlink)
            return (d->target != NULL) ? strlen(d->target) : 0;
        if (d->is_fifo || d->is_dev)
            return 0;
        return d->size;
    }
    return ents[i].size;
}

static int64_t idx_mtime(int32_t i)
{
    if (i == ROOT_INDEX)
        return root_mtime;
    if (idx_is_dyn(i)) {
        vfs_dyn_t *d = dyn_file(&dyns[i - ent_count]);

        return d->mtime;
    }
    return ents[i].mtime;
}

static uint32_t idx_mode(int32_t i)
{
    if (i == ROOT_INDEX || idx_is_dir(i))
        return 0755;
    if (idx_is_symlink(i))
        return 0777;
    if (idx_is_dyn(i)) {
        uint32_t m = dyns[i - ent_count].mode;

        return m ? m : 0644;
    }
    return (ents[i].mode != 0) ? ents[i].mode : 0644;
}

static uint32_t idx_uid(int32_t i)
{
    if (idx_is_dyn(i))
        return dyns[i - ent_count].uid;
    if (i == ROOT_INDEX)
        return 0;
    return ents[i].uid;
}

static uint32_t idx_gid(int32_t i)
{
    if (idx_is_dyn(i))
        return dyns[i - ent_count].gid;
    if (i == ROOT_INDEX)
        return 0;
    return ents[i].gid;
}

static const char *idx_name(int32_t i)
{
    if (idx_is_dyn(i))
        return dyns[i - ent_count].name;
    return ents[i].name;
}

/* Resolve an absolute path to an index, ROOT_INDEX for the root, or -1. */
static int32_t resolve(const char *path)
{
    while (*path == '/')
        path++;

    if (*path == '\0')
        return ROOT_INDEX;

    int32_t si = ent_hash_find(path);

    if (si >= 0 && !ents[si].deleted)
        return si;

    for (int32_t i = 0; i < VFS_MAX_DYN; i++) {
        if (dyns[i].used && dyns[i].name != NULL
            && strcmp(dyns[i].name, path) == 0)
            return ent_count + i;
    }
    return -1;
}

/* Allocate a runtime entry named path (already normalized). Returns the index
 * or -1. */
static int32_t dyn_alloc(const char *path)
{
    for (int32_t i = 0; i < VFS_MAX_DYN; i++) {
        if (dyns[i].used)
            continue;

        memset(&dyns[i], 0, sizeof(dyns[i]));
        dyns[i].used = true;
        dyns[i].links = 1;
        dyns[i].name = strdup(path);
        if (dyns[i].name == NULL) {
            dyns[i].used = false;
            return -1;
        }

        struct timespec ts = { 0, 0 };

        clock_gettime(CLOCK_REALTIME, &ts);
        dyns[i].mtime = (uint32_t) ts.tv_sec;
        return ent_count + i;
    }
    return -1;
}

/* Create a runtime file (path already normalized). Returns the index or -1. */
static int32_t dyn_create(const char *path)
{
    int32_t idx = dyn_alloc(path);

    if (idx < 0)
        return -1;

    vfs_dyn_t *d = &dyns[idx - ent_count];

    d->data = (char *) sys_malloc(VFS_DYN_CAP);
    if (d->data == NULL) {
        free(d->name);
        d->used = false;
        return -1;
    }
    d->cap = VFS_DYN_CAP;
    d->mode = 0644;
    return idx;
}

static int32_t dyn_create_dir(const char *path)
{
    int32_t idx = dyn_alloc(path);

    if (idx >= 0)
        dyns[idx - ent_count].is_dir = true;
    return idx;
}

static void dyn_remove_path(const char *abs)
{
    char *norm = norm_dir(abs);

    if (norm == NULL)
        return;
    for (int32_t i = 0; i < VFS_MAX_DYN; i++) {
        if (!dyns[i].used || dyns[i].name == NULL
            || strcmp(dyns[i].name, norm) != 0)
            continue;
        dyn_unlink(&dyns[i]);
        break;
    }
    free(norm);
}

static int32_t dyn_create_fifo(const char *path)
{
    int32_t idx = dyn_alloc(path);

    if (idx >= 0)
        dyns[idx - ent_count].is_fifo = true;
    return idx;
}

static void fifo_wake_open_writers(int32_t ent)
{
    vfs_dyn_t *d = &dyns[ent - ent_count];

    if (d->fifo_readers == 0)
        return;

    for (int32_t i = 0; i < VFS_FIFO_OPENS; i++) {
        fifo_open_t *o = &fifo_opens[i];

        if (!o->used || o->ent != ent)
            continue;

        sys_ipc_msg_t rep;

        memset(&rep, 0, sizeof(rep));
        rep.tag = VFS_OPENAT;
        rep.words[0] = 0;
        rep.words[1] = (uint64_t) o->fd;
        if (o->reply != 0) {
            sys_ipc_send(o->reply, &rep);
            sys_handle_close(o->reply);
        }
        o->used = false;
    }
}

static void fifo_cancel_fd(int32_t fd, uint32_t gen)
{
    for (int32_t i = 0; i < VFS_FIFO_WAITS; i++) {
        fifo_wait_t *w = &fifo_waits[i];

        if (!w->used || w->is_write || w->fd != fd || w->gen != gen)
            continue;
        if (w->reply != 0) {
            sys_ipc_msg_t rep;

            memset(&rep, 0, sizeof(rep));
            rep.words[0] = (uint64_t) (int64_t) -9;     /* -EBADF */
            sys_ipc_send(w->reply, &rep);
            sys_handle_close(w->reply);
        }
        if (w->memh != 0)
            sys_handle_close(w->memh);
        w->used = false;
    }
}

static void fifo_wake(int32_t ent, bool eof);

static void fifo_fail_writers(int32_t ent, int64_t rc)
{
    for (int32_t i = 0; i < VFS_FIFO_WAITS; i++) {
        fifo_wait_t *w = &fifo_waits[i];

        if (!w->used || w->ent != ent || !w->is_write)
            continue;

        sys_ipc_msg_t rep;

        memset(&rep, 0, sizeof(rep));
        rep.words[0] = (uint64_t) rc;
        if (w->reply != 0) {
            sys_ipc_send(w->reply, &rep);
            sys_handle_close(w->reply);
        }
        if (w->memh != 0)
            sys_handle_close(w->memh);
        w->used = false;
    }
}

static void fifo_wake_writers(int32_t ent)
{
    vfs_dyn_t *d = &dyns[ent - ent_count];

    for (int32_t i = 0; i < VFS_FIFO_WAITS; i++) {
        fifo_wait_t *w = &fifo_waits[i];

        if (!w->used || w->ent != ent || !w->is_write)
            continue;
        if (w->fd < 1 || w->fd > fd_cap || !fds[w->fd - 1].in_use
            || fds[w->fd - 1].gen != w->gen) {
            if (w->reply != 0) {
                sys_ipc_msg_t bad;

                memset(&bad, 0, sizeof(bad));
                bad.words[0] = (uint64_t) (int64_t) -9;
                sys_ipc_send(w->reply, &bad);
                sys_handle_close(w->reply);
            }
            if (w->memh != 0)
                sys_handle_close(w->memh);
            w->used = false;
            continue;
        }
        if (d->fifo_readers == 0) {
            fifo_fail_writers(ent, -32);        /* -EPIPE */
            return;
        }

        uint64_t space = sizeof(d->fifo_data) - d->fifo_count;

        if (space == 0)
            break;

        uint64_t n = w->len;

        if (n > space)
            n = space;
        if (n > 0 && w->memh != 0
            && sys_mem_map(w->memh, VFS_BUF_VADDR, 1) == 0) {
            const uint8_t *src = (const uint8_t *) VFS_BUF_VADDR;

            for (uint64_t k = 0; k < n; k++) {
                d->fifo_data[d->fifo_tail] = src[k];
                d->fifo_tail = (d->fifo_tail + 1) % sizeof(d->fifo_data);
            }
            d->fifo_count += n;
            sys_mem_unmap(w->memh, VFS_BUF_VADDR);
        } else {
            n = 0;
        }

        sys_ipc_msg_t rep;

        memset(&rep, 0, sizeof(rep));
        rep.words[0] = 0;
        rep.words[1] = n;
        if (w->reply != 0) {
            sys_ipc_send(w->reply, &rep);
            sys_handle_close(w->reply);
        }
        if (w->memh != 0)
            sys_handle_close(w->memh);
        w->used = false;
        fifo_wake(ent, false);
    }
}

static void fifo_poll_wake(int32_t ent);

static void fifo_wake(int32_t ent, bool eof)
{
    vfs_dyn_t *d = &dyns[ent - ent_count];

    for (int32_t i = 0; i < VFS_FIFO_WAITS; i++) {
        fifo_wait_t *w = &fifo_waits[i];

        if (!w->used || w->ent != ent || w->is_write)
            continue;
        if (!eof && d->fifo_count == 0)
            break;

        uint64_t n = eof ? 0 : w->len;

        if (!eof && n > d->fifo_count)
            n = d->fifo_count;

        if (n > 0 && w->memh != 0
            && sys_mem_map(w->memh, VFS_BUF_VADDR, 3) == 0) {
            uint8_t *dst = (uint8_t *) VFS_BUF_VADDR;

            for (uint64_t k = 0; k < n; k++) {
                dst[k] = d->fifo_data[d->fifo_head];
                d->fifo_head = (d->fifo_head + 1) % sizeof(d->fifo_data);
            }
            d->fifo_count -= n;
            sys_mem_unmap(w->memh, VFS_BUF_VADDR);
        } else {
            n = 0;
        }
        sys_ipc_msg_t rep;

        memset(&rep, 0, sizeof(rep));
        rep.words[0] = 0;
        rep.words[1] = n;
        if (w->reply != 0) {
            sys_ipc_send(w->reply, &rep);
            sys_handle_close(w->reply);
        }
        if (w->memh != 0)
            sys_handle_close(w->memh);
        w->used = false;
    }
}

static int32_t dyn_create_dev(const char *path, int32_t kind)
{
    int32_t idx = dyn_alloc(path);

    if (idx < 0)
        return -1;
    vfs_dyn_t *d = &dyns[idx - ent_count];

    d->is_dev = true;
    d->dev_kind = kind;
    return idx;
}

static void fifo_poll_wake(int32_t ent)
{
    vfs_dyn_t *d = &dyns[ent - ent_count];

    for (int32_t i = 0; i < fd_cap; i++) {
        if (!fds[i].in_use || !fds[i].poll_key
            || !idx_is_fifo(fds[i].ent) || fds[i].ent != ent)
            continue;

        bool rd = d->fifo_count > 0
            || (d->fifo_writers == 0 && d->fifo_had_writer);
        bool wr = d->fifo_readers > 0
            && d->fifo_count < sizeof(d->fifo_data);

        if (((fds[i].poll_events & 1) && rd)
            || ((fds[i].poll_events & 4) && wr)) {
            sys_poll_wake((uint64_t) fds[i].poll_key);
            fds[i].poll_key = 0;
            fds[i].poll_events = 0;
        }
    }
}

static int32_t dyn_create_symlink(const char *path, const char *target)
{
    int32_t idx = dyn_alloc(path);

    if (idx < 0)
        return -1;

    vfs_dyn_t *d = &dyns[idx - ent_count];

    d->is_symlink = true;
    d->target = strdup(target);
    if (d->target == NULL) {
        free(d->name);
        d->used = false;
        return -1;
    }
    return idx;
}

/* Fill a stat for a resolved index. */
static void fill_stat(int32_t e, void *out)
{
    stat_t *st = (stat_t *) out;

    memset(st, 0, sizeof(*st));
    st->st_nlink = 1;
    st->st_mtim.tv_sec = idx_mtime(e);
    st->st_uid = idx_uid(e);
    st->st_gid = idx_gid(e);

    if (idx_is_dyn(e)) {
        vfs_dyn_t *d = dyn_file(&dyns[e - ent_count]);

        st->st_nlink = d->links;
    }

    if (idx_is_dir(e)) {
        st->st_mode = S_IFDIR | (idx_mode(e) & 0777);
        st->st_ino = (e == ROOT_INDEX) ? 1 : (uint64_t) e + 1;
        st->st_size = 4096;
    } else if (idx_is_dev(e)) {
        st->st_mode = S_IFCHR | 0666;
        st->st_ino = (uint64_t) dyn_inode_index(e) + 1;
        st->st_size = 0;
    } else if (idx_is_fifo(e)) {
        st->st_mode = 0x1000 | 0666;
        st->st_ino = (uint64_t) dyn_inode_index(e) + 1;
        st->st_size = 0;
    } else if (idx_is_symlink(e)) {
        st->st_mode = S_IFLNK | 0777;
        st->st_ino = (uint64_t) dyn_inode_index(e) + 1;
        st->st_size = (int64_t) idx_size(e);
    } else {
        st->st_mode = S_IFREG | (idx_mode(e) & 0777);
        st->st_ino = (uint64_t) dyn_inode_index(e) + 1;
        st->st_size = (int64_t) idx_size(e);
    }

    st->st_blksize = 512;
    st->st_blocks = (st->st_size + 511) / 512;
}

/* Is `name` a direct child of directory `dir`? */
static bool is_child(const char *name, const char *dir)
{
    uint64_t dl = strlen(dir);

    if (dl == 0)
        return !has_slash(name);
    if (strncmp(name, dir, dl) != 0 || name[dl] != '/')
        return false;
    return !has_slash(name + dl + 1);
}

static uint8_t *map_buf(int64_t memh)
{
    if (sys_mem_map(memh, VFS_BUF_VADDR, 3) != 0)
        return NULL;
    return (uint8_t *) VFS_BUF_VADDR;
}

static void fd_table_ensure(int32_t need)
{
    if (need <= fd_cap)
        return;

    int32_t cap = (fd_cap > 0) ? fd_cap : VFS_FD_INIT;

    while (cap < need)
        cap *= 2;

    void *nf = calloc((size_t) cap, sizeof(*fds));

    if (nf == NULL)
        return;
    if (fds != NULL) {
        memcpy(nf, fds, (size_t) fd_cap * sizeof(*fds));
        free(fds);
    }
    fds = nf;
    fd_cap = cap;
}

static int32_t fd_alloc(void)
{
    if (fd_cap == 0)
        fd_table_ensure(VFS_FD_INIT);

    for (int32_t i = 0; i < fd_cap; i++) {
        if (!fds[i].in_use) {
            memset(&fds[i], 0, sizeof(fds[i]));
            fds[i].in_use = true;
            fds[i].refs = 1;
            fds[i].gen = ++vfs_fd_gen;
            return i + 1;
        }
    }

    fd_table_ensure(fd_cap * 2);

    for (int32_t i = 0; i < fd_cap; i++) {
        if (!fds[i].in_use) {
            memset(&fds[i], 0, sizeof(fds[i]));
            fds[i].in_use = true;
            fds[i].refs = 1;
            fds[i].gen = ++vfs_fd_gen;
            return i + 1;
        }
    }
    return -1;
}

/* Read the next NUL-terminated string from buf at *pos. Advances *pos. The
 * caller frees the result. */
static char *buf_read_str(const uint8_t *buf, uint64_t buflen, uint64_t * pos)
{
    uint64_t start = *pos;
    uint64_t i = start;

    while (i < buflen && buf[i] != '\0')
        i++;

    char *out = malloc(i - start + 1);

    if (out == NULL)
        return NULL;
    memcpy(out, buf + start, i - start);
    out[i - start] = '\0';
    *pos = (i < buflen) ? i + 1 : i;
    return out;
}

/* --- runtime file persistence ------------------------------------------- */

#define VFS_STORE_PATH      "/.vfs-store"
#define VFS_STORE_ADDR      0x22000000
#define VFS_STORE_BUF       (64 * 1024)
#define VFS_STORE_MAX       (1024 * 1024)
#define VFS_STORE_MAGIC     0x3153465648ULL     /* "HVFS1" */
#define VFS_STORE_VERSION   3

typedef struct[[gnu::packed]] {
    uint64_t magic;
    uint32_t version;
    uint32_t count;
} store_hdr_t;

static bool store_ready;
static bool store_dirty;

static void store_mark_dirty(void)
{
    store_dirty = true;
}

static bool store_put_u32(uint8_t *p, uint64_t *off, uint64_t cap, uint32_t v)
{
    if (*off + 4 > cap)
        return false;
    p[(*off)++] = (uint8_t) v;
    p[(*off)++] = (uint8_t) (v >> 8);
    p[(*off)++] = (uint8_t) (v >> 16);
    p[(*off)++] = (uint8_t) (v >> 24);
    return true;
}

static uint32_t store_get_u32(const uint8_t *p)
{
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8)
        | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

/* Send one request to the ext2 server. The request buffer holds the path at
 * offset 0 or the data at EXT2_IO_DATA_OFF. Returns 0 on a successful reply. */
static int64_t store_ext_call(uint64_t tag, uint64_t w0, uint64_t w1,
                              const char *path, const void *data,
                              uint64_t len, sys_ipc_msg_t *out,
                              void *rdst, uint64_t rcap)
{
    if (bi.ext2_ep == 0)
        return -1;

    int64_t memh = sys_mem_alloc(VFS_STORE_BUF);
    if (memh < 0)
        return -1;

    if (sys_mem_map(memh, VFS_STORE_ADDR, PROT_READ | PROT_WRITE) != 0) {
        sys_handle_close(memh);
        return -1;
    }

    uint8_t *buf = (uint8_t *) (uint64_t) VFS_STORE_ADDR;

    if (path != NULL) {
        uint64_t n = strlen(path) + 1;

        if (n > EXT2_IO_DATA_OFF)
            n = EXT2_IO_DATA_OFF;
        memcpy(buf, path, n);
        buf[n - 1] = '\0';
    }
    if (data != NULL && len > 0) {
        if (len > VFS_STORE_BUF - EXT2_IO_DATA_OFF)
            len = VFS_STORE_BUF - EXT2_IO_DATA_OFF;
        memcpy(buf + EXT2_IO_DATA_OFF, data, len);
    }
    sys_mem_unmap(memh, VFS_STORE_ADDR);

    int64_t reply = sys_ep_create();
    if (reply < 0) {
        sys_handle_close(memh);
        return -1;
    }

    int64_t reply_send = sys_handle_dup(reply);
    int64_t memh_send = sys_handle_dup(memh);

    if (reply_send < 0 || memh_send < 0) {
        if (reply_send >= 0)
            sys_handle_close(reply_send);
        if (memh_send >= 0)
            sys_handle_close(memh_send);
        sys_handle_close(reply);
        sys_handle_close(memh);
        return -1;
    }

    sys_ipc_msg_t m;

    memset(&m, 0, sizeof(m));
    m.tag = tag;
    m.words[0] = w0;
    m.words[1] = w1;
    m.xfer[0] = reply_send;
    m.xfer[1] = memh_send;
    m.xfer_count = 2;

    int64_t rc = -1;

    if (sys_ipc_send((int64_t) bi.ext2_ep, &m) == 0
        && sys_ipc_recv_timeout(reply, out, 10000) == 0
        && (int64_t) out->words[0] >= 0) {
        rc = 0;
        if (rdst != NULL && out->words[1] > 0) {
            uint64_t n = out->words[1];

            if (n > rcap)
                n = rcap;
            if (sys_mem_map(memh, VFS_STORE_ADDR, PROT_READ) == 0) {
                memcpy(rdst, (void *) ((uint64_t) VFS_STORE_ADDR
                       + EXT2_IO_DATA_OFF), n);
                sys_mem_unmap(memh, VFS_STORE_ADDR);
            }
        }
    }

    sys_handle_close(reply);
    sys_handle_close(memh);
    return rc;
}

static int64_t store_ext_open(const char *path, uint64_t *size)
{
    sys_ipc_msg_t rep;

    memset(&rep, 0, sizeof(rep));
    if (store_ext_call(EXT2_OPEN, 0, 0, path, NULL, 0, &rep, NULL, 0) != 0) {
        int64_t err = (int64_t) rep.words[0];

        return err < 0 ? err : -1;
    }
    if (size != NULL)
        *size = rep.words[2];
    return (int64_t) rep.words[1];
}

static int64_t store_ext_create(const char *path, uint64_t *size)
{
    sys_ipc_msg_t rep;

    if (store_ext_call(EXT2_CREATE, 0, 0, path, NULL, 0, &rep, NULL, 0) != 0)
        return -1;
    if (size != NULL)
        *size = rep.words[2];
    return (int64_t) rep.words[1];
}

static int64_t store_ext_read(int64_t fd, uint64_t len, void *dst)
{
    sys_ipc_msg_t rep;

    if (len > VFS_STORE_BUF - EXT2_IO_DATA_OFF)
        len = VFS_STORE_BUF - EXT2_IO_DATA_OFF;
    if (store_ext_call(EXT2_READ, (uint64_t) fd, len, NULL, NULL, 0,
                       &rep, dst, len) != 0)
        return -1;

    uint64_t n = rep.words[1];

    if (n > len)
        n = len;
    return (int64_t) n;
}

static int64_t store_ext_write(int64_t fd, uint64_t len, const void *src)
{
    sys_ipc_msg_t rep;

    if (len > VFS_STORE_BUF - EXT2_IO_DATA_OFF)
        len = VFS_STORE_BUF - EXT2_IO_DATA_OFF;
    if (store_ext_call(EXT2_WRITE, (uint64_t) fd, len, NULL, src, len,
                       &rep, NULL, 0) != 0)
        return -1;
    return (int64_t) rep.words[1];
}

static int64_t store_ext_trunc(int64_t fd, uint64_t size)
{
    sys_ipc_msg_t rep;

    if (store_ext_call(EXT2_TRUNC, (uint64_t) fd, size, NULL, NULL, 0,
                       &rep, NULL, 0) != 0)
        return -1;
    return (int64_t) rep.words[1];
}

static void store_ext_close(int64_t fd)
{
    sys_ipc_msg_t rep;

    store_ext_call(EXT2_CLOSE, (uint64_t) fd, 0, NULL, NULL, 0, &rep, NULL, 0);
}

static void store_load(void)
{
    uint64_t size = 0;
    int64_t fd = -1;

    for (int32_t i = 0; i < 20 && fd < 0; i++) {
        fd = store_ext_open(VFS_STORE_PATH, &size);
        if (fd == -2)
            break;              /* absent store: nothing to load */
        if (fd < 0) {
            struct timespec ts = { 0, 50000000L };

            nanosleep(&ts, NULL);
        }
    }
    if (fd < 0)
        return;
    if (size == 0 || size > VFS_STORE_MAX) {
        store_ext_close(fd);
        return;
    }

    uint8_t *buf = malloc((uint64_t) size);
    uint64_t done = 0;

    if (buf == NULL) {
        store_ext_close(fd);
        return;
    }
    while (done < size) {
        int64_t n = store_ext_read(fd, size - done, buf + done);

        if (n <= 0)
            break;
        done += (uint64_t) n;
    }
    store_ext_close(fd);

    if (done != size) {
        free(buf);
        return;
    }

    store_hdr_t *h = (store_hdr_t *) buf;

    if (h->magic != VFS_STORE_MAGIC || h->version < 2
        || h->version > VFS_STORE_VERSION) {
        free(buf);
        return;
    }

    uint64_t off = sizeof(*h);

    for (uint32_t i = 0; i < h->count && i < VFS_MAX_DYN; i++) {
        if (off + 16 > size)
            break;
        uint8_t type = buf[off++];
        uint8_t nlen = buf[off++];
        off += 2;
        uint32_t dlen = store_get_u32(buf + off);
        off += 4;
        uint32_t mtime = store_get_u32(buf + off);
        off += 4;
        uint32_t mode = store_get_u32(buf + off);
        off += 4;
        uint32_t uid = 0;
        uint32_t gid = 0;
        if (h->version >= 3) {
            uid = store_get_u32(buf + off);
            off += 4;
            gid = store_get_u32(buf + off);
            off += 4;
        }
        if (off + nlen > size || off + nlen + dlen > size)
            break;

        char name[VFS_NAME_MAX + 1];
        uint64_t nl = (nlen < VFS_NAME_MAX) ? nlen : VFS_NAME_MAX;

        memcpy(name, buf + off, nl);
        name[nl] = '\0';
        off += nlen;

        const uint8_t *data = buf + off;

        off += dlen;

        int32_t idx = -1;

        if (strcmp(name, "tmp") == 0 || strncmp(name, "tmp/", 4) == 0
            || strcmp(name, "dev") == 0
            || strncmp(name, "dev/", 4) == 0) {
            /* /tmp and /dev are volatile. */
        } else if (type == 1)
            idx = dyn_create_dir(name);
        else if (type == 2) {
            char *target = malloc(dlen + 1);

            if (target != NULL) {
                memcpy(target, data, dlen);
                target[dlen] = '\0';
                idx = dyn_create_symlink(name, target);
                free(target);
            }
        } else if (type == 3) {
            char *target = malloc(dlen + 1);

            if (target != NULL) {
                memcpy(target, data, dlen);
                target[dlen] = '\0';
                int32_t home = resolve(target);

                if (home >= 0 && idx_is_dyn(home)) {
                    idx = dyn_alloc(name);
                    if (idx >= 0) {
                        vfs_dyn_t *alias = &dyns[idx - ent_count];
                        vfs_dyn_t *canon =
                            dyn_file(&dyns[home - ent_count]);

                        alias->link = canon;
                        canon->links++;
                    }
                }
                free(target);
            }
        } else if (type == 0) {
            idx = dyn_create(name);
            if (idx >= 0) {
                vfs_dyn_t *d = &dyns[idx - ent_count];

                if (dlen > d->cap) {
                    uint8_t *nb = sys_malloc((int32_t) dlen);

                    if (nb != NULL) {
                        if (d->data != NULL)
                            sys_munmap(d->data, d->cap);
                        d->data = nb;
                        d->cap = dlen;
                    }
                }
                uint64_t n = (dlen < d->cap) ? dlen : d->cap;

                memcpy(d->data, data, n);
                d->size = n;
            }
        }
        if (idx >= 0) {
            dyns[idx - ent_count].mtime = mtime;
            if (mode != 0)
                dyns[idx - ent_count].mode = mode;
            if (h->version >= 3) {
                dyns[idx - ent_count].uid = uid;
                dyns[idx - ent_count].gid = gid;
            }
        }
    }
    free(buf);
}

static bool store_entry(int32_t i, uint8_t *type, const char **payload,
                        uint64_t *dlen)
{
    vfs_dyn_t *d = &dyns[i];

    if (!d->used || d->name == NULL)
        return false;
    if (d->is_fifo
        || strcmp(d->name, "tmp") == 0
        || strncmp(d->name, "tmp/", 4) == 0
        || strcmp(d->name, "dev") == 0
        || strncmp(d->name, "dev/", 4) == 0)
        return false;

    vfs_dyn_t *home = dyn_file(d);

    if (d->link != NULL) {
        if (home->name == NULL || strncmp(home->name, "/tmp/", 5) == 0)
            return false;
        *type = 3;
        *payload = home->name;
        *dlen = strlen(home->name);
        return true;
    }

    uint8_t t = d->is_dir ? 1 : (d->is_symlink ? 2 : 0);

    *type = t;
    if (t == 2) {
        *payload = d->target;
        *dlen = (d->target != NULL) ? strlen(d->target) : 0;
    } else if (t == 0) {
        *payload = (const char *) d->data;
        *dlen = d->size;
    } else {
        *payload = NULL;
        *dlen = 0;
    }
    return true;
}

/* Incremental store save. The VFS is the only server answering its clients,
 * so a whole-store save would block them past the 1 s router timeout. Advance
 * one bounded unit per idle iteration and return to the main loop between. */
enum {
    STORE_JOB_CREATE,
    STORE_JOB_TRUNC,
    STORE_JOB_HEADER,
    STORE_JOB_ENTRIES
};

/** @brief State of the incremental VFS store save. */
typedef struct {
    bool active;
    int32_t phase;
    int64_t fd;
    int32_t idx;
    uint32_t count;
    uint64_t data_off;
    bool hdr_done;
} store_job_t;

static store_job_t store_job;

static void store_save_start(void)
{
    if (!store_ready || bi.ext2_ep == 0) {
        store_dirty = false;
        return;
    }
    store_dirty = false;

    uint32_t count = 0;

    for (int32_t i = 0; i < VFS_MAX_DYN; i++) {
        uint8_t type;
        const char *payload;
        uint64_t dlen;

        if (store_entry(i, &type, &payload, &dlen))
            count++;
    }

    store_job.active = true;
    store_job.phase = STORE_JOB_CREATE;
    store_job.fd = -1;
    store_job.idx = 0;
    store_job.count = count;
    store_job.data_off = 0;
    store_job.hdr_done = false;
}

static void store_save_step(void)
{
    if (!store_job.active)
        return;

    if (store_job.phase == STORE_JOB_CREATE) {
        store_job.fd = store_ext_create(VFS_STORE_PATH, NULL);
        if (store_job.fd < 0) {
            store_job.active = false;
            return;
        }
        store_job.phase = STORE_JOB_TRUNC;
        return;
    }

    if (store_job.phase == STORE_JOB_TRUNC) {
        store_ext_trunc(store_job.fd, 0);
        store_job.phase = STORE_JOB_HEADER;
        return;
    }

    if (store_job.phase == STORE_JOB_HEADER) {
        store_hdr_t h;

        h.magic = VFS_STORE_MAGIC;
        h.version = VFS_STORE_VERSION;
        h.count = store_job.count;
        if (store_ext_write(store_job.fd, sizeof(h), &h) != (int64_t) sizeof(h)) {
            store_ext_close(store_job.fd);
            store_job.active = false;
            return;
        }
        store_job.phase = STORE_JOB_ENTRIES;
        return;
    }

    for (;;) {
        if (store_job.idx >= VFS_MAX_DYN) {
            store_ext_close(store_job.fd);
            store_job.active = false;
            return;
        }

        int32_t i = store_job.idx;
        uint8_t type;
        const char *payload;
        uint64_t dlen;

        if (!store_entry(i, &type, &payload, &dlen)) {
            store_job.idx++;
            store_job.hdr_done = false;
            store_job.data_off = 0;
            continue;
        }

        if (!store_job.hdr_done) {
            uint64_t nlen = strlen(dyns[i].name);

            if (nlen > VFS_NAME_MAX)
                nlen = VFS_NAME_MAX;

            uint8_t hdr[24 + VFS_NAME_MAX + 1];
            uint64_t off = 0;

            hdr[off++] = type;
            hdr[off++] = (uint8_t) nlen;
            hdr[off++] = 0;
            hdr[off++] = 0;
            store_put_u32(hdr, &off, sizeof(hdr), (uint32_t) dlen);
            store_put_u32(hdr, &off, sizeof(hdr), dyns[i].mtime);
            store_put_u32(hdr, &off, sizeof(hdr), dyns[i].mode);
            store_put_u32(hdr, &off, sizeof(hdr), dyns[i].uid);
            store_put_u32(hdr, &off, sizeof(hdr), dyns[i].gid);
            memcpy(hdr + off, dyns[i].name, nlen);
            off += nlen;

            if (store_ext_write(store_job.fd, off, hdr) != (int64_t) off) {
                store_ext_close(store_job.fd);
                store_job.active = false;
                return;
            }
            store_job.hdr_done = true;
            store_job.data_off = 0;
            if (payload != NULL && dlen != 0)
                return;         /* one header per idle iteration */
            store_job.idx++;
            store_job.hdr_done = false;
            continue;
        }

        if (store_job.data_off >= dlen) {
            store_job.idx++;
            store_job.hdr_done = false;
            store_job.data_off = 0;
            continue;
        }

        uint64_t n = dlen - store_job.data_off;

        if (n > VFS_STORE_BUF - EXT2_IO_DATA_OFF)
            n = VFS_STORE_BUF - EXT2_IO_DATA_OFF;
        int64_t w =
            store_ext_write(store_job.fd, n, payload + store_job.data_off);

        if (w <= 0) {
            store_ext_close(store_job.fd);
            store_job.active = false;
            return;
        }
        store_job.data_off += (uint64_t) w;
        return;                 /* one data chunk per idle iteration */
    }
}

static void handle(sys_ipc_msg_t * m, sys_ipc_msg_t * rep)
{

    if (m->tag == VFS_FD_PATH) {
        int32_t fd = (int32_t) m->words[0];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use
            || !fds[fd - 1].is_dir || fds[fd - 1].dir == NULL || memh == 0) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }

        if (sys_mem_map(memh, VFS_BUF_VADDR, 3) != 0) {
            sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        uint64_t n = (uint64_t) strlen(fds[fd - 1].dir) + 1;

        if (n > VFS_IO_BUF_SIZE) {
            sys_mem_unmap(memh, VFS_BUF_VADDR);
            sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -7;
            return;
        }
        memcpy((void *) VFS_BUF_VADDR, fds[fd - 1].dir, n);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        rep->words[0] = 0;
        rep->words[1] = n;
        return;
    }

    if (m->tag == VFS_PING) {
        rep->words[0] = VFS_PONG;
        return;
    }

    if (m->tag == VFS_FACCESSAT) {
        char *cwd = NULL, *path = NULL, *abs = NULL, *rel = NULL;
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;    /* -EIO */
            return;
        }

        if (split_cwd_path(buf, VFS_IO_DATA_OFF, &cwd, &path)) {
            abs = join_path(cwd, path);
            uint64_t redir = mount_rel(abs, &rel);

            if (redir != 0) {
                buf_write_path(buf, rel);
                rep->words[0] = redir;
            } else if (abs != NULL) {
                rep->words[0] =
                    (resolve(abs) != -1) ? 0 : (uint64_t) (int64_t) -2;
            } else {
                rep->words[0] = (uint64_t) (int64_t) -12;   /* -ENOMEM */
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;       /* -ENOMEM */
        }

        free(cwd);
        free(path);
        free(abs);
        free(rel);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_FSTATAT) {
        char *cwd = NULL, *path = NULL, *abs = NULL, *rel = NULL;
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;    /* -EIO */
            return;
        }

        if (split_cwd_path(buf, VFS_IO_DATA_OFF, &cwd, &path)) {
            abs = join_path(cwd, path);
            uint64_t redir = mount_rel(abs, &rel);

            if (redir != 0) {
                buf_write_path(buf, rel);
                rep->words[0] = redir;
            } else if (abs == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;   /* -ENOMEM */
            } else {
                int32_t e = resolve(abs);

                if (e == -1) {
                    rep->words[0] = (uint64_t) (int64_t) -2;    /* -ENOENT */
                } else {
                    fill_stat(e, buf + VFS_IO_DATA_OFF);
                    rep->words[0] = 0;
                }
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;       /* -ENOMEM */
        }

        free(cwd);
        free(path);
        free(abs);
        free(rel);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_FSTAT) {
        int32_t fd = (int32_t) m->words[0];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;

        if (buf == NULL || fd <= 0 || fd > fd_cap
            || !fds[fd - 1].in_use) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }

        fill_stat(fds[fd - 1].ent, buf + VFS_IO_DATA_OFF);
        rep->words[0] = 0;

        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_OPENAT) {
        char *cwd = NULL, *path = NULL, *abs = NULL, *rel = NULL;
        uint64_t flags = m->words[0];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        int32_t e;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;    /* -EIO */
            return;
        }

        if (!split_cwd_path(buf, VFS_IO_DATA_OFF, &cwd, &path)) {
            rep->words[0] = (uint64_t) (int64_t) -12;   /* -ENOMEM */
            goto openat_out;
        }

        abs = join_path(cwd, path);
        if (abs == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -12;
            goto openat_out;
        }

        if ((m->words[2] & 1) != 0) {
            e = resolve(abs);
            if (e == -1) {
                char *norm = norm_dir(abs);

                e = (norm != NULL) ? dyn_create_fifo(norm) : -1;
                free(norm);
            }
            if (e == -1) {
                rep->words[0] = (uint64_t) (int64_t) -28;
                goto openat_out;
            }
            goto open_fd;
        }

        if (strcmp(abs, "/dev/zero") == 0 || strcmp(abs, "/dev/null") == 0) {
            int32_t sfd = fd_alloc();

            if (sfd < 0) {
                rep->words[0] = (uint64_t) (int64_t) -24;   /* -EMFILE */
                goto openat_out;
            }
            fds[sfd - 1].special =
                (strcmp(abs, "/dev/zero") == 0) ? 1 : 2;
            rep->words[0] = 0;
            rep->words[1] = (uint64_t) sfd;
            rep->words[2] = 0;
            rep->words[3] = 0;
            goto openat_out;
        }

        uint64_t redir = mount_rel(abs, &rel);

        if (redir != 0) {
            buf_write_path(buf, rel);
            rep->words[0] = redir;
            goto openat_out;
        }

        e = resolve(abs);

        if (e == -1 && (flags & O_CREAT)) {
            char *norm = norm_dir(abs);

            if (norm != NULL && norm[0] != '\0') {
                e = dyn_create(norm);
            }
            free(norm);
        }

        if (e == -1) {
            rep->words[0] = (uint64_t) (int64_t) -2;    /* -ENOENT */
            goto openat_out;
        }

        if ((flags & O_TRUNC) && idx_is_dyn(e) && !idx_is_dir(e)
            && !idx_is_fifo(e) && !idx_is_symlink(e)) {
            vfs_dyn_t *d = dyn_file(&dyns[e - ent_count]);

            d->size = 0;
        }

      open_fd:
        ;
        if ((flags & O_DIRECTORY) && !idx_is_dir(e)) {
            rep->words[0] = (uint64_t) (int64_t) -20;   /* -ENOTDIR */
            goto openat_out;
        }
        int32_t fd = fd_alloc();
        if (fd < 0) {
            rep->words[0] = (uint64_t) (int64_t) -24;   /* -EMFILE */
            goto openat_out;
        }

        if (idx_is_dir(e)) {
            fds[fd - 1].is_dir = true;
            fds[fd - 1].dir = norm_dir(abs);
        } else {
            fds[fd - 1].ent = e;
            if (idx_is_fifo(e)) {
                vfs_dyn_t *d = &dyns[e - ent_count];
                uint32_t acc = (uint32_t) flags & 3;

                fds[fd - 1].fifo_write = (acc == 1);
                fds[fd - 1].nonblock = (flags & O_NONBLOCK) != 0;
                if (acc == 1 && d->fifo_readers == 0
                    && fds[fd - 1].nonblock) {
                    fds[fd - 1].in_use = false;
                    rep->words[0] = (uint64_t) (int64_t) -6;    /* -ENXIO */
                    goto openat_out;
                }
                if (acc != 1)
                    d->fifo_readers++;
                if (acc != 0) {
                    d->fifo_writers++;
                    d->fifo_had_writer = true;
                }
                fifo_poll_wake(e);
                if (acc == 1 && d->fifo_readers == 0) {
                    int32_t slot = -1;

                    for (int32_t i = 0; i < VFS_FIFO_OPENS; i++)
                        if (!fifo_opens[i].used) {
                            slot = i;
                            break;
                        }
                    if (slot < 0) {
                        rep->words[0] = (uint64_t) (int64_t) -11;
                        goto openat_out;
                    }
                    fifo_opens[slot].used = true;
                    fifo_opens[slot].ent = e;
                    fifo_opens[slot].fd = fd;
                    fifo_opens[slot].reply = (int64_t) m->xfer[0];
                    defer_reply = true;
                    goto openat_out;
                }
                if (acc != 1)
                    fifo_wake_open_writers(e);
            }
        }

        rep->words[0] = 0;
        rep->words[1] = (uint64_t) fd;
        rep->words[2] = idx_is_dir(e) ? 0 : idx_size(e);

      openat_out:
        free(cwd);
        free(path);
        free(abs);
        free(rel);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_MAP_FILE) {
        int32_t fd = (int32_t) m->words[0];
        uint64_t size = 0;
        int64_t memh;
        int64_t dup;

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use
            || fds[fd - 1].is_dir || fds[fd - 1].special) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (idx_is_dyn(fds[fd - 1].ent)) {
            rep->words[0] = (uint64_t) (int64_t) -95;
            return;
        }
        memh = map_cache_get(fds[fd - 1].ent, &size);
        if (memh < 0) {
            rep->words[0] = (uint64_t) (int64_t) -12;
            return;
        }
        dup = sys_handle_dup(memh);
        if (dup < 0) {
            rep->words[0] = (uint64_t) (int64_t) -12;
            return;
        }
        rep->words[0] = 0;
        rep->words[1] = size;
        rep->xfer[0] = (uint64_t) dup;
        rep->xfer_count = 1;
        return;
    }

    if (m->tag == VFS_READ) {
        int32_t fd = (int32_t) m->words[0];
        uint64_t len = m->words[1];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use
            || fds[fd - 1].is_dir) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
        } else if (fds[fd - 1].special == 1) {
            uint64_t n = len;

            if (n > VFS_IO_BUF_SIZE)
                n = VFS_IO_BUF_SIZE;
            if (n > 0 && memh != 0
                && sys_mem_map(memh, VFS_BUF_VADDR, 3) == 0) {
                memset((void *) VFS_BUF_VADDR, 0, n);
                sys_mem_unmap(memh, VFS_BUF_VADDR);
                rep->words[0] = 0;
                rep->words[1] = n;
            } else {
                rep->words[0] = (uint64_t) (int64_t) -5;
            }
        } else if (fds[fd - 1].special == 2) {
            rep->words[0] = 0;
            rep->words[1] = 0;
        } else if (idx_is_fifo(fds[fd - 1].ent)) {
            vfs_dyn_t *d = &dyns[fds[fd - 1].ent - ent_count];
            uint64_t n = len;

            if (n > d->fifo_count)
                n = d->fifo_count;
            if (n > 0 && memh != 0
                && sys_mem_map(memh, VFS_BUF_VADDR, 3) == 0) {
                uint8_t *dst = (uint8_t *) VFS_BUF_VADDR;

                for (uint64_t i = 0; i < n; i++) {
                    dst[i] = d->fifo_data[d->fifo_head];
                    d->fifo_head = (d->fifo_head + 1)
                        % sizeof(d->fifo_data);
                }
                d->fifo_count -= n;
                sys_mem_unmap(memh, VFS_BUF_VADDR);
                rep->words[0] = 0;
                rep->words[1] = n;
            } else if (len == 0 || (d->fifo_writers == 0
                                    && d->fifo_had_writer)) {
                rep->words[0] = 0;
                rep->words[1] = 0;
            } else if (fds[fd - 1].nonblock) {
                rep->words[0] = (uint64_t) (int64_t) -11;   /* -EAGAIN */
                rep->words[1] = 0;
            } else {
                int32_t slot = -1;

                for (int32_t i = 0; i < VFS_FIFO_WAITS; i++)
                    if (!fifo_waits[i].used) {
                        slot = i;
                        break;
                    }
                if (slot < 0) {
                    rep->words[0] = (uint64_t) (int64_t) -11;   /* -EAGAIN */
                } else {
                    fifo_wait_t *w = &fifo_waits[slot];

                    w->used = true;
                    w->is_write = false;
                    w->ent = fds[fd - 1].ent;
                    w->fd = fd;
                    w->gen = fds[fd - 1].gen;
                    w->pid = (int32_t) m->words[2];
                    w->reply = (int64_t) m->xfer[0];
                    w->memh = memh;
                    w->len = len;
                    defer_reply = true;
                    return;
                }
            }
        } else {
            int32_t e = fds[fd - 1].ent;
            uint64_t off = fds[fd - 1].off;
            uint64_t fsize = idx_size(e);
            uint64_t n = (off < fsize) ? fsize - off : 0;

            if (n > len)
                n = len;
            if (n > VFS_READ_CHUNK)
                n = VFS_READ_CHUNK;

            const uint8_t *src;

            if (idx_is_dyn(e)) {
                vfs_dyn_t *d = dyn_file(&dyns[e - ent_count]);

                if (d->data == NULL || off >= d->size)
                    n = 0;
                else if (n > d->size - off)
                    n = d->size - off;
                src = (const uint8_t *) d->data + off;
            } else {
                if ((uint64_t) ents[e].off + off > bi.initrd_size)
                    n = 0;
                else if (n > bi.initrd_size - (uint64_t) ents[e].off - off)
                    n = bi.initrd_size - (uint64_t) ents[e].off - off;
                src = (const uint8_t *) bi.initrd_vaddr + ents[e].off + off;
            }

            if (n > 0 && memh != 0
                && sys_mem_map(memh, VFS_BUF_VADDR, 3) == 0) {
                uint8_t *buf = (uint8_t *) VFS_BUF_VADDR;

                memcpy(buf, src, n);
                sys_mem_unmap(memh, VFS_BUF_VADDR);
            } else {
                n = 0;
            }

            fds[fd - 1].off += n;
            rep->words[0] = 0;
            rep->words[1] = n;
        }

        if (memh != 0)
            sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_TRUNC) {
        int32_t fd = (int32_t) m->words[0];
        uint64_t size = m->words[1];

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }
        if (fds[fd - 1].is_dir) {
            rep->words[0] = (uint64_t) (int64_t) -21;   /* -EISDIR */
            return;
        }

        int32_t e = fds[fd - 1].ent;

        if (idx_is_fifo(e)) {
            rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            return;
        }
        if (!idx_is_dyn(e)) {
            rep->words[0] = (uint64_t) (int64_t) -30;   /* -EROFS */
            return;
        }

        vfs_dyn_t *d = dyn_file(&dyns[e - ent_count]);

        if (size > VFS_DYN_MAX) {
            rep->words[0] = (uint64_t) (int64_t) -27;   /* -EFBIG */
            return;
        }
        if (size > d->cap) {
            uint64_t newcap = d->cap ? d->cap : VFS_DYN_CAP;
            char *nd;

            while (newcap < size)
                newcap *= 2;
            nd = sys_malloc(newcap);
            if (nd == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -28;       /* -ENOSPC */
                return;
            }
            if (d->data != NULL && d->size > 0)
                memcpy(nd, d->data, d->size);
            if (size > d->size)
                memset(nd + d->size, 0, size - d->size);
            d->data = nd;
            d->cap = newcap;
        } else if (size > d->size) {
            memset(d->data + d->size, 0, size - d->size);
        }

        d->size = size;
        if (d->name != NULL && strncmp(d->name, "/tmp/", 5) != 0)
            store_mark_dirty();
        rep->words[0] = 0;
        rep->words[1] = size;
        return;
    }

    if (m->tag == VFS_WRITE) {
        int32_t fd = (int32_t) m->words[0];
        uint64_t len = m->words[1];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use
            || fds[fd - 1].is_dir) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
        } else if (fds[fd - 1].special != 0) {
            rep->words[0] = 0;
            rep->words[1] = len;
        } else if (idx_is_fifo(fds[fd - 1].ent)) {
            vfs_dyn_t *d = &dyns[fds[fd - 1].ent - ent_count];

            if (d->fifo_readers == 0) {
                rep->words[0] = (uint64_t) (int64_t) -32;   /* -EPIPE */
                rep->words[1] = 0;
            } else {
                uint64_t n = len;
                uint64_t space = sizeof(d->fifo_data) - d->fifo_count;

                if (n > 0 && space == 0) {
                    if (fds[fd - 1].nonblock) {
                        rep->words[0] = (uint64_t) (int64_t) -11;
                        rep->words[1] = 0;
                        goto fifo_write_done;
                    }
                    int32_t slot = -1;

                    for (int32_t i = 0; i < VFS_FIFO_WAITS; i++)
                        if (!fifo_waits[i].used) {
                            slot = i;
                            break;
                        }
                    if (slot < 0) {
                        rep->words[0] = (uint64_t) (int64_t) -11;   /* -EAGAIN */
                    } else {
                        fifo_wait_t *w = &fifo_waits[slot];

                        w->used = true;
                        w->is_write = true;
                        w->ent = fds[fd - 1].ent;
                        w->fd = fd;
                        w->gen = fds[fd - 1].gen;
                        w->pid = (int32_t) m->words[2];
                        w->reply = (int64_t) m->xfer[0];
                        w->memh = memh;
                        w->len = len;
                        defer_reply = true;
                        return;
                    }
                } else {
                    if (n > space)
                        n = space;
                    if (n > 0 && memh != 0
                        && sys_mem_map(memh, VFS_BUF_VADDR, 1) == 0) {
                        const uint8_t *src =
                            (const uint8_t *) VFS_BUF_VADDR;

                        for (uint64_t i = 0; i < n; i++) {
                            d->fifo_data[d->fifo_tail] = src[i];
                            d->fifo_tail = (d->fifo_tail + 1)
                                % sizeof(d->fifo_data);
                        }
                        d->fifo_count += n;
                        sys_mem_unmap(memh, VFS_BUF_VADDR);
                        fifo_poll_wake(fds[fd - 1].ent);
                        if (n > 0) {
                            fifo_wake(fds[fd - 1].ent, false);
                            fifo_wake_writers(fds[fd - 1].ent);
                        }
                    } else {
                        n = 0;
                    }
                    rep->words[0] = 0;
                    rep->words[1] = n;
                }
            }
          fifo_write_done:
            ;
        } else if (!idx_is_dyn(fds[fd - 1].ent)) {
            rep->words[0] = (uint64_t) (int64_t) -30;   /* -EROFS */
        } else {
            vfs_dyn_t *d = dyn_file(&dyns[fds[fd - 1].ent - ent_count]);
            uint64_t off = fds[fd - 1].off;
            uint64_t n = len;

            if (off + len > d->cap) {
                uint64_t newcap = d->cap ? d->cap : VFS_DYN_CAP;
                char *nd;

                while (newcap < off + len && newcap < VFS_DYN_MAX)
                    newcap *= 2;
                if (newcap > VFS_DYN_MAX)
                    newcap = VFS_DYN_MAX;

                nd = sys_malloc(newcap);
                if (nd == NULL) {
                    n = 0;
                } else {
                    if (d->data != NULL && d->size > 0)
                        memcpy(nd, d->data, d->size);
                    d->data = nd;
                    d->cap = newcap;
                }
            }

            if (off >= d->cap)
                n = 0;
            else if (off + n > d->cap)
                n = d->cap - off;

            if (n > 0 && memh != 0
                && sys_mem_map(memh, VFS_BUF_VADDR, 1) == 0) {
                const uint8_t *src = (const uint8_t *) VFS_BUF_VADDR;

                memcpy(d->data + off, src, n);
                sys_mem_unmap(memh, VFS_BUF_VADDR);
            } else {
                n = 0;
            }

            fds[fd - 1].off += n;
            if (fds[fd - 1].off > d->size)
                d->size = fds[fd - 1].off;
            if (n > 0 && d->name != NULL
                && strncmp(d->name, "/tmp/", 5) != 0)
                store_mark_dirty();
            rep->words[0] = 0;
            rep->words[1] = n;
        }

        if (memh != 0)
            sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_READDIR) {
        int32_t fd = (int32_t) m->words[0];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use
            || !fds[fd - 1].is_dir) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }

        const char *dir = fds[fd - 1].dir;
        uint64_t wanted = fds[fd - 1].dir_idx;

        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        /* Every directory starts with "." and "..", then its children. */
        if (wanted < 2) {
            dirent_t *de = (dirent_t *) (buf + VFS_IO_DATA_OFF);

            memset(de, 0, sizeof(*de));
            de->d_ino = wanted + 1;
            de->d_type = DT_DIR;
            de->d_name[0] = '.';
            de->d_name[1] = (wanted == 1) ? '.' : '\0';
            de->d_name[2] = '\0';
            fds[fd - 1].dir_idx++;
            rep->words[0] = 0;
            sys_mem_unmap(memh, VFS_BUF_VADDR);
            sys_handle_close(memh);
            return;
        }

        wanted -= 2;

        uint64_t seen = 0;
        int32_t found = -1;

        for (int32_t i = 0; i < ent_count && found < 0; i++) {
            if (ents[i].deleted)
                continue;
            if (is_child(ents[i].name, dir)) {
                if (seen == wanted) {
                    found = i;
                    break;
                }
                seen++;
            }
        }
        for (int32_t i = 0; i < VFS_MAX_DYN && found < 0; i++) {
            if (dyns[i].used && dyns[i].name != NULL
                && is_child(dyns[i].name, dir)) {
                if (seen == wanted) {
                    found = ent_count + i;
                    break;
                }
                seen++;
            }
        }

        if (found < 0) {
            rep->words[0] = (uint64_t) (int64_t) -1;    /* end of directory */
        } else {
            dirent_t *de = (dirent_t *) (buf + VFS_IO_DATA_OFF);
            const char *name = idx_name(found);
            const char *base = name;
            uint64_t dl = strlen(dir);

            if (dl > 0)
                base = name + dl + 1;

            memset(de, 0, sizeof(*de));
            de->d_ino = (uint64_t) found + 1;
            de->d_type = idx_is_dir(found) ? DT_DIR
                : (idx_is_fifo(found) ? DT_FIFO
                   : (idx_is_dev(found) ? DT_CHR : DT_REG));
            int32_t k = 0;
            while (k < (int32_t) sizeof(de->d_name) - 1 && base[k] != '\0') {
                de->d_name[k] = base[k];
                k++;
            }
            de->d_name[k] = '\0';

            fds[fd - 1].dir_idx++;
            rep->words[0] = 0;
        }

        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_CLOSE) {
        int32_t fd = (int32_t) m->words[0];

        if (fd >= 1 && fd <= fd_cap && fds[fd - 1].in_use) {
            if (fds[fd - 1].refs > 0)
                fds[fd - 1].refs--;
            if (fds[fd - 1].refs == 0) {
                fifo_cancel_fd(fd, fds[fd - 1].gen);
                if (idx_is_fifo(fds[fd - 1].ent)) {
                    vfs_dyn_t *d = &dyns[fds[fd - 1].ent - ent_count];

                    if (fds[fd - 1].fifo_write) {
                        if (d->fifo_writers > 0)
                            d->fifo_writers--;
                        if (d->fifo_writers == 0 && d->fifo_had_writer)
                            fifo_wake(fds[fd - 1].ent, true);
                    } else if (d->fifo_readers > 0) {
                        d->fifo_readers--;
                        if (d->fifo_readers == 0)
                            fifo_fail_writers(fds[fd - 1].ent, -32);
                    }
                    fifo_poll_wake(fds[fd - 1].ent);
                }
                fds[fd - 1].poll_key = 0;
                if (fds[fd - 1].dir != NULL)
                    free(fds[fd - 1].dir);
                fds[fd - 1].in_use = false;
            }
            rep->words[0] = 0;
        } else {
            rep->words[0] = (uint64_t) (int64_t) -9;
        }
        return;
    }

    if (m->tag == VFS_FD_FORK) {
        int32_t fd = (int32_t) m->words[0];

        if (fd >= 1 && fd <= fd_cap && fds[fd - 1].in_use) {
            fds[fd - 1].refs++;
            rep->words[0] = 0;
        } else {
            rep->words[0] = (uint64_t) (int64_t) -9;
        }
        return;
    }

    if (m->tag == VFS_SEEK) {
        int32_t fd = (int32_t) m->words[0];
        int64_t pos = (int64_t) m->words[1];
        int64_t whence = (int64_t) m->words[2];

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use
            || fds[fd - 1].is_dir) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }

        uint64_t fsize = idx_size(fds[fd - 1].ent);
        int64_t offset = -1;

        switch (whence) {
        case VFS_SEEK_SET:
            offset = pos;
            break;
        case VFS_SEEK_CUR:
            offset = (int64_t) fds[fd - 1].off + pos;
            break;
        case VFS_SEEK_END:
            offset = (int64_t) fsize + pos;
            break;
        }

        if (offset < 0) {
            rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            return;
        }
        /* A writer may seek beyond EOF before extending the file. */
        if (offset > (int64_t) fsize && !idx_is_dyn(fds[fd - 1].ent)) {
            rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            return;
        }

        fds[fd - 1].off = (uint64_t) offset;
        rep->words[0] = 0;
        rep->words[1] = (uint64_t) offset;
        return;
    }

    if (m->tag == VFS_UNLINK) {
        char *cwd = NULL, *path = NULL, *abs = NULL, *rel = NULL;
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;    /* -EIO */
            return;
        }

        if (split_cwd_path(buf, VFS_IO_DATA_OFF, &cwd, &path)) {
            abs = join_path(cwd, path);
            uint64_t redir = mount_rel(abs, &rel);

            if (redir != 0) {
                dyn_remove_path(abs);
                buf_write_path(buf, rel);
                rep->words[0] = redir;
            } else if (abs != NULL) {
                int32_t e = resolve(abs);

                if (e == -1 || idx_is_dir(e)) {
                    rep->words[0] = (uint64_t) (int64_t) -2;    /* -ENOENT */
                } else if (idx_is_dyn(e)) {
                    dyn_unlink(&dyns[e - ent_count]);
                    store_dirty = true;
                    rep->words[0] = 0;
                } else {
                    ents[e].deleted = true;
                    rep->words[0] = 0;
                }
            } else {
                rep->words[0] = (uint64_t) (int64_t) -12;   /* -ENOMEM */
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;       /* -ENOMEM */
        }

        free(cwd);
        free(path);
        free(abs);
        free(rel);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }


    if (m->tag == VFS_RMDIR) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        char *cwd = NULL, *path = NULL, *abs = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }
        if (split_cwd_path(buf, VFS_IO_DATA_OFF, &cwd, &path)) {
            abs = join_path(cwd, path);
            if (abs == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
            } else {
                int32_t e = resolve(abs);
                if (e < 0 || !idx_is_dir(e) || !idx_is_dyn(e)) {
                    rep->words[0] = (uint64_t) (int64_t) -20;   /* -ENOTDIR */
                } else {
                    uint64_t alen = strlen(abs);
                    bool nonempty = false;
                    for (int32_t i = ent_count; i < ent_count + VFS_MAX_DYN; i++) {
                        vfs_dyn_t *d = &dyns[i - ent_count];
                        if (!d->used || d->name == NULL)
                            continue;
                        if (strncmp(d->name, abs, alen) == 0
                            && d->name[alen] == '/') {
                            nonempty = true;
                            break;
                        }
                    }
                    if (nonempty) {
                        rep->words[0] = (uint64_t) (int64_t) -39;
                    } else {
                        vfs_dyn_t *d = &dyns[e - ent_count];
                        d->used = false;
                        free(d->name);
                        d->name = NULL;
                        store_mark_dirty();
                        rep->words[0] = 0;
                    }
                }
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }
        free(cwd);
        free(path);
        free(abs);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_CHOWN) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        uint32_t nuid = (uint32_t) m->words[0];
        uint32_t ngid = (uint32_t) m->words[1];
        char *cwd = NULL, *path = NULL, *abs = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }
        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        path = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        if (cwd != NULL && path != NULL) {
            abs = join_path(cwd, path);
            if (abs != NULL) {
                int32_t e = resolve(abs);

                if (e == -1) {
                    rep->words[0] = (uint64_t) (int64_t) -2;
                } else if (e == ROOT_INDEX) {
                    rep->words[0] = 0;
                } else {
                    if (idx_is_dyn(e)) {
                        dyns[e - ent_count].uid = nuid;
                        dyns[e - ent_count].gid = ngid;
                    } else {
                        ents[e].uid = nuid;
                        ents[e].gid = ngid;
                    }
                    store_mark_dirty();
                    rep->words[0] = 0;
                }
            } else {
                rep->words[0] = (uint64_t) (int64_t) -12;
            }
        }
        free(cwd);
        free(path);
        free(abs);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_CHMOD) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        uint32_t newmode = (uint32_t) m->words[0] & 0777u;
        char *cwd = NULL, *path = NULL, *abs = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        path = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);

        if (cwd != NULL && path != NULL) {
            abs = join_path(cwd, path);
            if (abs == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
            } else {
                int32_t e = resolve(abs);

                if (e == -1) {
                    rep->words[0] = (uint64_t) (int64_t) -2;
                } else {
                    if (idx_is_dyn(e))
                        dyns[e - ent_count].mode = newmode;
                    else if (e >= 0 && e < ent_count)
                        ents[e].mode = newmode;
                    store_mark_dirty();
                    rep->words[0] = 0;
                }
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }

        free(cwd);
        free(path);
        free(abs);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_MKDIRAT) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        char *cwd = NULL, *path = NULL, *abs = NULL, *rel = NULL, *norm = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;    /* -EIO */
            return;
        }

        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        path = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);

        if (cwd != NULL && path != NULL) {
            abs = join_path(cwd, path);
            rel = (abs != NULL) ? fat_rel(abs) : NULL;

            if (rel != NULL)
                rep->words[0] = VFS_REDIRECT_FAT;
            else if (abs == NULL)
                rep->words[0] = (uint64_t) (int64_t) -12;
            else if (resolve(abs) != -1)
                rep->words[0] = (uint64_t) (int64_t) -17;   /* -EEXIST */
            else {
                norm = norm_dir(abs);
                if (norm == NULL || norm[0] == '\0')
                    rep->words[0] = (uint64_t) (int64_t) -22;
                else if (dyn_create_dir(norm) < 0)
                    rep->words[0] = (uint64_t) (int64_t) -28;       /* -ENOSPC */
                else {
                    store_mark_dirty();
                    rep->words[0] = 0;
                }
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }

        free(cwd);
        free(path);
        free(abs);
        free(rel);
        free(norm);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_SYMLINKAT) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        char *cwd = NULL, *path = NULL, *target = NULL;
        char *abs = NULL, *rel = NULL, *norm = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        path = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        target = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);

        if (cwd != NULL && path != NULL && target != NULL) {
            abs = join_path(cwd, path);
            rel = (abs != NULL) ? fat_rel(abs) : NULL;

            if (rel != NULL)
                rep->words[0] = VFS_REDIRECT_FAT;
            else if (abs == NULL)
                rep->words[0] = (uint64_t) (int64_t) -12;
            else if (resolve(abs) != -1)
                rep->words[0] = (uint64_t) (int64_t) -17;
            else {
                norm = norm_dir(abs);
                if (norm == NULL || norm[0] == '\0')
                    rep->words[0] = (uint64_t) (int64_t) -22;
                else if (dyn_create_symlink(norm, target) < 0)
                    rep->words[0] = (uint64_t) (int64_t) -28;
                else {
                    store_mark_dirty();
                    rep->words[0] = 0;
                }
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }

        free(cwd);
        free(path);
        free(target);
        free(abs);
        free(rel);
        free(norm);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_MKNODAT) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        uint64_t mode = m->words[0];
        char *cwd = NULL, *path = NULL, *abs = NULL, *rel = NULL, *norm = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        path = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);

        if ((mode & 0xF000) != 0x1000) {
            rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
        } else if (cwd != NULL && path != NULL) {
            abs = join_path(cwd, path);
            rel = (abs != NULL) ? ext_rel(abs) : NULL;

            if (abs == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
            } else if (rel != NULL) {
                dyn_remove_path(abs);
                buf_write_path(buf, rel);
                rep->words[0] = VFS_REDIRECT_EXT;
            } else if (fat_rel(abs) != NULL) {
                rep->words[0] = (uint64_t) (int64_t) -30;   /* -EROFS */
            } else if (resolve(abs) != -1) {
                rep->words[0] = (uint64_t) (int64_t) -17;   /* -EEXIST */
            } else {
                norm = norm_dir(abs);
                if (norm == NULL || norm[0] == '\0')
                    rep->words[0] = (uint64_t) (int64_t) -22;
                else if (dyn_create_fifo(norm) < 0)
                    rep->words[0] = (uint64_t) (int64_t) -28;
                else {
                    store_mark_dirty();
                    rep->words[0] = 0;
                }
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }

        free(cwd);
        free(path);
        free(abs);
        free(rel);
        free(norm);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_POLL) {
        int32_t fd = (int32_t) m->words[0];

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use) {
            rep->words[0] = (uint64_t) (int64_t) -9;
        } else if (idx_is_fifo(fds[fd - 1].ent)) {
            vfs_dyn_t *d = &dyns[fds[fd - 1].ent - ent_count];

            rep->words[0] = 0;
            rep->words[1] = d->fifo_count > 0
                || (d->fifo_writers == 0 && d->fifo_had_writer);
            rep->words[2] = d->fifo_readers > 0
                && d->fifo_count < sizeof(d->fifo_data);
        } else {
            rep->words[0] = 0;
            rep->words[1] = 1;
            rep->words[2] = 1;
        }
        return;
    }

    if (m->tag == VFS_POLL_REG) {
        int32_t fd = (int32_t) m->words[0];

        if (fd < 1 || fd > fd_cap || !fds[fd - 1].in_use) {
            rep->words[0] = (uint64_t) (int64_t) -9;
        } else {
            fds[fd - 1].poll_key = (int64_t) m->words[1];
            fds[fd - 1].poll_events = (int32_t) m->words[2];
            rep->words[0] = 0;
        }
        return;
    }

    if (m->tag == VFS_STATFS) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        char *cwd = NULL, *path = NULL, *abs = NULL, *rel = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        path = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);

        if (cwd != NULL && path != NULL) {
            abs = join_path(cwd, path);
            uint64_t redir = (abs != NULL) ? mount_rel(abs, &rel) : 0;

            if (redir == VFS_REDIRECT_EXT) {
                buf_write_path(buf, rel);
                rep->words[0] = VFS_REDIRECT_EXT;
            } else if (redir == VFS_REDIRECT_FAT) {
                buf_write_path(buf, rel);
                rep->words[0] = VFS_REDIRECT_FAT;
            } else if (abs == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
            } else {
                uint64_t used = bi.initrd_size;
                mm_stats_t ms;

                for (int32_t i = 0; i < VFS_MAX_DYN; i++) {
                    if (!dyns[i].used || dyns[i].name == NULL
                        || dyns[i].link != NULL)
                        continue;
                    if (dyns[i].is_dir)
                        used += 4096;
                    else if (dyns[i].is_symlink)
                        used += dyns[i].target != NULL
                            ? strlen(dyns[i].target) : 0;
                    else if (!dyns[i].is_fifo && !dyns[i].is_dev)
                        used += dyns[i].size;
                }

                uint64_t vals[6];

                if (sys_mem_stats(&ms) == 0 && ms.free < (1ULL << 62)) {
                    uint64_t total = used + ms.free;

                    vals[0] = 4096;
                    vals[1] = (total + 4095) / 4096;
                    vals[2] = ms.free / 4096;
                    vals[3] = ms.free / 4096;
                    vals[4] = 0;
                    vals[5] = 0;
                } else {
                    uint64_t fixed[6] = {
                        4096, 1u << 18, 1u << 17,
                        1u << 17, 1u << 16, 1u << 15
                    };

                    memcpy(vals, fixed, sizeof(vals));
                }
                memcpy(buf + VFS_IO_DATA_OFF, vals, sizeof(vals));
                rep->words[0] = 0;
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }

        free(cwd);
        free(path);
        free(abs);
        free(rel);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_LINKAT) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        char *cwd = NULL, *oldp = NULL, *newp = NULL;
        char *oldabs = NULL, *newabs = NULL;
        char *oldrel = NULL, *newrel = NULL, *norm = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        oldp = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        newp = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);

        if (cwd != NULL && oldp != NULL && newp != NULL) {
            oldabs = join_path(cwd, oldp);
            newabs = join_path(cwd, newp);
            oldrel = (oldabs != NULL) ? ext_rel(oldabs) : NULL;
            newrel = (newabs != NULL) ? ext_rel(newabs) : NULL;

            if (oldrel != NULL && newrel != NULL) {
                uint64_t n1 = strlen(oldrel) + 1;
                uint64_t n2 = strlen(newrel) + 1;

                if (n1 + n2 > VFS_IO_DATA_OFF) {
                    rep->words[0] = (uint64_t) (int64_t) -36;   /* -ENAMETOOLONG */
                } else {
                    memcpy(buf, oldrel, n1);
                    memcpy(buf + n1, newrel, n2);
                    rep->words[0] = VFS_REDIRECT_EXT;
                }
            } else if (oldabs == NULL || newabs == NULL) {
                rep->words[0] = (uint64_t) (int64_t) -12;
            } else if (oldrel != NULL || newrel != NULL) {
                rep->words[0] = (uint64_t) (int64_t) -18;   /* -EXDEV */
            } else {
                int32_t e = resolve(oldabs);

                if (e == -1) {
                    rep->words[0] = (uint64_t) (int64_t) -2;    /* -ENOENT */
                } else if (!idx_is_dyn(e) || idx_is_dir(e)
                           || idx_is_fifo(e) || idx_is_symlink(e)) {
                    rep->words[0] = (uint64_t) (int64_t) -1;    /* -EPERM */
                } else if (resolve(newabs) != -1) {
                    rep->words[0] = (uint64_t) (int64_t) -17;   /* -EEXIST */
                } else {
                    norm = norm_dir(newabs);
                    int32_t idx = (norm != NULL) ? dyn_alloc(norm) : -1;

                    if (idx < 0) {
                        rep->words[0] = (uint64_t) (int64_t) -28;
                    } else {
                        vfs_dyn_t *alias = &dyns[idx - ent_count];
                        vfs_dyn_t *home = dyn_file(&dyns[e - ent_count]);

                        alias->link = home;
                        home->links++;
                        store_mark_dirty();
                        rep->words[0] = 0;
                    }
                }
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }

        free(cwd);
        free(oldp);
        free(newp);
        free(oldabs);
        free(newabs);
        free(oldrel);
        free(newrel);
        free(norm);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_RENAMEAT) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        char *cwd = NULL, *oldp = NULL, *newp = NULL;
        char *oldabs = NULL, *newabs = NULL, *norm = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        oldp = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        newp = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);

        if (cwd != NULL && oldp != NULL && newp != NULL) {
            oldabs = join_path(cwd, oldp);
            newabs = join_path(cwd, newp);

            int32_t e = (oldabs != NULL) ? resolve(oldabs) : -1;

            if ((oldabs != NULL && fat_rel(oldabs) != NULL)
                || (newabs != NULL && fat_rel(newabs) != NULL))
                rep->words[0] = VFS_REDIRECT_FAT;
            else if (oldabs == NULL || newabs == NULL)
                rep->words[0] = (uint64_t) (int64_t) -12;
            else if (e == -1)
                rep->words[0] = (uint64_t) (int64_t) -2;    /* -ENOENT */
            else if (!idx_is_dyn(e))
                rep->words[0] = (uint64_t) (int64_t) -30;   /* -EROFS */
            else if (strcmp(oldabs, newabs) == 0)
                rep->words[0] = 0;
            else {
                int32_t ne = resolve(newabs);

                if (ne != -1) {
                    if (!idx_is_dyn(ne) || idx_is_dir(ne)) {
                        rep->words[0] = (uint64_t) (int64_t) -17;
                        goto rename_out;
                    }
                    dyn_unlink(&dyns[ne - ent_count]);
                }
                norm = norm_dir(newabs);
                if (norm == NULL || norm[0] == '\0') {
                    rep->words[0] = (uint64_t) (int64_t) -22;
                } else {
                    vfs_dyn_t *d = &dyns[e - ent_count];
                    uint64_t oldlen = strlen(d->name);

                    /* Update children of a renamed directory. */
                    for (int32_t i = 0; i < VFS_MAX_DYN; i++) {
                        if (!dyns[i].used || &dyns[i] == d)
                            continue;
                        if (strncmp(dyns[i].name, d->name, oldlen) == 0
                            && dyns[i].name[oldlen] == '/') {
                            char *suffix = strdup(dyns[i].name + oldlen);
                            char *repl = NULL;

                            if (suffix != NULL) {
                                uint64_t rl = strlen(norm) + strlen(suffix) + 1;

                                repl = malloc(rl);
                                if (repl != NULL) {
                                    strcpy(repl, norm);  // flawfinder: ignore
                                    strcat(repl, suffix);  // flawfinder: ignore
                                }
                                free(suffix);
                            }
                            if (repl != NULL) {
                                free(dyns[i].name);
                                dyns[i].name = repl;
                            }
                        }
                    }

                    free(d->name);
                    d->name = strdup(norm);
                    if (d->name != NULL)
                        store_mark_dirty();
                    rep->words[0] = (d->name != NULL) ? 0
                        : (uint64_t) (int64_t) -12;
                }
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }

      rename_out:
        free(cwd);
        free(oldp);
        free(newp);
        free(oldabs);
        free(newabs);
        free(norm);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    if (m->tag == VFS_READLINK) {
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t *buf = (memh != 0) ? map_buf(memh) : NULL;
        uint64_t pos = 0;
        char *cwd = NULL, *path = NULL, *abs = NULL;

        if (buf == NULL) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }

        cwd = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);
        path = buf_read_str(buf, VFS_IO_DATA_OFF, &pos);

        if (cwd != NULL && path != NULL) {
            abs = join_path(cwd, path);

            int32_t e = (abs != NULL) ? resolve(abs) : -1;

            if (abs != NULL && ext_rel(abs) != NULL)
                rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            else if (abs != NULL && fat_rel(abs) != NULL)
                rep->words[0] = (uint64_t) (int64_t) -38;   /* -ENOSYS */
            else if (e == -1)
                rep->words[0] = (uint64_t) (int64_t) -2;
            else if (!idx_is_symlink(e))
                rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            else {
                const char *t = dyns[e - ent_count].target;
                uint64_t n = strlen(t);

                if (n > VFS_IO_DATA_OFF - 1)
                    n = VFS_IO_DATA_OFF - 1;
                memcpy(buf + VFS_IO_DATA_OFF, t, n);
                buf[VFS_IO_DATA_OFF + n] = '\0';
                rep->words[0] = 0;
                rep->words[1] = n;
            }
        } else {
            rep->words[0] = (uint64_t) (int64_t) -12;
        }

        free(cwd);
        free(path);
        free(abs);
        sys_mem_unmap(memh, VFS_BUF_VADDR);
        sys_handle_close(memh);
        return;
    }

    rep->words[0] = (uint64_t) (int64_t) -38;   /* -ENOSYS */
}

static void create_mtab(void)
{
    if (resolve("etc/mtab") != -1)
        return;

    int32_t idx = dyn_create("etc/mtab");

    if (idx < 0)
        return;

    const char text[] = "rootfs / rootfs rw 0 0\n"
                        "/dev/hda2 /data ext2 rw 0 0\n";
    vfs_dyn_t *d = &dyns[idx - ent_count];
    uint64_t n = sizeof(text) - 1;

    memcpy(d->data, text, n);
    d->size = n;
}

int32_t main(void)
{
    while (sys_bootinfo(&bi) < 0 || bi.magic != BOOTINFO_MAGIC) {
        /* The kernel sets the bootinfo before the process is runnable. */
    }

    parse_initrd();
    store_load();
    store_ready = true;
    create_mtab();

    if (resolve("/dev") == -1)
        dyn_create_dir("dev");
    if (resolve("/dev/zero") == -1)
        dyn_create_dev("dev/zero", 1);
    if (resolve("/dev/null") == -1)
        dyn_create_dev("dev/null", 2);

    for (;;) {
        sys_ipc_msg_t m;

        if (sys_ipc_recv_timeout((int64_t) bi.service_ep, &m, 1000) == 0) {
            sys_ipc_msg_t rep;

            memset(&rep, 0, sizeof(rep));
            rep.tag = m.tag;
            defer_reply = false;
            handle(&m, &rep);

            if (!defer_reply) {
                int64_t reply = (int64_t) m.xfer[0];

                if (reply != 0) {
                    sys_ipc_send(reply, &rep);
                    sys_handle_close(reply);
                }
            }
        }

        /* Advance the store save on every loop pass, not only when idle: under
         * continuous file traffic the one-step-per-1s-idle design never
         * finished, so writes such as the shadow file were lost on reboot. */
        if (!store_job.active && store_dirty)
            store_save_start();
        if (store_job.active)
            store_save_step();
    }

    return 0;
}
