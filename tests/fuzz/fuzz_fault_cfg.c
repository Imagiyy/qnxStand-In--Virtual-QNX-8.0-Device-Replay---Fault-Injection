/* SPDX-License-Identifier: MIT */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fault_cfg.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size > 65536U) {
        return 0;
    }
    char *buf = malloc(size + 1U);
    if (buf == NULL) {
        return 0;
    }
    if (size > 0U && data != NULL) {
        memcpy(buf, data, size);
    }
    buf[size] = '\0';

    fault_cfg_t cfg;
    char err[256];
    (void)fault_cfg_parse_str(buf, &cfg, err, sizeof(err));
    free(buf);
    return 0;
}
