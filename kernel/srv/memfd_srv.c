/**-----------------------------------------------------------------------------

 @file    memfd_srv.c
 @brief   Spawn the userspace memfd server
 @details
 @verbatim

  Creates the service endpoint, spawns /bin/memfd and registers it with the
  router as SVC_MEMFD. The server owns memfd metadata and memory-object
  handles; the kernel maps the shared pages into clients.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <string.h>
#include <bootinfo.h>

#include <kconfig.h>
#include <lib/kmalloc.h>
#include <lib/klog.h>
#include <srv/memfd_srv.h>
#include <srv/svc_monitor.h>
#include <ipc/ipc.h>
#include <router/router.h>
#include <proc/sched.h>

static endpoint_t *memfd_ep = NULL;
static pid_t memfd_spawner = PID_MAX;
static bool memfd_active = false;

static void memfd_spawn_attach(process_t * tc)
{
    if (sched_get_pid() != memfd_spawner || memfd_ep == NULL)
        return;

    handle_t h = handle_alloc(&tc->handles, endpoint_object(memfd_ep),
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

    klogi("memfd: attached service endpoint to pid %ld\n",
          (int64_t) tc->pid);
}

bool memfd_server_start(void)
{
    memfd_ep = endpoint_create();
    if (memfd_ep == NULL)
        return false;

    const char *argv[] = { "memfd", NULL };

    memfd_spawner = sched_get_pid();
    sched_set_spawn_hook(memfd_spawn_attach);
    process_t *tc = sched_execve(DEFAULT_MEMFD_SVR, argv, NULL, "/");
    sched_set_spawn_hook(NULL);

    if (tc == NULL)
        return false;

    router_register(SVC_MEMFD, memfd_ep, tc->pid);
    svc_monitor_set(SVC_MEMFD, memfd_server_start, "memfd");
    memfd_active = true;
    klogi("memfd: server started and registered as SVC_MEMFD\n");
    return true;
}

bool memfd_server_active(void)
{
    return memfd_active;
}
