// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

#include "smc_keys_pure.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace garnet_smc;

static_assert(sizeof(GarnetFanState) == 48u, "GarnetFanState must be 48 bytes");
static_assert(sizeof(GarnetSmcOpsV1) == 48u, "GarnetSmcOpsV1 must be 48 bytes");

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

    // Default (garnet-smc-fans=0): only temp/power keys, zero FNum / F* keys.
    size_t n_default = smc_collect_keys(false, keys, kSmcMaxKeyCount);
    assert(n_default == kSmcDefaultKeyCount);
    bool has_tgdd = false, has_tg0d = false, has_pg0r = false;
    bool has_tg0m = false, has_tg0v = false;
    for (size_t i = 0; i < n_default; ++i) {
        if (i > 0) {
            assert(smc_key_compare(keys[i - 1].key, keys[i].key) < 0);
        }
        char first = static_cast<char>(keys[i].key & 0xFFu);
        assert(first != 'F');
        if (keys[i].key == kKeyTGDD) has_tgdd = true;
        if (keys[i].key == kKeyTG0D) has_tg0d = true;
        if (keys[i].key == kKeyPG0R) has_pg0r = true;
        if (keys[i].key == kKeyTG0M) has_tg0m = true;
        if (keys[i].key == kKeyTG0V) has_tg0v = true;
    }
    assert(has_tgdd && has_tg0d && has_pg0r && has_tg0m && has_tg0v);

    // Opt-in (garnet-smc-fans=1): strictly sorted, unique, contains all fan keys.
    size_t n_fans = smc_collect_keys(true, keys, kSmcMaxKeyCount);
    assert(n_fans == kSmcMaxKeyCount);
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
    test_fpe2_encoding();
    test_key_table_order_and_fan_gate();
    test_power_fallback_and_rpm_conversion();
    std::printf("PASS: smc_keys_test\n");
    return 0;
}
