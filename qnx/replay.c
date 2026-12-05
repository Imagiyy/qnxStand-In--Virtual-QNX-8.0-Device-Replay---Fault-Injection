/*
 * replay.c - Single-threaded QNX 8.0 virtual Resource Manager replay engine.
 * Touches matcher state solely from the dispatch thread; never parks requests.
 */
#include <devctl.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dcmd_all.h>
#include <unistd.h>

typedef struct replay_ocb replay_ocb_t;
#define IOFUNC_OCB_T replay_ocb_t

#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "fault_cfg.h"
#include "fault_engine.h"
#include "matcher.h"

typedef struct fault_glue    fault_glue_t;
typedef struct pending_queue pending_queue_t;

fault_glue_t *fault_glue_create(const fault_cfg_t *cfg, bool verbose);
void          fault_glue_destroy(fault_glue_t *fg);
void          fault_glue_eval(fault_glue_t *fg, uint8_t op, uint32_t dcmd,
                              uint32_t ocb_id, fault_decision_t *dec);
void          fault_glue_apply_corrupt(fault_glue_t *fg,
                                       const fault_decision_t *dec,
                                       uint8_t *buf, uint32_t *len_io,
                                       uint32_t cap);
void          fault_glue_record_good_read(fault_glue_t *fg, const uint8_t *buf,
                                          uint32_t len);
uint32_t      fault_glue_injected_total(const fault_glue_t *fg);

pending_queue_t *pending_queue_create(int pulse_coid, int pulse_code);
void             pending_queue_free(pending_queue_t *q);
void             pending_queue_stats(const pending_queue_t *q, uint64_t *delays,
                                     uint64_t *unblocks, uint64_t *drained,
                                     uint64_t *stale_pulses);
int              pending_arm_delay_iov(pending_queue_t *q, int rcvid,
                                       uint8_t op, long reply_status,
                                       const void *hdr, size_t hdr_len,
                                       const void *data, size_t data_len,
                                       void *ocb, uint32_t delay_ms);
int              pending_park_hang(pending_queue_t *q, int rcvid, uint8_t op,
                                   void *ocb);
int              pending_handle_pulse(pending_queue_t *q, uint64_t id);
bool             pending_handle_unblock(pending_queue_t *q, int rcvid);
void             pending_drain_shutdown(pending_queue_t *q);

#define UNUSED(x) ((void)(x))
#define REPLAY_MAX_IO TRACE_MAX_PAYLOAD

struct replay_ocb {
    iofunc_ocb_t       hdr;
    matcher_session_t *session;
    bool               has_session;
};

static matcher_t *g_matcher = NULL;
static fault_glue_t *g_fault_glue = NULL;
static pending_queue_t *g_pending_q = NULL;
static matcher_session_t *g_pending_session = NULL;
static bool g_pending_has_session = false;
static bool g_verbose = false;
static uint64_t g_reqs_served = 0ULL;
static volatile sig_atomic_t g_stop = 0;

static uint8_t g_reply_buf[sizeof(struct _io_devctl_reply) + REPLAY_MAX_IO];
static uint8_t g_in_buf[REPLAY_MAX_IO];

static void on_signal(int sig) {
    UNUSED(sig);
    g_stop = 1;
}

static replay_ocb_t *replay_ocb_calloc(resmgr_context_t *ctp,
                                       IOFUNC_ATTR_T *attr) {
    UNUSED(ctp);
    UNUSED(attr);
    replay_ocb_t *ocb = calloc(1U, sizeof(*ocb));
    if (ocb == NULL) {
        return NULL;
    }
    ocb->session = g_pending_session;
    ocb->has_session = g_pending_has_session;
    g_pending_session = NULL;
    g_pending_has_session = false;
    return ocb;
}

static void replay_ocb_free(replay_ocb_t *ocb) {
    if (ocb == NULL) {
        return;
    }
    if (ocb->session != NULL) {
        matcher_session_free(ocb->session);
        ocb->session = NULL;
    }
    free(ocb);
}

static int replay_io_open(resmgr_context_t *ctp, io_open_t *msg,
                          RESMGR_HANDLE_T *attr, void *extra) {
    /* Do not consume a recorded session for stat/realpath combine-close probes. */
    if (msg->connect.subtype == _IO_CONNECT_COMBINE_CLOSE) {
        g_pending_session = NULL;
        g_pending_has_session = false;
        return iofunc_open_default(ctp, msg, attr, extra);
    }

    /* Evaluate OPEN fault BEFORE matcher_bind_open so errno does not consume a session. */
    if (g_fault_glue != NULL) {
        fault_decision_t fdec;
        fault_glue_eval(g_fault_glue, TRACE_OP_OPEN, msg->connect.ioflag,
                        matcher_peek_next_session_id(g_matcher), &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_reqs_served++;
            return _RESMGR_ERRNO(fdec.err_value);
        }
    }

    matcher_session_t *sess = NULL;
    matcher_decision_t dec;
    int bind_rc = matcher_bind_open(g_matcher, msg->connect.ioflag,
                                    &sess, &dec);
    if (bind_rc != 0) {
        return _RESMGR_ERRNO(dec.err != 0 ? dec.err : ENODEV);
    }

    g_pending_session = sess;
    g_pending_has_session = true;
    int status = iofunc_open_default(ctp, msg, attr, extra);
    if (g_pending_session != NULL) {
        matcher_session_free(g_pending_session);
        g_pending_session = NULL;
        g_pending_has_session = false;
    }

    if (status == EOK) {
        g_reqs_served++;
        if (g_verbose) {
            fprintf(stderr, "standin replay: open subtype=%u oflag=0x%x\n",
                    (unsigned)msg->connect.subtype,
                    (unsigned)msg->connect.ioflag);
        }
    }
    return status;
}

static int replay_io_close_ocb(resmgr_context_t *ctp, void *reserved,
                               RESMGR_OCB_T *ocb) {
    UNUSED(reserved);
    if (ocb->has_session) {
        g_reqs_served++;
    }
    if (g_verbose) {
        fprintf(stderr, "standin replay: close_ocb\n");
    }
    return iofunc_close_ocb_default(ctp, NULL, &ocb->hdr);
}

static int replay_io_read(resmgr_context_t *ctp, io_read_t *msg,
                          RESMGR_OCB_T *ocb) {
    int nonblock = 0;
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        return _RESMGR_ERRNO(ENOSYS);
    }

    size_t req_nbytes = _IO_READ_GET_NBYTES(msg);
    if (ocb->session == NULL) {
        return _RESMGR_ERRNO(EBADF);
    }
    if (req_nbytes == 0U) {
        g_reqs_served++;
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    uint32_t req_u32 = (req_nbytes > (size_t)UINT32_MAX)
                           ? UINT32_MAX
                           : (uint32_t)req_nbytes;
    g_reqs_served++;

    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_fault_glue != NULL) {
        fault_glue_eval(g_fault_glue, TRACE_OP_READ, req_u32,
                        matcher_session_id(ocb->session), &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_pending_q != NULL) {
            if (pending_park_hang(g_pending_q, (int)ctp->rcvid, TRACE_OP_READ,
                                  ocb) == 0) {
                return _RESMGR_NOREPLY;
            }
            return _RESMGR_ERRNO(ENOMEM);
        }
    }

    matcher_decision_t dec;
    matcher_match_read(ocb->session, req_u32, &dec);

    if (dec.err != 0) {
        return _RESMGR_ERRNO(dec.err);
    }

    uint32_t give = (dec.nbytes > REPLAY_MAX_IO) ? REPLAY_MAX_IO : dec.nbytes;
    if (give > 0U && dec.out != NULL) {
        memcpy(g_reply_buf, dec.out, give);
    }
    if (fdec.triggered && fdec.action == FAULT_ACT_CORRUPT) {
        fault_glue_apply_corrupt(g_fault_glue, &fdec, g_reply_buf, &give,
                                 REPLAY_MAX_IO);
    } else if (g_fault_glue != NULL && give > 0U) {
        fault_glue_record_good_read(g_fault_glue, g_reply_buf, give);
    }

    ocb->hdr.attr->flags |= IOFUNC_ATTR_ATIME;
    if (fdec.triggered && fdec.action == FAULT_ACT_DELAY &&
        g_pending_q != NULL) {
        int prc = pending_arm_delay_iov(g_pending_q, (int)ctp->rcvid,
                                        TRACE_OP_READ, (long)give,
                                        NULL, 0U,
                                        (give > 0U) ? g_reply_buf : NULL,
                                        give, ocb, fdec.delay_ms);
        if (prc == 0) {
            return _RESMGR_NOREPLY;
        }
    }

    _IO_SET_READ_NBYTES(ctp, (long)give);
    if (give == 0U) {
        return _RESMGR_NPARTS(0);
    }
    if (g_verbose) {
        fprintf(stderr, "standin replay: read req=%zu -> %u byte(s)\n",
                req_nbytes, give);
    }
    return _RESMGR_PTR(ctp, g_reply_buf, give);
}

static int replay_io_write(resmgr_context_t *ctp, io_write_t *msg,
                           RESMGR_OCB_T *ocb) {
    int nonblock = 0;
    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        return _RESMGR_ERRNO(ENOSYS);
    }
    if (ocb->session == NULL) {
        return _RESMGR_ERRNO(EBADF);
    }

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes == 0U) {
        g_reqs_served++;
        _IO_SET_WRITE_NBYTES(ctp, 0);
        return _RESMGR_ERRNO(EOK);
    }
    if (nbytes > REPLAY_MAX_IO) {
        nbytes = REPLAY_MAX_IO;
    }

    ssize_t rbytes = resmgr_msgread(ctp, g_in_buf, nbytes,
                                    ctp->offset + sizeof(msg->i));
    if (rbytes < 0) {
        int err = errno;
        return _RESMGR_ERRNO(err != 0 ? err : EFAULT);
    }
    if ((size_t)rbytes < nbytes) {
        return _RESMGR_ERRNO(EFAULT);
    }

    g_reqs_served++;
    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_fault_glue != NULL) {
        fault_glue_eval(g_fault_glue, TRACE_OP_WRITE, 0U,
                        matcher_session_id(ocb->session), &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_pending_q != NULL) {
            if (pending_park_hang(g_pending_q, (int)ctp->rcvid, TRACE_OP_WRITE,
                                  ocb) == 0) {
                return _RESMGR_NOREPLY;
            }
            return _RESMGR_ERRNO(ENOMEM);
        }
    }

    matcher_decision_t dec;
    matcher_match_write(ocb->session, g_in_buf, (uint32_t)nbytes, &dec);
    if (dec.err != 0) {
        return _RESMGR_ERRNO(dec.err);
    }

    ocb->hdr.attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    if (fdec.triggered && fdec.action == FAULT_ACT_DELAY &&
        g_pending_q != NULL) {
        int prc = pending_arm_delay_iov(g_pending_q, (int)ctp->rcvid,
                                        TRACE_OP_WRITE, (long)dec.ret,
                                        NULL, 0U, NULL, 0U, ocb, fdec.delay_ms);
        if (prc == 0) {
            return _RESMGR_NOREPLY;
        }
    }
    if (g_verbose) {
        fprintf(stderr, "standin replay: write len=%zu -> ret=%d\n",
                nbytes, dec.ret);
    }
    _IO_SET_WRITE_NBYTES(ctp, (long)dec.ret);
    return _RESMGR_ERRNO(EOK);
}

static int replay_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg,
                            RESMGR_OCB_T *ocb) {
    int dcmd = msg->i.dcmd;
    if (dcmd != DCMD_ALL_SETFLAGS) {
        int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
        if (status != _RESMGR_DEFAULT) {
            return status;
        }
    }
    if (ocb->session == NULL) {
        return _RESMGR_ERRNO(EBADF);
    }

    unsigned dir = (unsigned)get_device_direction(dcmd);
    size_t nbytes = msg->i.nbytes;
    if (nbytes > REPLAY_MAX_IO) {
        return _RESMGR_ERRNO(EINVAL);
    }

    uint32_t in_len = 0U;
    if ((dir & (unsigned)DEVDIR_TO) != 0U && nbytes > 0U) {
        ssize_t rbytes = resmgr_msgread(ctp, g_in_buf, nbytes,
                                        ctp->offset + sizeof(msg->i));
        if (rbytes < 0) {
            int err = errno;
            return _RESMGR_ERRNO(err != 0 ? err : EFAULT);
        }
        if ((size_t)rbytes < nbytes) {
            return _RESMGR_ERRNO(EINVAL);
        }
        in_len = (uint32_t)nbytes;
    }

    g_reqs_served++;
    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_fault_glue != NULL) {
        fault_glue_eval(g_fault_glue, TRACE_OP_DEVCTL, (uint32_t)dcmd,
                        matcher_session_id(ocb->session), &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_pending_q != NULL) {
            if (pending_park_hang(g_pending_q, (int)ctp->rcvid, TRACE_OP_DEVCTL,
                                  ocb) == 0) {
                return _RESMGR_NOREPLY;
            }
            return _RESMGR_ERRNO(ENOMEM);
        }
    }

    matcher_decision_t dec;
    matcher_match_devctl(ocb->session, (uint32_t)dcmd,
                         (in_len > 0U) ? g_in_buf : NULL, in_len, &dec);
    if (dec.err != 0) {
        return _RESMGR_ERRNO(dec.err);
    }

    uint32_t out_bytes = 0U;
    if ((dir & (unsigned)DEVDIR_FROM) != 0U && nbytes > 0U) {
        out_bytes = (dec.nbytes < nbytes) ? dec.nbytes : (uint32_t)nbytes;
    }

    struct _io_devctl_reply *rep = (struct _io_devctl_reply *)g_reply_buf;
    memset(rep, 0, sizeof(*rep));
    rep->ret_val = dec.ret;
    if (out_bytes > 0U && dec.out != NULL) {
        memcpy(g_reply_buf + sizeof(*rep), dec.out, out_bytes);
    }
    if (fdec.triggered && fdec.action == FAULT_ACT_CORRUPT && out_bytes > 0U) {
        fault_glue_apply_corrupt(g_fault_glue, &fdec,
                                 g_reply_buf + sizeof(*rep),
                                 &out_bytes, REPLAY_MAX_IO);
    }
    rep->nbytes = out_bytes;

    if (fdec.triggered && fdec.action == FAULT_ACT_DELAY &&
        g_pending_q != NULL) {
        int prc = pending_arm_delay_iov(
            g_pending_q, (int)ctp->rcvid, TRACE_OP_DEVCTL, EOK,
            rep, sizeof(*rep),
            (out_bytes > 0U) ? (g_reply_buf + sizeof(*rep)) : NULL,
            out_bytes, ocb, fdec.delay_ms);
        if (prc == 0) {
            return _RESMGR_NOREPLY;
        }
    }

    if (g_verbose) {
        fprintf(stderr,
                "standin replay: devctl dcmd=0x%08x ret=%d out=%u\n",
                (unsigned)dcmd, dec.ret, out_bytes);
    }

    _RESMGR_STATUS(ctp, EOK);
    return _RESMGR_PTR(ctp, g_reply_buf, sizeof(*rep) + out_bytes);
}

static int replay_io_unblock(resmgr_context_t *ctp, io_pulse_t *msg,
                             RESMGR_OCB_T *ocb) {
    if (g_pending_q != NULL &&
        pending_handle_unblock(g_pending_q, (int)ctp->rcvid)) {
        if (g_verbose) {
            fprintf(stderr, "standin replay: unblocked rcvid=%d\n",
                    (int)ctp->rcvid);
        }
        return _RESMGR_NOREPLY;
    }
    return iofunc_unblock_default(ctp, msg, &ocb->hdr);
}

static int replay_pulse_handler(message_context_t *ctp, int code,
                                unsigned flags, void *handle) {
    UNUSED(code);
    UNUSED(flags);
    UNUSED(handle);
    if (g_pending_q != NULL) {
        uint64_t id = (uint64_t)(uintptr_t)ctp->msg->pulse.value.sival_ptr;
        (void)pending_handle_pulse(g_pending_q, id);
    }
    return 0;
}

static void print_replay_usage(void) {
    fprintf(stderr,
            "Usage: standin replay --trace <trace.bin> [--mount <path>] "
            "[--faults <f.yaml>] [--check-faults] "
            "[--eof wrap|zero|error] [--match relaxed|strict] "
            "[--extra-opens reuse|enodev] [--on-mismatch default|enosys|einval] "
            "[--timing none|recorded|scaled:<factor>] [-v]\n");
}

static const char *opt_val(int argc, char **argv, int *idx, const char *name) {
    size_t nlen = strlen(name);
    if (strcmp(argv[*idx], name) == 0 && (*idx + 1) < argc) {
        return argv[++(*idx)];
    }
    if (strncmp(argv[*idx], name, nlen) == 0 && argv[*idx][nlen] == '=') {
        return argv[*idx] + nlen + 1U;
    }
    return NULL;
}

int standin_replay_main(int argc, char **argv) {
    const char *trace_path = NULL;
    const char *mount_path = NULL;
    const char *faults_path = NULL;
    const char *timing_arg = "none";
    bool check_faults = false;
    matcher_cfg_t mcfg = matcher_default_cfg();

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if ((val = opt_val(argc, argv, &i, "--trace")) != NULL) {
            trace_path = val;
        } else if ((val = opt_val(argc, argv, &i, "--mount")) != NULL) {
            mount_path = val;
        } else if ((val = opt_val(argc, argv, &i, "--faults")) != NULL) {
            faults_path = val;
        } else if (strcmp(argv[i], "--check-faults") == 0) {
            check_faults = true;
        } else if ((val = opt_val(argc, argv, &i, "--eof")) != NULL) {
            if (strcmp(val, "wrap") == 0) {
                mcfg.eof_policy = MATCH_EOF_WRAP;
            } else if (strcmp(val, "zero") == 0) {
                mcfg.eof_policy = MATCH_EOF_ZERO;
            } else if (strcmp(val, "error") == 0) {
                mcfg.eof_policy = MATCH_EOF_ERROR;
            } else {
                print_replay_usage();
                return 2;
            }
        } else if ((val = opt_val(argc, argv, &i, "--match")) != NULL) {
            if (strcmp(val, "relaxed") == 0) {
                mcfg.match_mode = MATCH_MODE_RELAXED;
            } else if (strcmp(val, "strict") == 0) {
                mcfg.match_mode = MATCH_MODE_STRICT;
            } else {
                print_replay_usage();
                return 2;
            }
        } else if ((val = opt_val(argc, argv, &i, "--extra-opens")) != NULL) {
            if (strcmp(val, "reuse") == 0) {
                mcfg.extra_opens = MATCH_EXTRA_REUSE;
            } else if (strcmp(val, "enodev") == 0) {
                mcfg.extra_opens = MATCH_EXTRA_ENODEV;
            } else {
                print_replay_usage();
                return 2;
            }
        } else if ((val = opt_val(argc, argv, &i, "--on-mismatch")) != NULL) {
            if (strcmp(val, "default") == 0) {
                mcfg.on_mismatch = MATCH_MISMATCH_DEFAULT;
            } else if (strcmp(val, "enosys") == 0) {
                mcfg.on_mismatch = MATCH_MISMATCH_ENOSYS;
            } else if (strcmp(val, "einval") == 0) {
                mcfg.on_mismatch = MATCH_MISMATCH_EINVAL;
            } else {
                print_replay_usage();
                return 2;
            }
        } else if ((val = opt_val(argc, argv, &i, "--timing")) != NULL) {
            if (strcmp(val, "none") == 0 || strcmp(val, "recorded") == 0) {
                timing_arg = val;
            } else if (strncmp(val, "scaled:", 7U) == 0 && val[7] != '\0') {
                char *end = NULL;
                double factor = strtod(val + 7U, &end);
                if (end == (val + 7U) || *end != '\0' || factor <= 0.0) {
                    print_replay_usage();
                    return 2;
                }
                timing_arg = val;
            } else {
                print_replay_usage();
                return 2;
            }
        } else if (strcmp(argv[i], "-v") == 0) {
            g_verbose = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_replay_usage();
            return 0;
        } else {
            print_replay_usage();
            return 2;
        }
    }

    if (trace_path == NULL) {
        print_replay_usage();
        return 2;
    }

    fault_cfg_t fcfg;
    if (faults_path != NULL) {
        char err[256];
        if (fault_cfg_load(faults_path, &fcfg, err, sizeof(err)) != 0) {
            fprintf(stderr, "standin replay: fault config error: %s\n", err);
            return 2;
        }
    }

    if (check_faults) {
        if (faults_path == NULL) {
            fprintf(stderr, "standin replay: --check-faults requires --faults\n");
            return 2;
        }
        size_t warnings = 0U;
        if (fault_cfg_check_against_trace(&fcfg, trace_path,
                                          stderr, &warnings) != 0) {
            fprintf(stderr, "standin replay: failed checking trace %s\n",
                    trace_path);
            return 1;
        }
        printf("check-faults: scenario=%s rules=%zu warnings=%zu\n",
               fcfg.scenario, fcfg.nrules, warnings);
        return 0;
    }

    if (faults_path != NULL) {
        g_fault_glue = fault_glue_create(&fcfg, g_verbose);
        if (g_fault_glue == NULL) {
            fprintf(stderr, "standin replay: out of memory for fault engine\n");
            return 1;
        }
        fprintf(stderr,
                "standin replay: faults loaded (%s, b3: errno+corrupt+delay+hang active)\n",
                fcfg.scenario);
    }
    if (strcmp(timing_arg, "none") != 0) {
        fprintf(stderr,
                "standin replay: note: timing '%s' not applied yet (M5)\n",
                timing_arg);
    }

    if (mount_path == NULL) {
        print_replay_usage();
        return 2;
    }

    trace_status_t tst = matcher_load(&g_matcher, trace_path, &mcfg);
    if (tst != TRACE_OK) {
        fprintf(stderr, "standin replay: failed to load trace %s (%d)\n",
                trace_path, (int)tst);
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("standin replay: dispatch_create");
        matcher_free(g_matcher);
        g_matcher = NULL;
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
    connect_funcs.open = replay_io_open;
    io_funcs.close_ocb = replay_io_close_ocb;
    io_funcs.read = replay_io_read;
    io_funcs.write = replay_io_write;
    io_funcs.devctl = replay_io_devctl;
    io_funcs.unblock = replay_io_unblock;

    int pulse_code = pulse_attach(dpp, MSG_FLAG_ALLOC_PULSE, 0,
                                  replay_pulse_handler, NULL);
    int pulse_coid = -1;
    if (pulse_code == -1) {
        perror("standin replay: pulse_attach");
        dispatch_destroy(dpp);
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
        return 1;
    }
    pulse_coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (pulse_coid == -1) {
        perror("standin replay: message_connect");
        pulse_detach(dpp, pulse_code, 0);
        dispatch_destroy(dpp);
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
        return 1;
    }
    g_pending_q = pending_queue_create(pulse_coid, pulse_code);
    if (g_pending_q == NULL) {
        perror("standin replay: pending_queue_create");
        ConnectDetach(pulse_coid);
        pulse_detach(dpp, pulse_code, 0);
        dispatch_destroy(dpp);
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
        return 1;
    }

    static iofunc_funcs_t ocb_funcs = {
        _IOFUNC_NFUNCS,
        replay_ocb_calloc,
        replay_ocb_free,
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
        perror("standin replay: resmgr_attach");
        dispatch_destroy(dpp);
        matcher_free(g_matcher);
        g_matcher = NULL;
        return 1;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) {
        perror("standin replay: dispatch_context_alloc");
        resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        dispatch_destroy(dpp);
        matcher_free(g_matcher);
        g_matcher = NULL;
        return 1;
    }

    fprintf(stderr, "standin replay: mounted %s (trace=%s, sessions=%zu)\n",
            mount_path, trace_path, matcher_session_count(g_matcher));

    while (!g_stop) {
        dispatch_context_t *ready = dispatch_block(ctp);
        if (ready == NULL) {
            if (errno == EINTR && g_stop) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            perror("standin replay: dispatch_block");
            break;
        }
        dispatch_handler(ready);
    }

    resmgr_detach(dpp, resmgr_id, _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
    pending_drain_shutdown(g_pending_q);
    (void)pulse_detach(dpp, pulse_code, 0);
    (void)ConnectDetach(pulse_coid);
    dispatch_context_free(ctp);
    dispatch_destroy(dpp);

    uint64_t delays_ok = 0ULL;
    uint64_t unblocks = 0ULL;
    uint64_t drained = 0ULL;
    uint64_t stale_pulses = 0ULL;
    pending_queue_stats(g_pending_q, &delays_ok, &unblocks, &drained,
                        &stale_pulses);

    fprintf(stderr,
            "standin replay: shutdown requests_served=%llu mismatches=%zu "
            "faults=%u delays=%llu unblocks=%llu drained=%llu stale_pulses=%llu\n",
            (unsigned long long)g_reqs_served,
            matcher_total_mismatches(g_matcher),
            fault_glue_injected_total(g_fault_glue),
            (unsigned long long)delays_ok,
            (unsigned long long)unblocks,
            (unsigned long long)drained,
            (unsigned long long)stale_pulses);

    pending_queue_free(g_pending_q);
    g_pending_q = NULL;
    fault_glue_destroy(g_fault_glue);
    g_fault_glue = NULL;
    matcher_free(g_matcher);
    g_matcher = NULL;
    return 0;
}

