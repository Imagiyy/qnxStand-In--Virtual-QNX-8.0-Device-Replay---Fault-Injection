/* SPDX-License-Identifier: MIT */
/*
 * qnx_priv.h - Shared numeric option parsing and procmgr_ability() privilege
 * reduction helpers for QNX Resource Manager daemons.
 */
#ifndef STANDIN_QNX_PRIV_H
#define STANDIN_QNX_PRIV_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/procmgr.h>

static inline int standin_parse_u32_base(const char *s, int base,
                                         uint32_t max_val, uint32_t *out) {
    if (s == NULL || *s == '\0' || s[0] == '-') {
        return -1;
    }
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, base);
    if (errno != 0 || end == s || *end != '\0' || v > max_val) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static inline void standin_drop_rm_abilities(bool keep_pathspace) {
    unsigned root_deny = PROCMGR_ADN_ROOT | PROCMGR_AOP_DENY;
    unsigned nonroot_deny = PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY;
    /* Keep PATHSPACE when FAULT_ACT_VANISH will re-attach during recovery. */
    if (!keep_pathspace) {
        (void)procmgr_ability(0,
                              root_deny | PROCMGR_AID_PATHSPACE,
                              nonroot_deny | PROCMGR_AID_PATHSPACE,
                              PROCMGR_AID_EOL);
    }
    (void)procmgr_ability(0,
                          root_deny | PROCMGR_AID_SETUID,
                          root_deny | PROCMGR_AID_SETGID,
                          root_deny | PROCMGR_AID_FORK,
                          root_deny | PROCMGR_AID_SPAWN,
                          root_deny | PROCMGR_AID_REBOOT,
                          root_deny | PROCMGR_AID_IO,
                          root_deny | PROCMGR_AID_MEM_PHYS,
                          nonroot_deny | PROCMGR_AID_FORK,
                          nonroot_deny | PROCMGR_AID_SPAWN,
                          PROCMGR_AID_EOL);
}

#endif /* STANDIN_QNX_PRIV_H */

