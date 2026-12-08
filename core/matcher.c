/* SPDX-License-Identifier: MIT */
/*
 * matcher.c - Portable C11 stateful replay matcher (zero QNX headers).
 */
#include "matcher.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct matcher_script {
    uint32_t        ocb_id;
    trace_record_t *reads;
    size_t          nreads;
    trace_record_t *writes;
    size_t          nwrites;
    trace_record_t *devctls;
    size_t          ndevctls;
} matcher_script_t;

struct matcher {
    matcher_cfg_t     cfg;
    matcher_script_t *sessions;
    size_t            nsessions;
    size_t            next_session;
    size_t            mismatches;
};

struct matcher_session {
    matcher_t              *matcher;
    const matcher_script_t *script;
    uint32_t                session_id;
    size_t                  read_cursor;
    size_t                  write_cursor;
    size_t                  devctl_cursor;
    uint8_t                *write_consumed;
    uint8_t                *devctl_consumed;
    size_t                  mismatches;
};

typedef struct temp_group {
    uint32_t        ocb_id;
    trace_record_t *reads;
    size_t          nreads;
    size_t          cap_reads;
    trace_record_t *writes;
    size_t          nwrites;
    size_t          cap_writes;
    trace_record_t *devctls;
    size_t          nwrites_unused;
    size_t          ndevctls;
    size_t          cap_devctls;
} temp_group_t;

static int append_rec(trace_record_t **arr, size_t *len, size_t *cap,
                      const trace_record_t *rec) {
    if (*len == *cap) {
        size_t ncap = (*cap == 0U) ? 8U : (*cap * 2U);
        trace_record_t *tmp = realloc(*arr, ncap * sizeof(**arr));
        if (tmp == NULL) {
            return -1;
        }
        *arr = tmp;
        *cap = ncap;
    }
    (*arr)[(*len)++] = *rec;
    return 0;
}

static void free_rec_array(trace_record_t *arr, size_t n) {
    if (arr == NULL) {
        return;
    }
    for (size_t i = 0U; i < n; i++) {
        trace_record_free(&arr[i]);
    }
    free(arr);
}

static void free_temp_groups(temp_group_t *groups, size_t ngroups) {
    if (groups == NULL) {
        return;
    }
    for (size_t i = 0U; i < ngroups; i++) {
        free_rec_array(groups[i].reads, groups[i].nreads);
        free_rec_array(groups[i].writes, groups[i].nwrites);
        free_rec_array(groups[i].devctls, groups[i].ndevctls);
    }
    free(groups);
}

static int find_or_add_group(temp_group_t **groups, size_t *ngroups,
                             size_t *cap_groups, uint32_t ocb_id,
                             size_t *out_idx) {
    for (size_t i = 0U; i < *ngroups; i++) {
        if ((*groups)[i].ocb_id == ocb_id) {
            *out_idx = i;
            return 0;
        }
    }
    if (*ngroups == *cap_groups) {
        size_t ncap = (*cap_groups == 0U) ? 4U : (*cap_groups * 2U);
        temp_group_t *tmp = realloc(*groups, ncap * sizeof(**groups));
        if (tmp == NULL) {
            return -1;
        }
        *groups = tmp;
        *cap_groups = ncap;
    }
    size_t idx = (*ngroups)++;
    memset(&(*groups)[idx], 0, sizeof((*groups)[idx]));
    (*groups)[idx].ocb_id = ocb_id;
    *out_idx = idx;
    return 0;
}

matcher_cfg_t matcher_default_cfg(void) {
    matcher_cfg_t cfg = {
        .eof_policy = MATCH_EOF_WRAP,
        .match_mode = MATCH_MODE_RELAXED,
        .extra_opens = MATCH_EXTRA_REUSE,
        .on_mismatch = MATCH_MISMATCH_DEFAULT
    };
    return cfg;
}

trace_status_t matcher_load(matcher_t **out, const char *trace_path,
                            const matcher_cfg_t *cfg) {
    if (out == NULL || trace_path == NULL) {
        return TRACE_ERR_ARG;
    }
    *out = NULL;

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    trace_status_t st = trace_reader_open(&r, trace_path, &hdr);
    if (st != TRACE_OK) {
        return st;
    }

    temp_group_t *groups = NULL;
    size_t ngroups = 0U;
    size_t cap_groups = 0U;

    for (;;) {
        trace_record_t rec;
        st = trace_reader_next(r, &rec);
        if (st == TRACE_EOF || st == TRACE_ERR_TRUNCATED) {
            break;
        }
        if (st != TRACE_OK) {
            free_temp_groups(groups, ngroups);
            trace_reader_close(r);
            return st;
        }

        if (rec.op == TRACE_OP_OPEN || rec.op == TRACE_OP_CLOSE) {
            trace_record_free(&rec);
            continue;
        }

        size_t gidx = 0U;
        if (find_or_add_group(&groups, &ngroups, &cap_groups,
                              rec.ocb_id, &gidx) != 0) {
            trace_record_free(&rec);
            free_temp_groups(groups, ngroups);
            trace_reader_close(r);
            return TRACE_ERR_NOMEM;
        }

        temp_group_t *g = &groups[gidx];
        int rc = 0;
        if (rec.op == TRACE_OP_READ) {
            rc = append_rec(&g->reads, &g->nreads, &g->cap_reads, &rec);
        } else if (rec.op == TRACE_OP_WRITE) {
            rc = append_rec(&g->writes, &g->nwrites, &g->cap_writes, &rec);
        } else if (rec.op == TRACE_OP_DEVCTL) {
            rc = append_rec(&g->devctls, &g->ndevctls, &g->cap_devctls, &rec);
        } else {
            trace_record_free(&rec);
        }
        if (rc != 0) {
            trace_record_free(&rec);
            free_temp_groups(groups, ngroups);
            trace_reader_close(r);
            return TRACE_ERR_NOMEM;
        }
    }
    trace_reader_close(r);

    matcher_t *m = calloc(1U, sizeof(*m));
    if (m == NULL) {
        free_temp_groups(groups, ngroups);
        return TRACE_ERR_NOMEM;
    }
    m->cfg = (cfg != NULL) ? *cfg : matcher_default_cfg();

    size_t non_empty = 0U;
    for (size_t i = 0U; i < ngroups; i++) {
        if (groups[i].nreads + groups[i].nwrites + groups[i].ndevctls > 0U) {
            non_empty++;
        }
    }

    if (non_empty > 0U) {
        m->sessions = calloc(non_empty, sizeof(*m->sessions));
        if (m->sessions == NULL) {
            free_temp_groups(groups, ngroups);
            free(m);
            return TRACE_ERR_NOMEM;
        }
        size_t s = 0U;
        for (size_t i = 0U; i < ngroups; i++) {
            size_t ops = groups[i].nreads + groups[i].nwrites +
                         groups[i].ndevctls;
            if (ops == 0U) {
                continue;
            }
            m->sessions[s].ocb_id = groups[i].ocb_id;
            m->sessions[s].reads = groups[i].reads;
            m->sessions[s].nreads = groups[i].nreads;
            m->sessions[s].writes = groups[i].writes;
            m->sessions[s].nwrites = groups[i].nwrites;
            m->sessions[s].devctls = groups[i].devctls;
            m->sessions[s].ndevctls = groups[i].ndevctls;
            groups[i].reads = NULL;
            groups[i].writes = NULL;
            groups[i].devctls = NULL;
            groups[i].nreads = 0U;
            groups[i].nwrites = 0U;
            groups[i].ndevctls = 0U;
            s++;
        }
        m->nsessions = non_empty;
    }

    free_temp_groups(groups, ngroups);
    *out = m;
    return TRACE_OK;
}

void matcher_free(matcher_t *m) {
    if (m == NULL) {
        return;
    }
    for (size_t i = 0U; i < m->nsessions; i++) {
        free_rec_array(m->sessions[i].reads, m->sessions[i].nreads);
        free_rec_array(m->sessions[i].writes, m->sessions[i].nwrites);
        free_rec_array(m->sessions[i].devctls, m->sessions[i].ndevctls);
    }
    free(m->sessions);
    free(m);
}

size_t matcher_session_count(const matcher_t *m) {
    return (m != NULL) ? m->nsessions : 0U;
}

size_t matcher_total_mismatches(const matcher_t *m) {
    return (m != NULL) ? m->mismatches : 0U;
}

uint32_t matcher_session_id(const matcher_session_t *sess) {
    return (sess != NULL) ? sess->session_id : 0U;
}

uint32_t matcher_peek_next_session_id(const matcher_t *m) {
    if (m == NULL || m->nsessions == 0U) {
        return 0U;
    }
    size_t idx = (m->next_session < m->nsessions) ? m->next_session
                                                  : (m->nsessions - 1U);
    return m->sessions[idx].ocb_id;
}

static void init_decision(matcher_decision_t *dec) {
    memset(dec, 0, sizeof(*dec));
    dec->matched = false;
    dec->ret = -1;
    dec->err = EINVAL;
    dec->mismatch = MATCH_MISMATCH_NONE;
}

static void record_mismatch(matcher_session_t *sess, const char *op,
                            uint32_t dcmd, uint32_t seq,
                            matcher_mismatch_kind_t kind, int32_t err,
                            matcher_decision_t *dec) {
    sess->mismatches++;
    if (sess->matcher != NULL) {
        sess->matcher->mismatches++;
    }
    dec->matched = false;
    dec->ret = -1;
    dec->err = err;
    dec->out = NULL;
    dec->nbytes = 0U;
    dec->rec_seq = seq;
    dec->mismatch = kind;
    fprintf(stderr,
            "standin replay: mismatch op=%s dcmd=0x%08x session=%u seq=%u err=%d\n",
            op, dcmd, sess->session_id, seq, err);
}

static int32_t mismatch_errno(const matcher_t *m, bool known_dcmd) {
    if (m->cfg.on_mismatch == MATCH_MISMATCH_ENOSYS) {
        return ENOSYS;
    }
    if (m->cfg.on_mismatch == MATCH_MISMATCH_EINVAL) {
        return EINVAL;
    }
    return known_dcmd ? EINVAL : ENOSYS;
}

int matcher_bind_open(matcher_t *m, uint32_t oflag,
                      matcher_session_t **out_sess,
                      matcher_decision_t *dec) {
    (void)oflag;
    if (m == NULL || out_sess == NULL || dec == NULL) {
        return EINVAL;
    }
    *out_sess = NULL;
    init_decision(dec);

    const matcher_script_t *script = NULL;
    uint32_t sid = 0U;

    if (m->nsessions == 0U) {
        if (m->cfg.extra_opens == MATCH_EXTRA_ENODEV) {
            m->mismatches++;
            dec->err = ENODEV;
            dec->mismatch = MATCH_MISMATCH_EXTRA_OPEN;
            fprintf(stderr,
                    "standin replay: mismatch op=OPEN dcmd=0x00000000 "
                    "session=0 seq=0 err=%d\n", ENODEV);
            return ENODEV;
        }
    } else if (m->next_session < m->nsessions) {
        script = &m->sessions[m->next_session];
        sid = script->ocb_id;
        m->next_session++;
    } else {
        if (m->cfg.extra_opens == MATCH_EXTRA_ENODEV) {
            m->mismatches++;
            dec->err = ENODEV;
            dec->mismatch = MATCH_MISMATCH_EXTRA_OPEN;
            fprintf(stderr,
                    "standin replay: mismatch op=OPEN dcmd=0x00000000 "
                    "session=extra seq=0 err=%d\n", ENODEV);
            return ENODEV;
        }
        script = &m->sessions[m->nsessions - 1U];
        sid = script->ocb_id;
    }

    matcher_session_t *sess = calloc(1U, sizeof(*sess));
    if (sess == NULL) {
        dec->err = ENOMEM;
        return ENOMEM;
    }
    sess->matcher = m;
    sess->script = script;
    sess->session_id = sid;

    if (script != NULL && script->nwrites > 0U) {
        sess->write_consumed = calloc(script->nwrites, 1U);
        if (sess->write_consumed == NULL) {
            free(sess);
            dec->err = ENOMEM;
            return ENOMEM;
        }
    }
    if (script != NULL && script->ndevctls > 0U) {
        sess->devctl_consumed = calloc(script->ndevctls, 1U);
        if (sess->devctl_consumed == NULL) {
            free(sess->write_consumed);
            free(sess);
            dec->err = ENOMEM;
            return ENOMEM;
        }
    }

    dec->matched = true;
    dec->ret = 0;
    dec->err = 0;
    *out_sess = sess;
    return 0;
}

void matcher_session_free(matcher_session_t *sess) {
    if (sess == NULL) {
        return;
    }
    free(sess->write_consumed);
    free(sess->devctl_consumed);
    free(sess);
}

void matcher_match_read(matcher_session_t *sess, uint32_t req_nbytes,
                        matcher_decision_t *dec) {
    if (sess == NULL || sess->matcher == NULL || dec == NULL) {
        return;
    }
    init_decision(dec);
    const matcher_script_t *sc = sess->script;
    const matcher_cfg_t *cfg = &sess->matcher->cfg;

    if (sc == NULL || sc->nreads == 0U) {
        if (cfg->eof_policy == MATCH_EOF_ERROR) {
            record_mismatch(sess, "READ", req_nbytes, 0U,
                            MATCH_MISMATCH_READ_EOF, ENODATA, dec);
            return;
        }
        dec->matched = true;
        dec->ret = 0;
        dec->err = 0;
        return;
    }

    if (sess->read_cursor >= sc->nreads) {
        if (cfg->eof_policy == MATCH_EOF_WRAP) {
            sess->read_cursor = 0U;
        } else if (cfg->eof_policy == MATCH_EOF_ZERO) {
            dec->matched = true;
            dec->ret = 0;
            dec->err = 0;
            return;
        } else {
            record_mismatch(sess, "READ", req_nbytes, 0U,
                            MATCH_MISMATCH_READ_EOF, ENODATA, dec);
            return;
        }
    }

    const trace_record_t *rec = &sc->reads[sess->read_cursor++];
    dec->matched = true;
    dec->rec_seq = rec->seq;
    dec->t_delta_ns = rec->t_delta_ns;

    if (rec->err != 0) {
        dec->ret = rec->ret;
        dec->err = rec->err;
        return;
    }

    uint32_t give = (req_nbytes < rec->out_len) ? req_nbytes : rec->out_len;
    dec->ret = (int32_t)give;
    dec->err = 0;
    dec->out = (give > 0U) ? rec->out : NULL;
    dec->nbytes = give;
}

void matcher_match_write(matcher_session_t *sess, const uint8_t *in,
                         uint32_t in_len, matcher_decision_t *dec) {
    (void)in;
    if (sess == NULL || sess->matcher == NULL || dec == NULL) {
        return;
    }
    init_decision(dec);
    const matcher_script_t *sc = sess->script;
    const matcher_t *m = sess->matcher;

    if (sc == NULL || sc->nwrites == 0U) {
        record_mismatch(sess, "WRITE", in_len, 0U, MATCH_MISMATCH_WRITE,
                        mismatch_errno(m, false), dec);
        return;
    }

    const trace_record_t *found = NULL;
    if (m->cfg.match_mode == MATCH_MODE_STRICT) {
        if (sess->write_cursor < sc->nwrites &&
            sc->writes[sess->write_cursor].in_len == in_len) {
            found = &sc->writes[sess->write_cursor++];
        }
    } else {
        for (size_t i = 0U; i < sc->nwrites; i++) {
            if (!sess->write_consumed[i] && sc->writes[i].in_len == in_len) {
                sess->write_consumed[i] = 1U;
                found = &sc->writes[i];
                break;
            }
        }
        if (found == NULL) {
            for (size_t i = sc->nwrites; i > 0U; i--) {
                if (sc->writes[i - 1U].in_len == in_len) {
                    found = &sc->writes[i - 1U];
                    break;
                }
            }
        }
    }

    if (found == NULL) {
        dec->expected_arg = (m->cfg.match_mode == MATCH_MODE_STRICT &&
                             sess->write_cursor < sc->nwrites)
                                ? sc->writes[sess->write_cursor].in_len
                                : sc->writes[0].in_len;
        record_mismatch(sess, "WRITE", in_len, 0U, MATCH_MISMATCH_WRITE,
                        mismatch_errno(m, false), dec);
        return;
    }

    dec->matched = true;
    dec->ret = found->ret;
    dec->err = found->err;
    dec->rec_seq = found->seq;
    dec->t_delta_ns = found->t_delta_ns;
}

static bool devctl_payload_matches(const trace_record_t *rec, uint32_t dcmd,
                                   const uint8_t *in, uint32_t in_len) {
    if (rec->flags_or_dcmd != dcmd || rec->in_len != in_len) {
        return false;
    }
    if (in_len == 0U) {
        return true;
    }
    if (in == NULL || rec->in == NULL) {
        return false;
    }
    return memcmp(rec->in, in, in_len) == 0;
}

static bool session_knows_dcmd(const matcher_script_t *sc, uint32_t dcmd) {
    if (sc == NULL) {
        return false;
    }
    for (size_t i = 0U; i < sc->ndevctls; i++) {
        if (sc->devctls[i].flags_or_dcmd == dcmd) {
            return true;
        }
    }
    return false;
}

void matcher_match_devctl(matcher_session_t *sess, uint32_t dcmd,
                          const uint8_t *in, uint32_t in_len,
                          matcher_decision_t *dec) {
    if (sess == NULL || sess->matcher == NULL || dec == NULL) {
        return;
    }
    init_decision(dec);
    const matcher_script_t *sc = sess->script;
    const matcher_t *m = sess->matcher;

    if (sc == NULL || sc->ndevctls == 0U) {
        record_mismatch(sess, "DEVCTL", dcmd, 0U,
                        MATCH_MISMATCH_UNKNOWN_DCMD,
                        mismatch_errno(m, false), dec);
        return;
    }

    const trace_record_t *found = NULL;
    if (m->cfg.match_mode == MATCH_MODE_STRICT) {
        if (sess->devctl_cursor < sc->ndevctls &&
            devctl_payload_matches(&sc->devctls[sess->devctl_cursor],
                                   dcmd, in, in_len)) {
            found = &sc->devctls[sess->devctl_cursor++];
        }
    } else {
        for (size_t i = 0U; i < sc->ndevctls; i++) {
            if (!sess->devctl_consumed[i] &&
                devctl_payload_matches(&sc->devctls[i], dcmd, in, in_len)) {
                sess->devctl_consumed[i] = 1U;
                found = &sc->devctls[i];
                break;
            }
        }
        if (found == NULL) {
            for (size_t i = sc->ndevctls; i > 0U; i--) {
                if (devctl_payload_matches(&sc->devctls[i - 1U],
                                           dcmd, in, in_len)) {
                    found = &sc->devctls[i - 1U];
                    break;
                }
            }
        }
    }

    if (found == NULL) {
        bool known = session_knows_dcmd(sc, dcmd);
        matcher_mismatch_kind_t kind = MATCH_MISMATCH_UNKNOWN_DCMD;
        uint32_t expected_seq = 0U;
        if (known) {
            if (m->cfg.match_mode == MATCH_MODE_STRICT &&
                sess->devctl_cursor < sc->ndevctls) {
                expected_seq = sc->devctls[sess->devctl_cursor].seq;
                dec->expected_arg =
                    sc->devctls[sess->devctl_cursor].flags_or_dcmd;
                kind = (sc->devctls[sess->devctl_cursor].flags_or_dcmd == dcmd)
                           ? MATCH_MISMATCH_DEVCTL_PAYLOAD
                           : MATCH_MISMATCH_DEVCTL_ORDER;
            } else {
                kind = MATCH_MISMATCH_DEVCTL_PAYLOAD;
                dec->expected_arg = dcmd;
            }
        } else if (m->cfg.match_mode == MATCH_MODE_STRICT &&
                   sess->devctl_cursor < sc->ndevctls) {
            expected_seq = sc->devctls[sess->devctl_cursor].seq;
            dec->expected_arg = sc->devctls[sess->devctl_cursor].flags_or_dcmd;
        }
        record_mismatch(sess, "DEVCTL", dcmd, expected_seq, kind,
                        mismatch_errno(m, known), dec);
        return;
    }

    dec->matched = true;
    dec->ret = found->ret;
    dec->err = found->err;
    dec->out = (found->out_len > 0U) ? found->out : NULL;
    dec->nbytes = found->out_len;
    dec->rec_seq = found->seq;
    dec->t_delta_ns = found->t_delta_ns;
}

const char *matcher_mismatch_kind_str(matcher_mismatch_kind_t kind) {
    switch (kind) {
    case MATCH_MISMATCH_EXTRA_OPEN:     return "extra_open";
    case MATCH_MISMATCH_READ_EOF:       return "read_eof";
    case MATCH_MISMATCH_UNKNOWN_DCMD:   return "unknown_dcmd";
    case MATCH_MISMATCH_DEVCTL_PAYLOAD: return "devctl_payload";
    case MATCH_MISMATCH_DEVCTL_ORDER:   return "devctl_order";
    case MATCH_MISMATCH_WRITE:          return "write";
    default:                            return "mismatch";
    }
}

void matcher_format_mismatch_detail(const matcher_decision_t *dec,
                                    uint32_t req_arg,
                                    char *buf, size_t cap) {
    if (buf == NULL || cap == 0U) {
        return;
    }
    if (dec == NULL) {
        snprintf(buf, cap, "mismatch");
        return;
    }
    const char *kind = matcher_mismatch_kind_str(dec->mismatch);
    if (dec->mismatch == MATCH_MISMATCH_UNKNOWN_DCMD ||
        dec->mismatch == MATCH_MISMATCH_DEVCTL_ORDER) {
        if (dec->expected_arg != 0U) {
            snprintf(buf, cap, "%s got=0x%08x exp=0x%08x",
                     kind, req_arg, dec->expected_arg);
        } else {
            snprintf(buf, cap, "%s got=0x%08x", kind, req_arg);
        }
    } else if (dec->mismatch == MATCH_MISMATCH_WRITE &&
               dec->expected_arg != 0U) {
        snprintf(buf, cap, "%s got=%u exp=%u",
                 kind, req_arg, dec->expected_arg);
    } else if (dec->mismatch == MATCH_MISMATCH_DEVCTL_PAYLOAD) {
        snprintf(buf, cap, "%s dcmd=0x%08x", kind, req_arg);
    } else {
        snprintf(buf, cap, "%s", kind);
    }
}
