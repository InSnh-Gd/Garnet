#ifndef GARNET_AFMF_POLICY_PURE_H
#define GARNET_AFMF_POLICY_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GARNET_AFMF_PASSTHROUGH = 0,
    GARNET_AFMF_ACTIVE = 1,
} garnet_afmf_policy_mode;

typedef enum {
    GARNET_AFMF_POLICY_REASON_UNLISTED = 0,
    GARNET_AFMF_POLICY_REASON_ENV_DISABLED,
    GARNET_AFMF_POLICY_REASON_WINDOWSERVER_BLOCKED,
    GARNET_AFMF_POLICY_REASON_ENV_ENABLED,
    GARNET_AFMF_POLICY_REASON_ALLOWLIST_MATCH,
    GARNET_AFMF_POLICY_REASON_ALLOWLIST_DISABLED,
    GARNET_AFMF_POLICY_REASON_INVALID_JSON,
} garnet_afmf_policy_reason;

typedef struct {
    garnet_afmf_policy_mode mode;
    bool strict;
    garnet_afmf_policy_reason reason;
} garnet_afmf_policy_decision;

typedef enum {
    GARNET_AFMF_BYPASS_NONE = 0,
    GARNET_AFMF_BYPASS_WARMUP,
    GARNET_AFMF_BYPASS_SCENE_CUT,
    GARNET_AFMF_BYPASS_LOW_CONFIDENCE,
    GARNET_AFMF_BYPASS_RAPID_PAN,
    GARNET_AFMF_BYPASS_LOW_FPS,
    GARNET_AFMF_BYPASS_NEAR_REFRESH,
    GARNET_AFMF_BYPASS_HYSTERESIS,
    GARNET_AFMF_BYPASS_INVALID_TIMING,
} garnet_afmf_bypass_reason;

typedef struct {
    bool strict;
    float min_base_fps;
    float max_refresh_ratio;
    float min_flow_confidence;
    float max_sad_delta;
    float max_rapid_pan_ratio;
    uint32_t recover_stable_frames;
    uint32_t warmup_frames;
    float fps_ema_alpha;
    uint64_t min_half_period_ns;
    uint64_t max_half_period_ns;
} garnet_afmf_guard_config;

typedef struct {
    float flow_confidence;
    float sad_delta;
    float high_vel_ratio;
    bool scd_triggered;
} garnet_afmf_frame_metrics;

typedef struct {
    uint64_t frame_count;
    uint64_t antilag_frame_index;
    uint64_t prev_present_ns;
    double ema_dt_ns;
    uint32_t stable_streak;
    bool active;
    garnet_afmf_bypass_reason last_reason;
} garnet_afmf_guard_state;

typedef struct {
    bool interpolate;
    garnet_afmf_bypass_reason reason;
    float smoothed_fps;
    uint64_t dt_ns;
    uint64_t t_interp_ns;
    uint64_t t_real_ns;
    uint64_t antilag_frame_index;
} garnet_afmf_guard_decision;

enum {
    GARNET_AFMF_MAX_PROFILE_BYTES = 4u * 1024u * 1024u,
    GARNET_AFMF_JSON_MAX_DEPTH = 32,
    GARNET_AFMF_FIELD_MAX = 512,
};

static inline garnet_afmf_guard_config garnet_afmf_guard_config_default(bool strict) {
    garnet_afmf_guard_config cfg;
    cfg.strict = strict;
    cfg.min_base_fps = 35.0f;
    cfg.max_refresh_ratio = 0.92f;
    cfg.min_flow_confidence = 0.55f;
    cfg.max_sad_delta = 0.28f;
    cfg.max_rapid_pan_ratio = 0.45f;
    cfg.recover_stable_frames = 4u;
    cfg.warmup_frames = 2u;
    cfg.fps_ema_alpha = 0.25f;
    cfg.min_half_period_ns = UINT64_C(1000000);   /* 1 ms */
    cfg.max_half_period_ns = UINT64_C(20000000);  /* 20 ms */
    return cfg;
}

static inline void garnet_afmf_guard_reset(garnet_afmf_guard_state *st) {
    if (!st) return;
    uint64_t preserved_idx = st->antilag_frame_index;
    memset(st, 0, sizeof(*st));
    st->antilag_frame_index = preserved_idx;
    st->last_reason = GARNET_AFMF_BYPASS_WARMUP;
}

static inline uint64_t garnet_afmf_compute_target_time(
    uint64_t t_prev_ns,
    uint64_t dt_ns,
    uint64_t min_half_ns,
    uint64_t max_half_ns
) {
    if (min_half_ns > max_half_ns) {
        uint64_t tmp = min_half_ns;
        min_half_ns = max_half_ns;
        max_half_ns = tmp;
    }
    uint64_t half = dt_ns / 2u;
    if (half < min_half_ns) half = min_half_ns;
    if (half > max_half_ns) half = max_half_ns;
    if (t_prev_ns > UINT64_MAX - half) return UINT64_MAX;
    return t_prev_ns + half;
}

static inline garnet_afmf_guard_decision garnet_afmf_guard_evaluate(
    garnet_afmf_guard_state *st,
    const garnet_afmf_guard_config *cfg,
    uint64_t now_ns,
    float display_refresh_hz,
    const garnet_afmf_frame_metrics *metrics
) {
    garnet_afmf_guard_decision out;
    memset(&out, 0, sizeof(out));
    if (!st || !cfg) {
        out.reason = GARNET_AFMF_BYPASS_INVALID_TIMING;
        return out;
    }

    st->antilag_frame_index += 1u;
    out.antilag_frame_index = st->antilag_frame_index;
    out.t_real_ns = now_ns;

    if (now_ns == 0u) {
        st->active = false;
        st->stable_streak = 0u;
        st->last_reason = GARNET_AFMF_BYPASS_INVALID_TIMING;
        out.reason = GARNET_AFMF_BYPASS_INVALID_TIMING;
        return out;
    }

    if (st->prev_present_ns == 0u) {
        st->prev_present_ns = now_ns;
        st->frame_count = 1u;
        st->active = false;
        st->stable_streak = 0u;
        st->last_reason = GARNET_AFMF_BYPASS_WARMUP;
        out.reason = GARNET_AFMF_BYPASS_WARMUP;
        return out;
    }

    /* Non-monotonic timestamp or >2 s idle stall resets pacing history. */
    if (now_ns <= st->prev_present_ns || (now_ns - st->prev_present_ns) > UINT64_C(2000000000)) {
        st->prev_present_ns = now_ns;
        st->frame_count = 1u;
        st->ema_dt_ns = 0.0;
        st->active = false;
        st->stable_streak = 0u;
        st->last_reason = GARNET_AFMF_BYPASS_INVALID_TIMING;
        out.reason = GARNET_AFMF_BYPASS_INVALID_TIMING;
        return out;
    }

    uint64_t prev_t = st->prev_present_ns;
    uint64_t dt_ns = now_ns - prev_t;
    st->prev_present_ns = now_ns;
    st->frame_count += 1u;
    out.dt_ns = dt_ns;

    double alpha = (cfg->fps_ema_alpha > 0.0f && cfg->fps_ema_alpha <= 1.0f)
        ? (double)cfg->fps_ema_alpha
        : 0.25;
    if (st->ema_dt_ns <= 0.0) {
        st->ema_dt_ns = (double)dt_ns;
    } else {
        st->ema_dt_ns = alpha * (double)dt_ns + (1.0 - alpha) * st->ema_dt_ns;
    }
    float smoothed_fps = (st->ema_dt_ns > 0.0) ? (float)(1e9 / st->ema_dt_ns) : 0.0f;
    out.smoothed_fps = smoothed_fps;

    uint32_t warmup = cfg->warmup_frames < 2u ? 2u : cfg->warmup_frames;
    if (st->frame_count < warmup) {
        st->active = false;
        st->stable_streak = 0u;
        st->last_reason = GARNET_AFMF_BYPASS_WARMUP;
        out.reason = GARNET_AFMF_BYPASS_WARMUP;
        return out;
    }

    if (!cfg->strict) {
        st->active = true;
        st->stable_streak = cfg->recover_stable_frames;
        st->last_reason = GARNET_AFMF_BYPASS_NONE;
        out.interpolate = true;
        out.reason = GARNET_AFMF_BYPASS_NONE;
        out.t_interp_ns = garnet_afmf_compute_target_time(
            prev_t, dt_ns, cfg->min_half_period_ns, cfg->max_half_period_ns);
        return out;
    }

    garnet_afmf_bypass_reason trip = GARNET_AFMF_BYPASS_NONE;
    if (metrics) {
        if (metrics->scd_triggered || metrics->sad_delta > cfg->max_sad_delta) {
            trip = GARNET_AFMF_BYPASS_SCENE_CUT;
        } else if (metrics->flow_confidence < cfg->min_flow_confidence) {
            trip = GARNET_AFMF_BYPASS_LOW_CONFIDENCE;
        } else if (metrics->high_vel_ratio > cfg->max_rapid_pan_ratio) {
            trip = GARNET_AFMF_BYPASS_RAPID_PAN;
        }
    }
    if (trip == GARNET_AFMF_BYPASS_NONE && smoothed_fps < cfg->min_base_fps) {
        trip = GARNET_AFMF_BYPASS_LOW_FPS;
    }
    if (trip == GARNET_AFMF_BYPASS_NONE && display_refresh_hz > 0.0f &&
        smoothed_fps >= cfg->max_refresh_ratio * display_refresh_hz) {
        trip = GARNET_AFMF_BYPASS_NEAR_REFRESH;
    }

    if (trip != GARNET_AFMF_BYPASS_NONE) {
        st->active = false;
        st->stable_streak = 0u;
        st->last_reason = trip;
        out.interpolate = false;
        out.reason = trip;
        return out;
    }

    if (!st->active) {
        uint32_t needed = cfg->recover_stable_frames == 0u ? 1u : cfg->recover_stable_frames;
        st->stable_streak += 1u;
        if (st->stable_streak < needed) {
            st->last_reason = GARNET_AFMF_BYPASS_HYSTERESIS;
            out.interpolate = false;
            out.reason = GARNET_AFMF_BYPASS_HYSTERESIS;
            return out;
        }
        st->active = true;
    }

    st->last_reason = GARNET_AFMF_BYPASS_NONE;
    out.interpolate = true;
    out.reason = GARNET_AFMF_BYPASS_NONE;
    out.t_interp_ns = garnet_afmf_compute_target_time(
        prev_t, dt_ns, cfg->min_half_period_ns, cfg->max_half_period_ns);
    return out;
}

/* ---- Minimal fail-closed JSON parser & allowlist matcher ---- */

static inline const char *garnet_afmf_basename(const char *path) {
    if (!path || !path[0]) return "";
    const char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static inline bool garnet_afmf_is_windowserver(const char *bundle_id, const char *exec_path) {
    if (bundle_id && strcmp(bundle_id, "com.apple.WindowServer") == 0) return true;
    const char *base = garnet_afmf_basename(exec_path);
    return strcmp(base, "WindowServer") == 0;
}

static inline bool garnet_afmf_exec_matches_app_path(const char *exec_path, const char *app_path) {
    if (!exec_path || !exec_path[0] || !app_path || !app_path[0]) return false;
    if (strcmp(exec_path, app_path) == 0) return true;

    size_t alen = strlen(app_path);
    while (alen > 1u && app_path[alen - 1u] == '/') alen--;
    if (alen > 4u && memcmp(app_path + alen - 4u, ".app", 4u) == 0) {
        static const char suffix[] = "/Contents/MacOS/";
        size_t slen = sizeof(suffix) - 1u;
        size_t elen = strlen(exec_path);
        if (elen > alen + slen &&
            memcmp(exec_path, app_path, alen) == 0 &&
            memcmp(exec_path + alen, suffix, slen) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct {
    const char *p;
    const char *end;
    bool err;
} garnet_afmf_jcur;

static inline void garnet_afmf_jws(garnet_afmf_jcur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r')) {
        c->p++;
    }
}

static inline int garnet_afmf_hexval(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static inline bool garnet_afmf_jstring(garnet_afmf_jcur *c, char *out, size_t out_cap) {
    garnet_afmf_jws(c);
    if (c->p >= c->end || *c->p != '"') {
        c->err = true;
        return false;
    }
    c->p++;
    size_t len = 0u;
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch == '"') {
            if (out && out_cap > 0u) out[len < out_cap ? len : out_cap - 1u] = '\0';
            return true;
        }
        if (ch < 0x20u) {
            c->err = true;
            return false;
        }
        if (ch == '\\') {
            if (c->p >= c->end) {
                c->err = true;
                return false;
            }
            char esc = *c->p++;
            unsigned char decoded = 0u;
            switch (esc) {
            case '"':  decoded = '"'; break;
            case '\\': decoded = '\\'; break;
            case '/':  decoded = '/'; break;
            case 'b':  decoded = '\b'; break;
            case 'f':  decoded = '\f'; break;
            case 'n':  decoded = '\n'; break;
            case 'r':  decoded = '\r'; break;
            case 't':  decoded = '\t'; break;
            case 'u': {
                if ((size_t)(c->end - c->p) < 4u) {
                    c->err = true;
                    return false;
                }
                int h0 = garnet_afmf_hexval(c->p[0]);
                int h1 = garnet_afmf_hexval(c->p[1]);
                int h2 = garnet_afmf_hexval(c->p[2]);
                int h3 = garnet_afmf_hexval(c->p[3]);
                if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) {
                    c->err = true;
                    return false;
                }
                uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                c->p += 4;
                decoded = (cp < 0x80u) ? (unsigned char)cp : (unsigned char)'?';
                break;
            }
            default:
                c->err = true;
                return false;
            }
            if (out && out_cap > 0u && len + 1u < out_cap) out[len++] = (char)decoded;
        } else {
            if (out && out_cap > 0u && len + 1u < out_cap) out[len++] = (char)ch;
        }
    }
    c->err = true;
    return false;
}

static inline bool garnet_afmf_jbool(garnet_afmf_jcur *c, bool *out) {
    garnet_afmf_jws(c);
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "true", 4u) == 0) {
        c->p += 4;
        *out = true;
        return true;
    }
    if ((size_t)(c->end - c->p) >= 5u && memcmp(c->p, "false", 5u) == 0) {
        c->p += 5;
        *out = false;
        return true;
    }
    c->err = true;
    return false;
}

static inline bool garnet_afmf_jnull(garnet_afmf_jcur *c) {
    garnet_afmf_jws(c);
    if ((size_t)(c->end - c->p) >= 4u && memcmp(c->p, "null", 4u) == 0) {
        c->p += 4;
        return true;
    }
    return false;
}

static inline bool garnet_afmf_jint(garnet_afmf_jcur *c, int64_t *out) {
    garnet_afmf_jws(c);
    if (c->p >= c->end) {
        c->err = true;
        return false;
    }
    bool neg = false;
    if (*c->p == '-') {
        neg = true;
        c->p++;
    }
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') {
        c->err = true;
        return false;
    }
    uint64_t val = 0u;
    while (c->p < c->end && *c->p >= '0' && *c->p <= '9') {
        if (val > ((uint64_t)INT64_MAX - 9u) / 10u) {
            c->err = true;
            return false;
        }
        val = val * 10u + (uint64_t)(*c->p - '0');
        c->p++;
    }
    *out = neg ? -(int64_t)val : (int64_t)val;
    return true;
}

static inline bool garnet_afmf_jskip(garnet_afmf_jcur *c, int depth) {
    if (depth > GARNET_AFMF_JSON_MAX_DEPTH) {
        c->err = true;
        return false;
    }
    garnet_afmf_jws(c);
    if (c->p >= c->end) {
        c->err = true;
        return false;
    }
    char ch = *c->p;
    if (ch == '"') {
        return garnet_afmf_jstring(c, NULL, 0u);
    }
    if (ch == '{') {
        c->p++;
        garnet_afmf_jws(c);
        if (c->p < c->end && *c->p == '}') {
            c->p++;
            return true;
        }
        for (;;) {
            if (!garnet_afmf_jstring(c, NULL, 0u)) return false;
            garnet_afmf_jws(c);
            if (c->p >= c->end || *c->p != ':') { c->err = true; return false; }
            c->p++;
            if (!garnet_afmf_jskip(c, depth + 1)) return false;
            garnet_afmf_jws(c);
            if (c->p < c->end && *c->p == ',') { c->p++; continue; }
            if (c->p < c->end && *c->p == '}') { c->p++; return true; }
            c->err = true;
            return false;
        }
    }
    if (ch == '[') {
        c->p++;
        garnet_afmf_jws(c);
        if (c->p < c->end && *c->p == ']') {
            c->p++;
            return true;
        }
        for (;;) {
            if (!garnet_afmf_jskip(c, depth + 1)) return false;
            garnet_afmf_jws(c);
            if (c->p < c->end && *c->p == ',') { c->p++; continue; }
            if (c->p < c->end && *c->p == ']') { c->p++; return true; }
            c->err = true;
            return false;
        }
    }
    if (ch == 't' || ch == 'f') {
        bool dummy = false;
        return garnet_afmf_jbool(c, &dummy);
    }
    if (ch == 'n') {
        if (!garnet_afmf_jnull(c)) { c->err = true; return false; }
        return true;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        if (ch == '-') c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') { c->err = true; return false; }
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
        if (c->p < c->end && *c->p == '.') {
            c->p++;
            if (c->p >= c->end || *c->p < '0' || *c->p > '9') { c->err = true; return false; }
            while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
        }
        if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
            c->p++;
            if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
            if (c->p >= c->end || *c->p < '0' || *c->p > '9') { c->err = true; return false; }
            while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
        }
        return true;
    }
    c->err = true;
    return false;
}

static inline bool garnet_afmf_parse_opt_string(garnet_afmf_jcur *c, char *out, size_t cap) {
    if (garnet_afmf_jnull(c)) {
        if (out && cap > 0u) out[0] = '\0';
        return true;
    }
    return garnet_afmf_jstring(c, out, cap);
}

static inline garnet_afmf_policy_decision garnet_afmf_evaluate_policy_json(
    const char *env_afmf,
    const char *env_afmf_strict,
    const char *json_buf,
    size_t json_len,
    const char *process_bundle_id,
    const char *process_exec_path
) {
    garnet_afmf_policy_decision dec;
    dec.mode = GARNET_AFMF_PASSTHROUGH;
    dec.strict = true;
    dec.reason = GARNET_AFMF_POLICY_REASON_UNLISTED;

    bool env_strict_off = (env_afmf_strict && strcmp(env_afmf_strict, "0") == 0);

    if (garnet_afmf_is_windowserver(process_bundle_id, process_exec_path)) {
        dec.reason = GARNET_AFMF_POLICY_REASON_WINDOWSERVER_BLOCKED;
        return dec;
    }

    if (env_afmf && env_afmf[0] != '\0') {
        if (strcmp(env_afmf, "0") == 0) {
            dec.reason = GARNET_AFMF_POLICY_REASON_ENV_DISABLED;
            return dec;
        }
        if (strcmp(env_afmf, "1") == 0) {
            dec.mode = GARNET_AFMF_ACTIVE;
            dec.strict = !env_strict_off;
            dec.reason = GARNET_AFMF_POLICY_REASON_ENV_ENABLED;
            return dec;
        }
        dec.reason = GARNET_AFMF_POLICY_REASON_ENV_DISABLED;
        return dec;
    }

    if (!json_buf || json_len == 0u || json_len > GARNET_AFMF_MAX_PROFILE_BYTES) {
        return dec;
    }

    const char *exec_base = garnet_afmf_basename(process_exec_path);
    garnet_afmf_jcur cur = { json_buf, json_buf + json_len, false };
    garnet_afmf_jws(&cur);
    if (cur.p >= cur.end || *cur.p != '{') {
        dec.reason = GARNET_AFMF_POLICY_REASON_INVALID_JSON;
        return dec;
    }
    cur.p++;

    bool has_schema = false;
    int64_t schema_version = 0;
    bool matched_any = false;
    bool matched_afmf = false;
    bool matched_strict = true;

    garnet_afmf_jws(&cur);
    if (cur.p < cur.end && *cur.p == '}') {
        cur.p++;
    } else {
        for (;;) {
            char key[64];
            if (!garnet_afmf_jstring(&cur, key, sizeof(key))) break;
            garnet_afmf_jws(&cur);
            if (cur.p >= cur.end || *cur.p != ':') { cur.err = true; break; }
            cur.p++;

            if (strcmp(key, "schemaVersion") == 0) {
                if (!garnet_afmf_jint(&cur, &schema_version)) break;
                has_schema = true;
            } else if (strcmp(key, "profiles") == 0) {
                garnet_afmf_jws(&cur);
                if (cur.p >= cur.end || *cur.p != '[') { cur.err = true; break; }
                cur.p++;
                garnet_afmf_jws(&cur);
                if (cur.p < cur.end && *cur.p == ']') {
                    cur.p++;
                } else {
                    for (;;) {
                        garnet_afmf_jws(&cur);
                        if (cur.p >= cur.end || *cur.p != '{') { cur.err = true; break; }
                        cur.p++;

                        char p_id[GARNET_AFMF_FIELD_MAX] = {0};
                        char p_bid[GARNET_AFMF_FIELD_MAX] = {0};
                        char p_exec[GARNET_AFMF_FIELD_MAX] = {0};
                        char p_path[GARNET_AFMF_FIELD_MAX] = {0};
                        bool p_afmf = false;
                        bool p_strict = true;

                        garnet_afmf_jws(&cur);
                        if (cur.p < cur.end && *cur.p == '}') {
                            cur.p++;
                        } else {
                            for (;;) {
                                char pkey[64];
                                if (!garnet_afmf_jstring(&cur, pkey, sizeof(pkey))) break;
                                garnet_afmf_jws(&cur);
                                if (cur.p >= cur.end || *cur.p != ':') { cur.err = true; break; }
                                cur.p++;

                                if (strcmp(pkey, "id") == 0) {
                                    if (!garnet_afmf_jstring(&cur, p_id, sizeof(p_id))) break;
                                } else if (strcmp(pkey, "bundleIdentifier") == 0) {
                                    if (!garnet_afmf_parse_opt_string(&cur, p_bid, sizeof(p_bid))) break;
                                } else if (strcmp(pkey, "executableName") == 0) {
                                    if (!garnet_afmf_parse_opt_string(&cur, p_exec, sizeof(p_exec))) break;
                                } else if (strcmp(pkey, "appPath") == 0) {
                                    if (!garnet_afmf_parse_opt_string(&cur, p_path, sizeof(p_path))) break;
                                } else if (strcmp(pkey, "experimentalAFMF") == 0) {
                                    if (!garnet_afmf_jbool(&cur, &p_afmf)) break;
                                } else if (strcmp(pkey, "afmfStrict") == 0) {
                                    if (!garnet_afmf_jbool(&cur, &p_strict)) break;
                                } else {
                                    if (!garnet_afmf_jskip(&cur, 2)) break;
                                }

                                garnet_afmf_jws(&cur);
                                if (cur.p < cur.end && *cur.p == ',') { cur.p++; continue; }
                                if (cur.p < cur.end && *cur.p == '}') { cur.p++; break; }
                                cur.err = true;
                                break;
                            }
                        }
                        if (cur.err) break;

                        bool is_match = false;
                        if (process_bundle_id && process_bundle_id[0]) {
                            if ((p_bid[0] && strcmp(p_bid, process_bundle_id) == 0) ||
                                (p_id[0] && strcmp(p_id, process_bundle_id) == 0)) {
                                is_match = true;
                            }
                        }
                        if (!is_match && garnet_afmf_exec_matches_app_path(process_exec_path, p_path)) {
                            is_match = true;
                        }
                        if (!is_match && exec_base[0]) {
                            if ((p_exec[0] && strcmp(p_exec, exec_base) == 0) ||
                                (p_id[0] && strcmp(p_id, exec_base) == 0)) {
                                is_match = true;
                            }
                        }
                        if (is_match && !matched_any) {
                            matched_any = true;
                            matched_afmf = p_afmf;
                            matched_strict = p_strict;
                        }

                        garnet_afmf_jws(&cur);
                        if (cur.p < cur.end && *cur.p == ',') { cur.p++; continue; }
                        if (cur.p < cur.end && *cur.p == ']') { cur.p++; break; }
                        cur.err = true;
                        break;
                    }
                }
                if (cur.err) break;
            } else {
                if (!garnet_afmf_jskip(&cur, 1)) break;
            }

            garnet_afmf_jws(&cur);
            if (cur.p < cur.end && *cur.p == ',') { cur.p++; continue; }
            if (cur.p < cur.end && *cur.p == '}') { cur.p++; break; }
            cur.err = true;
            break;
        }
    }

    garnet_afmf_jws(&cur);
    if (cur.err || cur.p != cur.end || !has_schema || schema_version != 1) {
        dec.mode = GARNET_AFMF_PASSTHROUGH;
        dec.strict = true;
        dec.reason = GARNET_AFMF_POLICY_REASON_INVALID_JSON;
        return dec;
    }

    if (!matched_any) {
        dec.mode = GARNET_AFMF_PASSTHROUGH;
        dec.reason = GARNET_AFMF_POLICY_REASON_UNLISTED;
        return dec;
    }

    if (!matched_afmf) {
        dec.mode = GARNET_AFMF_PASSTHROUGH;
        dec.reason = GARNET_AFMF_POLICY_REASON_ALLOWLIST_DISABLED;
        return dec;
    }

    dec.mode = GARNET_AFMF_ACTIVE;
    dec.strict = matched_strict && !env_strict_off;
    dec.reason = GARNET_AFMF_POLICY_REASON_ALLOWLIST_MATCH;
    return dec;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_AFMF_POLICY_PURE_H */
