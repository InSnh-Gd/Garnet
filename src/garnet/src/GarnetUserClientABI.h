// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetUserClientABI.h: Root-only diagnostic IOUserClient ABI definitions
// for GarnetDriver (selectors 0..25, transfer limits, telemetry, fan, and OD structs).

#pragma once

#include <stdint.h>

#define RDNA4_UC_ABI_VERSION         8u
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

#define RDNA4_OD_ABI_VERSION         1u
#define RDNA4_OD_FAN_POINTS          5u
#define RDNA4_OD_CAP_FAN_CURVE       (1u << 0)
#define RDNA4_OD_CAP_ZERO_RPM        (1u << 1)
#define RDNA4_OD_CAP_PPT             (1u << 2)

#define RDNA4_OD_OP_RESET_STOCK      0u
#define RDNA4_OD_OP_SET_FAN_CURVE    1u
#define RDNA4_OD_OP_SET_ZERO_RPM     2u
#define RDNA4_OD_OP_SET_PPT          3u
#define RDNA4_OD_OP_SET_ALL          4u

#define RDNA4_OD_FLAG_LEASE           (1u << 0)
#define RDNA4_OD_FLAG_SOURCE_APP      (1u << 1)
#define RDNA4_OD_FLAG_HAS_FAN_CURVE   (1u << 2)
#define RDNA4_OD_FLAG_FAN_AUTO        (1u << 3)
#define RDNA4_OD_FLAG_HAS_ZERO_RPM    (1u << 4)
#define RDNA4_OD_FLAG_HAS_PPT         (1u << 5)
#define RDNA4_OD_FLAG_PPT_RESET_STOCK (1u << 6)
#define RDNA4_OD_FLAG_VALID_MASK      0x7Fu

#define RDNA4_HDR_REFWHITE_ABI_VERSION          1u
#define RDNA4_HDR_REFWHITE_MAX_HEADS            4u
#define RDNA4_HDR_REFWHITE_DISP_ALL             0xFFu
#define RDNA4_HDR_REFWHITE_SRC_DEFAULT          0u
#define RDNA4_HDR_REFWHITE_SRC_BOOTARG          1u
#define RDNA4_HDR_REFWHITE_SRC_LIVE             2u
#define RDNA4_HDR_REFWHITE_SRC_SLIDER           3u
#define RDNA4_HDR_SLIDER_MODE_OFF               0u
#define RDNA4_HDR_SLIDER_MODE_AUTO              1u
#define RDNA4_HDR_SLIDER_MODE_FORCE             2u
#define RDNA4_HDR_REFWHITE_FLAG_HDR_ACTIVE      (1u << 0)
#define RDNA4_HDR_REFWHITE_FLAG_SLIDER_ENABLED  (1u << 1)
#define RDNA4_HDR_REFWHITE_FLAG_SLIDER_LOCKED   (1u << 2)
#define RDNA4_HDR_REFWHITE_FLAG_ONLINE          (1u << 3)
#define RDNA4_HDR_REFWHITE_FLAG_LUT_ACTIVE      (1u << 4)
#define RDNA4_HDR_REFWHITE_FLAG_SLIDER_FORCED   (1u << 5)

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
    kGarnetUcOdGet               = 24u,
    kGarnetUcOdSet               = 25u,
    kGarnetUcHdrRefWhiteGet      = 26u,
    kGarnetUcHdrRefWhiteSet      = 27u,
    kGarnetUcSelectorCount       = 28u,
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
    kRDNA4SelOdGet               = kGarnetUcOdGet,
    kRDNA4SelOdSet               = kGarnetUcOdSet,
    kRDNA4SelHdrRefWhiteGet      = kGarnetUcHdrRefWhiteGet,
    kRDNA4SelHdrRefWhiteSet      = kGarnetUcHdrRefWhiteSet,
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

struct RDNA4OdRequest {
    uint32_t version;               // RDNA4_OD_ABI_VERSION (1) or RDNA4_UC_ABI_VERSION (8)
    uint32_t op;                    // RDNA4_OD_OP_*
    uint32_t flags;                 // RDNA4_OD_FLAG_*
    uint32_t point_count;           // must be 5 when fan curve is provided, 0 otherwise
    uint8_t  curve_temp_c[8];       // [0..4] strictly monotonic C, [5..7] must be 0
    uint8_t  curve_pwm_pct[8];      // [0..4] non-decreasing %, [5..7] must be 0
    uint8_t  zero_rpm_enable;       // 0 or 1
    uint8_t  zero_rpm_stop_temp_c;  // stop temp C (0 = baseline or start - hysteresis)
    uint8_t  zero_rpm_hysteresis_c; // bounded hysteresis deadband C (0..25)
    uint8_t  reserved0;             // must be 0
    int16_t  ppt_offset_pct;        // signed PPT % offset within live SKU bounds
    uint16_t reserved1;             // must be 0
    uint32_t reserved2[2];          // must be 0
};

struct RDNA4OdState {
    uint32_t version;
    uint32_t caps_mask;
    uint32_t fan_mode;
    uint32_t fan_custom_curve;
    uint32_t source;
    uint32_t allowed;
    uint32_t override_active;
    uint32_t reason;
    uint32_t validation_error;
    uint32_t fan_rpm;
    uint32_t fan_pwm_pct;
    uint32_t socket_power_w;
    uint32_t board_power_w;
    uint32_t s3_reapply_count;
    uint8_t  curve_temp_c[8];
    uint8_t  curve_pwm_pct[8];
    uint8_t  limit_pwm_min;
    uint8_t  limit_pwm_max;
    uint8_t  limit_temp_min_c;
    uint8_t  limit_temp_max_c;
    uint8_t  zero_rpm_enable;
    uint8_t  zero_rpm_stop_temp_c;
    uint8_t  zero_rpm_hysteresis_c;
    uint8_t  baseline_zero_rpm_stop_temp_c;
    int16_t  ppt_offset_pct;
    int16_t  ppt_min_pct;
    int16_t  ppt_max_pct;
    int16_t  ppt_baseline_pct;
    uint32_t ppt_active;
    uint32_t ppt_allowed;
    uint32_t smu_driver_if_version;
    uint32_t smu_version_id;
    uint32_t reserved[6];
};

struct RDNA4HdrRefWhiteRequest {
    uint32_t version;        // RDNA4_HDR_REFWHITE_ABI_VERSION (1) or RDNA4_UC_ABI_VERSION (8)
    uint32_t display_index;  // 0..3 or RDNA4_HDR_REFWHITE_DISP_ALL (0xFF)
    uint32_t ref_white_nits; // 0 = auto/default (203 nits BYPASS), or [80..1000]
    uint32_t flags;          // reserved; must be 0
};

struct RDNA4HdrRefWhiteHeadState {
    uint32_t display_index;   // 0..3
    uint32_t online;          // 0 or 1
    uint32_t hdr_active;      // 0 or 1
    uint32_t effective_nits;  // active reference white [80..1000] (203 = BYPASS)
    uint32_t configured_nits; // 0 = auto/default (203), else [80..1000]
    uint32_t peak_nits;       // resolved highlight shoulder peak [refWhite+1..10000]
    uint32_t slider_max_nits; // locked-HDR slider ceiling [203..600]
    uint32_t source;          // RDNA4_HDR_REFWHITE_SRC_*
    uint32_t flags;           // RDNA4_HDR_REFWHITE_FLAG_*
    uint32_t reserved;
};

struct RDNA4HdrRefWhiteState {
    uint32_t version;         // RDNA4_HDR_REFWHITE_ABI_VERSION (1)
    uint32_t boot_arg_nits;   // 0 if unset, else clamped [80..1000]
    uint32_t slider_allowed;  // 0 = off, 1 = auto (locked HDR10 only), 2 = force (always in HDR10)
    uint32_t head_count;      // RDNA4_HDR_REFWHITE_MAX_HEADS (4)
    struct RDNA4HdrRefWhiteHeadState heads[RDNA4_HDR_REFWHITE_MAX_HEADS];
};

#ifdef __cplusplus
static_assert(sizeof(RDNA4Metrics) == 80u, "RDNA4Metrics ABI size mismatch");
static_assert(sizeof(RDNA4ComputeTelemetry) == 128u, "RDNA4ComputeTelemetry ABI size mismatch");
static_assert(sizeof(RDNA4FanState) == 64u, "RDNA4FanState ABI size mismatch");
static_assert(sizeof(RDNA4FanRequest) == 16u, "RDNA4FanRequest ABI size mismatch");
static_assert(sizeof(RDNA4OdRequest) == 48u, "RDNA4OdRequest ABI size mismatch");
static_assert(sizeof(RDNA4OdState) == 128u, "RDNA4OdState ABI size mismatch");
static_assert(sizeof(RDNA4HdrRefWhiteRequest) == 16u, "RDNA4HdrRefWhiteRequest ABI size mismatch");
static_assert(sizeof(RDNA4HdrRefWhiteHeadState) == 40u, "RDNA4HdrRefWhiteHeadState ABI size mismatch");
static_assert(sizeof(RDNA4HdrRefWhiteState) == 176u, "RDNA4HdrRefWhiteState ABI size mismatch");
#endif
