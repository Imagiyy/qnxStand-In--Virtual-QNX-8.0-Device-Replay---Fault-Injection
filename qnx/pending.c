/* SPDX-License-Identifier: MIT */
/*
 * pending.c - Pending request queue for delayed and hung QNX IPC requests.
 *
 * Design rules:
 * - delay_ms == 0 or any timer_create/timer_settime failure replies
 *   immediately on the caller path and NEVER parks the request.
 * - Armed timers are always deleted (timer_delete) before an entry is freed.
 * - A timer pulse carrying an unknown pending id (already unblocked or
 *   drained) is ignored and counted in stale_pulses_ignored.
 *
 * Portable queue, iov-shape copy, and ID-allocation primitives compile on host
 * gcc (-std=c11) for unit testing under ASan/UBSan; QNX timer/pulse/MsgReplyv/
 * MsgError paths are guarded by __QNXNTO__.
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
#include <unistd.h>
#else
typedef struct host_iov {
  void *iov_base;
  size_t iov_len;
} iov_t;
#define SETIOV(_iov, _addr, _len)                                              \
  do {                                                                         \
    (_iov)->iov_base = (_addr);                                                \
    (_iov)->iov_len = (_len);                                                  \
  } while (0)
#endif

typedef enum pending_kind {
  PENDING_DELAY = 1,
  PENDING_HANG = 2
} pending_kind_t;

typedef struct pending_entry {
  uint64_t id;
  int rcvid;
  pending_kind_t kind;
  uint8_t op;
  long reply_status;
  uint8_t *reply_buf;
  size_t hdr_len;
  size_t data_len;
  size_t nbytes;
  iov_t iov[2];
  int iov_parts;
  void *ocb;
#ifdef __QNXNTO__
  timer_t timer;
#endif
  bool timer_armed;
  bool ignore_unblock;
  struct pending_entry *next;
} pending_t;

typedef struct pending_queue {
  pthread_mutex_t lock;
  uint64_t next_id;
  pending_t *head;
  size_t count;
  int pulse_coid;
  int pulse_code;
  uint64_t delays_completed;
  uint64_t unblocks_observed;
  uint64_t drained_on_shutdown;
  uint64_t stale_pulses_ignored;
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

pending_queue_t *pending_queue_create(int pulse_coid, int pulse_code) {
    pending_queue_t *q = calloc(1U, sizeof(*q));
    if (q == NULL) {
        return NULL;
    }
    if (pending_queue_init(q, pulse_coid, pulse_code) != 0) {
        free(q);
        return NULL;
    }
    return q;
}

void pending_queue_free(pending_queue_t *q) {
    if (q == NULL) {
        return;
    }
    pending_queue_destroy(q);
    free(q);
}

void pending_queue_stats(const pending_queue_t *q, uint64_t *delays,
                         uint64_t *unblocks, uint64_t *drained,
                         uint64_t *stale_pulses) {
    if (q == NULL) {
        return;
    }
    if (delays != NULL) {
        *delays = q->delays_completed;
    }
    if (unblocks != NULL) {
        *unblocks = q->unblocks_observed;
    }
    if (drained != NULL) {
        *drained = q->drained_on_shutdown;
    }
    if (stale_pulses != NULL) {
        *stale_pulses = q->stale_pulses_ignored;
    }
}

void pending_entry_free(pending_t *e) {
  if (e == NULL) {
    return;
  }
  free(e->reply_buf);
  free(e);
}

uint64_t pending_enqueue_iov(pending_queue_t *q, int rcvid, pending_kind_t kind,
                             uint8_t op, long reply_status, const void *hdr,
                             size_t hdr_len, const void *data, size_t data_len,
                             void *ocb, pending_t **out_entry) {
  if (q == NULL) {
    return 0ULL;
  }

  size_t total = hdr_len + data_len;
  pending_t *e = calloc(1U, sizeof(*e));
  if (e == NULL) {
    return 0ULL;
  }

  if (total > 0U) {
    e->reply_buf = malloc(total);
    if (e->reply_buf == NULL) {
      free(e);
      return 0ULL;
    }
    if (hdr_len > 0U && hdr != NULL) {
      memcpy(e->reply_buf, hdr, hdr_len);
      SETIOV(&e->iov[e->iov_parts], e->reply_buf, hdr_len);
      e->iov_parts++;
    }
    if (data_len > 0U && data != NULL) {
      memcpy(e->reply_buf + hdr_len, data, data_len);
      SETIOV(&e->iov[e->iov_parts], e->reply_buf + hdr_len, data_len);
      e->iov_parts++;
    }
  }

  e->rcvid = rcvid;
  e->kind = kind;
  e->op = op;
  e->reply_status = reply_status;
  e->hdr_len = hdr_len;
  e->data_len = data_len;
  e->nbytes = total;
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

uint64_t pending_enqueue(pending_queue_t *q, int rcvid, pending_kind_t kind,
                         uint8_t op, long reply_status, const void *reply_data,
                         size_t nbytes, void *ocb, pending_t **out_entry) {
  return pending_enqueue_iov(q, rcvid, kind, op, reply_status, NULL, 0U,
                             reply_data, nbytes, ocb, out_entry);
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

/*
 * Returns 0 on parked timer, 1 if delay_ms == 0 (caller must reply
 * immediately), or -1 on timer/enqueue failure (caller must reply immediately;
 * never parked).
 */
int pending_arm_delay_iov(pending_queue_t *q, int rcvid, uint8_t op,
                          long reply_status, const void *hdr, size_t hdr_len,
                          const void *data, size_t data_len, void *ocb,
                          uint32_t delay_ms) {
  if (delay_ms == 0U) {
    return 1;
  }

  pending_t *e = NULL;
  uint64_t id = pending_enqueue_iov(q, rcvid, PENDING_DELAY, op, reply_status,
                                    hdr, hdr_len, data, data_len, ocb, &e);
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

  if (timer_settime(e->timer, 0, &its, NULL) != 0) {
    (void)timer_delete(e->timer);
    pending_t *rem = pending_take_by_id(q, id);
    pending_entry_free(rem != NULL ? rem : e);
    return -1;
  }

  e->timer_armed = true;
  return 0;
}

int pending_park_hang_ex(pending_queue_t *q, int rcvid, uint8_t op, void *ocb,
                         bool ignore_unblock) {
  pending_t *e = NULL;
  uint64_t id = pending_enqueue_iov(q, rcvid, PENDING_HANG, op, 0L, NULL, 0U,
                                    NULL, 0U, ocb, &e);
  if (id == 0ULL || e == NULL) {
    return -1;
  }
  e->ignore_unblock = ignore_unblock;
  return 0;
}

int pending_park_hang(pending_queue_t *q, int rcvid, uint8_t op, void *ocb) {
  return pending_park_hang_ex(q, rcvid, op, ocb, false);
}

int pending_handle_pulse(pending_queue_t *q, uint64_t id) {
  pending_t *e = pending_take_by_id(q, id);
  if (e == NULL) {
    q->stale_pulses_ignored++;
    return 0; /* Unknown/already-handled id; ignore and count */
  }
  if (e->timer_armed) {
    (void)timer_delete(e->timer);
    e->timer_armed = false;
  }

  int rc;
  if (e->iov_parts > 0) {
    rc = MsgReplyv((rcvid_t)e->rcvid, e->reply_status, e->iov,
                   (size_t)e->iov_parts);
  } else {
    rc = MsgReply((rcvid_t)e->rcvid, e->reply_status, NULL, 0U);
  }
  q->delays_completed++;
  pending_entry_free(e);
  return (rc == -1) ? -1 : 1;
}

int pending_handle_unblock_ex(pending_queue_t *q, int rcvid) {
  if (q == NULL) {
    return 0;
  }
  pthread_mutex_lock(&q->lock);
  pending_t **cur = &q->head;
  pending_t *found = NULL;
  bool ignored = false;
  while (*cur != NULL) {
    if ((*cur)->rcvid == rcvid) {
      if ((*cur)->ignore_unblock) {
        ignored = true;
        break;
      }
      found = *cur;
      *cur = found->next;
      found->next = NULL;
      q->count--;
      break;
    }
    cur = &(*cur)->next;
  }
  pthread_mutex_unlock(&q->lock);

  if (ignored) {
    return 2;
  }
  if (found == NULL) {
    return 0;
  }
  if (found->timer_armed) {
    (void)timer_delete(found->timer);
    found->timer_armed = false;
  }
  (void)MsgError((rcvid_t)found->rcvid, EINTR);
  q->unblocks_observed++;
  pending_entry_free(found);
  return 1;
}

bool pending_handle_unblock(pending_queue_t *q, int rcvid) {
  return pending_handle_unblock_ex(q, rcvid) == 1;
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
