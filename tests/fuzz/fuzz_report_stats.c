/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "report.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > 65536U) {
        return 0;
    }
    char path[] = "/tmp/standin_fuzz_stats_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        return 0;
    }
    FILE *fp = fdopen(fd, "wb");
    if (fp == NULL) {
        (void)close(fd);
        (void)unlink(path);
        return 0;
    }
    if (size > 0U && data != NULL) {
        (void)fwrite(data, 1U, size, fp);
    }
    (void)fclose(fp);

    report_stats_t st;
    if (report_read_stats_file(path, &st) == 0) {
        report_stats_free(&st);
    }
    (void)unlink(path);
    return 0;
}
