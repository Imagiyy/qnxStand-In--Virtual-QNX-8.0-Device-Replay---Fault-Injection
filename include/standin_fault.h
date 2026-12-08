/* SPDX-License-Identifier: MIT */
/*
 * standin_fault.h - Fault specification types and constants (zero QNX headers).
 */
#ifndef STANDIN_FAULT_H
#define STANDIN_FAULT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FAULT_MAX_SCENARIO_LEN 128U
#define FAULT_MAX_RULES        64U

typedef enum fault_action {
    FAULT_ACT_NONE    = 0,
    FAULT_ACT_HANG    = 1,
    FAULT_ACT_ERRNO   = 2,
    FAULT_ACT_DELAY   = 3,
    FAULT_ACT_CORRUPT = 4,
    FAULT_ACT_VANISH  = 5
} fault_action_t;

typedef enum fault_selector {
    FAULT_SEL_OCCURRENCE = 0,
    FAULT_SEL_EVERY      = 1,
    FAULT_SEL_RANGE      = 2
} fault_selector_t;

typedef enum fault_corrupt_mode {
    FAULT_CORRUPT_FLIP      = 0,
    FAULT_CORRUPT_ZERO      = 1,
    FAULT_CORRUPT_OVERWRITE = 2,
    FAULT_CORRUPT_STALE     = 3,
    FAULT_CORRUPT_TRUNCATE  = 4
} fault_corrupt_mode_t;

typedef enum fault_client_exit_mode {
    FAULT_EXIT_EXACT   = 0,
    FAULT_EXIT_NONZERO = 1
} fault_client_exit_mode_t;

typedef struct fault_expect {
    fault_client_exit_mode_t exit_mode;
    int32_t                  exit_code;
    uint32_t                 max_mismatches;
    bool                     require_unblock;
} fault_expect_t;

/*
 * Selector semantics:
 *   occurrence/every/from+count count globally across all sessions for rules
 *   whose op (and optional dcmd) match, or per-OCB when `ocb:` is specified.
 *   After a HANG (or ERRNO) fault, the matcher session cursor does NOT advance,
 *   and a client retry counts as a new request toward occurrence/every selectors.
 *   VANISH + recover_after_ms re-attaches the mount path without rewinding
 *   session allocation; --extra-opens (reuse|enodev) applies after recovery.
 */
typedef struct fault_match {
    uint8_t          op;
    bool             has_dcmd;
    uint32_t         dcmd;
    bool             has_ocb;
    uint32_t         ocb_id;
    fault_selector_t sel_kind;
    uint32_t         sel_arg1; /* occurrence, every, or from */
    uint32_t         sel_arg2; /* count (for FAULT_SEL_RANGE) */
} fault_match_t;

typedef struct fault_rule {
    fault_match_t        match;
    fault_action_t       action;
    int32_t              err_value;
    uint32_t             delay_ms;
    fault_corrupt_mode_t corrupt_mode;
    uint32_t             corrupt_offset;
    uint8_t              corrupt_mask;
    uint32_t             corrupt_len;
    uint32_t             recover_after_ms;
    bool                 ignore_unblock;
    uint32_t             line_no;
} fault_rule_t;

typedef struct fault_cfg {
    char           scenario[FAULT_MAX_SCENARIO_LEN];
    uint64_t       seed;
    bool           has_seed;
    fault_expect_t expect;
    fault_rule_t   rules[FAULT_MAX_RULES];
    size_t         nrules;
} fault_cfg_t;

#ifdef __cplusplus
}
#endif

#endif /* STANDIN_FAULT_H */

