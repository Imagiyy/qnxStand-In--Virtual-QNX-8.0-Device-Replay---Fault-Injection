/* SPDX-License-Identifier: MIT */
/*
 * qnx_log.h - Lightweight QNX slog2 wrapper with non-fatal fallback.
 */
#ifndef QNX_LOG_H
#define QNX_LOG_H

#include <stdarg.h>
#include <stdio.h>
#include <sys/slog2.h>

static slog2_buffer_t g_qnx_slog2_buf = NULL;

static inline void qnx_log_init(const char *set_name) {
    slog2_buffer_set_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_buffers = 1;
    cfg.buffer_set_name = (set_name != NULL) ? set_name : "standin";
    cfg.verbosity_level = SLOG2_INFO;
    cfg.buffer_config[0].buffer_name = "main";
    cfg.buffer_config[0].num_pages = 1;
    (void)slog2_register(&cfg, &g_qnx_slog2_buf, SLOG2_QUIET);
}

static inline void qnx_log_shutdown(void) {
    if (g_qnx_slog2_buf != NULL) {
        (void)slog2_reset();
        g_qnx_slog2_buf = NULL;
    }
}

static inline void qnx_log_msg(uint8_t severity, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static inline void qnx_log_msg(uint8_t severity, const char *fmt, ...) {
    if (g_qnx_slog2_buf == NULL || fmt == NULL) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vslog2f(g_qnx_slog2_buf, 0U, severity, fmt, ap);
    va_end(ap);
}

#endif /* QNX_LOG_H */
