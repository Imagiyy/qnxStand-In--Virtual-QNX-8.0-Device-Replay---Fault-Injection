/* SPDX-License-Identifier: MIT */
/*
 * trace.h - Portable C11 binary trace reader, writer, codec, and JSONL dumper.
 */
#ifndef CORE_TRACE_H
#define CORE_TRACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "standin_trace.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct trace_writer trace_writer_t;
typedef struct trace_reader trace_reader_t;

uint32_t       trace_crc32c(const void *data, size_t len);

trace_status_t trace_encode_header(uint8_t out[TRACE_HEADER_SIZE],
                                   const trace_header_t *hdr);
trace_status_t trace_decode_header(const uint8_t in[TRACE_HEADER_SIZE],
                                   trace_header_t *hdr);

trace_status_t trace_encode_record(uint8_t *buf, size_t cap,
                                   const trace_record_t *rec,
                                   size_t *out_size);
trace_status_t trace_decode_record(const uint8_t *buf, size_t len,
                                   trace_record_t *rec, size_t *consumed);

trace_status_t trace_writer_open(trace_writer_t **out_w, const char *path,
                                 uint64_t wall_start_ns);
trace_status_t trace_writer_open_version(trace_writer_t **out_w,
                                         const char *path,
                                         uint64_t wall_start_ns,
                                         uint16_t version);
trace_status_t trace_writer_append(trace_writer_t *w,
                                   const trace_record_t *rec);
trace_status_t trace_writer_close(trace_writer_t *w);

trace_status_t trace_reader_open(trace_reader_t **out_r, const char *path,
                                 trace_header_t *hdr);
trace_status_t trace_reader_next(trace_reader_t *r, trace_record_t *rec);
void           trace_reader_close(trace_reader_t *r);

void           trace_record_free(trace_record_t *rec);
trace_status_t trace_dump_json_line(FILE *fp, const trace_record_t *rec);
int            trace_cli_dump_file(const char *prog_label,
                                   const char *trace_path,
                                   bool json_mode,
                                   FILE *out_fp,
                                   FILE *err_fp);

#ifdef __cplusplus
}
#endif

#endif /* CORE_TRACE_H */

