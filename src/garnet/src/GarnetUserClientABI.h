// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetUserClientABI.h: Root-only diagnostic IOUserClient ABI definitions
// for GarnetDriver (selectors 0..20, transfer limits, and telemetry structs).

#pragma once

#include <stdint.h>

#define RDNA4_UC_ABI_VERSION  6u
#define RDNA4_UC_MAX_XFER     4096u
#define RDNA4_LOG_BYTES       (2u << 20)
#define RDNA4_LOG_CHUNK_MAX   4096u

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
    kGarnetUcSelectorCount       = 21u,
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
    kRDNA4SelComputeTelemetry    = 19u,
    kRDNA4SelComputeProfile      = 20u,
    kRDNA4SelCount               = kGarnetUcSelectorCount,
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

#ifdef __cplusplus
static_assert(sizeof(RDNA4ComputeTelemetry) == 128u, "RDNA4ComputeTelemetry ABI size mismatch");
#endif
