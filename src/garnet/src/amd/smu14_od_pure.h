// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMU 14.0.2 / 14.0.3 OverDrive table layout and fan-curve codecs transcribed
// from Linux drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu14_driver_if_v14_0.h
// and drivers/gpu/drm/amd/pm/swsmu/inc/smu_v14_0_2_pptable.h.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu::smu14_od {

constexpr uint32_t kNumOdVfCurvePoints   = 6u; // PP_NUM_RTAVFS_PWL_ZONES (5) + 1
constexpr uint32_t kNumOdFanMaxPoints    = 6u; // NUM_OD_FAN_MAX_POINTS
constexpr uint32_t kNumOdFanCurvePoints  = 5u; // PMFW exposes indices 0..4 (NUM_OD_FAN_MAX_POINTS - 1)

// PP_OD_FEATURE_*_BIT (smu14_driver_if_v14_0.h)
constexpr uint32_t kOdFeatureGfxVfCurveBit   = 0u;
constexpr uint32_t kOdFeatureGfxVmaxBit      = 1u;
constexpr uint32_t kOdFeatureSocVmaxBit      = 2u;
constexpr uint32_t kOdFeaturePptBit          = 3u;
constexpr uint32_t kOdFeatureFanCurveBit     = 4u;
constexpr uint32_t kOdFeatureFanLegacyBit    = 5u;
constexpr uint32_t kOdFeatureFullCtrlBit     = 6u;
constexpr uint32_t kOdFeatureTdcBit          = 7u;
constexpr uint32_t kOdFeatureGfxclkBit       = 8u;
constexpr uint32_t kOdFeatureUclkBit         = 9u;
constexpr uint32_t kOdFeatureFclkBit         = 10u;
constexpr uint32_t kOdFeatureZeroFanBit      = 11u;
constexpr uint32_t kOdFeatureTemperatureBit  = 12u;
constexpr uint32_t kOdFeatureEdcBit          = 13u;
constexpr uint32_t kOdFeatureCount           = 14u;

constexpr uint32_t kOdFeatureFanCurveMask    = 1u << kOdFeatureFanCurveBit;
constexpr uint32_t kOdFeatureZeroFanMask     = 1u << kOdFeatureZeroFanBit;
constexpr uint32_t kOdFanAllowedFeatureMask  = kOdFeatureFanCurveMask | kOdFeatureZeroFanMask;

// FanMode_e (smu14_driver_if_v14_0.h)
constexpr uint8_t kFanModeAuto         = 0u;
constexpr uint8_t kFanModeManualLinear = 1u;

// Table transfer status codes returned in MP1 C2PMSG_82 on TransferTableDram2Smu.
constexpr uint32_t kTableTransferOk      = 0x00u;
constexpr uint32_t kTableTransferFailed  = 0xFFu;
constexpr uint32_t kTableTransferPending = 0xABu;

// OverDriveTable_t (smu14_driver_if_v14_0.h)
struct OverDriveTable_t {
    uint32_t FeatureCtrlMask;

    int16_t  VoltageOffsetPerZoneBoundary[kNumOdVfCurvePoints];
    uint16_t VddGfxVmax;
    uint16_t VddSocVmax;

    uint8_t  IdlePwrSavingFeaturesCtrl;
    uint8_t  RuntimePwrSavingFeaturesCtrl;
    uint16_t Padding;

    int16_t  GfxclkFoffset;
    uint16_t Padding1;
    uint16_t UclkFmin;
    uint16_t UclkFmax;
    uint16_t FclkFmin;
    uint16_t FclkFmax;

    int16_t  Ppt;
    int16_t  Tdc;

    uint8_t  FanLinearPwmPoints[kNumOdFanMaxPoints];
    uint8_t  FanLinearTempPoints[kNumOdFanMaxPoints];
    uint16_t FanMinimumPwm;
    uint16_t AcousticTargetRpmThreshold;
    uint16_t AcousticLimitRpmThreshold;
    uint16_t FanTargetTemperature;
    uint8_t  FanZeroRpmEnable;
    uint8_t  FanZeroRpmStopTemp;
    uint8_t  FanMode;
    uint8_t  MaxOpTemp;

    uint8_t  AdvancedOdModeEnabled;
    uint8_t  Padding2[3];

    uint16_t GfxVoltageFullCtrlMode;
    uint16_t SocVoltageFullCtrlMode;
    uint16_t GfxclkFullCtrlMode;
    uint16_t UclkFullCtrlMode;
    uint16_t FclkFullCtrlMode;
    uint16_t Padding3;

    int16_t  GfxEdc;
    int16_t  GfxPccLimitControl;

    uint16_t GfxclkFmaxVmax;
    uint8_t  GfxclkFmaxVmaxTemperature;
    uint8_t  Padding4[1];

    uint32_t Spare[9];
    uint32_t MmHubPadding[8];
};

struct OverDriveTableExternal_t {
    OverDriveTable_t OverDriveTable;
};

// OverDriveLimits_t (smu14_driver_if_v14_0.h)
struct OverDriveLimits_t {
    uint32_t FeatureCtrlMask;

    int16_t  VoltageOffsetPerZoneBoundary[kNumOdVfCurvePoints];
    uint16_t VddGfxVmax;
    uint16_t VddSocVmax;

    int16_t  GfxclkFoffset;
    uint16_t Padding;
    uint16_t UclkFmin;
    uint16_t UclkFmax;
    uint16_t FclkFmin;
    uint16_t FclkFmax;

    int16_t  Ppt;
    int16_t  Tdc;

    uint8_t  FanLinearPwmPoints[kNumOdFanMaxPoints];
    uint8_t  FanLinearTempPoints[kNumOdFanMaxPoints];
    uint16_t FanMinimumPwm;
    uint16_t AcousticTargetRpmThreshold;
    uint16_t AcousticLimitRpmThreshold;
    uint16_t FanTargetTemperature;
    uint8_t  FanZeroRpmEnable;
    uint8_t  MaxOpTemp;
    uint8_t  Padding1[2];

    uint16_t GfxVoltageFullCtrlMode;
    uint16_t SocVoltageFullCtrlMode;
    uint16_t GfxclkFullCtrlMode;
    uint16_t UclkFullCtrlMode;
    uint16_t FclkFullCtrlMode;
    int16_t  GfxEdc;
    int16_t  GfxPccLimitControl;
    int16_t  Padding2;

    uint32_t Spare[5];
};

static_assert(sizeof(OverDriveTable_t) == 156u, "OverDriveTable_t size must match smu14_driver_if_v14_0.h");
static_assert(sizeof(OverDriveTableExternal_t) == 156u, "OverDriveTableExternal_t size mismatch");
static_assert(sizeof(OverDriveLimits_t) == 96u, "OverDriveLimits_t size must match smu14_driver_if_v14_0.h");

static_assert(offsetof(OverDriveTable_t, FeatureCtrlMask) == 0u, "OverDriveTable_t.FeatureCtrlMask offset");
static_assert(offsetof(OverDriveTable_t, VoltageOffsetPerZoneBoundary) == 4u, "OverDriveTable_t.VoltageOffsetPerZoneBoundary offset");
static_assert(offsetof(OverDriveTable_t, GfxclkFoffset) == 24u, "OverDriveTable_t.GfxclkFoffset offset");
static_assert(offsetof(OverDriveTable_t, Ppt) == 36u, "OverDriveTable_t.Ppt offset");
static_assert(offsetof(OverDriveTable_t, FanLinearPwmPoints) == 40u, "OverDriveTable_t.FanLinearPwmPoints offset");
static_assert(offsetof(OverDriveTable_t, FanLinearTempPoints) == 46u, "OverDriveTable_t.FanLinearTempPoints offset");
static_assert(offsetof(OverDriveTable_t, FanMinimumPwm) == 52u, "OverDriveTable_t.FanMinimumPwm offset");
static_assert(offsetof(OverDriveTable_t, AcousticTargetRpmThreshold) == 54u, "OverDriveTable_t.AcousticTargetRpmThreshold offset");
static_assert(offsetof(OverDriveTable_t, AcousticLimitRpmThreshold) == 56u, "OverDriveTable_t.AcousticLimitRpmThreshold offset");
static_assert(offsetof(OverDriveTable_t, FanTargetTemperature) == 58u, "OverDriveTable_t.FanTargetTemperature offset");
static_assert(offsetof(OverDriveTable_t, FanZeroRpmEnable) == 60u, "OverDriveTable_t.FanZeroRpmEnable offset");
static_assert(offsetof(OverDriveTable_t, FanZeroRpmStopTemp) == 61u, "OverDriveTable_t.FanZeroRpmStopTemp offset");
static_assert(offsetof(OverDriveTable_t, FanMode) == 62u, "OverDriveTable_t.FanMode offset");
static_assert(offsetof(OverDriveTable_t, MaxOpTemp) == 63u, "OverDriveTable_t.MaxOpTemp offset");
static_assert(offsetof(OverDriveTable_t, MmHubPadding) == 124u, "OverDriveTable_t.MmHubPadding offset");

static_assert(offsetof(OverDriveLimits_t, FeatureCtrlMask) == 0u, "OverDriveLimits_t.FeatureCtrlMask offset");
static_assert(offsetof(OverDriveLimits_t, FanLinearPwmPoints) == 36u, "OverDriveLimits_t.FanLinearPwmPoints offset");
static_assert(offsetof(OverDriveLimits_t, FanLinearTempPoints) == 42u, "OverDriveLimits_t.FanLinearTempPoints offset");
static_assert(offsetof(OverDriveLimits_t, FanMinimumPwm) == 48u, "OverDriveLimits_t.FanMinimumPwm offset");
static_assert(offsetof(OverDriveLimits_t, FanZeroRpmEnable) == 56u, "OverDriveLimits_t.FanZeroRpmEnable offset");
static_assert(offsetof(OverDriveLimits_t, MaxOpTemp) == 57u, "OverDriveLimits_t.MaxOpTemp offset");
static_assert(offsetof(OverDriveLimits_t, Spare) == 76u, "OverDriveLimits_t.Spare offset");

// COMBO_PPTABLE (struct smu_14_0_2_powerplay_table) fixed offsets verified against
// smu_v14_0_2_pptable.h + smu14_driver_if_v14_0.h:
//   smc_pptable (PPTable_t) = 1344
//   PPTable_t.SkuTable      = 28   -> absolute SkuTable offset = 1372, sizeof(SkuTable_t) = 3552
//   SkuTable_t.OverDriveLimitsBasicMin = 2720 -> absolute = 4092
//   SkuTable_t.OverDriveLimitsBasicMax = 2816 -> absolute = 4188
constexpr uint32_t kComboPptableHeaderBytes             = 36u;
constexpr uint32_t kComboPptablePmfwStartOffsetField    = 6u;
constexpr uint32_t kComboPptablePmfwSizeField           = 8u;
constexpr uint32_t kComboPptableSkuStartOffsetField     = 10u;
constexpr uint32_t kComboPptableSkuSizeField            = 12u;
constexpr uint32_t kComboPptableExpectedPmfwStart       = 1344u;
constexpr uint32_t kComboPptableExpectedPmfwSize        = 4468u;
constexpr uint32_t kComboPptableExpectedSkuStart        = 1372u;
constexpr uint32_t kComboPptableExpectedSkuSize         = 3552u;
constexpr uint32_t kSkuTableOdLimitsBasicMinOffset      = 2720u;
constexpr uint32_t kSkuTableOdLimitsBasicMaxOffset      = 2816u;
constexpr uint32_t kComboPptableOdLimitsBasicMinOffset  = kComboPptableExpectedSkuStart + kSkuTableOdLimitsBasicMinOffset;
constexpr uint32_t kComboPptableOdLimitsBasicMaxOffset  = kComboPptableExpectedSkuStart + kSkuTableOdLimitsBasicMaxOffset;

static_assert(kComboPptableOdLimitsBasicMinOffset == 4092u, "COMBO_PPTABLE OverDriveLimitsBasicMin offset");
static_assert(kComboPptableOdLimitsBasicMaxOffset == 4188u, "COMBO_PPTABLE OverDriveLimitsBasicMax offset");
static_assert((kComboPptableOdLimitsBasicMinOffset & 3u) == 0u, "OverDriveLimitsBasicMin must be 4-byte aligned");
static_assert((kComboPptableOdLimitsBasicMaxOffset & 3u) == 0u, "OverDriveLimitsBasicMax must be 4-byte aligned");
static_assert(kComboPptableOdLimitsBasicMaxOffset - kComboPptableOdLimitsBasicMinOffset == sizeof(OverDriveLimits_t),
              "BasicMin and BasicMax must be contiguous");

// Driver IF versions verified to share the smu14_driver_if_v14_0.h PPTable/OD layout
// across SMU 14.0.2 (0x2E..0x33) and SMU 14.0.3 (0x2E..0x36).
constexpr uint32_t kOdVerifiedIfVersions[] = {
    0x2Eu, 0x2Fu, 0x30u, 0x31u, 0x32u, 0x33u, 0x34u, 0x35u, 0x36u,
};

constexpr bool od_if_version_verified(uint32_t ifVer) {
    for (uint32_t v : kOdVerifiedIfVersions) {
        if (v == ifVer) return true;
    }
    return false;
}

// Returns byte offset of SkuTable.OverDriveLimitsBasicMin inside COMBO_PPTABLE,
// or 0 (fail-closed) if ifVer is outside the verified set.
constexpr uint32_t od_limits_offset_in_pptable(uint32_t ifVer, uint32_t *outMaxOffset = nullptr) {
    if (!od_if_version_verified(ifVer)) {
        if (outMaxOffset) *outMaxOffset = 0u;
        return 0u;
    }
    if (outMaxOffset) *outMaxOffset = kComboPptableOdLimitsBasicMaxOffset;
    return kComboPptableOdLimitsBasicMinOffset;
}

constexpr uint16_t read_le16(const uint8_t *buf, uint32_t off) {
    return static_cast<uint16_t>(buf[off]) |
           static_cast<uint16_t>(static_cast<uint16_t>(buf[off + 1u]) << 8);
}

// Validates non-zero COMBO_PPTABLE header offsets against our compiled layout.
// Zero header fields are tolerated because some VBIOS builds leave them unset.
constexpr bool od_pptable_header_consistent(const uint8_t *hdr, uint32_t len,
                                            uint16_t *outPmfwOff = nullptr,
                                            uint16_t *outSkuOff = nullptr,
                                            uint16_t *outSkuSize = nullptr) {
    if (!hdr || len < kComboPptableHeaderBytes) return false;
    const uint16_t pmfwOff = read_le16(hdr, kComboPptablePmfwStartOffsetField);
    const uint16_t skuOff  = read_le16(hdr, kComboPptableSkuStartOffsetField);
    const uint16_t skuSize = read_le16(hdr, kComboPptableSkuSizeField);
    if (outPmfwOff) *outPmfwOff = pmfwOff;
    if (outSkuOff)  *outSkuOff  = skuOff;
    if (outSkuSize) *outSkuSize = skuSize;
    if (pmfwOff != 0u && pmfwOff != kComboPptableExpectedPmfwStart) return false;
    if (skuOff  != 0u && skuOff  != kComboPptableExpectedSkuStart)  return false;
    if (skuSize != 0u && skuSize != kComboPptableExpectedSkuSize)   return false;
    return true;
}

struct OdFanLimits {
    uint32_t featureMaskMin   = 0u;
    uint32_t featureMaskMax   = 0u;
    uint8_t  pwmMin           = 0u;
    uint8_t  pwmMax           = 0u;
    uint8_t  tempMin          = 0u;
    uint8_t  tempMax          = 0u;
    uint8_t  zeroRpmMin       = 0u;
    uint8_t  zeroRpmMax       = 0u;
    bool     fanCurveSupported = false;
    bool     zeroFanSupported  = false;
};

constexpr bool od_parse_fan_limits(const OverDriveLimits_t &minLim,
                                   const OverDriveLimits_t &maxLim,
                                   OdFanLimits *out) {
    if (!out) return false;
    *out = OdFanLimits {};
    out->featureMaskMin = minLim.FeatureCtrlMask;
    out->featureMaskMax = maxLim.FeatureCtrlMask;
    out->pwmMin         = minLim.FanLinearPwmPoints[0];
    out->pwmMax         = maxLim.FanLinearPwmPoints[0];
    out->tempMin        = minLim.FanLinearTempPoints[0];
    out->tempMax        = maxLim.FanLinearTempPoints[0];
    out->zeroRpmMin     = minLim.FanZeroRpmEnable;
    out->zeroRpmMax     = maxLim.FanZeroRpmEnable;

    if (minLim.FeatureCtrlMask == 0u || maxLim.FeatureCtrlMask == 0u) return false;
    const bool curveBit = (maxLim.FeatureCtrlMask & kOdFeatureFanCurveMask) != 0u;
    const bool zeroBit  = (maxLim.FeatureCtrlMask & kOdFeatureZeroFanMask) != 0u;

    const bool tempRangeOk = (out->tempMin != 0u || out->tempMax != 0u) &&
                             out->tempMin < out->tempMax && out->tempMax <= 125u;
    const bool pwmRangeOk  = (out->pwmMin != 0u || out->pwmMax != 0u) &&
                             out->pwmMin <= out->pwmMax && out->pwmMax <= 100u;

    out->fanCurveSupported = curveBit && tempRangeOk && pwmRangeOk;
    out->zeroFanSupported  = zeroBit && out->zeroRpmMax >= 1u;
    return out->fanCurveSupported;
}

struct OdFanCurve {
    uint8_t tempC[kNumOdFanCurvePoints]  = {};
    uint8_t pwmPct[kNumOdFanCurvePoints] = {};
};

struct OdFanDecode {
    uint32_t featureCtrlMask = 0u;
    uint8_t  fanMode         = 0u;
    uint8_t  zeroRpmEnable   = 0u;
    uint8_t  zeroRpmStopTemp = 0u;
    uint8_t  tempC[kNumOdFanMaxPoints]  = {};
    uint8_t  pwmPct[kNumOdFanMaxPoints] = {};
};

constexpr void od_decode_fan(const OverDriveTable_t &tbl, OdFanDecode *out) {
    if (!out) return;
    out->featureCtrlMask = tbl.FeatureCtrlMask;
    out->fanMode         = tbl.FanMode;
    out->zeroRpmEnable   = tbl.FanZeroRpmEnable;
    out->zeroRpmStopTemp = tbl.FanZeroRpmStopTemp;
    for (uint32_t i = 0u; i < kNumOdFanMaxPoints; ++i) {
        out->tempC[i]  = tbl.FanLinearTempPoints[i];
        out->pwmPct[i] = tbl.FanLinearPwmPoints[i];
    }
}

// Encodes a manual linear fan curve over baseline. FeatureCtrlMask is set
// explicitly to only FAN_CURVE (and ZERO_FAN when supported) so no unrelated
// clock/voltage/power OD bits can ever leak from baseline.
constexpr void od_encode_fan_manual(const OverDriveTable_t &baseline,
                                    const OdFanCurve &curve,
                                    bool zeroFanSupported,
                                    OverDriveTable_t *out) {
    if (!out) return;
    *out = baseline;
    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        out->FanLinearTempPoints[i] = curve.tempC[i];
        out->FanLinearPwmPoints[i]  = curve.pwmPct[i];
    }
    out->FanMode = kFanModeManualLinear;
    if (zeroFanSupported) {
        out->FanZeroRpmEnable = 0u;
    }
    out->FeatureCtrlMask = kOdFeatureFanCurveMask |
                           (zeroFanSupported ? kOdFeatureZeroFanMask : 0u);
}

// Encodes 0% request as firmware AUTO + FanZeroRpmEnable=1 (stop temperature stays
// firmware-gated by FanZeroRpmStopTemp from baseline).
constexpr void od_encode_fan_zero_rpm_auto(const OverDriveTable_t &baseline,
                                           bool zeroFanSupported,
                                           OverDriveTable_t *out) {
    if (!out) return;
    *out = baseline;
    for (uint32_t i = 0u; i < kNumOdFanMaxPoints; ++i) {
        out->FanLinearTempPoints[i] = baseline.FanLinearTempPoints[i];
        out->FanLinearPwmPoints[i]  = baseline.FanLinearPwmPoints[i];
    }
    out->FanMode = kFanModeAuto;
    if (zeroFanSupported) {
        out->FanZeroRpmEnable   = 1u;
        out->FanZeroRpmStopTemp = baseline.FanZeroRpmStopTemp;
    }
    out->FeatureCtrlMask = kOdFeatureFanCurveMask |
                           (zeroFanSupported ? kOdFeatureZeroFanMask : 0u);
}

// Encodes full restore to firmware AUTO using baseline curve and zero-RPM fields.
constexpr void od_encode_fan_restore_auto(const OverDriveTable_t &baseline,
                                          bool zeroFanSupported,
                                          OverDriveTable_t *out) {
    if (!out) return;
    *out = baseline;
    for (uint32_t i = 0u; i < kNumOdFanMaxPoints; ++i) {
        out->FanLinearTempPoints[i] = baseline.FanLinearTempPoints[i];
        out->FanLinearPwmPoints[i]  = baseline.FanLinearPwmPoints[i];
    }
    out->FanMode            = kFanModeAuto;
    out->FanZeroRpmEnable   = baseline.FanZeroRpmEnable;
    out->FanZeroRpmStopTemp = baseline.FanZeroRpmStopTemp;
    out->FeatureCtrlMask    = kOdFeatureFanCurveMask |
                              (zeroFanSupported ? kOdFeatureZeroFanMask : 0u);
}

constexpr bool od_verify_readback_manual(const OverDriveTable_t &expected,
                                         const OverDriveTable_t &actual) {
    if (actual.FanMode != kFanModeManualLinear) return false;
    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        if (actual.FanLinearTempPoints[i] != expected.FanLinearTempPoints[i]) return false;
        if (actual.FanLinearPwmPoints[i]  != expected.FanLinearPwmPoints[i])  return false;
    }
    return true;
}

constexpr bool od_verify_readback_auto(const OverDriveTable_t &actual) {
    return actual.FanMode == kFanModeAuto;
}

constexpr const char *od_fail_name(uint32_t code) {
    switch (code) {
    case 0u:  return "OD_NO_ERROR";
    case 1u:  return "OD_REQUEST_ADVANCED_NOT_SUPPORTED";
    case 2u:  return "OD_UNSUPPORTED_FEATURE";
    case 3u:  return "OD_INVALID_FEATURE_COMBO_ERROR";
    case 8u:  return "OD_FAN_MIN_PWM_ERROR";
    case 9u:  return "OD_FAN_ACOUSTIC_TARGET_ERROR";
    case 10u: return "OD_FAN_ACOUSTIC_LIMIT_ERROR";
    case 11u: return "OD_FAN_TARGET_TEMP_ERROR";
    case 12u: return "OD_FAN_ZERO_RPM_STOP_TEMP_ERROR";
    case 13u: return "OD_FAN_CURVE_PWM_ERROR";
    case 14u: return "OD_FAN_CURVE_TEMP_ERROR";
    default:  return "OD_OTHER_ERROR";
    }
}

} // namespace amdgpu::smu14_od
