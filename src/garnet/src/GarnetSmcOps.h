/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Versioned narrow operations table shared between Garnet.kext (hardware owner)
 * and SMCGarnetGPU.kext (VirtualSMC sensor/fan bridge).
 *
 * Discovery: SMCGarnetGPU queries GarnetDriver via
 * callPlatformFunction(GARNET_SMC_FN_SYMBOL, false, &ops, 0, 0, 0).
 * All callbacks are strictly non-blocking: telemetry and fan reads use lockless
 * seqlocks and request_fan only queues async work via thread_call_enter.
 */
#ifndef GARNET_SMC_OPS_H
#define GARNET_SMC_OPS_H

#include <stdint.h>
#include "GarnetMetalOps.h"

#define GARNET_SMC_FN_SYMBOL       "garnet.smc.ops"
#define GARNET_SMC_OPS_MAGIC       0x434D5347u /* 'GSMC' little-endian */
#define GARNET_SMC_OPS_VERSION     1u
#define GARNET_SMC_OPS_VERSION_V2  2u
#define GARNET_SMC_MAX_GPUS        4u

#define GARNET_FAN_MODE_AUTO     0u
#define GARNET_FAN_MODE_MANUAL   1u
#define GARNET_FAN_MODE_OVERRIDE 2u

#define GARNET_FAN_SRC_NONE      0u
#define GARNET_FAN_SRC_CLI       1u
#define GARNET_FAN_SRC_APP       2u
#define GARNET_FAN_SRC_SMC       3u

struct GarnetFanState {
    uint32_t valid, mode, source, user_pct, limit_min_pct, limit_max_pct;
    uint32_t rpm_est_max, override, allowed, suspended, reason, reserved0;
};

struct GarnetSmcOpsV1 {
    uint32_t magic, version, struct_size, flags;
    void    *ctx;
    int32_t (*read_telemetry)(void *ctx, struct GarnetTelemetryV2 *v2, struct GarnetTelemetryV3 *v3);
    int32_t (*read_fan)(void *ctx, struct GarnetFanState *out);
    int32_t (*request_fan)(void *ctx, uint32_t mode, uint32_t pct, uint32_t source);
};

/* Prefix-compatible V2 superset exposing per-GPU identity for multi-GPU SMC routing. */
struct GarnetSmcOpsV2 {
    struct GarnetSmcOpsV1 v1;
    uint32_t gpu_index; /* GarnetInstanceRegistry deviceIndex (0..GARNET_SMC_MAX_GPUS-1) */
    uint32_t pci_bdf;   /* (bus << 16) | (dev << 8) | func, 0 if unknown */
};

#ifdef __cplusplus
#define GARNET_SMC_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GARNET_SMC_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

GARNET_SMC_STATIC_ASSERT(sizeof(struct GarnetFanState) == 48u, "GarnetFanState must be 48 bytes");
GARNET_SMC_STATIC_ASSERT(sizeof(struct GarnetSmcOpsV1) == 16u + 4u * sizeof(void *),
                         "GarnetSmcOpsV1 ABI size mismatch");
GARNET_SMC_STATIC_ASSERT(sizeof(struct GarnetSmcOpsV2) == sizeof(struct GarnetSmcOpsV1) + 8u,
                         "GarnetSmcOpsV2 ABI size mismatch");

#endif /* GARNET_SMC_OPS_H */
