/* SPDX-License-Identifier: MIT */
/*
 * gm_frame_pacing.c - Per-app FPS cap pacing and Game Mode scheduling policy.
 */
#include "gm_frame_pacing.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#endif

uint32_t gm_frame_pacing_sanitize_fps(int64_t raw_fps) {
    if (raw_fps <= 0) return 0u;
    if (raw_fps < (int64_t)GM_FPS_CAP_MIN) return GM_FPS_CAP_MIN;
    if (raw_fps > (int64_t)GM_FPS_CAP_MAX) return GM_FPS_CAP_MAX;
    return (uint32_t)raw_fps;
}

static bool gm_fp_str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool gm_fp_has_prefix(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    const size_t n = strlen(prefix);
    return strncmp(s, prefix, n) == 0;
}

bool gm_frame_pacing_is_exempt_process(bool is_windowserver,
                                       const char *bundle_id,
                                       const char *proc_name,
                                       uint32_t euid) {
    if (is_windowserver) return true;
    if (euid == 0u) return true;

    if (proc_name && proc_name[0]) {
        static const char *const kExemptProcs[] = {
            "WindowServer",
            "loginwindow",
            "Dock",
            "ControlCenter",
            "NotificationCenter",
            "launchd",
            "coreaudiod",
            "mds",
            "mds_stores",
            "UserEventAgent",
            "bluetoothd",
            "distnoted",
            "cfprefsd",
        };
        for (size_t i = 0u; i < sizeof(kExemptProcs) / sizeof(kExemptProcs[0]); ++i) {
            if (strcmp(proc_name, kExemptProcs[i]) == 0) return true;
        }
    }

    if (bundle_id && bundle_id[0]) {
        static const char *const kExemptPrefixes[] = {
            "com.apple.WindowServer",
            "com.apple.loginwindow",
            "com.apple.dock",
            "com.apple.controlcenter",
            "com.apple.notificationcenterui",
        };
        for (size_t i = 0u; i < sizeof(kExemptPrefixes) / sizeof(kExemptPrefixes[0]); ++i) {
            if (gm_fp_has_prefix(bundle_id, kExemptPrefixes[i])) return true;
        }
    }
    return false;
}

/* ---- Minimal bounded JSON scanner for AppColdCacheConfig app-profiles.json ---- */

typedef struct {
    const char *p;
    const char *end;
} gm_json_cur_t;

static void gm_j_ws(gm_json_cur_t *c) {
    while (c->p < c->end) {
        const unsigned char ch = (unsigned char)*c->p;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            c->p++;
        } else {
            break;
        }
    }
}

static bool gm_j_parse_string(gm_json_cur_t *c, char *out, size_t out_sz) {
    gm_j_ws(c);
    if (c->p >= c->end || *c->p != '"') return false;
    c->p++;
    size_t n = 0u;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && out_sz > 0u) out[n < out_sz ? n : out_sz - 1u] = '\0';
            return true;
        }
        if (ch == '\\') {
            if (c->p >= c->end) return false;
            char esc = *c->p++;
            switch (esc) {
            case '"':  ch = '"';  break;
            case '\\': ch = '\\'; break;
            case '/':  ch = '/';  break;
            case 'b':  ch = '\b'; break;
            case 'f':  ch = '\f'; break;
            case 'n':  ch = '\n'; break;
            case 'r':  ch = '\r'; break;
            case 't':  ch = '\t'; break;
            case 'u':
                /* Skip 4 hex digits; preserve '?' placeholder if outside ASCII. */
                if (c->end - c->p < 4) return false;
                for (int i = 0; i < 4; ++i) {
                    if (!isxdigit((unsigned char)c->p[i])) return false;
                }
                c->p += 4;
                ch = '?';
                break;
            default:
                return false;
            }
        }
        if (out && out_sz > 1u && n + 1u < out_sz) {
            out[n++] = ch;
        }
    }
    return false;
}

static bool gm_j_parse_int64(gm_json_cur_t *c, int64_t *out) {
    gm_j_ws(c);
    const char *start = c->p;
    if (c->p < c->end && *c->p == '-') c->p++;
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
    while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    /* Reject fractional/exponent numbers for integer fields. */
    if (c->p < c->end && (*c->p == '.' || *c->p == 'e' || *c->p == 'E')) return false;
    char tmp[32];
    const size_t len = (size_t)(c->p - start);
    if (len == 0u || len >= sizeof(tmp)) return false;
    memcpy(tmp, start, len);
    tmp[len] = '\0';
    errno = 0;
    char *ep = NULL;
    long long v = strtoll(tmp, &ep, 10);
    if (errno != 0 || !ep || *ep != '\0') return false;
    if (out) *out = (int64_t)v;
    return true;
}

static bool gm_j_skip_value(gm_json_cur_t *c, int depth);

static bool gm_j_skip_container(gm_json_cur_t *c, char open_ch, char close_ch, int depth) {
    if (depth > 32 || c->p >= c->end || *c->p != open_ch) return false;
    c->p++;
    gm_j_ws(c);
    if (c->p < c->end && *c->p == close_ch) {
        c->p++;
        return true;
    }
    while (c->p < c->end) {
        if (open_ch == '{') {
            if (!gm_j_parse_string(c, NULL, 0u)) return false;
            gm_j_ws(c);
            if (c->p >= c->end || *c->p != ':') return false;
            c->p++;
        }
        if (!gm_j_skip_value(c, depth + 1)) return false;
        gm_j_ws(c);
        if (c->p >= c->end) return false;
        if (*c->p == close_ch) {
            c->p++;
            return true;
        }
        if (*c->p != ',') return false;
        c->p++;
    }
    return false;
}

static bool gm_j_skip_value(gm_json_cur_t *c, int depth) {
    gm_j_ws(c);
    if (c->p >= c->end) return false;
    const char ch = *c->p;
    if (ch == '"') return gm_j_parse_string(c, NULL, 0u);
    if (ch == '{') return gm_j_skip_container(c, '{', '}', depth);
    if (ch == '[') return gm_j_skip_container(c, '[', ']', depth);
    if (ch == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        return true;
    }
    if (ch == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        return true;
    }
    if (ch == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        return true;
    }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        if (*c->p == '-') c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
        if (c->p < c->end && *c->p == '.') {
            c->p++;
            if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
            while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
        }
        if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
            c->p++;
            if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
            if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
            while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
        }
        return true;
    }
    return false;
}

static bool gm_fp_matches_target(const char *cand,
                                 const char *bundle_id,
                                 const char *proc_name) {
    if (!cand || !cand[0]) return false;
    if (bundle_id && bundle_id[0] && strcmp(cand, bundle_id) == 0) return true;
    if (proc_name && proc_name[0] && strcmp(cand, proc_name) == 0) return true;
    return false;
}

static int gm_j_parse_profile_obj(gm_json_cur_t *c,
                                  const char *bundle_id,
                                  const char *proc_name,
                                  uint32_t *out_fps,
                                  int *out_game_mode) {
    gm_j_ws(c);
    if (c->p >= c->end || *c->p != '{') return -1;
    c->p++;
    gm_j_ws(c);

    char id_buf[256] = {0};
    char bid_buf[256] = {0};
    char exec_buf[256] = {0};
    uint32_t fps = 0u;
    int game_mode = -1;

    if (c->p < c->end && *c->p == '}') {
        c->p++;
        return 0;
    }

    while (c->p < c->end) {
        char key[64] = {0};
        if (!gm_j_parse_string(c, key, sizeof(key))) return -1;
        gm_j_ws(c);
        if (c->p >= c->end || *c->p != ':') return -1;
        c->p++;
        gm_j_ws(c);

        if (strcmp(key, "id") == 0) {
            if (!gm_j_parse_string(c, id_buf, sizeof(id_buf))) return -1;
        } else if (strcmp(key, "bundleIdentifier") == 0) {
            if (c->p < c->end && *c->p == 'n') {
                if (!gm_j_skip_value(c, 0)) return -1;
            } else if (!gm_j_parse_string(c, bid_buf, sizeof(bid_buf))) {
                return -1;
            }
        } else if (strcmp(key, "executableName") == 0) {
            if (c->p < c->end && *c->p == 'n') {
                if (!gm_j_skip_value(c, 0)) return -1;
            } else if (!gm_j_parse_string(c, exec_buf, sizeof(exec_buf))) {
                return -1;
            }
        } else if (strcmp(key, "fpsCap") == 0) {
            if (c->p < c->end && *c->p == 'n') {
                if (!gm_j_skip_value(c, 0)) return -1;
                fps = 0u;
            } else {
                int64_t raw = 0;
                if (!gm_j_parse_int64(c, &raw)) return -1;
                fps = gm_frame_pacing_sanitize_fps(raw);
            }
        } else if (strcmp(key, "gameMode") == 0) {
            if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
                c->p += 4;
                game_mode = 1;
            } else if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
                c->p += 5;
                game_mode = 0;
            } else if (c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
                c->p += 4;
                game_mode = -1;
            } else {
                return -1;
            }
        } else {
            if (!gm_j_skip_value(c, 0)) return -1;
        }

        gm_j_ws(c);
        if (c->p >= c->end) return -1;
        if (*c->p == '}') {
            c->p++;
            if (gm_fp_matches_target(id_buf, bundle_id, proc_name) ||
                gm_fp_matches_target(bid_buf, bundle_id, proc_name) ||
                gm_fp_matches_target(exec_buf, bundle_id, proc_name)) {
                if (out_fps) *out_fps = fps;
                if (out_game_mode) *out_game_mode = game_mode;
                return 1;
            }
            return 0;
        }
        if (*c->p != ',') return -1;
        c->p++;
    }
    return -1;
}

int gm_frame_pacing_parse_profile_json(const char *json,
                                       size_t len,
                                       const char *bundle_id,
                                       const char *proc_name,
                                       uint32_t *out_fps,
                                       int *out_game_mode) {
    if (out_fps) *out_fps = 0u;
    if (out_game_mode) *out_game_mode = -1;
    if (!json || len == 0u || len > GM_FRAME_PACING_MAX_PROFILE_BYTES) return -1;

    gm_json_cur_t c = { json, json + len };
    gm_j_ws(&c);
    if (c.p >= c.end || *c.p != '{') return -1;
    c.p++;
    gm_j_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
        return 0;
    }

    int schema_ok = 1;
    int matched = 0;
    uint32_t found_fps = 0u;
    int found_gm = -1;

    while (c.p < c.end) {
        char key[64] = {0};
        if (!gm_j_parse_string(&c, key, sizeof(key))) return -1;
        gm_j_ws(&c);
        if (c.p >= c.end || *c.p != ':') return -1;
        c.p++;
        gm_j_ws(&c);

        if (strcmp(key, "schemaVersion") == 0) {
            int64_t ver = 0;
            if (!gm_j_parse_int64(&c, &ver)) return -1;
            if (ver != 1) schema_ok = 0;
        } else if (strcmp(key, "profiles") == 0) {
            if (c.p >= c.end || *c.p != '[') return -1;
            c.p++;
            gm_j_ws(&c);
            if (c.p < c.end && *c.p == ']') {
                c.p++;
            } else {
                while (c.p < c.end) {
                    uint32_t cur_fps = 0u;
                    int cur_gm = -1;
                    int rc = gm_j_parse_profile_obj(&c, bundle_id, proc_name, &cur_fps, &cur_gm);
                    if (rc < 0) return -1;
                    if (rc == 1 && !matched) {
                        matched = 1;
                        found_fps = cur_fps;
                        found_gm = cur_gm;
                    }
                    gm_j_ws(&c);
                    if (c.p >= c.end) return -1;
                    if (*c.p == ']') {
                        c.p++;
                        break;
                    }
                    if (*c.p != ',') return -1;
                    c.p++;
                }
            }
        } else {
            if (!gm_j_skip_value(&c, 0)) return -1;
        }

        gm_j_ws(&c);
        if (c.p >= c.end) return -1;
        if (*c.p == '}') {
            c.p++;
            break;
        }
        if (*c.p != ',') return -1;
        c.p++;
    }

    if (!schema_ok) return -1;
    if (matched) {
        if (out_fps) *out_fps = found_fps;
        if (out_game_mode) *out_game_mode = found_gm;
        return 1;
    }
    return 0;
}

int gm_frame_pacing_load_profile_file(const char *path,
                                      const char *bundle_id,
                                      const char *proc_name,
                                      uint32_t *out_fps,
                                      int *out_game_mode) {
    if (out_fps) *out_fps = 0u;
    if (out_game_mode) *out_game_mode = -1;
    if (!path || !path[0]) return 0;

    /* Reject symlinked parent directory or target file via openat(O_NOFOLLOW). */
    const char *slash = strrchr(path, '/');
    int fd = -1;
    if (slash) {
        char dir_buf[PATH_MAX];
        const size_t dlen = (slash == path) ? 1u : (size_t)(slash - path);
        if (dlen >= sizeof(dir_buf)) return -1;
        memcpy(dir_buf, path, dlen);
        dir_buf[dlen] = '\0';
        const char *base = slash + 1;
        if (!base[0]) return -1;

        int dfd = open(dir_buf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dfd < 0) {
            if (errno == ENOENT) return 0;
            return -1;
        }
        fd = openat(dfd, base, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        const int saved_errno = errno;
        close(dfd);
        if (fd < 0) {
            if (saved_errno == ENOENT) return 0;
            return -1;
        }
    } else {
        fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            if (errno == ENOENT) return 0;
            return -1;
        }
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > GM_FRAME_PACING_MAX_PROFILE_BYTES) {
        close(fd);
        return -1;
    }
    const size_t fsize = (size_t)st.st_size;
    if (fsize == 0u) {
        close(fd);
        return 0;
    }

    char *buf = (char *)malloc(fsize + 1u);
    if (!buf) {
        close(fd);
        return -1;
    }
    size_t got = 0u;
    while (got < fsize) {
        ssize_t r = read(fd, buf + got, fsize - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return -1;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    buf[got] = '\0';

    int rc = gm_frame_pacing_parse_profile_json(buf, got, bundle_id, proc_name,
                                                out_fps, out_game_mode);
    free(buf);
    return rc;
}

bool gm_frame_pacing_default_profile_path(const char *home_dir,
                                          char *buf,
                                          size_t buf_sz) {
    if (!home_dir || !home_dir[0] || !buf || buf_sz == 0u) return false;
    int n = snprintf(buf, buf_sz,
                     "%s/Library/Application Support/Garnet/app-profiles.json",
                     home_dir);
    return n > 0 && (size_t)n < buf_sz;
}

static bool gm_fp_parse_env_int(const char *raw, int64_t *out) {
    if (!raw) return false;
    while (*raw && isspace((unsigned char)*raw)) raw++;
    if (!*raw) return false;
    errno = 0;
    char *ep = NULL;
    long long v = strtoll(raw, &ep, 10);
    if (errno != 0 || ep == raw) return false;
    while (*ep && isspace((unsigned char)*ep)) ep++;
    if (*ep != '\0') return false;
    *out = (int64_t)v;
    return true;
}

static int gm_fp_parse_env_bool(const char *raw) {
    if (!raw) return -1;
    while (*raw && isspace((unsigned char)*raw)) raw++;
    if (!*raw) return -1;
    char tmp[16];
    size_t n = 0u;
    while (raw[n] && !isspace((unsigned char)raw[n]) && n + 1u < sizeof(tmp)) {
        tmp[n] = raw[n];
        ++n;
    }
    const char *tail = raw + n;
    while (*tail && isspace((unsigned char)*tail)) tail++;
    if (*tail != '\0') return -1;
    tmp[n] = '\0';
    if (strcmp(tmp, "1") == 0 || gm_fp_str_eq_ci(tmp, "true") || gm_fp_str_eq_ci(tmp, "on")) {
        return 1;
    }
    if (strcmp(tmp, "0") == 0 || gm_fp_str_eq_ci(tmp, "false") || gm_fp_str_eq_ci(tmp, "off")) {
        return 0;
    }
    return -1;
}

void gm_frame_pacing_resolve_policy(bool is_windowserver,
                                    const char *bundle_id,
                                    const char *proc_name,
                                    uint32_t euid,
                                    const char *env_fps_cap,
                                    const char *env_game_mode,
                                    const char *profile_path,
                                    gm_frame_pacing_policy_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));

    if (gm_frame_pacing_is_exempt_process(is_windowserver, bundle_id, proc_name, euid)) {
        out->exempt = 1u;
        return;
    }

    uint32_t fps = 0u;
    int gm = 0;

    if (profile_path && profile_path[0]) {
        uint32_t pf_fps = 0u;
        int pf_gm = -1;
        if (gm_frame_pacing_load_profile_file(profile_path, bundle_id, proc_name,
                                              &pf_fps, &pf_gm) == 1) {
            fps = pf_fps;
            if (pf_gm >= 0) gm = pf_gm;
        }
    }

    if (env_fps_cap && env_fps_cap[0]) {
        int64_t env_val = 0;
        if (gm_fp_parse_env_int(env_fps_cap, &env_val)) {
            fps = gm_frame_pacing_sanitize_fps(env_val);
        }
    }

    if (env_game_mode && env_game_mode[0]) {
        int env_gm = gm_fp_parse_env_bool(env_game_mode);
        if (env_gm >= 0) {
            gm = env_gm;
        }
    }

    out->max_fps = fps;
    out->game_mode = (gm > 0) ? 1u : 0u;
}

void gm_frame_pacing_init(gm_frame_pacing_state_t *st,
                          const gm_frame_pacing_policy_t *policy) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    if (!policy) return;
    st->policy = *policy;
    if (st->policy.exempt) {
        st->policy.max_fps = 0u;
        st->policy.game_mode = 0u;
        return;
    }
    st->policy.max_fps = gm_frame_pacing_sanitize_fps((int64_t)st->policy.max_fps);
    st->policy.game_mode = st->policy.game_mode ? 1u : 0u;
    if (st->policy.max_fps > 0u) {
        st->frame_period_ns = UINT64_C(1000000000) / (uint64_t)st->policy.max_fps;
    }
}

uint64_t gm_frame_pacing_next_sleep_ns(gm_frame_pacing_state_t *st, uint64_t now_ns) {
    if (!st || st->policy.exempt || st->frame_period_ns == 0u) return 0u;

    const uint64_t period = st->frame_period_ns;
    if (st->next_deadline_ns == 0u) {
        st->next_deadline_ns = now_ns + period;
        st->paced_frames++;
        return 0u;
    }

    if (now_ns < st->next_deadline_ns) {
        const uint64_t sleep_ns = st->next_deadline_ns - now_ns;
        st->next_deadline_ns += period;
        st->paced_frames++;
        st->slept_ns_total += sleep_ns;
        return sleep_ns;
    }

    /* Late arrival: reset deadline on >=1-frame hitch to prevent burst catch-up. */
    const uint64_t lateness = now_ns - st->next_deadline_ns;
    if (lateness >= period) {
        st->next_deadline_ns = now_ns + period;
        st->catchup_resets++;
    } else {
        st->next_deadline_ns += period;
    }
    st->paced_frames++;
    return 0u;
}

uint32_t gm_frame_pacing_submit_priority_hint(const gm_frame_pacing_policy_t *policy) {
    if (!policy || policy->exempt || policy->game_mode == 0u) return 0u;
    return 1u;
}

uint64_t gm_frame_pacing_now_ns(void) {
#ifdef __APPLE__
    static mach_timebase_info_data_t s_tb = {0u, 0u};
    if (s_tb.denom == 0u) {
        (void)mach_timebase_info(&s_tb);
        if (s_tb.denom == 0u) {
            s_tb.numer = 1u;
            s_tb.denom = 1u;
        }
    }
    const uint64_t t = mach_absolute_time();
    if (s_tb.numer == s_tb.denom) return t;
    return (uint64_t)(((__uint128_t)t * (__uint128_t)s_tb.numer) / (__uint128_t)s_tb.denom);
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t gm_frame_pacing_pace_now(gm_frame_pacing_state_t *st) {
    if (!st || st->policy.exempt || st->frame_period_ns == 0u) return 0u;
    const uint64_t now = gm_frame_pacing_now_ns();
    const uint64_t sleep_ns = gm_frame_pacing_next_sleep_ns(st, now);
    if (sleep_ns > 0u) {
        struct timespec req;
        req.tv_sec = (time_t)(sleep_ns / UINT64_C(1000000000));
        req.tv_nsec = (long)(sleep_ns % UINT64_C(1000000000));
        struct timespec rem;
        while (nanosleep(&req, &rem) == -1 && errno == EINTR) {
            req = rem;
        }
    }
    return sleep_ns;
}

void gm_frame_pacing_apply_thread_qos(const gm_frame_pacing_policy_t *policy) {
    if (!policy || policy->exempt || policy->game_mode == 0u) return;
#ifdef __APPLE__
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}
