/* SPDX-License-Identifier: MIT */
/*
 * standin_proxy.c - M1 Risk Gate forwarding Resource Manager proxy.
 * Protocol-agnostic: forwards open/read/write/devctl/close to a target device
 * with one backend fd per client OCB and a dispatch thread pool.
 *
 * Limitations:
 * - devctl() structs containing embedded pointers are unsupported (returns
 *   EINVAL for oversized/truncated payloads; pointer targets cannot be
 *   marshaled across process boundaries).
 * - Per-request payloads are capped at PROXY_MAX_IO (64 KiB); reads/writes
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
#include <sys/neutrino.h>
#include <sys/types.h>
#include <unistd.h>

#include "qnx_priv.h"
#include "standin_version.h"

typedef struct proxy_ocb proxy_ocb_t;
#define IOFUNC_OCB_T proxy_ocb_t

#include <sys/iofunc.h>

/*
 * Must come before <sys/dispatch.h> so thread_pool_attr_t uses
 * dispatch_context_t instead of resmgr_context_t.
 */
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

#define UNUSED(x) ((void)(x))

#define PROXY_DEFAULT_TARGET     "/dev/sensor_real"
#define PROXY_DEFAULT_MOUNT      "/dev/sensor0"
#define PROXY_DEFAULT_TIMEOUT_MS 2000U
#define PROXY_MAX_IO             65536U

struct proxy_ocb {
    iofunc_ocb_t hdr;
    int          backend_fd;
};

typedef struct proxy_tls_buf {
    int     pending_backend_fd;
    uint8_t reply_buf[sizeof(struct _io_devctl_reply) + PROXY_MAX_IO];
} proxy_tls_buf_t;

static const char *g_target_path = PROXY_DEFAULT_TARGET;
static uint64_t g_backend_timeout_ns =
    (uint64_t)PROXY_DEFAULT_TIMEOUT_MS * 1000000ULL;
static bool g_verbose = false;
static pthread_key_t g_tls_key;
static atomic_uint_fast64_t g_timeout_count = 0;

static proxy_tls_buf_t *proxy_get_tls(void) {
    proxy_tls_buf_t *tls = pthread_getspecific(g_tls_key);
    if (tls == NULL) {
        tls = calloc(1U, sizeof(*tls));
        if (tls == NULL) {
            return NULL;
        }
        tls->pending_backend_fd = -1;
        if (pthread_setspecific(g_tls_key, tls) != 0) {
            free(tls);
            return NULL;
        }
    }
    return tls;
}

static void note_timeout(const char *op_name, uint32_t extra) {
    uint64_t count = atomic_fetch_add(&g_timeout_count, 1ULL) + 1ULL;
    fprintf(stderr,
            "standin_proxy: backend timeout during %s (extra=0x%x, total=%llu)\n",
            op_name, extra, (unsigned long long)count);
}

static proxy_ocb_t *proxy_ocb_calloc(resmgr_context_t *ctp,
                                     IOFUNC_ATTR_T *attr) {
    UNUSED(ctp);
    UNUSED(attr);

    proxy_tls_buf_t *tls = proxy_get_tls();
    proxy_ocb_t *ocb = calloc(1U, sizeof(*ocb));
    if (ocb == NULL) {
        return NULL;
    }

    if (tls != NULL) {
        ocb->backend_fd = tls->pending_backend_fd;
        tls->pending_backend_fd = -1;
    } else {
        ocb->backend_fd = -1;
    }
    return ocb;
}

static void proxy_ocb_free(proxy_ocb_t *ocb) {
    if (ocb == NULL) {
        return;
    }
    if (ocb->backend_fd >= 0) {
        fwd_arm_backend_timeout(g_backend_timeout_ns);
        int rc = close(ocb->backend_fd);
        int cl_err = errno;
        fwd_disarm_backend_timeout();
        if (rc < 0 && cl_err == ETIMEDOUT) {
            note_timeout("close", 0U);
        }
        ocb->backend_fd = -1;
    }
    free(ocb);
}

static int proxy_io_open(resmgr_context_t *ctp, io_open_t *msg,
                         RESMGR_HANDLE_T *attr, void *extra) {
    proxy_tls_buf_t *tls = proxy_get_tls();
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
        if (open_err == ETIMEDOUT) {
            note_timeout("open", (uint32_t)oflag);
        }
        return _RESMGR_ERRNO(open_err != 0 ? open_err : EIO);
    }

    tls->pending_backend_fd = bfd;
    int status = iofunc_open_default(ctp, msg, attr, extra);
    if (tls->pending_backend_fd >= 0) {
        fwd_arm_backend_timeout(g_backend_timeout_ns);
        (void)close(tls->pending_backend_fd);
        fwd_disarm_backend_timeout();
        tls->pending_backend_fd = -1;
    }

    if (g_verbose && status == EOK) {
        fprintf(stderr, "standin_proxy: open subtype=%u oflag=0x%x fd=%d\n",
                (unsigned)msg->connect.subtype, (unsigned)oflag, bfd);
    }
    return status;
}

static int proxy_io_close_ocb(resmgr_context_t *ctp, void *reserved,
                              RESMGR_OCB_T *ocb) {
    UNUSED(reserved);
    if (g_verbose) {
        fprintf(stderr, "standin_proxy: close_ocb fd=%d\n", ocb->backend_fd);
    }
    return iofunc_close_ocb_default(ctp, NULL, &ocb->hdr);
}

static int proxy_io_read(resmgr_context_t *ctp, io_read_t *msg,
                         RESMGR_OCB_T *ocb) {
    int nonblock = 0;
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        fprintf(stderr, "standin_proxy: unsupported read xtype=0x%x\n", xtype);
        return _RESMGR_ERRNO(ENOSYS);
    }

    if (ocb->backend_fd < 0) {
        return _RESMGR_ERRNO(EBADF);
    }

    size_t nbytes = _IO_READ_GET_NBYTES(msg);
    if (nbytes == 0U) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }
    if (nbytes > PROXY_MAX_IO) {
        nbytes = PROXY_MAX_IO;
    }

    proxy_tls_buf_t *tls = proxy_get_tls();
    if (tls == NULL) {
        return _RESMGR_ERRNO(ENOMEM);
    }

    fwd_arm_backend_timeout(g_backend_timeout_ns);
    ssize_t nread = read(ocb->backend_fd, tls->reply_buf, nbytes);
    int rd_err = errno;
    fwd_disarm_backend_timeout();

    if (nread < 0) {
        if (rd_err == ETIMEDOUT) {
            note_timeout("read", (uint32_t)nbytes);
        }
        return _RESMGR_ERRNO(rd_err != 0 ? rd_err : EIO);
    }

    iofunc_attr_lock(ocb->hdr.attr);
    ocb->hdr.attr->flags |= IOFUNC_ATTR_ATIME;
    iofunc_attr_unlock(ocb->hdr.attr);

    if (g_verbose) {
        fprintf(stderr, "standin_proxy: read fd=%d req=%zu got=%zd\n",
                ocb->backend_fd, nbytes, nread);
    }

    _IO_SET_READ_NBYTES(ctp, (long)nread);
    if (nread == 0) {
        return _RESMGR_NPARTS(0);
    }
    return _RESMGR_PTR(ctp, tls->reply_buf, (size_t)nread);
}

static int proxy_io_write(resmgr_context_t *ctp, io_write_t *msg,
                          RESMGR_OCB_T *ocb) {
    int nonblock = 0;
    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        fprintf(stderr, "standin_proxy: unsupported write xtype=0x%x\n", xtype);
        return _RESMGR_ERRNO(ENOSYS);
    }

    if (ocb->backend_fd < 0) {
        return _RESMGR_ERRNO(EBADF);
    }

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes == 0U) {
        _IO_SET_WRITE_NBYTES(ctp, 0);
        return _RESMGR_ERRNO(EOK);
    }
    if (nbytes > PROXY_MAX_IO) {
        nbytes = PROXY_MAX_IO;
    }

    proxy_tls_buf_t *tls = proxy_get_tls();
    if (tls == NULL) {
        return _RESMGR_ERRNO(ENOMEM);
    }

    ssize_t rbytes = resmgr_msgread(ctp, tls->reply_buf, nbytes,
                                    ctp->offset + sizeof(msg->i));
    if (rbytes < 0) {
        int msg_err = errno;
        return _RESMGR_ERRNO(msg_err != 0 ? msg_err : EFAULT);
    }
    if ((size_t)rbytes < nbytes) {
        return _RESMGR_ERRNO(EFAULT);
    }

    fwd_arm_backend_timeout(g_backend_timeout_ns);
    ssize_t nwritten = write(ocb->backend_fd, tls->reply_buf, (size_t)rbytes);
    int wr_err = errno;
    fwd_disarm_backend_timeout();

    if (nwritten < 0) {
        if (wr_err == ETIMEDOUT) {
            note_timeout("write", (uint32_t)rbytes);
        }
        return _RESMGR_ERRNO(wr_err != 0 ? wr_err : EIO);
    }

    iofunc_attr_lock(ocb->hdr.attr);
    ocb->hdr.attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    iofunc_attr_unlock(ocb->hdr.attr);

    if (g_verbose) {
        fprintf(stderr, "standin_proxy: write fd=%d req=%zu wrote=%zd\n",
                ocb->backend_fd, nbytes, nwritten);
    }

    _IO_SET_WRITE_NBYTES(ctp, (long)nwritten);
    return _RESMGR_ERRNO(EOK);
}

static int proxy_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg,
                           RESMGR_OCB_T *ocb) {
    int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }

    if (ocb->backend_fd < 0) {
        return _RESMGR_ERRNO(EBADF);
    }

    int dcmd = msg->i.dcmd;
    unsigned dir = (unsigned)get_device_direction(dcmd);
    size_t nbytes = msg->i.nbytes;
    if (nbytes > PROXY_MAX_IO) {
        return _RESMGR_ERRNO(EINVAL);
    }

    proxy_tls_buf_t *tls = proxy_get_tls();
    if (tls == NULL) {
        return _RESMGR_ERRNO(ENOMEM);
    }

    struct _io_devctl_reply *rep = (struct _io_devctl_reply *)tls->reply_buf;
    uint8_t *payload = tls->reply_buf + sizeof(*rep);

    if ((dir & (unsigned)DEVDIR_TO) != 0U && nbytes > 0U) {
        ssize_t rbytes = resmgr_msgread(ctp, payload, nbytes,
                                        ctp->offset + sizeof(msg->i));
        if (rbytes < 0) {
            int msg_err = errno;
            return _RESMGR_ERRNO(msg_err != 0 ? msg_err : EFAULT);
        }
        if ((size_t)rbytes < nbytes) {
            return _RESMGR_ERRNO(EINVAL);
        }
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
        return _RESMGR_ERRNO(dc_rc);
    }

    size_t out_bytes = ((dir & (unsigned)DEVDIR_FROM) != 0U) ? nbytes : 0U;
    memset(rep, 0, sizeof(*rep));
    rep->ret_val = dev_info;
    rep->nbytes = (uint32_t)out_bytes;

    if (g_verbose) {
        fprintf(stderr,
                "standin_proxy: devctl fd=%d dcmd=0x%08x nbytes=%zu ret=%d\n",
                ocb->backend_fd, (unsigned)dcmd, nbytes, dev_info);
    }

    _RESMGR_STATUS(ctp, EOK);
    return _RESMGR_PTR(ctp, tls->reply_buf, sizeof(*rep) + out_bytes);
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--target <path>] [--mount <path>] [--timeout-ms <ms>] "
            "[--mode <octal>] [--uid <id>] [--gid <id>] [-v] [-V]\n",
            prog);
}

enum {
    PROXY_OPT_TARGET = 256,
    PROXY_OPT_MOUNT,
    PROXY_OPT_TIMEOUT_MS,
    PROXY_OPT_MODE,
    PROXY_OPT_UID,
    PROXY_OPT_GID
};

int main(int argc, char **argv) {
    const char *mount_path = PROXY_DEFAULT_MOUNT;
    mode_t dev_mode = 0660;
    bool has_uid = false;
    bool has_gid = false;
    uid_t dev_uid = 0;
    gid_t dev_gid = 0;

    static const struct option long_opts[] = {
        {"target", required_argument, NULL, PROXY_OPT_TARGET},
        {"mount", required_argument, NULL, PROXY_OPT_MOUNT},
        {"timeout-ms", required_argument, NULL, PROXY_OPT_TIMEOUT_MS},
        {"mode", required_argument, NULL, PROXY_OPT_MODE},
        {"uid", required_argument, NULL, PROXY_OPT_UID},
        {"gid", required_argument, NULL, PROXY_OPT_GID},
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
        case PROXY_OPT_TARGET:
            g_target_path = optarg;
            break;
        case PROXY_OPT_MOUNT:
            mount_path = optarg;
            break;
        case PROXY_OPT_TIMEOUT_MS: {
            uint32_t ms = 0U;
            if (standin_parse_u32_base(optarg, 10, UINT32_MAX, &ms) != 0) {
                fprintf(stderr, "standin_proxy: invalid --timeout-ms %s\n",
                        optarg);
                return 2;
            }
            g_backend_timeout_ns = (uint64_t)ms * 1000000ULL;
            break;
        }
        case PROXY_OPT_MODE: {
            uint32_t mval = 0U;
            if (standin_parse_u32_base(optarg, 8, 07777U, &mval) != 0) {
                fprintf(stderr, "standin_proxy: invalid octal --mode %s\n",
                        optarg);
                return 2;
            }
            dev_mode = (mode_t)mval;
            break;
        }
        case PROXY_OPT_UID: {
            uint32_t uval = 0U;
            if (standin_parse_u32_base(optarg, 10, UINT32_MAX, &uval) != 0) {
                fprintf(stderr, "standin_proxy: invalid --uid %s\n", optarg);
                return 2;
            }
            dev_uid = (uid_t)uval;
            has_uid = true;
            break;
        }
        case PROXY_OPT_GID: {
            uint32_t gval = 0U;
            if (standin_parse_u32_base(optarg, 10, UINT32_MAX, &gval) != 0) {
                fprintf(stderr, "standin_proxy: invalid --gid %s\n", optarg);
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
            printf("standin_proxy %s\n", STANDIN_VERSION);
            return 0;
        case 'h':
            print_usage(argv[0]);
            return 0;
        default:
            print_usage(argv[0]);
            return 2;
        }
    }
    if (optind < argc) {
        print_usage(argv[0]);
        return 2;
    }

    if (pthread_key_create(&g_tls_key, free) != 0) {
        perror("standin_proxy: pthread_key_create");
        return 1;
    }

    sigset_t sigset;
    sigemptyset(&sigset);
    sigaddset(&sigset, SIGINT);
    sigaddset(&sigset, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &sigset, NULL) != 0) {
        perror("standin_proxy: pthread_sigmask");
        pthread_key_delete(g_tls_key);
        return 1;
    }

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("standin_proxy: dispatch_create");
        pthread_key_delete(g_tls_key);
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
    connect_funcs.open = proxy_io_open;
    io_funcs.close_ocb = proxy_io_close_ocb;
    io_funcs.read = proxy_io_read;
    io_funcs.write = proxy_io_write;
    io_funcs.devctl = proxy_io_devctl;

    static iofunc_funcs_t ocb_funcs = {
        _IOFUNC_NFUNCS,
        proxy_ocb_calloc,
        proxy_ocb_free,
        NULL,
        NULL,
        NULL
    };

    iofunc_mount_t mount;
    iofunc_mount_init(&mount, sizeof(mount));
    mount.funcs = &ocb_funcs;

    iofunc_attr_t attr;
    iofunc_attr_init(&attr, S_IFCHR | dev_mode, NULL, NULL);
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
        perror("standin_proxy: resmgr_attach");
        dispatch_destroy(dpp);
        pthread_key_delete(g_tls_key);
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
    pool_attr.tid_name = "standin_proxy";

    thread_pool_t *tpp = thread_pool_create(&pool_attr, 0U);
    if (tpp == NULL) {
        perror("standin_proxy: thread_pool_create");
        resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL);
        dispatch_destroy(dpp);
        pthread_key_delete(g_tls_key);
        return 1;
    }

    if (thread_pool_start(tpp) == -1) {
        perror("standin_proxy: thread_pool_start");
        thread_pool_destroy(tpp);
        resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL);
        dispatch_destroy(dpp);
        pthread_key_delete(g_tls_key);
        return 1;
    }

    fprintf(stderr, "standin_proxy: forwarding %s -> %s (timeout=%llums)\n",
            mount_path, g_target_path,
            (unsigned long long)(g_backend_timeout_ns / 1000000ULL));

    int sig = 0;
    (void)sigwait(&sigset, &sig);
    fprintf(stderr, "standin_proxy: signal %d received, shutting down\n", sig);

    resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
    thread_pool_destroy(tpp);
    dispatch_destroy(dpp);
    return 0;
}
