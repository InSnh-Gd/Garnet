// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetUserClientABI.h: Root-only diagnostic IOUserClient ABI definitions
// for GarnetDriver (selectors 0..23, transfer limits, telemetry, and fan structs).

#pragma once

#include <stdint.h>

#define RDNA4_UC_ABI_VERSION         7u
#define RDNA4_UC_MAX_XFER            4096u
#define RDNA4_LOG_BYTES              (2u << 20)
#define RDNA4_LOG_CHUNK_MAX          4096u
#define kRDNA4TelemetryFlagPmfw      (1u << 0)
#define kRDNA4TelemetryFlagPmfwValid (1u << 1)

#define RDNA4_FAN_ABI_VERSION        1u
#define RDNA4_FAN_MODE_AUTO          0u
#define RDNA4_FAN_MODE_MANUAL        1u
#define RDNA4_FAN_MODE_OVERRIDE      2u
#define RDNA4_FAN_FLAG_LEASE         (1u << 0)
#define RDNA4_FAN_FLAG_SOURCE_APP    (1u << 1)

enum GarnetUserClientSelector : uint32_t {
    kGarnetUcGetInfo             = 0u,
    kGarnetUcReadReg             = 1u,
    kGarnetUcWriteReg            = 2u,
    kGarnetUcAllocVRAM           = 3u,
    kGarnetUcFreeVRAM            = 4u,
    kGarnetUcReadVRAM            = 5u,
    kGarnetUcWriteVRAM           = 6u,
    kGarnetUcSubmitIB            = 7u,
    kGarnetUcSelfTest            = 8u,
    kGarnetUcGetLog              = 9u,
    kGarnetUcReadConfig          = 10u,
    kGarnetUcGetState            = 11u,
    kGarnetUcAccelExperiment     = 12u,
    kGarnetUcReadDcnReg          = 13u,
    kGarnetUcGetBootSnapshot     = 14u,
    kGarnetUcGetTelemetry        = 15u,
    kGarnetUcGetVramStats        = 16u,
    kGarnetUcGetDisplayInfo      = 17u,
    kGarnetUcGetComputeTelemetry = 18u,
    kGarnetUcGetS3Stats          = 19u,
    kGarnetUcGetVcnStats         = 20u,
    kGarnetUcComputeProfile      = 21u,
    kGarnetUcFanGet              = 22u,
    kGarnetUcFanSet              = 23u,
    kGarnetUcSelectorCount       = 24u,
};

// Back-compatible selector aliases used by diagnostic clients.
enum RDNA4Selector : uint32_t {
    kRDNA4SelGetInfo             = kGarnetUcGetInfo,
    kRDNA4SelReadReg             = kGarnetUcReadReg,
    kRDNA4SelWriteReg            = kGarnetUcWriteReg,
    kRDNA4SelAllocVRAM           = kGarnetUcAllocVRAM,
    kRDNA4SelFreeVRAM            = kGarnetUcFreeVRAM,
    kRDNA4SelReadVRAM            = kGarnetUcReadVRAM,
    kRDNA4SelWriteVRAM           = kGarnetUcWriteVRAM,
    kRDNA4SelSubmitIB            = kGarnetUcSubmitIB,
    kRDNA4SelSelfTest            = kGarnetUcSelfTest,
    kRDNA4SelGetLog              = kGarnetUcGetLog,
    kRDNA4SelReadConfig          = kGarnetUcReadConfig,
    kRDNA4SelGetState            = kGarnetUcGetState,
    kRDNA4SelAccelExperiment     = kGarnetUcAccelExperiment,
    kRDNA4SelReadDcnReg          = kGarnetUcReadDcnReg,
    kRDNA4SelGetBootSnapshot     = kGarnetUcGetBootSnapshot,
    kRDNA4SelGetTelemetry        = kGarnetUcGetTelemetry,
    kRDNA4SelGetVramStats        = kGarnetUcGetVramStats,
    kRDNA4SelGetDisplayInfo      = kGarnetUcGetDisplayInfo,
    kRDNA4SelGetComputeTelemetry = kGarnetUcGetComputeTelemetry,
    kRDNA4SelGetS3Stats          = kGarnetUcGetS3Stats,
    kRDNA4SelGetVcnStats         = kGarnetUcGetVcnStats,
    kRDNA4SelComputeTelemetry    = kGarnetUcGetComputeTelemetry,
    kRDNA4SelComputeProfile      = kGarnetUcComputeProfile,
    kRDNA4SelFanGet              = kGarnetUcFanGet,
    kRDNA4SelFanSet              = kGarnetUcFanSet,
    kRDNA4SelCount               = kGarnetUcSelectorCount,
};

struct RDNA4Metrics {
    uint32_t gfxclk_mhz, socclk_mhz, uclk_mhz, fclk_mhz;
    uint32_t temp_edge_c, temp_hotspot_c, temp_mem_c;
    uint32_t socket_power_w, board_power_w;
    uint32_t gfx_activity_pct, mem_activity_pct;
    uint32_t fan_rpm, fan_pwm_pct;
    uint32_t pcie_gen, pcie_width;
    uint32_t metrics_counter;
    uint32_t if_version;
    uint32_t layout_verified;
    uint32_t values_plausible;
    uint32_t reserved[1];
};

struct RDNA4ComputeTelemetry {
    uint32_t abi_version;
    uint32_t flags;
    uint64_t kcq_submits;
    uint64_t kcq_emitted;
    uint64_t kcq_retired;
    uint64_t kcq_waits;
    uint64_t kcq_timeouts;
    uint64_t kcq_recoveries;
    uint64_t kcq_recovery_fails;
    uint64_t gfx_submits;
    uint64_t gfx_emitted;
    uint64_t gfx_retired;
    uint64_t vcn_submits;
    uint64_t reserved[4];
};

struct RDNA4FanState {
    uint32_t version;
    uint32_t mode;
    uint32_t source;
    uint32_t user_pct;
    uint32_t applied_min_pct;
    uint32_t limit_min_pct;
    uint32_t limit_max_pct;
    uint32_t override;
    uint32_t allowed;
    uint32_t fan_rpm;
    uint32_t fan_pwm_pct;
    uint32_t reason;
    uint32_t reserved[4];
};

struct RDNA4FanRequest {
    uint32_t version;
    uint32_t mode;  // 0 = auto, 1 = manual
    uint32_t pct;   // 0..100 PWM%
    uint32_t flags; // bit0 = lease, bit1 = app source
};

#ifdef __cplusplus
static_assert(sizeof(RDNA4Metrics) == 80u, "RDNA4Metrics ABI size mismatch");
static_assert(sizeof(RDNA4ComputeTelemetry) == 128u, "RDNA4ComputeTelemetry ABI size mismatch");
static_assert(sizeof(RDNA4FanState) == 64u, "RDNA4FanState ABI size mismatch");
static_assert(sizeof(RDNA4FanRequest) == 16u, "RDNA4FanRequest ABI size mismatch");
#endif
