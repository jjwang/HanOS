/**-----------------------------------------------------------------------------

 @file    net.c
 @brief   Userspace network server

 @details
 @verbatim

   Owns the network stack. This first cut serves AF_INET datagram sockets and
   loops traffic back inside the server: a datagram sent to the loopback
   address is delivered to the socket bound to that ip and port. A recvfrom
   with no data is held and answered when a datagram arrives.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>

#include <bootinfo.h>
#include <protocol.h>
#include <string.h>
#include <sysfunc.h>
#include <time.h>

#define NET_BUF_ADDR    0x20000000
#define NET_MAX_SOCKS   8
#define NET_RBUF        1024

/* TCP reliability limits. */
#define TCP_MSS         1400
#define TCP_SNDQ        4       /* unacknowledged segments kept for retransmit */
#define TCP_OOO         4       /* out-of-order segments held */
#define TCP_RTO_MS      500
#define TCP_RTO_MAX_MS  4000
#define TCP_MAX_RETRY   8
#define TCP_TIME_WAIT_MS 2000

#define TCP_CLOSED      0
#define TCP_SYN_SENT    1
#define TCP_ESTABLISHED 2
#define TCP_FIN_WAIT1   3
#define TCP_FIN_WAIT2   4
#define TCP_CLOSE_WAIT  5
#define TCP_LAST_ACK    6
#define TCP_TIME_WAIT   7

/**
 * @brief One unacknowledged outgoing segment
 */
typedef struct {
    bool used;
    bool syn;                   /* consumes one sequence number */
    bool fin;
    uint8_t flags;
    uint8_t retries;
    uint32_t seq;
    uint32_t time;
    uint16_t len;
    uint8_t data[TCP_MSS];
} tcp_seg_t;

/**
 * @brief One out-of-order incoming segment
 */
typedef struct {
    bool used;
    uint32_t seq;
    uint16_t len;
    uint8_t data[TCP_MSS];
} tcp_ooo_t;

/**
 * @brief A datagram socket and its receive queue
 */
typedef struct {
    bool used;
    int32_t refs;               /* open file table references */
    bool bound;
    bool stream;                /* SOCK_STREAM (TCP) when true */
    uint32_t ip;
    uint16_t port;
    uint8_t rbuf[NET_RBUF];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t src_ip;
    uint16_t src_port;
    int64_t wait_reply;
    int64_t wait_memh;
    uint32_t wait_len;
    /* TCP state. */
    int32_t tstate;
    uint32_t snd_nxt;
    uint32_t snd_una;
    uint32_t rcv_nxt;
    uint32_t peer_ip;
    uint16_t peer_port;
    tcp_seg_t sndq[TCP_SNDQ];
    tcp_ooo_t ooo[TCP_OOO];
    uint32_t rto;
    uint32_t close_time;
    bool need_win_update;
    bool got_ack;
    bool got_fin;
    /* Socket options. */
    bool reuseaddr;
    bool nonblock;
    uint32_t rcvtimeo_ms;
    uint32_t wait_deadline;
    bool listening;
    int32_t accept_pending;         /* completed connection fd, or 0 */
    int64_t acc_wait_reply;     /* deferred accept reply endpoint */
    /* AF_UNIX stream state. */
    bool unix_stream;
    char upath[108];
    int32_t peer;               /* peer socket fd, 0 when none */
    bool peer_closed;
} net_sock_t;

static net_sock_t *sock_get(int32_t fd);

static net_sock_t socks[NET_MAX_SOCKS];
static bootinfo_t bi;
static bool msg_deferred;

/** @brief A poll waiter on a socket */
typedef struct {
    bool used;
    int32_t sock;
    int32_t events;
    uint64_t key;
} net_poll_t;

static net_poll_t poll_waits[NET_MAX_SOCKS];

static void net_wake_pollers(void)
{
    for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
        bool readable, writable;
        int32_t idx;
        net_sock_t *s;

        if (!poll_waits[i].used)
            continue;

        idx = poll_waits[i].sock;
        if (idx < 1 || idx > NET_MAX_SOCKS || !socks[idx - 1].used) {
            poll_waits[i].used = false;
            continue;
        }

        s = &socks[idx - 1];
        readable = (s->count > 0)
            || (s->accept_pending > 0)
            || (s->stream && s->got_fin)
            || (s->unix_stream && s->peer_closed);
        if (s->unix_stream) {
            net_sock_t *p = (s->peer > 0) ? sock_get(s->peer) : NULL;

            writable = s->listening || (p != NULL && p->count < NET_RBUF);
        } else {
            writable = s->stream ? (s->tstate == TCP_ESTABLISHED) : true;
        }

        if ((readable && (poll_waits[i].events & POLLIN_BIT))
            || (writable && (poll_waits[i].events & POLLOUT_BIT))) {
            sys_poll_wake(poll_waits[i].key);
            poll_waits[i].used = false;
        }
    }
}

/* --- e1000e NIC driver (polling) ----------------------------------------- */

#define E1000_CTRL      0x0000
#define E1000_STATUS    0x0008
#define E1000_CTRL_EXT  0x0018
#define E1000_ICR       0x00C0
#define E1000_IMS       0x00D0
#define E1000_IMC       0x00D8
#define E1000_RCTL      0x0100
#define E1000_TCTL      0x0400
#define E1000_TIPG      0x0410
#define E1000_RDBAL     0x2800
#define E1000_RDBAH     0x2804
#define E1000_RDLEN     0x2808
#define E1000_RDH       0x2810
#define E1000_RDT       0x2818
#define E1000_TDBAL     0x3800
#define E1000_TDBAH     0x3804
#define E1000_TDLEN     0x3808
#define E1000_TDH       0x3810
#define E1000_TDT       0x3818
#define E1000_RAL0      0x5400
#define E1000_RAH0      0x5404

#define E1000_CTRL_RST  0x04000000U
#define E1000_RCTL_EN   0x00000002U
#define E1000_RCTL_UPE  0x00000008U
#define E1000_RCTL_BAM  0x00008000U
#define E1000_TCTL_EN   0x00000002U
#define E1000_TCTL_PSP  0x00000008U
#define E1000_TCTL_VAL  0x0004010AU

#define RX_COUNT        32
#define TX_COUNT        32
#define NIC_BUF         2048

typedef struct[[gnu::packed]] {
    uint64_t addr;
    uint16_t length;
    uint16_t csum;
    uint8_t status;
    uint8_t errors;
    uint16_t special;
} nic_rx_desc_t;

typedef struct[[gnu::packed]] {
    uint64_t addr;
    uint16_t length;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t special;
} nic_tx_desc_t;

typedef struct[[gnu::packed]] {
    uint8_t dst[6];
    uint8_t src[6];
    uint16_t type;
} eth_hdr_t;

typedef struct[[gnu::packed]] {
    uint8_t ver_ihl;
    uint8_t tos;
    uint16_t tot_len;
    uint16_t id;
    uint16_t frag;
    uint8_t ttl;
    uint8_t proto;
    uint16_t csum;
    uint32_t src;
    uint32_t dst;
} ip_hdr_t;

typedef struct[[gnu::packed]] {
    uint8_t type;
    uint8_t code;
    uint16_t csum;
    uint16_t id;
    uint16_t seq;
} icmp_hdr_t;

typedef struct[[gnu::packed]] {
    uint16_t htype;
    uint16_t ptype;
    uint8_t hlen;
    uint8_t plen;
    uint16_t op;
    uint8_t sha[6];
    uint32_t spa;
    uint8_t tha[6];
    uint32_t tpa;
} arp_hdr_t;

typedef struct[[gnu::packed]] {
    uint16_t src;
    uint16_t dst;
    uint16_t len;
    uint16_t csum;
} udp_hdr_t;

typedef struct[[gnu::packed]] {
    uint16_t src;
    uint16_t dst;
    uint32_t seq;
    uint32_t ack;
    uint8_t off;
    uint8_t flags;
    uint16_t win;
    uint16_t csum;
    uint16_t urg;
} tcp_hdr_t;

#define TCP_FIN     0x01
#define TCP_SYN     0x02
#define TCP_RST     0x04
#define TCP_PSH     0x08
#define TCP_ACK     0x10

#define ARP_CACHE_N 8

/** @brief One ARP cache entry */
typedef struct {
    bool used;
    uint32_t ip;
    uint8_t mac[6];
} arp_entry_t;

static arp_entry_t arp_cache[ARP_CACHE_N];
static uint16_t ip_id;
static uint32_t icmp_last_seq;
static bool icmp_got_reply;


#define DMA_VADDR       0x40000000
#define DMA_SIZE        (RX_COUNT * 16 + TX_COUNT * 16 \
                         + RX_COUNT * NIC_BUF + TX_COUNT * NIC_BUF)
/* Defaults used when DHCP does not answer. */
#define DEFAULT_MY_IP   0x0a00020fU     /* 10.0.2.15 */
#define DEFAULT_GW_IP   0x0a000202U     /* 10.0.2.2 */
#define DEFAULT_DNS_IP  0x0a000203U     /* 10.0.2.3 */

static uint32_t my_ip = DEFAULT_MY_IP;
static uint32_t gw_ip = DEFAULT_GW_IP;
static uint32_t dns_ip = DEFAULT_DNS_IP;

static volatile uint32_t *nic;
static uint8_t *dma;
static uint64_t dma_phys;
static nic_rx_desc_t *rx_ring;
static nic_tx_desc_t *tx_ring;
static uint8_t *rx_bufs;
static uint8_t *tx_bufs;
static uint64_t rx_ring_phys;
static uint64_t tx_ring_phys;
static uint64_t rx_bufs_phys;
static uint64_t tx_bufs_phys;
static uint32_t rx_cur;
static uint32_t tx_cur;
static uint8_t mac[6];
static bool nic_ok;

static void net_log(const char *s)
{
    sys_serial_write(s, strlen(s));
}

static void nic_barrier(void)
{
    asm volatile ("mfence" ::: "memory");
}

/* Approximate a short delay while polling for a host round trip. */
static void net_delay(void)
{
    for (volatile uint32_t i = 0; i < 1000000; i++)
        ;
}

static void nic_write(uint32_t reg, uint32_t val)
{
    nic[reg / 4] = val;
}

static uint32_t nic_read(uint32_t reg)
{
    return nic[reg / 4];
}

static uint16_t ntohs(uint16_t v)
{
    return (uint16_t) ((v >> 8) | (v << 8));
}

static uint32_t ntohl(uint32_t v)
{
    return ((v & 0xffU) << 24) | ((v & 0xff00U) << 8)
        | ((v >> 8) & 0xff00U) | ((v >> 24) & 0xffU);
}

static uint16_t inet_csum(const void *data, uint32_t len)
{
    const uint8_t *p = data;
    uint32_t sum = 0;

    while (len > 1) {
        sum += (uint16_t) ((p[0] << 8) | p[1]);
        p += 2;
        len -= 2;
    }
    if (len != 0)
        sum += (uint16_t) (p[0] << 8);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t) (~sum);
}

static uint32_t csum_add(uint32_t sum, const void *data, uint32_t len)
{
    const uint8_t *p = data;

    while (len > 1) {
        sum += (uint16_t) ((p[0] << 8) | p[1]);
        p += 2;
        len -= 2;
    }
    if (len != 0)
        sum += (uint16_t) (p[0] << 8);
    return sum;
}

static uint16_t csum_finish(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t) (~sum);
}

/* The IPv4 header checksum is valid when the sum over the header, including
 * the checksum field, is zero. */
static bool ip_checksum_ok(const ip_hdr_t * ip4, uint32_t ihl)
{
    return csum_finish(csum_add(0, ip4, ihl)) == 0;
}

/* Validate a TCP or UDP checksum over the pseudo-header and the segment. */
static bool l4_checksum_ok(const ip_hdr_t * ip4, const uint8_t * seg,
                           uint32_t seglen)
{
    uint8_t ph[12];
    uint32_t sum;

    memcpy(ph, &ip4->src, 4);
    memcpy(ph + 4, &ip4->dst, 4);
    ph[8] = 0;
    ph[9] = ip4->proto;
    ph[10] = (uint8_t) (seglen >> 8);
    ph[11] = (uint8_t) seglen;

    sum = csum_add(0, ph, 12);
    sum = csum_add(sum, seg, seglen);
    return csum_finish(sum) == 0;
}

static bool nic_send(const uint8_t *pkt, uint32_t len)
{
    nic_tx_desc_t *d = &tx_ring[tx_cur];
    uint8_t *buf = tx_bufs + tx_cur * NIC_BUF;
    uint32_t flen = (len < 60) ? 60 : len;      /* Ethernet minimum */

    if (!(d->status & 0x1))
        return false;

    memcpy(buf, pkt, len);
    if (flen > len)
        memset(buf + len, 0, flen - len);
    d->addr = tx_bufs_phys + tx_cur * NIC_BUF;
    d->length = (uint16_t) flen;
    d->cmd = 0x0b;              /* EOP | IFCS | RS */
    d->status = 0;
    tx_cur = (tx_cur + 1) % TX_COUNT;
    nic_barrier();
    nic_write(E1000_TDT, tx_cur);
    return true;
}

static int32_t nic_poll(uint8_t *out)
{
    nic_rx_desc_t *d = &rx_ring[rx_cur];

    if (!(d->status & 0x1))
        return 0;

    uint32_t len = d->length;

    if (len > NIC_BUF)
        len = NIC_BUF;
    memcpy(out, rx_bufs + rx_cur * NIC_BUF, len);
    d->status = 0;
    nic_barrier();
    nic_write(E1000_RDT, rx_cur);
    rx_cur = (rx_cur + 1) % RX_COUNT;
    return (int32_t) len;
}

static bool nic_init(void)
{
    if (bi.net_mmio_vaddr == 0 || bi.net_mmio_size == 0)
        return false;

    nic = (volatile uint32_t *) (uint64_t) bi.net_mmio_vaddr;

    if (bi.net_dma_vaddr == 0 || bi.net_dma_size < DMA_SIZE)
        return false;
    dma = (uint8_t *) (uint64_t) bi.net_dma_vaddr;
    dma_phys = bi.net_dma_phys;
    memset(dma, 0, DMA_SIZE);

    uint64_t off = 0;

    rx_ring = (nic_rx_desc_t *) dma;
    rx_ring_phys = dma_phys + off;
    off += RX_COUNT * 16;
    tx_ring = (nic_tx_desc_t *) (dma + off);
    tx_ring_phys = dma_phys + off;
    off += TX_COUNT * 16;
    rx_bufs = dma + off;
    rx_bufs_phys = dma_phys + off;
    off += RX_COUNT * NIC_BUF;
    tx_bufs = dma + off;
    tx_bufs_phys = dma_phys + off;

    for (int32_t i = 0; i < RX_COUNT; i++) {
        rx_ring[i].addr = rx_bufs_phys + i * NIC_BUF;
        rx_ring[i].status = 0;
    }
    for (int32_t i = 0; i < TX_COUNT; i++) {
        tx_ring[i].addr = tx_bufs_phys + i * NIC_BUF;
        tx_ring[i].status = 0x1;        /* free */
    }

    nic_write(E1000_IMC, 0xffffffffU);  /* no interrupts, poll */
    nic_write(E1000_CTRL, nic_read(E1000_CTRL) | E1000_CTRL_RST);
    for (int32_t i = 0; i < 100000 && (nic_read(E1000_CTRL) & E1000_CTRL_RST); i++)
        ;

    /* Set Link Up so the MAC will transmit. */
    nic_write(E1000_CTRL, nic_read(E1000_CTRL) | 0x00000040U);

    uint32_t ral = nic_read(E1000_RAL0);
    uint32_t rah = nic_read(E1000_RAH0);

    mac[0] = ral & 0xff;
    mac[1] = (ral >> 8) & 0xff;
    mac[2] = (ral >> 16) & 0xff;
    mac[3] = (ral >> 24) & 0xff;
    mac[4] = rah & 0xff;
    mac[5] = (rah >> 8) & 0xff;

    /* Rings. */
    nic_write(E1000_RDBAL, (uint32_t) rx_ring_phys);
    nic_write(E1000_RDBAH, (uint32_t) (rx_ring_phys >> 32));
    nic_write(E1000_RDLEN, RX_COUNT * 16);
    nic_write(E1000_RDH, 0);
    nic_write(E1000_RDT, RX_COUNT - 1);

    nic_write(E1000_TDBAL, (uint32_t) tx_ring_phys);
    nic_write(E1000_TDBAH, (uint32_t) (tx_ring_phys >> 32));
    nic_write(E1000_TDLEN, TX_COUNT * 16);
    nic_write(E1000_TDH, 0);
    nic_write(E1000_TDT, 0);

    nic_write(E1000_TIPG, 0x0060200aU);
    nic_write(E1000_RCTL, E1000_RCTL_EN | E1000_RCTL_UPE | E1000_RCTL_BAM
              | 0x04000000U);   /* SECRC: strip the FCS */
    nic_write(E1000_TCTL, E1000_TCTL_VAL);

    /* Drain any stale cause, then unmask the receive interrupts: receive
     * timer and minimum threshold. The kernel relays the line as an IRQ
     * notification. */
    nic_read(E1000_ICR);
    nic_write(E1000_IMS, (1u << 7) | (1u << 4));        /* RXT0 | RXDMT0 */

    rx_cur = 0;
    tx_cur = 0;
    nic_ok = true;
    return true;
}

static void net_rx_frame(uint8_t * pkt, int32_t n);
static bool ip_send(uint32_t dst, uint8_t proto, const uint8_t * payload,
                    uint32_t plen);

/* --- DHCP client --------------------------------------------------------- */

#define DHCP_MAGIC      0x63825363U
#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68

static uint32_t dhcp_xid;

/* Build a DHCP message (BOOTP header plus options). Returns the length. */
static uint32_t dhcp_build(uint8_t * b, uint8_t msg_type, uint32_t requested,
                           uint32_t server)
{
    uint32_t xid = ntohl(dhcp_xid);
    uint32_t req = ntohl(requested);
    uint32_t srv = ntohl(server);
    uint32_t cookie = ntohl(DHCP_MAGIC);
    uint8_t *o;

    memset(b, 0, 300);
    b[0] = 1;                   /* BOOTREQUEST */
    b[1] = 1;                   /* Ethernet */
    b[2] = 6;                   /* hardware length */
    memcpy(b + 4, &xid, 4);
    b[10] = 0x80;               /* broadcast flag */
    memcpy(b + 28, mac, 6);     /* client hardware address */
    memcpy(b + 236, &cookie, 4);

    o = b + 240;
    *o++ = 53;                  /* DHCP message type */
    *o++ = 1;
    *o++ = msg_type;
    if (requested != 0) {
        *o++ = 50;              /* requested IP */
        *o++ = 4;
        memcpy(o, &req, 4);
        o += 4;
    }
    if (server != 0) {
        *o++ = 54;              /* server identifier */
        *o++ = 4;
        memcpy(o, &srv, 4);
        o += 4;
    }
    *o++ = 55;                  /* parameter request list */
    *o++ = 4;
    *o++ = 1;                   /* subnet mask */
    *o++ = 3;                   /* router */
    *o++ = 6;                   /* DNS */
    *o++ = 15;                  /* domain name */
    *o++ = 255;
    return (uint32_t) (o - b);
}

/* Send a DHCP message from 0.0.0.0:68 to 255.255.255.255:67. */
static bool dhcp_send(const uint8_t * payload, uint32_t plen)
{
    uint8_t pkt[14 + 20 + 8 + 300];
    eth_hdr_t *e = (eth_hdr_t *) pkt;
    ip_hdr_t *ip4 = (ip_hdr_t *) (pkt + 14);
    udp_hdr_t *u = (udp_hdr_t *) (pkt + 34);

    if (plen > 300)
        plen = 300;

    memset(e->dst, 0xff, 6);
    memcpy(e->src, mac, 6);
    e->type = ntohs(0x0800);
    ip4->ver_ihl = 0x45;
    ip4->tos = 0;
    ip4->tot_len = ntohs((uint16_t) (20 + 8 + plen));
    ip4->id = ntohs(++ip_id);
    ip4->frag = 0;
    ip4->ttl = 64;
    ip4->proto = 17;
    ip4->src = 0;
    ip4->dst = 0xffffffffU;
    ip4->csum = 0;
    ip4->csum = ntohs(inet_csum(ip4, 20));
    u->src = ntohs(DHCP_CLIENT_PORT);
    u->dst = ntohs(DHCP_SERVER_PORT);
    u->len = ntohs((uint16_t) (8 + plen));
    u->csum = 0;
    memcpy(pkt + 42, payload, plen);
    nic_barrier();
    return nic_send(pkt, 14 + 20 + 8 + plen);
}

/* Return the next frame addressed to the DHCP client port, or 0. */
static int32_t dhcp_recv(uint8_t * frame)
{
    uint8_t rx[NIC_BUF];
    int32_t n = nic_poll(rx);

    if (n < 42)
        return 0;

    const eth_hdr_t *e = (const eth_hdr_t *) rx;
    const ip_hdr_t *ip4 = (const ip_hdr_t *) (rx + 14);
    const udp_hdr_t *u = (const udp_hdr_t *) (rx + 34);

    if (ntohs(e->type) != 0x0800 || ip4->proto != 17
        || ntohs(u->dst) != DHCP_CLIENT_PORT)
        return 0;

    memcpy(frame, rx, n);
    return n;
}

/* Parse a DHCP reply. Returns the message type, or 0. */
static uint8_t dhcp_parse(const uint8_t * frame, int32_t n, uint32_t * yiaddr,
                          uint32_t * mask, uint32_t * router, uint32_t * dns,
                          uint32_t * server)
{
    if (n < 42 + 240)
        return 0;

    const ip_hdr_t *ip4 = (const ip_hdr_t *) (frame + 14);
    const uint8_t *b = frame + 42;
    uint32_t xid = ntohl(dhcp_xid);
    uint32_t cookie;
    int32_t iptot = ntohs(ip4->tot_len);
    const uint8_t *o;
    const uint8_t *end;
    uint8_t type = 0;

    if (b[0] != 2 || memcmp(b + 4, &xid, 4) != 0 || memcmp(b + 28, mac, 6) != 0)
        return 0;

    memcpy(&cookie, b + 236, 4);
    if (ntohl(cookie) != DHCP_MAGIC)
        return 0;

    memcpy(yiaddr, b + 16, 4);
    *yiaddr = ntohl(*yiaddr);
    memcpy(server, b + 20, 4);  /* siaddr */
    *server = ntohl(*server);

    o = b + 240;
    if (14 + iptot < n)
        end = frame + 14 + iptot;
    else
        end = frame + n;

    while (o < end) {
        uint8_t opt = *o++;
        uint8_t len;

        if (opt == 0)
            continue;
        if (opt == 255)
            break;
        if (o >= end)
            break;
        len = *o++;
        if (o + len > end)
            break;

        if (opt == 53 && len >= 1) {
            type = o[0];
        } else if (opt == 1 && len >= 4) {
            memcpy(mask, o, 4);
            *mask = ntohl(*mask);
        } else if (opt == 3 && len >= 4) {
            memcpy(router, o, 4);
            *router = ntohl(*router);
        } else if (opt == 6 && len >= 4) {
            memcpy(dns, o, 4);
            *dns = ntohl(*dns);
        }
        o += len;
    }
    return type;
}

/* Obtain the address, gateway and DNS server. Keeps the defaults on failure. */
static bool dhcp_acquire(void)
{
    uint8_t b[300];
    uint8_t frame[NIC_BUF];
    uint32_t yiaddr = 0, mask = 0, router = 0, dns = 0, server = 0;
    uint8_t type = 0;

    dhcp_xid = 0x48414e4fU;     /* "HANO" */

    dhcp_send(b, dhcp_build(b, 1, 0, 0));       /* DISCOVER */

    for (int32_t t = 0; t < 2000 && yiaddr == 0; t++) {
        int32_t n = dhcp_recv(frame);

        if (n > 0
            && (type = dhcp_parse(frame, n, &yiaddr, &mask, &router, &dns,
                                  &server)) == 2)
            break;
        net_delay();
    }
    if (yiaddr == 0) {
        net_log("net: DHCP no offer\n");
        return false;
    }

    dhcp_send(b, dhcp_build(b, 3, yiaddr, server));     /* REQUEST */

    for (int32_t t = 0; t < 2000; t++) {
        int32_t n = dhcp_recv(frame);

        if (n > 0
            && dhcp_parse(frame, n, &yiaddr, &mask, &router, &dns, &server) == 5)
            break;
        net_delay();
    }

    if (yiaddr != 0)
        my_ip = yiaddr;
    if (router != 0)
        gw_ip = router;
    if (dns != 0)
        dns_ip = dns;

    net_log("net: DHCP address acquired\n");
    return true;
}

static void arp_store(uint32_t ip, const uint8_t * m)
{
    for (int32_t i = 0; i < ARP_CACHE_N; i++) {
        if (arp_cache[i].used && arp_cache[i].ip == ip) {
            memcpy(arp_cache[i].mac, m, 6);
            return;
        }
    }
    for (int32_t i = 0; i < ARP_CACHE_N; i++) {
        if (!arp_cache[i].used) {
            arp_cache[i].used = true;
            arp_cache[i].ip = ip;
            memcpy(arp_cache[i].mac, m, 6);
            return;
        }
    }
}

static bool arp_lookup(uint32_t ip, uint8_t * out)
{
    for (int32_t i = 0; i < ARP_CACHE_N; i++) {
        if (arp_cache[i].used && arp_cache[i].ip == ip) {
            memcpy(out, arp_cache[i].mac, 6);
            return true;
        }
    }
    return false;
}

/* Drain the RX ring and dispatch each frame. Bounded so a retransmit storm
 * cannot starve the request loop. */
static void net_poll_once(void)
{
    uint8_t rx[NIC_BUF];

    if (!nic_ok)
        return;

    /* Reading ICR clears the interrupt cause and deasserts the line. */
    nic_read(E1000_ICR);

    for (int32_t i = 0; i < 16; i++) {
        int32_t n = nic_poll(rx);

        if (n <= 0)
            break;
        net_rx_frame(rx, n);
    }
}

static bool arp_resolve(uint32_t ip, uint8_t * out)
{
    if (arp_lookup(ip, out))
        return true;

    uint8_t pkt[64];
    eth_hdr_t *e = (eth_hdr_t *) pkt;
    arp_hdr_t *a = (arp_hdr_t *) (pkt + 14);

    memset(pkt, 0, sizeof(pkt));
    memset(e->dst, 0xff, 6);
    memcpy(e->src, mac, 6);
    e->type = ntohs(0x0806);
    a->htype = ntohs(1);
    a->ptype = ntohs(0x0800);
    a->hlen = 6;
    a->plen = 4;
    a->op = ntohs(1);
    memcpy(a->sha, mac, 6);
    a->spa = ntohl(my_ip);
    a->tpa = ntohl(ip);

    if (!nic_send(pkt, 14 + sizeof(arp_hdr_t)))
        return false;

    for (int32_t i = 0; i < 4000000; i++) {
        net_poll_once();
        if (arp_lookup(ip, out))
            return true;
    }
    return false;
}

static bool icmp_ping(uint32_t ip, uint16_t seq)
{
    uint8_t seg[64];
    const char *payload = "hanos-ping";
    uint32_t plen = strlen(payload);
    uint32_t icmp_len = sizeof(icmp_hdr_t) + plen;
    icmp_hdr_t *ic = (icmp_hdr_t *) seg;

    ic->type = 8;
    ic->code = 0;
    ic->id = ntohs(0x1234);
    ic->seq = ntohs(seq);
    memcpy(seg + sizeof(icmp_hdr_t), payload, plen);
    ic->csum = 0;
    ic->csum = ntohs(inet_csum(ic, icmp_len));

    icmp_got_reply = false;
    if (!ip_send(ip, 1, seg, icmp_len))
        return false;

    for (int32_t i = 0; i < 4000000; i++) {
        net_poll_once();
        if (icmp_got_reply && icmp_last_seq == seq)
            return true;
    }
    return false;
}

static void nic_selftest(void)
{
    if (!nic_ok) {
        net_log("net: no NIC (loopback only)\n");
        return;
    }

    net_log("net: NIC up\n");

    uint8_t gw_mac[6];

    if (!arp_resolve(gw_ip, gw_mac)) {
        net_log("net: ARP gateway FAIL\n");
        return;
    }
    net_log("net: ARP gateway ok\n");

    if (icmp_ping(gw_ip, 1))
        net_log("net: ping 10.0.2.2 ok\n");
    else
        net_log("net: ping 10.0.2.2 FAIL\n");
}

static net_sock_t *sock_get(int32_t fd)
{
    if (fd < 1 || fd > NET_MAX_SOCKS || !socks[fd - 1].used)
        return NULL;
    return &socks[fd - 1];
}

static int32_t sock_alloc(void)
{
    for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
        if (socks[i].used)
            continue;
        memset(&socks[i], 0, sizeof(socks[i]));
        socks[i].used = true;
        socks[i].refs = 1;
        return i + 1;
    }
    return -1;
}

static bool is_loopback(uint32_t ip)
{
    return ip == 0 || ip == NET_IP_LOOPBACK;
}

static bool addr_match(const net_sock_t * s, uint32_t ip, uint16_t port)
{
    if (!s->used || !s->bound || s->port != port)
        return false;
    return s->ip == ip || s->ip == 0 || ip == 0;
}

/* Copy n bytes out of the socket queue into a mapped buffer. */
static uint32_t sock_pop(net_sock_t * s, uint8_t * buf, uint32_t n)
{
    uint32_t total = (n < s->count) ? n : s->count;

    for (uint32_t i = 0; i < total; i++) {
        buf[i] = s->rbuf[s->tail];
        s->tail = (s->tail + 1) % NET_RBUF;
    }
    s->count -= total;
    return total;
}

static void sock_push(net_sock_t * s, const uint8_t * data, uint32_t len,
                      uint32_t src_ip, uint16_t src_port)
{
    s->src_ip = src_ip;
    s->src_port = src_port;

    for (uint32_t i = 0; i < len && s->count < NET_RBUF; i++) {
        s->rbuf[s->head] = data[i];
        s->head = (s->head + 1) % NET_RBUF;
        s->count++;
    }
}

/* Answer a held recvfrom if the queue has data. */
static void sock_flush(net_sock_t * s)
{
    if (s->wait_reply == 0)
        return;

    bool eof = (s->count == 0) && s->unix_stream && s->peer_closed;

    if (s->count == 0 && !eof)
        return;

    uint32_t n = 0;

    if (s->count > 0 && sys_mem_map(s->wait_memh, NET_BUF_ADDR, 3) == 0) {
        n = sock_pop(s, (uint8_t *) (uint64_t) NET_BUF_ADDR, s->wait_len);
        sys_mem_unmap(s->wait_memh, NET_BUF_ADDR);
    }

    sys_ipc_msg_t rr;

    memset(&rr, 0, sizeof(rr));
    rr.tag = NET_RECVFROM;
    rr.words[0] = 0;
    rr.words[1] = n;
    rr.words[2] = s->src_ip;
    rr.words[3] = s->src_port;
    sys_ipc_send(s->wait_reply, &rr);
    sys_handle_close(s->wait_reply);
    sys_handle_close(s->wait_memh);
    s->wait_reply = 0;
    s->wait_memh = 0;
    s->wait_deadline = 0;
}

static bool ip_send(uint32_t dst, uint8_t proto, const uint8_t * payload,
                    uint32_t plen)
{
    uint8_t dmac[6];

    if (!arp_resolve(dst, dmac))
        return false;
    if (plen > 1400)
        return false;

    uint8_t pkt[14 + 20 + 1500];
    eth_hdr_t *e = (eth_hdr_t *) pkt;
    ip_hdr_t *ip4 = (ip_hdr_t *) (pkt + 14);

    memcpy(e->dst, dmac, 6);
    memcpy(e->src, mac, 6);
    e->type = ntohs(0x0800);
    ip4->ver_ihl = 0x45;
    ip4->tos = 0;
    ip4->tot_len = ntohs((uint16_t) (20 + plen));
    ip4->id = ntohs(++ip_id);
    ip4->frag = 0;
    ip4->ttl = 64;
    ip4->proto = proto;
    ip4->src = ntohl(my_ip);
    ip4->dst = ntohl(dst);
    ip4->csum = 0;
    ip4->csum = ntohs(inet_csum(ip4, 20));
    memcpy(pkt + 34, payload, plen);
    nic_barrier();
    return nic_send(pkt, 14 + 20 + plen);
}

static bool udp_send(net_sock_t * s, uint32_t dst, uint16_t dport,
                     const uint8_t * data, uint32_t len)
{
    if (len > 1400)
        return false;

    uint8_t seg[8 + 1500];
    udp_hdr_t *u = (udp_hdr_t *) seg;
    uint16_t sport;

    if (!s->bound) {
        s->bound = true;
        s->port = (uint16_t) (40000 + (s - socks));
    }
    sport = s->port;

    u->src = ntohs(sport);
    u->dst = ntohs(dport);
    u->len = ntohs((uint16_t) (8 + len));
    u->csum = 0;
    memcpy(seg + 8, data, len);
    return ip_send(dst, 17, seg, 8 + len);
}

static uint32_t net_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t) (ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* Release a socket slot and answer any deferred reply so its client does not
 * block forever. */
static void sock_free(net_sock_t * s)
{
    if (s->wait_reply != 0) {
        sys_ipc_msg_t rr;

        memset(&rr, 0, sizeof(rr));
        rr.tag = NET_RECVFROM;
        rr.words[0] = 0;        /* EOF */
        sys_ipc_send(s->wait_reply, &rr);
        sys_handle_close(s->wait_reply);
        sys_handle_close(s->wait_memh);
    }
    if (s->acc_wait_reply != 0) {
        sys_ipc_msg_t rr;

        memset(&rr, 0, sizeof(rr));
        rr.tag = NET_ACCEPT;
        rr.words[0] = (uint64_t) (int64_t) -4;  /* -EINTR */
        sys_ipc_send(s->acc_wait_reply, &rr);
        sys_handle_close(s->acc_wait_reply);
    }
    memset(s, 0, sizeof(*s));
}

/* Build and send one TCP segment with explicit sequence and acknowledgement
 * numbers. The pseudo-header is prepended for the checksum. */
static bool tcp_emit(net_sock_t * s, uint32_t seq, uint32_t ack, uint8_t flags,
                     const uint8_t * data, uint32_t len)
{
    uint8_t buf[12 + 20 + TCP_MSS];
    tcp_hdr_t *t = (tcp_hdr_t *) (buf + 12);
    uint16_t sport = s->bound ? s->port : (uint16_t) (40000 + (s - socks));
    uint32_t mybe = ntohl(my_ip);
    uint32_t pbe = ntohl(s->peer_ip);
    uint16_t total;
    uint16_t total_be;
    uint32_t win = NET_RBUF - s->count;

    if (len > TCP_MSS)
        len = TCP_MSS;
    if (win > 65535)
        win = 65535;

    total = (uint16_t) (20 + len);
    total_be = ntohs(total);

    memcpy(buf + 0, &mybe, 4);
    memcpy(buf + 4, &pbe, 4);
    buf[8] = 0;
    buf[9] = 6;
    memcpy(buf + 10, &total_be, 2);

    memset(t, 0, 20);
    t->src = ntohs(sport);
    t->dst = ntohs(s->peer_port);
    t->seq = ntohl(seq);
    t->ack = ntohl(ack);
    t->off = 5 << 4;
    t->flags = flags;
    t->win = ntohs((uint16_t) win);
    if (len > 0)
        memcpy(buf + 12 + 20, data, len);

    t->csum = 0;
    t->csum = ntohs(inet_csum(buf, 12 + 20 + len));
    return ip_send(s->peer_ip, 6, (const uint8_t *) t, 20 + len);
}

/* A bare ACK that carries the current sequence and window. */
static void tcp_send_ack(net_sock_t * s)
{
    tcp_emit(s, s->snd_nxt, s->rcv_nxt, TCP_ACK, NULL, 0);
}

/* Queue a segment for retransmission and send it. A SYN, FIN or data consumes
 * sequence space. Returns true on success, false when the queue is full. */
static bool tcp_enqueue(net_sock_t * s, uint8_t flags, const uint8_t * data,
                        uint32_t len)
{
    tcp_seg_t *seg = NULL;

    if (len > TCP_MSS)
        len = TCP_MSS;

    for (int32_t i = 0; i < TCP_SNDQ; i++) {
        if (!s->sndq[i].used) {
            seg = &s->sndq[i];
            break;
        }
    }
    if (seg == NULL)
        return false;

    uint32_t seq = s->snd_nxt;

    memset(seg, 0, sizeof(*seg));
    seg->used = true;
    seg->flags = flags;
    seg->syn = (flags & TCP_SYN) != 0;
    seg->fin = (flags & TCP_FIN) != 0;
    seg->seq = seq;
    seg->len = (uint16_t) len;
    seg->time = net_ms();
    if (len > 0)
        memcpy(seg->data, data, len);

    if (!tcp_emit(s, seq, s->rcv_nxt, flags, data, len)) {
        seg->used = false;
        return false;
    }

    s->snd_nxt += (seg->syn || seg->fin) ? 1 : len;
    return true;
}

/* Drop queued segments acked by ack and reset the retransmit backoff. */
static void tcp_ack(net_sock_t * s, uint32_t ack)
{
    if ((int32_t) (ack - s->snd_una) <= 0)
        return;

    s->snd_una = ack;
    s->rto = TCP_RTO_MS;

    for (int32_t i = 0; i < TCP_SNDQ; i++) {
        tcp_seg_t *seg = &s->sndq[i];

        if (!seg->used)
            continue;

        uint32_t used = (seg->syn || seg->fin) ? 1 : seg->len;

        if ((int32_t) (ack - (seg->seq + used)) >= 0)
            seg->used = false;
    }
}

/* Retransmit the oldest unacknowledged segment on timeout and expire a
 * finished close. */
static void tcp_tick_sock(net_sock_t * s)
{
    uint32_t now;

    if (!s->used || !s->stream)
        return;

    now = net_ms();

    if (s->need_win_update && s->tstate == TCP_ESTABLISHED) {
        tcp_send_ack(s);
        s->need_win_update = false;
    }

    if ((s->tstate == TCP_TIME_WAIT || s->tstate == TCP_LAST_ACK)
        && now - s->close_time >= TCP_TIME_WAIT_MS) {
        sock_free(s);
        return;
    }
    if (s->tstate == TCP_LAST_ACK && s->snd_una == s->snd_nxt) {
        sock_free(s);
        return;
    }

    tcp_seg_t *oldest = NULL;

    for (int32_t i = 0; i < TCP_SNDQ; i++) {
        tcp_seg_t *seg = &s->sndq[i];

        if (!seg->used)
            continue;
        if (oldest == NULL || (int32_t) (seg->seq - oldest->seq) < 0)
            oldest = seg;
    }

    if (oldest == NULL || now - oldest->time < s->rto)
        return;

    if (oldest->retries >= TCP_MAX_RETRY) {
        sock_free(s);
        return;
    }

    oldest->retries++;
    oldest->time = now;
    s->rto = (s->rto * 2 < TCP_RTO_MAX_MS) ? s->rto * 2 : TCP_RTO_MAX_MS;
    tcp_emit(s, oldest->seq, s->rcv_nxt, oldest->flags, oldest->data,
             oldest->len);
}

static void tcp_tick_all(void)
{
    for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
        net_sock_t *s = &socks[i];

        /* Expire a deferred read whose receive timeout elapsed. */
        if (s->used && s->wait_reply != 0 && s->wait_deadline != 0
            && (int32_t) (net_ms() - s->wait_deadline) >= 0) {
            sys_ipc_msg_t rr;

            memset(&rr, 0, sizeof(rr));
            rr.tag = NET_RECVFROM;
            rr.words[0] = (uint64_t) (int64_t) -11;     /* -EAGAIN */
            sys_ipc_send(s->wait_reply, &rr);
            sys_handle_close(s->wait_reply);
            sys_handle_close(s->wait_memh);
            s->wait_reply = 0;
            s->wait_memh = 0;
            s->wait_deadline = 0;
        }

        tcp_tick_sock(s);
    }
}

/* Append any buffered segment that is now in sequence. */
static void tcp_drain_ooo(net_sock_t * s)
{
    bool progress = true;

    while (progress) {
        progress = false;
        for (int32_t i = 0; i < TCP_OOO; i++) {
            tcp_ooo_t *o = &s->ooo[i];

            if (o->used && o->seq == s->rcv_nxt) {
                sock_push(s, o->data, o->len, s->peer_ip, s->peer_port);
                s->rcv_nxt += o->len;
                o->used = false;
                progress = true;
            }
        }
    }
}

static void tcp_store_ooo(net_sock_t * s, uint32_t seq, const uint8_t * data,
                          uint32_t len)
{
    for (int32_t i = 0; i < TCP_OOO; i++) {
        if (s->ooo[i].used && s->ooo[i].seq == seq)
            return;             /* already buffered */
    }
    for (int32_t i = 0; i < TCP_OOO; i++) {
        tcp_ooo_t *o = &s->ooo[i];

        if (!o->used) {
            if (len > TCP_MSS)
                len = TCP_MSS;
            o->used = true;
            o->seq = seq;
            o->len = (uint16_t) len;
            memcpy(o->data, data, len);
            return;
        }
    }
    /* No room: drop. The peer retransmits. */
}

static bool tcp_connect(net_sock_t * s, uint32_t ip, uint16_t port)
{
    s->peer_ip = ip;
    s->peer_port = port;
    s->bound = true;
    s->port = (uint16_t) (40000 + (s - socks));
    s->snd_nxt = 1000 + (uint32_t) (s - socks) * 100;
    s->snd_una = s->snd_nxt;
    s->rcv_nxt = 0;
    s->tstate = TCP_SYN_SENT;
    s->rto = TCP_RTO_MS;

    if (!tcp_enqueue(s, TCP_SYN, NULL, 0))
        return false;

    for (int32_t i = 0; i < 3000; i++) {
        net_poll_once();
        tcp_tick_all();
        if (s->tstate == TCP_ESTABLISHED)
            return true;
        if (s->tstate < 0)
            return false;
        net_delay();
    }
    return false;
}

static int32_t tcp_send(net_sock_t * s, const uint8_t * data, uint32_t len)
{
    if (s->tstate != TCP_ESTABLISHED)
        return -1;
    if (len > TCP_MSS)
        len = TCP_MSS;
    if (!tcp_enqueue(s, TCP_ACK | TCP_PSH, data, len))
        return -1;

    return (int32_t) len;
}

/* Find a TCP socket for an incoming segment: match the peer first, then fall
 * back to a listening socket on the local port. */
static net_sock_t *tcp_find(uint16_t dport, uint32_t src, uint16_t sport,
                            bool * is_listen)
{
    net_sock_t *ls = NULL;

    *is_listen = false;
    for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
        net_sock_t *s = &socks[i];

        if (!s->used || !s->stream || !s->bound || s->port != dport)
            continue;
        if (s->listening) {
            ls = s;
            continue;
        }
        if (s->peer_ip == src && s->peer_port == sport)
            return s;
    }
    if (ls != NULL)
        *is_listen = true;
    return ls;
}

/* Dispatch one received Ethernet frame: ARP, ICMP, UDP and TCP. */
static void net_rx_frame(uint8_t * pkt, int32_t n)
{
    if (n < 14)
        return;

    eth_hdr_t *e = (eth_hdr_t *) pkt;
    uint16_t type = ntohs(e->type);

    if (type == 0x0806 && n >= 42) {
        arp_hdr_t *a = (arp_hdr_t *) (pkt + 14);

        if (ntohs(a->op) == 2) {
            arp_store(ntohl(a->spa), a->sha);
        } else if (ntohs(a->op) == 1 && ntohl(a->tpa) == my_ip) {
            uint8_t r[42];
            eth_hdr_t *re = (eth_hdr_t *) r;
            arp_hdr_t *ra = (arp_hdr_t *) (r + 14);

            memcpy(re->dst, a->sha, 6);
            memcpy(re->src, mac, 6);
            re->type = ntohs(0x0806);
            ra->htype = ntohs(1);
            ra->ptype = ntohs(0x0800);
            ra->hlen = 6;
            ra->plen = 4;
            ra->op = ntohs(2);
            memcpy(ra->sha, mac, 6);
            ra->spa = ntohl(my_ip);
            memcpy(ra->tha, a->sha, 6);
            ra->tpa = a->spa;
            nic_send(r, 42);
        }
        return;
    }

    if (type != 0x0800 || n < 34)
        return;

    ip_hdr_t *ip4 = (ip_hdr_t *) (pkt + 14);
    uint32_t src = ntohl(ip4->src);
    uint32_t ihl = (uint32_t) (ip4->ver_ihl & 0xf) * 4;
    uint32_t iptot = ntohs(ip4->tot_len);

    /* Drop a frame whose IPv4 header checksum is wrong. */
    if (ihl < 20 || !ip_checksum_ok(ip4, ihl))
        return;

    if (ip4->proto == 1 && ihl >= 20 && n >= 14 + (int32_t) ihl
        + (int32_t) sizeof(icmp_hdr_t)) {
        icmp_hdr_t *ic = (icmp_hdr_t *) (pkt + 14 + ihl);

        if (ic->type == 8) {
            uint32_t icmp_len = (14 + iptot > (uint32_t) n)
                ? (uint32_t) n - 14 - ihl : iptot - ihl;

            if (icmp_len > 64)
                icmp_len = 64;

            uint8_t seg[64];

            memcpy(seg, ic, icmp_len);
            icmp_hdr_t *ric = (icmp_hdr_t *) seg;

            ric->type = 0;
            ric->csum = 0;
            ric->csum = ntohs(inet_csum(ric, icmp_len));
            ip_send(src, 1, seg, icmp_len);
        } else if (ic->type == 0) {
            icmp_last_seq = ntohs(ic->seq);
            icmp_got_reply = true;
        }
        return;
    }

    if (ip4->proto == 17 && ihl >= 20
        && n >= 14 + (int32_t) ihl + (int32_t) sizeof(udp_hdr_t)) {
        udp_hdr_t *u = (udp_hdr_t *) (pkt + 14 + ihl);
        uint16_t dport = ntohs(u->dst);
        uint16_t sport = ntohs(u->src);
        uint32_t ulen = ntohs(u->len) >= 8 ? ntohs(u->len) - 8 : 0;

        if (14 + ihl + 8 + ulen > (uint32_t) n)
            ulen = (uint32_t) n - 14 - ihl - 8;

        /* A zero UDP checksum means the sender skipped it. */
        if (u->csum != 0
            && !l4_checksum_ok(ip4, (const uint8_t *) u, ulen + 8))
            return;

        for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
            if (addr_match(&socks[i], my_ip, dport)) {
                sock_push(&socks[i], pkt + 14 + ihl + 8, ulen, src, sport);
                sock_flush(&socks[i]);
                break;
            }
        }
        return;
    }

    if (ip4->proto == 6 && ihl >= 20
        && n >= 14 + (int32_t) ihl + (int32_t) sizeof(tcp_hdr_t)) {
        tcp_hdr_t *t = (tcp_hdr_t *) (pkt + 14 + ihl);
        uint16_t dport = ntohs(t->dst);
        uint32_t seq = ntohl(t->seq);
        uint32_t ack = ntohl(t->ack);
        uint32_t tcp_off = (uint32_t) ((t->off >> 4) & 0xf) * 4;
        uint32_t poff = 14 + ihl + tcp_off;
        uint32_t plen = (iptot > ihl + tcp_off)
            ? iptot - ihl - tcp_off : 0;
        uint16_t sport = ntohs(t->src);
        bool is_listen = false;
        net_sock_t *s;

        if (n < (int32_t) poff)
            plen = 0;
        else if (poff + plen > (uint32_t) n)
            plen = (uint32_t) n - poff;

        if (!l4_checksum_ok(ip4, (const uint8_t *) t, tcp_off + plen))
            return;

        s = tcp_find(dport, src, sport, &is_listen);
        if (s == NULL)
            return;

        if (is_listen) {
            if ((t->flags & TCP_SYN) && !(t->flags & TCP_ACK)) {
                int32_t nfd = sock_alloc();

                if (nfd > 0) {
                    net_sock_t *ns = &socks[nfd - 1];

                    ns->stream = true;
                    ns->bound = true;
                    ns->port = dport;
                    ns->peer_ip = src;
                    ns->peer_port = sport;
                    ns->snd_nxt = 2000 + (uint32_t) nfd * 100;
                    ns->snd_una = ns->snd_nxt;
                    ns->rcv_nxt = seq + 1;
                    ns->rto = TCP_RTO_MS;
                    ns->tstate = TCP_ESTABLISHED;
                    if (!tcp_enqueue(ns, TCP_SYN | TCP_ACK, NULL, 0)) {
                        sock_free(ns);
                        return;
                    }

                    if (s->acc_wait_reply != 0) {
                        sys_ipc_msg_t rr;

                        memset(&rr, 0, sizeof(rr));
                        rr.tag = NET_ACCEPT;
                        rr.words[0] = 0;
                        rr.words[1] = (uint64_t) nfd;
                        sys_ipc_send(s->acc_wait_reply, &rr);
                        sys_handle_close(s->acc_wait_reply);
                        s->acc_wait_reply = 0;
                    } else {
                        s->accept_pending = nfd;
                    }
                }
            }
            return;
        }

        if (t->flags & TCP_RST) {
            sock_free(s);
            return;
        }
        if ((t->flags & TCP_SYN) && (t->flags & TCP_ACK)
            && s->tstate == TCP_SYN_SENT) {
            s->rcv_nxt = seq + 1;
            s->tstate = TCP_ESTABLISHED;
            tcp_ack(s, ack);
            tcp_send_ack(s);
        }
        if (t->flags & TCP_ACK) {
            tcp_ack(s, ack);
            if (s->tstate == TCP_FIN_WAIT1 && s->snd_una == s->snd_nxt)
                s->tstate = TCP_FIN_WAIT2;
        }
        if (plen > 0) {
            if (seq == s->rcv_nxt) {
                sock_push(s, pkt + poff, plen, src, sport);
                s->rcv_nxt += plen;
                tcp_drain_ooo(s);
                sock_flush(s);
            } else if ((int32_t) (seq - s->rcv_nxt) > 0) {
                tcp_store_ooo(s, seq, pkt + poff, plen);
            }
            tcp_send_ack(s);
        }
        if (t->flags & TCP_FIN) {
            uint32_t fin_seq = seq + plen;

            if (fin_seq == s->rcv_nxt)
                s->rcv_nxt = fin_seq + 1;
            s->got_fin = true;
            tcp_send_ack(s);
            sock_flush(s);
            if (s->tstate == TCP_ESTABLISHED) {
                /* Peer closed; the app can still read buffered data. */
                s->tstate = TCP_CLOSE_WAIT;
            } else if (s->tstate == TCP_FIN_WAIT1
                       || s->tstate == TCP_FIN_WAIT2) {
                s->tstate = TCP_TIME_WAIT;
                s->close_time = net_ms();
            }
        }
        return;
    }
}

/* --- DNS resolver -------------------------------------------------------- */

#define DNS_PORT        53
#define DNS_SRC_PORT    5300

/* Encode a dotted name as DNS labels. Returns the length, or -1. */
static int32_t dns_encode(uint8_t * out, const char * name)
{
    int32_t len = 0;
    const char *p = name;

    while (*p != '\0') {
        const char *dot = p;
        int32_t n = 0;

        while (dot[n] != '\0' && dot[n] != '.')
            n++;
        if (n == 0 || n > 63 || len + n + 1 > 255)
            return -1;
        out[len++] = (uint8_t) n;
        memcpy(out + len, p, n);
        len += n;
        p = dot + n;
        if (*p == '.')
            p++;
    }
    out[len++] = 0;
    return len;
}

static bool dns_send(const uint8_t * query, uint32_t qlen)
{
    uint8_t seg[8 + 512];
    udp_hdr_t *u = (udp_hdr_t *) seg;

    if (qlen > 512)
        return false;
    u->src = ntohs(DNS_SRC_PORT);
    u->dst = ntohs(DNS_PORT);
    u->len = ntohs((uint16_t) (8 + qlen));
    u->csum = 0;
    memcpy(seg + 8, query, qlen);
    return ip_send(dns_ip, 17, seg, 8 + qlen);
}

/* Advance past a (possibly compressed) DNS name. Returns true on a bad name. */
static bool dns_skip_name(const uint8_t * p, const uint8_t * end,
                          const uint8_t ** next)
{
    while (p < end) {
        uint8_t c = *p;

        if (c == 0) {
            *next = p + 1;
            return false;
        }
        if ((c & 0xc0) == 0xc0) {
            *next = p + 2;
            return false;
        }
        p += 1 + c;
    }
    *next = p;
    return true;
}

/* Return the first A record address. */
static bool dns_parse(const uint8_t * resp, int32_t n, uint32_t * ip)
{
    if (n < 12)
        return false;

    const uint8_t *p = resp + 12;
    const uint8_t *end = resp + n;
    uint16_t qd = (uint16_t) ((resp[4] << 8) | resp[5]);
    uint16_t an = (uint16_t) ((resp[6] << 8) | resp[7]);

    for (uint16_t i = 0; i < qd; i++) {
        const uint8_t *next;

        if (dns_skip_name(p, end, &next))
            return false;
        p = next + 4;           /* QTYPE + QCLASS */
    }

    for (uint16_t i = 0; i < an; i++) {
        const uint8_t *next;

        if (dns_skip_name(p, end, &next))
            return false;
        p = next;
        if (p + 10 > end)
            return false;

        uint16_t type = (uint16_t) ((p[0] << 8) | p[1]);
        uint16_t rdlen = (uint16_t) ((p[8] << 8) | p[9]);

        p += 10;
        if (type == 1 && rdlen == 4 && p + 4 <= end) {
            *ip = ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16)
                | ((uint32_t) p[2] << 8) | p[3];
            return true;
        }
        p += rdlen;
    }
    return false;
}

static bool dns_lookup(const char * name, uint32_t * ip)
{
    uint8_t query[300];
    static uint16_t dns_id = 1;
    uint16_t id = dns_id++;
    int32_t nl;

    if (dns_ip == 0)
        return false;

    memset(query, 0, 12);
    query[0] = (uint8_t) (id >> 8);
    query[1] = (uint8_t) id;
    query[2] = 0x01;            /* standard query, recursion desired */
    query[5] = 1;               /* qdcount */

    nl = dns_encode(query + 12, name);
    if (nl < 0)
        return false;

    uint32_t qlen = (uint32_t) (12 + nl);

    query[qlen++] = 0;
    query[qlen++] = 1;          /* QTYPE A */
    query[qlen++] = 0;
    query[qlen++] = 1;          /* QCLASS IN */

    dns_send(query, qlen);

    for (int32_t t = 0; t < 2000; t++) {
        uint8_t rx[NIC_BUF];
        int32_t n = nic_poll(rx);

        if (n > 42) {
            const eth_hdr_t *e = (const eth_hdr_t *) rx;
            const ip_hdr_t *ip4 = (const ip_hdr_t *) (rx + 14);
            const udp_hdr_t *u = (const udp_hdr_t *) (rx + 34);

            if (ntohs(e->type) == 0x0800 && ip4->proto == 17
                && ntohs(u->src) == DNS_PORT
                && ntohs(u->dst) == DNS_SRC_PORT) {
                const uint8_t *dns = rx + 42;

                if (n >= 44 && ((dns[0] << 8) | dns[1]) == id
                    && dns_parse(dns, n - 42, ip))
                    return true;
            }
        }
        net_delay();
    }
    return false;
}

static void handle(sys_ipc_msg_t * m, sys_ipc_msg_t * rep)
{
    if (m->tag == NET_PING) {
        rep->words[0] = NET_PING;
        return;
    }

    if (m->tag == NET_RESOLVE) {
        uint32_t len = (uint32_t) m->words[0];
        char name[64];
        uint32_t ip = 0;

        if (len == 0 || len > 40) {
            rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            return;
        }
        memset(name, 0, sizeof(name));
        memcpy(name, &m->words[1], len);
        if (dns_lookup(name, &ip)) {
            rep->words[0] = 0;
            rep->words[1] = ip;
        } else {
            rep->words[0] = (uint64_t) (int64_t) -2;    /* -ENOENT */
        }
        return;
    }

    if (m->tag == NET_SOCKET) {
        uint64_t type = m->words[1] & ~(uint64_t) (SOCK_NONBLOCK | 0x80000UL);
        bool unix_stream = (m->words[0] == AF_UNIX);

        if ((!unix_stream && m->words[0] != AF_INET)
            || (type != SOCK_DGRAM && type != SOCK_STREAM)
            || (unix_stream && type != SOCK_STREAM)) {
            rep->words[0] = (uint64_t) (int64_t) -97;   /* -EAFNOSUPPORT */
            return;
        }
        int32_t fd = sock_alloc();

        if (fd <= 0) {
            rep->words[0] = (uint64_t) (int64_t) -24;   /* -EMFILE */
            return;
        }
        socks[fd - 1].stream = (type == SOCK_STREAM);
        socks[fd - 1].unix_stream = unix_stream;
        socks[fd - 1].nonblock = (m->words[1] & SOCK_NONBLOCK) != 0;
        rep->words[0] = 0;
        rep->words[1] = (uint64_t) fd;
        return;
    }

    if (m->tag == NET_BIND_UNIX) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);
        uint32_t len = (uint32_t) m->words[1];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        char path[108];

        if (s == NULL || memh == 0 || len > 107) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            return;
        }
        if (sys_mem_map(memh, NET_BUF_ADDR, 1) != 0) {
            sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }
        memcpy(path, (const void *) (uint64_t) NET_BUF_ADDR, len);
        path[len] = '\0';
        sys_mem_unmap(memh, NET_BUF_ADDR);
        sys_handle_close(memh);

        for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
            if (&socks[i] != s && socks[i].used && socks[i].unix_stream
                && socks[i].bound && strcmp(socks[i].upath, path) == 0) {
                /* A dead owner leaves the path bound; reclaim it so a restart
                 * can bind the same name again. */
                sock_free(&socks[i]);
            }
        }
        memcpy(s->upath, path, (size_t) len + 1);
        s->unix_stream = true;
        s->bound = true;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_CONNECT_UNIX) {
        net_sock_t *c = sock_get((int32_t) m->words[0]);
        uint32_t len = (uint32_t) m->words[1];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        char path[108];

        if (c == NULL || memh == 0 || len > 107) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -22;
            return;
        }
        if (sys_mem_map(memh, NET_BUF_ADDR, 1) != 0) {
            sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;
            return;
        }
        memcpy(path, (const void *) (uint64_t) NET_BUF_ADDR, len);
        path[len] = '\0';
        sys_mem_unmap(memh, NET_BUF_ADDR);
        sys_handle_close(memh);

        net_sock_t *ls = NULL;

        for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
            if (socks[i].used && socks[i].unix_stream && socks[i].listening
                && strcmp(socks[i].upath, path) == 0) {
                ls = &socks[i];
                break;
            }
        }
        if (ls == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -111;  /* -ECONNREFUSED */
            return;
        }
        if (ls->accept_pending > 0) {
            rep->words[0] = (uint64_t) (int64_t) -11;   /* -EAGAIN */
            return;
        }
        int32_t sfd = sock_alloc();

        if (sfd <= 0) {
            rep->words[0] = (uint64_t) (int64_t) -24;
            return;
        }
        net_sock_t *sv = &socks[sfd - 1];

        sv->unix_stream = true;
        sv->stream = true;
        sv->bound = true;
        sv->nonblock = c->nonblock;
        sv->peer = (int32_t) m->words[0];

        c->unix_stream = true;
        c->stream = true;
        c->bound = true;
        c->peer = sfd;

        ls->accept_pending = sfd;
        if (ls->acc_wait_reply != 0) {
            sys_ipc_msg_t ar;

            memset(&ar, 0, sizeof(ar));
            ar.tag = NET_ACCEPT;
            ar.words[0] = 0;
            ar.words[1] = (uint64_t) sfd;
            sys_ipc_send(ls->acc_wait_reply, &ar);
            sys_handle_close(ls->acc_wait_reply);
            ls->acc_wait_reply = 0;
            ls->accept_pending = 0;
        }
        net_wake_pollers();
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_SETOPT) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);
        int32_t level = (int32_t) m->words[1];
        int32_t name = (int32_t) m->words[2];
        uint64_t val = m->words[3];

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (level != SOL_SOCKET) {
            rep->words[0] = (uint64_t) (int64_t) -92;   /* -ENOPROTOOPT */
            return;
        }
        if (name == SO_REUSEADDR) {
            s->reuseaddr = (val != 0);
        } else if (name == SO_RCVTIMEO) {
            s->rcvtimeo_ms = (uint32_t) val;
        } else {
            rep->words[0] = (uint64_t) (int64_t) -92;
            return;
        }
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_GETOPT) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);
        int32_t level = (int32_t) m->words[1];
        int32_t name = (int32_t) m->words[2];

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (level != SOL_SOCKET) {
            rep->words[0] = (uint64_t) (int64_t) -92;
            return;
        }
        if (name == SO_REUSEADDR) {
            rep->words[1] = s->reuseaddr ? 1 : 0;
        } else if (name == SO_RCVTIMEO) {
            rep->words[1] = s->rcvtimeo_ms;
        } else {
            rep->words[0] = (uint64_t) (int64_t) -92;
            return;
        }
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_CONNECT) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL || !s->stream) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (!nic_ok
            || !tcp_connect(s, (uint32_t) m->words[1],
                            (uint16_t) m->words[2])) {
            rep->words[0] = (uint64_t) (int64_t) -2;    /* -ENOENT */
            return;
        }
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_LISTEN) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL || !s->stream || !s->bound) {
            rep->words[0] = (uint64_t) (int64_t) -22;
            return;
        }
        s->listening = true;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_ACCEPT) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL || !s->listening) {
            rep->words[0] = (uint64_t) (int64_t) -22;
            return;
        }
        if (s->accept_pending > 0) {
            int32_t fd = s->accept_pending;

            s->accept_pending = 0;
            rep->words[0] = 0;
            rep->words[1] = (uint64_t) fd;
            return;
        }
        if (s->acc_wait_reply != 0) {
            /* One held accept per socket; answer the previous one. */
            sys_ipc_msg_t old;

            memset(&old, 0, sizeof(old));
            old.tag = NET_ACCEPT;
            old.words[0] = (uint64_t) (int64_t) -11;    /* -EAGAIN */
            sys_ipc_send(s->acc_wait_reply, &old);
            sys_handle_close(s->acc_wait_reply);
        }
        s->acc_wait_reply = (int64_t) m->xfer[0];
        msg_deferred = true;
        return;
    }

    if (m->tag == NET_BIND) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);
        uint32_t ip = (uint32_t) m->words[1];
        uint16_t port = (uint16_t) m->words[2];

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }
        for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
            if (&socks[i] == s)
                continue;
            /* SO_REUSEADDR allows rebinding a port a closed or waiting
             * socket still holds. */
            if (addr_match(&socks[i], ip, port)
                && !(s->reuseaddr && socks[i].tstate != TCP_ESTABLISHED)) {
                rep->words[0] = (uint64_t) (int64_t) -98;       /* -EADDRINUSE */
                return;
            }
        }
        s->ip = ip;
        s->port = port;
        s->bound = true;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_GETSOCKNAME) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }
        rep->words[0] = 0;
        rep->words[1] = s->ip;
        rep->words[2] = s->port;
        return;
    }

    if (m->tag == NET_GETPEERNAME) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }
        rep->words[0] = 0;
        rep->words[1] = s->peer_ip;
        rep->words[2] = s->peer_port;
        return;
    }

    if (m->tag == NET_PEER) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }
        rep->words[0] = 0;
        rep->words[1] = (uint64_t) s->peer;
        return;
    }

    if (m->tag == NET_POLL) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }

        bool readable = (s->count > 0)
            || (s->accept_pending > 0)
            || (s->stream && s->got_fin)
            || (s->unix_stream && s->peer_closed);
        bool writable;

        if (s->unix_stream) {
            net_sock_t *p = (s->peer > 0) ? sock_get(s->peer) : NULL;

            writable = s->listening || (p != NULL && p->count < NET_RBUF);
        } else {
            writable = s->stream ? (s->tstate == TCP_ESTABLISHED) : true;
        }

        rep->words[0] = 0;
        rep->words[1] = readable ? 1 : 0;
        rep->words[2] = writable ? 1 : 0;
        return;
    }

    if (m->tag == NET_POLL_WAIT) {
        int32_t idx = (int32_t) m->words[0];
        uint64_t key = m->words[1];
        int32_t events = (int32_t) m->words[2];

        if (sock_get(idx) == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;    /* -EBADF */
            return;
        }
        for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
            if (poll_waits[i].used && poll_waits[i].sock == idx)
                poll_waits[i].used = false;
        }
        for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
            if (!poll_waits[i].used) {
                poll_waits[i].used = true;
                poll_waits[i].sock = idx;
                poll_waits[i].events = events;
                poll_waits[i].key = key;
                break;
            }
        }
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_SENDTO) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);
        uint32_t ip = (uint32_t) m->words[1];
        uint16_t port = (uint16_t) m->words[2];
        uint32_t len = (uint32_t) m->words[3];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;
        uint8_t pkt[NET_RBUF];
        uint32_t send_len = len;

        if (s == NULL || memh == 0) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            return;
        }

        if (s->unix_stream) {
            net_sock_t *p = (s->peer > 0) ? sock_get(s->peer) : NULL;

            if (p == NULL) {
                sys_handle_close(memh);
                rep->words[0] = (uint64_t) (int64_t) -32;       /* -EPIPE */
                return;
            }
            if (len > 0 && sys_mem_map(memh, NET_BUF_ADDR, 1) != 0) {
                sys_handle_close(memh);
                rep->words[0] = (uint64_t) (int64_t) -5;        /* -EIO */
                return;
            }
            /* Stream semantics: take as much as the peer ring can hold and
             * report the exact byte count. libwayland resends the remainder. */
            uint32_t space = NET_RBUF - p->count;
            uint32_t n = (len < space) ? len : space;

            if (n > 0)
                sock_push(p, (const void *) (uint64_t) NET_BUF_ADDR, n, 0, 0);
            if (len > 0)
                sys_mem_unmap(memh, NET_BUF_ADDR);
            sys_handle_close(memh);
            sock_flush(p);
            net_wake_pollers();
            if (len > 0 && n == 0) {
                rep->words[0] = (uint64_t) (int64_t) -11;       /* -EAGAIN */
                return;
            }
            rep->words[0] = 0;
            rep->words[1] = n;
            return;
        }

        if (send_len > NET_RBUF)
            send_len = NET_RBUF;
        if (send_len > 0 && sys_mem_map(memh, NET_BUF_ADDR, 1) != 0) {
            sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -5;    /* -EIO */
            return;
        }
        if (send_len > 0) {
            memcpy(pkt, (const void *) (uint64_t) NET_BUF_ADDR, send_len);
            sys_mem_unmap(memh, NET_BUF_ADDR);
        }
        sys_handle_close(memh);

        if (s->stream) {
            int32_t n = tcp_send(s, pkt, send_len);

            if (n < 0) {
                rep->words[0] = (uint64_t) (int64_t) -5;        /* -EIO */
                return;
            }
            rep->words[0] = 0;
            rep->words[1] = (uint64_t) n;
            return;
        }

        if (is_loopback(ip)) {
            for (int32_t i = 0; i < NET_MAX_SOCKS; i++) {
                if (addr_match(&socks[i], ip, port)) {
                    sock_push(&socks[i], pkt, send_len, s->ip, s->port);
                    sock_flush(&socks[i]);
                    break;
                }
            }
        } else if (nic_ok) {
            udp_send(s, ip, port, pkt, send_len);
        }

        rep->words[0] = 0;
        rep->words[1] = send_len;
        return;
    }

    if (m->tag == NET_RECVFROM) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);
        uint32_t len = (uint32_t) m->words[1];
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;

        if (s == NULL || memh == 0) {
            if (memh != 0)
                sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }

        if (s->count == 0
            && ((s->stream && s->got_fin)
                || (s->unix_stream && s->peer_closed))) {
            /* Peer closed and the queue drained: report EOF at once. */
            sys_handle_close(memh);
            rep->words[0] = 0;
            rep->words[1] = 0;
            rep->words[2] = s->peer_ip;
            rep->words[3] = s->peer_port;
            return;
        }

        if (s->count == 0) {
            if (s->nonblock) {
                sys_handle_close(memh);
                rep->words[0] = (uint64_t) (int64_t) -11;   /* -EAGAIN */
                return;
            }
            /* One held read per socket. Answer a previous one so a second
             * reader cannot leak its reply endpoint. */
            if (s->wait_reply != 0) {
                sys_ipc_msg_t old;

                memset(&old, 0, sizeof(old));
                old.tag = NET_RECVFROM;
                old.words[0] = (uint64_t) (int64_t) -11;        /* -EAGAIN */
                sys_ipc_send(s->wait_reply, &old);
                sys_handle_close(s->wait_reply);
                sys_handle_close(s->wait_memh);
            }
            s->wait_reply = (int64_t) m->xfer[0];
            s->wait_memh = memh;
            s->wait_len = len;
            s->wait_deadline = s->rcvtimeo_ms ? net_ms() + s->rcvtimeo_ms : 0;
            msg_deferred = true;
            return;
        }

        uint32_t n = 0;

        if (sys_mem_map(memh, NET_BUF_ADDR, 3) == 0) {
            n = sock_pop(s, (uint8_t *) (uint64_t) NET_BUF_ADDR, len);
            sys_mem_unmap(memh, NET_BUF_ADDR);
        }
        sys_handle_close(memh);

        rep->words[0] = 0;
        rep->words[1] = n;
        rep->words[2] = s->src_ip;
        rep->words[3] = s->src_port;
        return;
    }

    if (m->tag == NET_FD_REF) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        s->refs++;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == NET_CLOSE) {
        net_sock_t *s = sock_get((int32_t) m->words[0]);

        if (s == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (s->refs > 1) {
            s->refs--;
            rep->words[0] = 0;
            return;
        }
        if (s->unix_stream) {
            if (s->peer > 0) {
                net_sock_t *p = sock_get(s->peer);

                if (p != NULL) {
                    p->peer_closed = true;
                    p->peer = 0;
                    sock_flush(p);
                }
            }
            sock_free(s);
            net_wake_pollers();
            rep->words[0] = 0;
            return;
        }
        if (s->stream && (s->tstate == TCP_ESTABLISHED
                          || s->tstate == TCP_SYN_SENT
                          || s->tstate == TCP_CLOSE_WAIT)) {
            /* Send FIN and let the tick finish the close handshake. */
            if (tcp_enqueue(s, TCP_FIN | TCP_ACK, NULL, 0)) {
                s->tstate = (s->tstate == TCP_CLOSE_WAIT)
                    ? TCP_LAST_ACK : TCP_FIN_WAIT1;
            } else {
                sock_free(s);
            }
            s->close_time = net_ms();
        } else {
            sock_free(s);
        }
        rep->words[0] = 0;
        return;
    }

    rep->words[0] = (uint64_t) (int64_t) -38;   /* -ENOSYS */
}

int32_t main(void)
{
    while (sys_bootinfo(&bi) < 0 || bi.magic != BOOTINFO_MAGIC) {
        /* The kernel sets the bootinfo before the process is runnable. */
    }

    nic_init();
    if (nic_ok)
        dhcp_acquire();
    nic_selftest();

    for (;;) {
        net_poll_once();
        tcp_tick_all();
        net_wake_pollers();

        sys_ipc_msg_t m;

        if (sys_ipc_recv_timeout((int64_t) bi.service_ep, &m, 10) != 0)
            continue;

        /* A NIC interrupt: the drain at the top of the loop already ran. */
        if (m.tag == IRQ_NOTIFY_TAG)
            continue;

        sys_ipc_msg_t rep;
        memset(&rep, 0, sizeof(rep));
        rep.tag = m.tag;
        msg_deferred = false;
        handle(&m, &rep);

        int64_t reply = (int64_t) m.xfer[0];
        if (reply != 0 && !msg_deferred) {
            sys_ipc_send(reply, &rep);
            sys_handle_close(reply);
        }
    }

    return 0;
}
