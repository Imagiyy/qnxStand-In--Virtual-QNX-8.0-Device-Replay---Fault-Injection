/* SPDX-License-Identifier: MIT */
/*
 * report.c - Deterministic HTML + JSON test report generator.
 * Portable C11 (zero QNX headers; configured values only, no measured times).
 */
#include "report.h"
#include "fault_engine.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef struct strbuf {
    char  *data;
    size_t len;
    size_t cap;
    bool   failed;
} strbuf_t;

static void sb_init(strbuf_t *sb) {
    sb->data = NULL;
    sb->len = 0U;
    sb->cap = 0U;
    sb->failed = false;
}

static void sb_free(strbuf_t *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0U;
    sb->cap = 0U;
}

static bool sb_reserve(strbuf_t *sb, size_t extra) {
    if (sb->failed) {
        return false;
    }
    if (extra > SIZE_MAX - sb->len - 1U) {
        sb->failed = true;
        return false;
    }
    size_t need = sb->len + extra + 1U;
    if (need <= sb->cap) {
        return true;
    }
    size_t new_cap = (sb->cap == 0U) ? 1024U : sb->cap;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2U) {
            new_cap = need;
            break;
        }
        new_cap *= 2U;
    }
    char *p = realloc(sb->data, new_cap);
    if (p == NULL) {
        sb->failed = true;
        return false;
    }
    sb->data = p;
    sb->cap = new_cap;
    return true;
}

static void sb_putc(strbuf_t *sb, char c) {
    if (!sb_reserve(sb, 1U)) {
        return;
    }
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
}

static void sb_puts(strbuf_t *sb, const char *s) {
    if (s == NULL || sb->failed) {
        return;
    }
    size_t n = strlen(s);
    if (!sb_reserve(sb, n)) {
        return;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_printf(strbuf_t *sb, const char *fmt, ...) {
    if (sb->failed || fmt == NULL) {
        return;
    }
    va_list ap1;
    va_start(ap1, fmt);
    va_list ap2;
    va_copy(ap2, ap1);

    int need = vsnprintf(NULL, 0U, fmt, ap1);
    va_end(ap1);
    if (need < 0) {
        va_end(ap2);
        sb->failed = true;
        return;
    }
    if (!sb_reserve(sb, (size_t)need)) {
        va_end(ap2);
        return;
    }
    int wrote = vsnprintf(sb->data + sb->len, (size_t)need + 1U, fmt, ap2);
    va_end(ap2);
    if (wrote < 0) {
        sb->failed = true;
        return;
    }
    sb->len += (size_t)need;
}

static void sb_json_str(strbuf_t *sb, const char *s) {
    sb_putc(sb, '"');
    if (s != NULL) {
        for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
            unsigned char c = *p;
            switch (c) {
            case '"':
                sb_puts(sb, "\\\"");
                break;
            case '\\':
                sb_puts(sb, "\\\\");
                break;
            case '\b':
                sb_puts(sb, "\\b");
                break;
            case '\f':
                sb_puts(sb, "\\f");
                break;
            case '\n':
                sb_puts(sb, "\\n");
                break;
            case '\r':
                sb_puts(sb, "\\r");
                break;
            case '\t':
                sb_puts(sb, "\\t");
                break;
            default:
                if (c < 0x20U) {
                    sb_printf(sb, "\\u%04x", (unsigned)c);
                } else {
                    sb_putc(sb, (char)c);
                }
                break;
            }
        }
    }
    sb_putc(sb, '"');
}

static void sb_html_str(strbuf_t *sb, const char *s) {
    if (s == NULL) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        unsigned char c = *p;
        switch (c) {
        case '&':
            sb_puts(sb, "&amp;");
            break;
        case '<':
            sb_puts(sb, "&lt;");
            break;
        case '>':
            sb_puts(sb, "&gt;");
            break;
        case '"':
            sb_puts(sb, "&quot;");
            break;
        case '\'':
            sb_puts(sb, "&#39;");
            break;
        default:
            sb_putc(sb, (char)c);
            break;
        }
    }
}

static void sb_xml_str(strbuf_t *sb, const char *s) {
    if (s == NULL) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        unsigned char c = *p;
        switch (c) {
        case '&':
            sb_puts(sb, "&amp;");
            break;
        case '<':
            sb_puts(sb, "&lt;");
            break;
        case '>':
            sb_puts(sb, "&gt;");
            break;
        case '"':
            sb_puts(sb, "&quot;");
            break;
        case '\'':
            sb_puts(sb, "&apos;");
            break;
        default:
            if (c < 0x20U && c != '\t' && c != '\n' && c != '\r') {
                sb_putc(sb, ' ');
            } else {
                sb_putc(sb, (char)c);
            }
            break;
        }
    }
}

static const char *safe_str(const char *s) {
    return (s != NULL) ? s : "";
}

static const char *safe_detail(const char detail[64]) {
    /* Ensure bounded NUL read even if caller omitted trailing NUL. */
    for (size_t i = 0U; i < 64U; i++) {
        if (detail[i] == '\0') {
            return detail;
        }
    }
    return "";
}

const char *report_op_name(uint8_t op) {
    switch (op) {
    case TRACE_OP_OPEN:
        return "OPEN";
    case TRACE_OP_CLOSE:
        return "CLOSE";
    case TRACE_OP_READ:
        return "READ";
    case TRACE_OP_WRITE:
        return "WRITE";
    case TRACE_OP_DEVCTL:
        return "DEVCTL";
    default:
        return "UNKNOWN";
    }
}

const char *report_fault_action_name(fault_action_t action) {
    switch (action) {
    case FAULT_ACT_NONE:
        return "none";
    case FAULT_ACT_HANG:
        return "hang";
    case FAULT_ACT_ERRNO:
        return "errno";
    case FAULT_ACT_DELAY:
        return "delay";
    case FAULT_ACT_CORRUPT:
        return "corrupt";
    case FAULT_ACT_VANISH:
        return "vanish";
    default:
        return "unknown";
    }
}

static const char *fault_badge_class(fault_action_t action) {
    switch (action) {
    case FAULT_ACT_HANG:
        return "badge badge-hang";
    case FAULT_ACT_ERRNO:
        return "badge badge-errno";
    case FAULT_ACT_DELAY:
        return "badge badge-delay";
    case FAULT_ACT_CORRUPT:
        return "badge badge-corrupt";
    case FAULT_ACT_VANISH:
        return "badge badge-vanish";
    default:
        return "badge badge-none";
    }
}

char *report_render_json(const report_data_t *data, size_t *out_len) {
    if (data == NULL) {
        return NULL;
    }

    strbuf_t sb;
    sb_init(&sb);

    const char *verdict = data->passed ? "PASS" : "FAIL";
    const char *exit_mode =
        (data->expect.exit_mode == FAULT_EXIT_NONZERO) ? "nonzero" : "exact";

    sb_puts(&sb, "{\n");
    sb_puts(&sb, "  \"schema\": \"standin.report.v1\",\n");
    sb_printf(&sb, "  \"verdict\": \"%s\",\n", verdict);
    sb_printf(&sb, "  \"passed\": %s,\n", data->passed ? "true" : "false");

    sb_puts(&sb, "  \"scenario\": ");
    sb_json_str(&sb, safe_str(data->scenario));
    sb_puts(&sb, ",\n  \"trace\": ");
    sb_json_str(&sb, safe_str(data->trace_path));
    sb_puts(&sb, ",\n  \"faults\": ");
    sb_json_str(&sb, safe_str(data->faults_path));
    sb_puts(&sb, ",\n  \"mount\": ");
    sb_json_str(&sb, safe_str(data->mount_path));
    sb_puts(&sb, ",\n  \"command\": ");
    sb_json_str(&sb, safe_str(data->command));
    sb_puts(&sb, ",\n  \"fail_reason\": ");
    sb_json_str(&sb, safe_str(data->fail_reason));
    sb_puts(&sb, ",\n");

    sb_puts(&sb, "  \"configured\": {\n");
    sb_printf(&sb, "    \"timeout_s\": %lu\n",
              (unsigned long)data->configured_timeout_s);
    sb_puts(&sb, "  },\n");

    sb_puts(&sb, "  \"expect\": {\n");
    sb_printf(&sb, "    \"present\": %s,\n", data->has_expect ? "true" : "false");
    sb_printf(&sb, "    \"client_exit\": \"%s\",\n", exit_mode);
    sb_printf(&sb, "    \"client_exit_code\": %d,\n", data->expect.exit_code);
    sb_printf(&sb, "    \"max_mismatches\": %lu,\n",
              (unsigned long)data->expect.max_mismatches);
    sb_printf(&sb, "    \"require_unblock\": %s\n",
              data->expect.require_unblock ? "true" : "false");
    sb_puts(&sb, "  },\n");

    sb_puts(&sb, "  \"client\": {\n");
    sb_printf(&sb, "    \"exit_code\": %d,\n", data->client_exit_code);
    sb_printf(&sb, "    \"timed_out\": %s\n",
              data->client_timed_out ? "true" : "false");
    sb_puts(&sb, "  },\n");

    const report_counters_t *c = &data->counters;
    sb_puts(&sb, "  \"summary\": {\n");
    sb_printf(&sb, "    \"requests_served\": %llu,\n",
              (unsigned long long)c->requests_served);
    sb_printf(&sb, "    \"open_ops\": %llu,\n",
              (unsigned long long)c->open_ops);
    sb_printf(&sb, "    \"close_ops\": %llu,\n",
              (unsigned long long)c->close_ops);
    sb_printf(&sb, "    \"read_ops\": %llu,\n",
              (unsigned long long)c->read_ops);
    sb_printf(&sb, "    \"write_ops\": %llu,\n",
              (unsigned long long)c->write_ops);
    sb_printf(&sb, "    \"devctl_ops\": %llu,\n",
              (unsigned long long)c->devctl_ops);
    sb_printf(&sb, "    \"mismatches\": %llu,\n",
              (unsigned long long)c->mismatches);
    sb_printf(&sb, "    \"faults_injected\": %llu,\n",
              (unsigned long long)c->faults_injected);
    sb_puts(&sb, "    \"faults_by_action\": {\n");
    sb_printf(&sb, "      \"hang\": %llu,\n",
              (unsigned long long)c->faults_hang);
    sb_printf(&sb, "      \"errno\": %llu,\n",
              (unsigned long long)c->faults_errno);
    sb_printf(&sb, "      \"delay\": %llu,\n",
              (unsigned long long)c->faults_delay);
    sb_printf(&sb, "      \"corrupt\": %llu,\n",
              (unsigned long long)c->faults_corrupt);
    sb_printf(&sb, "      \"vanish\": %llu\n",
              (unsigned long long)c->faults_vanish);
    sb_puts(&sb, "    },\n");
    sb_printf(&sb, "    \"delays_armed\": %llu,\n",
              (unsigned long long)c->delays_armed);
    sb_printf(&sb, "    \"unblocks\": %llu,\n",
              (unsigned long long)c->unblocks);
    sb_printf(&sb, "    \"drained\": %llu,\n",
              (unsigned long long)c->drained);
    sb_printf(&sb, "    \"stale_pulses\": %llu,\n",
              (unsigned long long)c->stale_pulses);
    sb_printf(&sb, "    \"vanishes\": %llu,\n",
              (unsigned long long)c->vanishes);
    sb_printf(&sb, "    \"recoveries\": %llu\n",
              (unsigned long long)c->recoveries);
    sb_puts(&sb, "  },\n");

    const report_qnx_api_counts_t *q = &data->qnx_api;
    sb_puts(&sb, "  \"qnx_api_counts\": {\n");
    sb_printf(&sb, "    \"io_open\": %llu,\n",
              (unsigned long long)q->io_open);
    sb_printf(&sb, "    \"io_close_ocb\": %llu,\n",
              (unsigned long long)q->io_close_ocb);
    sb_printf(&sb, "    \"io_read\": %llu,\n",
              (unsigned long long)q->io_read);
    sb_printf(&sb, "    \"io_write\": %llu,\n",
              (unsigned long long)q->io_write);
    sb_printf(&sb, "    \"io_devctl\": %llu,\n",
              (unsigned long long)q->io_devctl);
    sb_printf(&sb, "    \"io_unblock\": %llu,\n",
              (unsigned long long)q->io_unblock);
    sb_printf(&sb, "    \"msg_reply\": %llu,\n",
              (unsigned long long)q->msg_reply);
    sb_printf(&sb, "    \"msg_error\": %llu,\n",
              (unsigned long long)q->msg_error);
    sb_printf(&sb, "    \"sigev_pulse\": %llu,\n",
              (unsigned long long)q->sigev_pulse);
    sb_printf(&sb, "    \"resmgr_attach\": %llu,\n",
              (unsigned long long)q->resmgr_attach);
    sb_printf(&sb, "    \"resmgr_detach\": %llu\n",
              (unsigned long long)q->resmgr_detach);
    sb_puts(&sb, "  },\n");

    sb_puts(&sb, "  \"timeline\": [");
    if (data->events != NULL && data->nevents > 0U) {
        sb_putc(&sb, '\n');
        for (size_t i = 0U; i < data->nevents; i++) {
            const report_event_t *ev = &data->events[i];
            sb_puts(&sb, "    {\n");
            sb_printf(&sb, "      \"seq\": %lu,\n", (unsigned long)ev->seq);
            sb_printf(&sb, "      \"ocb\": %lu,\n", (unsigned long)ev->ocb_id);
            sb_puts(&sb, "      \"op\": ");
            sb_json_str(&sb, report_op_name(ev->op));
            sb_printf(&sb, ",\n      \"dcmd\": \"0x%08x\",\n",
                      (unsigned)ev->dcmd);
            sb_printf(&sb, "      \"ret\": %ld,\n", (long)ev->ret);
            sb_printf(&sb, "      \"err\": %ld,\n", (long)ev->err);
            sb_printf(&sb, "      \"matched\": %s,\n",
                      ev->matched ? "true" : "false");
            sb_puts(&sb, "      \"fault\": ");
            sb_json_str(&sb, report_fault_action_name(ev->fault_action));
            sb_printf(&sb, ",\n      \"rule_line\": %lu,\n",
                      (unsigned long)ev->rule_line);
            sb_printf(&sb, "      \"configured_ms\": %lu,\n",
                      (unsigned long)ev->configured_ms);
            sb_puts(&sb, "      \"detail\": ");
            sb_json_str(&sb, safe_detail(ev->detail));
            sb_puts(&sb, "\n    }");
            sb_puts(&sb, (i + 1U < data->nevents) ? ",\n" : "\n");
        }
        sb_puts(&sb, "  ");
    }
    sb_puts(&sb, "]\n}\n");

    if (sb.failed) {
        sb_free(&sb);
        return NULL;
    }
    if (out_len != NULL) {
        *out_len = sb.len;
    }
    return sb.data;
}

static void html_kv_row(strbuf_t *sb, const char *label, const char *val) {
    sb_puts(sb, "<tr><th>");
    sb_html_str(sb, label);
    sb_puts(sb, "</th><td><code>");
    sb_html_str(sb, val);
    sb_puts(sb, "</code></td></tr>\n");
}

static void html_stat_card(strbuf_t *sb, const char *label, uint64_t value) {
    sb_puts(sb, "<div class=\"card\"><div class=\"card-label\">");
    sb_html_str(sb, label);
    sb_printf(sb, "</div><div class=\"card-val\">%llu</div></div>\n",
              (unsigned long long)value);
}

static void html_api_row(strbuf_t *sb, const char *api_name, uint64_t count) {
    sb_puts(sb, "<tr><td><code>");
    sb_html_str(sb, api_name);
    sb_printf(sb, "</code></td><td class=\"num\">%llu</td></tr>\n",
              (unsigned long long)count);
}

static void html_write_fault_cell(strbuf_t *sb, const report_event_t *ev) {
    if (!ev->matched) {
        sb_puts(sb, "<span class=\"badge badge-mismatch\">MISMATCH</span> ");
    }
    if (ev->fault_action == FAULT_ACT_NONE) {
        if (ev->matched) {
            sb_puts(sb, "<span class=\"badge badge-none\">OK</span>");
        }
        return;
    }
    sb_printf(sb, "<span class=\"%s\">FAULT: %s",
              fault_badge_class(ev->fault_action),
              report_fault_action_name(ev->fault_action));
    if (ev->configured_ms > 0U) {
        sb_printf(sb, " (configured %lu ms)", (unsigned long)ev->configured_ms);
    }
    sb_puts(sb, "</span>");
}

char *report_render_html(const report_data_t *data, size_t *out_len) {
    if (data == NULL) {
        return NULL;
    }

    strbuf_t sb;
    sb_init(&sb);

    const char *verdict = data->passed ? "PASS" : "FAIL";
    const char *banner_cls = data->passed ? "banner pass" : "banner fail";
    const char *scenario = safe_str(data->scenario);
    const char *scen_display = (scenario[0] != '\0') ? scenario : "(unnamed)";

    sb_puts(&sb,
            "<!DOCTYPE html>\n"
            "<html lang=\"en\">\n"
            "<head>\n"
            "<meta charset=\"utf-8\">\n"
            "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
            "<title>Stand-In Report - ");
    sb_html_str(&sb, verdict);
    sb_puts(&sb, " - ");
    sb_html_str(&sb, scen_display);
    sb_puts(&sb,
            "</title>\n"
            "<style>\n"
            "body{font-family:system-ui,-apple-system,sans-serif;margin:0;padding:24px;"
            "background:#0f172a;color:#e2e8f0;line-height:1.45;}\n"
            ".wrap{max-width:1120px;margin:0 auto;}\n"
            ".banner{border-radius:10px;padding:18px 22px;margin-bottom:20px;color:#fff;}\n"
            ".banner.pass{background:#166534;border:1px solid #22c55e;}\n"
            ".banner.fail{background:#991b1b;border:1px solid #ef4444;}\n"
            ".verdict{display:inline-block;font-weight:700;font-size:14px;padding:3px 10px;"
            "border-radius:999px;background:rgba(0,0,0,0.28);letter-spacing:0.06em;}\n"
            "h1{margin:8px 0 4px;font-size:22px;}\n"
            "h2{font-size:16px;margin:22px 0 10px;color:#93c5fd;border-bottom:1px solid #334155;"
            "padding-bottom:6px;}\n"
            ".sub{margin:4px 0 0;opacity:0.92;font-size:14px;}\n"
            ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));"
            "gap:10px;margin-bottom:16px;}\n"
            ".card{background:#1e293b;border:1px solid #334155;border-radius:8px;padding:10px 12px;}\n"
            ".card-label{font-size:12px;color:#94a3b8;text-transform:uppercase;}\n"
            ".card-val{font-size:20px;font-weight:700;color:#f8fafc;margin-top:2px;}\n"
            "table{width:100%;border-collapse:collapse;background:#1e293b;border-radius:8px;"
            "overflow:hidden;border:1px solid #334155;font-size:13px;}\n"
            "th,td{padding:8px 10px;border-bottom:1px solid #334155;text-align:left;vertical-align:top;}\n"
            "th{background:#0f172a;color:#cbd5e1;font-weight:600;}\n"
            "td.num{text-align:right;font-variant-numeric:tabular-nums;}\n"
            "code{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:12px;"
            "color:#e2e8f0;word-break:break-word;}\n"
            ".badge{display:inline-block;padding:2px 8px;border-radius:999px;font-size:11px;"
            "font-weight:600;text-transform:uppercase;}\n"
            ".badge-none{background:#334155;color:#cbd5e1;}\n"
            ".badge-hang{background:#7f1d1d;color:#fecaca;border:1px solid #ef4444;}\n"
            ".badge-errno{background:#7c2d12;color:#fed7aa;border:1px solid #f97316;}\n"
            ".badge-delay{background:#713f12;color:#fef08a;border:1px solid #eab308;}\n"
            ".badge-corrupt{background:#581c87;color:#e9d5ff;border:1px solid #a855f7;}\n"
            ".badge-vanish{background:#831843;color:#fbcfe8;border:1px solid #ec4899;}\n"
            ".badge-mismatch{background:#991b1b;color:#fee2e2;border:1px solid #f87171;}\n"
            ".note{margin-top:18px;font-size:12px;color:#94a3b8;}\n"
            "</style>\n"
            "</head>\n"
            "<body>\n"
            "<div class=\"wrap\">\n");

    sb_printf(&sb, "<div class=\"%s\">\n", banner_cls);
    sb_puts(&sb, "<span class=\"verdict\">");
    sb_html_str(&sb, verdict);
    sb_puts(&sb, "</span>\n<h1>");
    sb_html_str(&sb, scen_display);
    sb_puts(&sb, "</h1>\n");
    if (data->fail_reason != NULL && data->fail_reason[0] != '\0') {
        sb_puts(&sb, "<p class=\"sub\">Reason: ");
        sb_html_str(&sb, data->fail_reason);
        sb_puts(&sb, "</p>\n");
    }
    sb_puts(&sb, "</div>\n");

    sb_puts(&sb, "<h2>Scenario Configuration</h2>\n<table>\n");
    html_kv_row(&sb, "Scenario", scen_display);
    html_kv_row(&sb, "Trace File", safe_str(data->trace_path));
    html_kv_row(&sb, "Fault Spec", safe_str(data->faults_path));
    html_kv_row(&sb, "Mount Path", safe_str(data->mount_path));
    html_kv_row(&sb, "Command", safe_str(data->command));
    sb_printf(&sb,
              "<tr><th>Configured Timeout</th><td><code>%lu s</code></td></tr>\n",
              (unsigned long)data->configured_timeout_s);
    sb_printf(&sb,
              "<tr><th>Client Exit</th><td><code>%d%s</code></td></tr>\n",
              data->client_exit_code,
              data->client_timed_out ? " (watchdog timeout reached)" : "");
    if (data->has_expect) {
        const char *exp_exit =
            (data->expect.exit_mode == FAULT_EXIT_NONZERO) ? "nonzero" : "exact";
        sb_printf(&sb,
                  "<tr><th>Expect Rule</th><td><code>exit=%s (%d), "
                  "max_mismatches=%lu, require_unblock=%s</code></td></tr>\n",
                  exp_exit, data->expect.exit_code,
                  (unsigned long)data->expect.max_mismatches,
                  data->expect.require_unblock ? "true" : "false");
    }
    sb_puts(&sb, "</table>\n");

    const report_counters_t *c = &data->counters;
    sb_puts(&sb, "<h2>Summary Counters</h2>\n<div class=\"grid\">\n");
    html_stat_card(&sb, "Requests Served", c->requests_served);
    html_stat_card(&sb, "Mismatches", c->mismatches);
    html_stat_card(&sb, "Faults Injected", c->faults_injected);
    html_stat_card(&sb, "Delays Armed", c->delays_armed);
    html_stat_card(&sb, "Unblocks", c->unblocks);
    html_stat_card(&sb, "Drained", c->drained);
    html_stat_card(&sb, "Stale Pulses", c->stale_pulses);
    html_stat_card(&sb, "Vanishes", c->vanishes);
    html_stat_card(&sb, "Recoveries", c->recoveries);
    sb_puts(&sb, "</div>\n");

    sb_puts(&sb,
            "<table>\n"
            "<tr><th>Fault Action</th><th class=\"num\">Count</th>"
            "<th>Operation</th><th class=\"num\">Count</th></tr>\n");
    sb_printf(&sb,
              "<tr><td><span class=\"badge badge-hang\">hang</span></td>"
              "<td class=\"num\">%llu</td><td>OPEN</td><td class=\"num\">%llu</td></tr>\n",
              (unsigned long long)c->faults_hang,
              (unsigned long long)c->open_ops);
    sb_printf(&sb,
              "<tr><td><span class=\"badge badge-errno\">errno</span></td>"
              "<td class=\"num\">%llu</td><td>CLOSE</td><td class=\"num\">%llu</td></tr>\n",
              (unsigned long long)c->faults_errno,
              (unsigned long long)c->close_ops);
    sb_printf(&sb,
              "<tr><td><span class=\"badge badge-delay\">delay</span></td>"
              "<td class=\"num\">%llu</td><td>READ</td><td class=\"num\">%llu</td></tr>\n",
              (unsigned long long)c->faults_delay,
              (unsigned long long)c->read_ops);
    sb_printf(&sb,
              "<tr><td><span class=\"badge badge-corrupt\">corrupt</span></td>"
              "<td class=\"num\">%llu</td><td>WRITE</td><td class=\"num\">%llu</td></tr>\n",
              (unsigned long long)c->faults_corrupt,
              (unsigned long long)c->write_ops);
    sb_printf(&sb,
              "<tr><td><span class=\"badge badge-vanish\">vanish</span></td>"
              "<td class=\"num\">%llu</td><td>DEVCTL</td><td class=\"num\">%llu</td></tr>\n",
              (unsigned long long)c->faults_vanish,
              (unsigned long long)c->devctl_ops);
    sb_puts(&sb, "</table>\n");

    const report_qnx_api_counts_t *q = &data->qnx_api;
    sb_puts(&sb,
            "<h2>QNX API Usage Counts</h2>\n<table>\n"
            "<tr><th>QNX Handler / Call</th><th class=\"num\">Count</th></tr>\n");
    html_api_row(&sb, "io_open", q->io_open);
    html_api_row(&sb, "io_close_ocb", q->io_close_ocb);
    html_api_row(&sb, "io_read", q->io_read);
    html_api_row(&sb, "io_write", q->io_write);
    html_api_row(&sb, "io_devctl", q->io_devctl);
    html_api_row(&sb, "io_unblock", q->io_unblock);
    html_api_row(&sb, "MsgReply", q->msg_reply);
    html_api_row(&sb, "MsgError", q->msg_error);
    html_api_row(&sb, "SIGEV_PULSE", q->sigev_pulse);
    html_api_row(&sb, "resmgr_attach", q->resmgr_attach);
    html_api_row(&sb, "resmgr_detach", q->resmgr_detach);
    sb_puts(&sb, "</table>\n");

    sb_puts(&sb,
            "<h2>Request Timeline</h2>\n<table>\n"
            "<tr><th>Seq</th><th>OCB</th><th>Op</th><th>DCMD / Arg</th>"
            "<th class=\"num\">Ret</th><th class=\"num\">Err</th>"
            "<th>Badge</th><th class=\"num\">Rule Line</th><th>Detail</th></tr>\n");
    if (data->events == NULL || data->nevents == 0U) {
        sb_puts(&sb, "<tr><td colspan=\"9\">No request events recorded.</td></tr>\n");
    } else {
        for (size_t i = 0U; i < data->nevents; i++) {
            const report_event_t *ev = &data->events[i];
            sb_printf(&sb,
                      "<tr><td class=\"num\">%lu</td><td class=\"num\">%lu</td>"
                      "<td><code>",
                      (unsigned long)ev->seq, (unsigned long)ev->ocb_id);
            sb_html_str(&sb, report_op_name(ev->op));
            sb_printf(&sb,
                      "</code></td><td><code>0x%08x</code></td>"
                      "<td class=\"num\">%ld</td><td class=\"num\">%ld</td><td>",
                      (unsigned)ev->dcmd, (long)ev->ret, (long)ev->err);
            html_write_fault_cell(&sb, ev);
            sb_printf(&sb, "</td><td class=\"num\">%lu</td><td><code>",
                      (unsigned long)ev->rule_line);
            sb_html_str(&sb, safe_detail(ev->detail));
            sb_puts(&sb, "</code></td></tr>\n");
        }
    }
    sb_puts(&sb, "</table>\n");

    sb_puts(&sb,
            "<p class=\"note\">Deterministic Stand-In test summary. Any ms or s "
            "numbers shown represent configured rule or watchdog parameters only.</p>\n"
            "</div>\n</body>\n</html>\n");

    if (sb.failed) {
        sb_free(&sb);
        return NULL;
    }
    if (out_len != NULL) {
        *out_len = sb.len;
    }
    return sb.data;
}

static int write_rendered(FILE *fp, char *buf, size_t len) {
    if (fp == NULL || buf == NULL) {
        free(buf);
        return -1;
    }
    size_t wrote = fwrite(buf, 1U, len, fp);
    int ferr = ferror(fp);
    free(buf);
    return (wrote == len && ferr == 0) ? 0 : -1;
}

static int write_rendered_file(const char *path, char *buf, size_t len) {
    if (path == NULL || buf == NULL) {
        free(buf);
        return -1;
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        free(buf);
        return -1;
    }
    int rc = write_rendered(fp, buf, len);
    if (fclose(fp) != 0) {
        rc = -1;
    }
    return rc;
}

int report_write_json(FILE *fp, const report_data_t *data) {
    size_t len = 0U;
    char *buf = report_render_json(data, &len);
    return write_rendered(fp, buf, len);
}

int report_write_html(FILE *fp, const report_data_t *data) {
    size_t len = 0U;
    char *buf = report_render_html(data, &len);
    return write_rendered(fp, buf, len);
}

int report_write_json_file(const char *path, const report_data_t *data) {
    size_t len = 0U;
    char *buf = report_render_json(data, &len);
    return write_rendered_file(path, buf, len);
}

int report_write_html_file(const char *path, const report_data_t *data) {
    size_t len = 0U;
    char *buf = report_render_html(data, &len);
    return write_rendered_file(path, buf, len);
}

char *report_render_junit_xml(const report_data_t *data, size_t *out_len) {
    if (data == NULL) {
        return NULL;
    }
    strbuf_t sb;
    sb_init(&sb);

    const char *scenario =
        (data->scenario != NULL && data->scenario[0] != '\0')
            ? data->scenario
            : "standin";
    int failures = data->passed ? 0 : 1;

    sb_puts(&sb, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    sb_printf(&sb, "<testsuites tests=\"1\" failures=\"%d\" errors=\"0\">\n",
              failures);
    sb_puts(&sb, "  <testsuite name=\"");
    sb_xml_str(&sb, scenario);
    sb_printf(&sb, "\" tests=\"1\" failures=\"%d\" errors=\"0\">\n",
              failures);
    sb_puts(&sb, "    <testcase classname=\"standin\" name=\"");
    sb_xml_str(&sb, scenario);
    sb_puts(&sb, "\">\n");

    if (!data->passed) {
        const char *reason =
            (data->fail_reason != NULL && data->fail_reason[0] != '\0')
                ? data->fail_reason
                : "scenario failed";
        sb_puts(&sb, "      <failure message=\"");
        sb_xml_str(&sb, reason);
        sb_puts(&sb, "\" type=\"StandInFailure\">");
        sb_xml_str(&sb, reason);
        sb_puts(&sb, "\ncommand: ");
        sb_xml_str(&sb, safe_str(data->command));
        sb_printf(&sb, "\nclient_exit: %d\nmismatches: %llu\nunblocks: %llu\n"
                  "drained: %llu\nfaults_injected: %llu",
                  data->client_exit_code,
                  (unsigned long long)data->counters.mismatches,
                  (unsigned long long)data->counters.unblocks,
                  (unsigned long long)data->counters.drained,
                  (unsigned long long)data->counters.faults_injected);
        sb_puts(&sb, "</failure>\n");
    }

    sb_puts(&sb, "      <system-out>");
    sb_printf(&sb,
              "verdict=%s requests_served=%llu mismatches=%llu "
              "faults_injected=%llu unblocks=%llu drained=%llu "
              "vanishes=%llu recoveries=%llu",
              data->passed ? "PASS" : "FAIL",
              (unsigned long long)data->counters.requests_served,
              (unsigned long long)data->counters.mismatches,
              (unsigned long long)data->counters.faults_injected,
              (unsigned long long)data->counters.unblocks,
              (unsigned long long)data->counters.drained,
              (unsigned long long)data->counters.vanishes,
              (unsigned long long)data->counters.recoveries);
    sb_puts(&sb, "</system-out>\n");
    sb_puts(&sb, "    </testcase>\n  </testsuite>\n</testsuites>\n");

    if (sb.failed) {
        sb_free(&sb);
        return NULL;
    }
    if (out_len != NULL) {
        *out_len = sb.len;
    }
    return sb.data;
}

int report_write_junit_xml(FILE *fp, const report_data_t *data) {
    size_t len = 0U;
    char *buf = report_render_junit_xml(data, &len);
    return write_rendered(fp, buf, len);
}

int report_write_junit_xml_file(const char *path, const report_data_t *data) {
    size_t len = 0U;
    char *buf = report_render_junit_xml(data, &len);
    return write_rendered_file(path, buf, len);
}

static void append_reason(strbuf_t *sb, const char *fmt, ...) {
    if (sb->len > 0U) {
        sb_puts(sb, "; ");
    }
    va_list ap1;
    va_start(ap1, fmt);
    va_list ap2;
    va_copy(ap2, ap1);
    int need = vsnprintf(NULL, 0U, fmt, ap1);
    va_end(ap1);
    if (need < 0) {
        va_end(ap2);
        sb->failed = true;
        return;
    }
    if (!sb_reserve(sb, (size_t)need)) {
        va_end(ap2);
        return;
    }
    (void)vsnprintf(sb->data + sb->len, (size_t)need + 1U, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)need;
}

bool report_evaluate_verdict(const fault_cfg_t *fcfg,
                             int client_exit_code,
                             bool client_timed_out,
                             const char *watchdog_sig,
                             uint64_t mismatches,
                             uint64_t unblocks,
                             uint64_t pending_remaining,
                             char *reason_buf,
                             size_t reason_cap) {
    if (reason_buf != NULL && reason_cap > 0U) {
        reason_buf[0] = '\0';
    }
    if (fcfg == NULL) {
        if (reason_buf != NULL && reason_cap > 0U) {
            snprintf(reason_buf, reason_cap, "missing fault config");
        }
        return false;
    }

    uint32_t mm32 = (mismatches > (uint64_t)UINT32_MAX)
                        ? UINT32_MAX
                        : (uint32_t)mismatches;
    uint32_t ub32 = (unblocks > (uint64_t)UINT32_MAX)
                        ? UINT32_MAX
                        : (uint32_t)unblocks;
    bool expect_ok = fault_engine_eval_expect(fcfg, client_exit_code, mm32, ub32);

    strbuf_t sb;
    sb_init(&sb);

    if (client_timed_out) {
        if (watchdog_sig != NULL && watchdog_sig[0] != '\0') {
            append_reason(&sb, "watchdog timeout reached (%s)", watchdog_sig);
        } else {
            append_reason(&sb, "watchdog timeout reached");
        }
    } else if (fcfg->expect.exit_mode == FAULT_EXIT_NONZERO) {
        if (client_exit_code == 0) {
            append_reason(&sb, "client exited 0 (expected nonzero)");
        }
    } else if (client_exit_code != fcfg->expect.exit_code) {
        append_reason(&sb, "client exit %d != expected %d",
                      client_exit_code, fcfg->expect.exit_code);
    }

    if (mismatches > (uint64_t)fcfg->expect.max_mismatches) {
        append_reason(&sb, "mismatches %llu > max_mismatches %lu",
                      (unsigned long long)mismatches,
                      (unsigned long)fcfg->expect.max_mismatches);
    }
    if (fcfg->expect.require_unblock && unblocks == 0ULL) {
        append_reason(&sb, "require_unblock=true but unblocks=0");
    }
    if (pending_remaining > 0ULL) {
        append_reason(&sb, "%llu parked rcvids remained after shutdown",
                      (unsigned long long)pending_remaining);
    }

    bool passed = !client_timed_out && expect_ok && (pending_remaining == 0ULL);
    if (!passed && sb.len == 0U) {
        append_reason(&sb, "expectation check failed");
    }

    if (reason_buf != NULL && reason_cap > 0U) {
        if (sb.data != NULL) {
            snprintf(reason_buf, reason_cap, "%s", sb.data);
        } else {
            reason_buf[0] = '\0';
        }
    }
    sb_free(&sb);
    return passed;
}

typedef struct stats_field_desc {
    const char *key;
    size_t      offset;
} stats_field_desc_t;

static const stats_field_desc_t k_stats_fields[] = {
    {"requests_served",   offsetof(report_stats_t, counters.requests_served)},
    {"open_ops",          offsetof(report_stats_t, counters.open_ops)},
    {"close_ops",         offsetof(report_stats_t, counters.close_ops)},
    {"read_ops",          offsetof(report_stats_t, counters.read_ops)},
    {"write_ops",         offsetof(report_stats_t, counters.write_ops)},
    {"devctl_ops",        offsetof(report_stats_t, counters.devctl_ops)},
    {"mismatches",        offsetof(report_stats_t, counters.mismatches)},
    {"faults_injected",   offsetof(report_stats_t, counters.faults_injected)},
    {"faults_hang",       offsetof(report_stats_t, counters.faults_hang)},
    {"faults_errno",      offsetof(report_stats_t, counters.faults_errno)},
    {"faults_delay",      offsetof(report_stats_t, counters.faults_delay)},
    {"faults_corrupt",    offsetof(report_stats_t, counters.faults_corrupt)},
    {"faults_vanish",     offsetof(report_stats_t, counters.faults_vanish)},
    {"delays_armed",      offsetof(report_stats_t, counters.delays_armed)},
    {"unblocks",          offsetof(report_stats_t, counters.unblocks)},
    {"drained",           offsetof(report_stats_t, counters.drained)},
    {"stale_pulses",      offsetof(report_stats_t, counters.stale_pulses)},
    {"vanishes",          offsetof(report_stats_t, counters.vanishes)},
    {"recoveries",        offsetof(report_stats_t, counters.recoveries)},
    {"api_io_open",       offsetof(report_stats_t, qnx_api.io_open)},
    {"api_io_close_ocb",  offsetof(report_stats_t, qnx_api.io_close_ocb)},
    {"api_io_read",       offsetof(report_stats_t, qnx_api.io_read)},
    {"api_io_write",      offsetof(report_stats_t, qnx_api.io_write)},
    {"api_io_devctl",     offsetof(report_stats_t, qnx_api.io_devctl)},
    {"api_io_unblock",    offsetof(report_stats_t, qnx_api.io_unblock)},
    {"api_msg_reply",     offsetof(report_stats_t, qnx_api.msg_reply)},
    {"api_msg_error",     offsetof(report_stats_t, qnx_api.msg_error)},
    {"api_sigev_pulse",   offsetof(report_stats_t, qnx_api.sigev_pulse)},
    {"api_resmgr_attach", offsetof(report_stats_t, qnx_api.resmgr_attach)},
    {"api_resmgr_detach", offsetof(report_stats_t, qnx_api.resmgr_detach)},
    {"pending_remaining", offsetof(report_stats_t, pending_remaining)}
};

static void write_sanitized_detail(FILE *fp, const char detail[64]) {
    const char *s = safe_detail(detail);
    for (size_t i = 0U; s[i] != '\0' && i < 64U; i++) {
        char ch = s[i];
        if (ch == '\n' || ch == '\r' || ch == '|') {
            ch = ' ';
        }
        fputc(ch, fp);
    }
}

int report_write_stats_file(const char *path, const report_stats_t *st) {
    if (path == NULL || st == NULL) {
        return -1;
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return -1;
    }

    fprintf(fp, "version=1\n");
    for (size_t i = 0U; i < sizeof(k_stats_fields) / sizeof(k_stats_fields[0]); i++) {
        uint64_t val = 0ULL;
        memcpy(&val, (const char *)st + k_stats_fields[i].offset, sizeof(val));
        fprintf(fp, "%s=%llu\n",
                k_stats_fields[i].key, (unsigned long long)val);
    }

    for (size_t i = 0U; i < st->nevents && st->events != NULL; i++) {
        const report_event_t *ev = &st->events[i];
        fprintf(fp, "event=%lu|%lu|%u|%08x|%ld|%ld|%d|%d|%lu|%lu|",
                (unsigned long)ev->seq,
                (unsigned long)ev->ocb_id,
                (unsigned)ev->op,
                (unsigned)ev->dcmd,
                (long)ev->ret,
                (long)ev->err,
                ev->matched ? 1 : 0,
                (int)ev->fault_action,
                (unsigned long)ev->rule_line,
                (unsigned long)ev->configured_ms);
        write_sanitized_detail(fp, ev->detail);
        fputc('\n', fp);
    }

    int err = ferror(fp);
    if (fclose(fp) != 0 || err != 0) {
        return -1;
    }
    return 0;
}

static bool parse_u64_exact(const char *s, uint64_t *out) {
    if (s == NULL || *s == '\0') {
        return false;
    }
    char *endp = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &endp, 10);
    if (errno != 0 || endp == s || *endp != '\0') {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

static int parse_event_line(const char *s, report_event_t *ev) {
    memset(ev, 0, sizeof(*ev));
    unsigned long seq = 0UL, ocb = 0UL, rline = 0UL, cfg_ms = 0UL;
    unsigned op = 0U, dcmd = 0U;
    long ret = 0L, err = 0L;
    int matched = 0, act = 0;
    int consumed = 0;
    int n = sscanf(s, "%lu|%lu|%u|%x|%ld|%ld|%d|%d|%lu|%lu|%n",
                   &seq, &ocb, &op, &dcmd, &ret, &err,
                   &matched, &act, &rline, &cfg_ms, &consumed);
    if (n < 10 || consumed <= 0) {
        return -1;
    }
    ev->seq = (uint32_t)seq;
    ev->ocb_id = (uint32_t)ocb;
    ev->op = (uint8_t)op;
    ev->dcmd = (uint32_t)dcmd;
    ev->ret = (int32_t)ret;
    ev->err = (int32_t)err;
    ev->matched = (matched != 0);
    ev->fault_action = (fault_action_t)act;
    ev->rule_line = (uint32_t)rline;
    ev->configured_ms = (uint32_t)cfg_ms;
    snprintf(ev->detail, sizeof(ev->detail), "%s", s + consumed);
    return 0;
}

int report_read_stats_file(const char *path, report_stats_t *out) {
    if (path == NULL || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return -1;
    }

    char line[512];
    bool saw_version = false;
    size_t cap = 0U;
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0U && (line[len - 1U] == '\n' || line[len - 1U] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0U) {
            continue;
        }
        char *eq = strchr(line, '=');
        if (eq == NULL) {
            fclose(fp);
            report_stats_free(out);
            return -1;
        }
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;

        if (strcmp(k, "version") == 0) {
            if (strcmp(v, "1") != 0) {
                fclose(fp);
                report_stats_free(out);
                return -1;
            }
            saw_version = true;
            continue;
        }
        if (strcmp(k, "event") == 0) {
            report_event_t ev;
            if (parse_event_line(v, &ev) != 0) {
                fclose(fp);
                report_stats_free(out);
                return -1;
            }
            if (out->nevents == cap) {
                size_t new_cap = (cap == 0U) ? 16U : (cap * 2U);
                report_event_t *np = realloc(out->events,
                                             new_cap * sizeof(*np));
                if (np == NULL) {
                    fclose(fp);
                    report_stats_free(out);
                    return -1;
                }
                out->events = np;
                cap = new_cap;
            }
            out->events[out->nevents++] = ev;
            continue;
        }

        for (size_t i = 0U;
             i < sizeof(k_stats_fields) / sizeof(k_stats_fields[0]); i++) {
            if (strcmp(k, k_stats_fields[i].key) == 0) {
                uint64_t val = 0ULL;
                if (!parse_u64_exact(v, &val)) {
                    fclose(fp);
                    report_stats_free(out);
                    return -1;
                }
                memcpy((char *)out + k_stats_fields[i].offset, &val,
                       sizeof(val));
                break;
            }
        }
    }

    fclose(fp);
    if (!saw_version) {
        report_stats_free(out);
        return -1;
    }
    return 0;
}

void report_stats_free(report_stats_t *st) {
    if (st == NULL) {
        return;
    }
    free(st->events);
    st->events = NULL;
    st->nevents = 0U;
}

static bool mem_contains(const char *haystack, size_t hlen,
                         const char *needle, size_t nlen) {
    if (nlen == 0U) {
        return true;
    }
    if (haystack == NULL || needle == NULL || hlen < nlen) {
        return false;
    }
    for (size_t i = 0U; i <= hlen - nlen; i++) {
        if (memcmp(haystack + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

bool report_contract_has_rules(const report_contract_t *c) {
    if (c == NULL) {
        return false;
    }
    return (c->nexpect_substrs > 0U || c->nforbid_substrs > 0U || c->has_golden);
}

bool report_validate_contract(const report_contract_t *c,
                              char *err_buf,
                              size_t err_cap) {
    if (err_buf != NULL && err_cap > 0U) {
        err_buf[0] = '\0';
    }
    if (c == NULL) {
        return true;
    }
    if (c->nexpect_substrs > REPORT_MAX_CONTRACT_RULES) {
        if (err_buf != NULL && err_cap > 0U) {
            snprintf(err_buf, err_cap, "too many --expect-substr rules (max %u)",
                     (unsigned)REPORT_MAX_CONTRACT_RULES);
        }
        return false;
    }
    if (c->nforbid_substrs > REPORT_MAX_CONTRACT_RULES) {
        if (err_buf != NULL && err_cap > 0U) {
            snprintf(err_buf, err_cap, "too many --forbid-substr rules (max %u)",
                     (unsigned)REPORT_MAX_CONTRACT_RULES);
        }
        return false;
    }
    for (size_t i = 0U; i < c->nexpect_substrs; i++) {
        if (c->expect_substrs[i] == NULL || c->expect_substrs[i][0] == '\0') {
            if (err_buf != NULL && err_cap > 0U) {
                snprintf(err_buf, err_cap, "empty --expect-substr value");
            }
            return false;
        }
    }
    for (size_t i = 0U; i < c->nforbid_substrs; i++) {
        if (c->forbid_substrs[i] == NULL || c->forbid_substrs[i][0] == '\0') {
            if (err_buf != NULL && err_cap > 0U) {
                snprintf(err_buf, err_cap, "empty --forbid-substr value");
            }
            return false;
        }
    }
    if (c->golden_prefix != NULL) {
        if (c->golden_prefix[0] == '\0') {
            if (err_buf != NULL && err_cap > 0U) {
                snprintf(err_buf, err_cap, "empty --golden-prefix value");
            }
            return false;
        }
        if (!c->has_golden) {
            if (err_buf != NULL && err_cap > 0U) {
                snprintf(err_buf, err_cap,
                         "--golden-prefix requires --expect-golden");
            }
            return false;
        }
    }
    if (c->has_golden && c->golden_data == NULL && c->golden_len > 0U) {
        if (err_buf != NULL && err_cap > 0U) {
            snprintf(err_buf, err_cap, "missing golden data");
        }
        return false;
    }
    return true;
}

static bool match_golden_filtered(const char *stdout_buf, size_t stdout_len,
                                  const char *prefix,
                                  const char *golden_data, size_t golden_len) {
    if (prefix == NULL) {
        if (stdout_len != golden_len) {
            return false;
        }
        if (golden_len == 0U) {
            return true;
        }
        return (stdout_buf != NULL && golden_data != NULL &&
                memcmp(stdout_buf, golden_data, golden_len) == 0);
    }

    size_t plen = strlen(prefix);
    size_t gpos = 0U;
    size_t pos = 0U;
    while (pos < stdout_len) {
        const char *nl = memchr(stdout_buf + pos, '\n', stdout_len - pos);
        size_t line_len = (nl != NULL) ? (size_t)(nl - (stdout_buf + pos)) + 1U
                                     : (stdout_len - pos);
        size_t cmp_len = (nl != NULL) ? (line_len - 1U) : line_len;
        if (cmp_len >= plen && memcmp(stdout_buf + pos, prefix, plen) == 0) {
            if (gpos + line_len > golden_len) {
                return false;
            }
            if (memcmp(stdout_buf + pos, golden_data + gpos, line_len) != 0) {
                return false;
            }
            gpos += line_len;
        }
        pos += line_len;
    }
    return (gpos == golden_len);
}

bool report_evaluate_contract(const report_contract_t *c,
                              const char *stdout_buf,
                              size_t stdout_len,
                              bool stdout_overflowed,
                              char *reason_buf,
                              size_t reason_cap) {
    if (reason_buf != NULL && reason_cap > 0U) {
        reason_buf[0] = '\0';
    }
    if (c == NULL || !report_contract_has_rules(c)) {
        return true;
    }
    if (stdout_overflowed) {
        if (reason_buf != NULL && reason_cap > 0U) {
            snprintf(reason_buf, reason_cap,
                     "CONTRACT_VIOLATION: stdout exceeded max size (%u bytes)",
                     (unsigned)REPORT_MAX_STDOUT_BYTES);
        }
        return false;
    }

    for (size_t i = 0U; i < c->nexpect_substrs; i++) {
        const char *sub = c->expect_substrs[i];
        if (!mem_contains(stdout_buf, stdout_len, sub, strlen(sub))) {
            if (reason_buf != NULL && reason_cap > 0U) {
                snprintf(reason_buf, reason_cap,
                         "CONTRACT_VIOLATION: missing --expect-substr \"%s\"",
                         sub);
            }
            return false;
        }
    }

    for (size_t i = 0U; i < c->nforbid_substrs; i++) {
        const char *sub = c->forbid_substrs[i];
        if (mem_contains(stdout_buf, stdout_len, sub, strlen(sub))) {
            if (reason_buf != NULL && reason_cap > 0U) {
                snprintf(reason_buf, reason_cap,
                         "CONTRACT_VIOLATION: matched --forbid-substr \"%s\"",
                         sub);
            }
            return false;
        }
    }

    if (c->has_golden) {
        if (!match_golden_filtered(stdout_buf, stdout_len, c->golden_prefix,
                                   c->golden_data, c->golden_len)) {
            if (reason_buf != NULL && reason_cap > 0U) {
                snprintf(reason_buf, reason_cap,
                         "CONTRACT_VIOLATION: --expect-golden \"%s\" mismatch",
                         (c->golden_path != NULL) ? c->golden_path : "<golden>");
            }
            return false;
        }
    }

    return true;
}

