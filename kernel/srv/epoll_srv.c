/**-----------------------------------------------------------------------------

 @file    epoll_srv.c
 @brief   Spawn the userspace epoll server
 @details
 @verbatim

  Creates the service endpoint, spawns /bin/epoll and registers it with the
  router as SVC_EPOLL. The server owns epoll instances and watched fd entries;
  the kernel supplies descriptor readiness and wakeups.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <string.h>
#include <bootinfo.h>

#include <kconfig.h>
#include <lib/kmalloc.h>
#include <lib/klog.h>
#include <srv/epoll_srv.h>
#include <srv/svc_monitor.h>
#include <ipc/ipc.h>
#include <router/router.h>
#include <proc/sched.h>

static endpoint_t *epoll_ep = NULL;
static pid_t epoll_spawner = PID_MAX;
static bool epoll_active = false;

static void epoll_spawn_attach(process_t * tc)
{
    if (sched_get_pid() != epoll_spawner || epoll_ep == NULL)
        return;

    handle_t h = handle_alloc(&tc->handles, endpoint_object(epoll_ep),
                              HANDLE_RIGHT_RECV);
    if (h == HANDLE_INVALID)
        return;

    bootinfo_t *bi = kmalloc(sizeof(bootinfo_t));
    if (bi == NULL)
        return;

    memset(bi, 0, sizeof(bootinfo_t));
    bi->magic = BOOTINFO_MAGIC;
    bi->service_ep = h;
    tc->bootinfo = bi;

    klogi("epoll: attached service endpoint to pid %ld\n",
          (int64_t) tc->pid);
}

bool epoll_server_start(void)
{
    epoll_ep = endpoint_create();
    if (epoll_ep == NULL)
        return false;

    const char *argv[] = { "epoll", NULL };

    epoll_spawner = sched_get_pid();
    sched_set_spawn_hook(epoll_spawn_attach);
    process_t *tc = sched_execve(DEFAULT_EPOLL_SVR, argv, NULL, "/");
    sched_set_spawn_hook(NULL);

    if (tc == NULL)
        return false;

    router_register(SVC_EPOLL, epoll_ep, tc->pid);
    svc_monitor_set(SVC_EPOLL, epoll_server_start, "epoll");
    epoll_active = true;
    klogi("epoll: server started and registered as SVC_EPOLL\n");
    return true;
}

bool epoll_server_active(void)
{
    return epoll_active;
}
