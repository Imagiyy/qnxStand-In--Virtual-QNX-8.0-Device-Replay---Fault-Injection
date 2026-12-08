/* SPDX-License-Identifier: MIT */
/*
 * test_report.c - Host unit + golden-file + XSS/escaping + Section-8 tests
 * for core/report.c (ASan + UBSan).
 */
#include <assert.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "report.h"

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0L, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz >= 0L);
    assert(fseek(fp, 0L, SEEK_SET) == 0);
    char *buf = malloc((size_t)sz + 1U);
    assert(buf != NULL);
    if (sz > 0L) {
        size_t nr = fread(buf, 1U, (size_t)sz, fp);
        assert(nr == (size_t)sz);
    }
    buf[sz] = '\0';
    fclose(fp);
    if (out_len != NULL) {
        *out_len = (size_t)sz;
    }
    return buf;
}

static bool contains_ci(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0U) {
        return true;
    }
    for (size_t i = 0U; haystack[i] != '\0'; i++) {
        size_t j = 0U;
        while (j < nlen && haystack[i + j] != '\0' &&
               tolower((unsigned char)haystack[i + j]) ==
                   tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nlen) {
            return true;
        }
    }
    return false;
}

static void assert_section8_clean(const char *buf) {
    static const char *const k_forbidden[] = {
        "latency", "throughput", "overhead", "benchmark",
        "us/", "elapsed", "duration", "wall_start"
    };
    for (size_t i = 0U; i < sizeof(k_forbidden) / sizeof(k_forbidden[0]); i++) {
        assert(!contains_ci(buf, k_forbidden[i]));
    }
    assert(strstr(buf, "\xc2\xb5s") == NULL); /* UTF-8 U+00B5 micro-s */
}

static report_data_t make_golden_fixture(const report_event_t *events,
                                         size_t nevents) {
    report_data_t d;
    memset(&d, 0, sizeof(d));
    d.passed = true;
    d.scenario = "sensor_golden_matrix";
    d.trace_path = "tests/data/sensor_session.bin";
    d.faults_path = "faults/delay.yaml";
    d.mount_path = "/dev/sensor0";
    d.command = "/tmp/demo_client --robust /dev/sensor0";
    d.fail_reason = "";
    d.configured_timeout_s = 10U;
    d.client_exit_code = 0;
    d.client_timed_out = false;
    d.has_expect = true;
    d.expect.exit_mode = FAULT_EXIT_EXACT;
    d.expect.exit_code = 0;
    d.expect.max_mismatches = 0U;
    d.expect.require_unblock = true;

    d.counters.requests_served = 9ULL;
    d.counters.open_ops = 1ULL;
    d.counters.close_ops = 1ULL;
    d.counters.read_ops = 4ULL;
    d.counters.write_ops = 1ULL;
    d.counters.devctl_ops = 2ULL;
    d.counters.mismatches = 0ULL;
    d.counters.faults_injected = 5ULL;
    d.counters.faults_hang = 1ULL;
    d.counters.faults_errno = 1ULL;
    d.counters.faults_delay = 1ULL;
    d.counters.faults_corrupt = 1ULL;
    d.counters.faults_vanish = 1ULL;
    d.counters.delays_armed = 1ULL;
    d.counters.unblocks = 1ULL;
    d.counters.drained = 0ULL;
    d.counters.stale_pulses = 0ULL;
    d.counters.vanishes = 1ULL;
    d.counters.recoveries = 1ULL;

    d.qnx_api.io_open = 1ULL;
    d.qnx_api.io_close_ocb = 1ULL;
    d.qnx_api.io_read = 4ULL;
    d.qnx_api.io_write = 1ULL;
    d.qnx_api.io_devctl = 2ULL;
    d.qnx_api.io_unblock = 1ULL;
    d.qnx_api.msg_reply = 1ULL;
    d.qnx_api.msg_error = 2ULL;
    d.qnx_api.sigev_pulse = 2ULL;
    d.qnx_api.resmgr_attach = 2ULL;
    d.qnx_api.resmgr_detach = 1ULL;

    d.events = events;
    d.nevents = nevents;
    return d;
}

static void test_golden_files(void) {
    static const report_event_t events[] = {
        {.seq = 0U, .ocb_id = 2U, .op = TRACE_OP_DEVCTL, .dcmd = 0x80140502U,
         .ret = 0, .err = 0, .matched = true, .fault_action = FAULT_ACT_NONE,
         .rule_line = 0U, .configured_ms = 0U, .detail = "set_cfg"},
        {.seq = 1U, .ocb_id = 2U, .op = TRACE_OP_WRITE, .dcmd = 8U,
         .ret = 8, .err = 0, .matched = true, .fault_action = FAULT_ACT_DELAY,
         .rule_line = 8U, .configured_ms = 150U, .detail = "cal_write"},
        {.seq = 2U, .ocb_id = 2U, .op = TRACE_OP_READ, .dcmd = 64U,
         .ret = 64, .err = 0, .matched = true, .fault_action = FAULT_ACT_CORRUPT,
         .rule_line = 11U, .configured_ms = 0U, .detail = "flip off=4 mask=0xff"},
        {.seq = 3U, .ocb_id = 2U, .op = TRACE_OP_READ, .dcmd = 32U,
         .ret = -1, .err = 4, .matched = true, .fault_action = FAULT_ACT_HANG,
         .rule_line = 14U, .configured_ms = 0U, .detail = "unblocked EINTR"},
        {.seq = 4U, .ocb_id = 2U, .op = TRACE_OP_DEVCTL, .dcmd = 0x40140501U,
         .ret = -1, .err = 5, .matched = true, .fault_action = FAULT_ACT_ERRNO,
         .rule_line = 17U, .configured_ms = 0U, .detail = "EIO"},
        {.seq = 5U, .ocb_id = 2U, .op = TRACE_OP_READ, .dcmd = 32U,
         .ret = -1, .err = 19, .matched = true, .fault_action = FAULT_ACT_VANISH,
         .rule_line = 20U, .configured_ms = 500U, .detail = "recover_after_ms=500"}
    };
    report_data_t d = make_golden_fixture(events, sizeof(events) / sizeof(events[0]));

    size_t jlen = 0U, glen = 0U;
    char *json = report_render_json(&d, &jlen);
    assert(json != NULL);
    assert_section8_clean(json);
    char *golden_json = read_entire_file("tests/data/golden_report.json", &glen);
    if (jlen != glen || strcmp(json, golden_json) != 0) {
        fprintf(stderr, "JSON golden mismatch (got %zu vs expected %zu)\n", jlen, glen);
        assert(0);
    }
    free(json);
    free(golden_json);

    size_t hlen = 0U, ghlen = 0U;
    char *html = report_render_html(&d, &hlen);
    assert(html != NULL);
    assert_section8_clean(html);
    char *golden_html = read_entire_file("tests/data/golden_report.html", &ghlen);
    if (hlen != ghlen || strcmp(html, golden_html) != 0) {
        fprintf(stderr, "HTML golden mismatch (got %zu vs expected %zu)\n", hlen, ghlen);
        assert(0);
    }
    free(html);
    free(golden_html);
}

static void test_fail_banner_and_escaping(void) {
    report_event_t ev = {
        .seq = 99U, .ocb_id = 7U, .op = TRACE_OP_DEVCTL, .dcmd = 0xdeadbeefU,
        .ret = -1, .err = 89, .matched = false, .fault_action = FAULT_ACT_NONE,
        .rule_line = 0U, .configured_ms = 0U
    };
    snprintf(ev.detail, sizeof(ev.detail),
             "<img src=x onerror=\"alert('xss')\">\n\t\\&");

    report_data_t d;
    memset(&d, 0, sizeof(d));
    d.passed = false;
    d.scenario = "bad<script>\"'&</script>\t\n\x07";
    d.trace_path = "/tmp/tr\"ace\\&.bin";
    d.faults_path = "/tmp/f<1>.yaml";
    d.mount_path = "/dev/\"s&0\"";
    d.command = "demo --cmd \"a&b<c>\"";
    d.fail_reason = "watchdog timed out & mismatch > 0";
    d.configured_timeout_s = 5U;
    d.client_exit_code = 142;
    d.client_timed_out = true;
    d.counters.mismatches = 1ULL;
    d.events = &ev;
    d.nevents = 1U;

    char *html = report_render_html(&d, NULL);
    assert(html != NULL);
    assert_section8_clean(html);
    assert(strstr(html, "<div class=\"banner fail\">") != NULL);
    assert(strstr(html, "<span class=\"verdict\">FAIL</span>") != NULL);
    assert(strstr(html, "<span class=\"badge badge-mismatch\">MISMATCH</span>") != NULL);
    assert(strstr(html, "watchdog timeout reached") != NULL);
    /* Zero raw unescaped tags/quotes from attacker strings: */
    assert(strstr(html, "<script>") == NULL);
    assert(strstr(html, "</script>") == NULL);
    assert(strstr(html, "<img ") == NULL);
    assert(strstr(html, "&lt;script&gt;&quot;&#39;&amp;&lt;/script&gt;") != NULL);
    assert(strstr(html, "&lt;img src=x onerror=&quot;alert(&#39;xss&#39;)&quot;&gt;") != NULL);
    free(html);

    char *json = report_render_json(&d, NULL);
    assert(json != NULL);
    assert_section8_clean(json);
    assert(strstr(json, "\"verdict\": \"FAIL\"") != NULL);
    assert(strstr(json, "\"passed\": false") != NULL);
    assert(strstr(json, "\"timed_out\": true") != NULL);
    assert(strstr(json, "bad<script>\\\"'&</script>\\t\\n\\u0007") != NULL);
    assert(strstr(json, "/tmp/tr\\\"ace\\\\&.bin") != NULL);
    assert(strstr(json, "<img src=x onerror=\\\"alert('xss')\\\">\\n\\t\\\\&") != NULL);
    free(json);
}

static void test_empty_null_and_file_roundtrip(void) {
    assert(report_render_json(NULL, NULL) == NULL);
    assert(report_render_html(NULL, NULL) == NULL);
    assert(report_write_json(NULL, NULL) == -1);
    assert(report_write_html(NULL, NULL) == -1);
    assert(report_write_json_file(NULL, NULL) == -1);
    assert(report_write_html_file(NULL, NULL) == -1);

    report_data_t empty;
    memset(&empty, 0, sizeof(empty));
    empty.passed = false;

    assert(report_write_json_file("build/host/tmp_empty_report.json", &empty) == 0);
    assert(report_write_html_file("build/host/tmp_empty_report.html", &empty) == 0);

    size_t jlen = 0U, hlen = 0U;
    char *jfile = read_entire_file("build/host/tmp_empty_report.json", &jlen);
    char *hfile = read_entire_file("build/host/tmp_empty_report.html", &hlen);
    assert_section8_clean(jfile);
    assert_section8_clean(hfile);
    assert(strstr(jfile, "\"timeline\": []") != NULL);
    assert(strstr(hfile, "No request events recorded.") != NULL);
    free(jfile);
    free(hfile);

    assert(strcmp(report_op_name(TRACE_OP_OPEN), "OPEN") == 0);
    assert(strcmp(report_op_name(99U), "UNKNOWN") == 0);
    assert(strcmp(report_fault_action_name(FAULT_ACT_NONE), "none") == 0);
    assert(strcmp(report_fault_action_name((fault_action_t)99), "unknown") == 0);
}

static void test_verdict_evaluation(void) {
    fault_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.expect.exit_mode = FAULT_EXIT_EXACT;
    cfg.expect.exit_code = 0;
    cfg.expect.max_mismatches = 0U;
    cfg.expect.require_unblock = true;

    char reason[256];

    /* 1. Happy PASS case */
    assert(report_evaluate_verdict(&cfg, 0, false, NULL, 0ULL, 1ULL, 0ULL,
                                   reason, sizeof(reason)));
    assert(reason[0] == '\0');

    /* 2. Watchdog fired MUST fail even if exit code would pass nonzero expect */
    fault_cfg_t nz_cfg = cfg;
    nz_cfg.expect.exit_mode = FAULT_EXIT_NONZERO;
    nz_cfg.expect.require_unblock = false;
    assert(!report_evaluate_verdict(&nz_cfg, 143, true, "SIGTERM",
                                    0ULL, 0ULL, 0ULL, reason, sizeof(reason)));
    assert(strstr(reason, "watchdog timeout reached (SIGTERM)") != NULL);

    /* 3. Exact exit mismatch */
    assert(!report_evaluate_verdict(&cfg, 1, false, NULL, 0ULL, 1ULL, 0ULL,
                                    reason, sizeof(reason)));
    assert(strstr(reason, "client exit 1 != expected 0") != NULL);

    /* 4. Nonzero expect but client exited 0 */
    assert(!report_evaluate_verdict(&nz_cfg, 0, false, NULL, 0ULL, 0ULL, 0ULL,
                                    reason, sizeof(reason)));
    assert(strstr(reason, "expected nonzero") != NULL);

    /* 5. Mismatches > max_mismatches */
    cfg.expect.max_mismatches = 1U;
    assert(!report_evaluate_verdict(&cfg, 0, false, NULL, 2ULL, 1ULL, 0ULL,
                                    reason, sizeof(reason)));
    assert(strstr(reason, "mismatches 2 > max_mismatches 1") != NULL);

    /* 6. require_unblock unmet */
    cfg.expect.max_mismatches = 0U;
    assert(!report_evaluate_verdict(&cfg, 0, false, NULL, 0ULL, 0ULL, 0ULL,
                                    reason, sizeof(reason)));
    assert(strstr(reason, "require_unblock=true but unblocks=0") != NULL);

    /* 7. Remaining parked rcvids after shutdown */
    assert(!report_evaluate_verdict(&cfg, 0, false, NULL, 0ULL, 1ULL, 2ULL,
                                    reason, sizeof(reason)));
    assert(strstr(reason, "2 parked rcvids") != NULL);

    /* 8. Combined watchdog (escalated SIGKILL) + require_unblock unmet */
    assert(!report_evaluate_verdict(&cfg, 137, true, "SIGTERM -> SIGKILL",
                                    1ULL, 0ULL, 0ULL, reason, sizeof(reason)));
    assert(strstr(reason, "watchdog timeout reached (SIGTERM -> SIGKILL)") != NULL);
    assert(strstr(reason, "mismatches 1 > max_mismatches 0") != NULL);
    assert(strstr(reason, "require_unblock=true but unblocks=0") != NULL);
}

static void test_stats_roundtrip(void) {
    report_event_t evs[2] = {
        {.seq = 0U, .ocb_id = 1U, .op = TRACE_OP_READ, .dcmd = 16U,
         .ret = 16, .err = 0, .matched = true, .fault_action = FAULT_ACT_DELAY,
         .rule_line = 8U, .configured_ms = 150U, .detail = "a|b\nc"},
        {.seq = 1U, .ocb_id = 1U, .op = TRACE_OP_DEVCTL, .dcmd = 0x40140501U,
         .ret = -1, .err = 5, .matched = false, .fault_action = FAULT_ACT_ERRNO,
         .rule_line = 12U, .configured_ms = 0U, .detail = ""}
    };
    report_stats_t in;
    memset(&in, 0, sizeof(in));
    in.counters.requests_served = 9ULL;
    in.counters.read_ops = 6ULL;
    in.counters.devctl_ops = 1ULL;
    in.counters.mismatches = 1ULL;
    in.counters.faults_injected = 2ULL;
    in.counters.faults_delay = 1ULL;
    in.counters.faults_errno = 1ULL;
    in.counters.unblocks = 1ULL;
    in.counters.drained = 0ULL;
    in.qnx_api.io_read = 6ULL;
    in.qnx_api.msg_reply = 6ULL;
    in.qnx_api.resmgr_attach = 1ULL;
    in.pending_remaining = 0ULL;
    in.events = evs;
    in.nevents = 2U;

    const char *p = "build/host/tmp_stats_roundtrip.txt";
    assert(report_write_stats_file(p, &in) == 0);

    report_stats_t out;
    assert(report_read_stats_file(p, &out) == 0);
    assert(out.counters.requests_served == 9ULL);
    assert(out.counters.read_ops == 6ULL);
    assert(out.counters.faults_delay == 1ULL);
    assert(out.counters.unblocks == 1ULL);
    assert(out.qnx_api.io_read == 6ULL);
    assert(out.qnx_api.resmgr_attach == 1ULL);
    assert(out.pending_remaining == 0ULL);
    assert(out.nevents == 2U);
    assert(out.events[0].seq == 0U && out.events[0].dcmd == 16U);
    assert(out.events[0].fault_action == FAULT_ACT_DELAY);
    assert(out.events[0].configured_ms == 150U);
    assert(strcmp(out.events[0].detail, "a b c") == 0);
    assert(out.events[1].op == TRACE_OP_DEVCTL && !out.events[1].matched);
    assert(out.events[1].detail[0] == '\0');
    report_stats_free(&out);
}

static void test_contract_evaluation_and_rendering(void) {
    char err[256];
    char reason[256];
    report_contract_t c;
    memset(&c, 0, sizeof(c));
    assert(!report_contract_has_rules(&c));
    assert(report_validate_contract(&c, err, sizeof(err)));

    /* Bad arguments */
    c.nexpect_substrs = REPORT_MAX_CONTRACT_RULES + 1U;
    assert(!report_validate_contract(&c, err, sizeof(err)));
    c.nexpect_substrs = 0U;

    c.nforbid_substrs = REPORT_MAX_CONTRACT_RULES + 1U;
    assert(!report_validate_contract(&c, err, sizeof(err)));
    c.nforbid_substrs = 0U;

    c.expect_substrs[0] = "";
    c.nexpect_substrs = 1U;
    assert(!report_validate_contract(&c, err, sizeof(err)));
    c.nexpect_substrs = 0U;

    c.forbid_substrs[0] = "";
    c.nforbid_substrs = 1U;
    assert(!report_validate_contract(&c, err, sizeof(err)));
    c.nforbid_substrs = 0U;

    c.golden_prefix = "demo_client[";
    assert(!report_validate_contract(&c, err, sizeof(err)));
    c.golden_prefix = NULL;

    /* expect-substr + forbid-substr matching and failing */
    memset(&c, 0, sizeof(c));
    c.expect_substrs[0] = "safety=REJECT_CORRUPT";
    c.nexpect_substrs = 1U;
    c.forbid_substrs[0] = "ch0=-";
    c.nforbid_substrs = 1U;
    assert(report_validate_contract(&c, err, sizeof(err)));
    assert(report_contract_has_rules(&c));

    const char *good_out = "demo_client[guarded]: read[0] seq=0 ch0=10\n"
                           "demo_client[guarded]: read[1] safety=REJECT_CORRUPT\n";
    assert(report_evaluate_contract(&c, good_out, strlen(good_out), false,
                                    reason, sizeof(reason)));
    assert(reason[0] == '\0');

    const char *missing_exp = "demo_client[naive]: read[0] seq=0 ch0=10\n";
    assert(!report_evaluate_contract(&c, missing_exp, strlen(missing_exp), false,
                                     reason, sizeof(reason)));
    assert(strncmp(reason, "CONTRACT_VIOLATION:", 19) == 0);

    const char *hit_forbid = "demo_client[guarded]: read[1] safety=REJECT_CORRUPT\n"
                             "demo_client[guarded]: read[2] ch0=-999\n";
    assert(!report_evaluate_contract(&c, hit_forbid, strlen(hit_forbid), false,
                                     reason, sizeof(reason)));
    assert(strncmp(reason, "CONTRACT_VIOLATION:", 19) == 0);

    /* Overflow */
    assert(!report_evaluate_contract(&c, good_out, strlen(good_out), true,
                                     reason, sizeof(reason)));
    assert(strncmp(reason, "CONTRACT_VIOLATION:", 19) == 0);

    /* Golden exact and prefix-filtered */
    memset(&c, 0, sizeof(c));
    const char *golden_exact = "line1\nline2\n";
    c.has_golden = true;
    c.golden_path = "g.txt";
    c.golden_data = golden_exact;
    c.golden_len = strlen(golden_exact);
    assert(report_evaluate_contract(&c, golden_exact, strlen(golden_exact), false,
                                    reason, sizeof(reason)));
    assert(!report_evaluate_contract(&c, "line1\nlineX\n", 12U, false,
                                     reason, sizeof(reason)));
    assert(strncmp(reason, "CONTRACT_VIOLATION:", 19) == 0);

    c.golden_prefix = "DATA:";
    const char *golden_filt = "DATA:1\nDATA:2\n";
    c.golden_data = golden_filt;
    c.golden_len = strlen(golden_filt);
    const char *prefixed_out = "HDR:start\nDATA:1\nINFO:ok\nDATA:2\n";
    assert(report_evaluate_contract(&c, prefixed_out, strlen(prefixed_out), false,
                                    reason, sizeof(reason)));
    const char *prefixed_bad = "HDR:start\nDATA:1\nDATA:3\n";
    assert(!report_evaluate_contract(&c, prefixed_bad, strlen(prefixed_bad), false,
                                     reason, sizeof(reason)));

    /* HTML & JSON rendering + escaping of client text in CONTRACT_VIOLATION */
    memset(&c, 0, sizeof(c));
    c.forbid_substrs[0] = "<script>\"&'";
    c.nforbid_substrs = 1U;
    const char *xss_out = "bad <script>\"&' output\n";
    assert(!report_evaluate_contract(&c, xss_out, strlen(xss_out), false,
                                     reason, sizeof(reason)));
    assert(strncmp(reason, "CONTRACT_VIOLATION:", 19) == 0);

    report_data_t d = make_golden_fixture(NULL, 0U);
    d.passed = false;
    d.fail_reason = reason;
    char *json = report_render_json(&d, NULL);
    assert(json != NULL);
    assert(strstr(json, "CONTRACT_VIOLATION:") != NULL);
    assert(strstr(json, "\\\"&'") != NULL);
    free(json);

    char *html = report_render_html(&d, NULL);
    assert(html != NULL);
    assert(strstr(html, "CONTRACT_VIOLATION:") != NULL);
    assert(strstr(html, "<script>") == NULL);
    assert(strstr(html, "&lt;script&gt;&quot;&amp;&#39;") != NULL);
    free(html);
}

static void test_junit_xml_rendering_and_escaping(void) {
    report_data_t pass_d = make_golden_fixture(NULL, 0U);
    pass_d.passed = true;
    pass_d.fail_reason = NULL;
    size_t xlen = 0U;
    char *xml_pass = report_render_junit_xml(&pass_d, &xlen);
    assert(xml_pass != NULL && xlen == strlen(xml_pass));
    assert_section8_clean(xml_pass);
    assert(strstr(xml_pass, "<testsuites tests=\"1\" failures=\"0\" errors=\"0\">") != NULL);
    assert(strstr(xml_pass, "<failure") == NULL);
    assert(strstr(xml_pass, "verdict=PASS") != NULL);
    free(xml_pass);

    report_data_t fail_d = make_golden_fixture(NULL, 0U);
    fail_d.passed = false;
    fail_d.scenario = "demo<1>&\"'";
    fail_d.fail_reason = "bad <xml> & \"reason\" 'here'";
    char *xml_fail = report_render_junit_xml(&fail_d, NULL);
    assert(xml_fail != NULL);
    assert_section8_clean(xml_fail);
    assert(strstr(xml_fail, "<testsuites tests=\"1\" failures=\"1\" errors=\"0\">") != NULL);
    assert(strstr(xml_fail, "demo&lt;1&gt;&amp;&quot;&apos;") != NULL);
    assert(strstr(xml_fail, "bad &lt;xml&gt; &amp; &quot;reason&quot; &apos;here&apos;") != NULL);
    assert(report_write_junit_xml_file("build/host/tmp_junit_test.xml", &fail_d) == 0);
    (void)remove("build/host/tmp_junit_test.xml");
    free(xml_fail);
}

int main(void) {
    test_golden_files();
    test_fail_banner_and_escaping();
    test_empty_null_and_file_roundtrip();
    test_verdict_evaluation();
    test_stats_roundtrip();
    test_contract_evaluation_and_rendering();
    test_junit_xml_rendering_and_escaping();
    printf("test_report: all tests passed\n");
    return 0;
}

