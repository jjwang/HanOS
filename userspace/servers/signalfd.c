/**-----------------------------------------------------------------------------

 @file    signalfd.c
 @brief   Userspace signalfd object server

 @details
 @verbatim

   Owns signalfd masks and reference counts. The kernel keeps the pending
   signal set and asks this server for the mask during read and poll; it
   dequeues the matching signal from the caller's process.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <bootinfo.h>
#include <protocol.h>
#include <sysfunc.h>

#define SIGNALFD_MAX 16

/** @brief One signalfd object */
typedef struct {
    bool used;
    int32_t refs;
    uint64_t mask;
} signal_obj_t;

static signal_obj_t objs[SIGNALFD_MAX];
static bootinfo_t bi;

static signal_obj_t *obj_get(int64_t id)
{
    if (id < 1 || id > SIGNALFD_MAX || !objs[id - 1].used)
        return NULL;
    return &objs[id - 1];
}

static void handle(sys_ipc_msg_t * m, sys_ipc_msg_t * rep)
{
    if (m->tag == SIGNALFD_CREATE) {
        int32_t slot = -1;

        for (int32_t i = 0; i < SIGNALFD_MAX; i++) {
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
        objs[slot].mask = m->words[0];
        rep->words[0] = 0;
        rep->words[1] = (uint64_t) (slot + 1);
        return;
    }

    if (m->tag == SIGNALFD_SET_MASK) {
        signal_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;        /* -EBADF */
            return;
        }
        o->mask = m->words[1];
        rep->words[0] = 0;
        return;
    }

    if (m->tag == SIGNALFD_GET_MASK) {
        signal_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        rep->words[0] = 0;
        rep->words[1] = o->mask;
        return;
    }

    if (m->tag == SIGNALFD_REF) {
        signal_obj_t *o = obj_get((int64_t) m->words[0]);

        if (o == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        o->refs++;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == SIGNALFD_CLOSE) {
        signal_obj_t *o = obj_get((int64_t) m->words[0]);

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
