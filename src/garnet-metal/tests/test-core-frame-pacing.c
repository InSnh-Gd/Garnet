/* SPDX-License-Identifier: MIT */
/*
 * test-core-frame-pacing.c - Offline ASan+UBSan tests for gm_frame_pacing.
 */
#include "core/gm_frame_pacing.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void test_sanitize_and_clamp(void) {
    assert(gm_frame_pacing_sanitize_fps(-100) == 0u);
    assert(gm_frame_pacing_sanitize_fps(-1) == 0u);
    assert(gm_frame_pacing_sanitize_fps(0) == 0u);
    assert(gm_frame_pacing_sanitize_fps(1) == GM_FPS_CAP_MIN);
    assert(gm_frame_pacing_sanitize_fps(14) == GM_FPS_CAP_MIN);
    assert(gm_frame_pacing_sanitize_fps(15) == 15u);
    assert(gm_frame_pacing_sanitize_fps(60) == 60u);
    assert(gm_frame_pacing_sanitize_fps(120) == 120u);
    assert(gm_frame_pacing_sanitize_fps(240) == 240u);
    assert(gm_frame_pacing_sanitize_fps(1000) == GM_FPS_CAP_MAX);
    assert(gm_frame_pacing_sanitize_fps(1001) == GM_FPS_CAP_MAX);
    assert(gm_frame_pacing_sanitize_fps(999999) == GM_FPS_CAP_MAX);
}

static void test_disabled_off(void) {
    gm_frame_pacing_policy_t pol = {0};
    gm_frame_pacing_state_t st;
    gm_frame_pacing_init(&st, &pol);
    assert(st.frame_period_ns == 0u);
    assert(gm_frame_pacing_submit_priority_hint(&st.policy) == 0u);
    assert(gm_frame_pacing_next_sleep_ns(&st, UINT64_C(1000000000)) == 0u);
    assert(gm_frame_pacing_next_sleep_ns(&st, UINT64_C(1001000000)) == 0u);
    assert(st.paced_frames == 0u);
    assert(st.slept_ns_total == 0u);
}

static void test_cadence_rates(uint32_t fps) {
    gm_frame_pacing_policy_t pol = {0};
    pol.max_fps = fps;
    gm_frame_pacing_state_t st;
    gm_frame_pacing_init(&st, &pol);

    const uint64_t period = UINT64_C(1000000000) / (uint64_t)fps;
    assert(st.frame_period_ns == period);

    uint64_t t = UINT64_C(5000000000);
    /* First frame never sleeps; anchors next_deadline = t + period. */
    assert(gm_frame_pacing_next_sleep_ns(&st, t) == 0u);
    assert(st.next_deadline_ns == t + period);

    /* Fast frame arriving 2ms after start sleeps (period - 2ms) and advances by period. */
    const uint64_t work_ns = UINT64_C(2000000);
    uint64_t sleep1 = gm_frame_pacing_next_sleep_ns(&st, t + work_ns);
    assert(sleep1 == period - work_ns);
    assert(st.next_deadline_ns == t + 2u * period);

    /* Small overshoot (< period) does not sleep and keeps drift-free average deadline. */
    const uint64_t slight_late = period / 4u;
    uint64_t t_late = (t + 2u * period) + slight_late;
    assert(gm_frame_pacing_next_sleep_ns(&st, t_late) == 0u);
    assert(st.catchup_resets == 0u);
    assert(st.next_deadline_ns == t + 3u * period);

    /* Next frame arriving quickly compensates for the slight overshoot. */
    uint64_t sleep3 = gm_frame_pacing_next_sleep_ns(&st, t_late + work_ns);
    assert(sleep3 == (t + 3u * period) - (t_late + work_ns));
    assert(st.paced_frames == 4u);
}

static void test_hitch_anti_burst_catchup(void) {
    gm_frame_pacing_policy_t pol = {0};
    pol.max_fps = 60u;
    gm_frame_pacing_state_t st;
    gm_frame_pacing_init(&st, &pol);

    const uint64_t period = st.frame_period_ns; /* 16,666,666 ns */
    uint64_t t0 = UINT64_C(10000000000);
    assert(gm_frame_pacing_next_sleep_ns(&st, t0) == 0u);

    /* Simulate a 100ms hitch (~6 frames late): must reset deadline instead of banking credit. */
    uint64_t t_hitch = t0 + UINT64_C(100000000);
    assert(gm_frame_pacing_next_sleep_ns(&st, t_hitch) == 0u);
    assert(st.catchup_resets == 1u);
    assert(st.next_deadline_ns == t_hitch + period);

    /* Immediate next frame (1ms later) MUST sleep (period - 1ms), proving no burst catch-up. */
    uint64_t s = gm_frame_pacing_next_sleep_ns(&st, t_hitch + UINT64_C(1000000));
    assert(s == period - UINT64_C(1000000));
}

static void test_exemptions(void) {
    assert(gm_frame_pacing_is_exempt_process(true, "com.example.Game", "Game", 501u));
    assert(gm_frame_pacing_is_exempt_process(false, "com.example.Game", "Game", 0u));
    assert(gm_frame_pacing_is_exempt_process(false, "com.apple.WindowServer", "WindowServer", 88u));
    assert(gm_frame_pacing_is_exempt_process(false, "com.apple.dock", "Dock", 501u));
    assert(gm_frame_pacing_is_exempt_process(false, NULL, "loginwindow", 501u));
    assert(gm_frame_pacing_is_exempt_process(false, NULL, "ControlCenter", 501u));
    assert(!gm_frame_pacing_is_exempt_process(false, "com.example.Game", "Game", 501u));

    /* Even with aggressive env overrides, WindowServer & root daemons stay exempt & off. */
    gm_frame_pacing_policy_t pol;
    gm_frame_pacing_resolve_policy(true, "com.example.Game", "Game", 501u,
                                   "60", "1", NULL, &pol);
    assert(pol.exempt == 1u);
    assert(pol.max_fps == 0u);
    assert(pol.game_mode == 0u);
    assert(gm_frame_pacing_submit_priority_hint(&pol) == 0u);

    gm_frame_pacing_resolve_policy(false, "com.example.Game", "Game", 0u,
                                   "120", "1", NULL, &pol);
    assert(pol.exempt == 1u);
    assert(pol.max_fps == 0u);
    assert(pol.game_mode == 0u);

    /* gm_frame_pacing_init also enforces exempt invariant defensively. */
    gm_frame_pacing_policy_t bad = { .max_fps = 120u, .game_mode = 1u, .exempt = 1u };
    gm_frame_pacing_state_t st;
    gm_frame_pacing_init(&st, &bad);
    assert(st.policy.max_fps == 0u);
    assert(st.policy.game_mode == 0u);
    assert(st.frame_period_ns == 0u);
}

static void test_json_and_symlink_safety(void) {
    const char *sample =
        "{\n"
        "  \"schemaVersion\": 1,\n"
        "  \"profiles\": [\n"
        "    {\"id\": \"com.example.Legacy\", \"displayName\": \"Legacy\", \"asyncPSO\": true},\n"
        "    {\"id\": \"com.example.Game\", \"bundleIdentifier\": \"com.example.Game\", "
        "\"executableName\": \"FastGame\", \"fpsCap\": 120, \"gameMode\": true},\n"
        "    {\"id\": \"com.example.Clamp\", \"executableName\": \"ClampBin\", \"fpsCap\": 5, \"gameMode\": false}\n"
        "  ]\n"
        "}\n";

    uint32_t fps = 99u;
    int gm = 99;
    assert(gm_frame_pacing_parse_profile_json(sample, strlen(sample),
                                              "com.example.Game", "Other", &fps, &gm) == 1);
    assert(fps == 120u && gm == 1);

    /* Match by executableName when bundleIdentifier is absent. */
    assert(gm_frame_pacing_parse_profile_json(sample, strlen(sample),
                                              NULL, "ClampBin", &fps, &gm) == 1);
    assert(fps == GM_FPS_CAP_MIN && gm == 0);

    /* Legacy profile without fpsCap/gameMode matches cleanly with 0 / -1. */
    assert(gm_frame_pacing_parse_profile_json(sample, strlen(sample),
                                              "com.example.Legacy", NULL, &fps, &gm) == 1);
    assert(fps == 0u && gm == -1);

    /* Unlisted app returns 0. */
    assert(gm_frame_pacing_parse_profile_json(sample, strlen(sample),
                                              "com.example.Unknown", "Unknown", &fps, &gm) == 0);
    assert(fps == 0u && gm == -1);

    /* Unsupported schemaVersion rejected. */
    const char *bad_ver = "{\"schemaVersion\": 99, \"profiles\": []}";
    assert(gm_frame_pacing_parse_profile_json(bad_ver, strlen(bad_ver),
                                              "com.example.Game", NULL, &fps, &gm) == -1);

    /* Malformed JSON rejected. */
    const char *bad_json = "{\"schemaVersion\": 1, \"profiles\": [{\"id\":";
    assert(gm_frame_pacing_parse_profile_json(bad_json, strlen(bad_json),
                                              "com.example.Game", NULL, &fps, &gm) == -1);

    /* File loader + symlink refusal tests in temporary directory. */
    char dir_tmpl[] = "/tmp/gm-fp-test-XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);

    char real_file[512];
    char sym_file[512];
    char sym_dir[512];
    char under_sym_dir[512];
    char missing_file[512];
    snprintf(real_file, sizeof(real_file), "%s/app-profiles.json", dir);
    snprintf(sym_file, sizeof(sym_file), "%s/link-profiles.json", dir);
    snprintf(sym_dir, sizeof(sym_dir), "%s/link-dir", dir);
    snprintf(under_sym_dir, sizeof(under_sym_dir), "%s/link-dir/app-profiles.json", dir);
    snprintf(missing_file, sizeof(missing_file), "%s/nonexistent.json", dir);

    FILE *f = fopen(real_file, "wb");
    assert(f != NULL);
    assert(fwrite(sample, 1u, strlen(sample), f) == strlen(sample));
    assert(fclose(f) == 0);

    assert(symlink(real_file, sym_file) == 0);
    assert(symlink(dir, sym_dir) == 0);

    assert(gm_frame_pacing_load_profile_file(missing_file, "com.example.Game", NULL, &fps, &gm) == 0);
    assert(gm_frame_pacing_load_profile_file(sym_file, "com.example.Game", NULL, &fps, &gm) == -1);
    assert(gm_frame_pacing_load_profile_file(under_sym_dir, "com.example.Game", NULL, &fps, &gm) == -1);
    assert(gm_frame_pacing_load_profile_file(real_file, "com.example.Game", NULL, &fps, &gm) == 1);
    assert(fps == 120u && gm == 1);

    /* Policy resolution & env override precedence. */
    gm_frame_pacing_policy_t pol;
    gm_frame_pacing_resolve_policy(false, "com.example.Game", "FastGame", 501u,
                                   NULL, NULL, real_file, &pol);
    assert(pol.exempt == 0u && pol.max_fps == 120u && pol.game_mode == 1u);
    assert(gm_frame_pacing_submit_priority_hint(&pol) == 1u);

    /* Env kill-switches override profile cleanly. */
    gm_frame_pacing_resolve_policy(false, "com.example.Game", "FastGame", 501u,
                                   "0", "0", real_file, &pol);
    assert(pol.exempt == 0u && pol.max_fps == 0u && pol.game_mode == 0u);
    assert(gm_frame_pacing_submit_priority_hint(&pol) == 0u);

    /* Env numeric override + clamping + garbage rejection. */
    gm_frame_pacing_resolve_policy(false, "com.example.Game", "FastGame", 501u,
                                   "240", "on", real_file, &pol);
    assert(pol.max_fps == 240u && pol.game_mode == 1u);

    gm_frame_pacing_resolve_policy(false, "com.example.Game", "FastGame", 501u,
                                   "5000", "off", real_file, &pol);
    assert(pol.max_fps == GM_FPS_CAP_MAX && pol.game_mode == 0u);

    gm_frame_pacing_resolve_policy(false, "com.example.Game", "FastGame", 501u,
                                   "notanumber", "maybe", real_file, &pol);
    assert(pol.max_fps == 120u && pol.game_mode == 1u);

    /* Unlisted app with env overrides works without profile entry. */
    gm_frame_pacing_resolve_policy(false, "com.example.Other", "Other", 501u,
                                   "10", "1", real_file, &pol);
    assert(pol.max_fps == GM_FPS_CAP_MIN && pol.game_mode == 1u);

    /* Default profile path helper. */
    char def_path[256];
    assert(gm_frame_pacing_default_profile_path("/tmp/fake-home", def_path, sizeof(def_path)));
    assert(strcmp(def_path, "/tmp/fake-home/Library/Application Support/Garnet/app-profiles.json") == 0);
    assert(!gm_frame_pacing_default_profile_path("/tmp/fake-home", def_path, 8u));

    (void)unlink(sym_file);
    (void)unlink(sym_dir);
    (void)unlink(real_file);
    (void)rmdir(dir);
}

static void test_live_clock_and_pace_now(void) {
    uint64_t t1 = gm_frame_pacing_now_ns();
    uint64_t t2 = gm_frame_pacing_now_ns();
    assert(t1 > 0u && t2 >= t1);

    gm_frame_pacing_policy_t pol = { .max_fps = 1000u, .game_mode = 1u, .exempt = 0u };
    gm_frame_pacing_state_t st;
    gm_frame_pacing_init(&st, &pol);
    gm_frame_pacing_apply_thread_qos(&st.policy);
    assert(gm_frame_pacing_pace_now(&st) == 0u); /* first frame: no sleep */
    uint64_t slept = gm_frame_pacing_pace_now(&st); /* second frame immediately: <= 1ms sleep */
    assert(slept <= UINT64_C(1000000));
    assert(st.paced_frames == 2u);
}

int main(void) {
    test_sanitize_and_clamp();
    test_disabled_off();
    test_cadence_rates(60u);
    test_cadence_rates(120u);
    test_cadence_rates(240u);
    test_hitch_anti_burst_catchup();
    test_exemptions();
    test_json_and_symlink_safety();
    test_live_clock_and_pace_now();
    printf("PASS test-core-frame-pacing\n");
    return 0;
}
