/* SPDX-License-Identifier: MIT */
/*
 * fault_cfg.c - Strict YAML-subset fault specification parser and trace checker.
 * Portable C11 (zero QNX headers).
 */
#include "fault_cfg.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "trace.h"

typedef enum parse_section {
    SEC_TOP = 0,
    SEC_EXPECT,
    SEC_RULES,
    SEC_RULE_MATCH
} parse_section_t;

typedef struct rule_parse_state {
    bool has_match;
    bool has_op;
    bool has_occ;
    bool has_every;
    bool has_from;
    bool has_count;
    bool has_action;
    bool has_value;
    bool has_ms;
    bool has_mode;
    bool has_ignore_unblock;
} rule_parse_state_t;

typedef struct parser_ctx {
    fault_cfg_t        *cfg;
    char               *err_buf;
    size_t              err_cap;
    parse_section_t     sec;
    int                 rule_indent;
    int                 match_indent;
    bool                in_rule;
    rule_parse_state_t  rstate;
} parser_ctx_t;

static int fail_line(parser_ctx_t *p, uint32_t line_no, const char *msg) {
    if (p->err_buf != NULL && p->err_cap > 0U) {
        snprintf(p->err_buf, p->err_cap, "line %u: %s", line_no, msg);
    }
    return -1;
}

static char *trim_inplace(char *s) {
    while (*s != '\0' && isspace((unsigned char)*s)) {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0U && isspace((unsigned char)s[len - 1U])) {
        s[--len] = '\0';
    }
    return s;
}

static int strip_quotes(char *s, uint32_t line_no, parser_ctx_t *p) {
    size_t len = strlen(s);
    if (len >= 2U &&
        ((s[0] == '"' && s[len - 1U] == '"') ||
         (s[0] == '\'' && s[len - 1U] == '\''))) {
        memmove(s, s + 1U, len - 2U);
        s[len - 2U] = '\0';
        return 0;
    }
    if ((len > 0U && (s[0] == '"' || s[0] == '\'' ||
                      s[len - 1U] == '"' || s[len - 1U] == '\''))) {
        return fail_line(p, line_no, "unclosed quote");
    }
    return 0;
}

static int strip_comment_and_check_syntax(char *line, uint32_t line_no,
                                          parser_ctx_t *p) {
    bool in_sq = false;
    bool in_dq = false;
    for (size_t i = 0U; line[i] != '\0'; i++) {
        char c = line[i];
        if (c == '\'' && !in_dq) {
            in_sq = !in_sq;
        } else if (c == '"' && !in_sq) {
            in_dq = !in_dq;
        } else if (c == '#' && !in_sq && !in_dq) {
            line[i] = '\0';
            break;
        } else if (!in_sq && !in_dq) {
            if (c == '\t') {
                return fail_line(p, line_no, "tabs are not allowed");
            }
            if (c == '&' || c == '*') {
                return fail_line(p, line_no, "YAML anchors/aliases unsupported");
            }
            if (c == '[' || c == ']') {
                return fail_line(p, line_no, "flow sequences unsupported");
            }
        }
    }
    if (in_sq || in_dq) {
        return fail_line(p, line_no, "unterminated string literal");
    }
    return 0;
}

static int parse_u32_val(const char *s, uint32_t *out) {
    if (s == NULL || *s == '\0' || *s == '-') {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0' || v > UINT32_MAX) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_u64_val(const char *s, uint64_t *out) {
    if (s == NULL || *s == '\0' || *s == '-') {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') {
        return -1;
    }
    *out = (uint64_t)v;
    return 0;
}

static int parse_i32_val(const char *s, int32_t *out) {
    if (s == NULL || *s == '\0') {
        return -1;
    }
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0' || v < INT32_MIN || v > INT32_MAX) {
        return -1;
    }
    *out = (int32_t)v;
    return 0;
}

static int parse_bool_val(const char *s, bool *out) {
    if (strcmp(s, "true") == 0) {
        *out = true;
        return 0;
    }
    if (strcmp(s, "false") == 0) {
        *out = false;
        return 0;
    }
    return -1;
}

static int parse_op_name(const char *s, uint8_t *out) {
    if (strcmp(s, "OPEN") == 0) {
        *out = TRACE_OP_OPEN;
    } else if (strcmp(s, "CLOSE") == 0) {
        *out = TRACE_OP_CLOSE;
    } else if (strcmp(s, "READ") == 0) {
        *out = TRACE_OP_READ;
    } else if (strcmp(s, "WRITE") == 0) {
        *out = TRACE_OP_WRITE;
    } else if (strcmp(s, "DEVCTL") == 0) {
        *out = TRACE_OP_DEVCTL;
    } else {
        return -1;
    }
    return 0;
}

static int parse_errno_val(const char *s, int32_t *out) {
    static const struct {
        const char *name;
        int32_t     val;
    } map[] = {
        {"EIO", EIO},
        {"EAGAIN", EAGAIN},
        {"ETIMEDOUT", ETIMEDOUT},
        {"EBUSY", EBUSY},
        {"ENODEV", ENODEV},
        {"EINVAL", EINVAL},
        {"ENOSYS", ENOSYS},
        {"EACCES", EACCES},
        {"ENOENT", ENOENT},
        {"EBADF", EBADF},
        {"EPERM", EPERM},
        {"ENXIO", ENXIO}
    };
    for (size_t i = 0U; i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcmp(s, map[i].name) == 0) {
            *out = map[i].val;
            return 0;
        }
    }
    int32_t iv = 0;
    if (parse_i32_val(s, &iv) == 0 && iv > 0) {
        *out = iv;
        return 0;
    }
    return -1;
}

static int split_kv(char *line, char **out_k, char **out_v) {
    char *colon = strchr(line, ':');
    if (colon == NULL) {
        return -1;
    }
    *colon = '\0';
    *out_k = trim_inplace(line);
    *out_v = trim_inplace(colon + 1U);
    if (**out_k == '\0') {
        return -1;
    }
    return 0;
}

static int apply_match_kv(parser_ctx_t *p, uint32_t line_no,
                          fault_rule_t *rule, rule_parse_state_t *rs,
                          const char *k, char *v) {
    if (strip_quotes(v, line_no, p) != 0) {
        return -1;
    }
    if (strcmp(k, "op") == 0) {
        if (parse_op_name(v, &rule->match.op) != 0) {
            return fail_line(p, line_no, "unknown match op");
        }
        rs->has_op = true;
    } else if (strcmp(k, "dcmd") == 0) {
        if (parse_u32_val(v, &rule->match.dcmd) != 0) {
            return fail_line(p, line_no, "invalid match dcmd");
        }
        rule->match.has_dcmd = true;
    } else if (strcmp(k, "ocb") == 0) {
        if (parse_u32_val(v, &rule->match.ocb_id) != 0) {
            return fail_line(p, line_no, "invalid match ocb");
        }
        rule->match.has_ocb = true;
    } else if (strcmp(k, "occurrence") == 0) {
        uint32_t val = 0U;
        if (parse_u32_val(v, &val) != 0 || val == 0U) {
            return fail_line(p, line_no, "occurrence must be >= 1");
        }
        rule->match.sel_kind = FAULT_SEL_OCCURRENCE;
        rule->match.sel_arg1 = val;
        rs->has_occ = true;
    } else if (strcmp(k, "every") == 0) {
        uint32_t val = 0U;
        if (parse_u32_val(v, &val) != 0 || val == 0U) {
            return fail_line(p, line_no, "every must be >= 1");
        }
        rule->match.sel_kind = FAULT_SEL_EVERY;
        rule->match.sel_arg1 = val;
        rs->has_every = true;
    } else if (strcmp(k, "from") == 0) {
        uint32_t val = 0U;
        if (parse_u32_val(v, &val) != 0 || val == 0U) {
            return fail_line(p, line_no, "from must be >= 1");
        }
        rule->match.sel_kind = FAULT_SEL_RANGE;
        rule->match.sel_arg1 = val;
        rs->has_from = true;
    } else if (strcmp(k, "count") == 0) {
        uint32_t val = 0U;
        if (parse_u32_val(v, &val) != 0 || val == 0U) {
            return fail_line(p, line_no, "count must be >= 1");
        }
        rule->match.sel_kind = FAULT_SEL_RANGE;
        rule->match.sel_arg2 = val;
        rs->has_count = true;
    } else {
        return fail_line(p, line_no, "unknown key in match");
    }
    return 0;
}

static int parse_inline_match(parser_ctx_t *p, uint32_t line_no,
                              fault_rule_t *rule, rule_parse_state_t *rs,
                              char *v) {
    size_t len = strlen(v);
    if (len < 2U || v[0] != '{' || v[len - 1U] != '}') {
        return fail_line(p, line_no, "expected inline { ... } map for match");
    }
    v[len - 1U] = '\0';
    char *cur = v + 1U;
    while (*cur != '\0') {
        char *comma = strchr(cur, ',');
        if (comma != NULL) {
            *comma = '\0';
        }
        char *item = trim_inplace(cur);
        if (*item != '\0') {
            char *mk = NULL;
            char *mv = NULL;
            if (split_kv(item, &mk, &mv) != 0) {
                return fail_line(p, line_no, "malformed match key: value");
            }
            if (apply_match_kv(p, line_no, rule, rs, mk, mv) != 0) {
                return -1;
            }
        }
        if (comma == NULL) {
            break;
        }
        cur = comma + 1U;
    }
    rs->has_match = true;
    return 0;
}

static int finalize_current_rule(parser_ctx_t *p) {
    if (!p->in_rule) {
        return 0;
    }
    fault_rule_t *rule = &p->cfg->rules[p->cfg->nrules - 1U];
    rule_parse_state_t *rs = &p->rstate;
    uint32_t lno = rule->line_no;

    if (!rs->has_match || !rs->has_op) {
        return fail_line(p, lno, "rule missing match op");
    }
    int sel_modes = (rs->has_occ ? 1 : 0) +
                    (rs->has_every ? 1 : 0) +
                    ((rs->has_from || rs->has_count) ? 1 : 0);
    if (sel_modes != 1) {
        return fail_line(p, lno, "rule must define exactly one selector");
    }
    if ((rs->has_from && !rs->has_count) || (!rs->has_from && rs->has_count)) {
        return fail_line(p, lno, "range selector requires both from and count");
    }
    if (!rs->has_action) {
        return fail_line(p, lno, "rule missing action");
    }
    if (rule->action == FAULT_ACT_ERRNO && !rs->has_value) {
        return fail_line(p, lno, "errno action requires value");
    }
    if (rule->action == FAULT_ACT_DELAY && !rs->has_ms) {
        return fail_line(p, lno, "delay action requires ms");
    }
    if (rule->action == FAULT_ACT_CORRUPT && !rs->has_mode) {
        return fail_line(p, lno, "corrupt action requires mode");
    }
    if (rs->has_ignore_unblock && rule->action != FAULT_ACT_HANG) {
        return fail_line(p, lno, "ignore_unblock is only valid on hang rules");
    }
    p->in_rule = false;
    return 0;
}

static int apply_rule_kv(parser_ctx_t *p, uint32_t line_no,
                         const char *k, char *v) {
    fault_rule_t *rule = &p->cfg->rules[p->cfg->nrules - 1U];
    rule_parse_state_t *rs = &p->rstate;

    if (strcmp(k, "match") == 0) {
        if (*v == '\0') {
            rs->has_match = true;
            p->sec = SEC_RULE_MATCH;
            p->match_indent = -1;
            return 0;
        }
        return parse_inline_match(p, line_no, rule, rs, v);
    }
    if (strip_quotes(v, line_no, p) != 0) {
        return -1;
    }
    if (strcmp(k, "action") == 0) {
        if (strcmp(v, "hang") == 0) {
            rule->action = FAULT_ACT_HANG;
        } else if (strcmp(v, "errno") == 0) {
            rule->action = FAULT_ACT_ERRNO;
        } else if (strcmp(v, "delay") == 0) {
            rule->action = FAULT_ACT_DELAY;
        } else if (strcmp(v, "corrupt") == 0) {
            rule->action = FAULT_ACT_CORRUPT;
        } else if (strcmp(v, "vanish") == 0) {
            rule->action = FAULT_ACT_VANISH;
        } else {
            return fail_line(p, line_no, "unknown fault action");
        }
        rs->has_action = true;
    } else if (strcmp(k, "value") == 0) {
        if (parse_errno_val(v, &rule->err_value) != 0) {
            return fail_line(p, line_no, "invalid errno value");
        }
        rs->has_value = true;
    } else if (strcmp(k, "ms") == 0) {
        if (parse_u32_val(v, &rule->delay_ms) != 0) {
            return fail_line(p, line_no, "invalid delay ms");
        }
        rs->has_ms = true;
    } else if (strcmp(k, "mode") == 0) {
        if (strcmp(v, "flip") == 0) {
            rule->corrupt_mode = FAULT_CORRUPT_FLIP;
        } else if (strcmp(v, "zero") == 0) {
            rule->corrupt_mode = FAULT_CORRUPT_ZERO;
        } else if (strcmp(v, "overwrite") == 0) {
            rule->corrupt_mode = FAULT_CORRUPT_OVERWRITE;
        } else if (strcmp(v, "stale") == 0) {
            rule->corrupt_mode = FAULT_CORRUPT_STALE;
        } else if (strcmp(v, "truncate") == 0) {
            rule->corrupt_mode = FAULT_CORRUPT_TRUNCATE;
        } else {
            return fail_line(p, line_no, "unknown corrupt mode");
        }
        rs->has_mode = true;
    } else if (strcmp(k, "offset") == 0) {
        if (parse_u32_val(v, &rule->corrupt_offset) != 0) {
            return fail_line(p, line_no, "invalid corrupt offset");
        }
    } else if (strcmp(k, "mask") == 0) {
        uint32_t m = 0U;
        if (parse_u32_val(v, &m) != 0 || m > 0xFFU) {
            return fail_line(p, line_no, "corrupt mask must be 0..255");
        }
        rule->corrupt_mask = (uint8_t)m;
    } else if (strcmp(k, "len") == 0) {
        if (parse_u32_val(v, &rule->corrupt_len) != 0) {
            return fail_line(p, line_no, "invalid corrupt len");
        }
    } else if (strcmp(k, "recover_after_ms") == 0) {
        if (parse_u32_val(v, &rule->recover_after_ms) != 0) {
            return fail_line(p, line_no, "invalid recover_after_ms");
        }
    } else if (strcmp(k, "ignore_unblock") == 0) {
        if (parse_bool_val(v, &rule->ignore_unblock) != 0) {
            return fail_line(p, line_no, "ignore_unblock must be true or false");
        }
        rs->has_ignore_unblock = true;
    } else {
        return fail_line(p, line_no, "unknown key in rule");
    }
    return 0;
}

void fault_cfg_init(fault_cfg_t *cfg) {
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->seed = 1ULL;
    cfg->expect.exit_mode = FAULT_EXIT_EXACT;
    cfg->expect.exit_code = 0;
    cfg->expect.max_mismatches = 0U;
    cfg->expect.require_unblock = false;
}

static int parse_line(parser_ctx_t *p, char *raw, uint32_t line_no) {
    if (strip_comment_and_check_syntax(raw, line_no, p) != 0) {
        return -1;
    }

    int indent = 0;
    while (raw[indent] == ' ') {
        indent++;
    }
    char *trimmed = trim_inplace(raw + indent);
    if (*trimmed == '\0') {
        return 0;
    }
    if (strcmp(trimmed, "|") == 0 || strcmp(trimmed, ">") == 0) {
        return fail_line(p, line_no, "multiline scalars unsupported");
    }

    if (indent == 0 && strncmp(trimmed, "- ", 2U) != 0) {
        if (finalize_current_rule(p) != 0) {
            return -1;
        }
        p->sec = SEC_TOP;
    }

    if (p->sec == SEC_RULE_MATCH) {
        if (p->match_indent < 0) {
            p->match_indent = indent;
        }
        if (indent < p->match_indent || strncmp(trimmed, "- ", 2U) == 0) {
            p->sec = SEC_RULES;
        } else {
            char *k = NULL;
            char *v = NULL;
            if (split_kv(trimmed, &k, &v) != 0) {
                return fail_line(p, line_no, "expected key: value in match");
            }
            return apply_match_kv(p, line_no,
                                  &p->cfg->rules[p->cfg->nrules - 1U],
                                  &p->rstate, k, v);
        }
    }

    if (p->sec == SEC_RULES) {
        if (trimmed[0] == '-' &&
            (trimmed[1] == ' ' || trimmed[1] == '\0')) {
            if (finalize_current_rule(p) != 0) {
                return -1;
            }
            if (p->cfg->nrules >= FAULT_MAX_RULES) {
                return fail_line(p, line_no, "too many rules");
            }
            fault_rule_t *nr = &p->cfg->rules[p->cfg->nrules++];
            memset(nr, 0, sizeof(*nr));
            nr->corrupt_mask = 0xFFU;
            nr->corrupt_len = 1U;
            nr->line_no = line_no;
            memset(&p->rstate, 0, sizeof(p->rstate));
            p->in_rule = true;
            p->rule_indent = indent;

            char *rest = trim_inplace(trimmed + 1U);
            if (*rest == '\0') {
                return 0;
            }
            char *k = NULL;
            char *v = NULL;
            if (split_kv(rest, &k, &v) != 0) {
                return fail_line(p, line_no, "expected key: value after '-'");
            }
            return apply_rule_kv(p, line_no, k, v);
        }
        if (!p->in_rule || indent <= p->rule_indent) {
            return fail_line(p, line_no, "unexpected indentation in rules");
        }
        char *k = NULL;
        char *v = NULL;
        if (split_kv(trimmed, &k, &v) != 0) {
            return fail_line(p, line_no, "expected key: value in rule");
        }
        return apply_rule_kv(p, line_no, k, v);
    }

    char *k = NULL;
    char *v = NULL;
    if (split_kv(trimmed, &k, &v) != 0) {
        return fail_line(p, line_no, "expected key: value");
    }
    if (strcmp(v, "|") == 0 || strcmp(v, ">") == 0) {
        return fail_line(p, line_no, "multiline scalars unsupported");
    }
    if (strip_quotes(v, line_no, p) != 0) {
        return -1;
    }

    if (p->sec == SEC_TOP) {
        if (strcmp(k, "scenario") == 0) {
            if (*v == '\0' || strlen(v) >= FAULT_MAX_SCENARIO_LEN) {
                return fail_line(p, line_no, "invalid scenario length");
            }
            snprintf(p->cfg->scenario, sizeof(p->cfg->scenario), "%s", v);
        } else if (strcmp(k, "seed") == 0) {
            if (parse_u64_val(v, &p->cfg->seed) != 0) {
                return fail_line(p, line_no, "invalid seed");
            }
            p->cfg->has_seed = true;
        } else if (strcmp(k, "expect") == 0) {
            if (*v != '\0') {
                return fail_line(p, line_no, "expect must be a block mapping");
            }
            p->sec = SEC_EXPECT;
        } else if (strcmp(k, "rules") == 0) {
            if (*v != '\0') {
                return fail_line(p, line_no, "rules must be a sequence");
            }
            p->sec = SEC_RULES;
        } else {
            return fail_line(p, line_no, "unknown top-level key");
        }
        return 0;
    }

    if (p->sec == SEC_EXPECT) {
        if (strcmp(k, "client_exit") == 0) {
            if (strcmp(v, "nonzero") == 0) {
                p->cfg->expect.exit_mode = FAULT_EXIT_NONZERO;
            } else {
                int32_t code = 0;
                if (parse_i32_val(v, &code) != 0) {
                    return fail_line(p, line_no, "invalid client_exit");
                }
                p->cfg->expect.exit_mode = FAULT_EXIT_EXACT;
                p->cfg->expect.exit_code = code;
            }
        } else if (strcmp(k, "max_mismatches") == 0) {
            if (parse_u32_val(v, &p->cfg->expect.max_mismatches) != 0) {
                return fail_line(p, line_no, "invalid max_mismatches");
            }
        } else if (strcmp(k, "require_unblock") == 0) {
            if (parse_bool_val(v, &p->cfg->expect.require_unblock) != 0) {
                return fail_line(p, line_no, "invalid require_unblock");
            }
        } else {
            return fail_line(p, line_no, "unknown key in expect");
        }
        return 0;
    }

    return fail_line(p, line_no, "unexpected parser state");
}

int fault_cfg_parse_str(const char *yaml_text, fault_cfg_t *out,
                        char *err_buf, size_t err_cap) {
    if (yaml_text == NULL || out == NULL) {
        if (err_buf != NULL && err_cap > 0U) {
            snprintf(err_buf, err_cap, "line 1: null argument");
        }
        return -1;
    }
    fault_cfg_init(out);
    if (err_buf != NULL && err_cap > 0U) {
        err_buf[0] = '\0';
    }

    parser_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.cfg = out;
    ctx.err_buf = err_buf;
    ctx.err_cap = err_cap;
    ctx.sec = SEC_TOP;

    const char *cur = yaml_text;
    uint32_t line_no = 1U;
    char line_buf[1024];

    while (*cur != '\0') {
        const char *nl = strchr(cur, '\n');
        size_t len = (nl != NULL) ? (size_t)(nl - cur) : strlen(cur);
        if (len >= sizeof(line_buf)) {
            return fail_line(&ctx, line_no, "line too long");
        }
        memcpy(line_buf, cur, len);
        if (len > 0U && line_buf[len - 1U] == '\r') {
            len--;
        }
        line_buf[len] = '\0';

        if (parse_line(&ctx, line_buf, line_no) != 0) {
            return -1;
        }
        if (nl == NULL) {
            break;
        }
        cur = nl + 1U;
        line_no++;
    }

    if (finalize_current_rule(&ctx) != 0) {
        return -1;
    }
    if (out->scenario[0] == '\0') {
        return fail_line(&ctx, 1U, "missing scenario name");
    }
    return 0;
}

int fault_cfg_load(const char *path, fault_cfg_t *out,
                   char *err_buf, size_t err_cap) {
    if (path == NULL || out == NULL) {
        return -1;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        if (err_buf != NULL && err_cap > 0U) {
            snprintf(err_buf, err_cap, "line 1: failed to open %s", path);
        }
        return -1;
    }
    if (fseek(fp, 0L, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }
    long sz = ftell(fp);
    if (sz < 0L || sz > 262144L || fseek(fp, 0L, SEEK_SET) != 0) {
        fclose(fp);
        return -1;
    }
    char *buf = malloc((size_t)sz + 1U);
    if (buf == NULL) {
        fclose(fp);
        return -1;
    }
    size_t got = fread(buf, 1U, (size_t)sz, fp);
    fclose(fp);
    buf[got] = '\0';

    int rc = fault_cfg_parse_str(buf, out, err_buf, err_cap);
    free(buf);
    return rc;
}

int fault_cfg_check_against_trace(const fault_cfg_t *cfg,
                                  const char *trace_path,
                                  FILE *warn_fp,
                                  size_t *out_warnings) {
    if (cfg == NULL || trace_path == NULL) {
        return -1;
    }
    trace_reader_t *r = NULL;
    trace_header_t hdr;
    trace_status_t st = trace_reader_open(&r, trace_path, &hdr);
    if (st != TRACE_OK) {
        return -1;
    }

    uint32_t counts[FAULT_MAX_RULES];
    memset(counts, 0, sizeof(counts));

    trace_record_t rec;
    for (;;) {
        st = trace_reader_next(r, &rec);
        if (st == TRACE_EOF || st == TRACE_ERR_TRUNCATED) {
            break;
        }
        if (st != TRACE_OK) {
            trace_reader_close(r);
            return -1;
        }
        for (size_t i = 0U; i < cfg->nrules; i++) {
            const fault_match_t *m = &cfg->rules[i].match;
            if (rec.op != m->op) {
                continue;
            }
            if (m->has_dcmd && rec.flags_or_dcmd != m->dcmd) {
                continue;
            }
            if (m->has_ocb && rec.ocb_id != m->ocb_id) {
                continue;
            }
            counts[i]++;
        }
        trace_record_free(&rec);
    }
    trace_reader_close(r);

    size_t warnings = 0U;
    for (size_t i = 0U; i < cfg->nrules; i++) {
        const fault_rule_t *rule = &cfg->rules[i];
        if (counts[i] == 0U) {
            warnings++;
            if (warn_fp != NULL) {
                fprintf(warn_fp,
                        "warning: rule at line %u can never fire "
                        "(op/dcmd/ocb never appears in trace)\n",
                        rule->line_no);
            }
        } else if ((rule->match.sel_kind == FAULT_SEL_OCCURRENCE ||
                    rule->match.sel_kind == FAULT_SEL_RANGE) &&
                   counts[i] < rule->match.sel_arg1) {
            warnings++;
            if (warn_fp != NULL) {
                fprintf(warn_fp,
                        "warning: rule at line %u exceeds recorded count "
                        "(%u < %u); fires only if client reads past the trace (eof=wrap)\n",
                        rule->line_no, counts[i], rule->match.sel_arg1);
            }
        }
    }
    if (out_warnings != NULL) {
        *out_warnings = warnings;
    }
    return 0;
}

