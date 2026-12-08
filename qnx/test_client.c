/* SPDX-License-Identifier: MIT */
/*
 * test_client.c - Deterministic M1/M5 Risk Gate client.
 * Exercises open, SET_CFG/GET_CFG/PING devctls, write calibration, multi-OCB
 * interleaved reads, fresh-fd open+read/devctl sequences, and optional
 * --timeout-ms N read TimerTimeout wrapper.
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "sensor_proto.h"

static void print_cfg(const char *tag, const sensor_cfg_t *cfg) {
    printf("%s: rate=%u seed=0x%08x mode=%u flags=%u gain=%d offset=%d\n",
           tag,
           cfg->sample_rate_hz,
           cfg->seed,
           (unsigned)cfg->mode,
           (unsigned)cfg->flags,
           cfg->gain_milli,
           cfg->offset_milli);
}

static void print_samples(const char *tag, const sensor_sample_t *samples,
                          size_t count) {
    for (size_t i = 0U; i < count; i++) {
        printf("%s[%zu]: seq=%u ch0=%d ch1=%d status=0x%08x\n",
               tag, i,
               samples[i].seq,
               samples[i].ch0_mv,
               samples[i].ch1_mv,
               samples[i].status);
    }
}

static ssize_t timed_read(int fd, void *buf, size_t nbytes,
                          uint64_t timeout_ns, int max_retries,
                          int *out_err) {
    int rd_err = 0;
    for (int attempt = 0; attempt <= max_retries; attempt++) {
        if (timeout_ns > 0ULL) {
            struct sigevent ev;
            SIGEV_UNBLOCK_INIT(&ev);
            (void)TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_REPLY,
                               &ev, &timeout_ns, NULL);
        }
        ssize_t nr = read(fd, buf, nbytes);
        rd_err = errno;
        if (timeout_ns > 0ULL) {
            (void)TimerTimeout(CLOCK_MONOTONIC, 0U, NULL, NULL, NULL);
        }
        if (nr >= 0) {
            if (out_err != NULL) {
                *out_err = 0;
            }
            return nr;
        }
        if ((rd_err == EINTR || rd_err == ETIMEDOUT) && attempt < max_retries) {
            fprintf(stderr, "test_client: read retry %d/%d errno=%d (%s)\n",
                    attempt + 1, max_retries, rd_err, strerror(rd_err));
            continue;
        }
        break;
    }
    if (out_err != NULL) {
        *out_err = rd_err;
    }
    return -1;
}

static int run_vanish_two_fd(const char *dev_path) {
    int fd1 = open(dev_path, O_RDWR);
    int err1 = errno;
    printf("fd1_open: fd=%d errno=%d (%s)\n", fd1, err1, strerror(err1));
    if (fd1 < 0) {
        return 1;
    }

    int fd2 = open(dev_path, O_RDWR);
    int err2 = errno;
    printf("fd2_open: fd=%d errno=%d (%s)\n", fd2, err2, strerror(err2));
    if (fd2 < 0) {
        close(fd1);
        return 1;
    }

    sensor_sample_t s1[4];
    errno = 0;
    ssize_t nr1 = read(fd1, s1, sizeof(s1));
    int rerr1 = errno;
    printf("fd1_read1: nr=%zd errno=%d (%s)\n", nr1, rerr1, strerror(rerr1));

    sensor_sample_t s1b[2];
    errno = 0;
    ssize_t nr2 = read(fd1, s1b, sizeof(s1b));
    int rerr2 = errno;
    printf("fd1_read2: nr=%zd errno=%d (%s)\n", nr2, rerr2, strerror(rerr2));

    sensor_sample_t s2[2];
    errno = 0;
    ssize_t nr_fd2 = read(fd2, s2, sizeof(s2));
    int rerr_fd2 = errno;
    printf("fd2_read: nr=%zd errno=%d (%s)\n",
           nr_fd2, rerr_fd2, strerror(rerr_fd2));

    sensor_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    int dev_info = 0;
    errno = 0;
    int dev_rc = devctl(fd2, DCMD_SENSOR_GET_CFG, &cfg, sizeof(cfg), &dev_info);
    int derr_fd2 = errno;
    printf("fd2_devctl: rc=%d (%s) errno=%d (%s)\n",
           dev_rc, strerror(dev_rc), derr_fd2, strerror(derr_fd2));

    close(fd2);
    close(fd1);
    return 0;
}

static int run_probe_read(const char *dev_path) {
    errno = 0;
    int fd = open(dev_path, O_RDONLY);
    int open_err = errno;
    printf("probe_open: fd=%d errno=%d (%s)\n",
           fd, open_err, strerror(open_err));
    if (fd < 0) {
        return 1;
    }

    sensor_sample_t s[1];
    errno = 0;
    ssize_t nr = read(fd, s, sizeof(s));
    int rd_err = errno;
    printf("probe_read: nr=%zd errno=%d (%s)\n",
           nr, rd_err, strerror(rd_err));
    if (nr == (ssize_t)sizeof(s)) {
        print_samples("probe_sample", s, 1U);
    }

    close(fd);
    return (nr == (ssize_t)sizeof(s)) ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *dev_path = SENSOR_PROXY_PATH;
    uint64_t timeout_ns = 0ULL;
    int max_retries = 0;
    bool vanish_two_fd = false;
    bool probe_read = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            unsigned long ms = strtoul(argv[++i], NULL, 10);
            timeout_ns = (uint64_t)ms * 1000000ULL;
        } else if (strncmp(argv[i], "--timeout-ms=", 13U) == 0) {
            unsigned long ms = strtoul(argv[i] + 13U, NULL, 10);
            timeout_ns = (uint64_t)ms * 1000000ULL;
        } else if (strcmp(argv[i], "--retry") == 0 && i + 1 < argc) {
            max_retries = (int)strtol(argv[++i], NULL, 10);
        } else if (strncmp(argv[i], "--retry=", 8U) == 0) {
            max_retries = (int)strtol(argv[i] + 8U, NULL, 10);
        } else if (strcmp(argv[i], "--vanish-two-fd") == 0) {
            vanish_two_fd = true;
        } else if (strcmp(argv[i], "--probe-read") == 0) {
            probe_read = true;
        } else if (argv[i][0] != '-') {
            dev_path = argv[i];
        } else {
            fprintf(stderr,
                    "Usage: %s [dev_path] [--timeout-ms N] [--retry N] "
                    "[--vanish-two-fd] [--probe-read]\n",
                    argv[0]);
            return 2;
        }
    }

    if (vanish_two_fd) {
        return run_vanish_two_fd(dev_path);
    }
    if (probe_read) {
        return run_probe_read(dev_path);
    }

    int fd1 = open(dev_path, O_RDWR);
    if (fd1 < 0) {
        fprintf(stderr, "test_client: open(%s) failed: %s\n",
                dev_path, strerror(errno));
        return 1;
    }

    sensor_cfg_t set_cfg = {
        .sample_rate_hz = 200U,
        .seed = 0x12345678U,
        .mode = SENSOR_MODE_RAMP,
        .flags = 0U,
        .gain_milli = 2000,
        .offset_milli = 50
    };
    int dev_info = 0;
    int rc = devctl(fd1, DCMD_SENSOR_SET_CFG, &set_cfg, sizeof(set_cfg),
                    &dev_info);
    if (rc != EOK) {
        fprintf(stderr, "test_client: DCMD_SENSOR_SET_CFG failed: %s\n",
                strerror(rc));
        close(fd1);
        return 1;
    }
    printf("set_cfg: rc=0 info=%d\n", dev_info);

    sensor_cfg_t got_cfg;
    memset(&got_cfg, 0, sizeof(got_cfg));
    rc = devctl(fd1, DCMD_SENSOR_GET_CFG, &got_cfg, sizeof(got_cfg), &dev_info);
    if (rc != EOK) {
        fprintf(stderr, "test_client: DCMD_SENSOR_GET_CFG failed: %s\n",
                strerror(rc));
        close(fd1);
        return 1;
    }
    print_cfg("get_cfg_1", &got_cfg);

    uint32_t ping_val = 0x13572468U;
    rc = devctl(fd1, DCMD_SENSOR_PING, &ping_val, sizeof(ping_val), &dev_info);
    if (rc != EOK) {
        fprintf(stderr, "test_client: DCMD_SENSOR_PING failed: %s\n",
                strerror(rc));
        close(fd1);
        return 1;
    }
    printf("ping: info=0x%08x reply=0x%08x\n", (unsigned)dev_info, ping_val);

    sensor_cal_t cal = {
        .offset_milli = 25,
        .gain_milli = 1500
    };
    ssize_t nw = write(fd1, &cal, sizeof(cal));
    if (nw != (ssize_t)sizeof(cal)) {
        fprintf(stderr, "test_client: write(cal) failed: nw=%zd err=%s\n",
                nw, strerror(errno));
        close(fd1);
        return 1;
    }
    printf("write_cal: nwritten=%zd\n", nw);

    memset(&got_cfg, 0, sizeof(got_cfg));
    rc = devctl(fd1, DCMD_SENSOR_GET_CFG, &got_cfg, sizeof(got_cfg), &dev_info);
    if (rc != EOK) {
        fprintf(stderr, "test_client: DCMD_SENSOR_GET_CFG(2) failed: %s\n",
                strerror(rc));
        close(fd1);
        return 1;
    }
    print_cfg("get_cfg_2", &got_cfg);

    int rd_err = 0;
    sensor_sample_t s1[4];
    ssize_t nr = timed_read(fd1, s1, sizeof(s1), timeout_ns, max_retries,
                            &rd_err);
    if (nr != (ssize_t)sizeof(s1)) {
        fprintf(stderr, "test_client: read(fd1, 4) failed: nr=%zd errno=%d (%s)\n",
                nr, rd_err, strerror(rd_err));
        close(fd1);
        return 1;
    }
    print_samples("fd1_batch1", s1, 4U);

    int fd2 = open(dev_path, O_RDONLY);
    if (fd2 < 0) {
        fprintf(stderr, "test_client: open(fd2) failed: %s\n",
                strerror(errno));
        close(fd1);
        return 1;
    }

    sensor_sample_t s2[2];
    nr = timed_read(fd2, s2, sizeof(s2), timeout_ns, max_retries, &rd_err);
    if (nr != (ssize_t)sizeof(s2)) {
        fprintf(stderr, "test_client: read(fd2, 2) failed: nr=%zd errno=%d (%s)\n",
                nr, rd_err, strerror(rd_err));
        close(fd2);
        close(fd1);
        return 1;
    }
    print_samples("fd2_batch1", s2, 2U);

    sensor_sample_t s1b[2];
    nr = timed_read(fd1, s1b, sizeof(s1b), timeout_ns, max_retries, &rd_err);
    if (nr != (ssize_t)sizeof(s1b)) {
        fprintf(stderr, "test_client: read(fd1, 2) failed: nr=%zd errno=%d (%s)\n",
                nr, rd_err, strerror(rd_err));
        close(fd2);
        close(fd1);
        return 1;
    }
    print_samples("fd1_batch2", s1b, 2U);

    close(fd2);
    close(fd1);

    /* Fresh fd immediate read + devctl test (combine/connect sequence sanity) */
    int fd3 = open(dev_path, O_RDONLY);
    if (fd3 < 0) {
        fprintf(stderr, "test_client: open(fd3) failed: %s\n",
                strerror(errno));
        return 1;
    }
    sensor_sample_t s3[1];
    nr = timed_read(fd3, s3, sizeof(s3), timeout_ns, max_retries, &rd_err);
    if (nr != (ssize_t)sizeof(s3)) {
        fprintf(stderr, "test_client: read(fd3, 1) failed: nr=%zd errno=%d (%s)\n",
                nr, rd_err, strerror(rd_err));
        close(fd3);
        return 1;
    }
    print_samples("fd3_fresh_read", s3, 1U);

    memset(&got_cfg, 0, sizeof(got_cfg));
    rc = devctl(fd3, DCMD_SENSOR_GET_CFG, &got_cfg, sizeof(got_cfg), &dev_info);
    if (rc != EOK) {
        fprintf(stderr, "test_client: devctl(fd3) failed: %s\n", strerror(rc));
        close(fd3);
        return 1;
    }
    print_cfg("fd3_fresh_cfg", &got_cfg);
    close(fd3);

    return 0;
}
