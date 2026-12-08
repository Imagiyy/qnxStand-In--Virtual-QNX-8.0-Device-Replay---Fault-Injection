/* SPDX-License-Identifier: MIT */
/*
 * standin_trace.h - Binary trace format constants, types, and field semantics.
 * Portable C11 (zero QNX headers).
 */
#ifndef STANDIN_TRACE_H
#define STANDIN_TRACE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#define STANDIN_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define STANDIN_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define TRACE_MAGIC               "SINTRC01"
#define TRACE_MAGIC_LEN           8U
#define TRACE_VERSION             1U
#define TRACE_VERSION_CRC         2U
#define TRACE_CRC_SIZE            4U
#define TRACE_ENDIAN_LE           1U

#define TRACE_HEADER_SIZE         24U
#define TRACE_HEADER_COUNT_OFFSET 20U
#define TRACE_REC_FIXED_SIZE      41U
#define TRACE_MAX_PAYLOAD         65536U

STANDIN_STATIC_ASSERT(TRACE_MAGIC_LEN == 8U, "TRACE_MAGIC_LEN must be 8");
STANDIN_STATIC_ASSERT(TRACE_HEADER_SIZE == 24U, "TRACE_HEADER_SIZE must be 24");
STANDIN_STATIC_ASSERT(TRACE_HEADER_COUNT_OFFSET == 20U,
                      "TRACE_HEADER_COUNT_OFFSET must be 20");
STANDIN_STATIC_ASSERT(TRACE_REC_FIXED_SIZE == 41U,
                      "TRACE_REC_FIXED_SIZE must be 41");

#undef STANDIN_STATIC_ASSERT

typedef enum trace_op {
    TRACE_OP_OPEN   = 1,
    TRACE_OP_CLOSE  = 2,
    TRACE_OP_READ   = 3,
    TRACE_OP_WRITE  = 4,
    TRACE_OP_DEVCTL = 5
} trace_op_t;

typedef enum trace_status {
    TRACE_OK            = 0,
    TRACE_EOF           = 1,
    TRACE_ERR_ARG       = -1,
    TRACE_ERR_IO        = -2,
    TRACE_ERR_MAGIC     = -3,
    TRACE_ERR_VERSION   = -4,
    TRACE_ERR_ENDIAN    = -5,
    TRACE_ERR_CORRUPT   = -6,
    TRACE_ERR_TRUNCATED = -7,
    TRACE_ERR_NOMEM     = -8
} trace_status_t;

typedef struct trace_header {
    uint16_t version;
    uint16_t endian;
    uint64_t wall_start_ns;
    uint32_t record_count;
} trace_header_t;

/*
 * Per-op meaning of flags_or_dcmd:
 *   TRACE_OP_OPEN   : oflag passed to open()
 *   TRACE_OP_CLOSE  : 0
 *   TRACE_OP_READ   : client's requested nbytes
 *   TRACE_OP_WRITE  : 0 (or xtype; 0 for _IO_XTYPE_NONE)
 *   TRACE_OP_DEVCTL : dcmd
 *
 * Per-op meaning of ret (when err == 0; -1 on error):
 *   TRACE_OP_OPEN / CLOSE : 0 on success
 *   TRACE_OP_READ / WRITE : byte count transferred
 *   TRACE_OP_DEVCTL       : devctl return/info value (_io_devctl_reply.ret_val)
 */
typedef struct trace_record {
    uint32_t total_len;
    uint8_t  op;
    uint32_t seq;
    uint32_t ocb_id;
    uint64_t t_delta_ns;
    uint32_t flags_or_dcmd;
    int32_t  ret;
    int32_t  err;
    uint32_t in_len;
    uint32_t out_len;
    uint8_t *in;
    uint8_t *out;
} trace_record_t;

#ifdef __cplusplus
}
#endif

#endif /* STANDIN_TRACE_H */

