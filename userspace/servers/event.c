/**-----------------------------------------------------------------------------

 @file    event.c
 @brief   Userspace eventfd server

 @details
 @verbatim

   Owns eventfd counters, semaphore mode, reference counts and poll waiters.
   The kernel forwards eventfd2, read, write, poll registration and close to
   this server through SVC_EVENT.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <bootinfo.h>
#include <protocol.h>
#include <sysfunc.h>

#define EVENT_MAX 64

/** @brief One eventfd object */
typedef struct {
    bool used;
    int32_t refs;
    uint64_t counter;
    bool semaphore;
    uint64_t wait_key;          /* poll wake key */
    int32_t wait_events;        /* poll event bits the waiter asked for */
} event_obj_t;

static event_obj_t events[EVENT_MAX];
static bootinfo_t bi;

static event_obj_t *event_get(int64_t id)
{
    if (id < 1 || id > EVENT_MAX || !events[id - 1].used)
        return NULL;
    return &events[id - 1];
}

static bool event_ready(const event_obj_t * e, int32_t events, int32_t * rev)
{
    int32_t r = 0;

    if ((events & POLLIN_BIT) && e->counter > 0)
        r |= POLLIN_BIT;
    if ((events & POLLOUT_BIT) && e->counter != ~0ULL)
        r |= POLLOUT_BIT;
    if (rev != NULL)
        *rev = r;
    return r != 0;
}

static void event_wake(event_obj_t * e)
{
    if (e->wait_key == 0)
        return;
    if (event_ready(e, e->wait_events, NULL)) {
        sys_poll_wake(e->wait_key);
        e->wait_key = 0;
        e->wait_events = 0;
    }
}

static void handle(sys_ipc_msg_t * m, sys_ipc_msg_t * rep)
{
    if (m->tag == EVENT_CREATE) {
        int32_t slot = -1;

        for (int32_t i = 0; i < EVENT_MAX; i++) {
            if (!events[i].used) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            rep->words[0] = (uint64_t) (int64_t) -24;       /* -EMFILE */
            return;
        }
        memset(&events[slot], 0, sizeof(events[slot]));
        events[slot].used = true;
        events[slot].refs = 1;
        events[slot].counter = m->words[0];
        events[slot].semaphore = m->words[1] != 0;
        rep->words[0] = 0;
        rep->words[1] = (uint64_t) (slot + 1);
        return;
    }

    if (m->tag == EVENT_READ) {
        int64_t id = (int64_t) m->words[0];
        event_obj_t *e = event_get(id);
        uint64_t v;

        if (e == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;        /* -EBADF */
            return;
        }
        if (e->counter == 0) {
            rep->words[0] = (uint64_t) (int64_t) -11;       /* -EAGAIN */
            return;
        }
        if (e->semaphore) {
            v = 1;
            e->counter--;
        } else {
            v = e->counter;
            e->counter = 0;
        }
        rep->words[0] = 0;
        rep->words[1] = v;
        event_wake(e);
        return;
    }

    if (m->tag == EVENT_WRITE) {
        int64_t id = (int64_t) m->words[0];
        uint64_t v = m->words[1];
        event_obj_t *e = event_get(id);

        if (e == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;        /* -EBADF */
            return;
        }
        if (v == ~0ULL) {
            rep->words[0] = (uint64_t) (int64_t) -22;       /* -EINVAL */
            return;
        }
        if (e->counter > (~0ULL - 1) - v) {
            rep->words[0] = (uint64_t) (int64_t) -11;       /* -EAGAIN */
            return;
        }
        e->counter += v;
        rep->words[0] = 0;
        event_wake(e);
        return;
    }

    if (m->tag == EVENT_REF) {
        event_obj_t *e = event_get((int64_t) m->words[0]);

        if (e == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        e->refs++;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == EVENT_CLOSE) {
        event_obj_t *e = event_get((int64_t) m->words[0]);

        if (e == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        if (e->refs > 0)
            e->refs--;
        if (e->refs <= 0)
            e->used = false;
        rep->words[0] = 0;
        return;
    }

    if (m->tag == EVENT_POLL) {
        event_obj_t *e = event_get((int64_t) m->words[0]);
        int32_t rev = 0;

        if (e == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        event_ready(e, (int32_t) m->words[1], &rev);
        rep->words[0] = 0;
        rep->words[1] = (uint64_t) (int64_t) rev;
        return;
    }

    if (m->tag == EVENT_POLL_WAIT) {
        event_obj_t *e = event_get((int64_t) m->words[0]);

        if (e == NULL) {
            rep->words[0] = (uint64_t) (int64_t) -9;
            return;
        }
        e->wait_key = m->words[1];
        e->wait_events = (int32_t) m->words[2];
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
