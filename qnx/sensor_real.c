/*
 * sensor_real.c - Deterministic synthetic QNX 8.0 sensor Resource Manager.
 * Target for M1 Risk Gate verification at /dev/sensor_real.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct sensor_ocb sensor_ocb_t;
#define IOFUNC_OCB_T sensor_ocb_t

#include <sys/iofunc.h>
#include <sys/dispatch.h>

#include "sensor_proto.h"

#define UNUSED(x) ((void)(x))
#define SENSOR_MAX_BATCH_SAMPLES 4096U

struct sensor_ocb {
    iofunc_ocb_t hdr;
    uint32_t     prng_state;
    uint32_t     sample_seq;
};

static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static sensor_cfg_t g_cfg = {
    .sample_rate_hz = 100U,
    .seed = 0x5154494EU,
    .mode = SENSOR_MODE_SINE,
    .flags = 0U,
    .gain_milli = 1000,
    .offset_milli = 0
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    UNUSED(sig);
    g_stop = 1;
}

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    if (x == 0U) {
        x = 0x5154494EU;
    }
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static sensor_ocb_t *sensor_ocb_calloc(resmgr_context_t *ctp,
                                       IOFUNC_ATTR_T *attr) {
    UNUSED(ctp);
    UNUSED(attr);

    sensor_ocb_t *ocb = calloc(1U, sizeof(*ocb));
    if (ocb == NULL) {
        return NULL;
    }

    pthread_mutex_lock(&g_cfg_lock);
    uint32_t seed = g_cfg.seed;
    pthread_mutex_unlock(&g_cfg_lock);

    ocb->prng_state = (seed != 0U) ? seed : 1U;
    ocb->sample_seq = 0U;
    return ocb;
}

static void sensor_ocb_free(sensor_ocb_t *ocb) {
    free(ocb);
}

static int sensor_io_read(resmgr_context_t *ctp, io_read_t *msg,
                          RESMGR_OCB_T *ocb) {
    static sensor_sample_t reply_buf[SENSOR_MAX_BATCH_SAMPLES];
    int nonblock = 0;

    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        return _RESMGR_ERRNO(status);
    }

    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return _RESMGR_ERRNO(ENOSYS);
    }

    size_t nbytes = _IO_READ_GET_NBYTES(msg);
    if (nbytes == 0U) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    size_t count = nbytes / sizeof(sensor_sample_t);
    if (count == 0U) {
        return _RESMGR_ERRNO(EINVAL);
    }
    if (count > SENSOR_MAX_BATCH_SAMPLES) {
        count = SENSOR_MAX_BATCH_SAMPLES;
    }

    pthread_mutex_lock(&g_cfg_lock);
    sensor_cfg_t cfg = g_cfg;
    pthread_mutex_unlock(&g_cfg_lock);

    for (size_t i = 0U; i < count; i++) {
        uint32_t seq = ocb->sample_seq++;
        uint32_t rnd = xorshift32(&ocb->prng_state);
        int32_t base0;
        int32_t base1;

        if (cfg.mode == SENSOR_MODE_RAMP) {
            base0 = (int32_t)((seq % 100U) * 10U);
            base1 = (int32_t)(rnd & 0x03FFU);
        } else {
            uint32_t phase = seq % 64U;
            uint32_t tri = (phase < 32U) ? phase : (64U - phase);
            base0 = (int32_t)(tri * 30U) + (int32_t)(rnd & 0x0FU);
            base1 = (int32_t)((rnd >> 8) & 0x03FFU);
        }

        reply_buf[i].seq = seq;
        reply_buf[i].ch0_mv =
            (int32_t)(((int64_t)base0 * cfg.gain_milli) / 1000) +
            cfg.offset_milli;
        reply_buf[i].ch1_mv =
            (int32_t)(((int64_t)base1 * cfg.gain_milli) / 1000) +
            cfg.offset_milli;
        reply_buf[i].status =
            ((uint32_t)cfg.mode) | ((uint32_t)cfg.flags << 16);
    }

    ocb->hdr.attr->flags |= IOFUNC_ATTR_ATIME;
    size_t out_bytes = count * sizeof(sensor_sample_t);
    _IO_SET_READ_NBYTES(ctp, (long)out_bytes);
    return _RESMGR_PTR(ctp, reply_buf, out_bytes);
}

static int sensor_io_write(resmgr_context_t *ctp, io_write_t *msg,
                           RESMGR_OCB_T *ocb) {
    int nonblock = 0;

    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        return _RESMGR_ERRNO(status);
    }

    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return _RESMGR_ERRNO(ENOSYS);
    }

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes != sizeof(sensor_cal_t)) {
        return _RESMGR_ERRNO(EINVAL);
    }

    sensor_cal_t cal;
    ssize_t rbytes = resmgr_msgread(ctp, &cal, sizeof(cal),
                                    ctp->offset + sizeof(msg->i));
    if (rbytes != (ssize_t)sizeof(cal)) {
        return _RESMGR_ERRNO(EFAULT);
    }

    pthread_mutex_lock(&g_cfg_lock);
    g_cfg.offset_milli = cal.offset_milli;
    g_cfg.gain_milli = cal.gain_milli;
    pthread_mutex_unlock(&g_cfg_lock);

    ocb->hdr.attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    _IO_SET_WRITE_NBYTES(ctp, (long)sizeof(cal));
    return _RESMGR_ERRNO(EOK);
}

static int sensor_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg,
                            RESMGR_OCB_T *ocb) {
    static struct {
        struct _io_devctl_reply hdr;
        sensor_cfg_t            cfg;
    } get_rep;

    static struct {
        struct _io_devctl_reply hdr;
        uint32_t                val;
    } ping_rep;

    int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }

    switch (msg->i.dcmd) {
    case DCMD_SENSOR_GET_CFG: {
        if (msg->i.nbytes < sizeof(sensor_cfg_t)) {
            return _RESMGR_ERRNO(EINVAL);
        }
        memset(&get_rep, 0, sizeof(get_rep));
        pthread_mutex_lock(&g_cfg_lock);
        get_rep.cfg = g_cfg;
        pthread_mutex_unlock(&g_cfg_lock);
        get_rep.hdr.ret_val = 0;
        get_rep.hdr.nbytes = sizeof(sensor_cfg_t);
        _RESMGR_STATUS(ctp, EOK);
        return _RESMGR_PTR(ctp, &get_rep, sizeof(get_rep));
    }

    case DCMD_SENSOR_SET_CFG: {
        if (msg->i.nbytes != sizeof(sensor_cfg_t)) {
            return _RESMGR_ERRNO(EINVAL);
        }
        sensor_cfg_t next_cfg;
        ssize_t rbytes = resmgr_msgread(ctp, &next_cfg, sizeof(next_cfg),
                                        ctp->offset + sizeof(msg->i));
        if (rbytes != (ssize_t)sizeof(next_cfg)) {
            return _RESMGR_ERRNO(EFAULT);
        }
        pthread_mutex_lock(&g_cfg_lock);
        g_cfg = next_cfg;
        pthread_mutex_unlock(&g_cfg_lock);

        ocb->prng_state = (next_cfg.seed != 0U) ? next_cfg.seed : 1U;
        ocb->sample_seq = 0U;

        memset(&msg->o, 0, sizeof(msg->o));
        msg->o.ret_val = 0;
        msg->o.nbytes = 0U;
        _RESMGR_STATUS(ctp, EOK);
        return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o));
    }

    case DCMD_SENSOR_PING: {
        if (msg->i.nbytes != sizeof(uint32_t)) {
            return _RESMGR_ERRNO(EINVAL);
        }
        uint32_t val = 0U;
        ssize_t rbytes = resmgr_msgread(ctp, &val, sizeof(val),
                                        ctp->offset + sizeof(msg->i));
        if (rbytes != (ssize_t)sizeof(val)) {
            return _RESMGR_ERRNO(EFAULT);
        }
        memset(&ping_rep, 0, sizeof(ping_rep));
        ping_rep.hdr.ret_val = (int32_t)(val & 0x7FFFFFFFU);
        ping_rep.hdr.nbytes = sizeof(uint32_t);
        ping_rep.val = val ^ 0xA5A55A5AU;
        _RESMGR_STATUS(ctp, EOK);
        return _RESMGR_PTR(ctp, &ping_rep, sizeof(ping_rep));
    }

    default:
        return _RESMGR_ERRNO(ENOSYS);
    }
}

static void print_usage(const char *prog) {
    fprintf(stderr, "Usage: %s [--mount <path>] [--seed <hex-or-dec>]\n", prog);
}

int main(int argc, char **argv) {
    const char *mount_path = SENSOR_REAL_PATH;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--mount") == 0 && i + 1 < argc) {
            mount_path = argv[++i];
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            unsigned long s = strtoul(argv[++i], NULL, 0);
            g_cfg.seed = (uint32_t)s;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("sensor_real: dispatch_create");
        return 1;
    }

    resmgr_attr_t resmgr_attr;
    memset(&resmgr_attr, 0, sizeof(resmgr_attr));
    resmgr_attr.nparts_max = 2U;
    resmgr_attr.msg_max_size = 2048U;

    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = sensor_io_read;
    io_funcs.write = sensor_io_write;
    io_funcs.devctl = sensor_io_devctl;

    static iofunc_funcs_t ocb_funcs = {
        _IOFUNC_NFUNCS,
        sensor_ocb_calloc,
        sensor_ocb_free,
        NULL,
        NULL,
        NULL
    };

    iofunc_mount_t mount;
    iofunc_mount_init(&mount, sizeof(mount));
    mount.funcs = &ocb_funcs;

    iofunc_attr_t attr;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    attr.mount = &mount;

    int resmgr_id = resmgr_attach(dpp, &resmgr_attr, mount_path,
                                  _FTYPE_ANY, 0U,
                                  &connect_funcs, &io_funcs, &attr);
    if (resmgr_id == -1) {
        perror("sensor_real: resmgr_attach");
        dispatch_destroy(dpp);
        return 1;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) {
        perror("sensor_real: dispatch_context_alloc");
        resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL);
        dispatch_destroy(dpp);
        return 1;
    }

    fprintf(stderr, "sensor_real: mounted on %s (seed=0x%08x)\n",
            mount_path, g_cfg.seed);

    while (!g_stop) {
        dispatch_context_t *ready = dispatch_block(ctp);
        if (ready == NULL) {
            if (errno == EINTR && g_stop) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            perror("sensor_real: dispatch_block");
            break;
        }
        dispatch_handler(ready);
    }

    dispatch_context_free(ctp);
    resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL);
    dispatch_destroy(dpp);
    fprintf(stderr, "sensor_real: exiting cleanly\n");
    return 0;
}
