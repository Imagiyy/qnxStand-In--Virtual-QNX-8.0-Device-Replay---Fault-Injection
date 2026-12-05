/*
 * fault_glue.c - QNX replay fault injection glue.
 * Stage b1: errno and corrupt faults (no request parking yet; delay/hang/vanish
 * are added in b2-b4). Heap-allocates fault_engine_t.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fault_engine.h"

typedef struct fault_glue {
    fault_engine_t *eng;
    bool            verbose;
} fault_glue_t;

fault_glue_t *fault_glue_create(const fault_cfg_t *cfg, bool verbose) {
    if (cfg == NULL) {
        return NULL;
    }
    fault_glue_t *fg = calloc(1U, sizeof(*fg));
    if (fg == NULL) {
        return NULL;
    }
    fg->eng = calloc(1U, sizeof(*fg->eng));
    if (fg->eng == NULL) {
        free(fg);
        return NULL;
    }
    fault_engine_init(fg->eng, cfg);
    fg->verbose = verbose;
    return fg;
}

void fault_glue_destroy(fault_glue_t *fg) {
    if (fg == NULL) {
        return;
    }
    free(fg->eng);
    free(fg);
}

static const char *action_name(fault_action_t act) {
    switch (act) {
    case FAULT_ACT_ERRNO:   return "ERRNO";
    case FAULT_ACT_CORRUPT: return "CORRUPT";
    case FAULT_ACT_DELAY:   return "DELAY";
    case FAULT_ACT_HANG:    return "HANG";
    case FAULT_ACT_VANISH:  return "VANISH";
    default:                return "NONE";
    }
}

void fault_glue_eval(fault_glue_t *fg, uint8_t op, uint32_t dcmd,
                     uint32_t ocb_id, fault_decision_t *dec) {
    if (dec == NULL) {
        return;
    }
    memset(dec, 0, sizeof(*dec));
    dec->action = FAULT_ACT_NONE;
    if (fg == NULL || fg->eng == NULL) {
        return;
    }

    fault_req_t req = {
        .op = op,
        .dcmd = dcmd,
        .ocb_id = ocb_id
    };
    fault_engine_eval(fg->eng, &req, dec);

    if (dec->triggered) {
        if (dec->action == FAULT_ACT_ERRNO ||
            dec->action == FAULT_ACT_CORRUPT ||
            dec->action == FAULT_ACT_DELAY ||
            dec->action == FAULT_ACT_HANG) {
            if (fg->verbose) {
                fprintf(stderr,
                        "standin fault: action=%s op=%u dcmd=0x%08x ocb=%u "
                        "ms=%u line=%u\n",
                        action_name(dec->action), (unsigned)op, dcmd,
                        ocb_id, dec->delay_ms, dec->rule_line);
            }
        } else {
            fprintf(stderr,
                    "standin fault: action=%s at line %u not wired yet (b4)\n",
                    action_name(dec->action), dec->rule_line);
        }
    }
}

void fault_glue_apply_corrupt(fault_glue_t *fg, const fault_decision_t *dec,
                              uint8_t *buf, uint32_t *len_io, uint32_t cap) {
    if (fg == NULL || fg->eng == NULL) {
        return;
    }
    fault_engine_apply_corrupt(fg->eng, dec, buf, len_io, cap);
}

void fault_glue_record_good_read(fault_glue_t *fg, const uint8_t *buf,
                                 uint32_t len) {
    if (fg == NULL || fg->eng == NULL) {
        return;
    }
    fault_engine_record_good_read(fg->eng, buf, len);
}

uint32_t fault_glue_injected_total(const fault_glue_t *fg) {
    return (fg != NULL && fg->eng != NULL) ? fg->eng->injected_total : 0U;
}

