// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Comprehensive unit tests for SMU 14.0.2 (Navi 44) & SMU 14.0.3 (Navi 48)
// 5-point fan curves, Zero-RPM hysteresis, PPT power limits, composite OD
// encoding/readback, S3 suspend/resume re-apply, thermal override safety,
// and admin-only fail-closed checks.

#include "amd/garnet_fan_control_pure.h"
#include "amd/smu14_od_pure.h"
#include "GarnetUserClientABI.h"

#include <cstdio>
#include <cstdint>
#include <cstring>

namespace {

using namespace amdgpu::smu14_od;
using namespace garnet_fan;

unsigned gRun  = 0u;
unsigned gFail = 0u;

void expect(bool cond, const char *what) {
    ++gRun;
    if (!cond) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %llu want %llu\n",
                    what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

void expect_s(const char *what, int64_t got, int64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %lld want %lld\n",
                    what,
                    static_cast<long long>(got),
                    static_cast<long long>(want));
    }
}

struct SkuFixture {
    const char      *name;
    uint32_t         smuVerId;
    uint32_t         ifVer;
    OverDriveLimits_t minLim;
    OverDriveLimits_t maxLim;
    OverDriveTable_t  baseline;
};

SkuFixture make_navi44_sku() {
    SkuFixture f {};
    f.name     = "Navi44-SMU14.0.2";
    f.smuVerId = kOdSmuVersion14_0_2;
    f.ifVer    = 0x33u;
    f.minLim.FeatureCtrlMask        = 1u;
    f.maxLim.FeatureCtrlMask        = kOdFeatureFanCurveMask | kOdFeatureZeroFanMask | kOdFeaturePptMask;
    f.minLim.FanLinearPwmPoints[0]  = 25u;
    f.maxLim.FanLinearPwmPoints[0]  = 100u;
    f.minLim.FanLinearTempPoints[0] = 30u;
    f.maxLim.FanLinearTempPoints[0] = 100u;
    f.minLim.FanZeroRpmEnable       = 0u;
    f.maxLim.FanZeroRpmEnable       = 1u;
    f.minLim.Ppt                    = -30;
    f.maxLim.Ppt                    = 10;

    // Deliberately populate unrelated OD bits/fields to prove no leakage.
    f.baseline.FeatureCtrlMask = 0x3FFFu;
    f.baseline.GfxclkFoffset   = -40;
    f.baseline.VddGfxVmax      = 1100u;
    f.baseline.Ppt             = 0;
    const uint8_t bt[6] = { 35u, 50u, 65u, 80u, 95u, 100u };
    const uint8_t bp[6] = { 25u, 35u, 50u, 75u, 100u, 100u };
    for (uint32_t i = 0u; i < 6u; ++i) {
        f.baseline.FanLinearTempPoints[i] = bt[i];
        f.baseline.FanLinearPwmPoints[i]  = bp[i];
    }
    f.baseline.FanZeroRpmEnable   = 1u;
    f.baseline.FanZeroRpmStopTemp = 50u;
    f.baseline.FanMode            = kFanModeAuto;
    return f;
}

SkuFixture make_navi48_sku() {
    SkuFixture f {};
    f.name     = "Navi48-SMU14.0.3";
    f.smuVerId = kOdSmuVersion14_0_3;
    f.ifVer    = 0x36u;
    f.minLim.FeatureCtrlMask        = 1u;
    f.maxLim.FeatureCtrlMask        = kOdFeatureFanCurveMask | kOdFeatureZeroFanMask | kOdFeaturePptMask;
    f.minLim.FanLinearPwmPoints[0]  = 15u;
    f.maxLim.FanLinearPwmPoints[0]  = 100u;
    f.minLim.FanLinearTempPoints[0] = 25u;
    f.maxLim.FanLinearTempPoints[0] = 110u;
    f.minLim.FanZeroRpmEnable       = 0u;
    f.maxLim.FanZeroRpmEnable       = 1u;
    f.minLim.Ppt                    = -25;
    f.maxLim.Ppt                    = 15;

    f.baseline.FeatureCtrlMask = 0x3FFFu;
    f.baseline.UclkFmax        = 1260u;
    f.baseline.Ppt             = 0;
    const uint8_t bt[6] = { 30u, 48u, 64u, 78u, 92u, 105u };
    const uint8_t bp[6] = { 18u, 30u, 45u, 70u, 95u, 100u };
    for (uint32_t i = 0u; i < 6u; ++i) {
        f.baseline.FanLinearTempPoints[i] = bt[i];
        f.baseline.FanLinearPwmPoints[i]  = bp[i];
    }
    f.baseline.FanZeroRpmEnable   = 1u;
    f.baseline.FanZeroRpmStopTemp = 52u;
    f.baseline.FanMode            = kFanModeAuto;
    return f;
}

void test_multi_sku_if_ceilings_and_limits() {
    // Split SMU IF ceilings: 14.0.2 (Navi 44) tops out at 0x33; 14.0.3 (Navi 48) reaches 0x36.
    for (uint32_t v = 0x2Eu; v <= 0x33u; ++v) {
        uint32_t maxOff = 0u;
        expect_u("SMU 14.0.2 verified IF offset",
                 od_limits_offset_in_pptable_for_smu(v, kOdSmuVersion14_0_2, &maxOff), 4092u);
        expect_u("SMU 14.0.2 verified IF max offset", maxOff, 4188u);
    }
    for (uint32_t v = 0x34u; v <= 0x36u; ++v) {
        uint32_t maxOff = 999u;
        expect_u("SMU 14.0.2 rejects Navi48-only IF version",
                 od_limits_offset_in_pptable_for_smu(v, kOdSmuVersion14_0_2, &maxOff), 0u);
        expect_u("SMU 14.0.2 fail-closed maxOff", maxOff, 0u);
        expect_u("SMU 14.0.3 accepts 0x34..0x36",
                 od_limits_offset_in_pptable_for_smu(v, kOdSmuVersion14_0_3, &maxOff), 4092u);
        expect_u("SMU 14.0.3 maxOff", maxOff, 4188u);
    }
    expect_u("Unknown SMU version fails closed",
             od_limits_offset_in_pptable_for_smu(0x30u, kOdSmuVersionUnknown, nullptr), 0u);
    expect_u("SMU 14.0.3 rejects 0x37",
             od_limits_offset_in_pptable_for_smu(0x37u, kOdSmuVersion14_0_3, nullptr), 0u);

    // Navi 44 and Navi 48 PPT + fan limits parse distinct hardware ranges dynamically.
    const SkuFixture n44 = make_navi44_sku();
    const SkuFixture n48 = make_navi48_sku();

    OdFanLimits fl44 {}, fl48 {};
    OdPptLimits pl44 {}, pl48 {};
    expect(od_parse_fan_limits(n44.minLim, n44.maxLim, &fl44), "Navi 44 fan limits parse");
    expect(od_parse_ppt_limits(n44.minLim, n44.maxLim, &pl44), "Navi 44 PPT limits parse");
    expect_s("Navi 44 pptMin", pl44.pptMinPct, -30);
    expect_s("Navi 44 pptMax", pl44.pptMaxPct, 10);

    expect(od_parse_fan_limits(n48.minLim, n48.maxLim, &fl48), "Navi 48 fan limits parse");
    expect(od_parse_ppt_limits(n48.minLim, n48.maxLim, &pl48), "Navi 48 PPT limits parse");
    expect_s("Navi 48 pptMin", pl48.pptMinPct, -25);
    expect_s("Navi 48 pptMax", pl48.pptMaxPct, 15);
    expect_u("Navi 48 pwmMin", fl48.pwmMin, 15u);
    expect_u("Navi 48 tempMax", fl48.tempMax, 110u);

    // Locked / unsupported / corrupt PPT tables fail closed.
    OverDriveLimits_t lockedMin = n44.minLim, lockedMax = n44.maxLim;
    lockedMin.Ppt = 0;
    lockedMax.Ppt = 0;
    OdPptLimits badPpt {};
    expect(!od_parse_ppt_limits(lockedMin, lockedMax, &badPpt), "0..0 locked PPT fails closed");

    OverDriveLimits_t noBitMax = n44.maxLim;
    noBitMax.FeatureCtrlMask &= ~kOdFeaturePptMask;
    expect(!od_parse_ppt_limits(n44.minLim, noBitMax, &badPpt), "missing PPT feature bit fails closed");

    OverDriveLimits_t corruptMin = n44.minLim, corruptMax = n44.maxLim;
    corruptMin.Ppt = -120;
    expect(!od_parse_ppt_limits(corruptMin, corruptMax, &badPpt), "corrupt <-90% PPT fails closed");
    corruptMin.Ppt = 5;
    corruptMax.Ppt = 15;
    expect(!od_parse_ppt_limits(corruptMin, corruptMax, &badPpt), "PPT range excluding stock 0% fails closed");
}

void test_five_point_curve_validation_clamping_and_interpolation() {
    const SkuFixture n44 = make_navi44_sku();
    const SkuFixture n48 = make_navi48_sku();
    OdFanLimits fl44 {}, fl48 {};
    expect(od_parse_fan_limits(n44.minLim, n44.maxLim, &fl44), "parse fl44");
    expect(od_parse_fan_limits(n48.minLim, n48.maxLim, &fl48), "parse fl48");

    const OdFanCurve good44 = { { 40u, 55u, 70u, 80u, 90u }, { 25u, 40u, 60u, 80u, 100u } };
    expect_u("valid Navi 44 5-point curve accepted",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, good44, 5u)),
             static_cast<uint64_t>(OdValidationError::Ok));

    // Exact point count required.
    expect_u("4-point curve rejected",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, good44, 4u)),
             static_cast<uint64_t>(OdValidationError::BadPointCount));
    expect_u("6-point curve rejected",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, good44, 6u)),
             static_cast<uint64_t>(OdValidationError::BadPointCount));

    // Non-monotonic temperatures rejected (equal and decreasing).
    OdFanCurve eqTemp = good44;
    eqTemp.tempC[2] = eqTemp.tempC[1];
    expect_u("equal temp rejected",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, eqTemp, 5u)),
             static_cast<uint64_t>(OdValidationError::TempNotMonotonic));

    OdFanCurve decTemp = good44;
    decTemp.tempC[3] = 65u;
    expect_u("decreasing temp rejected",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, decTemp, 5u)),
             static_cast<uint64_t>(OdValidationError::TempNotMonotonic));

    // Decreasing PWM rejected; flat PWM allowed.
    OdFanCurve decPwm = good44;
    decPwm.pwmPct[2] = 35u;
    expect_u("decreasing pwm rejected",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, decPwm, 5u)),
             static_cast<uint64_t>(OdValidationError::PwmNotMonotonic));

    OdFanCurve flatPwm = { { 40u, 55u, 70u, 80u, 90u }, { 40u, 40u, 40u, 75u, 100u } };
    expect_u("flat non-decreasing pwm accepted",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, flatPwm, 5u)),
             static_cast<uint64_t>(OdValidationError::Ok));

    // Navi 48 curve with 25C/18% and 108C is valid on Navi 48, rejected on Navi 44.
    const OdFanCurve n48Only = { { 25u, 45u, 65u, 85u, 108u }, { 18u, 32u, 50u, 75u, 100u } };
    expect_u("Navi 48 range curve accepted on Navi 48",
             static_cast<uint64_t>(od_validate_fan_curve(fl48, n48Only, 5u)),
             static_cast<uint64_t>(OdValidationError::Ok));
    expect_u("Navi 48 curve rejected on narrower Navi 44 temp bounds",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, n48Only, 5u)),
             static_cast<uint64_t>(OdValidationError::TempOutOfRange));

    // Clamping produces a valid curve inside SKU bounds.
    const OdFanCurve clamped = od_clamp_fan_curve(fl44, n48Only);
    expect_u("clamped curve passes Navi 44 validation",
             static_cast<uint64_t>(od_validate_fan_curve(fl44, clamped, 5u)),
             static_cast<uint64_t>(OdValidationError::Ok));
    expect_u("clamped temp[0] == 30", clamped.tempC[0], 30u);
    expect_u("clamped temp[4] == 100", clamped.tempC[4], 100u);
    expect_u("clamped pwm[0] == 25", clamped.pwmPct[0], 25u);

    // Piecewise-linear interpolation checks.
    expect_u("interp below T0 clamps to P0", od_curve_interpolate_pwm(good44, 20), 25u);
    expect_u("interp at T0 == P0", od_curve_interpolate_pwm(good44, 40), 25u);
    expect_u("interp midpoint 40..55 (47C) -> 32%", od_curve_interpolate_pwm(good44, 47), 32u);
    expect_u("interp midpoint 70..80 (75C) -> 70%", od_curve_interpolate_pwm(good44, 75), 70u);
    expect_u("interp above T4 clamps to P4", od_curve_interpolate_pwm(good44, 110), 100u);
}

void test_zero_rpm_hysteresis_bounds_and_tracker() {
    const SkuFixture n44 = make_navi44_sku();
    OdFanLimits fl44 {};
    expect(od_parse_fan_limits(n44.minLim, n44.maxLim, &fl44), "parse fl44");
    const OdFanCurve curve = { { 55u, 65u, 75u, 85u, 95u }, { 30u, 45u, 65u, 85u, 100u } };

    uint8_t resolved = 0u;
    OdZeroRpmConfig cfg { true, 48u, 5u };
    expect_u("valid Zero-RPM stop=48 hyst=5 with start=55",
             static_cast<uint64_t>(od_validate_zero_rpm(fl44, 50u, cfg, true, curve, &resolved)),
             static_cast<uint64_t>(OdValidationError::Ok));
    expect_u("resolved stopTemp == 48", resolved, 48u);

    // Derived stop temp from curve start - hysteresis when stopTempC == 0.
    OdZeroRpmConfig derivedCfg { true, 0u, 8u };
    expect_u("derived Zero-RPM stopTemp = 55 - 8 = 47",
             static_cast<uint64_t>(od_validate_zero_rpm(fl44, 50u, derivedCfg, true, curve, &resolved)),
             static_cast<uint64_t>(OdValidationError::Ok));
    expect_u("resolved derived stopTemp == 47", resolved, 47u);

    // Reject stop + hysteresis > curve start.
    OdZeroRpmConfig badStart { true, 52u, 5u };
    expect_u("stop + hyst > start rejected",
             static_cast<uint64_t>(od_validate_zero_rpm(fl44, 50u, badStart, true, curve, &resolved)),
             static_cast<uint64_t>(OdValidationError::ZeroRpmStopAboveStart));

    // Reject hysteresis > kZeroRpmHysteresisMaxC (25).
    OdZeroRpmConfig badHyst { true, 40u, 26u };
    expect_u("hysteresis > 25 rejected",
             static_cast<uint64_t>(od_validate_zero_rpm(fl44, 50u, badHyst, true, curve, &resolved)),
             static_cast<uint64_t>(OdValidationError::ZeroRpmHysteresisOutOfRange));

    // Reject stopTemp above thermal safety ceiling (85C).
    OdZeroRpmConfig badStop { true, 88u, 0u };
    expect_u("stopTemp > 85C rejected",
             static_cast<uint64_t>(od_validate_zero_rpm(fl44, 50u, badStop, false, curve, &resolved)),
             static_cast<uint64_t>(OdValidationError::ZeroRpmStopTempOutOfRange));

    // Reject Zero-RPM enable when hardware does not advertise zeroFanSupported.
    OdFanLimits noZero = fl44;
    noZero.zeroFanSupported = false;
    expect_u("Zero-RPM enable on unsupported SKU fails closed",
             static_cast<uint64_t>(od_validate_zero_rpm(noZero, 50u, cfg, true, curve, &resolved)),
             static_cast<uint64_t>(OdValidationError::ZeroRpmUnsupported));

    // Stateful hysteresis sweep: stop=45C, hysteresis=7C -> start=52C.
    ZeroRpmHysteresisTracker trk {};
    expect_u("cool 44C enters stopped (0%)", trk.evaluate(44, curve, true, 45u, 7u), 0u);
    expect(trk.fanStopped, "tracker is stopped at 44C");
    expect_u("rising 48C stays stopped inside deadband", trk.evaluate(48, curve, true, 45u, 7u), 0u);
    expect_u("rising 51C stays stopped just below start", trk.evaluate(51, curve, true, 45u, 7u), 0u);
    expect_u("rising 52C spins up to curve PWM (30%)", trk.evaluate(52, curve, true, 45u, 7u), 30u);
    expect(!trk.fanStopped, "tracker is spinning at 52C");
    expect_u("cooling 46C stays spinning above stopTemp", trk.evaluate(46, curve, true, 45u, 7u), 30u);
    expect_u("cooling 45C stops fan (0%)", trk.evaluate(45, curve, true, 45u, 7u), 0u);
    expect(trk.fanStopped, "tracker stopped again at 45C");
}

void test_ppt_clamping_watts_conversion_and_composite_encoding() {
    const SkuFixture n44 = make_navi44_sku();
    const SkuFixture n48 = make_navi48_sku();
    OdFanLimits fl44 {}, fl48 {};
    OdPptLimits pl44 {}, pl48 {};
    expect(od_parse_fan_limits(n44.minLim, n44.maxLim, &fl44), "fl44");
    expect(od_parse_ppt_limits(n44.minLim, n44.maxLim, &pl44), "pl44");
    expect(od_parse_fan_limits(n48.minLim, n48.maxLim, &fl48), "fl48");
    expect(od_parse_ppt_limits(n48.minLim, n48.maxLim, &pl48), "pl48");

    expect_s("Navi 44 clamp -50% -> -30%", od_clamp_ppt_pct(pl44, -50), -30);
    expect_s("Navi 44 clamp +25% -> +10%", od_clamp_ppt_pct(pl44, 25), 10);
    expect_s("Navi 48 clamp +25% -> +15%", od_clamp_ppt_pct(pl48, 25), 15);
    expect(od_ppt_in_range(pl48, 15) && !od_ppt_in_range(pl44, 15),
           "+15% valid on Navi 48, rejected on Navi 44");

    // Watts conversion fails closed when stockPptW == 0 (never fabricates SKU watts).
    int16_t pctOut = 99;
    expect(!od_ppt_watts_to_pct(180u, 0u, pl44, &pctOut), "stockPptW==0 fails closed");
    expect_u("pct_to_watts with stockPptW==0 returns 0", od_ppt_pct_to_watts(-10, 0u), 0u);

    // When hardware stockPptW is known (e.g. 300 W on a Navi 48 board), converts accurately.
    expect(od_ppt_watts_to_pct(255u, 300u, pl48, &pctOut), "255W of 300W -> -15%");
    expect_s("255W of 300W pct == -15", pctOut, -15);
    expect_u("-15% of 300W == 255W", od_ppt_pct_to_watts(-15, 300u), 255u);
    expect(!od_ppt_watts_to_pct(400u, 300u, pl48, &pctOut), "400W (+33%) rejected beyond +15% bound");

    // Composite OD encoding preserves unrelated baseline fields & sets ONLY managed bits.
    OdCompositeDesired des {};
    des.fanManualCurve  = true;
    des.curve           = { { 40u, 55u, 70u, 80u, 90u }, { 25u, 40u, 60u, 80u, 100u } };
    des.zeroRpmOverride = true;
    des.zeroRpmEnable   = true;
    des.zeroRpmStopTemp = 35u;
    des.pptActive       = true;
    des.includePptMask  = true;
    des.pptOffsetPct    = -15;

    OverDriveTable_t enc {};
    expect(od_encode_composite(n44.baseline, fl44, pl44, des, &enc), "composite encode succeeds");
    expect_u("composite FeatureCtrlMask contains ONLY FAN_CURVE|ZERO_FAN|PPT",
             enc.FeatureCtrlMask, kOdManagedFeatureMask);
    expect_u("no non-managed OD bits leaked", enc.FeatureCtrlMask & ~kOdManagedFeatureMask, 0u);
    expect_s("encoded Ppt == -15", enc.Ppt, -15);
    expect_u("encoded FanZeroRpmEnable == 1", enc.FanZeroRpmEnable, 1u);
    expect_u("encoded FanZeroRpmStopTemp == 35", enc.FanZeroRpmStopTemp, 35u);
    expect_s("baseline GfxclkFoffset preserved verbatim", enc.GfxclkFoffset, -40);
    expect_u("baseline VddGfxVmax preserved verbatim", enc.VddGfxVmax, 1100u);

    expect(od_verify_readback_composite(enc, enc, true, true, true), "exact composite readback passes");

    OverDriveTable_t badPptRb = enc;
    badPptRb.Ppt = 0;
    expect(!od_verify_readback_composite(enc, badPptRb, true, true, true), "tampered PPT readback fails");

    OverDriveTable_t badStopRb = enc;
    badStopRb.FanZeroRpmStopTemp = 50u;
    expect(!od_verify_readback_composite(enc, badStopRb, true, true, true), "tampered Zero-RPM stop temp fails");
}

void test_arbiter_admin_gate_transactional_override_s3_and_reset() {
    const SkuFixture n48 = make_navi48_sku();
    OdFanLimits fl48 {};
    OdPptLimits pl48 {};
    expect(od_parse_fan_limits(n48.minLim, n48.maxLim, &fl48), "fl48");
    expect(od_parse_ppt_limits(n48.minLim, n48.maxLim, &pl48), "pl48");

    FanArbiter arb {};
    arb.reset_init_od(true, true, FanReason::Ok, fl48, pl48, n48.baseline, n48.ifVer, n48.smuVerId);

    // 1. Admin-only trust boundary: non-admin fails closed with zero mutation.
    RDNA4OdRequest req {};
    req.version               = RDNA4_OD_ABI_VERSION;
    req.op                    = RDNA4_OD_OP_SET_ALL;
    req.flags                 = RDNA4_OD_FLAG_HAS_FAN_CURVE | RDNA4_OD_FLAG_HAS_ZERO_RPM | RDNA4_OD_FLAG_HAS_PPT;
    req.point_count           = 5u;
    const uint8_t t5[5]       = { 45u, 60u, 72u, 84u, 96u };
    const uint8_t p5[5]       = { 20u, 35u, 55u, 75u, 95u };
    for (uint32_t i = 0u; i < 5u; ++i) {
        req.curve_temp_c[i]  = t5[i];
        req.curve_pwm_pct[i] = p5[i];
    }
    req.zero_rpm_enable       = 1u;
    req.zero_rpm_stop_temp_c  = 40u;
    req.zero_rpm_hysteresis_c = 5u;
    req.ppt_offset_pct        = 10;

    bool needsWrite = false;
    OdCompositeDesired desired {};
    OdValidationError err = OdValidationError::Ok;
    expect(!arb.request_od_set(req, GARNET_FAN_SRC_CLI, /*hasAdminPrivilege=*/false,
                               1ull, 1000000000ull, true, &needsWrite, &desired, &err),
           "non-admin OD write refused");
    expect_u("non-admin error is AdminRequired",
             static_cast<uint64_t>(err), static_cast<uint64_t>(OdValidationError::AdminRequired));
    expect(!needsWrite && !arb.customCurveActive && !arb.pptActive, "non-admin mutates zero state");

    // 2. Transactional failure: invalid PPT in SET_ALL must NOT apply the valid fan curve.
    RDNA4OdRequest badAll = req;
    badAll.ppt_offset_pct = 20; // > Navi 48 +15% max
    expect(!arb.request_od_set(badAll, GARNET_FAN_SRC_CLI, true,
                               1ull, 1000000000ull, true, &needsWrite, &desired, &err),
           "SET_ALL with OOB PPT fails closed");
    expect_u("error is PptOutOfRange",
             static_cast<uint64_t>(err), static_cast<uint64_t>(OdValidationError::PptOutOfRange));
    expect(!arb.customCurveActive && !arb.pptActive && arb.mode == FanMode::Auto,
           "failed SET_ALL leaves arbiter untouched");

    // 3. Trailing unused curve slots must be zero.
    RDNA4OdRequest badPad = req;
    badPad.curve_temp_c[5] = 100u;
    expect(!arb.request_od_set(badPad, GARNET_FAN_SRC_CLI, true,
                               1ull, 1000000000ull, true, &needsWrite, &desired, &err),
           "non-zero trailing curve_temp_c[5] rejected");

    // 4. Valid admin SET_ALL applies curve + Zero-RPM hysteresis + +10% PPT atomically.
    const uint64_t t0 = 1000000000ull;
    expect(arb.request_od_set(req, GARNET_FAN_SRC_CLI, true,
                              1ull, t0, true, &needsWrite, &desired, &err),
           "valid admin SET_ALL succeeds");
    expect(needsWrite && arb.customCurveActive && arb.zeroRpmEnable && arb.pptActive,
           "all 3 OD features active");
    expect_u("stopTemp == 40", arb.zeroRpmStopTempC, 40u);
    expect_u("hysteresis == 5", arb.zeroRpmHysteresisC, 5u);
    expect_s("pptOffset == +10", arb.pptOffsetPct, 10);

    // 5. Thermal override clamps positive PPT (+10% -> 0%) and restores fan AUTO;
    //    hysteresis release restores exact custom 5-point curve AND +10% PPT.
    FanAction act = FanAction::None;
    OdFanCurve outCurve {};
    arb.on_watchdog_tick(t0 + 1000000000ull, true, true, 82, true, 100, true, 85, true, &act, &outCurve);
    expect_u("hotspot 100 triggers override restore AUTO",
             static_cast<uint64_t>(act), static_cast<uint64_t>(FanAction::WriteRestoreAuto));
    const OdCompositeDesired ovDesired = arb.build_composite_desired();
    expect(!ovDesired.fanManualCurve && ovDesired.pptActive && ovDesired.pptOffsetPct == 0,
           "thermal override restores fan AUTO and clamps positive PPT to 0%");

    arb.on_watchdog_tick(t0 + 2000000000ull, true, true, 72, true, 88, true, 80, true, &act, &outCurve);
    expect_u("cool release restores Manual custom curve",
             static_cast<uint64_t>(act), static_cast<uint64_t>(FanAction::WriteManualCurve));
    expect_u("restored custom curve[2] temp == 72", outCurve.tempC[2], 72u);
    expect_u("restored custom curve[2] pwm == 55", outCurve.pwmPct[2], 55u);
    const OdCompositeDesired recDesired = arb.build_composite_desired();
    expect(recDesired.fanManualCurve && recDesired.pptActive && recDesired.pptOffsetPct == 10,
           "recovery restores custom 5-point curve and +10% PPT");

    // 6. S3 suspend snapshots persistent profile with zero SMU writes, then S3 resume
    //    re-validates and re-applies cleanly.
    arb.on_power_event(PowerEvent::S3Suspend);
    expect(arb.suspended && !arb.baselineValid && arb.mode == FanMode::Auto && !arb.pptActive,
           "S3Suspend resets live state safely");
    expect(arb.savedS3Profile.valid && arb.savedS3Profile.customCurve && arb.savedS3Profile.pptActive,
           "S3Suspend snapshots persistent custom curve + PPT");

    arb.on_power_event(PowerEvent::ResumeReady);
    arb.reset_init_od(true, true, FanReason::Ok, fl48, pl48, n48.baseline, n48.ifVer, n48.smuVerId);
    OdCompositeDesired s3Des {};
    expect(arb.plan_s3_reapply(t0 + 5000000000ull, true, &s3Des), "S3 resume plans re-apply");
    expect(s3Des.fanManualCurve && s3Des.zeroRpmEnable && s3Des.zeroRpmStopTemp == 40u &&
           s3Des.pptActive && s3Des.pptOffsetPct == 10,
           "S3 resume restores exact 5-point curve, Zero-RPM stop temp, and PPT offset");
    expect_u("s3ReapplyCount incremented to 1", arb.s3ReapplyCount, 1u);
    expect(!arb.plan_s3_reapply(t0 + 6000000000ull, true, &s3Des), "S3 re-apply is one-shot");

    // 7. Reset-to-stock clears curve, Zero-RPM override, PPT, and S3 profile.
    RDNA4OdRequest resetReq {};
    resetReq.version = RDNA4_OD_ABI_VERSION;
    resetReq.op      = RDNA4_OD_OP_RESET_STOCK;
    expect(arb.request_od_set(resetReq, GARNET_FAN_SRC_CLI, true,
                              1ull, t0 + 7000000000ull, true, &needsWrite, &desired, &err),
           "reset-to-stock succeeds");
    expect(needsWrite && !desired.fanManualCurve && !desired.pptActive && desired.includePptMask,
           "reset-to-stock writes stock AUTO + stock PPT");
    expect(arb.mode == FanMode::Auto && !arb.customCurveActive && !arb.pptActive && arb.pptOffsetPct == 0,
           "arbiter back to stock");

    // 8. Leased OD profile does NOT persist across S3 suspend, and restores on clientClose.
    RDNA4OdRequest leasedReq = req;
    leasedReq.flags |= RDNA4_OD_FLAG_LEASE;
    expect(arb.request_od_set(leasedReq, GARNET_FAN_SRC_CLI, true,
                              777ull, t0 + 8000000000ull, true, &needsWrite, &desired, &err),
           "leased OD write succeeds");
    bool resetPpt = false;
    arb.on_client_close(777ull, true, &act, &resetPpt);
    expect_u("leased clientClose restores AUTO", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::WriteRestoreAuto));
    expect(resetPpt && !arb.pptActive && arb.mode == FanMode::Auto,
           "leased clientClose also resets leased PPT");

    // 9. RDNA4OdState snapshot encodes Navi 48 capabilities and live bounds accurately.
    const RDNA4OdState snap = arb.to_od_state(1450u, 38u, 220u, 245u);
    expect_u("od_state caps_mask has all 3 bits",
             snap.caps_mask, RDNA4_OD_CAP_FAN_CURVE | RDNA4_OD_CAP_ZERO_RPM | RDNA4_OD_CAP_PPT);
    expect_u("od_state smu_version_id == Navi 48 (2)", snap.smu_version_id, kOdSmuVersion14_0_3);
    expect_s("od_state ppt_min_pct == -25", snap.ppt_min_pct, -25);
    expect_s("od_state ppt_max_pct == +15", snap.ppt_max_pct, 15);
    expect_u("od_state socket_power_w == 220", snap.socket_power_w, 220u);
    expect_u("od_state board_power_w == 245", snap.board_power_w, 245u);
    expect_u("od_state s3_reapply_count == 1", snap.s3_reapply_count, 1u);
}

} // namespace

int main() {
    test_multi_sku_if_ceilings_and_limits();
    test_five_point_curve_validation_clamping_and_interpolation();
    test_zero_rpm_hysteresis_bounds_and_tracker();
    test_ppt_clamping_watts_conversion_and_composite_encoding();
    test_arbiter_admin_gate_transactional_override_s3_and_reset();
    std::printf("smu14_fan_ppt_test: %u checks, %u failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
