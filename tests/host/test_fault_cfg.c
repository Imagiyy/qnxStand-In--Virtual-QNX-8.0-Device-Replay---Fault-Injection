/* SPDX-License-Identifier: MIT */
/*
 * test_fault_cfg.c - Host tests + deterministic mutation fuzzing for fault_cfg.
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fault_cfg.h"
#include "standin_trace.h"

static const char *SAMPLE_YAML =
    "scenario: \"sensor_hang_on_third_read\"\n"
    "seed: 1\n"
    "expect:\n"
    "  client_exit: 0\n"
    "  max_mismatches: 0\n"
    "  require_unblock: true\n"
    "rules:\n"
    "  - match: { op: READ, occurrence: 3 }  # hang on 3rd read\n"
    "    action: hang\n"
    "  - match: { op: DEVCTL, dcmd: 0x40047302, occurrence: 1, ocb: 2 }\n"
    "    action: errno\n"
    "    value: EIO\n"
    "  - match: { op: READ, from: 5, count: 3 }\n"
    "    action: delay\n"
    "    ms: 200\n"
    "  - match: { op: READ, every: 2 }\n"
    "    action: corrupt\n"
    "    mode: flip\n"
    "    offset: 4\n"
    "    mask: 0xFF\n"
    "  - match: { op: READ, occurrence: 9 }\n"
    "    action: vanish\n"
    "    recover_after_ms: 500\n";

static void test_valid_full_spec(void) {
    fault_cfg_t cfg;
    char err[256];
    assert(fault_cfg_parse_str(SAMPLE_YAML, &cfg, err, sizeof(err)) == 0);
    assert(strcmp(cfg.scenario, "sensor_hang_on_third_read") == 0);
    assert(cfg.has_seed && cfg.seed == 1ULL);
    assert(cfg.expect.exit_mode == FAULT_EXIT_EXACT);
    assert(cfg.expect.exit_code == 0);
    assert(cfg.expect.max_mismatches == 0U);
    assert(cfg.expect.require_unblock);
    assert(cfg.nrules == 5U);

    assert(cfg.rules[0].match.op == TRACE_OP_READ);
    assert(cfg.rules[0].match.sel_kind == FAULT_SEL_OCCURRENCE);
    assert(cfg.rules[0].match.sel_arg1 == 3U);
    assert(cfg.rules[0].action == FAULT_ACT_HANG);

    assert(cfg.rules[1].match.op == TRACE_OP_DEVCTL);
    assert(cfg.rules[1].match.has_dcmd && cfg.rules[1].match.dcmd == 0x40047302U);
    assert(cfg.rules[1].match.has_ocb && cfg.rules[1].match.ocb_id == 2U);
    assert(cfg.rules[1].action == FAULT_ACT_ERRNO);
    assert(cfg.rules[1].err_value == EIO);

    assert(cfg.rules[2].match.sel_kind == FAULT_SEL_RANGE);
    assert(cfg.rules[2].match.sel_arg1 == 5U);
    assert(cfg.rules[2].match.sel_arg2 == 3U);
    assert(cfg.rules[2].action == FAULT_ACT_DELAY);
    assert(cfg.rules[2].delay_ms == 200U);

    assert(cfg.rules[3].match.sel_kind == FAULT_SEL_EVERY);
    assert(cfg.rules[3].match.sel_arg1 == 2U);
    assert(cfg.rules[3].action == FAULT_ACT_CORRUPT);
    assert(cfg.rules[3].corrupt_mode == FAULT_CORRUPT_FLIP);
    assert(cfg.rules[3].corrupt_offset == 4U);
    assert(cfg.rules[3].corrupt_mask == 0xFFU);

    assert(cfg.rules[4].action == FAULT_ACT_VANISH);
    assert(cfg.rules[4].recover_after_ms == 500U);
}

static void test_nonzero_exit_and_symbolic_errnos(void) {
    const char *yaml =
        "scenario: nonzero_test\n"
        "expect:\n"
        "  client_exit: nonzero\n"
        "  max_mismatches: 2\n"
        "rules:\n"
        "  - match: { op: WRITE, occurrence: 1 }\n"
        "    action: errno\n"
        "    value: ETIMEDOUT\n";
    fault_cfg_t cfg;
    char err[256];
    assert(fault_cfg_parse_str(yaml, &cfg, err, sizeof(err)) == 0);
    assert(cfg.expect.exit_mode == FAULT_EXIT_NONZERO);
    assert(cfg.expect.max_mismatches == 2U);
    assert(cfg.rules[0].err_value == ETIMEDOUT);
}

static void test_line_numbered_errors(void) {
    char err[256];
    fault_cfg_t cfg;

    const char *bad_action =
        "scenario: bad\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 1 }\n"
        "    action: explode\n";
    assert(fault_cfg_parse_str(bad_action, &cfg, err, sizeof(err)) != 0);
    assert(strstr(err, "line 4:") != NULL);

    const char *bad_key =
        "scenario: bad_key\n"
        "bogus_key: 1\n"
        "rules:\n";
    assert(fault_cfg_parse_str(bad_key, &cfg, err, sizeof(err)) != 0);
    assert(strstr(err, "line 2:") != NULL);

    const char *bad_anchor =
        "scenario: &anch bad\n"
        "rules:\n";
    assert(fault_cfg_parse_str(bad_anchor, &cfg, err, sizeof(err)) != 0);
    assert(strstr(err, "line 1:") != NULL);

    const char *missing_value =
        "scenario: missing_val\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 1 }\n"
        "    action: errno\n";
    assert(fault_cfg_parse_str(missing_value, &cfg, err, sizeof(err)) != 0);
    assert(strstr(err, "line 3:") != NULL || strstr(err, "line 4:") != NULL);

    /* Exceeding FAULT_MAX_RULES yields line-numbered error */
    char too_many[8192];
    size_t pos = (size_t)snprintf(too_many, sizeof(too_many),
                                  "scenario: overflow\nrules:\n");
    for (size_t i = 0U; i <= FAULT_MAX_RULES; i++) {
        pos += (size_t)snprintf(too_many + pos, sizeof(too_many) - pos,
                                "  - match: { op: READ, occurrence: %zu }\n"
                                "    action: hang\n",
                                i + 1U);
    }
    assert(fault_cfg_parse_str(too_many, &cfg, err, sizeof(err)) != 0);
    assert(strncmp(err, "line ", 5U) == 0);
    assert(strstr(err, "too many rules") != NULL);
}

static void test_fault_suite_files(void) {
    static const char *const files[] = {
        "faults/delay.yaml",
        "faults/hang.yaml",
        "faults/hang_read3.yaml",
        "faults/errno_eio.yaml",
        "faults/corrupt_vanish.yaml",
        "faults/vanish_recover.yaml"
    };
    char err[256];
    for (size_t i = 0U; i < sizeof(files) / sizeof(files[0]); i++) {
        fault_cfg_t cfg;
        assert(fault_cfg_load(files[i], &cfg, err, sizeof(err)) == 0);
        size_t warnings = 0U;
        assert(fault_cfg_check_against_trace(
                   &cfg, "tests/data/sensor_session.bin",
                   stderr, &warnings) == 0);
        assert(warnings == 0U);
    }
}

static void test_check_against_trace(void) {
    const char *yaml =
        "scenario: check_trace\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 1 }\n"
        "    action: delay\n"
        "    ms: 10\n"
        "  - match: { op: READ, occurrence: 99 }\n"
        "    action: hang\n";
    fault_cfg_t cfg;
    char err[256];
    assert(fault_cfg_parse_str(yaml, &cfg, err, sizeof(err)) == 0);

    FILE *warn_fp = tmpfile();
    assert(warn_fp != NULL);
    size_t warnings = 0U;
    assert(fault_cfg_check_against_trace(&cfg, "tests/data/sensor_session.bin",
                                         warn_fp, &warnings) == 0);
    assert(warnings == 1U); /* occurrence 99 can never fire */
    fclose(warn_fp);
}

static uint32_t xorshift(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void test_fuzz_mutations(void) {
    size_t base_len = strlen(SAMPLE_YAML);
    char buf[1024];
    char err[256];
    fault_cfg_t cfg;
    const uint32_t init_seed = 0xCAFEBABEU;
    uint32_t rng = init_seed;
    size_t iters = 500U;
    const char *env_iters = getenv("STANDIN_FUZZ_ITERS");
    if (env_iters != NULL && *env_iters != '\0') {
        unsigned long v = strtoul(env_iters, NULL, 10);
        if (v > 0UL) {
            iters = (size_t)v;
        }
    }

    for (size_t iter = 0U; iter < iters; iter++) {
        memcpy(buf, SAMPLE_YAML, base_len + 1U);
        size_t n_mut = 1U + (xorshift(&rng) % 4U);
        for (size_t m = 0U; m < n_mut; m++) {
            size_t pos = xorshift(&rng) % base_len;
            uint32_t kind = xorshift(&rng) % 3U;
            if (kind == 0U) {
                buf[pos] = (char)(' ' + (xorshift(&rng) % 95U));
            } else if (kind == 1U) {
                buf[pos] = '\n';
            } else {
                buf[pos] = (char)(xorshift(&rng) & 0x7FU);
            }
        }
        buf[base_len] = '\0';
        int rc = fault_cfg_parse_str(buf, &cfg, err, sizeof(err));
        if (rc != 0 && err[0] == '\0') {
            fprintf(stderr, "FUZZ FAILURE seed=0x%08x iter=%zu\n",
                    init_seed, iter);
            abort();
        }
    }

    /* Truncation fuzzing at every prefix */
    for (size_t cut = 0U; cut <= base_len; cut++) {
        memcpy(buf, SAMPLE_YAML, cut);
        buf[cut] = '\0';
        int rc = fault_cfg_parse_str(buf, &cfg, err, sizeof(err));
        if (rc != 0 && err[0] == '\0') {
            fprintf(stderr, "TRUNC FUZZ FAILURE seed=0x%08x cut=%zu\n",
                    init_seed, cut);
            abort();
        }
    }
    printf("test_fault_cfg: fuzz %zu mutations + %zu truncations OK (seed=0x%08x)\n",
           iters, base_len + 1U, init_seed);
}

static void test_ignore_unblock_parsing(void) {
    fault_cfg_t cfg;
    char err[256];

    const char *y_true =
        "scenario: hang_uncoop\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 3 }\n"
        "    action: hang\n"
        "    ignore_unblock: true\n";
    assert(fault_cfg_parse_str(y_true, &cfg, err, sizeof(err)) == 0);
    assert(cfg.nrules == 1U && cfg.rules[0].ignore_unblock);

    const char *y_false =
        "scenario: hang_coop_false\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 3 }\n"
        "    action: hang\n"
        "    ignore_unblock: false\n";
    assert(fault_cfg_parse_str(y_false, &cfg, err, sizeof(err)) == 0);
    assert(cfg.nrules == 1U && !cfg.rules[0].ignore_unblock);

    const char *y_omit =
        "scenario: hang_coop_omit\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 3 }\n"
        "    action: hang\n";
    assert(fault_cfg_parse_str(y_omit, &cfg, err, sizeof(err)) == 0);
    assert(cfg.nrules == 1U && !cfg.rules[0].ignore_unblock);

    const char *y_bad_val =
        "scenario: hang_bad_val\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 3 }\n"
        "    action: hang\n"
        "    ignore_unblock: maybe\n";
    assert(fault_cfg_parse_str(y_bad_val, &cfg, err, sizeof(err)) != 0);
    assert(err[0] != '\0');

    const char *y_wrong_act =
        "scenario: errno_ignore_unblock\n"
        "rules:\n"
        "  - match: { op: READ, occurrence: 3 }\n"
        "    action: errno\n"
        "    value: EIO\n"
        "    ignore_unblock: true\n";
    assert(fault_cfg_parse_str(y_wrong_act, &cfg, err, sizeof(err)) != 0);
    assert(err[0] != '\0');
}

int main(void) {
    test_valid_full_spec();
    test_nonzero_exit_and_symbolic_errnos();
    test_line_numbered_errors();
    test_check_against_trace();
    test_fault_suite_files();
    test_fuzz_mutations();
    test_ignore_unblock_parsing();
    printf("test_fault_cfg: all tests passed\n");
    return 0;
}

