/*
 * replay.c - Single-threaded QNX 8.0 virtual Resource Manager replay engine.
 * Touches matcher state solely from the dispatch thread; never parks requests.
 */
#include <devctl.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dcmd_all.h>
#include <sys/procmgr.h>
#include <sys/types.h>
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
#include "qnx_log.h"
#include "report.h"
#include "standin_version.h"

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

#define REPLAY_MAX_EVENTS 4096U

typedef struct {
    matcher_t              *matcher;
    fault_glue_t           *fault_glue;
    pending_queue_t        *pending_q;
    matcher_session_t      *pending_session;
    bool                    pending_has_session;
    bool                    verbose;
    bool                    extra_opens_enodev;
    uint64_t                reqs_served;
    uint64_t                open_ops;
    uint64_t                close_ops;
    uint64_t                read_ops;
    uint64_t                write_ops;
    uint64_t                devctl_ops;
    uint64_t                delays_armed;
    uint64_t                vanishes;
    uint64_t                recoveries;
    uint64_t                api_io_open;
    uint64_t                api_io_close_ocb;
    uint64_t                api_io_read;
    uint64_t                api_io_write;
    uint64_t                api_io_devctl;
    uint64_t                api_io_unblock;
    uint64_t                direct_msg_replies;
    uint64_t                direct_msg_errors;
    uint64_t                api_sigev_pulse;
    uint64_t                api_resmgr_attach;
    uint64_t                api_resmgr_detach;
    report_event_t         *events;
    size_t                  nevents;
    size_t                  cap_events;
    uint32_t                event_seq;
    dispatch_t             *dpp;
    int                     resmgr_id;
    const char             *mount_path;
    resmgr_attr_t           resmgr_attr;
    resmgr_connect_funcs_t  connect_funcs;
    resmgr_io_funcs_t       io_funcs;
    iofunc_mount_t          mount;
    iofunc_attr_t           attr;
    int                     pulse_coid;
    int                     vanish_pulse_code;
    timer_t                 vanish_timer;
    bool                    vanish_timer_armed;
    uint8_t                 reply_buf[sizeof(struct _io_devctl_reply) + REPLAY_MAX_IO];
    uint8_t                 in_buf[REPLAY_MAX_IO];
} replay_ctx_t;

static replay_ctx_t g_ctx;
static volatile sig_atomic_t g_stop = 0;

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
    uint32_t seq = g_ctx.event_seq++;
    if (g_ctx.nevents >= REPLAY_MAX_EVENTS) {
        return;
    }
    if (g_ctx.nevents >= g_ctx.cap_events) {
        size_t new_cap = (g_ctx.cap_events == 0U) ? 64U : (g_ctx.cap_events * 2U);
        if (new_cap > REPLAY_MAX_EVENTS) {
            new_cap = REPLAY_MAX_EVENTS;
        }
        report_event_t *grown = realloc(g_ctx.events,
                                        new_cap * sizeof(*grown));
        if (grown == NULL) {
            return;
        }
        g_ctx.events = grown;
        g_ctx.cap_events = new_cap;
    }
    report_event_t *ev = &g_ctx.events[g_ctx.nevents++];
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

static void replay_trigger_vanish(uint32_t recover_after_ms) {
    if (g_ctx.pending_q != NULL) {
        pending_drain_shutdown(g_ctx.pending_q);
    }
    if (g_ctx.resmgr_id != -1 && g_ctx.dpp != NULL) {
        (void)resmgr_detach(g_ctx.dpp, g_ctx.resmgr_id,
                            _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        g_ctx.api_resmgr_detach++;
        g_ctx.resmgr_id = -1;
        g_ctx.vanishes++;
        qnx_log_msg(SLOG2_INFO, "standin replay: vanished %s (recover_ms=%u)",
                    g_ctx.mount_path != NULL ? g_ctx.mount_path : "",
                    recover_after_ms);
        if (g_ctx.verbose) {
            fprintf(stderr, "standin replay: vanished %s (recover_ms=%u)\n",
                    g_ctx.mount_path != NULL ? g_ctx.mount_path : "",
                    recover_after_ms);
        }
    }
    if (recover_after_ms > 0U && g_ctx.pulse_coid != -1 &&
        g_ctx.vanish_pulse_code != -1) {
        if (g_ctx.vanish_timer_armed) {
            (void)timer_delete(g_ctx.vanish_timer);
            g_ctx.vanish_timer_armed = false;
        }
        struct sigevent ev;
        SIGEV_PULSE_PTR_INIT(&ev, g_ctx.pulse_coid, SIGEV_PULSE_PRIO_INHERIT,
                             g_ctx.vanish_pulse_code, NULL);
        if (timer_create(CLOCK_MONOTONIC, &ev, &g_ctx.vanish_timer) == 0) {
            struct itimerspec its;
            memset(&its, 0, sizeof(its));
            its.it_value.tv_sec = (time_t)(recover_after_ms / 1000U);
            its.it_value.tv_nsec =
                (long)((recover_after_ms % 1000U) * 1000000UL);
            if (timer_settime(g_ctx.vanish_timer, 0, &its, NULL) == 0) {
                g_ctx.vanish_timer_armed = true;
            } else {
                (void)timer_delete(g_ctx.vanish_timer);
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
    ocb->session = g_ctx.pending_session;
    ocb->has_session = g_ctx.pending_has_session;
    g_ctx.pending_session = NULL;
    g_ctx.pending_has_session = false;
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
    g_ctx.api_io_open++;
    /* Do not consume a recorded session for stat/realpath combine-close probes. */
    if (msg->connect.subtype == _IO_CONNECT_COMBINE_CLOSE) {
        g_ctx.pending_session = NULL;
        g_ctx.pending_has_session = false;
        return iofunc_open_default(ctp, msg, attr, extra);
    }

    /* Evaluate OPEN fault BEFORE matcher_bind_open so errno does not consume a session. */
    if (g_ctx.fault_glue != NULL) {
        fault_decision_t fdec;
        uint32_t next_sid = matcher_peek_next_session_id(g_ctx.matcher);
        fault_glue_eval(g_ctx.fault_glue, TRACE_OP_OPEN, msg->connect.ioflag,
                        next_sid, &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_ctx.reqs_served++;
            g_ctx.open_ops++;
            g_ctx.direct_msg_errors++;
            record_event(next_sid, TRACE_OP_OPEN, msg->connect.ioflag,
                         -1, fdec.err_value, true, &fdec, "fault_errno");
            return _RESMGR_ERRNO(fdec.err_value);
        }
    }

    matcher_session_t *sess = NULL;
    matcher_decision_t dec;
    int bind_rc = matcher_bind_open(g_ctx.matcher, msg->connect.ioflag,
                                    &sess, &dec);
    if (bind_rc != 0) {
        int err = (dec.err != 0) ? dec.err : ENODEV;
        g_ctx.direct_msg_errors++;
        record_event(0U, TRACE_OP_OPEN, msg->connect.ioflag, -1, err, false,
                     NULL, "extra_open_enodev");
        return _RESMGR_ERRNO(err);
    }

    uint32_t sid = matcher_session_id(sess);
    g_ctx.pending_session = sess;
    g_ctx.pending_has_session = true;
    int status = iofunc_open_default(ctp, msg, attr, extra);
    if (g_ctx.pending_session != NULL) {
        matcher_session_free(g_ctx.pending_session);
        g_ctx.pending_session = NULL;
        g_ctx.pending_has_session = false;
    }

    if (status == EOK) {
        g_ctx.reqs_served++;
        g_ctx.open_ops++;
        g_ctx.direct_msg_replies++;
        record_event(sid, TRACE_OP_OPEN, msg->connect.ioflag, 0, 0, true,
                     NULL, "open");
        if (g_ctx.verbose) {
            fprintf(stderr, "standin replay: open subtype=%u oflag=0x%x\n",
                    (unsigned)msg->connect.subtype,
                    (unsigned)msg->connect.ioflag);
        }
    } else {
        g_ctx.direct_msg_errors++;
    }
    return status;
}

static int replay_io_close_ocb(resmgr_context_t *ctp, void *reserved,
                               RESMGR_OCB_T *ocb) {
    UNUSED(reserved);
    g_ctx.api_io_close_ocb++;
    if (ocb->has_session) {
        g_ctx.reqs_served++;
        g_ctx.close_ops++;
        g_ctx.direct_msg_replies++;
        record_event(matcher_session_id(ocb->session), TRACE_OP_CLOSE, 0U,
                     0, 0, true, NULL, "close");
    }
    if (g_ctx.verbose) {
        fprintf(stderr, "standin replay: close_ocb\n");
    }
    return iofunc_close_ocb_default(ctp, NULL, &ocb->hdr);
}

static int replay_io_read(resmgr_context_t *ctp, io_read_t *msg,
                          RESMGR_OCB_T *ocb) {
    g_ctx.api_io_read++;
    int nonblock = 0;
    int status = iofunc_read_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(ENOSYS);
    }

    size_t req_nbytes = _IO_READ_GET_NBYTES(msg);
    if (ocb->session == NULL) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(EBADF);
    }
    uint32_t sid = matcher_session_id(ocb->session);
    if (req_nbytes == 0U) {
        g_ctx.reqs_served++;
        g_ctx.read_ops++;
        g_ctx.direct_msg_replies++;
        record_event(sid, TRACE_OP_READ, 0U, 0, 0, true, NULL, "zero_read");
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    uint32_t req_u32 = (req_nbytes > (size_t)UINT32_MAX)
                           ? UINT32_MAX
                           : (uint32_t)req_nbytes;
    g_ctx.reqs_served++;
    g_ctx.read_ops++;

    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_ctx.fault_glue != NULL) {
        fault_glue_eval(g_ctx.fault_glue, TRACE_OP_READ, req_u32, sid, &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_ctx.direct_msg_errors++;
            record_event(sid, TRACE_OP_READ, req_u32, -1, fdec.err_value,
                         true, &fdec, "fault_errno");
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_ctx.pending_q != NULL) {
            if (pending_park_hang_ex(g_ctx.pending_q, (int)ctp->rcvid, TRACE_OP_READ,
                                     ocb, fdec.ignore_unblock) == 0) {
                record_event(sid, TRACE_OP_READ, req_u32, 0, 0, true, &fdec,
                             "parked_hang");
                return _RESMGR_NOREPLY;
            }
            g_ctx.direct_msg_errors++;
            return _RESMGR_ERRNO(ENOMEM);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_VANISH) {
            record_event(sid, TRACE_OP_READ, req_u32, -1, ENODEV, true, &fdec,
                         "vanish");
            replay_trigger_vanish(fdec.recover_after_ms);
            g_ctx.direct_msg_errors++;
            return _RESMGR_ERRNO(ENODEV);
        }
    }

    matcher_decision_t dec;
    matcher_match_read(ocb->session, req_u32, &dec);

    if (dec.err != 0) {
        char mbuf[64];
        const char *detail = "recorded_err";
        if (!dec.matched) {
            matcher_format_mismatch_detail(&dec, req_u32, mbuf, sizeof(mbuf));
            detail = mbuf;
        }
        g_ctx.direct_msg_errors++;
        record_event(sid, TRACE_OP_READ, req_u32, -1, dec.err, dec.matched,
                     fdec.triggered ? &fdec : NULL, detail);
        return _RESMGR_ERRNO(dec.err);
    }

    uint32_t give = (dec.nbytes > REPLAY_MAX_IO) ? REPLAY_MAX_IO : dec.nbytes;
    if (give > 0U && dec.out != NULL) {
        memcpy(g_ctx.reply_buf, dec.out, give);
    }
    if (fdec.triggered && fdec.action == FAULT_ACT_CORRUPT) {
        fault_glue_apply_corrupt(g_ctx.fault_glue, &fdec, g_ctx.reply_buf, &give,
                                 REPLAY_MAX_IO);
    } else if (g_ctx.fault_glue != NULL && give > 0U) {
        fault_glue_record_good_read(g_ctx.fault_glue, g_ctx.reply_buf, give);
    }

    ocb->hdr.attr->flags |= IOFUNC_ATTR_ATIME;
    if (fdec.triggered && fdec.action == FAULT_ACT_DELAY &&
        g_ctx.pending_q != NULL) {
        int prc = pending_arm_delay_iov(g_ctx.pending_q, (int)ctp->rcvid,
                                        TRACE_OP_READ, (long)give,
                                        NULL, 0U,
                                        (give > 0U) ? g_ctx.reply_buf : NULL,
                                        give, ocb, fdec.delay_ms);
        if (prc == 0) {
            g_ctx.delays_armed++;
            record_event(sid, TRACE_OP_READ, req_u32, (int32_t)give, 0, true,
                         &fdec, "delay_armed");
            return _RESMGR_NOREPLY;
        }
    }

    record_event(sid, TRACE_OP_READ, req_u32, (int32_t)give, 0, true,
                 fdec.triggered ? &fdec : NULL,
                 fdec.triggered ? "corrupt" : "ok");
    g_ctx.direct_msg_replies++;
    _IO_SET_READ_NBYTES(ctp, (long)give);
    if (give == 0U) {
        return _RESMGR_NPARTS(0);
    }
    if (g_ctx.verbose) {
        fprintf(stderr, "standin replay: read req=%zu -> %u byte(s)\n",
                req_nbytes, give);
    }
    return _RESMGR_PTR(ctp, g_ctx.reply_buf, give);
}

static int replay_io_write(resmgr_context_t *ctp, io_write_t *msg,
                           RESMGR_OCB_T *ocb) {
    g_ctx.api_io_write++;
    int nonblock = 0;
    int status = iofunc_write_verify(ctp, msg, &ocb->hdr, &nonblock);
    if (status != EOK) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(status);
    }

    uint32_t xtype = msg->i.xtype & _IO_XTYPE_MASK;
    if (xtype != _IO_XTYPE_NONE) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(ENOSYS);
    }
    if (ocb->session == NULL) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(EBADF);
    }
    uint32_t sid = matcher_session_id(ocb->session);

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    if (nbytes == 0U) {
        g_ctx.reqs_served++;
        g_ctx.write_ops++;
        g_ctx.direct_msg_replies++;
        record_event(sid, TRACE_OP_WRITE, 0U, 0, 0, true, NULL, "zero_write");
        _IO_SET_WRITE_NBYTES(ctp, 0);
        return _RESMGR_ERRNO(EOK);
    }
    if (nbytes > REPLAY_MAX_IO) {
        nbytes = REPLAY_MAX_IO;
    }

    ssize_t rbytes = resmgr_msgread(ctp, g_ctx.in_buf, nbytes,
                                    ctp->offset + sizeof(msg->i));
    if (rbytes < 0) {
        int err = errno;
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(err != 0 ? err : EFAULT);
    }
    if ((size_t)rbytes < nbytes) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(EFAULT);
    }

    g_ctx.reqs_served++;
    g_ctx.write_ops++;
    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_ctx.fault_glue != NULL) {
        fault_glue_eval(g_ctx.fault_glue, TRACE_OP_WRITE, 0U, sid, &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_ctx.direct_msg_errors++;
            record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, -1,
                         fdec.err_value, true, &fdec, "fault_errno");
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_ctx.pending_q != NULL) {
            if (pending_park_hang_ex(g_ctx.pending_q, (int)ctp->rcvid, TRACE_OP_WRITE,
                                     ocb, fdec.ignore_unblock) == 0) {
                record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, 0, 0,
                             true, &fdec, "parked_hang");
                return _RESMGR_NOREPLY;
            }
            g_ctx.direct_msg_errors++;
            return _RESMGR_ERRNO(ENOMEM);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_VANISH) {
            record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, -1, ENODEV,
                         true, &fdec, "vanish");
            replay_trigger_vanish(fdec.recover_after_ms);
            g_ctx.direct_msg_errors++;
            return _RESMGR_ERRNO(ENODEV);
        }
    }

    matcher_decision_t dec;
    matcher_match_write(ocb->session, g_ctx.in_buf, (uint32_t)nbytes, &dec);
    if (dec.err != 0) {
        char mbuf[64];
        const char *detail = "recorded_err";
        if (!dec.matched) {
            matcher_format_mismatch_detail(&dec, (uint32_t)nbytes, mbuf,
                                           sizeof(mbuf));
            detail = mbuf;
        }
        g_ctx.direct_msg_errors++;
        record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, -1, dec.err,
                     dec.matched, fdec.triggered ? &fdec : NULL, detail);
        return _RESMGR_ERRNO(dec.err);
    }

    ocb->hdr.attr->flags |= IOFUNC_ATTR_MTIME | IOFUNC_ATTR_CTIME;
    if (fdec.triggered && fdec.action == FAULT_ACT_DELAY &&
        g_ctx.pending_q != NULL) {
        int prc = pending_arm_delay_iov(g_ctx.pending_q, (int)ctp->rcvid,
                                        TRACE_OP_WRITE, (long)dec.ret,
                                        NULL, 0U, NULL, 0U, ocb, fdec.delay_ms);
        if (prc == 0) {
            g_ctx.delays_armed++;
            record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, dec.ret, 0,
                         true, &fdec, "delay_armed");
            return _RESMGR_NOREPLY;
        }
    }
    if (g_ctx.verbose) {
        fprintf(stderr, "standin replay: write len=%zu -> ret=%d\n",
                nbytes, dec.ret);
    }
    record_event(sid, TRACE_OP_WRITE, (uint32_t)nbytes, dec.ret, 0, true,
                 NULL, "ok");
    g_ctx.direct_msg_replies++;
    _IO_SET_WRITE_NBYTES(ctp, (long)dec.ret);
    return _RESMGR_ERRNO(EOK);
}

static int replay_io_devctl(resmgr_context_t *ctp, io_devctl_t *msg,
                            RESMGR_OCB_T *ocb) {
    g_ctx.api_io_devctl++;
    int dcmd = msg->i.dcmd;
    if (dcmd != DCMD_ALL_SETFLAGS) {
        int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
        if (status != _RESMGR_DEFAULT) {
            return status;
        }
    }
    if (ocb->session == NULL) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(EBADF);
    }
    uint32_t sid = matcher_session_id(ocb->session);

    unsigned dir = (unsigned)get_device_direction(dcmd);
    size_t nbytes = msg->i.nbytes;
    if (nbytes > REPLAY_MAX_IO) {
        g_ctx.direct_msg_errors++;
        return _RESMGR_ERRNO(EINVAL);
    }

    uint32_t in_len = 0U;
    if ((dir & (unsigned)DEVDIR_TO) != 0U && nbytes > 0U) {
        ssize_t rbytes = resmgr_msgread(ctp, g_ctx.in_buf, nbytes,
                                        ctp->offset + sizeof(msg->i));
        if (rbytes < 0) {
            int err = errno;
            g_ctx.direct_msg_errors++;
            return _RESMGR_ERRNO(err != 0 ? err : EFAULT);
        }
        if ((size_t)rbytes < nbytes) {
            g_ctx.direct_msg_errors++;
            return _RESMGR_ERRNO(EINVAL);
        }
        in_len = (uint32_t)nbytes;
    }

    g_ctx.reqs_served++;
    g_ctx.devctl_ops++;
    fault_decision_t fdec;
    memset(&fdec, 0, sizeof(fdec));
    if (g_ctx.fault_glue != NULL) {
        fault_glue_eval(g_ctx.fault_glue, TRACE_OP_DEVCTL, (uint32_t)dcmd, sid,
                        &fdec);
        if (fdec.triggered && fdec.action == FAULT_ACT_ERRNO) {
            g_ctx.direct_msg_errors++;
            record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, -1,
                         fdec.err_value, true, &fdec, "fault_errno");
            return _RESMGR_ERRNO(fdec.err_value);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_HANG &&
            g_ctx.pending_q != NULL) {
            if (pending_park_hang_ex(g_ctx.pending_q, (int)ctp->rcvid, TRACE_OP_DEVCTL,
                                     ocb, fdec.ignore_unblock) == 0) {
                record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, 0, 0,
                             true, &fdec, "parked_hang");
                return _RESMGR_NOREPLY;
            }
            g_ctx.direct_msg_errors++;
            return _RESMGR_ERRNO(ENOMEM);
        }
        if (fdec.triggered && fdec.action == FAULT_ACT_VANISH) {
            record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, -1, ENODEV,
                         true, &fdec, "vanish");
            replay_trigger_vanish(fdec.recover_after_ms);
            g_ctx.direct_msg_errors++;
            return _RESMGR_ERRNO(ENODEV);
        }
    }

    matcher_decision_t dec;
    matcher_match_devctl(ocb->session, (uint32_t)dcmd,
                         (in_len > 0U) ? g_ctx.in_buf : NULL, in_len, &dec);
    if (dec.err != 0) {
        char mbuf[64];
        const char *detail = "recorded_err";
        if (!dec.matched) {
            matcher_format_mismatch_detail(&dec, (uint32_t)dcmd, mbuf,
                                           sizeof(mbuf));
            detail = mbuf;
        }
        g_ctx.direct_msg_errors++;
        record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, -1, dec.err,
                     dec.matched, fdec.triggered ? &fdec : NULL, detail);
        return _RESMGR_ERRNO(dec.err);
    }

    uint32_t out_bytes = 0U;
    if ((dir & (unsigned)DEVDIR_FROM) != 0U && nbytes > 0U) {
        out_bytes = (dec.nbytes < nbytes) ? dec.nbytes : (uint32_t)nbytes;
    }

    struct _io_devctl_reply *rep = (struct _io_devctl_reply *)g_ctx.reply_buf;
    memset(rep, 0, sizeof(*rep));
    rep->ret_val = dec.ret;
    if (out_bytes > 0U && dec.out != NULL) {
        memcpy(g_ctx.reply_buf + sizeof(*rep), dec.out, out_bytes);
    }
    if (fdec.triggered && fdec.action == FAULT_ACT_CORRUPT && out_bytes > 0U) {
        fault_glue_apply_corrupt(g_ctx.fault_glue, &fdec,
                                 g_ctx.reply_buf + sizeof(*rep),
                                 &out_bytes, REPLAY_MAX_IO);
    }
    rep->nbytes = out_bytes;

    if (fdec.triggered && fdec.action == FAULT_ACT_DELAY &&
        g_ctx.pending_q != NULL) {
        int prc = pending_arm_delay_iov(
            g_ctx.pending_q, (int)ctp->rcvid, TRACE_OP_DEVCTL, EOK,
            rep, sizeof(*rep),
            (out_bytes > 0U) ? (g_ctx.reply_buf + sizeof(*rep)) : NULL,
            out_bytes, ocb, fdec.delay_ms);
        if (prc == 0) {
            g_ctx.delays_armed++;
            record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, dec.ret, 0,
                         true, &fdec, "delay_armed");
            return _RESMGR_NOREPLY;
        }
    }

    if (g_ctx.verbose) {
        fprintf(stderr,
                "standin replay: devctl dcmd=0x%08x ret=%d out=%u\n",
                (unsigned)dcmd, dec.ret, out_bytes);
    }

    record_event(sid, TRACE_OP_DEVCTL, (uint32_t)dcmd, dec.ret, 0, true,
                 fdec.triggered ? &fdec : NULL,
                 fdec.triggered ? "corrupt" : "ok");
    g_ctx.direct_msg_replies++;
    _RESMGR_STATUS(ctp, EOK);
    return _RESMGR_PTR(ctp, g_ctx.reply_buf, sizeof(*rep) + out_bytes);
}

static int replay_io_unblock(resmgr_context_t *ctp, io_pulse_t *msg,
                             RESMGR_OCB_T *ocb) {
    g_ctx.api_io_unblock++;
    if (g_ctx.pending_q != NULL) {
        int ures = pending_handle_unblock_ex(g_ctx.pending_q, (int)ctp->rcvid);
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
                if (g_ctx.verbose) {
                    fprintf(stderr, "standin replay: unblock ignored rcvid=%d\n",
                            (int)ctp->rcvid);
                }
            } else {
                record_event(sid, TRACE_OP_READ, 0U, -1, EINTR, true, &fdec,
                             "unblocked_eintr");
                if (g_ctx.verbose) {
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
    g_ctx.api_sigev_pulse++;
    if (g_ctx.pending_q != NULL) {
        uint64_t id = (uint64_t)(uintptr_t)ctp->msg->pulse.value.sival_ptr;
        (void)pending_handle_pulse(g_ctx.pending_q, id);
    }
    return 0;
}

static int replay_vanish_recover_pulse(message_context_t *ctp, int code,
                                         unsigned flags, void *handle) {
    UNUSED(ctp);
    UNUSED(code);
    UNUSED(flags);
    UNUSED(handle);
    g_ctx.api_sigev_pulse++;
    if (g_ctx.vanish_timer_armed) {
        (void)timer_delete(g_ctx.vanish_timer);
        g_ctx.vanish_timer_armed = false;
    }
    if (!g_stop && g_ctx.resmgr_id == -1 && g_ctx.dpp != NULL &&
        g_ctx.mount_path != NULL) {
        /* Recovery re-attaches without rewinding sessions; --extra-opens applies. */
        g_ctx.resmgr_id = resmgr_attach(g_ctx.dpp, &g_ctx.resmgr_attr,
                                        g_ctx.mount_path, _FTYPE_ANY, 0U,
                                        &g_ctx.connect_funcs,
                                        &g_ctx.io_funcs, &g_ctx.attr);
        if (g_ctx.resmgr_id != -1) {
            g_ctx.api_resmgr_attach++;
            g_ctx.recoveries++;
            qnx_log_msg(SLOG2_INFO, "standin replay: recovered %s",
                        g_ctx.mount_path);
            if (g_ctx.verbose) {
                fprintf(stderr,
                        "standin replay: recovered %s "
                        "(sessions=%zu, extra_opens=%s)\n",
                        g_ctx.mount_path,
                        matcher_session_count(g_ctx.matcher),
                        g_ctx.extra_opens_enodev ? "enodev" : "reuse");
            }
        } else {
            perror("standin replay: recover resmgr_attach");
            qnx_log_msg(SLOG2_ERROR, "standin replay: recover failed for %s",
                        g_ctx.mount_path);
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
            "[--timing none|recorded|scaled:<factor>] "
            "[--mode <octal>] [--uid <id>] [--gid <id>] [-v] [-V]\n");
}

static int parse_u32_base(const char *s, int base, uint32_t max_val,
                          uint32_t *out) {
    if (s == NULL || *s == '\0' || s[0] == '-') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, base);
    if (errno != 0 || end == s || *end != '\0' || v > max_val) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static void drop_replay_abilities(bool keep_pathspace) {
    unsigned root_deny = PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY;
    unsigned nonroot_deny = PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY;
    /* Keep PATHSPACE when FAULT_ACT_VANISH will re-attach during recovery. */
    if (!keep_pathspace) {
        (void)procmgr_ability(0,
                              root_deny | PROCMGR_AID_PATHSPACE,
                              nonroot_deny | PROCMGR_AID_PATHSPACE,
                              PROCMGR_AID_EOL);
    }
    (void)procmgr_ability(0,
                          root_deny | PROCMGR_AID_SETUID,
                          root_deny | PROCMGR_AID_SETGID,
                          root_deny | PROCMGR_AID_FORK,
                          root_deny | PROCMGR_AID_SPAWN,
                          root_deny | PROCMGR_AID_REBOOT,
                          root_deny | PROCMGR_AID_IO,
                          root_deny | PROCMGR_AID_MEM_PHYS,
                          nonroot_deny | PROCMGR_AID_FORK,
                          nonroot_deny | PROCMGR_AID_SPAWN,
                          PROCMGR_AID_EOL);
}

static void replay_cleanup(int pulse_code, dispatch_context_t *ctp) {
    if (g_ctx.vanish_timer_armed) {
        (void)timer_delete(g_ctx.vanish_timer);
        g_ctx.vanish_timer_armed = false;
    }
    if (g_ctx.resmgr_id != -1 && g_ctx.dpp != NULL) {
        (void)resmgr_detach(g_ctx.dpp, g_ctx.resmgr_id,
                            _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        g_ctx.resmgr_id = -1;
    }
    if (g_ctx.pending_q != NULL) {
        pending_queue_free(g_ctx.pending_q);
        g_ctx.pending_q = NULL;
    }
    if (g_ctx.pulse_coid != -1) {
        (void)ConnectDetach(g_ctx.pulse_coid);
        g_ctx.pulse_coid = -1;
    }
    if (g_ctx.dpp != NULL) {
        if (g_ctx.vanish_pulse_code != -1) {
            (void)pulse_detach(g_ctx.dpp, g_ctx.vanish_pulse_code, 0);
            g_ctx.vanish_pulse_code = -1;
        }
        if (pulse_code != -1) {
            (void)pulse_detach(g_ctx.dpp, pulse_code, 0);
        }
        if (ctp != NULL) {
            dispatch_context_free(ctp);
        }
        dispatch_destroy(g_ctx.dpp);
        g_ctx.dpp = NULL;
    }
    if (g_ctx.fault_glue != NULL) {
        fault_glue_destroy(g_ctx.fault_glue);
        g_ctx.fault_glue = NULL;
    }
    if (g_ctx.matcher != NULL) {
        matcher_free(g_ctx.matcher);
        g_ctx.matcher = NULL;
    }
    free(g_ctx.events);
    g_ctx.events = NULL;
    g_ctx.nevents = 0U;
    g_ctx.cap_events = 0U;
    qnx_log_shutdown();
}

enum {
    OPT_TRACE = 256,
    OPT_MOUNT,
    OPT_FAULTS,
    OPT_STATS_OUT,
    OPT_CHECK_FAULTS,
    OPT_EOF,
    OPT_MATCH,
    OPT_EXTRA_OPENS,
    OPT_ON_MISMATCH,
    OPT_TIMING,
    OPT_MODE,
    OPT_UID,
    OPT_GID
};

int standin_replay_main(int argc, char **argv) {
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.resmgr_id = -1;
    g_ctx.pulse_coid = -1;
    g_ctx.vanish_pulse_code = -1;
    g_stop = 0;

    const char *trace_path = NULL;
    const char *mount_path = NULL;
    const char *faults_path = NULL;
    const char *stats_out_path = NULL;
    const char *timing_arg = "none";
    bool check_faults = false;
    mode_t dev_mode = 0660;
    bool has_uid = false;
    bool has_gid = false;
    uid_t dev_uid = 0;
    gid_t dev_gid = 0;
    matcher_cfg_t mcfg = matcher_default_cfg();

    static const struct option long_opts[] = {
        {"trace", required_argument, NULL, OPT_TRACE},
        {"mount", required_argument, NULL, OPT_MOUNT},
        {"faults", required_argument, NULL, OPT_FAULTS},
        {"stats-out", required_argument, NULL, OPT_STATS_OUT},
        {"check-faults", no_argument, NULL, OPT_CHECK_FAULTS},
        {"eof", required_argument, NULL, OPT_EOF},
        {"match", required_argument, NULL, OPT_MATCH},
        {"extra-opens", required_argument, NULL, OPT_EXTRA_OPENS},
        {"on-mismatch", required_argument, NULL, OPT_ON_MISMATCH},
        {"timing", required_argument, NULL, OPT_TIMING},
        {"mode", required_argument, NULL, OPT_MODE},
        {"uid", required_argument, NULL, OPT_UID},
        {"gid", required_argument, NULL, OPT_GID},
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
        case OPT_TRACE:
            trace_path = optarg;
            break;
        case OPT_MOUNT:
            mount_path = optarg;
            break;
        case OPT_FAULTS:
            faults_path = optarg;
            break;
        case OPT_STATS_OUT:
            stats_out_path = optarg;
            break;
        case OPT_CHECK_FAULTS:
            check_faults = true;
            break;
        case OPT_EOF:
            if (strcmp(optarg, "wrap") == 0) {
                mcfg.eof_policy = MATCH_EOF_WRAP;
            } else if (strcmp(optarg, "zero") == 0) {
                mcfg.eof_policy = MATCH_EOF_ZERO;
            } else if (strcmp(optarg, "error") == 0) {
                mcfg.eof_policy = MATCH_EOF_ERROR;
            } else {
                print_replay_usage();
                return 2;
            }
            break;
        case OPT_MATCH:
            if (strcmp(optarg, "relaxed") == 0) {
                mcfg.match_mode = MATCH_MODE_RELAXED;
            } else if (strcmp(optarg, "strict") == 0) {
                mcfg.match_mode = MATCH_MODE_STRICT;
            } else {
                print_replay_usage();
                return 2;
            }
            break;
        case OPT_EXTRA_OPENS:
            if (strcmp(optarg, "reuse") == 0) {
                mcfg.extra_opens = MATCH_EXTRA_REUSE;
            } else if (strcmp(optarg, "enodev") == 0) {
                mcfg.extra_opens = MATCH_EXTRA_ENODEV;
            } else {
                print_replay_usage();
                return 2;
            }
            break;
        case OPT_ON_MISMATCH:
            if (strcmp(optarg, "default") == 0) {
                mcfg.on_mismatch = MATCH_MISMATCH_DEFAULT;
            } else if (strcmp(optarg, "enosys") == 0) {
                mcfg.on_mismatch = MATCH_MISMATCH_ENOSYS;
            } else if (strcmp(optarg, "einval") == 0) {
                mcfg.on_mismatch = MATCH_MISMATCH_EINVAL;
            } else {
                print_replay_usage();
                return 2;
            }
            break;
        case OPT_TIMING:
            if (strcmp(optarg, "none") == 0 ||
                strcmp(optarg, "recorded") == 0) {
                timing_arg = optarg;
            } else if (strncmp(optarg, "scaled:", 7U) == 0 &&
                       optarg[7] != '\0') {
                char *end = NULL;
                double factor = strtod(optarg + 7U, &end);
                if (end == (optarg + 7U) || *end != '\0' || factor <= 0.0) {
                    print_replay_usage();
                    return 2;
                }
                timing_arg = optarg;
            } else {
                print_replay_usage();
                return 2;
            }
            break;
        case OPT_MODE: {
            uint32_t mval = 0U;
            if (parse_u32_base(optarg, 8, 07777U, &mval) != 0) {
                fprintf(stderr, "standin replay: invalid octal --mode %s\n",
                        optarg);
                return 2;
            }
            dev_mode = (mode_t)mval;
            break;
        }
        case OPT_UID: {
            uint32_t uval = 0U;
            if (parse_u32_base(optarg, 10, UINT32_MAX, &uval) != 0) {
                fprintf(stderr, "standin replay: invalid --uid %s\n", optarg);
                return 2;
            }
            dev_uid = (uid_t)uval;
            has_uid = true;
            break;
        }
        case OPT_GID: {
            uint32_t gval = 0U;
            if (parse_u32_base(optarg, 10, UINT32_MAX, &gval) != 0) {
                fprintf(stderr, "standin replay: invalid --gid %s\n", optarg);
                return 2;
            }
            dev_gid = (gid_t)gval;
            has_gid = true;
            break;
        }
        case 'v':
            g_ctx.verbose = true;
            break;
        case 'V':
            printf("standin %s\n", STANDIN_VERSION);
            return 0;
        case 'h':
            print_replay_usage();
            return 0;
        default:
            print_replay_usage();
            return 2;
        }
    }
    if (optind < argc) {
        print_replay_usage();
        return 2;
    }

    if (trace_path == NULL) {
        print_replay_usage();
        return 2;
    }

    fault_cfg_t fcfg;
    memset(&fcfg, 0, sizeof(fcfg));
    bool has_vanish_rule = false;
    if (faults_path != NULL) {
        char err[256];
        if (fault_cfg_load(faults_path, &fcfg, err, sizeof(err)) != 0) {
            fprintf(stderr, "standin replay: fault config error: %s\n", err);
            return 2;
        }
        for (size_t ri = 0U; ri < fcfg.nrules; ri++) {
            if (fcfg.rules[ri].action == FAULT_ACT_VANISH) {
                has_vanish_rule = true;
                break;
            }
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

    if (mount_path == NULL) {
        print_replay_usage();
        return 2;
    }

    qnx_log_init("standin_replay");

    if (faults_path != NULL) {
        g_ctx.fault_glue = fault_glue_create(&fcfg, g_ctx.verbose);
        if (g_ctx.fault_glue == NULL) {
            fprintf(stderr, "standin replay: out of memory for fault engine\n");
            replay_cleanup(-1, NULL);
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

    g_ctx.extra_opens_enodev = (mcfg.extra_opens == MATCH_EXTRA_ENODEV);
    trace_status_t tst = matcher_load(&g_ctx.matcher, trace_path, &mcfg);
    if (tst != TRACE_OK) {
        fprintf(stderr, "standin replay: failed to load trace %s (%d)\n",
                trace_path, (int)tst);
        replay_cleanup(-1, NULL);
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    g_ctx.dpp = dispatch_create();
    if (g_ctx.dpp == NULL) {
        perror("standin replay: dispatch_create");
        replay_cleanup(-1, NULL);
        return 1;
    }

    g_ctx.mount_path = mount_path;
    memset(&g_ctx.resmgr_attr, 0, sizeof(g_ctx.resmgr_attr));
    g_ctx.resmgr_attr.nparts_max = 4U;
    g_ctx.resmgr_attr.msg_max_size = 2048U;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_ctx.connect_funcs,
                     _RESMGR_IO_NFUNCS, &g_ctx.io_funcs);
    g_ctx.connect_funcs.open = replay_io_open;
    g_ctx.io_funcs.close_ocb = replay_io_close_ocb;
    g_ctx.io_funcs.read = replay_io_read;
    g_ctx.io_funcs.write = replay_io_write;
    g_ctx.io_funcs.devctl = replay_io_devctl;
    g_ctx.io_funcs.unblock = replay_io_unblock;

    int pulse_code = pulse_attach(g_ctx.dpp, MSG_FLAG_ALLOC_PULSE, 0,
                                  replay_pulse_handler, NULL);
    if (pulse_code == -1) {
        perror("standin replay: pulse_attach");
        replay_cleanup(-1, NULL);
        return 1;
    }
    g_ctx.vanish_pulse_code = pulse_attach(g_ctx.dpp, MSG_FLAG_ALLOC_PULSE, 0,
                                           replay_vanish_recover_pulse, NULL);
    if (g_ctx.vanish_pulse_code == -1) {
        perror("standin replay: pulse_attach(vanish)");
        replay_cleanup(pulse_code, NULL);
        return 1;
    }
    g_ctx.pulse_coid = message_connect(g_ctx.dpp, MSG_FLAG_SIDE_CHANNEL);
    if (g_ctx.pulse_coid == -1) {
        perror("standin replay: message_connect");
        replay_cleanup(pulse_code, NULL);
        return 1;
    }
    g_ctx.pending_q = pending_queue_create(g_ctx.pulse_coid, pulse_code);
    if (g_ctx.pending_q == NULL) {
        perror("standin replay: pending_queue_create");
        replay_cleanup(pulse_code, NULL);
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

    iofunc_mount_init(&g_ctx.mount, sizeof(g_ctx.mount));
    g_ctx.mount.funcs = &ocb_funcs;

    iofunc_attr_init(&g_ctx.attr, S_IFCHR | dev_mode, NULL, NULL);
    if (has_uid) {
        g_ctx.attr.uid = dev_uid;
    }
    if (has_gid) {
        g_ctx.attr.gid = dev_gid;
    }
    g_ctx.attr.mount = &g_ctx.mount;

    g_ctx.resmgr_id = resmgr_attach(g_ctx.dpp, &g_ctx.resmgr_attr, mount_path,
                                    _FTYPE_ANY, 0U, &g_ctx.connect_funcs,
                                    &g_ctx.io_funcs, &g_ctx.attr);
    if (g_ctx.resmgr_id != -1) {
        g_ctx.api_resmgr_attach++;
    } else {
        perror("standin replay: resmgr_attach");
        replay_cleanup(pulse_code, NULL);
        return 1;
    }

    drop_replay_abilities(has_vanish_rule);

    dispatch_context_t *ctp = dispatch_context_alloc(g_ctx.dpp);
    if (ctp == NULL) {
        perror("standin replay: dispatch_context_alloc");
        replay_cleanup(pulse_code, NULL);
        return 1;
    }

    fprintf(stderr,
            "standin replay: mounted %s (trace=%s, sessions=%zu, mode=%04o)\n",
            mount_path, trace_path, matcher_session_count(g_ctx.matcher),
            (unsigned)dev_mode);
    qnx_log_msg(SLOG2_INFO, "standin replay: mounted %s (trace=%s, sessions=%zu)",
                mount_path, trace_path, matcher_session_count(g_ctx.matcher));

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

    if (g_ctx.vanish_timer_armed) {
        (void)timer_delete(g_ctx.vanish_timer);
        g_ctx.vanish_timer_armed = false;
    }
    if (g_ctx.resmgr_id != -1) {
        (void)resmgr_detach(g_ctx.dpp, g_ctx.resmgr_id,
                            _RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE);
        g_ctx.api_resmgr_detach++;
        g_ctx.resmgr_id = -1;
    }
    pending_drain_shutdown(g_ctx.pending_q);
    uint64_t pending_rem = (uint64_t)pending_queue_count(g_ctx.pending_q);

    uint64_t delays_ok = 0ULL;
    uint64_t unblocks = 0ULL;
    uint64_t drained = 0ULL;
    uint64_t stale_pulses = 0ULL;
    pending_queue_stats(g_ctx.pending_q, &delays_ok, &unblocks, &drained,
                        &stale_pulses);

    fprintf(stderr,
            "standin replay: shutdown requests_served=%llu mismatches=%zu "
            "faults=%u delays=%llu unblocks=%llu drained=%llu "
            "stale_pulses=%llu vanishes=%llu recoveries=%llu\n",
            (unsigned long long)g_ctx.reqs_served,
            matcher_total_mismatches(g_ctx.matcher),
            fault_glue_injected_total(g_ctx.fault_glue),
            (unsigned long long)delays_ok,
            (unsigned long long)unblocks,
            (unsigned long long)drained,
            (unsigned long long)stale_pulses,
            (unsigned long long)g_ctx.vanishes,
            (unsigned long long)g_ctx.recoveries);
    qnx_log_msg(SLOG2_INFO,
                "standin replay: shutdown requests=%llu mismatches=%zu faults=%u",
                (unsigned long long)g_ctx.reqs_served,
                matcher_total_mismatches(g_ctx.matcher),
                fault_glue_injected_total(g_ctx.fault_glue));

    if (stats_out_path != NULL) {
        report_stats_t st;
        memset(&st, 0, sizeof(st));
        st.counters.requests_served = g_ctx.reqs_served;
        st.counters.open_ops = g_ctx.open_ops;
        st.counters.close_ops = g_ctx.close_ops;
        st.counters.read_ops = g_ctx.read_ops;
        st.counters.write_ops = g_ctx.write_ops;
        st.counters.devctl_ops = g_ctx.devctl_ops;
        st.counters.mismatches = (uint64_t)matcher_total_mismatches(g_ctx.matcher);
        st.counters.faults_injected =
            (uint64_t)fault_glue_injected_total(g_ctx.fault_glue);
        st.counters.faults_hang =
            (uint64_t)fault_glue_injected_by_action(g_ctx.fault_glue, FAULT_ACT_HANG);
        st.counters.faults_errno =
            (uint64_t)fault_glue_injected_by_action(g_ctx.fault_glue, FAULT_ACT_ERRNO);
        st.counters.faults_delay =
            (uint64_t)fault_glue_injected_by_action(g_ctx.fault_glue, FAULT_ACT_DELAY);
        st.counters.faults_corrupt =
            (uint64_t)fault_glue_injected_by_action(g_ctx.fault_glue, FAULT_ACT_CORRUPT);
        st.counters.faults_vanish =
            (uint64_t)fault_glue_injected_by_action(g_ctx.fault_glue, FAULT_ACT_VANISH);
        st.counters.delays_armed = g_ctx.delays_armed;
        st.counters.unblocks = unblocks;
        st.counters.drained = drained;
        st.counters.stale_pulses = stale_pulses;
        st.counters.vanishes = g_ctx.vanishes;
        st.counters.recoveries = g_ctx.recoveries;

        st.qnx_api.io_open = g_ctx.api_io_open;
        st.qnx_api.io_close_ocb = g_ctx.api_io_close_ocb;
        st.qnx_api.io_read = g_ctx.api_io_read;
        st.qnx_api.io_write = g_ctx.api_io_write;
        st.qnx_api.io_devctl = g_ctx.api_io_devctl;
        st.qnx_api.io_unblock = g_ctx.api_io_unblock;
        st.qnx_api.msg_reply = g_ctx.direct_msg_replies + delays_ok;
        st.qnx_api.msg_error = g_ctx.direct_msg_errors + unblocks + drained;
        st.qnx_api.sigev_pulse = g_ctx.api_sigev_pulse;
        st.qnx_api.resmgr_attach = g_ctx.api_resmgr_attach;
        st.qnx_api.resmgr_detach = g_ctx.api_resmgr_detach;

        st.pending_remaining = pending_rem;
        st.events = g_ctx.events;
        st.nevents = g_ctx.nevents;

        if (report_write_stats_file(stats_out_path, &st) != 0) {
            fprintf(stderr, "standin replay: warning: failed writing stats %s\n",
                    stats_out_path);
        }
    }

    replay_cleanup(pulse_code, ctp);
    return 0;
}

