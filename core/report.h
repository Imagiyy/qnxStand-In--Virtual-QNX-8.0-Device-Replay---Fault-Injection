/* SPDX-License-Identifier: MIT */
/*
 * report.h - Deterministic HTML + JSON test report generator.
 * Portable C11 (zero QNX headers; configured values only, no measured times).
 */
#ifndef CORE_REPORT_H
#define CORE_REPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "standin_fault.h"
#include "standin_trace.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct report_event {
    uint32_t       seq;
    uint32_t       ocb_id;
    uint8_t        op;
    uint32_t       dcmd;
    int32_t        ret;
    int32_t        err;
    bool           matched;
    fault_action_t fault_action;
    uint32_t       rule_line;
    uint32_t       configured_ms; /* Rule delay_ms or recover_after_ms only. */
    char           detail[64];
} report_event_t;

typedef struct report_counters {
    uint64_t requests_served;
    uint64_t open_ops;
    uint64_t close_ops;
    uint64_t read_ops;
    uint64_t write_ops;
    uint64_t devctl_ops;
    uint64_t mismatches;
    uint64_t faults_injected;
    uint64_t faults_hang;
    uint64_t faults_errno;
    uint64_t faults_delay;
    uint64_t faults_corrupt;
    uint64_t faults_vanish;
    uint64_t delays_armed;
    uint64_t unblocks;
    uint64_t drained;
    uint64_t stale_pulses;
    uint64_t vanishes;
    uint64_t recoveries;
} report_counters_t;

typedef struct report_qnx_api_counts {
    uint64_t io_open;
    uint64_t io_close_ocb;
    uint64_t io_read;
    uint64_t io_write;
    uint64_t io_devctl;
    uint64_t io_unblock;
    uint64_t msg_reply;
    uint64_t msg_error;
    uint64_t sigev_pulse;
    uint64_t resmgr_attach;
    uint64_t resmgr_detach;
} report_qnx_api_counts_t;

typedef struct report_data {
    bool                    passed;
    const char             *scenario;
    const char             *trace_path;
    const char             *faults_path;
    const char             *mount_path;
    const char             *command;
    const char             *fail_reason;
    uint32_t                configured_timeout_s;
    int                     client_exit_code;
    bool                    client_timed_out;
    bool                    has_expect;
    fault_expect_t          expect;
    report_counters_t       counters;
    report_qnx_api_counts_t qnx_api;
    const report_event_t   *events;
    size_t                  nevents;
} report_data_t;

/* Return human-readable op name (OPEN/CLOSE/READ/WRITE/DEVCTL/UNKNOWN). */
const char *report_op_name(uint8_t op);

/* Return lowercase fault action badge name (none/hang/errno/delay/corrupt/vanish). */
const char *report_fault_action_name(fault_action_t action);

/*
 * Allocate and render deterministic JSON, HTML, or JUnit XML report strings.
 * Caller must free() the returned buffer. Returns NULL on error.
 */
char *report_render_json(const report_data_t *data, size_t *out_len);
char *report_render_html(const report_data_t *data, size_t *out_len);
char *report_render_junit_xml(const report_data_t *data, size_t *out_len);

/* Stream rendered JSON, HTML, or JUnit XML report to an open FILE*. Returns 0 or -1. */
int report_write_json(FILE *fp, const report_data_t *data);
int report_write_html(FILE *fp, const report_data_t *data);
int report_write_junit_xml(FILE *fp, const report_data_t *data);

/* Write rendered JSON, HTML, or JUnit XML report to path. Returns 0 or -1. */
int report_write_json_file(const char *path, const report_data_t *data);
int report_write_html_file(const char *path, const report_data_t *data);
int report_write_junit_xml_file(const char *path, const report_data_t *data);

typedef struct report_stats {
    report_counters_t       counters;
    report_qnx_api_counts_t qnx_api;
    uint64_t                pending_remaining;
    report_event_t         *events;
    size_t                  nevents;
} report_stats_t;

/*
 * Pure verdict evaluator shared by host tests and `standin test`:
 * - Fails if watchdog fired (reason notes watchdog), client exit mismatches
 *   expect:, mismatches > max_mismatches, require_unblock is unmet, or
 *   parked rcvids remain after shutdown.
 */
bool report_evaluate_verdict(const fault_cfg_t *fcfg,
                             int client_exit_code,
                             bool client_timed_out,
                             const char *watchdog_sig,
                             uint64_t mismatches,
                             uint64_t unblocks,
                             uint64_t pending_remaining,
                             char *reason_buf,
                             size_t reason_cap);

int  report_write_stats_file(const char *path, const report_stats_t *st);
int  report_read_stats_file(const char *path, report_stats_t *out);
void report_stats_free(report_stats_t *st);

#define REPORT_MAX_CONTRACT_RULES 8U
#define REPORT_MAX_STDOUT_BYTES   (1024U * 1024U)

typedef struct report_contract {
    const char *expect_substrs[REPORT_MAX_CONTRACT_RULES];
    size_t      nexpect_substrs;
    const char *forbid_substrs[REPORT_MAX_CONTRACT_RULES];
    size_t      nforbid_substrs;
    const char *golden_path;
    const char *golden_data;
    size_t      golden_len;
    bool        has_golden;
    const char *golden_prefix;
} report_contract_t;

bool report_contract_has_rules(const report_contract_t *c);
bool report_validate_contract(const report_contract_t *c,
                              char *err_buf,
                              size_t err_cap);
bool report_evaluate_contract(const report_contract_t *c,
                              const char *stdout_buf,
                              size_t stdout_len,
                              bool stdout_overflowed,
                              char *reason_buf,
                              size_t reason_cap);

#ifdef __cplusplus
}
#endif

#endif /* CORE_REPORT_H */

