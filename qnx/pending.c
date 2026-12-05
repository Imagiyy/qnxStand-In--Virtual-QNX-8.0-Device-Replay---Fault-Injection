/*
 * pending.c - Pending request queue for delayed and hung QNX IPC requests.
 *
 * Portable queue & ID-allocation primitives compile on host gcc (-std=c11)
 * for unit testing under ASan/UBSan; QNX timer/pulse/MsgReply/MsgError paths
 * are guarded by __QNXNTO__.
 */
#if !defined(__QNXNTO__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __QNXNTO__
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#endif

typedef enum pending_kind {
    PENDING_DELAY = 1,
    PENDING_HANG  = 2
} pending_kind_t;

typedef struct pending_entry {
    uint64_t              id;
    int                   rcvid;
    pending_kind_t        kind;
    uint8_t               op;
    long                  reply_status;
    uint8_t              *reply_buf;
    size_t                nbytes;
    void                 *ocb;
#ifdef __QNXNTO__
    timer_t               timer;
#endif
    bool                  timer_armed;
    struct pending_entry *next;
} pending_t;

typedef struct pending_queue {
    pthread_mutex_t lock;
    uint64_t        next_id;
    pending_t      *head;
    size_t          count;
    int             pulse_coid;
    int             pulse_code;
    uint64_t        delays_completed;
    uint64_t        unblocks_observed;
    uint64_t        drained_on_shutdown;
} pending_queue_t;

int pending_queue_init(pending_queue_t *q, int pulse_coid, int pulse_code) {
    if (q == NULL) {
        return EINVAL;
    }
    memset(q, 0, sizeof(*q));
    if (pthread_mutex_init(&q->lock, NULL) != 0) {
        return errno != 0 ? errno : EIO;
    }
    q->next_id = 1ULL;
    q->pulse_coid = pulse_coid;
    q->pulse_code = pulse_code;
    return 0;
}

void pending_queue_destroy(pending_queue_t *q) {
    if (q == NULL) {
        return;
    }
    pthread_mutex_destroy(&q->lock);
}

void pending_entry_free(pending_t *e) {
    if (e == NULL) {
        return;
    }
    free(e->reply_buf);
    free(e);
}

uint64_t pending_enqueue(pending_queue_t *q, int rcvid, pending_kind_t kind,
                         uint8_t op, long reply_status,
                         const void *reply_data, size_t nbytes, void *ocb,
                         pending_t **out_entry) {
    if (q == NULL) {
        return 0ULL;
    }

    pending_t *e = calloc(1U, sizeof(*e));
    if (e == NULL) {
        return 0ULL;
    }

    if (nbytes > 0U && reply_data != NULL) {
        e->reply_buf = malloc(nbytes);
        if (e->reply_buf == NULL) {
            free(e);
            return 0ULL;
        }
        memcpy(e->reply_buf, reply_data, nbytes);
    }

    e->rcvid = rcvid;
    e->kind = kind;
    e->op = op;
    e->reply_status = reply_status;
    e->nbytes = nbytes;
    e->ocb = ocb;

    pthread_mutex_lock(&q->lock);
    uint64_t id = q->next_id++;
    if (id == 0ULL) {
        id = q->next_id++;
    }
    e->id = id;
    e->next = q->head;
    q->head = e;
    q->count++;
    pthread_mutex_unlock(&q->lock);

    if (out_entry != NULL) {
        *out_entry = e;
    }
    return id;
}

pending_t *pending_take_by_id(pending_queue_t *q, uint64_t id) {
    if (q == NULL || id == 0ULL) {
        return NULL;
    }
    pthread_mutex_lock(&q->lock);
    pending_t **cur = &q->head;
    pending_t *found = NULL;
    while (*cur != NULL) {
        if ((*cur)->id == id) {
            found = *cur;
            *cur = found->next;
            found->next = NULL;
            q->count--;
            break;
        }
        cur = &(*cur)->next;
    }
    pthread_mutex_unlock(&q->lock);
    return found;
}

pending_t *pending_take_by_rcvid(pending_queue_t *q, int rcvid) {
    if (q == NULL) {
        return NULL;
    }
    pthread_mutex_lock(&q->lock);
    pending_t **cur = &q->head;
    pending_t *found = NULL;
    while (*cur != NULL) {
        if ((*cur)->rcvid == rcvid) {
            found = *cur;
            *cur = found->next;
            found->next = NULL;
            q->count--;
            break;
        }
        cur = &(*cur)->next;
    }
    pthread_mutex_unlock(&q->lock);
    return found;
}

size_t pending_queue_count(pending_queue_t *q) {
    if (q == NULL) {
        return 0U;
    }
    pthread_mutex_lock(&q->lock);
    size_t c = q->count;
    pthread_mutex_unlock(&q->lock);
    return c;
}

pending_t *pending_pop_all_head(pending_queue_t *q) {
    if (q == NULL) {
        return NULL;
    }
    pthread_mutex_lock(&q->lock);
    pending_t *list = q->head;
    q->head = NULL;
    q->count = 0U;
    pthread_mutex_unlock(&q->lock);
    return list;
}

#ifdef __QNXNTO__

int pending_arm_delay(pending_queue_t *q, int rcvid, uint8_t op,
                      long reply_status, const void *reply_data, size_t nbytes,
                      void *ocb, uint32_t delay_ms) {
    pending_t *e = NULL;
    uint64_t id = pending_enqueue(q, rcvid, PENDING_DELAY, op, reply_status,
                                  reply_data, nbytes, ocb, &e);
    if (id == 0ULL || e == NULL) {
        return -1;
    }

    struct sigevent ev;
    SIGEV_PULSE_PTR_INIT(&ev, q->pulse_coid, SIGEV_PULSE_PRIO_INHERIT,
                         q->pulse_code, (void *)(uintptr_t)id);

    if (timer_create(CLOCK_MONOTONIC, &ev, &e->timer) != 0) {
        pending_t *rem = pending_take_by_id(q, id);
        pending_entry_free(rem != NULL ? rem : e);
        return -1;
    }

    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = (time_t)(delay_ms / 1000U);
    its.it_value.tv_nsec = (long)((delay_ms % 1000U) * 1000000UL);
    if (delay_ms == 0U) {
        its.it_value.tv_nsec = 1L;
    }

    if (timer_settime(e->timer, 0, &its, NULL) != 0) {
        timer_delete(e->timer);
        pending_t *rem = pending_take_by_id(q, id);
        pending_entry_free(rem != NULL ? rem : e);
        return -1;
    }

    e->timer_armed = true;
    return 0;
}

int pending_park_hang(pending_queue_t *q, int rcvid, uint8_t op, void *ocb) {
    pending_t *e = NULL;
    uint64_t id = pending_enqueue(q, rcvid, PENDING_HANG, op, 0L,
                                  NULL, 0U, ocb, &e);
    return (id != 0ULL) ? 0 : -1;
}

int pending_handle_pulse(pending_queue_t *q, uint64_t id) {
    pending_t *e = pending_take_by_id(q, id);
    if (e == NULL) {
        return 0; /* Already unblocked or drained; ignore stale pulse */
    }
    if (e->timer_armed) {
        (void)timer_delete(e->timer);
        e->timer_armed = false;
    }
    int rc = MsgReply((rcvid_t)e->rcvid, e->reply_status,
                      (e->nbytes > 0U) ? e->reply_buf : NULL, e->nbytes);
    q->delays_completed++;
    pending_entry_free(e);
    return (rc == -1) ? -1 : 1;
}

bool pending_handle_unblock(pending_queue_t *q, int rcvid) {
    pending_t *e = pending_take_by_rcvid(q, rcvid);
    if (e == NULL) {
        return false;
    }
    if (e->timer_armed) {
        (void)timer_delete(e->timer);
        e->timer_armed = false;
    }
    (void)MsgError((rcvid_t)e->rcvid, EINTR);
    q->unblocks_observed++;
    pending_entry_free(e);
    return true;
}

void pending_drain_shutdown(pending_queue_t *q) {
    pending_t *cur = pending_pop_all_head(q);
    while (cur != NULL) {
        pending_t *next = cur->next;
        if (cur->timer_armed) {
            (void)timer_delete(cur->timer);
            cur->timer_armed = false;
        }
        (void)MsgError((rcvid_t)cur->rcvid, ENODEV);
        q->drained_on_shutdown++;
        pending_entry_free(cur);
        cur = next;
    }
}

#endif /* __QNXNTO__ */
