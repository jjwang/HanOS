/**-----------------------------------------------------------------------------

 @file    epoll.c
 @brief   Userspace epoll object server

 @details
 @verbatim

   Owns epoll instances and the watched descriptor entries. The kernel asks
   for the entry list, checks readiness against the owner's fd table and
   performs the blocking wait/wake; ctl changes and reference counts stay in
   this server.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <bootinfo.h>
#include <protocol.h>
#include <sysfunc.h>

#define EPOLL_MAX       16
#define EPOLL_FD_MAX    32
#define EPOLL_BUF_ADDR  0x20000000

/** @brief One watched descriptor in an epoll object */
typedef struct {
    bool used;
    int32_t fd;
    uint32_t events;
    uint64_t data;
} epoll_item_t;

/** @brief One epoll object */
typedef struct {
    bool used;
    int32_t refs;
    int32_t count;
    epoll_item_t items[EPOLL_FD_MAX];
} epoll_obj_t;

static epoll_obj_t objs[EPOLL_MAX];
static bootinfo_t bi;

static epoll_obj_t *obj_get(int64_t id)
{
    if (id < 1 || id > EPOLL_MAX || !objs[id - 1].used)
        return NULL;
    return &objs[id - 1];
}

static void handle(sys_ipc_msg_t * m, sys_ipc_msg_t * rep)
{
    if (m->tag == EPOLL_CREATE) {
        int32_t slot = -1;

        for (int32_t i = 0; i < EPOLL_MAX; i++) {
            if (!objs[i].used) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            rep->words[0] = (uint64_t) (int64_t) -24;       /* -EMFILE */
            return;
        }
        memset(&objs[slot], 0, sizeof(objs[slot]));
        objs[slot].used = true;
        objs[slot].refs = 1;
        rep->words[0] = 0;
        rep->words[1] = (uint64_t) (slot + 1);
        return;
    }

    if (m->tag == EPOLL_REF) {
        epoll_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        o->refs++;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == EPOLL_CLOSE) {
        epoll_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (o->refs > 0)
            o->refs--;
        if (o->refs <= 0)
            o->used = false;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == EPOLL_CTL) {
        epoll_obj_t *o = obj_get((int64_t) m->words[0]);
        int32_t op = (int32_t) m->words[1];
        int32_t fd = (int32_t) m->words[2];
        uint32_t events = (uint32_t) m->words[3];
        uint64_t data = m->words[4];

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;        /* -EBADF */
            return;
        }
        if (op == 1) {          /* EPOLL_CTL_ADD */
            int32_t slot = -1;

            for (int32_t i = 0; i < EPOLL_FD_MAX; i++) {
                if (!o->items[i].used) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) {
                rep->words[0] = (uint64_t) (int64_t) -12;       /* -ENOMEM */
                return;
            }
            o->items[slot].used = true;
            o->items[slot].fd = fd;
            o->items[slot].events = events;
            o->items[slot].data = data;
            o->count++;
            rep->words[0] = 0;
            return;
        }

        for (int32_t i = 0; i < EPOLL_FD_MAX; i++) {
            if (!o->items[i].used || o->items[i].fd != fd)
                continue;
            if (op == 3) {      /* EPOLL_CTL_MOD */
                o->items[i].events = events;
                o->items[i].data = data;
                rep->words[0] = 0;
                return;
            }
            if (op == 2) {      /* EPOLL_CTL_DEL */
                o->items[i].used = false;
                o->count--;
                rep->words[0] = 0;
                return;
            }
            rep->words[0] = (uint64_t) (int64_t) -22;   /* -EINVAL */
            return;
        }
        rep->words[0] = (uint64_t) (int64_t) -2;        /* -ENOENT */
        return;
    }

    if (m->tag == EPOLL_LIST) {
        epoll_obj_t *o = obj_get((int64_t) m->words[0]);
        int64_t memh = (m->xfer_count >= 2) ? (int64_t) m->xfer[1] : 0;

        if (memh == 0) {
            rep->words[0] = (uint64_t) (int64_t) -14;       /* -EFAULT */
            return;
        }
        if (o == NULL) {
            sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -9;        /* -EBADF */
            return;
        }
        if (sys_mem_map(memh, EPOLL_BUF_ADDR, 3) != 0) {
            sys_handle_close(memh);
            rep->words[0] = (uint64_t) (int64_t) -14;
            return;
        }
        uint8_t *buf = (uint8_t *) (uintptr_t) EPOLL_BUF_ADDR;
        uint32_t count = 0;

        for (int32_t i = 0; i < EPOLL_FD_MAX && count < EPOLL_FD_MAX; i++) {
            if (!o->items[i].used)
                continue;
            uint8_t *e = buf + (uint64_t) count * 16;
            int32_t fd = o->items[i].fd;
            uint32_t ev = o->items[i].events;
            uint64_t data = o->items[i].data;

            memcpy(e, &fd, 4);
            memcpy(e + 4, &ev, 4);
            memcpy(e + 8, &data, 8);
            count++;
        }
        sys_mem_unmap(memh, EPOLL_BUF_ADDR);
        sys_handle_close(memh);
        rep->words[0] = 0;
        rep->words[1] = count;
        return;
    }

    rep->words[0] = (uint64_t) (int64_t) -38;   /* -ENOSYS */
}

int32_t main(void)
{
    while (sys_bootinfo(&bi) < 0 || bi.magic != BOOTINFO_MAGIC) {
        /* The kernel sets the bootinfo before the process is runnable. */
    }

    sys_server_run((int64_t) bi.service_ep, 1000, handle);

    return 0;
}
