/* SPDX-License-Identifier: MIT */
/*
 * test_matcher.c - Host unit tests for core/matcher.c (ASan + UBSan).
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "matcher.h"

static void build_synthetic_trace(const char *path) {
    trace_writer_t *w = NULL;
    assert(trace_writer_open(&w, path, 1000ULL) == TRACE_OK);

    /* ocb=1: empty probe session (OPEN + CLOSE only) -> must be skipped */
    trace_record_t r_probe_open = {
        .op = TRACE_OP_OPEN, .seq = 1U, .ocb_id = 1U, .flags_or_dcmd = 0x2080U
    };
    trace_record_t r_probe_close = {
        .op = TRACE_OP_CLOSE, .seq = 2U, .ocb_id = 1U
    };
    assert(trace_writer_append(w, &r_probe_open) == TRACE_OK);
    assert(trace_writer_append(w, &r_probe_close) == TRACE_OK);

    /* ocb=2: session 0 */
    uint8_t d1_in[4] = {1, 2, 3, 4};
    uint8_t d2_out[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    uint8_t w1_in[4] = {9, 8, 7, 6};
    uint8_t rd1[6] = {10, 20, 30, 40, 50, 60};
    uint8_t rd2[4] = {70, 80, 90, 100};

    trace_record_t s0[] = {
        {.op = TRACE_OP_OPEN,   .seq = 3U, .ocb_id = 2U, .flags_or_dcmd = 2U},
        {.op = TRACE_OP_DEVCTL, .seq = 4U, .ocb_id = 2U,
         .flags_or_dcmd = 0x80040501U, .ret = 77, .err = 0,
         .in_len = 4U, .in = d1_in},
        {.op = TRACE_OP_DEVCTL, .seq = 5U, .ocb_id = 2U,
         .flags_or_dcmd = 0x40040502U, .ret = 99, .err = 0,
         .out_len = 4U, .out = d2_out},
        {.op = TRACE_OP_WRITE,  .seq = 6U, .ocb_id = 2U,
         .ret = 4, .err = 0, .in_len = 4U, .in = w1_in},
        {.op = TRACE_OP_READ,   .seq = 7U, .ocb_id = 2U,
         .flags_or_dcmd = 6U, .ret = 6, .out_len = 6U, .out = rd1},
        {.op = TRACE_OP_READ,   .seq = 8U, .ocb_id = 2U,
         .flags_or_dcmd = 4U, .ret = 4, .out_len = 4U, .out = rd2},
        {.op = TRACE_OP_CLOSE,  .seq = 9U, .ocb_id = 2U}
    };
    for (size_t i = 0U; i < sizeof(s0) / sizeof(s0[0]); i++) {
        assert(trace_writer_append(w, &s0[i]) == TRACE_OK);
    }

    /* ocb=3: session 1 */
    uint8_t rd3[2] = {0x55, 0x66};
    trace_record_t s1[] = {
        {.op = TRACE_OP_OPEN,  .seq = 10U, .ocb_id = 3U, .flags_or_dcmd = 0U},
        {.op = TRACE_OP_READ,  .seq = 11U, .ocb_id = 3U,
         .flags_or_dcmd = 2U, .ret = 2, .out_len = 2U, .out = rd3},
        {.op = TRACE_OP_CLOSE, .seq = 12U, .ocb_id = 3U}
    };
    for (size_t i = 0U; i < sizeof(s1) / sizeof(s1[0]); i++) {
        assert(trace_writer_append(w, &s1[i]) == TRACE_OK);
    }

    assert(trace_writer_close(w) == TRACE_OK);
}

static void test_synthetic_relaxed_and_eof(void) {
    const char *path = "build/host/test_matcher.bin";
    build_synthetic_trace(path);

    matcher_cfg_t cfg = matcher_default_cfg();
    matcher_t *m = NULL;
    assert(matcher_load(&m, path, &cfg) == TRACE_OK);
    assert(matcher_session_count(m) == 2U); /* ocb=1 skipped */

    matcher_session_t *s0 = NULL;
    matcher_decision_t dec;
    assert(matcher_bind_open(m, 0U, &s0, &dec) == 0);
    assert(dec.matched && dec.err == 0);

    /* Out-of-order devctl in relaxed mode succeeds & returns recorded ret/info */
    matcher_match_devctl(s0, 0x40040502U, NULL, 0U, &dec);
    assert(dec.matched && dec.ret == 99 && dec.err == 0 && dec.nbytes == 4U);
    assert(dec.out[0] == 0xAA && dec.out[3] == 0xDD);

    /* Reusing consumed devctl in relaxed mode succeeds */
    matcher_match_devctl(s0, 0x40040502U, NULL, 0U, &dec);
    assert(dec.matched && dec.ret == 99);

    /* Unknown dcmd -> ENOSYS */
    matcher_match_devctl(s0, 0x40049999U, NULL, 0U, &dec);
    assert(!dec.matched && dec.err == ENOSYS);
    assert(dec.mismatch == MATCH_MISMATCH_UNKNOWN_DCMD);

    /* Known dcmd with unrecorded payload -> EINVAL */
    uint8_t bad_in[4] = {0, 0, 0, 0};
    matcher_match_devctl(s0, 0x80040501U, bad_in, 4U, &dec);
    assert(!dec.matched && dec.err == EINVAL);
    assert(dec.mismatch == MATCH_MISMATCH_DEVCTL_PAYLOAD);

    /* Short read (asks for 3 < 6) consumes record; over read (asks for 10 > 4) returns 4 */
    matcher_match_read(s0, 3U, &dec);
    assert(dec.matched && dec.ret == 3 && dec.nbytes == 3U && dec.out[2] == 30);
    matcher_match_read(s0, 10U, &dec);
    assert(dec.matched && dec.ret == 4 && dec.nbytes == 4U && dec.out[0] == 70);

    /* Default wrap EOF wraps back to rd1 */
    matcher_match_read(s0, 6U, &dec);
    assert(dec.matched && dec.ret == 6 && dec.out[0] == 10);

    /* Write length check */
    uint8_t wr_ok[4] = {0, 1, 2, 3};
    matcher_match_write(s0, wr_ok, 4U, &dec);
    assert(dec.matched && dec.ret == 4 && dec.err == 0);
    matcher_match_write(s0, wr_ok, 2U, &dec);
    assert(!dec.matched && dec.err == ENOSYS);

    /* Second open binds to ocb=3 (session 1) */
    matcher_session_t *s1 = NULL;
    assert(matcher_bind_open(m, 0U, &s1, &dec) == 0);
    matcher_match_read(s1, 2U, &dec);
    assert(dec.matched && dec.out[0] == 0x55 && dec.out[1] == 0x66);

    /* Extra open reuses session 1 by default */
    matcher_session_t *s2 = NULL;
    assert(matcher_bind_open(m, 0U, &s2, &dec) == 0);
    matcher_match_read(s2, 2U, &dec);
    assert(dec.matched && dec.out[0] == 0x55);

    assert(matcher_total_mismatches(m) == 3U);
    matcher_session_free(s0);
    matcher_session_free(s1);
    matcher_session_free(s2);
    matcher_free(m);
}

static void test_strict_eof_zero_error_and_enodev(void) {
    const char *path = "build/host/test_matcher.bin";

    matcher_cfg_t cfg = {
        .eof_policy = MATCH_EOF_ZERO,
        .match_mode = MATCH_MODE_STRICT,
        .extra_opens = MATCH_EXTRA_ENODEV,
        .on_mismatch = MATCH_MISMATCH_DEFAULT
    };
    matcher_t *m = NULL;
    assert(matcher_load(&m, path, &cfg) == TRACE_OK);

    matcher_session_t *s0 = NULL;
    matcher_decision_t dec;
    assert(matcher_bind_open(m, 0U, &s0, &dec) == 0);

    /* Strict mode rejects out-of-order devctl */
    matcher_match_devctl(s0, 0x40040502U, NULL, 0U, &dec);
    assert(!dec.matched && dec.err == EINVAL);
    assert(dec.mismatch == MATCH_MISMATCH_DEVCTL_ORDER);

    /* Exhaust 2 reads -> MATCH_EOF_ZERO returns 0 */
    matcher_match_read(s0, 6U, &dec);
    assert(dec.matched && dec.nbytes == 6U);
    matcher_match_read(s0, 4U, &dec);
    assert(dec.matched && dec.nbytes == 4U);
    matcher_match_read(s0, 4U, &dec);
    assert(dec.matched && dec.ret == 0 && dec.err == 0 && dec.nbytes == 0U);

    matcher_session_t *s1 = NULL;
    assert(matcher_bind_open(m, 0U, &s1, &dec) == 0);

    /* Extra open fails with ENODEV */
    matcher_session_t *s2 = NULL;
    assert(matcher_bind_open(m, 0U, &s2, &dec) != 0);
    assert(s2 == NULL && !dec.matched && dec.err == ENODEV);

    matcher_session_free(s0);
    matcher_session_free(s1);
    matcher_free(m);

    /* EOF_ERROR returns error without crashing */
    cfg.eof_policy = MATCH_EOF_ERROR;
    cfg.extra_opens = MATCH_EXTRA_REUSE;
    assert(matcher_load(&m, path, &cfg) == TRACE_OK);
    assert(matcher_bind_open(m, 0U, &s0, &dec) == 0);
    matcher_match_read(s0, 6U, &dec);
    matcher_match_read(s0, 4U, &dec);
    matcher_match_read(s0, 4U, &dec);
    assert(!dec.matched && dec.ret == -1 && dec.err != 0);
    assert(dec.mismatch == MATCH_MISMATCH_READ_EOF);
    matcher_session_free(s0);
    matcher_free(m);
}

static void test_empty_probe_only_trace(void) {
    const char *path = "build/host/test_probe_only.bin";
    trace_writer_t *w = NULL;
    assert(trace_writer_open(&w, path, 1ULL) == TRACE_OK);
    trace_record_t r1 = {.op = TRACE_OP_OPEN, .seq = 1U, .ocb_id = 1U};
    trace_record_t r2 = {.op = TRACE_OP_CLOSE, .seq = 2U, .ocb_id = 1U};
    assert(trace_writer_append(w, &r1) == TRACE_OK);
    assert(trace_writer_append(w, &r2) == TRACE_OK);
    assert(trace_writer_close(w) == TRACE_OK);

    matcher_cfg_t cfg = matcher_default_cfg();
    matcher_t *m = NULL;
    assert(matcher_load(&m, path, &cfg) == TRACE_OK);
    assert(matcher_session_count(m) == 0U);

    /* Client open binding to no recorded ops must still succeed */
    matcher_session_t *s = NULL;
    matcher_decision_t dec;
    assert(matcher_bind_open(m, 0U, &s, &dec) == 0);
    assert(dec.matched && dec.err == 0 && s != NULL);
    matcher_match_read(s, 16U, &dec);
    assert(dec.matched && dec.ret == 0 && dec.nbytes == 0U);
    matcher_session_free(s);
    matcher_free(m);

    /* With MATCH_EOF_ERROR: opens succeed, first read mismatches with ENODATA */
    cfg.eof_policy = MATCH_EOF_ERROR;
    assert(matcher_load(&m, path, &cfg) == TRACE_OK);
    assert(matcher_bind_open(m, 0U, &s, &dec) == 0);
    assert(dec.matched && dec.err == 0);
    matcher_match_read(s, 16U, &dec);
    assert(!dec.matched && dec.ret == -1 && dec.err == ENODATA);
    assert(dec.mismatch == MATCH_MISMATCH_READ_EOF);
    matcher_session_free(s);
    matcher_free(m);

    /* With --extra-opens=enodev on all-empty trace: opens fail with ENODEV */
    cfg.eof_policy = MATCH_EOF_WRAP;
    cfg.extra_opens = MATCH_EXTRA_ENODEV;
    assert(matcher_load(&m, path, &cfg) == TRACE_OK);
    assert(matcher_bind_open(m, 0U, &s, &dec) == ENODEV);
    assert(s == NULL && !dec.matched && dec.err == ENODEV);
    assert(dec.mismatch == MATCH_MISMATCH_EXTRA_OPEN);
    matcher_free(m);
}

static void test_real_sensor_session_trace(void) {
    matcher_cfg_t cfg = matcher_default_cfg();
    cfg.match_mode = MATCH_MODE_STRICT;
    matcher_t *m = NULL;
    assert(matcher_load(&m, "tests/data/sensor_session.bin", &cfg) == TRACE_OK);
    assert(matcher_session_count(m) == 3U); /* ocb 2, 3, 4; ocb 1 skipped */

    /* Bind fd1 (ocb=2): SET_CFG, GET_CFG, PING, WRITE(8), GET_CFG, READ(64) */
    matcher_session_t *fd1 = NULL;
    matcher_decision_t dec;
    assert(matcher_bind_open(m, 2U, &fd1, &dec) == 0);

    uint8_t set_cfg[20] = {
        0xc8, 0x00, 0x00, 0x00, 0x78, 0x56, 0x34, 0x12,
        0x01, 0x00, 0x00, 0x00, 0xd0, 0x07, 0x00, 0x00,
        0x32, 0x00, 0x00, 0x00
    };
    matcher_match_devctl(fd1, 0x80140502U, set_cfg, 20U, &dec);
    assert(dec.matched && dec.ret == 0 && dec.err == 0);

    matcher_match_devctl(fd1, 0x40140501U, NULL, 0U, &dec);
    assert(dec.matched && dec.nbytes == 20U);

    uint8_t ping_in[4] = {0x68, 0x24, 0x57, 0x13};
    matcher_match_devctl(fd1, 0xc0040503U, ping_in, 4U, &dec);
    assert(dec.matched && dec.ret == 0x13572468 && dec.nbytes == 4U);
    assert(dec.out[0] == 0x32 && dec.out[1] == 0x7e &&
           dec.out[2] == 0xf2 && dec.out[3] == 0xb6);

    uint8_t cal[8] = {0x19, 0, 0, 0, 0xdc, 0x05, 0, 0};
    matcher_match_write(fd1, cal, 8U, &dec);
    assert(dec.matched && dec.ret == 8);

    matcher_match_devctl(fd1, 0x40140501U, NULL, 0U, &dec);
    assert(dec.matched && dec.nbytes == 20U);

    matcher_match_read(fd1, 64U, &dec);
    assert(dec.matched && dec.ret == 64 && dec.nbytes == 64U);

    /* Bind fd2 (ocb=3) interleaved with fd1 */
    matcher_session_t *fd2 = NULL;
    assert(matcher_bind_open(m, 0U, &fd2, &dec) == 0);
    matcher_match_read(fd2, 32U, &dec);
    assert(dec.matched && dec.ret == 32 && dec.nbytes == 32U);

    matcher_match_read(fd1, 32U, &dec);
    assert(dec.matched && dec.ret == 32 && dec.nbytes == 32U);

    /* Bind fd3 (ocb=4) */
    matcher_session_t *fd3 = NULL;
    assert(matcher_bind_open(m, 0U, &fd3, &dec) == 0);
    matcher_match_read(fd3, 16U, &dec);
    assert(dec.matched && dec.ret == 16 && dec.nbytes == 16U);
    matcher_match_devctl(fd3, 0x40140501U, NULL, 0U, &dec);
    assert(dec.matched && dec.nbytes == 20U);

    assert(matcher_total_mismatches(m) == 0U);
    matcher_session_free(fd1);
    matcher_session_free(fd2);
    matcher_session_free(fd3);
    matcher_free(m);
}

static void test_mismatch_detail_formatting(void) {
    matcher_decision_t dec;
    memset(&dec, 0, sizeof(dec));
    char buf[64];

    dec.mismatch = MATCH_MISMATCH_UNKNOWN_DCMD;
    dec.expected_arg = 0x40140501U;
    matcher_format_mismatch_detail(&dec, 0x40049999U, buf, sizeof(buf));
    assert(strcmp(buf, "unknown_dcmd got=0x40049999 exp=0x40140501") == 0);

    dec.mismatch = MATCH_MISMATCH_READ_EOF;
    dec.expected_arg = 0U;
    matcher_format_mismatch_detail(&dec, 16U, buf, sizeof(buf));
    assert(strcmp(buf, "read_eof") == 0);

    dec.mismatch = MATCH_MISMATCH_WRITE;
    dec.expected_arg = 8U;
    matcher_format_mismatch_detail(&dec, 4U, buf, sizeof(buf));
    assert(strcmp(buf, "write got=4 exp=8") == 0);
}

int main(void) {
    test_synthetic_relaxed_and_eof();
    test_strict_eof_zero_error_and_enodev();
    test_empty_probe_only_trace();
    test_real_sensor_session_trace();
    test_mismatch_detail_formatting();
    printf("test_matcher: all tests passed\n");
    return 0;
}

