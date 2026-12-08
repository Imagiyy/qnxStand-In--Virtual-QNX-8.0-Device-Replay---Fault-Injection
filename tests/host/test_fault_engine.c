/* SPDX-License-Identifier: MIT */
/*
 * test_fault_engine.c - Host unit tests for core/fault_engine.c (ASan + UBSan).
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fault_cfg.h"
#include "fault_engine.h"
#include "matcher.h"

static void test_selectors_and_filters(void) {
    const char *yaml =
        "scenario: selectors\n"
        "seed: 7\n"
        "rules:\n"
        "  - match: { op: DEVCTL, dcmd: 0x40047302, ocb: 2, occurrence: 2 }\n"
        "    action: errno\n"
        "    value: EIO\n"
        "  - match: { op: READ, from: 2, count: 2 }\n"
        "    action: delay\n"
        "    ms: 50\n"
        "  - match: { op: WRITE, every: 3 }\n"
        "    action: hang\n";

    fault_cfg_t cfg;
    char err[256];
    assert(fault_cfg_parse_str(yaml, &cfg, err, sizeof(err)) == 0);

    fault_engine_t eng;
    fault_engine_init(&eng, &cfg);

    fault_decision_t dec;
    /* DEVCTL filtering by dcmd & ocb */
    fault_req_t d_wrong_ocb = {.op = TRACE_OP_DEVCTL, .dcmd = 0x40047302U, .ocb_id = 1U};
    fault_engine_eval(&eng, &d_wrong_ocb, &dec);
    assert(!dec.triggered);

    fault_req_t d_ok = {.op = TRACE_OP_DEVCTL, .dcmd = 0x40047302U, .ocb_id = 2U};
    fault_engine_eval(&eng, &d_ok, &dec);
    assert(!dec.triggered);
    fault_engine_eval(&eng, &d_ok, &dec);
    assert(dec.triggered && dec.action == FAULT_ACT_ERRNO && dec.err_value == EIO);

    /* READ from: 2, count: 2 -> fires on hits 2 and 3 only */
    fault_req_t rd = {.op = TRACE_OP_READ, .ocb_id = 1U};
    fault_engine_eval(&eng, &rd, &dec);
    assert(!dec.triggered);
    fault_engine_eval(&eng, &rd, &dec);
    assert(dec.triggered && dec.action == FAULT_ACT_DELAY && dec.delay_ms == 50U);
    fault_engine_eval(&eng, &rd, &dec);
    assert(dec.triggered && dec.action == FAULT_ACT_DELAY && dec.delay_ms == 50U);
    fault_engine_eval(&eng, &rd, &dec);
    assert(!dec.triggered);

    /* WRITE every: 3 -> hits 3 and 6 */
    fault_req_t wr = {.op = TRACE_OP_WRITE, .ocb_id = 1U};
    for (int i = 1; i <= 6; i++) {
        fault_engine_eval(&eng, &wr, &dec);
        if (i % 3 == 0) {
            assert(dec.triggered && dec.action == FAULT_ACT_HANG);
        } else {
            assert(!dec.triggered);
        }
    }
    assert(eng.injected_total == 5U);
}

static void test_corrupt_modes_and_determinism(void) {
    fault_cfg_t cfg;
    fault_cfg_init(&cfg);
    cfg.seed = 42ULL;

    fault_engine_t e1, e2, e3;
    fault_engine_init(&e1, &cfg);
    fault_engine_init(&e2, &cfg);
    cfg.seed = 99ULL;
    fault_engine_init(&e3, &cfg);

    /* FLIP */
    uint8_t buf[8] = {0x10, 0x20, 0x30, 0x40, 0x55, 0x60, 0x70, 0x80};
    uint32_t len = 8U;
    fault_decision_t d_flip = {
        .triggered = true, .action = FAULT_ACT_CORRUPT,
        .corrupt_mode = FAULT_CORRUPT_FLIP,
        .corrupt_offset = 4U, .corrupt_mask = 0xFFU, .corrupt_len = 1U
    };
    fault_engine_apply_corrupt(&e1, &d_flip, buf, &len, sizeof(buf));
    assert(buf[4] == (0x55U ^ 0xFFU) && len == 8U);

    /* ZERO */
    fault_decision_t d_zero = {
        .triggered = true, .action = FAULT_ACT_CORRUPT,
        .corrupt_mode = FAULT_CORRUPT_ZERO,
        .corrupt_offset = 2U, .corrupt_len = 3U
    };
    fault_engine_apply_corrupt(&e1, &d_zero, buf, &len, sizeof(buf));
    assert(buf[2] == 0U && buf[3] == 0U && buf[4] == 0U && buf[5] == 0x60U);

    /* OVERWRITE determinism across equal seeds vs distinct across different seed */
    uint8_t o1[8] = {0}, o2[8] = {0}, o3[8] = {0};
    uint32_t l1 = 8U, l2 = 8U, l3 = 8U;
    fault_decision_t d_ov = {
        .triggered = true, .action = FAULT_ACT_CORRUPT,
        .corrupt_mode = FAULT_CORRUPT_OVERWRITE,
        .corrupt_offset = 0U, .corrupt_len = 8U
    };
    fault_engine_apply_corrupt(&e1, &d_ov, o1, &l1, sizeof(o1));
    fault_engine_apply_corrupt(&e2, &d_ov, o2, &l2, sizeof(o2));
    fault_engine_apply_corrupt(&e3, &d_ov, o3, &l3, sizeof(o3));
    assert(memcmp(o1, o2, 8U) == 0);
    assert(memcmp(o1, o3, 8U) != 0);

    /* STALE with no prior good read leaves buffer and length untouched */
    uint8_t no_prior[4] = {0x11, 0x22, 0x33, 0x44};
    uint32_t np_len = 4U;
    fault_decision_t d_stale = {
        .triggered = true, .action = FAULT_ACT_CORRUPT,
        .corrupt_mode = FAULT_CORRUPT_STALE
    };
    fault_engine_apply_corrupt(&e1, &d_stale, no_prior, &np_len, sizeof(no_prior));
    assert(np_len == 4U && no_prior[0] == 0x11 && no_prior[3] == 0x44);

    /* STALE with prior good read */
    uint8_t prev[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    fault_engine_record_good_read(&e1, prev, 4U);
    uint8_t cur[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint32_t cur_len = 8U;
    fault_engine_apply_corrupt(&e1, &d_stale, cur, &cur_len, sizeof(cur));
    assert(cur_len == 4U && memcmp(cur, prev, 4U) == 0);

    /* TRUNCATE */
    uint32_t t_len = 8U;
    fault_decision_t d_trunc = {
        .triggered = true, .action = FAULT_ACT_CORRUPT,
        .corrupt_mode = FAULT_CORRUPT_TRUNCATE,
        .corrupt_offset = 3U
    };
    fault_engine_apply_corrupt(&e1, &d_trunc, cur, &t_len, sizeof(cur));
    assert(t_len == 3U);
}

static void test_expect_eval(void) {
    fault_cfg_t cfg;
    fault_cfg_init(&cfg);
    cfg.expect.exit_mode = FAULT_EXIT_EXACT;
    cfg.expect.exit_code = 0;
    cfg.expect.max_mismatches = 0U;
    cfg.expect.require_unblock = true;

    assert(fault_engine_eval_expect(&cfg, 0, 0U, 1U));
    assert(!fault_engine_eval_expect(&cfg, 0, 0U, 0U)); /* missing unblock */
    assert(!fault_engine_eval_expect(&cfg, 1, 0U, 1U)); /* wrong exit */
    assert(!fault_engine_eval_expect(&cfg, 0, 1U, 1U)); /* too many mismatches */

    cfg.expect.exit_mode = FAULT_EXIT_NONZERO;
    cfg.expect.require_unblock = false;
    assert(fault_engine_eval_expect(&cfg, 2, 0U, 0U));
    assert(!fault_engine_eval_expect(&cfg, 0, 0U, 0U));
}

static void test_independent_counters_after_earlier_fire(void) {
    const char *yaml =
        "scenario: independent_counters\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 3 }\n"
        "    action: hang\n"
        "  - match: { op: READ, occurrence: 5 }\n"
        "    action: errno\n"
        "    value: EIO\n";
    fault_cfg_t cfg;
    char err[256];
    assert(fault_cfg_parse_str(yaml, &cfg, err, sizeof(err)) == 0);

    fault_engine_t eng;
    fault_engine_init(&eng, &cfg);

    fault_req_t rd = {.op = TRACE_OP_READ, .ocb_id = 1U};
    fault_decision_t dec;
    for (int i = 1; i <= 5; i++) {
        fault_engine_eval(&eng, &rd, &dec);
        if (i == 3) {
            assert(dec.triggered && dec.action == FAULT_ACT_HANG);
        } else if (i == 5) {
            assert(dec.triggered && dec.action == FAULT_ACT_ERRNO &&
                   dec.err_value == EIO);
        } else {
            assert(!dec.triggered);
        }
    }
}

static void test_errno_preserves_matcher_cursor(void) {
    const char *yaml =
        "scenario: errno_cursor\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 1 }\n"
        "    action: errno\n"
        "    value: EIO\n";
    fault_cfg_t cfg;
    char err[256];
    assert(fault_cfg_parse_str(yaml, &cfg, err, sizeof(err)) == 0);

    matcher_cfg_t mcfg = matcher_default_cfg();
    matcher_t *m = NULL;
    assert(matcher_load(&m, "tests/data/sensor_session.bin", &mcfg) == TRACE_OK);
    matcher_session_t *sess = NULL;
    matcher_decision_t mdec;
    assert(matcher_bind_open(m, 0U, &sess, &mdec) == 0);

    fault_engine_t eng;
    fault_engine_init(&eng, &cfg);

    /* Request 1: errno fault fires BEFORE matcher_match_read -> cursor stays at 0 */
    fault_req_t req = {.op = TRACE_OP_READ, .ocb_id = matcher_session_id(sess)};
    fault_decision_t fdec;
    fault_engine_eval(&eng, &req, &fdec);
    assert(fdec.triggered && fdec.action == FAULT_ACT_ERRNO && fdec.err_value == EIO);

    /* Next read: no fault triggers, so matcher returns sample 0 (64 bytes) */
    fault_engine_eval(&eng, &req, &fdec);
    assert(!fdec.triggered);
    matcher_match_read(sess, 64U, &mdec);
    assert(mdec.matched && mdec.nbytes == 64U && mdec.rec_seq == 9U);

    matcher_session_free(sess);
    matcher_free(m);
}

int main(void) {
    test_selectors_and_filters();
    test_corrupt_modes_and_determinism();
    test_expect_eval();
    test_independent_counters_after_earlier_fire();
    test_errno_preserves_matcher_cursor();
    printf("test_fault_engine: all tests passed\n");
    return 0;
}

