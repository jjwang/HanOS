/**-----------------------------------------------------------------------------

 @file    process_srv.c
 @brief   Spawn the userspace process server
 @details
 @verbatim

  Creates the service endpoint, spawns /bin/process and registers it with the
  router as SVC_PROC. The server owns the per-process file-descriptor table.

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
#include <srv/process_srv.h>
#include <srv/svc_monitor.h>
#include <ipc/ipc.h>
#include <router/router.h>
#include <proc/sched.h>

static endpoint_t *proc_ep = NULL;
static pid_t proc_spawner = PID_MAX;
static bool proc_active = false;

static void process_spawn_attach(process_t * tc)
{
    if (sched_get_pid() != proc_spawner || proc_ep == NULL)
        return;

    handle_t h = handle_alloc(&tc->handles, endpoint_object(proc_ep),
                              HANDLE_RIGHT_RECV);
    if (h == HANDLE_INVALID)
        return;

    bootinfo_t *bi = kmalloc(sizeof(bootinfo_t));
    if (bi == NULL)
        return;

    memset(bi, 0, sizeof(bootinfo_t));
    bi->magic = BOOTINFO_MAGIC;
    bi->service_ep = h;

    /* Send handles so the server can drive the fd lifecycle (VFS_FD_FORK) on
     * the FS/pipe/tty servers itself. */
    endpoint_t *fs = router_lookup(SVC_FS);
    endpoint_t *pp = router_lookup(SVC_PIPE);
    endpoint_t *tt = router_lookup(SVC_TTY);
    endpoint_t *ft = router_lookup(SVC_FAT);
    endpoint_t *ex = router_lookup(SVC_EXT);

    if (fs != NULL)
        bi->fs_ep = handle_alloc(&tc->handles, endpoint_object(fs),
                                 HANDLE_RIGHT_SEND);
    if (pp != NULL)
        bi->pipe_ep = handle_alloc(&tc->handles, endpoint_object(pp),
                                   HANDLE_RIGHT_SEND);
    if (tt != NULL)
        bi->tty_ep = handle_alloc(&tc->handles, endpoint_object(tt),
                                  HANDLE_RIGHT_SEND);
    if (ft != NULL)
        bi->fat_ep = handle_alloc(&tc->handles, endpoint_object(ft),
                                  HANDLE_RIGHT_SEND);
    if (ex != NULL)
        bi->ext2_ep = handle_alloc(&tc->handles, endpoint_object(ex),
                                   HANDLE_RIGHT_SEND);

    tc->bootinfo = bi;

    klogi("process: attached service endpoint to pid %ld\n", (int64_t) tc->pid);
}

bool process_server_start(void)
{
    proc_ep = endpoint_create();
    if (proc_ep == NULL)
        return false;

    const char *argv[] = { "process", NULL };

    proc_spawner = sched_get_pid();
    sched_set_spawn_hook(process_spawn_attach);
    process_t *tc = sched_execve(DEFAULT_PROC_SVR, argv, NULL, "/");
    sched_set_spawn_hook(NULL);

    if (tc == NULL)
        return false;

    router_register(SVC_PROC, proc_ep, tc->pid);
    svc_monitor_set(SVC_PROC, process_server_start, "process");
    proc_active = true;
    klogi("process: server started and registered as SVC_PROC\n");
    return true;
}

bool process_server_active(void)
{
    return proc_active;
}

void process_server_probe(void)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = PROC_PING;

    if (router_forward(SVC_PROC, &req, &rep))
        klogi("process: PING reply 0x%lx %s\n", rep.words[0],
              rep.words[0] == PROC_PONG ? "OK" : "BAD");
    else
        klogw("process: PING failed\n");
}

/* --- Kernel-side fd calls into the process server ------------------------ */

static int64_t proc_call_pid(int32_t pid, uint64_t tag, uint64_t w1,
                             uint64_t w2, uint64_t w3, uint64_t w4,
                             ipc_msg_t * rep_out)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = tag;
    req.words[0] = (uint64_t) (int64_t) pid;
    req.words[1] = w1;
    req.words[2] = w2;
    req.words[3] = w3;
    req.words[4] = w4;

    if (!router_forward(SVC_PROC, &req, &rep))
        return -1;

    if (rep_out != NULL)
        *rep_out = rep;
    return (int64_t) rep.words[0];
}

/* Process lifecycle calls are keyed by pid. */
static int64_t proc_call(uint64_t tag, uint64_t w1, uint64_t w2, uint64_t w3,
                         uint64_t w4, ipc_msg_t * rep_out)
{
    process_t *t = sched_get_current_process();
    if (t == NULL)
        return -1;

    return proc_call_pid(t->pid, tag, w1, w2, w3, w4, rep_out);
}

/* File descriptors belong to the thread group, so fd calls are keyed by tgid
 * and every thread of the group shares one fd table. */
static int64_t proc_call_group(uint64_t tag, uint64_t w1, uint64_t w2,
                               uint64_t w3, uint64_t w4, ipc_msg_t * rep_out)
{
    process_t *t = sched_get_current_process();
    if (t == NULL)
        return -1;

    return proc_call_pid(t->tgid, tag, w1, w2, w3, w4, rep_out);
}

#define FD_CACHE_SLOTS 16

static fd_cache_entry_t *process_fd_cache_slot(process_t *t, int32_t fd)
{
    return &t->fd_cache[(uint32_t) fd & (FD_CACHE_SLOTS - 1)];
}

static void process_fd_cache_reset(void)
{
    process_t *t = sched_get_current_process();

    if (t != NULL)
        for (uint32_t i = 0; i < FD_CACHE_SLOTS; i++)
            t->fd_cache[i].fd = -1;
}

static void process_fd_cache_remove(process_t *t, int32_t fd)
{
    if (t == NULL)
        return;
    fd_cache_entry_t *e = process_fd_cache_slot(t, fd);

    if (e->fd == fd)
        e->fd = -1;
}

int64_t process_fd_open(int32_t svc, int64_t server_fd, uint64_t size,
                        int64_t mode)
{
    process_t *t = sched_get_current_process();
    ipc_msg_t rep;
    int64_t r = proc_call_group(PROC_FD_OPEN, (uint64_t) svc, (uint64_t) server_fd,
                          size, (uint64_t) mode, &rep);

    if (r < 0) {
        process_fd_cache_reset();
        return r;
    }

    int64_t fd = (int64_t) rep.words[1];

    if (t != NULL) {
        fd_cache_entry_t *e = process_fd_cache_slot(t, (int32_t) fd);

        e->fd = (int32_t) fd;
        e->kind = 0;
        e->svc = svc;
        e->sfd = server_fd;
        e->size = size;
        e->seek = 0;
    }
    return fd;
}

int64_t process_fd_get(int32_t fd, int32_t *kind, int32_t *svc, int64_t *server_fd,
                       uint64_t *size, uint64_t *seek_pos)
{
    process_t *t = sched_get_current_process();

    if (t != NULL) {
        fd_cache_entry_t *e = process_fd_cache_slot(t, fd);

        if (e->fd == fd) {
            if (kind != NULL)
                *kind = e->kind;
            if (svc != NULL)
                *svc = e->svc;
            if (server_fd != NULL)
                *server_fd = e->sfd;
            if (size != NULL)
                *size = e->size;
            if (seek_pos != NULL)
                *seek_pos = e->seek;
            return 0;
        }
    }

    ipc_msg_t rep;
    int64_t r = proc_call_group(PROC_FD_GET, (uint64_t) fd, 0, 0, 0, &rep);

    if (r < 0) {
        process_fd_cache_remove(t, fd);
        return r;
    }

    if (t != NULL) {
        fd_cache_entry_t *e = process_fd_cache_slot(t, fd);

        e->fd = fd;
        e->kind = (int32_t) rep.words[1];
        e->svc = (int32_t) rep.words[2];
        e->sfd = (int64_t) rep.words[3];
        e->size = rep.words[4];
        e->seek = rep.words[5];
    }
    if (kind != NULL)
        *kind = (int32_t) rep.words[1];
    if (svc != NULL)
        *svc = (int32_t) rep.words[2];
    if (server_fd != NULL)
        *server_fd = (int64_t) rep.words[3];
    if (size != NULL)
        *size = rep.words[4];
    if (seek_pos != NULL)
        *seek_pos = rep.words[5];
    return 0;
}

int64_t process_fd_close(int32_t fd, int32_t *kind, int32_t *svc, int64_t *server_fd)
{
    process_t *t = sched_get_current_process();
    ipc_msg_t rep;
    int64_t r = proc_call_group(PROC_FD_CLOSE, (uint64_t) fd, 0, 0, 0, &rep);

    process_fd_cache_remove(t, fd);
    if (r < 0)
        return r;
    if (kind != NULL)
        *kind = (int32_t) rep.words[1];
    if (svc != NULL)
        *svc = (int32_t) rep.words[2];
    if (server_fd != NULL)
        *server_fd = (int64_t) rep.words[3];
    return 0;
}

int64_t process_fd_dup(int32_t fd, int32_t newfd)
{
    ipc_msg_t rep;
    int64_t r = proc_call_group(PROC_FD_DUP, (uint64_t) fd, (uint64_t) newfd, 0, 0,
                          &rep);

    process_fd_cache_reset();
    return (r < 0) ? r : (int64_t) rep.words[1];
}

int64_t process_fd_seek(int32_t fd, uint64_t pos, int32_t whence)
{
    ipc_msg_t rep;
    int64_t r = proc_call_group(PROC_FD_SEEK, (uint64_t) fd, pos, (uint64_t) whence,
                          0, &rep);

    process_fd_cache_reset();
    return (r < 0) ? r : (int64_t) rep.words[1];
}

int64_t process_fd_fcntl(int32_t fd, int32_t cmd, int64_t arg)
{
    ipc_msg_t rep;
    int64_t r = proc_call_group(PROC_FD_FCNTL, (uint64_t) fd, (uint64_t) (int64_t) cmd,
                          (uint64_t) arg, 0, &rep);

    process_fd_cache_reset();
    return (r < 0) ? r : (int64_t) rep.words[1];
}

/* Called in the parent's context after the fork, so it may block until the
 * server has cloned the child's descriptors and taken a reference on each. */
void process_fd_fork(int32_t parent, int32_t child)
{
    (void) parent;
    proc_call_group(PROC_FD_FORK, (uint64_t) child, 0, 0, 0, NULL);
}

void process_fd_close_cloexec(void)
{
    proc_call_group(PROC_FD_CLOEXEC, 0, 0, 0, 0, NULL);
}

void process_fd_exit(int32_t pid)
{
    /* Close the process's descriptors before it is reaped. Runs in the exiting
     * process's context (not under the run-queue lock), so it may block. */
    proc_call_group(PROC_FD_EXIT, (uint64_t) pid, 0, 0, 0, NULL);
}

/* Tell the server that the current process exited with status. The server
 * records it and later hands it to the parent's wait. */
void process_exit_notify(int64_t status)
{
    proc_call(PROC_EXIT, (uint64_t) status, 0, 0, 0, NULL);
}

/* Exit and fd bookkeeping for a process reaped by the idle reaper, which runs
 * in a different process context than the dead one. */
void process_fd_exit_pid(int32_t pid)
{
    proc_call_pid(pid, PROC_FD_EXIT, 0, 0, 0, 0, NULL);
}

void process_exit_notify_pid(int32_t pid, int64_t status)
{
    proc_call_pid(pid, PROC_EXIT, (uint64_t) status, 0, 0, 0, NULL);
}

/* Ask the server for a reapable child of the current process. Returns the child
 * pid, 0 when none is ready and nohang is set, PROC_WAIT_BLOCK when a child
 * exists but has not exited, or a negative errno. */
int64_t process_wait(int32_t target, int32_t nohang, int64_t *status)
{
    process_t *t = sched_get_current_process();

    if (t == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = PROC_WAIT;
    req.words[0] = (uint64_t) (int64_t) t->pid;
    req.words[1] = (uint64_t) (int64_t) target;
    req.words[2] = (uint64_t) (nohang != 0);

    /* A wait is a blocking query. The default forward timeout of one second
     * turned a busy process server into a false ECHILD, which a parent such
     * as init read as "the shell exited" and respawned it. Give the wait
     * enough headroom to reach the server. */
    if (!router_forward_timeout(SVC_PROC, &req, &rep, 30000))
        return -1;

    if (status != NULL)
        *status = (int64_t) rep.words[1];
    return (int64_t) rep.words[0];
}
