// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

#include "smc_keys_pure.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace garnet_smc;

static_assert(sizeof(GarnetFanState) == 48u, "GarnetFanState must be 48 bytes");
static_assert(sizeof(GarnetSmcOpsV1) == 48u, "GarnetSmcOpsV1 must be 48 bytes");
static_assert(sizeof(GarnetSmcOpsV2) == 56u, "GarnetSmcOpsV2 must be 56 bytes");

static void test_sp78_encoding() {
    uint8_t buf[2] = {};

    smc_encode_sp78(0, buf);
    assert(buf[0] == 0x00u && buf[1] == 0x00u);
    assert(smc_decode_sp78_int(buf) == 0);

    smc_encode_sp78(64, buf);
    assert(buf[0] == 0x40u && buf[1] == 0x00u);
    assert(smc_decode_sp78_int(buf) == 64);

    smc_encode_sp78(125, buf);
    assert(buf[0] == 0x7Du && buf[1] == 0x00u);
    assert(smc_decode_sp78_int(buf) == 125);

    // Positive saturation at +127 C (prevents Q7.8 sign wrap).
    smc_encode_sp78(200, buf);
    assert(buf[0] == 0x7Fu && buf[1] == 0x00u);
    assert(smc_decode_sp78_int(buf) == 127);

    // Negative values and negative saturation at -128 C.
    smc_encode_sp78(-1, buf);
    assert(buf[0] == 0xFFu && buf[1] == 0x00u);
    assert(smc_decode_sp78_int(buf) == -1);

    smc_encode_sp78(-25, buf);
    assert(buf[0] == 0xE7u && buf[1] == 0x00u);
    assert(smc_decode_sp78_int(buf) == -25);

    smc_encode_sp78(-128, buf);
    assert(buf[0] == 0x80u && buf[1] == 0x00u);
    assert(smc_decode_sp78_int(buf) == -128);

    smc_encode_sp78(-250, buf);
    assert(buf[0] == 0x80u && buf[1] == 0x00u);
    assert(smc_decode_sp78_int(buf) == -128);
}

static void test_flt_little_endian() {
    const uint32_t samples[] = {
        0u, 1u, 2u, 15u, 42u, 160u, 300u, 1024u, 65535u, 16777216u, 16777219u
    };
    for (uint32_t v : samples) {
        uint8_t got[4] = {};
        smc_encode_flt_u32(v, got);
        float expected_f = static_cast<float>(v);
        uint8_t expected[4] = {};
        memcpy(expected, &expected_f, 4u);
        assert(memcmp(got, expected, 4u) == 0);
    }
}

static void test_flt_milli_exact() {
    const uint32_t edgeSamples[] = {
        0u, 1u, 2u, 5u, 10u, 100u, 250u, 500u, 750u, 850u, 912u, 999u, 1000u,
        1001u, 1050u, 1125u, 1250u, 1500u, 12345u, 125000u, 1000000u
    };
    for (uint32_t mv : edgeSamples) {
        uint8_t got[4] = {};
        smc_encode_flt_milli(mv, got);
        float expected_f = static_cast<float>(static_cast<double>(mv) / 1000.0);
        uint8_t expected[4] = {};
        memcpy(expected, &expected_f, 4u);
        assert(memcmp(got, expected, 4u) == 0);
    }
    // Sweep full RDNA 4 core voltage range 0..2000 mV bit-for-bit against IEEE-754 float.
    for (uint32_t mv = 0u; mv <= 2000u; ++mv) {
        uint8_t got[4] = {};
        smc_encode_flt_milli(mv, got);
        float expected_f = static_cast<float>(static_cast<double>(mv) / 1000.0);
        uint8_t expected[4] = {};
        memcpy(expected, &expected_f, 4u);
        assert(memcmp(got, expected, 4u) == 0);
    }
}

static void test_fpe2_encoding() {
    uint8_t buf[2] = {};

    smc_encode_fpe2(0u, buf);
    assert(buf[0] == 0x00u && buf[1] == 0x00u);
    assert(smc_decode_fpe2(buf) == 0u);

    smc_encode_fpe2(1500u, buf);
    assert(smc_decode_fpe2(buf) == 1500u);
    // 1500 << 2 = 6000 = 0x1770 big-endian.
    assert(buf[0] == 0x17u && buf[1] == 0x70u);

    smc_encode_fpe2(kMaxFpe2Rpm, buf);
    assert(smc_decode_fpe2(buf) == kMaxFpe2Rpm);

    // Values beyond 14-bit RPM saturate cleanly.
    smc_encode_fpe2(25000u, buf);
    assert(smc_decode_fpe2(buf) == kMaxFpe2Rpm);
}

static void test_key_table_order_and_fan_gate() {
    SmcKeyDesc keys[kSmcMaxKeyCount]{};

    // Single GPU without fans: TGDD, PGTR + TG0D/d/P/p/M/V, PG0R/C, VG0C + single-GPU TG1d (12 keys), zero F* keys.
    size_t n_default = smc_collect_keys(false, keys, kSmcMaxKeyCount);
    assert(n_default == kSmcDefaultKeyCount);
    bool has_tgdd = false, has_tg0d = false, has_tg0d_lo = false, has_tg0p = false, has_tg0p_lo = false;
    bool has_tg0m = false, has_tg0v = false, has_tg1d_vram = false;
    bool has_pg0r = false, has_pg0c = false, has_pgtr = false, has_vg0c = false;
    size_t tg1d_count = 0u;
    for (size_t i = 0; i < n_default; ++i) {
        if (i > 0) {
            assert(smc_key_compare(keys[i - 1].key, keys[i].key) < 0);
        }
        char first = static_cast<char>(keys[i].key & 0xFFu);
        assert(first != 'F');
        if (keys[i].key == kKeyTGDD) has_tgdd = true;
        if (keys[i].key == kKeyTG0D) { has_tg0d = true; assert(keys[i].kind == SmcKeyKind::TempHotspot && keys[i].gpu_index == 0u); }
        if (keys[i].key == kKeyTG0d) { has_tg0d_lo = true; assert(keys[i].kind == SmcKeyKind::TempHotspot && keys[i].gpu_index == 0u); }
        if (keys[i].key == kKeyTG0P) { has_tg0p = true; assert(keys[i].kind == SmcKeyKind::TempProximity && keys[i].gpu_index == 0u); }
        if (keys[i].key == kKeyTG0p) { has_tg0p_lo = true; assert(keys[i].kind == SmcKeyKind::TempProximity && keys[i].gpu_index == 0u); }
        if (keys[i].key == kKeyTG0M) has_tg0m = true;
        if (keys[i].key == kKeyTG0V) has_tg0v = true;
        if (keys[i].key == kKeyTG1d) {
            ++tg1d_count;
            has_tg1d_vram = (keys[i].kind == SmcKeyKind::TempVram && keys[i].gpu_index == 0u);
        }
        if (keys[i].key == kKeyPG0R) has_pg0r = true;
        if (keys[i].key == kKeyPG0C) has_pg0c = true;
        if (keys[i].key == kKeyPGTR) has_pgtr = true;
        if (keys[i].key == kKeyVG0C) has_vg0c = true;
    }
    assert(has_tgdd && has_tg0d && has_tg0d_lo && has_tg0p && has_tg0p_lo && has_tg0m && has_tg0v);
    assert(tg1d_count == 1u && has_tg1d_vram);
    assert(has_pg0r && has_pg0c && has_pgtr && has_vg0c);

    // Single GPU with fans: strictly sorted, unique, contains all fan keys.
    size_t n_fans = smc_collect_keys(true, keys, kSmcMaxKeyCount);
    assert(n_fans == kSmcDefaultKeyCount + kSmcFanKeyCount);
    bool has_fnum = false, has_f0ac = false, has_f0id = false, has_f0tg = false;
    bool has_f0md = false, has_fs = false;
    for (size_t i = 0; i < n_fans; ++i) {
        if (i > 0) {
            assert(smc_key_compare(keys[i - 1].key, keys[i].key) < 0);
        }
        if (keys[i].key == kKeyFNum) has_fnum = true;
        if (keys[i].key == kKeyF0Ac) has_f0ac = true;
        if (keys[i].key == kKeyF0ID) has_f0id = true;
        if (keys[i].key == kKeyF0Tg) {
            has_f0tg = true;
            assert(keys[i].writable);
        }
        if (keys[i].key == kKeyF0Md) {
            has_f0md = true;
            assert(keys[i].writable);
        }
        if (keys[i].key == kKeyFS) {
            has_fs = true;
            assert(keys[i].writable);
        }
    }
    assert(has_fnum && has_f0ac && has_f0id && has_f0tg && has_f0md && has_fs);

    // Multi-GPU (2 GPUs + fans + optional current): strictly sorted, unique, contains GPU 0 & GPU 1 keys.
    // On multi-GPU systems TG1d belongs to GPU 1 die/hotspot (never duplicated with GPU 0 VRAM).
    size_t n_dual = smc_collect_keys_multi(2u, true, true, keys, kSmcMaxKeyCount);
    assert(n_dual == kSmcGlobalSensorKeys + 2u * (kSmcPerGpuSensorKeys + 1u) + kSmcGlobalFanKeys + 2u * kSmcPerGpuFanKeys);
    bool has_tg0d_dual = false, has_tg0p_dual = false;
    bool has_tg1d_dual = false, has_tg1p_lo = false;
    bool has_tg1p = false, has_pg1c = false, has_vg1c = false, has_ig1c = false, has_f1ac = false;
    size_t dual_tg1d_count = 0u;
    for (size_t i = 0; i < n_dual; ++i) {
        if (i > 0) {
            assert(smc_key_compare(keys[i - 1].key, keys[i].key) < 0);
        }
        if (keys[i].key == kKeyTG0d) { has_tg0d_dual = (keys[i].kind == SmcKeyKind::TempHotspot && keys[i].gpu_index == 0u); }
        if (keys[i].key == kKeyTG0p) { has_tg0p_dual = (keys[i].kind == SmcKeyKind::TempProximity && keys[i].gpu_index == 0u); }
        if (keys[i].key == kKeyTG1d) {
            ++dual_tg1d_count;
            has_tg1d_dual = (keys[i].kind == SmcKeyKind::TempHotspot && keys[i].gpu_index == 1u);
        }
        if (keys[i].key == smc_gpu_key('T', 'G', 1u, 'p')) {
            has_tg1p_lo = (keys[i].kind == SmcKeyKind::TempProximity && keys[i].gpu_index == 1u);
        }
        if (keys[i].key == smc_gpu_key('T', 'G', 1u, 'P')) { has_tg1p = true; assert(keys[i].gpu_index == 1u); }
        if (keys[i].key == smc_gpu_key('P', 'G', 1u, 'C')) { has_pg1c = true; assert(keys[i].gpu_index == 1u); }
        if (keys[i].key == smc_gpu_key('V', 'G', 1u, 'C')) { has_vg1c = true; assert(keys[i].gpu_index == 1u); }
        if (keys[i].key == smc_gpu_key('I', 'G', 1u, 'C')) { has_ig1c = true; assert(keys[i].gpu_index == 1u); }
        if (keys[i].key == smc_fan_key(1u, 'A', 'c'))      { has_f1ac = true; assert(keys[i].gpu_index == 1u); }
    }
    assert(has_tg0d_dual && has_tg0p_dual && dual_tg1d_count == 1u && has_tg1d_dual && has_tg1p_lo);
    assert(has_tg1p && has_pg1c && has_vg1c && has_ig1c && has_f1ac);

    // Max 4 GPUs fits cleanly within kSmcMaxKeyCount and remains strictly sorted.
    size_t n_quad = smc_collect_keys_multi(4u, true, true, keys, kSmcMaxKeyCount);
    assert(n_quad == kSmcMaxKeyCount);
    for (size_t i = 1; i < n_quad; ++i) {
        assert(smc_key_compare(keys[i - 1].key, keys[i].key) < 0);
    }

    // Fan policy arbitration: Auto enables without conflict, defers when SMCSuperIO is present,
    // ForceOff always disables, and RequestOn still defers to prevent VirtualSMC double-override panic.
    assert(smc_decide_fan_policy(FanBootArg::Auto, false) == FanModeResult::Enabled);
    assert(smc_decide_fan_policy(FanBootArg::Auto, true) == FanModeResult::DeferredConflict);
    assert(smc_decide_fan_policy(FanBootArg::ForceOff, false) == FanModeResult::DisabledByArg);
    assert(smc_decide_fan_policy(FanBootArg::ForceOff, true) == FanModeResult::DisabledByArg);
    assert(smc_decide_fan_policy(FanBootArg::RequestOn, false) == FanModeResult::Enabled);
    assert(smc_decide_fan_policy(FanBootArg::RequestOn, true) == FanModeResult::DeferredConflict);

    // PCI ID matcher covers Navi 48 & Navi 44 desktop/pro IDs and rejects non-AMD / other IDs.
    assert(smc_is_supported_gpu_pci(0x1002u, 0x7550u));
    assert(smc_is_supported_gpu_pci(0x1002u, 0x7551u));
    assert(smc_is_supported_gpu_pci(0x1002u, 0x7590u));
    assert(!smc_is_supported_gpu_pci(0x10DEu, 0x7590u));
    assert(!smc_is_supported_gpu_pci(0x1002u, 0x73BFu));
}

static void test_power_fallback_and_rpm_conversion() {
    GarnetTelemetryV2 v2{};
    GarnetTelemetryV3 v3{};

    // TBP valid and non-zero wins over socket power.
    v2.valid_mask = GARNET_TELEM2_TOTAL_POWER;
    v2.total_power_w = 185u;
    v3.valid_mask = GARNET_TELEM3_SOCKET_POWER;
    v3.socket_power_w = 150u;
    assert(smc_select_power_watts(v2, v3) == 185u);

    // TBP == 0 falls back to socket power.
    v2.total_power_w = 0u;
    assert(smc_select_power_watts(v2, v3) == 150u);

    // Neither valid yields 0.
    v2.valid_mask = 0u;
    v3.valid_mask = 0u;
    assert(smc_select_power_watts(v2, v3) == 0u);

    // RPM -> PWM% conversion.
    assert(smc_rpm_to_pwm_pct(0u, 3000u) == 0u);
    assert(smc_rpm_to_pwm_pct(1500u, 3000u) == 50u);
    assert(smc_rpm_to_pwm_pct(3000u, 3000u) == 100u);
    assert(smc_rpm_to_pwm_pct(4000u, 3000u) == 100u);
    assert(smc_rpm_to_pwm_pct(1500u, 0u) == 50u); // falls back to 3000 RPM default
}

int main() {
    test_sp78_encoding();
    test_flt_little_endian();
    test_flt_milli_exact();
    test_fpe2_encoding();
    test_key_table_order_and_fan_gate();
    test_power_fallback_and_rpm_conversion();
    std::printf("PASS: smc_keys_test\n");
    return 0;
}
