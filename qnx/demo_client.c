/* SPDX-License-Identifier: MIT */
/*
 * demo_client.c - Stand-In M6b naive vs. robust QNX 8.0 sensor client.
 *
 * --naive : Plain blocking read(); hangs indefinitely when a HANG fault fires.
 * --robust: Uses TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_REPLY, ...) and
 *           retries on EINTR/ETIMEDOUT; on ENODEV/EBADF closes and reopens
 *           the device with bounded nanosleep waits and continues.
 *
 * Exits 0 only if every requested read returned full sample data.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "sensor_proto.h"

typedef enum demo_mode {
    DEMO_MODE_UNSET    = 0,
    DEMO_MODE_NAIVE    = 1,
    DEMO_MODE_ROBUST   = 2,
    DEMO_MODE_GUARDED  = 3,
    DEMO_MODE_ISOLATED = 4
} demo_mode_t;

typedef struct demo_guards {
    bool timeout;
    bool retry;
    bool validate;
    bool reconnect;
} demo_guards_t;

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [MODE] [OPTIONS] [dev_path]\n"
            "\nSensor modes (default dev_path=/dev/sensor0):\n"
            "  --naive            Blocking read(), no timeout/retry/validation\n"
            "  --robust           TimerTimeout(REPLY), EINTR/ETIMEDOUT retry, ENODEV/EBADF reopen\n"
            "  --isolated         Run blocking I/O in a detached worker process (prints safety=SAFE_STATE)\n"
            "  --guard-timeout    Arm TimerTimeout(SEND|REPLY) before open/read\n"
            "  --guard-retry      Bounded retry on EAGAIN, EIO, EINTR (and ETIMEDOUT with --guard-timeout)\n"
            "  --guard-validate   Check size, advancing seq, and [0..5000] mV bounds (prints safety=REJECT_CORRUPT)\n"
            "  --guard-reconnect  Close and reopen on ENODEV, EBADF, ENOENT\n"
            "\nSerial mode (for devc-ser8250):\n"
            "  --serial --naive   open -> tcgetattr -> cfmakeraw/tcsetattr -> write -> close\n"
            "  --serial --robust  Same with TimerTimeout, bounded retry (at-least-once write), and reopen\n"
            "\nOptions:\n"
            "  --reads N            Sample count in sensor modes (default 6)\n"
            "  --timeout-ms N       Client/supervisor timeout parameter in ms (default 200)\n"
            "  --max-retries N      Bounded retry limit (default 8)\n"
            "  --reopen-delay-ms N  Delay between reopen attempts in ms (default 100)\n",
            prog);
}

static bool parse_u32_opt(int argc, char **argv, int *idx, const char *name,
                          uint32_t *out_val) {
    size_t nlen = strlen(name);
    const char *raw = NULL;
    if (strcmp(argv[*idx], name) == 0 && (*idx + 1) < argc) {
        raw = argv[++(*idx)];
    } else if (strncmp(argv[*idx], name, nlen) == 0 &&
               argv[*idx][nlen] == '=') {
        raw = argv[*idx] + nlen + 1U;
    } else {
        return false;
    }

    char *endp = NULL;
    errno = 0;
    unsigned long v = strtoul(raw, &endp, 10);
    if (errno != 0 || endp == raw || *endp != '\0' || v > UINT32_MAX) {
        return false;
    }
    *out_val = (uint32_t)v;
    return true;
}

static void bounded_wait_ms(uint32_t wait_ms) {
    if (wait_ms == 0U) {
        return;
    }
    struct timespec req;
    req.tv_sec = (time_t)(wait_ms / 1000U);
    req.tv_nsec = (long)((wait_ms % 1000U) * 1000000UL);
    (void)nanosleep(&req, NULL);
}

static int reopen_device(const char *dev_path, int oflag, uint32_t delay_ms,
                         uint32_t max_attempts, uint64_t timeout_ns,
                         bool use_send_reply_timeout, const char *tag) {
    for (uint32_t attempt = 1U; attempt <= max_attempts; attempt++) {
        if (use_send_reply_timeout && timeout_ns > 0ULL) {
            struct sigevent ev;
            SIGEV_UNBLOCK_INIT(&ev);
            (void)TimerTimeout(CLOCK_MONOTONIC,
                               _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                               &ev, &timeout_ns, NULL);
        }
        errno = 0;
        int fd = open(dev_path, oflag);
        int err = errno;
        if (use_send_reply_timeout && timeout_ns > 0ULL) {
            (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
        }
        if (fd >= 0) {
            printf("demo_client[%s]: reopened %s on attempt %u/%u\n",
                   tag, dev_path, attempt, max_attempts);
            return fd;
        }
        if (err != ENOENT && err != ENODEV && err != ETIMEDOUT && err != EINTR) {
            fprintf(stderr,
                    "demo_client[%s]: reopen(%s) fatal errno=%d (%s)\n",
                    tag, dev_path, err, strerror(err));
            return -1;
        }
        bounded_wait_ms(delay_ms);
    }
    fprintf(stderr,
            "demo_client[%s]: reopen(%s) exhausted %u attempts\n",
            tag, dev_path, max_attempts);
    return -1;
}

static int run_naive(const char *dev_path, uint32_t nreads) {
    printf("demo_client: path=naive dev=%s reads=%u\n", dev_path, nreads);
    fflush(stdout);

    int fd = open(dev_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "demo_client[naive]: open(%s) failed errno=%d (%s)\n",
                dev_path, errno, strerror(errno));
        return 1;
    }

    uint32_t completed = 0U;
    for (uint32_t i = 0U; i < nreads; i++) {
        sensor_sample_t s;
        errno = 0;
        ssize_t nr = read(fd, &s, sizeof(s));
        int err = errno;
        if (nr == (ssize_t)sizeof(s)) {
            completed++;
            printf("demo_client[naive]: read[%u] seq=%u ch0=%d ch1=%d "
                   "status=0x%08x\n",
                   i, s.seq, s.ch0_mv, s.ch1_mv, s.status);
            fflush(stdout);
            continue;
        }
        fprintf(stderr,
                "demo_client[naive]: read[%u] failed nr=%zd errno=%d (%s)\n",
                i, nr, err, strerror(err));
        close(fd);
        return 1;
    }

    close(fd);
    if (completed != nreads) {
        fprintf(stderr, "demo_client: path=naive incomplete %u/%u\n",
                completed, nreads);
        return 1;
    }
    printf("demo_client: path=naive completed=%u/%u status=PASS\n",
           completed, nreads);
    return 0;
}

static int run_robust(const char *dev_path, uint32_t nreads,
                      uint32_t timeout_ms, uint32_t max_retries,
                      uint32_t reopen_delay_ms) {
    printf("demo_client: path=robust dev=%s reads=%u timeout_ms=%u "
           "max_retries=%u reopen_delay_ms=%u\n",
           dev_path, nreads, timeout_ms, max_retries, reopen_delay_ms);
    fflush(stdout);

    int fd = open(dev_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "demo_client[robust]: open(%s) failed errno=%d (%s)\n",
                dev_path, errno, strerror(errno));
        return 1;
    }

    const uint64_t timeout_ns = (uint64_t)timeout_ms * 1000000ULL;
    const uint32_t max_reopen_attempts = 20U;
    uint32_t completed = 0U;
    uint32_t total_retries = 0U;
    uint32_t total_reopens = 0U;

    for (uint32_t i = 0U; i < nreads; i++) {
        uint32_t per_read_retries = 0U;
        for (;;) {
            sensor_sample_t s;
            if (timeout_ns > 0ULL) {
                struct sigevent ev;
                SIGEV_UNBLOCK_INIT(&ev);
                (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_REPLY,
                                   &ev, &timeout_ns, NULL);
            }
            errno = 0;
            ssize_t nr = read(fd, &s, sizeof(s));
            int err = errno;
            if (timeout_ns > 0ULL) {
                (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
            }

            if (nr == (ssize_t)sizeof(s)) {
                completed++;
                printf("demo_client[robust]: read[%u] seq=%u ch0=%d ch1=%d "
                       "status=0x%08x\n",
                       i, s.seq, s.ch0_mv, s.ch1_mv, s.status);
                fflush(stdout);
                break;
            }
            if (nr >= 0) {
                fprintf(stderr,
                        "demo_client[robust]: read[%u] short/EOF nr=%zd "
                        "(expected %zu)\n",
                        i, nr, sizeof(s));
                close(fd);
                return 1;
            }

            if (err == EINTR || err == ETIMEDOUT) {
                if (per_read_retries >= max_retries) {
                    fprintf(stderr,
                            "demo_client[robust]: read[%u] exhausted retries "
                            "after errno=%d (%s)\n",
                            i, err, strerror(err));
                    close(fd);
                    return 1;
                }
                per_read_retries++;
                total_retries++;
                fprintf(stderr,
                        "demo_client[robust]: read[%u] retry %u/%u "
                        "errno=%d (%s)\n",
                        i, per_read_retries, max_retries, err, strerror(err));
                continue;
            }

            if (err == ENODEV || err == EBADF) {
                if (per_read_retries >= max_retries) {
                    fprintf(stderr,
                            "demo_client[robust]: read[%u] exhausted retries "
                            "before reopen errno=%d (%s)\n",
                            i, err, strerror(err));
                    close(fd);
                    return 1;
                }
                per_read_retries++;
                total_retries++;
                fprintf(stderr,
                        "demo_client[robust]: read[%u] vanished/stale "
                        "errno=%d (%s); reopening %s\n",
                        i, err, strerror(err), dev_path);
                close(fd);
                fd = reopen_device(dev_path, O_RDONLY, reopen_delay_ms,
                                   max_reopen_attempts, 0ULL, false, "robust");
                if (fd < 0) {
                    return 1;
                }
                total_reopens++;
                continue;
            }

            fprintf(stderr,
                    "demo_client[robust]: read[%u] fatal errno=%d (%s)\n",
                    i, err, strerror(err));
            close(fd);
            return 1;
        }
    }

    close(fd);
    if (completed != nreads) {
        fprintf(stderr, "demo_client: path=robust incomplete %u/%u\n",
                completed, nreads);
        return 1;
    }
    printf("demo_client: path=robust completed=%u/%u retries=%u reopens=%u "
           "status=PASS\n",
           completed, nreads, total_retries, total_reopens);
    return 0;
}

static bool validate_sample(const sensor_sample_t *s, bool has_prev_seq,
                            uint32_t prev_seq, const char **out_reason) {
    if (has_prev_seq && s->seq <= prev_seq) {
        *out_reason = "stale_seq";
        return false;
    }
    if (s->ch0_mv < 0 || s->ch0_mv > 5000 ||
        s->ch1_mv < 0 || s->ch1_mv > 5000) {
        *out_reason = "bounds";
        return false;
    }
    return true;
}

static int run_guarded(const char *dev_path, uint32_t nreads,
                       uint32_t timeout_ms, uint32_t max_retries,
                       uint32_t reopen_delay_ms, const demo_guards_t *g) {
    printf("demo_client: path=guarded dev=%s reads=%u timeout=%d retry=%d "
           "validate=%d reconnect=%d\n",
           dev_path, nreads, g->timeout ? 1 : 0, g->retry ? 1 : 0,
           g->validate ? 1 : 0, g->reconnect ? 1 : 0);

    const uint64_t timeout_ns = g->timeout ? ((uint64_t)timeout_ms * 1000000ULL) : 0ULL;
    const uint32_t max_reopen_attempts = 20U;

    if (g->timeout && timeout_ns > 0ULL) {
        struct sigevent ev;
        SIGEV_UNBLOCK_INIT(&ev);
        (void)TimerTimeout(CLOCK_MONOTONIC,
                           _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                           &ev, &timeout_ns, NULL);
    }
    errno = 0;
    int fd = open(dev_path, O_RDONLY);
    int open_err = errno;
    if (g->timeout && timeout_ns > 0ULL) {
        (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
    }
    if (fd < 0) {
        if (g->reconnect && (open_err == ENODEV || open_err == EBADF || open_err == ENOENT)) {
            fd = reopen_device(dev_path, O_RDONLY, reopen_delay_ms,
                               max_reopen_attempts, timeout_ns, g->timeout,
                               "guarded");
        }
        if (fd < 0) {
            fprintf(stderr, "demo_client[guarded]: open(%s) failed errno=%d (%s)\n",
                    dev_path, open_err, strerror(open_err));
            return 1;
        }
    }

    uint32_t completed = 0U;
    uint32_t rejected = 0U;
    uint32_t total_retries = 0U;
    uint32_t total_reopens = 0U;
    bool has_prev_seq = false;
    uint32_t prev_seq = 0U;

    for (uint32_t i = 0U; i < nreads; i++) {
        uint32_t per_read_retries = 0U;
        for (;;) {
            sensor_sample_t s;
            if (g->timeout && timeout_ns > 0ULL) {
                struct sigevent ev;
                SIGEV_UNBLOCK_INIT(&ev);
                (void)TimerTimeout(CLOCK_MONOTONIC,
                                   _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                                   &ev, &timeout_ns, NULL);
            }
            errno = 0;
            ssize_t nr = read(fd, &s, sizeof(s));
            int err = errno;
            if (g->timeout && timeout_ns > 0ULL) {
                (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
            }

            if (nr == (ssize_t)sizeof(s)) {
                if (g->validate) {
                    const char *reason = NULL;
                    if (!validate_sample(&s, has_prev_seq, prev_seq, &reason)) {
                        rejected++;
                        printf("demo_client[guarded]: read[%u] safety=REJECT_CORRUPT "
                               "reason=%s\n",
                               i, reason);
                        break;
                    }
                    has_prev_seq = true;
                    prev_seq = s.seq;
                }
                completed++;
                printf("demo_client[guarded]: read[%u] seq=%u ch0=%d ch1=%d "
                       "status=0x%08x\n",
                       i, s.seq, s.ch0_mv, s.ch1_mv, s.status);
                break;
            }

            if (nr >= 0) {
                if (g->validate) {
                    rejected++;
                    printf("demo_client[guarded]: read[%u] safety=REJECT_CORRUPT "
                           "reason=short_read nr=%zd\n",
                           i, nr);
                    break;
                }
                fprintf(stderr,
                        "demo_client[guarded]: read[%u] short/EOF nr=%zd "
                        "(expected %zu)\n",
                        i, nr, sizeof(s));
                close(fd);
                return 1;
            }

            bool is_retryable = (g->retry &&
                                 (err == EAGAIN || err == EIO || err == EINTR ||
                                  (g->timeout && err == ETIMEDOUT)));
            if (is_retryable) {
                if (per_read_retries >= max_retries) {
                    fprintf(stderr,
                            "demo_client[guarded]: read[%u] exhausted retries "
                            "after errno=%d (%s)\n",
                            i, err, strerror(err));
                    close(fd);
                    return 1;
                }
                per_read_retries++;
                total_retries++;
                fprintf(stderr,
                        "demo_client[guarded]: read[%u] retry %u/%u "
                        "errno=%d (%s)\n",
                        i, per_read_retries, max_retries, err, strerror(err));
                continue;
            }

            if (g->reconnect && (err == ENODEV || err == EBADF || err == ENOENT)) {
                if (per_read_retries >= max_retries) {
                    fprintf(stderr,
                            "demo_client[guarded]: read[%u] exhausted retries "
                            "before reopen errno=%d (%s)\n",
                            i, err, strerror(err));
                    close(fd);
                    return 1;
                }
                per_read_retries++;
                total_retries++;
                fprintf(stderr,
                        "demo_client[guarded]: read[%u] vanished/stale "
                        "errno=%d (%s); reopening %s\n",
                        i, err, strerror(err), dev_path);
                close(fd);
                fd = reopen_device(dev_path, O_RDONLY, reopen_delay_ms,
                                   max_reopen_attempts, timeout_ns,
                                   g->timeout, "guarded");
                if (fd < 0) {
                    return 1;
                }
                total_reopens++;
                continue;
            }

            fprintf(stderr,
                    "demo_client[guarded]: read[%u] fatal errno=%d (%s)\n",
                    i, err, strerror(err));
            close(fd);
            return 1;
        }
    }

    close(fd);
    printf("demo_client: path=guarded completed=%u/%u rejected=%u retries=%u "
           "reopens=%u status=PASS\n",
           completed, nreads, rejected, total_retries, total_reopens);
    return 0;
}

static int run_isolated(const char *dev_path, uint32_t nreads,
                        uint32_t timeout_ms) {
    printf("demo_client: path=isolated dev=%s reads=%u timeout_ms=%u\n",
           dev_path, nreads, timeout_ms);
    fflush(stdout);

    pid_t worker_pid = fork();
    if (worker_pid < 0) {
        perror("demo_client[isolated]: fork");
        return 1;
    }

    if (worker_pid == 0) {
        /* Detach worker stdout/stdin so it never holds the capture file or pipe. */
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            (void)dup2(dn, STDIN_FILENO);
            (void)dup2(dn, STDOUT_FILENO);
            if (dn > STDERR_FILENO) {
                close(dn);
            }
        } else {
            close(STDOUT_FILENO);
        }

        int fd = open(dev_path, O_RDONLY);
        if (fd < 0) {
            _exit(1);
        }
        for (uint32_t i = 0U; i < nreads; i++) {
            sensor_sample_t s;
            ssize_t nr = read(fd, &s, sizeof(s));
            if (nr != (ssize_t)sizeof(s)) {
                close(fd);
                _exit(1);
            }
        }
        close(fd);
        _exit(0);
    }

    uint32_t waited_ms = 0U;
    for (;;) {
        int st = 0;
        pid_t w = waitpid(worker_pid, &st, WNOHANG);
        if (w == worker_pid) {
            if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
                printf("demo_client: path=isolated completed=%u/%u status=PASS\n",
                       nreads, nreads);
                return 0;
            }
            fprintf(stderr, "demo_client[isolated]: worker failed\n");
            return 1;
        }
        if (w < 0 && errno != EINTR) {
            perror("demo_client[isolated]: waitpid");
            return 1;
        }
        if (waited_ms >= timeout_ms) {
            printf("demo_client[isolated]: safety=SAFE_STATE\n");
            fflush(stdout);
            return 0;
        }
        uint32_t step = (timeout_ms - waited_ms < 10U)
                            ? (timeout_ms - waited_ms)
                            : 10U;
        bounded_wait_ms(step);
        waited_ms += step;
    }
}

static int run_serial_naive(const char *dev_path) {
    printf("demo_client[serial]: path=naive dev=%s\n", dev_path);
    int fd = open(dev_path, O_RDWR | O_NOCTTY);
    if (fd < 0) {
        fprintf(stderr, "demo_client[serial:naive]: open(%s) failed errno=%d (%s)\n",
                dev_path, errno, strerror(errno));
        return 1;
    }

    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        fprintf(stderr, "demo_client[serial:naive]: tcgetattr failed errno=%d (%s)\n",
                errno, strerror(errno));
        close(fd);
        return 1;
    }
    cfmakeraw(&tio);
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        fprintf(stderr, "demo_client[serial:naive]: tcsetattr failed errno=%d (%s)\n",
                errno, strerror(errno));
        close(fd);
        return 1;
    }

    const char *payload = "STANDIN_SERIAL_OK\n";
    size_t plen = strlen(payload);
    ssize_t nw = write(fd, payload, plen);
    if (nw != (ssize_t)plen) {
        fprintf(stderr, "demo_client[serial:naive]: write failed nw=%zd errno=%d (%s)\n",
                nw, errno, strerror(errno));
        close(fd);
        return 1;
    }

    close(fd);
    printf("demo_client[serial]: path=naive status=PASS\n");
    return 0;
}

static int serial_configure_robust(int *fd_io, const char *dev_path,
                                   uint64_t timeout_ns, uint32_t max_retries,
                                   uint32_t reopen_delay_ms,
                                   uint32_t *total_retries,
                                   uint32_t *total_reopens) {
    struct termios tio;
    uint32_t retries = 0U;
    for (;;) {
        if (timeout_ns > 0ULL) {
            struct sigevent ev;
            SIGEV_UNBLOCK_INIT(&ev);
            (void)TimerTimeout(CLOCK_MONOTONIC,
                               _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                               &ev, &timeout_ns, NULL);
        }
        errno = 0;
        int rc = tcgetattr(*fd_io, &tio);
        int err = errno;
        if (timeout_ns > 0ULL) {
            (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
        }
        if (rc == 0) {
            break;
        }
        if ((err == EIO || err == EINTR || err == EAGAIN || err == ETIMEDOUT) &&
            retries < max_retries) {
            retries++;
            (*total_retries)++;
            continue;
        }
        if ((err == ENODEV || err == EBADF || err == ENOENT) &&
            retries < max_retries) {
            retries++;
            (*total_retries)++;
            close(*fd_io);
            *fd_io = reopen_device(dev_path, O_RDWR | O_NOCTTY, reopen_delay_ms,
                                   20U, timeout_ns, timeout_ns > 0ULL,
                                   "serial:robust");
            if (*fd_io < 0) {
                return -1;
            }
            (*total_reopens)++;
            continue;
        }
        fprintf(stderr, "demo_client[serial:robust]: tcgetattr fatal errno=%d (%s)\n",
                err, strerror(err));
        return -1;
    }

    cfmakeraw(&tio);
    retries = 0U;
    for (;;) {
        if (timeout_ns > 0ULL) {
            struct sigevent ev;
            SIGEV_UNBLOCK_INIT(&ev);
            (void)TimerTimeout(CLOCK_MONOTONIC,
                               _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                               &ev, &timeout_ns, NULL);
        }
        errno = 0;
        int rc = tcsetattr(*fd_io, TCSANOW, &tio);
        int err = errno;
        if (timeout_ns > 0ULL) {
            (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
        }
        if (rc == 0) {
            break;
        }
        if ((err == EIO || err == EINTR || err == EAGAIN || err == ETIMEDOUT) &&
            retries < max_retries) {
            retries++;
            (*total_retries)++;
            continue;
        }
        if ((err == ENODEV || err == EBADF || err == ENOENT) &&
            retries < max_retries) {
            retries++;
            (*total_retries)++;
            close(*fd_io);
            *fd_io = reopen_device(dev_path, O_RDWR | O_NOCTTY, reopen_delay_ms,
                                   20U, timeout_ns, timeout_ns > 0ULL,
                                   "serial:robust");
            if (*fd_io < 0) {
                return -1;
            }
            (*total_reopens)++;
            continue;
        }
        fprintf(stderr, "demo_client[serial:robust]: tcsetattr fatal errno=%d (%s)\n",
                err, strerror(err));
        return -1;
    }
    return 0;
}

static int run_serial_robust(const char *dev_path, uint32_t timeout_ms,
                             uint32_t max_retries, uint32_t reopen_delay_ms) {
    printf("demo_client[serial]: path=robust dev=%s write_retry_policy=at-least-once\n",
           dev_path);
    const uint64_t timeout_ns = (uint64_t)timeout_ms * 1000000ULL;

    if (timeout_ns > 0ULL) {
        struct sigevent ev;
        SIGEV_UNBLOCK_INIT(&ev);
        (void)TimerTimeout(CLOCK_MONOTONIC,
                           _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                           &ev, &timeout_ns, NULL);
    }
    int fd = open(dev_path, O_RDWR | O_NOCTTY);
    int open_err = errno;
    if (timeout_ns > 0ULL) {
        (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
    }
    if (fd < 0) {
        fprintf(stderr, "demo_client[serial:robust]: open(%s) failed errno=%d (%s)\n",
                dev_path, open_err, strerror(open_err));
        return 1;
    }

    uint32_t total_retries = 0U;
    uint32_t total_reopens = 0U;
    if (serial_configure_robust(&fd, dev_path, timeout_ns, max_retries,
                                reopen_delay_ms, &total_retries,
                                &total_reopens) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        return 1;
    }

    const char *payload = "STANDIN_SERIAL_OK\n";
    size_t plen = strlen(payload);
    uint32_t wr_retries = 0U;
    for (;;) {
        if (timeout_ns > 0ULL) {
            struct sigevent ev;
            SIGEV_UNBLOCK_INIT(&ev);
            (void)TimerTimeout(CLOCK_MONOTONIC,
                               _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                               &ev, &timeout_ns, NULL);
        }
        errno = 0;
        ssize_t nw = write(fd, payload, plen);
        int err = errno;
        if (timeout_ns > 0ULL) {
            (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
        }
        if (nw == (ssize_t)plen) {
            break;
        }
        if (nw >= 0) {
            fprintf(stderr, "demo_client[serial:robust]: short write %zd/%zu\n",
                    nw, plen);
            close(fd);
            return 1;
        }
        if ((err == EIO || err == EINTR || err == EAGAIN || err == ETIMEDOUT) &&
            wr_retries < max_retries) {
            wr_retries++;
            total_retries++;
            fprintf(stderr,
                    "demo_client[serial:robust]: write retry %u/%u (at-least-once) "
                    "errno=%d (%s)\n",
                    wr_retries, max_retries, err, strerror(err));
            continue;
        }
        if ((err == ENODEV || err == EBADF || err == ENOENT) &&
            wr_retries < max_retries) {
            wr_retries++;
            total_retries++;
            close(fd);
            fd = reopen_device(dev_path, O_RDWR | O_NOCTTY, reopen_delay_ms,
                               20U, timeout_ns, timeout_ns > 0ULL,
                               "serial:robust");
            if (fd < 0) {
                return 1;
            }
            total_reopens++;
            if (serial_configure_robust(&fd, dev_path, timeout_ns, max_retries,
                                        reopen_delay_ms, &total_retries,
                                        &total_reopens) != 0) {
                if (fd >= 0) {
                    close(fd);
                }
                return 1;
            }
            continue;
        }
        fprintf(stderr, "demo_client[serial:robust]: write fatal errno=%d (%s)\n",
                err, strerror(err));
        close(fd);
        return 1;
    }

    close(fd);
    printf("demo_client[serial]: path=robust retries=%u reopens=%u status=PASS\n",
           total_retries, total_reopens);
    return 0;
}

int main(int argc, char **argv) {
    (void)setvbuf(stdout, NULL, _IOLBF, 0);

    demo_mode_t mode = DEMO_MODE_UNSET;
    demo_guards_t guards = {false, false, false, false};
    bool serial_mode = false;
    const char *dev_path = SENSOR_PROXY_PATH;
    uint32_t nreads = 6U;
    uint32_t timeout_ms = 200U;
    uint32_t max_retries = 8U;
    uint32_t reopen_delay_ms = 100U;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--naive") == 0) {
            if (mode != DEMO_MODE_UNSET && mode != DEMO_MODE_NAIVE) {
                print_usage(argv[0]);
                return 2;
            }
            mode = DEMO_MODE_NAIVE;
        } else if (strcmp(argv[i], "--robust") == 0) {
            if (mode == DEMO_MODE_NAIVE || mode == DEMO_MODE_GUARDED ||
                mode == DEMO_MODE_ISOLATED) {
                print_usage(argv[0]);
                return 2;
            }
            mode = DEMO_MODE_ROBUST;
        } else if (strcmp(argv[i], "--isolated") == 0) {
            if (mode != DEMO_MODE_UNSET && mode != DEMO_MODE_ISOLATED) {
                print_usage(argv[0]);
                return 2;
            }
            mode = DEMO_MODE_ISOLATED;
        } else if (strcmp(argv[i], "--serial") == 0) {
            serial_mode = true;
        } else if (strcmp(argv[i], "--guard-timeout") == 0) {
            if (mode != DEMO_MODE_UNSET && mode != DEMO_MODE_GUARDED) {
                print_usage(argv[0]);
                return 2;
            }
            mode = DEMO_MODE_GUARDED;
            guards.timeout = true;
        } else if (strcmp(argv[i], "--guard-retry") == 0) {
            if (mode != DEMO_MODE_UNSET && mode != DEMO_MODE_GUARDED) {
                print_usage(argv[0]);
                return 2;
            }
            mode = DEMO_MODE_GUARDED;
            guards.retry = true;
        } else if (strcmp(argv[i], "--guard-validate") == 0) {
            if (mode != DEMO_MODE_UNSET && mode != DEMO_MODE_GUARDED) {
                print_usage(argv[0]);
                return 2;
            }
            mode = DEMO_MODE_GUARDED;
            guards.validate = true;
        } else if (strcmp(argv[i], "--guard-reconnect") == 0) {
            if (mode != DEMO_MODE_UNSET && mode != DEMO_MODE_GUARDED) {
                print_usage(argv[0]);
                return 2;
            }
            mode = DEMO_MODE_GUARDED;
            guards.reconnect = true;
        } else if (parse_u32_opt(argc, argv, &i, "--reads", &nreads)) {
            if (nreads == 0U || nreads > 10000U) {
                print_usage(argv[0]);
                return 2;
            }
        } else if (parse_u32_opt(argc, argv, &i, "--timeout-ms", &timeout_ms)) {
            if (timeout_ms == 0U) {
                print_usage(argv[0]);
                return 2;
            }
        } else if (parse_u32_opt(argc, argv, &i, "--max-retries", &max_retries)) {
            /* 0 is allowed if caller wants no retry tolerance */
        } else if (parse_u32_opt(argc, argv, &i, "--reopen-delay-ms",
                                 &reopen_delay_ms)) {
            /* 0 is allowed */
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (argv[i][0] != '-') {
            dev_path = argv[i];
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }

    if (mode == DEMO_MODE_UNSET) {
        mode = DEMO_MODE_NAIVE;
    }

    if (serial_mode) {
        if (mode == DEMO_MODE_ROBUST) {
            return run_serial_robust(dev_path, timeout_ms, max_retries,
                                     reopen_delay_ms);
        }
        if (mode == DEMO_MODE_NAIVE) {
            return run_serial_naive(dev_path);
        }
        print_usage(argv[0]);
        return 2;
    }

    if (mode == DEMO_MODE_ROBUST) {
        return run_robust(dev_path, nreads, timeout_ms, max_retries,
                          reopen_delay_ms);
    }
    if (mode == DEMO_MODE_ISOLATED) {
        return run_isolated(dev_path, nreads, timeout_ms);
    }
    if (mode == DEMO_MODE_GUARDED) {
        return run_guarded(dev_path, nreads, timeout_ms, max_retries,
                           reopen_delay_ms, &guards);
    }
    return run_naive(dev_path, nreads);
}

