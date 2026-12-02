#include "garnet_afmf_policy_pure.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void test_allowlist_policy(void) {
    const char *valid_json =
        "{\n"
        "  \"schemaVersion\": 1,\n"
        "  \"profiles\": [\n"
        "    {\n"
        "      \"id\": \"com.example.Alpha\",\n"
        "      \"displayName\": \"Alpha\",\n"
        "      \"bundleIdentifier\": \"com.example.Alpha\",\n"
        "      \"executableName\": \"AlphaBin\",\n"
        "      \"appPath\": \"/Applications/Alpha.app\",\n"
        "      \"asyncPSO\": true,\n"
        "      \"experimentalAFMF\": true,\n"
        "      \"afmfStrict\": true\n"
        "    },\n"
        "    {\n"
        "      \"id\": \"com.example.Relaxed\",\n"
        "      \"displayName\": \"Relaxed\",\n"
        "      \"bundleIdentifier\": \"com.example.Relaxed\",\n"
        "      \"experimentalAFMF\": true,\n"
        "      \"afmfStrict\": false\n"
        "    },\n"
        "    {\n"
        "      \"id\": \"standalone_game\",\n"
        "      \"executableName\": \"standalone_game\",\n"
        "      \"appPath\": \"/opt/games/standalone_game\",\n"
        "      \"experimentalAFMF\": true\n"
        "    },\n"
        "    {\n"
        "      \"id\": \"com.example.LegacyOnly\",\n"
        "      \"displayName\": \"LegacyOnly\",\n"
        "      \"bundleIdentifier\": \"com.example.LegacyOnly\",\n"
        "      \"asyncPSO\": true\n"
        "    }\n"
        "  ]\n"
        "}\n";
    size_t valid_len = strlen(valid_json);

    /* Match by bundle ID with strict=true default. */
    garnet_afmf_policy_decision d = garnet_afmf_evaluate_policy_json(
        NULL, NULL, valid_json, valid_len, "com.example.Alpha", "/Applications/Alpha.app/Contents/MacOS/AlphaBin");
    assert(d.mode == GARNET_AFMF_ACTIVE);
    assert(d.strict == true);
    assert(d.reason == GARNET_AFMF_POLICY_REASON_ALLOWLIST_MATCH);

    /* Match by .app bundle path even when bundle ID is unavailable. */
    d = garnet_afmf_evaluate_policy_json(
        NULL, NULL, valid_json, valid_len, NULL, "/Applications/Alpha.app/Contents/MacOS/OtherName");
    assert(d.mode == GARNET_AFMF_ACTIVE);
    assert(d.strict == true);

    /* Match profile with afmfStrict=false. */
    d = garnet_afmf_evaluate_policy_json(
        NULL, NULL, valid_json, valid_len, "com.example.Relaxed", "/usr/local/bin/relaxed");
    assert(d.mode == GARNET_AFMF_ACTIVE);
    assert(d.strict == false);

    /* Match standalone executable by basename; omitted afmfStrict defaults to true. */
    d = garnet_afmf_evaluate_policy_json(
        NULL, NULL, valid_json, valid_len, NULL, "/tmp/custom/standalone_game");
    assert(d.mode == GARNET_AFMF_ACTIVE);
    assert(d.strict == true);

    /* GARNET_AFMF_STRICT=0 overrides strict=true on allowlisted app. */
    d = garnet_afmf_evaluate_policy_json(
        NULL, "0", valid_json, valid_len, "com.example.Alpha", "/Applications/Alpha.app/Contents/MacOS/AlphaBin");
    assert(d.mode == GARNET_AFMF_ACTIVE);
    assert(d.strict == false);

    /* Legacy profile without experimentalAFMF defaults to passthrough. */
    d = garnet_afmf_evaluate_policy_json(
        NULL, NULL, valid_json, valid_len, "com.example.LegacyOnly", "/Applications/LegacyOnly.app/Contents/MacOS/LegacyOnly");
    assert(d.mode == GARNET_AFMF_PASSTHROUGH);
    assert(d.reason == GARNET_AFMF_POLICY_REASON_ALLOWLIST_DISABLED);

    /* Unlisted app -> strict passthrough. */
    d = garnet_afmf_evaluate_policy_json(
        NULL, NULL, valid_json, valid_len, "com.example.Unlisted", "/Applications/Unlisted.app/Contents/MacOS/Unlisted");
    assert(d.mode == GARNET_AFMF_PASSTHROUGH);
    assert(d.reason == GARNET_AFMF_POLICY_REASON_UNLISTED);

    /* Hard kill-switch GARNET_AFMF=0 overrides allowlist. */
    d = garnet_afmf_evaluate_policy_json(
        "0", NULL, valid_json, valid_len, "com.example.Alpha", "/Applications/Alpha.app/Contents/MacOS/AlphaBin");
    assert(d.mode == GARNET_AFMF_PASSTHROUGH);
    assert(d.reason == GARNET_AFMF_POLICY_REASON_ENV_DISABLED);

    /* Explicit CLI opt-in GARNET_AFMF=1 activates unlisted process. */
    d = garnet_afmf_evaluate_policy_json(
        "1", NULL, NULL, 0u, "com.example.Unlisted", "/tmp/unlisted");
    assert(d.mode == GARNET_AFMF_ACTIVE);
    assert(d.strict == true);
    assert(d.reason == GARNET_AFMF_POLICY_REASON_ENV_ENABLED);

    d = garnet_afmf_evaluate_policy_json(
        "1", "0", NULL, 0u, "com.example.Unlisted", "/tmp/unlisted");
    assert(d.mode == GARNET_AFMF_ACTIVE);
    assert(d.strict == false);

    /* WindowServer is permanently excluded even with GARNET_AFMF=1. */
    d = garnet_afmf_evaluate_policy_json(
        "1", "0", valid_json, valid_len, "com.apple.WindowServer", "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer");
    assert(d.mode == GARNET_AFMF_PASSTHROUGH);
    assert(d.reason == GARNET_AFMF_POLICY_REASON_WINDOWSERVER_BLOCKED);

    /* Malformed, truncated, wrong-version, and trailing-garbage JSON fail closed. */
    const char *bad_cases[] = {
        "{",
        "{\"schemaVersion\":2,\"profiles\":[{\"id\":\"com.example.Alpha\",\"experimentalAFMF\":true}]}",
        "{\"schemaVersion\":1,\"profiles\":[{\"id\":\"com.example.Alpha\",\"experimentalAFMF\":true}]} trailing",
        "{\"schemaVersion\":1,\"profiles\":[{\"id\":\"com.example.Alpha\",\"experimentalAFMF\":\"yes\"}]}",
        "[]",
    };
    for (size_t i = 0; i < sizeof(bad_cases) / sizeof(bad_cases[0]); ++i) {
        d = garnet_afmf_evaluate_policy_json(
            NULL, NULL, bad_cases[i], strlen(bad_cases[i]), "com.example.Alpha", "/Applications/Alpha.app/Contents/MacOS/AlphaBin");
        assert(d.mode == GARNET_AFMF_PASSTHROUGH);
        assert(d.reason == GARNET_AFMF_POLICY_REASON_INVALID_JSON);
    }
}

static void test_adaptive_guards_and_timing(void) {
    /* Verify half-period target time clamping and overflow protection. */
    assert(garnet_afmf_compute_target_time(100000000ULL, 12500000ULL, 1000000ULL, 20000000ULL) == 106250000ULL);
    assert(garnet_afmf_compute_target_time(100000000ULL, 500000ULL, 1000000ULL, 20000000ULL) == 101000000ULL);
    assert(garnet_afmf_compute_target_time(100000000ULL, 60000000ULL, 1000000ULL, 20000000ULL) == 120000000ULL);
    assert(garnet_afmf_compute_target_time(UINT64_MAX - 1000ULL, 12500000ULL, 1000000ULL, 20000000ULL) == UINT64_MAX);

    /* Parameterize across representative display refresh profiles (120 Hz, 144 Hz, 160 Hz, 240 Hz). */
    const float refresh_profiles[] = { 120.0f, 144.0f, 160.0f, 240.0f };
    const garnet_afmf_frame_metrics calm = { 0.92f, 0.05f, 0.08f, false };

    for (size_t r = 0; r < sizeof(refresh_profiles) / sizeof(refresh_profiles[0]); ++r) {
        float hz = refresh_profiles[r];
        float base_fps = hz * 0.5f;
        uint64_t dt_ns = (uint64_t)(1e9 / (double)base_fps);

        garnet_afmf_guard_config cfg = garnet_afmf_guard_config_default(true);
        garnet_afmf_guard_state st;
        memset(&st, 0, sizeof(st));
        garnet_afmf_guard_reset(&st);

        uint64_t t = UINT64_C(1000000000);
        /* Frame 0: warmup */
        garnet_afmf_guard_decision dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
        assert(!dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_WARMUP);

        /* Hysteresis warmup: recover_stable_frames - 1 frames bypass with HYSTERESIS, then engage. */
        for (uint32_t k = 1u; k < cfg.recover_stable_frames; ++k) {
            t += dt_ns;
            dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
            assert(!dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_HYSTERESIS);
        }

        uint64_t prev_t = t;
        t += dt_ns;
        dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
        assert(dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_NONE);
        assert(dec.t_interp_ns == prev_t + dt_ns / 2u);
        assert(dec.t_real_ns == t);

        /* Scene cut triggers immediate bypass, then hysteresis recovery. */
        garnet_afmf_frame_metrics cut = { 0.30f, 0.52f, 0.20f, true };
        t += dt_ns;
        dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &cut);
        assert(!dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_SCENE_CUT);

        for (uint32_t k = 1u; k < cfg.recover_stable_frames; ++k) {
            t += dt_ns;
            dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
            assert(!dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_HYSTERESIS);
        }
        t += dt_ns;
        dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
        assert(dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_NONE);

        /* Confidence drop triggers immediate bypass. */
        garnet_afmf_frame_metrics low_conf = { 0.35f, 0.10f, 0.10f, false };
        t += dt_ns;
        dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &low_conf);
        assert(!dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_LOW_CONFIDENCE);

        /* Re-engage. */
        for (uint32_t k = 0u; k < cfg.recover_stable_frames; ++k) {
            t += dt_ns;
            dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
        }
        assert(dec.interpolate);

        /* Rapid pan triggers immediate bypass. */
        garnet_afmf_frame_metrics pan = { 0.80f, 0.12f, 0.72f, false };
        t += dt_ns;
        dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &pan);
        assert(!dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_RAPID_PAN);

        /* Low FPS (< 35 FPS, e.g. 28 FPS = 35.7 ms) bypasses once EMA settles. */
        uint64_t slow_dt = UINT64_C(36000000);
        for (int k = 0; k < 12; ++k) {
            t += slow_dt;
            dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
        }
        assert(!dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_LOW_FPS);

        /* Near display refresh (>= 92% of hz, e.g. 96% of hz) bypasses once EMA settles. */
        uint64_t fast_dt = (uint64_t)(1e9 / ((double)hz * 0.96));
        for (int k = 0; k < 28; ++k) {
            t += fast_dt;
            dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
        }
        assert(!dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_NEAR_REFRESH);

        /* Dropping back to 80% of refresh re-engages cleanly once EMA + hysteresis settle. */
        uint64_t mid_dt = (uint64_t)(1e9 / ((double)hz * 0.80));
        for (int k = 0; k < 20; ++k) {
            t += mid_dt;
            dec = garnet_afmf_guard_evaluate(&st, &cfg, t, hz, &calm);
        }
        assert(dec.interpolate && dec.reason == GARNET_AFMF_BYPASS_NONE);
    }

    /* Debug override strict=false allows interpolation under low FPS and scene cuts. */
    garnet_afmf_guard_config relaxed = garnet_afmf_guard_config_default(false);
    garnet_afmf_guard_state rst;
    memset(&rst, 0, sizeof(rst));
    garnet_afmf_guard_reset(&rst);
    garnet_afmf_frame_metrics cut = { 0.10f, 0.90f, 0.95f, true };
    uint64_t t = UINT64_C(1000000000);
    garnet_afmf_guard_decision d0 = garnet_afmf_guard_evaluate(&rst, &relaxed, t, 120.0f, &cut);
    assert(!d0.interpolate && d0.reason == GARNET_AFMF_BYPASS_WARMUP);
    t += UINT64_C(40000000); /* 25 FPS + scene cut */
    garnet_afmf_guard_decision d1 = garnet_afmf_guard_evaluate(&rst, &relaxed, t, 120.0f, &cut);
    assert(d1.interpolate && d1.reason == GARNET_AFMF_BYPASS_NONE);
    assert(d1.t_interp_ns == UINT64_C(1000000000) + UINT64_C(20000000));
}

int main(void) {
    test_allowlist_policy();
    test_adaptive_guards_and_timing();
    puts("PASS: AFMF allowlist policy, adaptive guards, hysteresis, and half-period timing");
    return 0;
}
