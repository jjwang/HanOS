/**-----------------------------------------------------------------------------

 @file    signalfd_srv.c
 @brief   Spawn the userspace signalfd server
 @details
 @verbatim

  Creates the service endpoint, spawns /bin/signalfd and registers it with the
  router as SVC_SIGNALFD. The server owns the descriptor masks and references;
  the kernel keeps the queued signal state.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdint.h>
#include <string.h>
#include <bootinfo.h>

#include <kconfig.h>
#include <lib/kmalloc.h>
#include <lib/klog.h>
#include <srv/signalfd_srv.h>
#include <srv/svc_monitor.h>
#include <ipc/ipc.h>
#include <router/router.h>
#include <proc/sched.h>

static endpoint_t *signalfd_ep = NULL;
static pid_t signalfd_spawner = PID_MAX;
static bool signalfd_active = false;

static void signalfd_spawn_attach(process_t * tc)
{
    if (sched_get_pid() != signalfd_spawner || signalfd_ep == NULL)
        return;

    handle_t h = handle_alloc(&tc->handles, endpoint_object(signalfd_ep),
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

    klogi("signalfd: attached service endpoint to pid %ld\n",
          (int64_t) tc->pid);
}

bool signalfd_server_start(void)
{
    signalfd_ep = endpoint_create();
    if (signalfd_ep == NULL)
        return false;

    const char *argv[] = { "signalfd", NULL };

    signalfd_spawner = sched_get_pid();
    sched_set_spawn_hook(signalfd_spawn_attach);
    process_t *tc = sched_execve(DEFAULT_SIGNALFD_SVR, argv, NULL, "/");
    sched_set_spawn_hook(NULL);

    if (tc == NULL)
        return false;

    router_register(SVC_SIGNALFD, signalfd_ep, tc->pid);
    svc_monitor_set(SVC_SIGNALFD, signalfd_server_start, "signalfd");
    signalfd_active = true;
    klogi("signalfd: server started and registered as SVC_SIGNALFD\n");
    return true;
}

bool signalfd_server_active(void)
{
    return signalfd_active;
}
