/* SPDX-License-Identifier: MIT */
/*
 * matcher.h - Portable C11 stateful replay matcher (zero QNX headers).
 *
 * Threading: matcher_t and matcher_session_t state are unsynchronized and must
 * only be accessed from the single replay dispatch thread.
 */
#ifndef CORE_MATCHER_H
#define CORE_MATCHER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "trace.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum matcher_eof_policy {
    MATCH_EOF_WRAP  = 0,
    MATCH_EOF_ZERO  = 1,
    MATCH_EOF_ERROR = 2  /* returns ret=-1, err=ENODATA, mismatch=MATCH_MISMATCH_READ_EOF */
} matcher_eof_policy_t;

typedef enum matcher_mode {
    MATCH_MODE_RELAXED = 0,
    MATCH_MODE_STRICT  = 1
} matcher_mode_t;

typedef enum matcher_extra_opens {
    MATCH_EXTRA_REUSE  = 0,
    MATCH_EXTRA_ENODEV = 1
} matcher_extra_opens_t;

typedef enum matcher_on_mismatch {
    MATCH_MISMATCH_DEFAULT = 0,
    MATCH_MISMATCH_ENOSYS  = 1,
    MATCH_MISMATCH_EINVAL  = 2
} matcher_on_mismatch_t;

typedef enum matcher_mismatch_kind {
    MATCH_MISMATCH_NONE           = 0,
    MATCH_MISMATCH_EXTRA_OPEN     = 1,
    MATCH_MISMATCH_READ_EOF       = 2,
    MATCH_MISMATCH_UNKNOWN_DCMD   = 3,
    MATCH_MISMATCH_DEVCTL_PAYLOAD = 4,
    MATCH_MISMATCH_DEVCTL_ORDER   = 5,
    MATCH_MISMATCH_WRITE          = 6
} matcher_mismatch_kind_t;

typedef struct matcher_cfg {
    matcher_eof_policy_t  eof_policy;
    matcher_mode_t        match_mode;
    matcher_extra_opens_t extra_opens;
    matcher_on_mismatch_t on_mismatch;
} matcher_cfg_t;

typedef struct matcher_decision {
    bool                    matched;
    int32_t                 ret;
    int32_t                 err;
    const uint8_t          *out;
    uint32_t                nbytes;
    uint32_t                rec_seq;
    uint64_t                t_delta_ns;
    matcher_mismatch_kind_t mismatch;
    uint32_t                expected_arg;
} matcher_decision_t;

typedef struct matcher         matcher_t;
typedef struct matcher_session matcher_session_t;

matcher_cfg_t matcher_default_cfg(void);

trace_status_t matcher_load(matcher_t **out, const char *trace_path,
                            const matcher_cfg_t *cfg);
void           matcher_free(matcher_t *m);

size_t matcher_session_count(const matcher_t *m);
size_t matcher_total_mismatches(const matcher_t *m);
uint32_t matcher_session_id(const matcher_session_t *sess);
uint32_t matcher_peek_next_session_id(const matcher_t *m);

int matcher_bind_open(matcher_t *m, uint32_t oflag,
                      matcher_session_t **out_sess,
                      matcher_decision_t *dec);
void matcher_session_free(matcher_session_t *sess);

void matcher_match_read(matcher_session_t *sess, uint32_t req_nbytes,
                        matcher_decision_t *dec);
void matcher_match_write(matcher_session_t *sess, const uint8_t *in,
                         uint32_t in_len, matcher_decision_t *dec);
void matcher_match_devctl(matcher_session_t *sess, uint32_t dcmd,
                          const uint8_t *in, uint32_t in_len,
                          matcher_decision_t *dec);

const char *matcher_mismatch_kind_str(matcher_mismatch_kind_t kind);
void matcher_format_mismatch_detail(const matcher_decision_t *dec,
                                    uint32_t req_arg,
                                    char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* CORE_MATCHER_H */

