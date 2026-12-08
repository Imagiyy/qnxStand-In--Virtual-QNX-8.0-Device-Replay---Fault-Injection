/* SPDX-License-Identifier: MIT */
/*
 * sensor_proto.h - Shared protocol contract for the M1 synthetic sensor driver
 * and test client. Never included by the protocol-agnostic Stand-In proxy.
 */
#ifndef STANDIN_SENSOR_PROTO_H
#define STANDIN_SENSOR_PROTO_H

#include <devctl.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#define STANDIN_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define STANDIN_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define SENSOR_REAL_PATH   "/dev/sensor_real"
#define SENSOR_PROXY_PATH  "/dev/sensor0"

#define SENSOR_MODE_SINE   0U
#define SENSOR_MODE_RAMP   1U

typedef struct sensor_cfg {
    uint32_t sample_rate_hz;
    uint32_t seed;
    uint16_t mode;
    uint16_t flags;
    int32_t  gain_milli;
    int32_t  offset_milli;
} sensor_cfg_t;

typedef struct sensor_cal {
    int32_t offset_milli;
    int32_t gain_milli;
} sensor_cal_t;

typedef struct sensor_sample {
    uint32_t seq;
    int32_t  ch0_mv;
    int32_t  ch1_mv;
    uint32_t status;
} sensor_sample_t;

STANDIN_STATIC_ASSERT(sizeof(sensor_cfg_t) == 20U, "sensor_cfg_t size mismatch");
STANDIN_STATIC_ASSERT(sizeof(sensor_cal_t) == 8U, "sensor_cal_t size mismatch");
STANDIN_STATIC_ASSERT(sizeof(sensor_sample_t) == 16U, "sensor_sample_t size mismatch");

#undef STANDIN_STATIC_ASSERT

#define DCMD_SENSOR_GET_CFG  __DIOF(_DCMD_MISC, 0x01, sensor_cfg_t)
#define DCMD_SENSOR_SET_CFG  __DIOT(_DCMD_MISC, 0x02, sensor_cfg_t)
#define DCMD_SENSOR_PING     __DIOTF(_DCMD_MISC, 0x03, uint32_t)

#ifdef __cplusplus
}
#endif

#endif /* STANDIN_SENSOR_PROTO_H */

