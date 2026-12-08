/* SPDX-License-Identifier: MIT */
/*
 * fault_cfg.h - Strict YAML-subset fault configuration parser and trace checker.
 * Portable C11 (zero QNX headers).
 */
#ifndef CORE_FAULT_CFG_H
#define CORE_FAULT_CFG_H

#include <stddef.h>
#include <stdio.h>

#include "standin_fault.h"

#ifdef __cplusplus
extern "C" {
#endif

void fault_cfg_init(fault_cfg_t *cfg);

int fault_cfg_parse_str(const char *yaml_text, fault_cfg_t *out,
                        char *err_buf, size_t err_cap);
int fault_cfg_load(const char *path, fault_cfg_t *out,
                   char *err_buf, size_t err_cap);

int fault_cfg_check_against_trace(const fault_cfg_t *cfg,
                                  const char *trace_path,
                                  FILE *warn_fp,
                                  size_t *out_warnings);

#ifdef __cplusplus
}
#endif

#endif /* CORE_FAULT_CFG_H */

