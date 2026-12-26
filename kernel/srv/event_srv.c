/**-----------------------------------------------------------------------------

 @file    event_srv.c
 @brief   Spawn the userspace eventfd server
 @details
 @verbatim

  Creates the service endpoint, spawns /bin/event and registers it with the
  router as SVC_EVENT. The server owns the eventfd counters and poll waiters.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <string.h>
#include <bootinfo.h>

#include <kconfig.h>
#include <lib/kmalloc.h>
#include <lib/klog.h>
#include <srv/event_srv.h>
#include <srv/svc_monitor.h>
#include <ipc/ipc.h>
#include <router/router.h>
#include <proc/sched.h>

static endpoint_t *event_ep = NULL;
static pid_t event_spawner = PID_MAX;
static bool event_active = false;

static void event_spawn_attach(process_t * tc)
{
    if (sched_get_pid() != event_spawner || event_ep == NULL)
        return;

    handle_t h = handle_alloc(&tc->handles, endpoint_object(event_ep),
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

    klogi("event: attached service endpoint to pid %ld\n",
          (int64_t) tc->pid);
}

bool event_server_start(void)
{
    event_ep = endpoint_create();
    if (event_ep == NULL)
        return false;

    const char *argv[] = { "event", NULL };

    event_spawner = sched_get_pid();
    sched_set_spawn_hook(event_spawn_attach);
    process_t *tc = sched_execve(DEFAULT_EVENT_SVR, argv, NULL, "/");
    sched_set_spawn_hook(NULL);

    if (tc == NULL)
        return false;

    router_register(SVC_EVENT, event_ep, tc->pid);
    svc_monitor_set(SVC_EVENT, event_server_start, "event");
    event_active = true;
    klogi("event: server started and registered as SVC_EVENT\n");
    return true;
}

bool event_server_active(void)
{
    return event_active;
}
