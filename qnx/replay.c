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
#include <time.h>
#include <unistd.h>

typedef struct replay_ocb replay_ocb_t;
#define IOFUNC_OCB_T replay_ocb_t

#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "fault_cfg.h"
#include "fault_engine.h"
#include "matcher.h"
#include "report.h"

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
uint32_t      fault_glue_injected_by_action(const fault_glue_t *fg,
                                            fault_action_t act);

pending_queue_t *pending_queue_create(int pulse_coid, int pulse_code);
void             pending_queue_free(pending_queue_t *q);
size_t           pending_queue_count(pending_queue_t *q);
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
int              pending_park_hang_ex(pending_queue_t *q, int rcvid, uint8_t op,
                                      void *ocb, bool ignore_unblock);
int              pending_handle_pulse(pending_queue_t *q, uint64_t id);
bool             pending_handle_unblock(pending_queue_t *q, int rcvid);
int              pending_handle_unblock_ex(pending_queue_t *q, int rcvid);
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
static bool g_extra_opens_enodev = false;
static uint64_t g_reqs_served = 0ULL;
static uint64_t g_open_ops = 0ULL;
static uint64_t g_close_ops = 0ULL;
static uint64_t g_read_ops = 0ULL;
static uint64_t g_write_ops = 0ULL;
static uint64_t g_devctl_ops = 0ULL;
static uint64_t g_delays_armed = 0ULL;
static uint64_t g_vanishes = 0ULL;
static uint64_t g_recoveries = 0ULL;
static uint64_t g_api_io_open = 0ULL;
static uint64_t g_api_io_close_ocb = 0ULL;
static uint64_t g_api_io_read = 0ULL;
static uint64_t g_api_io_write = 0ULL;
static uint64_t g_api_io_devctl = 0ULL;
static uint64_t g_api_io_unblock = 0ULL;
static uint64_t g_direct_msg_replies = 0ULL;
static uint64_t g_direct_msg_errors = 0ULL;
static uint64_t g_api_sigev_pulse = 0ULL;
static uint64_t g_api_resmgr_attach = 0ULL;
static uint64_t g_api_resmgr_detach = 0ULL;
static volatile sig_atomic_t g_stop = 0;

#define REPLAY_MAX_EVENTS 256U
static report_event_t g_events[REPLAY_MAX_EVENTS];
static size_t g_nevents = 0U;
static uint32_t g_event_seq = 0U;

static uint32_t fault_configured_ms(const fault_decision_t *fdec) {
    if (fdec == NULL || !fdec->triggered) {
        return 0U;
    }
    if (fdec->action == FAULT_ACT_DELAY) {
        return fdec->delay_ms;
    }
    if (fdec->action == FAULT_ACT_VANISH) {
        return fdec->recover_after_ms;
    }
    return 0U;
}

static void record_event(uint32_t ocb_id, uint8_t op, uint32_t dcmd,
                         int32_t ret, int32_t err, bool matched,
                         const fault_decision_t *fdec, const char *detail) {
    uint32_t seq = g_event_seq++;
    if (g_nevents >= REPLAY_MAX_EVENTS) {
        return;
    }
    report_event_t *ev = &g_events[g_nevents++];
    memset(ev, 0, sizeof(*ev));
    ev->seq = seq;
    ev->ocb_id = ocb_id;
    ev->op = op;
    ev->dcmd = dcmd;
    ev->ret = ret;
    ev->err = err;
    ev->matched = matched;
    if (fdec != NULL && fdec->triggered) {
        ev->fault_action = fdec->action;
        ev->rule_line = fdec->rule_line;
        ev->configured_ms = fault_configured_ms(fdec);
    } else {
        ev->fault_action = FAULT_ACT_NONE;
    }
    if (detail != NULL) {
        snprintf(ev->detail, sizeof(ev->detail), "%s", detail);
    }
}

static dispatch_t *g_dpp = NULL;
static int g_resmgr_id = -1;
static const char *g_mount_path = NULL;
static resmgr_attr_t g_resmgr_attr;
static resmgr_connect_funcs_t g_connect_funcs;
static resmgr_io_funcs_t g_io_funcs;
static iofunc_mount_t g_mount;
static iofunc_attr_t g_attr;
static int g_pulse_coid = -1;
static int g_vanish_pulse_code = -1;
static timer_t g_vanish_timer;
static bool g_vanish_timer_armed = false;

static uint8_t g_reply_buf[sizeof(struct _io_devctl_reply) + REPLAY_MAX_IO];
static uint8_t g_in_buf[REPLAY_MAX_IO];

static void replay_trigger_vanish(uint32_t recover_after_ms) {
    if (g_pending_q != NULL) {
        pending_drain_shutdown(g_pending_q);
    }
    if (g_resmgr_id != -1 && g_dpp != NULL) {
        (void)resmgr_detach(g_dpp, g_resmgr_id,
                            _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        g_api_resmgr_detach++;
        g_resmgr_id = -1;
        g_vanishes++;
        if (g_verbose) {
            fprintf(stderr, "standin replay: vanished %s (recover_ms=%u)\n",
                    g_mount_path != NULL ? g_mount_path : "",
                    recover_after_ms);
        }
    }
    if (recover_after_ms > 0U && g_pulse_coid != -1 &&
        g_vanish_pulse_code != -1) {
        if (g_vanish_timer_armed) {
            (void)timer_delete(g_vanish_timer);
            g_vanish_timer_armed = false;
        }
        struct sigevent ev;
        SIGEV_PULSE_PTR_INIT(&ev, g_pulse_coid, SIGEV_PULSE_PRIO_INHERIT,
                             g_vanish_pulse_code, NULL);
        if (timer_create(CLOCK_MONOTONIC, &ev, &g_vanish_timer) == 0) {
            struct itimerspec its;
            memset(&its, 0, sizeof(its));
            its.it_value.tv_sec = (time_t)(recover_after_ms / 1000U);
            its.it_value.tv_nsec =
                (long)((recover_after_ms % 1000U) * 1000000UL);
            if (timer_settime(g_vanish_timer, 0, &its, NULL) == 0) {
                g_vanish_timer_armed = true;
            } else {
                (void)timer_delete(g_vanish_timer);
            }
        }
    }
}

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
    g_api_io_open++;
    /* Do not consume a recorded session for stat/realpath combine-close probes. */
    if (msg->connect.subtype == _IO_CONNECT_COMBINE_CLOSE) {
        g_pending_session = NULL;
        g_pending_has_session = false;
        return iofunc_open_default(ctp, msg, attr, extra);
    }

    /* Evaluate OPEN fault BEFORE matcher_bind_open so errno does not consume a session. */
    if (g_fault_glue != NULL) {
        fault_decision_t fdec;
        uint32_t next_sid = matcher_peek_next_session_id(g_matcher);
        fault_glue_eval(g_fault_glue, TRACE_OP_OPEN, msg->connect.ioflag,
                        next_sid, &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_reqs_served++;
            g_open_ops++;
            g_direct_msg_errors++;
            record_event(next_sid, TRACE_OP_OPEN, msg->connect.ioflag,
                         -1, fdec.err_value, true, &fdec, "fault_errno");
            return _RESMGR_ERRNO(fdec.err_value);
        }
    }

    matcher_session_t *sess = NULL;
    matcher_decision_t dec;
    int bind_rc = matcher_bind_open(g_matcher, msg->connect.ioflag,
                                    &sess, &dec);
    if (bind_rc != 0) {
        int err = (dec.err != 0) ? dec.err : ENODEV;
        g_direct_msg_errors++;
        record_event(0U, TRACE_OP_OPEN, msg->connect.ioflag, -1, err, false,
                     NULL, "extra_open_enodev");
        return _RESMGR_ERRNO(err);
    }

    uint32_t sid = matcher_session_id(sess);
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
        g_open_ops++;
        g_direct_msg_replies++;
        record_event(sid, TRACE_OP_OPEN, msg->connect.ioflag, 0, 0, true,
                     NULL, "open");
        if (g_verbose) {
            fprintf(stderr, "standin replay: open subtype=%u oflag=0x%x\n",
                    (unsigned)msg->connect.subtype,
                    (unsigned)msg->connect.ioflag);
        }
    } else {
        g_direct_msg_errors++;
    }
    return status;
}

static int replay_io_close_ocb(resmgr_context_t *ctp, void *reserved,
                               RESMGR_OCB_T *ocb) {
    UNUSED(reserved);
    g_api_io_close_ocb++;
    if (ocb->has_session) {
        g_reqs_served++;
        g_close_ops++;
        g_direct_msg_replies++;
        record_event(matcher_session_id(ocb->session), TRACE_OP_CLOSE, 0U,
                     0, 0, true, NULL, "close");
    }
    if (g_verbose) {
        fprintf(stderr, "standin replay: close_ocb\n");
    }
    return iofunc_close_ocb_default(ctp, NULL, &ocb->hdr);
}

static int replay_io_read(resmgr_context_t *ctp, io_read_t *msg,
                          RESMGR_OCB_T *ocb) {
    g_api_io_read++;
    int nonblock = 0;
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(ENOSYS);
    }

    size_t req_nbytes = _IO_READ_GET_NBYTES(msg);
    if (ocb->session == NULL) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(EBADF);
    }
    uint32_t sid = matcher_session_id(ocb->session);
    if (req_nbytes == 0U) {
        g_reqs_served++;
        g_read_ops++;
        g_direct_msg_replies++;
        record_event(sid, TRACE_OP_READ, 0U, 0, 0, true, NULL, "zero_read");
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    uint32_t req_u32 = (req_nbytes > (size_t)UINT32_MAX)
                           ? UINT32_MAX
                           : (uint32_t)req_nbytes;
    g_reqs_served++;
    g_read_ops++;

    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_fault_glue != NULL) {
        fault_glue_eval(g_fault_glue, TRACE_OP_READ, req_u32, sid, &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_direct_msg_errors++;
            record_event(sid, TRACE_OP_READ, req_u32, -1, fdec.err_value,
                         true, &fdec, "fault_errno");
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_pending_q != NULL) {
            if (pending_park_hang_ex(g_pending_q, (int)ctp->rcvid, TRACE_OP_READ,
                                     ocb, fdec.ignore_unblock) == 0) {
                record_event(sid, TRACE_OP_READ, req_u32, 0, 0, true, &fdec,
                             "parked_hang");
                return _RESMGR_NOREPLY;
            }
            g_direct_msg_errors++;
            return _RESMGR_ERRNO(ENOMEM);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_VANISH) {
            record_event(sid, TRACE_OP_READ, req_u32, -1, ENODEV, true, &fdec,
                         "vanish");
            replay_trigger_vanish(fdec.recover_after_ms);
            g_direct_msg_errors++;
            return _RESMGR_ERRNO(ENODEV);
        }
    }

    matcher_decision_t dec;
    matcher_match_read(ocb->session, req_u32, &dec);

    if (dec.err != 0) {
        g_direct_msg_errors++;
        record_event(sid, TRACE_OP_READ, req_u32, -1, dec.err, dec.matched,
                     fdec.triggered ? &fdec : NULL,
                     dec.matched ? "recorded_err" : "mismatch");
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
            g_delays_armed++;
            record_event(sid, TRACE_OP_READ, req_u32, (int32_t)give, 0, true,
                         &fdec, "delay_armed");
            return _RESMGR_NOREPLY;
        }
    }

    record_event(sid, TRACE_OP_READ, req_u32, (int32_t)give, 0, true,
                 fdec.triggered ? &fdec : NULL,
                 fdec.triggered ? "corrupt" : "ok");
    g_direct_msg_replies++;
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
    g_api_io_write++;
    int nonblock = 0;
    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(ENOSYS);
    }
    if (ocb->session == NULL) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(EBADF);
    }
    uint32_t sid = matcher_session_id(ocb->session);

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes == 0U) {
        g_reqs_served++;
        g_write_ops++;
        g_direct_msg_replies++;
        record_event(sid, TRACE_OP_WRITE, 0U, 0, 0, true, NULL, "zero_write");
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
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(err != 0 ? err : EFAULT);
    }
    if ((size_t)rbytes < nbytes) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(EFAULT);
    }

    g_reqs_served++;
    g_write_ops++;
    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_fault_glue != NULL) {
        fault_glue_eval(g_fault_glue, TRACE_OP_WRITE, 0U, sid, &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_direct_msg_errors++;
            record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, -1,
                         fdec.err_value, true, &fdec, "fault_errno");
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_pending_q != NULL) {
            if (pending_park_hang_ex(g_pending_q, (int)ctp->rcvid, TRACE_OP_WRITE,
                                     ocb, fdec.ignore_unblock) == 0) {
                record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, 0, 0,
                             true, &fdec, "parked_hang");
                return _RESMGR_NOREPLY;
            }
            g_direct_msg_errors++;
            return _RESMGR_ERRNO(ENOMEM);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_VANISH) {
            record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, -1, ENODEV,
                         true, &fdec, "vanish");
            replay_trigger_vanish(fdec.recover_after_ms);
            g_direct_msg_errors++;
            return _RESMGR_ERRNO(ENODEV);
        }
    }

    matcher_decision_t dec;
    matcher_match_write(ocb->session, g_in_buf, (uint32_t)nbytes, &dec);
    if (dec.err != 0) {
        g_direct_msg_errors++;
        record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, -1, dec.err,
                     dec.matched, fdec.triggered ? &fdec : NULL,
                     dec.matched ? "recorded_err" : "mismatch");
        return _RESMGR_ERRNO(dec.err);
    }

    ocb->hdr.attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    if (fdec.triggered && fdec.action == FAULT_ACT_DELAY &&
        g_pending_q != NULL) {
        int prc = pending_arm_delay_iov(g_pending_q, (int)ctp->rcvid,
                                        TRACE_OP_WRITE, (long)dec.ret,
                                        NULL, 0U, NULL, 0U, ocb, fdec.delay_ms);
        if (prc == 0) {
            g_delays_armed++;
            record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, dec.ret, 0,
                         true, &fdec, "delay_armed");
            return _RESMGR_NOREPLY;
        }
    }
    if (g_verbose) {
        fprintf(stderr, "standin replay: write len=%zu -> ret=%d\n",
                nbytes, dec.ret);
    }
    record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, dec.ret, 0, true,
                 NULL, "ok");
    g_direct_msg_replies++;
    _IO_SET_WRITE_NBYTES(ctp, (long)dec.ret);
    return _RESMGR_ERRNO(EOK);
}

static int replay_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg,
                            RESMGR_OCB_T *ocb) {
    g_api_io_devctl++;
    int dcmd = msg->i.dcmd;
    if (dcmd != DCMD_ALL_SETFLAGS) {
        int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
        if (status != _RESMGR_DEFAULT) {
            return status;
        }
    }
    if (ocb->session == NULL) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(EBADF);
    }
    uint32_t sid = matcher_session_id(ocb->session);

    unsigned dir = (unsigned)get_device_direction(dcmd);
    size_t nbytes = msg->i.nbytes;
    if (nbytes > REPLAY_MAX_IO) {
        g_direct_msg_errors++;
        return _RESMGR_ERRNO(EINVAL);
    }

    uint32_t in_len = 0U;
    if ((dir & (unsigned)DEVDIR_TO) != 0U && nbytes > 0U) {
        ssize_t rbytes = resmgr_msgread(ctp, g_in_buf, nbytes,
                                        ctp->offset + sizeof(msg->i));
        if (rbytes < 0) {
            int err = errno;
            g_direct_msg_errors++;
            return _RESMGR_ERRNO(err != 0 ? err : EFAULT);
        }
        if ((size_t)rbytes < nbytes) {
            g_direct_msg_errors++;
            return _RESMGR_ERRNO(EINVAL);
        }
        in_len = (uint32_t)nbytes;
    }

    g_reqs_served++;
    g_devctl_ops++;
    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_fault_glue != NULL) {
        fault_glue_eval(g_fault_glue, TRACE_OP_DEVCTL, (uint32_t)dcmd, sid,
                        &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_direct_msg_errors++;
            record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, -1,
                         fdec.err_value, true, &fdec, "fault_errno");
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_pending_q != NULL) {
            if (pending_park_hang_ex(g_pending_q, (int)ctp->rcvid, TRACE_OP_DEVCTL,
                                     ocb, fdec.ignore_unblock) == 0) {
                record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, 0, 0,
                             true, &fdec, "parked_hang");
                return _RESMGR_NOREPLY;
            }
            g_direct_msg_errors++;
            return _RESMGR_ERRNO(ENOMEM);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_VANISH) {
            record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, -1, ENODEV,
                         true, &fdec, "vanish");
            replay_trigger_vanish(fdec.recover_after_ms);
            g_direct_msg_errors++;
            return _RESMGR_ERRNO(ENODEV);
        }
    }

    matcher_decision_t dec;
    matcher_match_devctl(ocb->session, (uint32_t)dcmd,
                         (in_len > 0U) ? g_in_buf : NULL, in_len, &dec);
    if (dec.err != 0) {
        g_direct_msg_errors++;
        record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, -1, dec.err,
                     dec.matched, fdec.triggered ? &fdec : NULL,
                     dec.matched ? "recorded_err" : "mismatch");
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
            g_delays_armed++;
            record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, dec.ret, 0,
                         true, &fdec, "delay_armed");
            return _RESMGR_NOREPLY;
        }
    }

    if (g_verbose) {
        fprintf(stderr,
                "standin replay: devctl dcmd=0x%08x ret=%d out=%u\n",
                (unsigned)dcmd, dec.ret, out_bytes);
    }

    record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, dec.ret, 0, true,
                 fdec.triggered ? &fdec : NULL,
                 fdec.triggered ? "corrupt" : "ok");
    g_direct_msg_replies++;
    _RESMGR_STATUS(ctp, EOK);
    return _RESMGR_PTR(ctp, g_reply_buf, sizeof(*rep) + out_bytes);
}

static int replay_io_unblock(resmgr_context_t *ctp, io_pulse_t *msg,
                             RESMGR_OCB_T *ocb) {
    g_api_io_unblock++;
    if (g_pending_q != NULL) {
        int ures = pending_handle_unblock_ex(g_pending_q, (int)ctp->rcvid);
        if (ures == 1 || ures == 2) {
            uint32_t sid = (ocb != NULL && ocb->session != NULL)
                               ? matcher_session_id(ocb->session)
                               : 0U;
            fault_decision_t fdec;
            memset(&fdec, 0, sizeof(fdec));
            fdec.triggered = true;
            fdec.action = FAULT_ACT_HANG;
            if (ures == 2) {
                record_event(sid, TRACE_OP_READ, 0U, 0, 0, true, &fdec,
                             "unblock ignored");
                if (g_verbose) {
                    fprintf(stderr, "standin replay: unblock ignored rcvid=%d\n",
                            (int)ctp->rcvid);
                }
            } else {
                record_event(sid, TRACE_OP_READ, 0U, -1, EINTR, true, &fdec,
                             "unblocked_eintr");
                if (g_verbose) {
                    fprintf(stderr, "standin replay: unblocked rcvid=%d\n",
                            (int)ctp->rcvid);
                }
            }
            return _RESMGR_NOREPLY;
        }
    }
    return iofunc_unblock_default(ctp, msg, &ocb->hdr);
}

static int replay_pulse_handler(message_context_t *ctp, int code,
                                unsigned flags, void *handle) {
    UNUSED(code);
    UNUSED(flags);
    UNUSED(handle);
    g_api_sigev_pulse++;
    if (g_pending_q != NULL) {
        uint64_t id = (uint64_t)(uintptr_t)ctp->msg->pulse.value.sival_ptr;
        (void)pending_handle_pulse(g_pending_q, id);
    }
    return 0;
}

static int replay_vanish_recover_pulse(message_context_t *ctp, int code,
                                         unsigned flags, void *handle) {
    UNUSED(ctp);
    UNUSED(code);
    UNUSED(flags);
    UNUSED(handle);
    g_api_sigev_pulse++;
    if (g_vanish_timer_armed) {
        (void)timer_delete(g_vanish_timer);
        g_vanish_timer_armed = false;
    }
    if (!g_stop && g_resmgr_id == -1 && g_dpp != NULL && g_mount_path != NULL) {
        /* Recovery re-attaches without rewinding sessions; --extra-opens applies. */
        g_resmgr_id = resmgr_attach(g_dpp, &g_resmgr_attr, g_mount_path,
                                    _FTYPE_ANY, 0U,
                                    &g_connect_funcs, &g_io_funcs, &g_attr);
        if (g_resmgr_id != -1) {
            g_api_resmgr_attach++;
            g_recoveries++;
            if (g_verbose) {
                fprintf(stderr,
                        "standin replay: recovered %s "
                        "(sessions=%zu, extra_opens=%s)\n",
                        g_mount_path, matcher_session_count(g_matcher),
                        g_extra_opens_enodev ? "enodev" : "reuse");
            }
        } else {
            perror("standin replay: recover resmgr_attach");
        }
    }
    return 0;
}

static void print_replay_usage(void) {
    fprintf(stderr,
            "Usage: standin replay --trace <trace.bin> [--mount <path>] "
            "[--faults <f.yaml>] [--check-faults] [--stats-out <path>] "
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
    const char *stats_out_path = NULL;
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
        } else if ((val = opt_val(argc, argv, &i, "--stats-out")) != NULL) {
            stats_out_path = val;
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
                "standin replay: faults loaded (%s, b4: all 5 fault classes active)\n",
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

    g_extra_opens_enodev = (mcfg.extra_opens == MATCH_EXTRA_ENODEV);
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

    g_dpp = dispatch_create();
    if (g_dpp == NULL) {
        perror("standin replay: dispatch_create");
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
        g_matcher = NULL;
        return 1;
    }

    g_mount_path = mount_path;
    memset(&g_resmgr_attr, 0, sizeof(g_resmgr_attr));
    g_resmgr_attr.nparts_max = 4U;
    g_resmgr_attr.msg_max_size = 2048U;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect_funcs,
                     _RESMGR_IO_NFUNCS, &g_io_funcs);
    g_connect_funcs.open = replay_io_open;
    g_io_funcs.close_ocb = replay_io_close_ocb;
    g_io_funcs.read = replay_io_read;
    g_io_funcs.write = replay_io_write;
    g_io_funcs.devctl = replay_io_devctl;
    g_io_funcs.unblock = replay_io_unblock;

    int pulse_code = pulse_attach(g_dpp, MSG_FLAG_ALLOC_PULSE, 0,
                                  replay_pulse_handler, NULL);
    if (pulse_code == -1) {
        perror("standin replay: pulse_attach");
        dispatch_destroy(g_dpp);
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
        return 1;
    }
    g_vanish_pulse_code = pulse_attach(g_dpp, MSG_FLAG_ALLOC_PULSE, 0,
                                       replay_vanish_recover_pulse, NULL);
    if (g_vanish_pulse_code == -1) {
        perror("standin replay: pulse_attach(vanish)");
        (void)pulse_detach(g_dpp, pulse_code, 0);
        dispatch_destroy(g_dpp);
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
        return 1;
    }
    g_pulse_coid = message_connect(g_dpp, MSG_FLAG_SIDE_CHANNEL);
    if (g_pulse_coid == -1) {
        perror("standin replay: message_connect");
        (void)pulse_detach(g_dpp, g_vanish_pulse_code, 0);
        (void)pulse_detach(g_dpp, pulse_code, 0);
        dispatch_destroy(g_dpp);
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
        return 1;
    }
    g_pending_q = pending_queue_create(g_pulse_coid, pulse_code);
    if (g_pending_q == NULL) {
        perror("standin replay: pending_queue_create");
        (void)ConnectDetach(g_pulse_coid);
        (void)pulse_detach(g_dpp, g_vanish_pulse_code, 0);
        (void)pulse_detach(g_dpp, pulse_code, 0);
        dispatch_destroy(g_dpp);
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

    iofunc_mount_init(&g_mount, sizeof(g_mount));
    g_mount.funcs = &ocb_funcs;

    iofunc_attr_init(&g_attr, S_IFCHR | 0666, NULL, NULL);
    g_attr.mount = &g_mount;

    g_resmgr_id = resmgr_attach(g_dpp, &g_resmgr_attr, mount_path,
                                _FTYPE_ANY, 0U,
                                &g_connect_funcs, &g_io_funcs, &g_attr);
    if (g_resmgr_id != -1) {
        g_api_resmgr_attach++;
    }
    if (g_resmgr_id == -1) {
        perror("standin replay: resmgr_attach");
        pending_queue_free(g_pending_q);
        g_pending_q = NULL;
        (void)ConnectDetach(g_pulse_coid);
        (void)pulse_detach(g_dpp, g_vanish_pulse_code, 0);
        (void)pulse_detach(g_dpp, pulse_code, 0);
        dispatch_destroy(g_dpp);
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
        return 1;
    }

    dispatch_context_t *ctp = dispatch_context_alloc(g_dpp);
    if (ctp == NULL) {
        perror("standin replay: dispatch_context_alloc");
        (void)resmgr_detach(g_dpp, g_resmgr_id,
                            _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        pending_queue_free(g_pending_q);
        g_pending_q = NULL;
        (void)ConnectDetach(g_pulse_coid);
        (void)pulse_detach(g_dpp, g_vanish_pulse_code, 0);
        (void)pulse_detach(g_dpp, pulse_code, 0);
        dispatch_destroy(g_dpp);
        fault_glue_destroy(g_fault_glue);
        matcher_free(g_matcher);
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

    if (g_vanish_timer_armed) {
        (void)timer_delete(g_vanish_timer);
        g_vanish_timer_armed = false;
    }
    if (g_resmgr_id != -1) {
        (void)resmgr_detach(g_dpp, g_resmgr_id,
                            _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        g_api_resmgr_detach++;
        g_resmgr_id = -1;
    }
    pending_drain_shutdown(g_pending_q);
    uint64_t pending_rem = (uint64_t)pending_queue_count(g_pending_q);
    (void)pulse_detach(g_dpp, g_vanish_pulse_code, 0);
    (void)pulse_detach(g_dpp, pulse_code, 0);
    (void)ConnectDetach(g_pulse_coid);
    g_pulse_coid = -1;
    dispatch_context_free(ctp);
    dispatch_destroy(g_dpp);
    g_dpp = NULL;

    uint64_t delays_ok = 0ULL;
    uint64_t unblocks = 0ULL;
    uint64_t drained = 0ULL;
    uint64_t stale_pulses = 0ULL;
    pending_queue_stats(g_pending_q, &delays_ok, &unblocks, &drained,
                        &stale_pulses);

    fprintf(stderr,
            "standin replay: shutdown requests_served=%llu mismatches=%zu "
            "faults=%u delays=%llu unblocks=%llu drained=%llu "
            "stale_pulses=%llu vanishes=%llu recoveries=%llu\n",
            (unsigned long long)g_reqs_served,
            matcher_total_mismatches(g_matcher),
            fault_glue_injected_total(g_fault_glue),
            (unsigned long long)delays_ok,
            (unsigned long long)unblocks,
            (unsigned long long)drained,
            (unsigned long long)stale_pulses,
            (unsigned long long)g_vanishes,
            (unsigned long long)g_recoveries);

    if (stats_out_path != NULL) {
        report_stats_t st;
        memset(&st, 0, sizeof(st));
        st.counters.requests_served = g_reqs_served;
        st.counters.open_ops = g_open_ops;
        st.counters.close_ops = g_close_ops;
        st.counters.read_ops = g_read_ops;
        st.counters.write_ops = g_write_ops;
        st.counters.devctl_ops = g_devctl_ops;
        st.counters.mismatches = (uint64_t)matcher_total_mismatches(g_matcher);
        st.counters.faults_injected =
            (uint64_t)fault_glue_injected_total(g_fault_glue);
        st.counters.faults_hang =
            (uint64_t)fault_glue_injected_by_action(g_fault_glue, FAULT_ACT_HANG);
        st.counters.faults_errno =
            (uint64_t)fault_glue_injected_by_action(g_fault_glue, FAULT_ACT_ERRNO);
        st.counters.faults_delay =
            (uint64_t)fault_glue_injected_by_action(g_fault_glue, FAULT_ACT_DELAY);
        st.counters.faults_corrupt =
            (uint64_t)fault_glue_injected_by_action(g_fault_glue, FAULT_ACT_CORRUPT);
        st.counters.faults_vanish =
            (uint64_t)fault_glue_injected_by_action(g_fault_glue, FAULT_ACT_VANISH);
        st.counters.delays_armed = g_delays_armed;
        st.counters.unblocks = unblocks;
        st.counters.drained = drained;
        st.counters.stale_pulses = stale_pulses;
        st.counters.vanishes = g_vanishes;
        st.counters.recoveries = g_recoveries;

        st.qnx_api.io_open = g_api_io_open;
        st.qnx_api.io_close_ocb = g_api_io_close_ocb;
        st.qnx_api.io_read = g_api_io_read;
        st.qnx_api.io_write = g_api_io_write;
        st.qnx_api.io_devctl = g_api_io_devctl;
        st.qnx_api.io_unblock = g_api_io_unblock;
        st.qnx_api.msg_reply = g_direct_msg_replies + delays_ok;
        st.qnx_api.msg_error = g_direct_msg_errors + unblocks + drained;
        st.qnx_api.sigev_pulse = g_api_sigev_pulse;
        st.qnx_api.resmgr_attach = g_api_resmgr_attach;
        st.qnx_api.resmgr_detach = g_api_resmgr_detach;

        st.pending_remaining = pending_rem;
        st.events = g_events;
        st.nevents = g_nevents;

        if (report_write_stats_file(stats_out_path, &st) != 0) {
            fprintf(stderr, "standin replay: warning: failed writing stats %s\n",
                    stats_out_path);
        }
    }

    pending_queue_free(g_pending_q);
    g_pending_q = NULL;
    fault_glue_destroy(g_fault_glue);
    g_fault_glue = NULL;
    matcher_free(g_matcher);
    g_matcher = NULL;
    return 0;
}

