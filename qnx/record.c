/* SPDX-License-Identifier: MIT */
/*
 * record.c - QNX 8.0 forwarding Resource Manager and binary trace recorder.
 * Absorbs standin_proxy.c (per-OCB backend fd, thread pool, TimerTimeout)
 * and records every open/close/read/write/devctl via core/trace under a mutex.
 *
 * Limitations:
 * - devctl() structs containing embedded pointers are unsupported (returns
 *   EINVAL for oversized/truncated payloads; pointer targets cannot be
 *   marshaled across process boundaries).
 * - Per-request payloads are capped at RECORD_MAX_IO (64 KiB); reads/writes
 *   beyond 64 KiB return a short transfer.
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dcmd_all.h>
#include <sys/neutrino.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "qnx_priv.h"

typedef struct record_ocb record_ocb_t;
#define IOFUNC_OCB_T record_ocb_t

#include <sys/iofunc.h>

#ifdef THREAD_POOL_PARAM_T
#undef THREAD_POOL_PARAM_T
#endif
#define THREAD_POOL_PARAM_T dispatch_context_t

#ifdef THREAD_POOL_HANDLE_T
#undef THREAD_POOL_HANDLE_T
#endif
#define THREAD_POOL_HANDLE_T dispatch_t

#include <sys/dispatch.h>

#include "fwd_common.h"
#include "qnx_log.h"
#include "standin_version.h"
#include "trace.h"

#define UNUSED(x) ((void)(x))

#define RECORD_DEFAULT_TIMEOUT_MS 2000U
#define RECORD_MAX_IO             TRACE_MAX_PAYLOAD

struct record_ocb {
    iofunc_ocb_t hdr;
    int          backend_fd;
    uint32_t     ocb_id;
};

typedef struct record_tls_buf {
    int      pending_backend_fd;
    uint32_t pending_ocb_id;
    uint8_t  reply_buf[sizeof(struct _io_devctl_reply) + RECORD_MAX_IO];
    uint8_t  devctl_in[RECORD_MAX_IO];
} record_tls_buf_t;

static const char *g_target_path = NULL;
static uint64_t g_backend_timeout_ns =
    (uint64_t)RECORD_DEFAULT_TIMEOUT_MS * 1000000ULL;
static bool g_verbose = false;
static pthread_key_t g_tls_key;

static pthread_mutex_t g_trace_lock = PTHREAD_MUTEX_INITIALIZER;
static trace_writer_t *g_writer = NULL;
static uint32_t g_seq = 0U;
static struct timespec g_prev_ts;
static bool g_has_prev_ts = false;

static atomic_uint_fast32_t g_next_ocb_id = 1;
static uint16_t g_trace_version = TRACE_VERSION;
static mode_t g_dev_mode = 0660;

static record_tls_buf_t *record_get_tls(void) {
    record_tls_buf_t *tls = pthread_getspecific(g_tls_key);
    if (tls == NULL) {
        tls = calloc(1U, sizeof(*tls));
        if (tls == NULL) {
            return NULL;
        }
        tls->pending_backend_fd = -1;
        tls->pending_ocb_id = 0U;
        if (pthread_setspecific(g_tls_key, tls) != 0) {
            free(tls);
            return NULL;
        }
    }
    return tls;
}

static atomic_uint_fast64_t g_timeout_count = 0;

static void note_timeout(const char *op_name, uint32_t extra) {
    uint64_t count = atomic_fetch_add(&g_timeout_count, 1ULL) + 1ULL;
    fprintf(stderr,
            "standin record: backend timeout during %s (extra=0x%x, total=%llu)\n",
            op_name, extra, (unsigned long long)count);
    qnx_log_msg(SLOG2_WARNING,
                "standin record: backend timeout during %s (extra=0x%x, total=%llu)",
                op_name, extra, (unsigned long long)count);
}

static uint64_t timespec_diff_ns(const struct timespec *a,
                                 const struct timespec *b) {
    int64_t sec = (int64_t)a->tv_sec - (int64_t)b->tv_sec;
    int64_t nsec = (int64_t)a->tv_nsec - (int64_t)b->tv_nsec;
    int64_t total = sec * 1000000000LL + nsec;
    return (total > 0) ? (uint64_t)total : 0ULL;
}

static void record_append_trace(uint8_t op, uint32_t ocb_id,
                                uint32_t flags_or_dcmd, int32_t ret,
                                int32_t err, const uint8_t *in, uint32_t in_len,
                                const uint8_t *out, uint32_t out_len) {
    struct timespec now;
    (void)clock_gettime(CLOCK_MONOTONIC, &now);

    pthread_mutex_lock(&g_trace_lock);
    if (g_writer != NULL) {
        uint64_t delta_ns = 0ULL;
        if (g_has_prev_ts) {
            delta_ns = timespec_diff_ns(&now, &g_prev_ts);
        }
        g_prev_ts = now;
        g_has_prev_ts = true;

        trace_record_t rec;
        memset(&rec, 0, sizeof(rec));
        rec.op = op;
        rec.seq = ++g_seq;
        rec.ocb_id = ocb_id;
        rec.t_delta_ns = delta_ns;
        rec.flags_or_dcmd = flags_or_dcmd;
        rec.ret = ret;
        rec.err = err;
        rec.in_len = in_len;
        rec.out_len = out_len;
        rec.in = (uint8_t *)(uintptr_t)in;
        rec.out = (uint8_t *)(uintptr_t)out;

        trace_status_t st = trace_writer_append(g_writer, &rec);
        if (st != TRACE_OK) {
            fprintf(stderr, "standin record: trace_writer_append failed (%d)\n",
                    (int)st);
        }
    }
    pthread_mutex_unlock(&g_trace_lock);
}

static record_ocb_t *record_ocb_calloc(resmgr_context_t *ctp,
                                       IOFUNC_ATTR_T *attr) {
    UNUSED(ctp);
    UNUSED(attr);

    record_tls_buf_t *tls = record_get_tls();
    record_ocb_t *ocb = calloc(1U, sizeof(*ocb));
    if (ocb == NULL) {
        return NULL;
    }

    if (tls != NULL) {
        ocb->backend_fd = tls->pending_backend_fd;
        ocb->ocb_id = tls->pending_ocb_id;
        tls->pending_backend_fd = -1;
        tls->pending_ocb_id = 0U;
    } else {
        ocb->backend_fd = -1;
        ocb->ocb_id = 0U;
    }
    return ocb;
}

static void record_ocb_free(record_ocb_t *ocb) {
    if (ocb == NULL) {
        return;
    }
    if (ocb->backend_fd >= 0) {
        fwd_arm_backend_timeout(g_backend_timeout_ns);
        int rc = close(ocb->backend_fd);
        int cl_err = errno;
        fwd_disarm_backend_timeout();

        if (rc < 0 && cl_err == ETIMEDOUT) {
            note_timeout("close", ocb->ocb_id);
        }
        int32_t rec_ret = (rc == 0) ? 0 : -1;
        int32_t rec_err = (rc == 0) ? 0 : ((cl_err != 0) ? cl_err : EIO);
        record_append_trace(TRACE_OP_CLOSE, ocb->ocb_id, 0U,
                            rec_ret, rec_err, NULL, 0U, NULL, 0U);
        ocb->backend_fd = -1;
    }
    free(ocb);
}

static int record_io_open(resmgr_context_t *ctp, io_open_t *msg,
                          RESMGR_HANDLE_T *attr, void *extra) {
    record_tls_buf_t *tls = record_get_tls();
    if (tls == NULL) {
        return _RESMGR_ERRNO(ENOMEM);
    }

    int oflag = fwd_oflag_from_ioflag(msg->connect.ioflag,
                                      msg->connect.subtype);
    fwd_arm_backend_timeout(g_backend_timeout_ns);
    int bfd = open(g_target_path, oflag);
    int open_err = errno;
    fwd_disarm_backend_timeout();

    if (bfd < 0) {
        int err = (open_err != 0) ? open_err : EIO;
        if (open_err == ETIMEDOUT) {
            note_timeout("open", (uint32_t)oflag);
        }
        record_append_trace(TRACE_OP_OPEN, 0U, (uint32_t)oflag,
                            -1, err, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(err);
    }

    uint32_t ocb_id = (uint32_t)atomic_fetch_add(&g_next_ocb_id, 1U);
    tls->pending_backend_fd = bfd;
    tls->pending_ocb_id = ocb_id;

    int status = iofunc_open_default(ctp, msg, attr, extra);
    if (tls->pending_backend_fd >= 0) {
        fwd_arm_backend_timeout(g_backend_timeout_ns);
        (void)close(tls->pending_backend_fd);
        fwd_disarm_backend_timeout();
        tls->pending_backend_fd = -1;
        tls->pending_ocb_id = 0U;
    }

    if (status == EOK) {
        record_append_trace(TRACE_OP_OPEN, ocb_id, (uint32_t)oflag,
                            0, 0, NULL, 0U, NULL, 0U);
        if (g_verbose) {
            fprintf(stderr,
                    "standin record: open ocb=%u subtype=%u oflag=0x%x fd=%d\n",
                    ocb_id, (unsigned)msg->connect.subtype,
                    (unsigned)oflag, bfd);
        }
    } else {
        int err = (status > 0) ? status : EIO;
        record_append_trace(TRACE_OP_OPEN, ocb_id, (uint32_t)oflag,
                            -1, err, NULL, 0U, NULL, 0U);
    }
    return status;
}

static int record_io_close_ocb(resmgr_context_t *ctp, void *reserved,
                               RESMGR_OCB_T *ocb) {
    UNUSED(reserved);
    if (g_verbose) {
        fprintf(stderr, "standin record: close_ocb ocb=%u fd=%d\n",
                ocb->ocb_id, ocb->backend_fd);
    }
    return iofunc_close_ocb_default(ctp, NULL, &ocb->hdr);
}

static int record_io_read(resmgr_context_t *ctp, io_read_t *msg,
                          RESMGR_OCB_T *ocb) {
    int nonblock = 0;
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        return _RESMGR_ERRNO(status);
    }

    size_t req_nbytes = _IO_READ_GET_NBYTES(msg);
    uint32_t rec_req = (req_nbytes > (size_t)UINT32_MAX)
                           ? UINT32_MAX
                           : (uint32_t)req_nbytes;

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        fprintf(stderr, "standin record: unsupported read xtype=0x%x\n", xtype);
        record_append_trace(TRACE_OP_READ, ocb->ocb_id, rec_req,
                            -1, ENOSYS, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(ENOSYS);
    }

    if (ocb->backend_fd < 0) {
        record_append_trace(TRACE_OP_READ, ocb->ocb_id, rec_req,
                            -1, EBADF, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(EBADF);
    }

    if (req_nbytes == 0U) {
        record_append_trace(TRACE_OP_READ, ocb->ocb_id, 0U,
                            0, 0, NULL, 0U, NULL, 0U);
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    size_t nbytes = (req_nbytes > RECORD_MAX_IO) ? RECORD_MAX_IO : req_nbytes;
    record_tls_buf_t *tls = record_get_tls();
    if (tls == NULL) {
        record_append_trace(TRACE_OP_READ, ocb->ocb_id, rec_req,
                            -1, ENOMEM, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(ENOMEM);
    }

    fwd_arm_backend_timeout(g_backend_timeout_ns);
    ssize_t nread = read(ocb->backend_fd, tls->reply_buf, nbytes);
    int rd_err = errno;
    fwd_disarm_backend_timeout();

    if (nread < 0) {
        int err = (rd_err != 0) ? rd_err : EIO;
        if (rd_err == ETIMEDOUT) {
            note_timeout("read", rec_req);
        }
        record_append_trace(TRACE_OP_READ, ocb->ocb_id, rec_req,
                            -1, err, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(err);
    }

    iofunc_attr_lock(ocb->hdr.attr);
    ocb->hdr.attr->flags |= IOFUNC_ATTR_ATIME;
    iofunc_attr_unlock(ocb->hdr.attr);

    record_append_trace(TRACE_OP_READ, ocb->ocb_id, rec_req,
                        (int32_t)nread, 0,
                        NULL, 0U,
                        (nread > 0) ? tls->reply_buf : NULL,
                        (uint32_t)nread);

    if (g_verbose) {
        fprintf(stderr, "standin record: read ocb=%u req=%zu got=%zd\n",
                ocb->ocb_id, req_nbytes, nread);
    }

    _IO_SET_READ_NBYTES(ctp, (long)nread);
    if (nread == 0) {
        return _RESMGR_NPARTS(0);
    }
    return _RESMGR_PTR(ctp, tls->reply_buf, (size_t)nread);
}

static int record_io_write(resmgr_context_t *ctp, io_write_t *msg,
                           RESMGR_OCB_T *ocb) {
    int nonblock = 0;
    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        fprintf(stderr, "standin record: unsupported write xtype=0x%x\n",
                xtype);
        record_append_trace(TRACE_OP_WRITE, ocb->ocb_id, xtype,
                            -1, ENOSYS, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(ENOSYS);
    }

    if (ocb->backend_fd < 0) {
        record_append_trace(TRACE_OP_WRITE, ocb->ocb_id, 0U,
                            -1, EBADF, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(EBADF);
    }

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes == 0U) {
        record_append_trace(TRACE_OP_WRITE, ocb->ocb_id, 0U,
                            0, 0, NULL, 0U, NULL, 0U);
        _IO_SET_WRITE_NBYTES(ctp, 0);
        return _RESMGR_ERRNO(EOK);
    }
    if (nbytes > RECORD_MAX_IO) {
        nbytes = RECORD_MAX_IO;
    }

    record_tls_buf_t *tls = record_get_tls();
    if (tls == NULL) {
        record_append_trace(TRACE_OP_WRITE, ocb->ocb_id, 0U,
                            -1, ENOMEM, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(ENOMEM);
    }

    ssize_t rbytes = resmgr_msgread(ctp, tls->reply_buf, nbytes,
                                    ctp->offset + sizeof(msg->i));
    if (rbytes < 0) {
        int msg_err = errno;
        int err = (msg_err != 0) ? msg_err : EFAULT;
        record_append_trace(TRACE_OP_WRITE, ocb->ocb_id, 0U,
                            -1, err, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(err);
    }
    if ((size_t)rbytes < nbytes) {
        record_append_trace(TRACE_OP_WRITE, ocb->ocb_id, 0U,
                            -1, EFAULT, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(EFAULT);
    }

    fwd_arm_backend_timeout(g_backend_timeout_ns);
    ssize_t nwritten = write(ocb->backend_fd, tls->reply_buf, (size_t)rbytes);
    int wr_err = errno;
    fwd_disarm_backend_timeout();

    if (nwritten < 0) {
        int err = (wr_err != 0) ? wr_err : EIO;
        if (wr_err == ETIMEDOUT) {
            note_timeout("write", (uint32_t)rbytes);
        }
        record_append_trace(TRACE_OP_WRITE, ocb->ocb_id, 0U,
                            -1, err, tls->reply_buf, (uint32_t)rbytes,
                            NULL, 0U);
        return _RESMGR_ERRNO(err);
    }

    iofunc_attr_lock(ocb->hdr.attr);
    ocb->hdr.attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    iofunc_attr_unlock(ocb->hdr.attr);

    record_append_trace(TRACE_OP_WRITE, ocb->ocb_id, 0U,
                        (int32_t)nwritten, 0,
                        tls->reply_buf, (uint32_t)rbytes, NULL, 0U);

    if (g_verbose) {
        fprintf(stderr, "standin record: write ocb=%u req=%zu wrote=%zd\n",
                ocb->ocb_id, nbytes, nwritten);
    }

    _IO_SET_WRITE_NBYTES(ctp, (long)nwritten);
    return _RESMGR_ERRNO(EOK);
}

static int record_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg,
                            RESMGR_OCB_T *ocb) {
    int dcmd = msg->i.dcmd;

    /* Mirror DCMD_ALL_SETFLAGS to the backend fd instead of handling locally. */
    if (dcmd != DCMD_ALL_SETFLAGS) {
        int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
        if (status != _RESMGR_DEFAULT) {
            return status;
        }
    }

    if (ocb->backend_fd < 0) {
        record_append_trace(TRACE_OP_DEVCTL, ocb->ocb_id, (uint32_t)dcmd,
                            -1, EBADF, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(EBADF);
    }

    unsigned dir = (unsigned)get_device_direction(dcmd);
    size_t nbytes = msg->i.nbytes;
    if (nbytes > RECORD_MAX_IO) {
        record_append_trace(TRACE_OP_DEVCTL, ocb->ocb_id, (uint32_t)dcmd,
                            -1, EINVAL, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(EINVAL);
    }

    record_tls_buf_t *tls = record_get_tls();
    if (tls == NULL) {
        record_append_trace(TRACE_OP_DEVCTL, ocb->ocb_id, (uint32_t)dcmd,
                            -1, ENOMEM, NULL, 0U, NULL, 0U);
        return _RESMGR_ERRNO(ENOMEM);
    }

    struct _io_devctl_reply *rep = (struct _io_devctl_reply *)tls->reply_buf;
    uint8_t *payload = tls->reply_buf + sizeof(*rep);
    uint8_t *in_copy = tls->devctl_in;
    uint32_t in_len = 0U;

    if ((dir & (unsigned)DEVDIR_TO) != 0U && nbytes > 0U) {
        ssize_t rbytes = resmgr_msgread(ctp, payload, nbytes,
                                        ctp->offset + sizeof(msg->i));
        if (rbytes < 0) {
            int msg_err = errno;
            int err = (msg_err != 0) ? msg_err : EFAULT;
            record_append_trace(TRACE_OP_DEVCTL, ocb->ocb_id, (uint32_t)dcmd,
                                -1, err, NULL, 0U, NULL, 0U);
            return _RESMGR_ERRNO(err);
        }
        if ((size_t)rbytes < nbytes) {
            record_append_trace(TRACE_OP_DEVCTL, ocb->ocb_id, (uint32_t)dcmd,
                                -1, EINVAL, NULL, 0U, NULL, 0U);
            return _RESMGR_ERRNO(EINVAL);
        }
        in_len = (uint32_t)nbytes;
        memcpy(in_copy, payload, in_len);
    } else if (nbytes > 0U) {
        memset(payload, 0, nbytes);
    }

    void *dev_arg = (nbytes > 0U) ? (void *)payload : NULL;
    int dev_info = 0;

    fwd_arm_backend_timeout(g_backend_timeout_ns);
    int dc_rc = devctl(ocb->backend_fd, dcmd, dev_arg, nbytes, &dev_info);
    fwd_disarm_backend_timeout();

    if (dc_rc != EOK) {
        if (dc_rc == ETIMEDOUT) {
            note_timeout("devctl", (uint32_t)dcmd);
        }
        record_append_trace(TRACE_OP_DEVCTL, ocb->ocb_id, (uint32_t)dcmd,
                            -1, dc_rc,
                            (in_len > 0U) ? in_copy : NULL, in_len,
                            NULL, 0U);
        return _RESMGR_ERRNO(dc_rc);
    }

    size_t out_bytes = ((dir & (unsigned)DEVDIR_FROM) != 0U) ? nbytes : 0U;
    record_append_trace(TRACE_OP_DEVCTL, ocb->ocb_id, (uint32_t)dcmd,
                        (int32_t)dev_info, 0,
                        (in_len > 0U) ? in_copy : NULL, in_len,
                        (out_bytes > 0U) ? payload : NULL,
                        (uint32_t)out_bytes);

    memset(rep, 0, sizeof(*rep));
    rep->ret_val = dev_info;
    rep->nbytes = (uint32_t)out_bytes;

    if (g_verbose) {
        fprintf(stderr,
                "standin record: devctl ocb=%u dcmd=0x%08x nbytes=%zu ret=%d\n",
                ocb->ocb_id, (unsigned)dcmd, nbytes, dev_info);
    }

    _RESMGR_STATUS(ctp, EOK);
    return _RESMGR_PTR(ctp, tls->reply_buf, sizeof(*rep) + out_bytes);
}

static void print_record_usage(void) {
    fprintf(stderr,
            "Usage: standin record --target <path> --mount <path> --out <trace.bin> "
            "[--timeout-ms <ms>] [--crc] [--mode <octal>] [--uid <id>] "
            "[--gid <id>] [-v] [-V]\n");
}

enum {
    REC_OPT_TARGET = 256,
    REC_OPT_MOUNT,
    REC_OPT_OUT,
    REC_OPT_TIMEOUT_MS,
    REC_OPT_CRC,
    REC_OPT_MODE,
    REC_OPT_UID,
    REC_OPT_GID
};

int standin_record_main(int argc, char **argv) {
    const char *mount_path = NULL;
    const char *out_path = NULL;
    bool has_uid = false;
    bool has_gid = false;
    uid_t dev_uid = 0;
    gid_t dev_gid = 0;

    static const struct option long_opts[] = {
        {"target", required_argument, NULL, REC_OPT_TARGET},
        {"mount", required_argument, NULL, REC_OPT_MOUNT},
        {"out", required_argument, NULL, REC_OPT_OUT},
        {"timeout-ms", required_argument, NULL, REC_OPT_TIMEOUT_MS},
        {"crc", no_argument, NULL, REC_OPT_CRC},
        {"mode", required_argument, NULL, REC_OPT_MODE},
        {"uid", required_argument, NULL, REC_OPT_UID},
        {"gid", required_argument, NULL, REC_OPT_GID},
        {"verbose", no_argument, NULL, 'v'},
        {"version", no_argument, NULL, 'V'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };

    optind = 1;
    opterr = 0;
    int ch = -1;
    while ((ch = getopt_long(argc, argv, "vVh", long_opts, NULL)) != -1) {
        switch (ch) {
        case REC_OPT_TARGET:
            g_target_path = optarg;
            break;
        case REC_OPT_MOUNT:
            mount_path = optarg;
            break;
        case REC_OPT_OUT:
            out_path = optarg;
            break;
        case REC_OPT_TIMEOUT_MS: {
            uint32_t ms = 0U;
            if (standin_parse_u32_base(optarg, 10, UINT32_MAX, &ms) != 0) {
                fprintf(stderr, "standin record: invalid --timeout-ms %s\n",
                        optarg);
                return 2;
            }
            g_backend_timeout_ns = (uint64_t)ms * 1000000ULL;
            break;
        }
        case REC_OPT_CRC:
            g_trace_version = TRACE_VERSION_CRC;
            break;
        case REC_OPT_MODE: {
            uint32_t mval = 0U;
            if (standin_parse_u32_base(optarg, 8, 07777U, &mval) != 0) {
                fprintf(stderr, "standin record: invalid octal --mode %s\n",
                        optarg);
                return 2;
            }
            g_dev_mode = (mode_t)mval;
            break;
        }
        case REC_OPT_UID: {
            uint32_t uval = 0U;
            if (standin_parse_u32_base(optarg, 10, UINT32_MAX, &uval) != 0) {
                fprintf(stderr, "standin record: invalid --uid %s\n", optarg);
                return 2;
            }
            dev_uid = (uid_t)uval;
            has_uid = true;
            break;
        }
        case REC_OPT_GID: {
            uint32_t gval = 0U;
            if (standin_parse_u32_base(optarg, 10, UINT32_MAX, &gval) != 0) {
                fprintf(stderr, "standin record: invalid --gid %s\n", optarg);
                return 2;
            }
            dev_gid = (gid_t)gval;
            has_gid = true;
            break;
        }
        case 'v':
            g_verbose = true;
            break;
        case 'V':
            printf("standin %s\n", STANDIN_VERSION);
            return 0;
        case 'h':
            print_record_usage();
            return 0;
        default:
            print_record_usage();
            return 2;
        }
    }
    if (optind < argc) {
        print_record_usage();
        return 2;
    }

    if (g_target_path == NULL || mount_path == NULL || out_path == NULL) {
        print_record_usage();
        return 2;
    }

    qnx_log_init("standin_record");

    struct timespec wall_ts;
    (void)clock_gettime(CLOCK_REALTIME, &wall_ts);
    uint64_t wall_ns = (uint64_t)wall_ts.tv_sec * 1000000000ULL +
                       (uint64_t)wall_ts.tv_nsec;

    trace_status_t tst = trace_writer_open_version(&g_writer, out_path, wall_ns,
                                                   g_trace_version);
    if (tst != TRACE_OK) {
        fprintf(stderr, "standin record: failed to open trace %s (%d)\n",
                out_path, (int)tst);
        return 1;
    }

    if (pthread_key_create(&g_tls_key, free) != 0) {
        perror("standin record: pthread_key_create");
        (void)trace_writer_close(g_writer);
        g_writer = NULL;
        return 1;
    }

    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, SIGINT);
    sigaddset(&sigset, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &sigset, NULL) != 0) {
        perror("standin record: pthread_sigmask");
        (void)trace_writer_close(g_writer);
        g_writer = NULL;
        return 1;
    }

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("standin record: dispatch_create");
        (void)trace_writer_close(g_writer);
        g_writer = NULL;
        return 1;
    }

    resmgr_attr_t resmgr_attr;
    memset(&resmgr_attr, 0, sizeof(resmgr_attr));
    resmgr_attr.nparts_max = 4U;
    resmgr_attr.msg_max_size = 2048U;

    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    connect_funcs.open = record_io_open;
    io_funcs.close_ocb = record_io_close_ocb;
    io_funcs.read = record_io_read;
    io_funcs.write = record_io_write;
    io_funcs.devctl = record_io_devctl;

    static iofunc_funcs_t ocb_funcs = {
        _IOFUNC_NFUNCS,
        record_ocb_calloc,
        record_ocb_free,
        NULL,
        NULL,
        NULL
    };

    iofunc_mount_t mount;
    iofunc_mount_init(&mount, sizeof(mount));
    mount.funcs = &ocb_funcs;

    iofunc_attr_t attr;
    iofunc_attr_init(&attr, S_IFCHR | g_dev_mode, NULL, NULL);
    if (has_uid) {
        attr.uid = dev_uid;
    }
    if (has_gid) {
        attr.gid = dev_gid;
    }
    attr.mount = &mount;

    int resmgr_id = resmgr_attach(dpp, &resmgr_attr, mount_path,
                                  _FTYPE_ANY, 0U,
                                  &connect_funcs, &io_funcs, &attr);
    if (resmgr_id == -1) {
        perror("standin record: resmgr_attach");
        dispatch_destroy(dpp);
        (void)trace_writer_close(g_writer);
        g_writer = NULL;
        return 1;
    }
    standin_drop_rm_abilities(false);

    thread_pool_attr_t pool_attr;
    memset(&pool_attr, 0, sizeof(pool_attr));
    pool_attr.handle = dpp;
    pool_attr.context_alloc = dispatch_context_alloc;
    pool_attr.block_func = dispatch_block;
    pool_attr.unblock_func = dispatch_unblock;
    pool_attr.handler_func = dispatch_handler;
    pool_attr.context_free = dispatch_context_free;
    pool_attr.lo_water = 2U;
    pool_attr.hi_water = 4U;
    pool_attr.increment = 1U;
    pool_attr.maximum = 8U;
    pool_attr.tid_name = "standin_record";

    thread_pool_t *tpp = thread_pool_create(&pool_attr, 0U);
    if (tpp == NULL) {
        perror("standin record: thread_pool_create");
        resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        dispatch_destroy(dpp);
        (void)trace_writer_close(g_writer);
        g_writer = NULL;
        return 1;
    }

    if (thread_pool_start(tpp) == -1) {
        perror("standin record: thread_pool_start");
        thread_pool_destroy(tpp);
        resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        dispatch_destroy(dpp);
        (void)trace_writer_close(g_writer);
        g_writer = NULL;
        return 1;
    }

    fprintf(stderr,
            "standin record: %s -> %s (trace=%s, v=%u, mode=%04o, timeout=%llums)\n",
            mount_path, g_target_path, out_path, (unsigned)g_trace_version,
            (unsigned)g_dev_mode,
            (unsigned long long)(g_backend_timeout_ns / 1000000ULL));
    qnx_log_msg(SLOG2_INFO, "standin record: %s -> %s (v=%u)",
                mount_path, g_target_path, (unsigned)g_trace_version);

    int sig = 0;
    (void)sigwait(&sigset, &sig);
    fprintf(stderr, "standin record: signal %d received, closing trace\n", sig);
    qnx_log_msg(SLOG2_INFO, "standin record: signal %d received, closing trace",
                sig);

    resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
    thread_pool_destroy(tpp);
    dispatch_destroy(dpp);

    pthread_mutex_lock(&g_trace_lock);
    trace_writer_t *w = g_writer;
    g_writer = NULL;
    pthread_mutex_unlock(&g_trace_lock);

    if (w != NULL) {
        tst = trace_writer_close(w);
        if (tst != TRACE_OK) {
            fprintf(stderr, "standin record: trace_writer_close failed (%d)\n",
                    (int)tst);
            qnx_log_shutdown();
            return 1;
        }
    }

    qnx_log_shutdown();
    return 0;
}
