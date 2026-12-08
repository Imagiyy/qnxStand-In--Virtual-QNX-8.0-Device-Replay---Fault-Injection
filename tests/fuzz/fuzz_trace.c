/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "trace.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static void fuzz_in_memory(const uint8_t *data, size_t size) {
    if (data == NULL || size < TRACE_HEADER_SIZE) {
        return;
    }
    trace_header_t hdr;
    if (trace_decode_header(data, &hdr) != TRACE_OK) {
        return;
    }
    size_t off = TRACE_HEADER_SIZE;
    while (off < size) {
        trace_record_t rec;
        memset(&rec, 0, sizeof(rec));
        size_t consumed = 0U;
        if (trace_decode_record(data + off, size - off, &rec, &consumed) != TRACE_OK) {
            trace_record_free(&rec);
            break;
        }
        trace_record_free(&rec);
        if (consumed == 0U || consumed > (size - off)) {
            break;
        }
        off += consumed;
    }
    (void)trace_crc32c(data, size);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > 65536U) {
        return 0;
    }
    fuzz_in_memory(data, size);

    char path[] = "/tmp/standin_fuzz_trace_XXXXXX";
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

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    if (trace_reader_open(&r, path, &hdr) == TRACE_OK) {
        trace_record_t rec;
        while (trace_reader_next(r, &rec) == TRACE_OK) {
            trace_record_free(&rec);
        }
        trace_reader_close(r);
    }
    (void)unlink(path);
    return 0;
}
