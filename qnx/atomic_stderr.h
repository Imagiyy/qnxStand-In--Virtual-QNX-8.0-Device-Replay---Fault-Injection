/* SPDX-License-Identifier: MIT */
/*
 * atomic_stderr.h - Single-write(STDERR_FILENO) formatter so concurrent QNX
 * processes sharing a terminal never interleave diagnostic lines mid-string.
 */
#ifndef STANDIN_ATOMIC_STDERR_H
#define STANDIN_ATOMIC_STDERR_H

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <unistd.h>

static inline void stderr_linef(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

static inline void stderr_linef(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1U;
    ssize_t written = write(STDERR_FILENO, line, len);
    (void)written;
}

#endif /* STANDIN_ATOMIC_STDERR_H */

