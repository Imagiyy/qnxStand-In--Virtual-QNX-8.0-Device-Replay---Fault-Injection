/* SPDX-License-Identifier: MIT */
/*
 * fwd_common.h - Shared QNX forwarding helpers for record and standin_proxy.
 */
#ifndef QNX_FWD_COMMON_H
#define QNX_FWD_COMMON_H

#include <fcntl.h>
#include <stdint.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <time.h>

static inline void fwd_arm_backend_timeout(uint64_t timeout_ns) {
    if (timeout_ns == 0ULL) {
        return;
    }
    struct sigevent ev;
    SIGEV_UNBLOCK_INIT(&ev);
    (void)TimerTimeout(CLOCK_MONOTONIC,
                       _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                       &ev, &timeout_ns, NULL);
}

static inline void fwd_disarm_backend_timeout(void) {
    (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
}

static inline int fwd_oflag_from_ioflag(uint32_t ioflag, uint16_t subtype) {
    uint32_t acc = ioflag & _IO_FLAG_MASK;
    int oflag;

    if ((acc & (_IO_FLAG_RD | _IO_FLAG_WR)) == (_IO_FLAG_RD | _IO_FLAG_WR)) {
        oflag = O_RDWR;
    } else if ((acc & _IO_FLAG_WR) != 0U) {
        oflag = O_WRONLY;
    } else {
        oflag = O_RDONLY;
    }

    if ((ioflag & O_NONBLOCK) != 0U || subtype == _IO_CONNECT_COMBINE_CLOSE) {
        oflag |= O_NONBLOCK;
    }
    oflag |= O_CLOEXEC;
    return oflag;
}

#endif /* QNX_FWD_COMMON_H */
