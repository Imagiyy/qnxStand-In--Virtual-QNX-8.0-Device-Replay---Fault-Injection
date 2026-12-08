/* SPDX-License-Identifier: MIT */
/*
 * fault_engine.h - Deterministic fault evaluation and corruption engine.
 * Portable C11 (zero QNX headers; zero wall-clock randomness).
 *
 * Semantics:
 * - On each request, every rule whose op/dcmd/ocb filter matches updates its
 *   own hit counter. At most one action fires per request: the first matching
 *   rule in file order whose selector triggers decides the action.
 * - fault_engine_apply_corrupt() mutates reply payload buffers (READ data and
 *   DEVCTL DEVDIR_FROM output payloads).
 */
#ifndef CORE_FAULT_ENGINE_H
#define CORE_FAULT_ENGINE_H

#include <stdbool.h>
#include <stdint.h>

#include "standin_fault.h"
#include "standin_trace.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fault_req {
    uint8_t  op;
    uint32_t dcmd;
    uint32_t ocb_id;
} fault_req_t;

typedef struct fault_decision {
    bool                 triggered;
    fault_action_t       action;
    uint32_t             rule_idx;
    uint32_t             rule_line;
    int32_t              err_value;
    uint32_t             delay_ms;
    uint32_t             recover_after_ms;
    fault_corrupt_mode_t corrupt_mode;
    uint32_t             corrupt_offset;
    uint8_t              corrupt_mask;
    uint32_t             corrupt_len;
    bool                 ignore_unblock;
} fault_decision_t;

typedef struct fault_engine {
    fault_cfg_t cfg;
    uint32_t    rule_hits[FAULT_MAX_RULES];
    uint64_t    rng_state;
    uint32_t    injected_total;
    uint32_t    injected_by_action[6];
    uint8_t     last_good_read[TRACE_MAX_PAYLOAD];
    uint32_t    last_good_len;
} fault_engine_t;

void fault_engine_init(fault_engine_t *eng, const fault_cfg_t *cfg);

void fault_engine_eval(fault_engine_t *eng, const fault_req_t *req,
                       fault_decision_t *dec);

void fault_engine_record_good_read(fault_engine_t *eng, const uint8_t *buf,
                                   uint32_t len);

void fault_engine_apply_corrupt(fault_engine_t *eng,
                                const fault_decision_t *dec,
                                uint8_t *buf, uint32_t *len_io, uint32_t cap);

bool fault_engine_eval_expect(const fault_cfg_t *cfg, int client_exit_code,
                              uint32_t mismatches, uint32_t unblocks);

#ifdef __cplusplus
}
#endif

#endif /* CORE_FAULT_ENGINE_H */

