// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Test-only fallback for GarnetSmcOps.h when src/garnet/src/GarnetSmcOps.h is
// not yet present on an unmerged branch. Automatically bypassed once
// src/garnet/src/GarnetSmcOps.h exists via __has_include("GarnetSmcOps.h").

#ifndef GARNET_SMC_MOCK_OPS_H
#define GARNET_SMC_MOCK_OPS_H

#include <stdint.h>
#include "GarnetMetalOps.h"

#define GARNET_SMC_FN_SYMBOL       "garnet.smc.ops"
#define GARNET_SMC_OPS_MAGIC       0x434D5347u /* 'GSMC' little-endian */
#define GARNET_SMC_OPS_VERSION     1u
#define GARNET_SMC_OPS_VERSION_V2  2u
#define GARNET_SMC_MAX_GPUS        4u
#define GARNET_FAN_SRC_CLI         1u
#define GARNET_FAN_SRC_APP         2u
#define GARNET_FAN_SRC_SMC         3u

struct GarnetFanState {
    uint32_t valid;
    uint32_t mode;
    uint32_t source;
    uint32_t user_pct;
    uint32_t limit_min_pct;
    uint32_t limit_max_pct;
    uint32_t rpm_est_max;
    uint32_t override;
    uint32_t allowed;
    uint32_t suspended;
    uint32_t reason;
    uint32_t reserved0;
};

struct GarnetSmcOpsV1 {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t flags;
    void    *ctx;
    int32_t (*read_telemetry)(void *ctx, struct GarnetTelemetryV2 *v2, struct GarnetTelemetryV3 *v3);
    int32_t (*read_fan)(void *ctx, struct GarnetFanState *out);
    int32_t (*request_fan)(void *ctx, uint32_t mode, uint32_t pct, uint32_t source);
};

struct GarnetSmcOpsV2 {
    struct GarnetSmcOpsV1 v1;
    uint32_t gpu_index;
    uint32_t pci_bdf;
};

#ifdef __cplusplus
static_assert(sizeof(GarnetFanState) == 48u, "GarnetFanState ABI size mismatch");
static_assert(sizeof(GarnetSmcOpsV1) == 48u, "GarnetSmcOpsV1 ABI size mismatch");
static_assert(sizeof(GarnetSmcOpsV2) == 56u, "GarnetSmcOpsV2 ABI size mismatch");
#endif

#endif // GARNET_SMC_MOCK_OPS_H
