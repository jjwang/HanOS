/**-----------------------------------------------------------------------------

 @file    memfd.c
 @brief   Userspace memfd server

 @details
 @verbatim

   Owns memfd sizes, reference counts and memory-object handles. ftruncate
   grows or shrinks the backing memory object and preserves the overlapping
   prefix by mapping both objects in this server.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <bootinfo.h>
#include <protocol.h>
#include <sysfunc.h>

#define MEMFD_MAX       64
#define MEMFD_SRC_ADDR  0x20000000
#define MEMFD_DST_ADDR  0x60000000

/** @brief One memfd object */
typedef struct {
    bool used;
    int32_t refs;
    int64_t memh;
    uint64_t size;
} memfd_obj_t;

static memfd_obj_t objs[MEMFD_MAX];
static bootinfo_t bi;

static memfd_obj_t *obj_get(int64_t id)
{
    if (id < 1 || id > MEMFD_MAX || !objs[id - 1].used)
        return NULL;
    return &objs[id - 1];
}

static int32_t handle_truncate(memfd_obj_t * o, uint64_t len)
{
    len = (len + 4096 - 1) & ~(uint64_t) 4095;

    if (len == 0) {
        if (o->memh != 0)
            sys_handle_close(o->memh);
        o->memh = 0;
        o->size = 0;
        return 0;
    }
    if (o->memh != 0 && o->size == len) {
        o->size = len;
        return 0;
    }

    int64_t nh = sys_mem_alloc(len);

    if (nh < 0)
        return -12;             /* -ENOMEM */

    if (o->memh != 0 && o->size > 0) {
        uint64_t n = o->size < len ? o->size : len;

        if (sys_mem_map(o->memh, MEMFD_SRC_ADDR, 3) != 0) {
            sys_handle_close(nh);
            return -12;
        }
        if (sys_mem_map(nh, MEMFD_DST_ADDR, 3) != 0) {
            sys_mem_unmap(o->memh, MEMFD_SRC_ADDR);
            sys_handle_close(nh);
            return -12;
        }
        memcpy((void *) (uintptr_t) MEMFD_DST_ADDR,
               (const void *) (uintptr_t) MEMFD_SRC_ADDR, (size_t) n);
        sys_mem_unmap(nh, MEMFD_DST_ADDR);
        sys_mem_unmap(o->memh, MEMFD_SRC_ADDR);
        sys_handle_close(o->memh);
    }
    o->memh = nh;
    o->size = len;
    return 0;
}

static void handle(sys_ipc_msg_t * m, sys_ipc_msg_t * rep)
{
    if (m->tag == MEMFD_CREATE) {
        int32_t slot = -1;

        for (int32_t i = 0; i < MEMFD_MAX; i++) {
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

    if (m->tag == MEMFD_REF) {
        memfd_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        o->refs++;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == MEMFD_CLOSE) {
        memfd_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (o->refs > 0)
            o->refs--;
        if (o->refs <= 0) {
            if (o->memh != 0)
                sys_handle_close(o->memh);
            o->memh = 0;
            o->used = false;
        }
        rep->words[0] = 0;
        return;
    }

    if (m->tag == MEMFD_TRUNCATE) {
        memfd_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;        /* -EBADF */
            return;
        }
        rep->words[0] = (uint64_t) (int64_t)
            handle_truncate(o, m->words[1]);
        return;
    }

    if (m->tag == MEMFD_SIZE) {
        memfd_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        rep->words[0] = 0;
        rep->words[1] = o->size;
        return;
    }

    if (m->tag == MEMFD_GET_MEM) {
        memfd_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (o->memh == 0) {
            rep->words[0] = (uint64_t) (int64_t) -22;       /* -EINVAL */
            return;
        }
        int64_t dup = sys_handle_dup(o->memh);

        if (dup < 0) {
            rep->words[0] = (uint64_t) (int64_t) -12;
            return;
        }
        rep->words[0] = 0;
        rep->words[1] = o->size;
        rep->xfer[0] = (uint64_t) dup;
        rep->xfer_count = 1;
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
