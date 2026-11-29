/**-----------------------------------------------------------------------------

 @file    net_srv.c
 @brief   Spawn the userspace network server
 @details
 @verbatim

  Creates the service endpoint, spawns /bin/net and registers it with the
  router as SVC_NET. The socket calls below forward to it, moving data through
  a memory object.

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
#include <mm/mm.h>
#include <mm/memobj.h>
#include <mm/ipc_buf.h>
#include <ipc/object.h>
#include <ipc/ipc.h>
#include <ipc/irq.h>
#include <router/router.h>
#include <srv/net_srv.h>
#include <srv/svc_monitor.h>
#include <fs/vfs.h>
#include <proc/sched.h>
#include <arch/x64/pci.h>
#include <arch/x64/idt.h>

#define NET_IO_BUF_SIZE     VFS_IO_BUF_SIZE

/* Where the NIC MMIO window is mapped in the network server's address space. */
#define NET_MMIO_VADDR      0x30000000UL
#define NET_DMA_VADDR       0x40000000UL
#define NET_DMA_SIZE        (256 * 1024)

static endpoint_t *net_ep = NULL;
static pid_t net_spawner = PID_MAX;
static bool net_active = false;

/* Grant the NIC's MMIO window to the server. Returns false when no supported
 * controller is present, in which case the server keeps only loopback. */
static bool net_grant_nic(process_t * tc, bootinfo_t * bi)
{
    pci_device_t dev;
    const uint16_t vendors[] = { 0x8086, 0x8086, 0x8086 };
    const uint16_t devices[] = { 0x10d3, 0x100e, 0x100f };
    bool found = false;

    for (uint64_t i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        if (pci_find(vendors[i], devices[i], &dev)) {
            found = true;
            break;
        }
    }
    if (!found)
        return false;

    uint32_t id = PCI_MAKE_ID(dev.bus, dev.device, dev.func);

    /* Bus master + memory space. */
    pci_outw(id, PCI_CONFIG_COMMAND, pci_inw(id, PCI_CONFIG_COMMAND) | 0x6);

    pci_bar_t bar;

    pci_get_bar(&bar, id, 0);
    if (bar.u.address == NULL || bar.size == 0)
        return false;

    vmm_map(tc->addrspace, NET_MMIO_VADDR, (uint64_t) bar.u.address,
            NUM_PAGES(bar.size), VMM_FLAGS_MMIO | VMM_FLAG_USER);

    bi->net_mmio_vaddr = NET_MMIO_VADDR;
    bi->net_mmio_size = bar.size;

    /* Contiguous DMA memory the server programs into the NIC rings. */
    void *dma = kmalloc_pages(NET_DMA_SIZE, __func__, __LINE__);

    if (dma != NULL) {
        uint64_t dma_phys = VIRT_TO_PHYS((uint64_t) dma);

        vmm_map(tc->addrspace, NET_DMA_VADDR, dma_phys,
                NUM_PAGES(NET_DMA_SIZE), VMM_FLAGS_DEFAULT | VMM_FLAG_USER);
        bi->net_dma_vaddr = NET_DMA_VADDR;
        bi->net_dma_phys = dma_phys;
        bi->net_dma_size = NET_DMA_SIZE;
        klogi("net: granted DMA 0x%lx (%ld bytes) at 0x%lx\n", dma_phys,
              (int64_t) NET_DMA_SIZE, (int64_t) NET_DMA_VADDR);
    }

    klogi("net: granted NIC %04x:%04x BAR0 0x%lx (%ld bytes) at 0x%lx\n",
          dev.vendor_id, dev.device_id, (uint64_t) bar.u.address, bar.size,
          NET_MMIO_VADDR);

    /* Route the NIC's interrupt line to the server. The driver unmasks its
     * interrupt; the kernel delivers an IRQ notification to the same endpoint
     * that carries the socket requests. */
    uint8_t irq = pci_inb(id, 0x3C);    /* PCI interrupt line */

    if (irq != 0 && irq != 0xff) {
        irq_obj_t *io = irq_create(irq);

        if (io != NULL) {
            irq_bind(io, net_ep);
            /* PCI INTx is active low. Use edge triggering: the e1000
             * deasserts when the driver reads ICR, so an edge per event
             * avoids a level storm before the server drains. */
            irq_route(irq, false, true);
            klogi("net: NIC IRQ %u routed to the server\n", irq);
        }
    }
    return true;
}

static void net_spawn_attach(process_t * tc)
{
    if (sched_get_pid() != net_spawner || net_ep == NULL)
        return;

    handle_t h = handle_alloc(&tc->handles, endpoint_object(net_ep),
                              HANDLE_RIGHT_RECV);
    if (h == HANDLE_INVALID)
        return;

    bootinfo_t *bi = kmalloc(sizeof(bootinfo_t));
    if (bi == NULL)
        return;

    memset(bi, 0, sizeof(bootinfo_t));
    bi->magic = BOOTINFO_MAGIC;
    bi->service_ep = h;

    net_grant_nic(tc, bi);

    tc->bootinfo = bi;

    klogi("net: attached service endpoint to pid %ld\n", (int64_t) tc->pid);
}

bool net_server_start(void)
{
    net_ep = endpoint_create();
    if (net_ep == NULL)
        return false;

    const char *argv[] = { "net", NULL };

    net_spawner = sched_get_pid();
    sched_set_spawn_hook(net_spawn_attach);
    process_t *tc = sched_execve(DEFAULT_NET_SVR, argv, NULL, "/");
    sched_set_spawn_hook(NULL);

    if (tc == NULL)
        return false;

    router_register(SVC_NET, net_ep, tc->pid);
    svc_monitor_set(SVC_NET, net_server_start, "net");
    net_active = true;
    klogi("net: server started and registered as SVC_NET\n");
    return true;
}

bool net_server_active(void)
{
    return net_active;
}

/* --- socket calls into the network server -------------------------------- */

/* Resolve a process fd to the network server's socket descriptor. */
static int64_t net_sockfd(int32_t fd, int32_t * out)
{
    vfs_node_desc_t *d = vfs_fd_to_desc(fd, __func__);

    if (d == NULL || d->svc != SVC_NET)
        return -1;
    *out = (int32_t) d->server_fd;
    return 0;
}

/* Close a socket on the server side, ignoring the result. */
static void net_close_server(int64_t sfd)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = NET_CLOSE;
    req.words[0] = (uint64_t) sfd;
    router_forward(SVC_NET, &req, &rep);
}

/* Register a server socket as a process fd. Returns the fd, or -1. */
static int64_t net_register(int64_t server_fd)
{
    int64_t fd = vfs_open_server_svc(server_fd, "", VFS_MODE_READWRITE, 0,
                                     SVC_NET);

    if (fd < 0)
        net_close_server(server_fd);
    return fd;
}

int64_t net_socket(int32_t domain, int32_t type, int32_t protocol)
{
    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = NET_SOCKET;
    req.words[0] = (uint64_t) domain;
    req.words[1] = (uint64_t) type;
    req.words[2] = (uint64_t) protocol;

    if (!router_forward(SVC_NET, &req, &rep) || (int64_t) rep.words[0] < 0)
        return -1;
    return net_register((int64_t) rep.words[1]);
}

int64_t net_bind(int32_t fd, uint32_t ip, uint16_t port)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_BIND;
    req.words[0] = (uint64_t) sock;
    req.words[1] = (uint64_t) ip;
    req.words[2] = (uint64_t) port;

    if (!router_forward(SVC_NET, &req, &rep))
        return -1;
    return (int64_t) rep.words[0];
}

/* Forward a unix socket path to the server in a memory object. */
static int64_t net_path_msg(int32_t fd, uint64_t tag, const char *path,
                            uint64_t len)
{
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;
    if (len > 107)
        len = 107;

    handle_t mh = 0;
    memobj_t *mo = memobj_alloc_handle(len + 1, &mh);

    if (mo == NULL)
        return -1;
    memobj_copy_in(mo, path, len, 0);
    ((char *) PHYS_TO_VIRT(memobj_page(mo, 0)))[len] = '\0';

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = tag;
    req.words[0] = (uint64_t) sock;
    req.words[1] = len;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    bool ok = (tag == NET_CONNECT_UNIX)
        ? router_forward_timeout(SVC_NET, &req, &rep, 30000)
        : router_forward(SVC_NET, &req, &rep);

    memobj_unref(mo);
    if (!ok)
        return -1;
    return (int64_t) rep.words[0];
}

int64_t net_bind_unix(int32_t fd, const char *path, uint64_t len)
{
    return net_path_msg(fd, NET_BIND_UNIX, path, len);
}

int64_t net_connect_unix(int32_t fd, const char *path, uint64_t len)
{
    return net_path_msg(fd, NET_CONNECT_UNIX, path, len);
}

int64_t net_peer(int32_t fd, int32_t *peer)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_PEER;
    req.words[0] = (uint64_t) sock;

    if (!router_forward(SVC_NET, &req, &rep))
        return -1;
    if ((int64_t) rep.words[0] < 0)
        return -1;
    *peer = (int32_t) rep.words[1];
    return 0;
}

int64_t net_self(int32_t fd, int32_t *self)
{
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;
    *self = sock;
    return 0;
}

static int64_t net_name(int32_t fd, uint64_t tag, uint32_t *ip,
                        uint16_t *port)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = tag;
    req.words[0] = (uint64_t) sock;

    if (!router_forward(SVC_NET, &req, &rep))
        return -1;
    if ((int64_t) rep.words[0] < 0)
        return (int64_t) rep.words[0];
    if (ip != NULL)
        *ip = (uint32_t) rep.words[1];
    if (port != NULL)
        *port = (uint16_t) rep.words[2];
    return 0;
}

int64_t net_getsockname(int32_t fd, uint32_t *ip, uint16_t *port)
{
    return net_name(fd, NET_GETSOCKNAME, ip, port);
}
int64_t net_getpeername(int32_t fd, uint32_t *ip, uint16_t *port)
{
    return net_name(fd, NET_GETPEERNAME, ip, port);
}

int64_t net_poll(int32_t fd, int32_t *readable, int32_t *writable)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_POLL;
    req.words[0] = (uint64_t) sock;

    if (!router_forward(SVC_NET, &req, &rep))
        return -1;
    if ((int64_t) rep.words[0] < 0)
        return (int64_t) rep.words[0];
    if (readable != NULL)
        *readable = (int32_t) rep.words[1];
    if (writable != NULL)
        *writable = (int32_t) rep.words[2];
    return 0;
}

/* Ask the network server to wake the key when the socket matches events. */
int64_t net_poll_register(int32_t fd, void *key, int32_t events)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_POLL_WAIT;
    req.words[0] = (uint64_t) sock;
    req.words[1] = (uint64_t) key;
    req.words[2] = (uint32_t) events;

    if (!router_forward(SVC_NET, &req, &rep))
        return -1;
    return (int64_t) rep.words[0];
}

int64_t net_setsockopt(int32_t fd, int32_t level, int32_t name, uint64_t value)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_SETOPT;
    req.words[0] = (uint64_t) sock;
    req.words[1] = (uint64_t) (int64_t) level;
    req.words[2] = (uint64_t) (int64_t) name;
    req.words[3] = value;

    if (!router_forward(SVC_NET, &req, &rep))
        return -1;
    return (int64_t) rep.words[0];
}

int64_t net_getsockopt(int32_t fd, int32_t level, int32_t name,
                       uint64_t * value)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_GETOPT;
    req.words[0] = (uint64_t) sock;
    req.words[1] = (uint64_t) (int64_t) level;
    req.words[2] = (uint64_t) (int64_t) name;

    if (!router_forward(SVC_NET, &req, &rep))
        return -1;
    if ((int64_t) rep.words[0] < 0)
        return (int64_t) rep.words[0];
    if (value != NULL)
        *value = rep.words[1];
    return 0;
}

int64_t net_resolve(const char *name, uint32_t * ip)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    uint64_t len = strlen(name);

    if (len == 0 || len > 40)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_RESOLVE;
    req.words[0] = len;
    memcpy(&req.words[1], name, len);

    if (!router_forward_timeout(SVC_NET, &req, &rep, 10000))
        return -1;
    if ((int64_t) rep.words[0] < 0)
        return (int64_t) rep.words[0];
    if (ip != NULL)
        *ip = (uint32_t) rep.words[1];
    return 0;
}


int64_t net_connect(int32_t fd, uint32_t ip, uint16_t port)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_CONNECT;
    req.words[0] = (uint64_t) sock;
    req.words[1] = (uint64_t) ip;
    req.words[2] = (uint64_t) port;

    if (!router_forward_timeout(SVC_NET, &req, &rep, 30 * 1000))
        return -1;
    return (int64_t) rep.words[0];
}

int64_t net_listen(int32_t fd, int32_t backlog)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_LISTEN;
    req.words[0] = (uint64_t) sock;
    req.words[1] = (uint64_t) backlog;

    if (!router_forward(SVC_NET, &req, &rep))
        return -1;
    return (int64_t) rep.words[0];
}

int64_t net_accept(int32_t fd)
{
    ipc_msg_t req;
    ipc_msg_t rep;
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    memset(&req, 0, sizeof(req));
    req.tag = NET_ACCEPT;
    req.words[0] = (uint64_t) sock;

    if (!router_forward_timeout(SVC_NET, &req, &rep, -1)
        || (int64_t) rep.words[0] < 0)
        return -1;
    return net_register((int64_t) rep.words[1]);
}

int64_t net_sendto(int32_t fd, uint32_t ip, uint16_t port, const void *buf,
                   uint64_t len)
{
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    if (len > NET_IO_BUF_SIZE)
        len = NET_IO_BUF_SIZE;

    handle_t mh = 0;
    memobj_t *mo = NULL;

    if (len > 0) {
        mo = memobj_alloc_handle(len, &mh);
        if (mo == NULL)
            return -1;
        memobj_copy_in(mo, buf, len, 0);
    }

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = NET_SENDTO;
    req.words[0] = (uint64_t) sock;
    req.words[1] = (uint64_t) ip;
    req.words[2] = (uint64_t) port;
    req.words[3] = len;
    if (mo != NULL) {
        req.xfer[0] = mh;
        req.xfer_count = 1;
    }

    if (!router_forward(SVC_NET, &req, &rep)) {
        if (mo != NULL)
            memobj_unref(mo);
        return -5;              /* -EIO */
    }

    int64_t code = (int64_t) rep.words[0];

    if (mo != NULL)
        memobj_unref(mo);
    if (code < 0)
        return code;
    return (int64_t) rep.words[1];
}

int64_t net_recvfrom(int32_t fd, void *buf, uint64_t len, uint32_t *ip,
                     uint16_t *port)
{
    int32_t sock = 0;

    if (net_sockfd(fd, &sock) != 0)
        return -1;

    if (len > NET_IO_BUF_SIZE)
        len = NET_IO_BUF_SIZE;

    handle_t mh = 0;
    memobj_t *mo = memobj_alloc_handle(len ? len : 1, &mh);

    if (mo == NULL)
        return -1;

    ipc_msg_t req;
    ipc_msg_t rep;

    memset(&req, 0, sizeof(req));
    req.tag = NET_RECVFROM;
    req.words[0] = (uint64_t) sock;
    req.words[1] = len;
    req.xfer[0] = mh;
    req.xfer_count = 1;

    if (!router_forward_timeout(SVC_NET, &req, &rep, -1)) {
        memobj_unref(mo);
        return -1;
    }
    if ((int64_t) rep.words[0] < 0) {
        int64_t rc = (int64_t) rep.words[0];

        memobj_unref(mo);
        return rc;              /* keep the server errno, e.g. -EAGAIN */
    }

    int64_t n = (int64_t) rep.words[1];

    if (n > (int64_t) len)
        n = len;
    if (n > 0)
        memobj_copy_out(mo, buf, (uint64_t) n, 0);
    if (ip != NULL)
        *ip = (uint32_t) rep.words[2];
    if (port != NULL)
        *port = (uint16_t) rep.words[3];

    memobj_unref(mo);
    return n;
}

int64_t net_close(int32_t fd)
{
    return vfs_close(fd);
}
