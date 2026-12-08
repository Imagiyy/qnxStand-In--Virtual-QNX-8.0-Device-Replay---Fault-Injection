/* SPDX-License-Identifier: MIT */
/*
 * fault_engine.c - Deterministic fault evaluation and corruption engine.
 * Portable C11 (zero QNX headers; zero wall-clock randomness).
 */
#include "fault_engine.h"

#include <string.h>

static uint64_t splitmix64_next(uint64_t *state) {
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

void fault_engine_init(fault_engine_t *eng, const fault_cfg_t *cfg) {
    if (eng == NULL) {
        return;
    }
    memset(eng, 0, sizeof(*eng));
    if (cfg != NULL) {
        eng->cfg = *cfg;
    }
    eng->rng_state = (eng->cfg.seed != 0ULL) ? eng->cfg.seed : 1ULL;
}

static bool rule_matches_req(const fault_rule_t *r, const fault_req_t *req) {
    if (r->match.op != req->op) {
        return false;
    }
    if (r->match.has_dcmd && r->match.dcmd != req->dcmd) {
        return false;
    }
    if (r->match.has_ocb && r->match.ocb_id != req->ocb_id) {
        return false;
    }
    return true;
}

static bool selector_fires(const fault_match_t *m, uint32_t hit) {
    switch (m->sel_kind) {
    case FAULT_SEL_OCCURRENCE:
        return hit == m->sel_arg1;
    case FAULT_SEL_EVERY:
        return (m->sel_arg1 > 0U) && ((hit % m->sel_arg1) == 0U);
    case FAULT_SEL_RANGE:
        return (hit >= m->sel_arg1) && (hit < m->sel_arg1 + m->sel_arg2);
    default:
        return false;
    }
}

void fault_engine_eval(fault_engine_t *eng, const fault_req_t *req,
                       fault_decision_t *dec) {
    if (dec == NULL) {
        return;
    }
    memset(dec, 0, sizeof(*dec));
    dec->action = FAULT_ACT_NONE;

    if (eng == NULL || req == NULL) {
        return;
    }

    for (size_t i = 0U; i < eng->cfg.nrules; i++) {
        const fault_rule_t *r = &eng->cfg.rules[i];
        if (!rule_matches_req(r, req)) {
            continue;
        }
        uint32_t hit = ++eng->rule_hits[i];
        if (dec->triggered || !selector_fires(&r->match, hit)) {
            continue;
        }

        dec->triggered = true;
        dec->action = r->action;
        dec->rule_idx = (uint32_t)i;
        dec->rule_line = r->line_no;
        dec->err_value = r->err_value;
        dec->delay_ms = r->delay_ms;
        dec->recover_after_ms = r->recover_after_ms;
        dec->corrupt_mode = r->corrupt_mode;
        dec->corrupt_offset = r->corrupt_offset;
        dec->corrupt_mask = r->corrupt_mask;
        dec->corrupt_len = r->corrupt_len;
        dec->ignore_unblock = r->ignore_unblock;

        eng->injected_total++;
        if ((unsigned)r->action < 6U) {
            eng->injected_by_action[(unsigned)r->action]++;
        }
    }
}

void fault_engine_record_good_read(fault_engine_t *eng, const uint8_t *buf,
                                   uint32_t len) {
    if (eng == NULL || buf == NULL || len == 0U) {
        return;
    }
    uint32_t copy_len = (len > TRACE_MAX_PAYLOAD) ? TRACE_MAX_PAYLOAD : len;
    memcpy(eng->last_good_read, buf, copy_len);
    eng->last_good_len = copy_len;
}

void fault_engine_apply_corrupt(fault_engine_t *eng,
                                const fault_decision_t *dec,
                                uint8_t *buf, uint32_t *len_io, uint32_t cap) {
    if (eng == NULL || dec == NULL || buf == NULL || len_io == NULL ||
        !dec->triggered || dec->action != FAULT_ACT_CORRUPT) {
        return;
    }
    uint32_t len = *len_io;
    if (len > cap) {
        len = cap;
    }
    uint32_t off = dec->corrupt_offset;
    uint32_t span = (dec->corrupt_len > 0U) ? dec->corrupt_len : 1U;

    switch (dec->corrupt_mode) {
    case FAULT_CORRUPT_FLIP:
        if (off < len) {
            uint32_t end = off + span;
            if (end > len) {
                end = len;
            }
            for (uint32_t i = off; i < end; i++) {
                buf[i] ^= dec->corrupt_mask;
            }
        }
        break;

    case FAULT_CORRUPT_ZERO:
        if (off < len) {
            uint32_t end = off + span;
            if (end > len) {
                end = len;
            }
            memset(buf + off, 0, end - off);
        }
        break;

    case FAULT_CORRUPT_OVERWRITE:
        if (off < len) {
            uint32_t end = off + span;
            if (end > len) {
                end = len;
            }
            for (uint32_t i = off; i < end; i++) {
                buf[i] = (uint8_t)(splitmix64_next(&eng->rng_state) & 0xFFU);
            }
        }
        break;

    case FAULT_CORRUPT_STALE:
        if (eng->last_good_len > 0U) {
            uint32_t copy_len = (eng->last_good_len < cap)
                                    ? eng->last_good_len
                                    : cap;
            memcpy(buf, eng->last_good_read, copy_len);
            *len_io = copy_len;
        }
        break;

    case FAULT_CORRUPT_TRUNCATE:
        if (off < len) {
            *len_io = off;
        } else if (len > 0U) {
            *len_io = len / 2U;
        }
        break;

    default:
        break;
    }
}

bool fault_engine_eval_expect(const fault_cfg_t *cfg, int client_exit_code,
                              uint32_t mismatches, uint32_t unblocks) {
    if (cfg == NULL) {
        return false;
    }
    if (cfg->expect.exit_mode == FAULT_EXIT_NONZERO) {
        if (client_exit_code == 0) {
            return false;
        }
    } else if (client_exit_code != cfg->expect.exit_code) {
        return false;
    }

    if (mismatches > cfg->expect.max_mismatches) {
        return false;
    }
    if (cfg->expect.require_unblock && unblocks == 0U) {
        return false;
    }
    return true;
}

