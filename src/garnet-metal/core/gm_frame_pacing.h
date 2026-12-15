/* SPDX-License-Identifier: MIT */
/*
 * gm_frame_pacing.h - Per-app FPS cap pacing and Game Mode scheduling policy.
 *
 * Self-contained pacing and scheduling policy module (no ObjC/Vulkan dependencies)
 * so Linux ASan+UBSan tests can exercise exact monotonic cadence, hitch anti-burst
 * protection, symlink-safe app-profiles.json parsing, WindowServer/daemon exemption,
 * and environment override precedence deterministically.
 */
#ifndef GM_FRAME_PACING_H
#define GM_FRAME_PACING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GM_FPS_CAP_MIN 15u
#define GM_FPS_CAP_MAX 1000u
#define GM_FRAME_PACING_MAX_PROFILE_BYTES (4u * 1024u * 1024u)

typedef struct gm_frame_pacing_policy {
    uint32_t max_fps;   /* 0 = unlimited; otherwise clamped to [15, 1000] */
    uint8_t  game_mode; /* 0 = default, 1 = elevated foreground QoS / priority */
    uint8_t  exempt;    /* 1 = WindowServer or system daemon (always off) */
    uint8_t  _pad[2];
} gm_frame_pacing_policy_t;

typedef struct gm_frame_pacing_state {
    gm_frame_pacing_policy_t policy;
    uint64_t                 frame_period_ns;
    uint64_t                 next_deadline_ns;
    uint64_t                 paced_frames;
    uint64_t                 slept_ns_total;
    uint64_t                 catchup_resets;
} gm_frame_pacing_state_t;

/* Clamp positive FPS to [GM_FPS_CAP_MIN, GM_FPS_CAP_MAX]; <= 0 disables (0). */
uint32_t gm_frame_pacing_sanitize_fps(int64_t raw_fps);

/* Return true for WindowServer, root daemons, and core macOS UI daemons. */
bool gm_frame_pacing_is_exempt_process(bool is_windowserver,
                                       const char *bundle_id,
                                       const char *proc_name,
                                       uint32_t euid);

/* Parse AppColdCacheConfig app-profiles.json for a matching bundle/executable.
 * Returns 1 if matched, 0 if no matching profile, -1 on invalid JSON/schema.
 * out_fps receives sanitized FPS (0 if absent/null/0); out_game_mode receives
 * 1 (true), 0 (false), or -1 (absent/null). */
int gm_frame_pacing_parse_profile_json(const char *json,
                                       size_t len,
                                       const char *bundle_id,
                                       const char *proc_name,
                                       uint32_t *out_fps,
                                       int *out_game_mode);

/* Symlink-safe regular-file loader for app-profiles.json (O_NOFOLLOW).
 * Returns 1 if matched, 0 if absent or no match, -1 on symlink/invalid file. */
int gm_frame_pacing_load_profile_file(const char *path,
                                      const char *bundle_id,
                                      const char *proc_name,
                                      uint32_t *out_fps,
                                      int *out_game_mode);

/* Build default "$HOME/Library/Application Support/Garnet/app-profiles.json".
 * Returns true if formatted within buf_sz. */
bool gm_frame_pacing_default_profile_path(const char *home_dir,
                                          char *buf,
                                          size_t buf_sz);

/* Resolve effective per-process policy:
 *   WindowServer/daemon exemption > env overrides > per-app profile > off.
 * GARNET_FPS_CAP=0 hard-disables FPS capping; GARNET_GAME_MODE=0 hard-disables Game Mode. */
void gm_frame_pacing_resolve_policy(bool is_windowserver,
                                    const char *bundle_id,
                                    const char *proc_name,
                                    uint32_t euid,
                                    const char *env_fps_cap,
                                    const char *env_game_mode,
                                    const char *profile_path,
                                    gm_frame_pacing_policy_t *out);

/* Initialize pacing state from a resolved policy. */
void gm_frame_pacing_init(gm_frame_pacing_state_t *st,
                          const gm_frame_pacing_policy_t *policy);

/* Pure drift-compensated frame pacing calculation with hitch anti-burst protection.
 * Returns nanoseconds to sleep before presenting (0 on first frame, off, or late). */
uint64_t gm_frame_pacing_next_sleep_ns(gm_frame_pacing_state_t *st, uint64_t now_ns);

/* Kernel submission priority hint: 1 (high) when active Game Mode, else 0. */
uint32_t gm_frame_pacing_submit_priority_hint(const gm_frame_pacing_policy_t *policy);

/* Monotonic clock in nanoseconds (mach_absolute_time on macOS, CLOCK_MONOTONIC elsewhere). */
uint64_t gm_frame_pacing_now_ns(void);

/* Pace current frame using monotonic clock + nanosleep. Returns slept duration in ns. */
uint64_t gm_frame_pacing_pace_now(gm_frame_pacing_state_t *st);

/* Promote calling thread to QOS_CLASS_USER_INTERACTIVE on macOS when Game Mode is active. */
void gm_frame_pacing_apply_thread_qos(const gm_frame_pacing_policy_t *policy);

#ifdef __cplusplus
}
#endif

#endif /* GM_FRAME_PACING_H */
