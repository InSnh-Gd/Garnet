#ifndef GARNET_CL_PROBE_PURE_H
#define GARNET_CL_PROBE_PURE_H

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GARNET_CL_PROBE_MAX_CANDIDATES 32u
#define GARNET_CL_PROBE_PATH_MAX       512u

/* OpenCL 3.0 requires a non-zero CL_DEVICE_MAX_CLOCK_FREQUENCY; use a conservative
 * 1000 MHz fallback when OS/driver telemetry and core-clock timestampPeriod are unavailable. */
#define GARNET_CL_FALLBACK_MAX_CLOCK_MHZ 1000u

static inline void garnet_cl_probe_push_unique(
    char out[][GARNET_CL_PROBE_PATH_MAX],
    size_t max_out,
    size_t *count,
    const char *path) {
    if (!path || path[0] == '\0' || *count >= max_out) return;
    for (size_t i = 0u; i < *count; ++i) {
        if (strcmp(out[i], path) == 0) return;
    }
    const int n = snprintf(out[*count], GARNET_CL_PROBE_PATH_MAX, "%s", path);
    if (n > 0 && (size_t)n < GARNET_CL_PROBE_PATH_MAX) {
        (*count)++;
    }
}

static inline bool garnet_cl_probe_is_json_file(const char *path, size_t len) {
    if (len >= 5u && strcmp(path + len - 5u, ".json") == 0) return true;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    int ch = EOF;
    while ((ch = fgetc(fp)) != EOF && isspace((unsigned char)ch)) {}
    fclose(fp);
    return ch == '{';
}

/* Extracts "library_path" from a Vulkan ICD JSON manifest and resolves relative
 * paths against the manifest's directory. */
static inline bool garnet_cl_parse_icd_json_library_path(
    const char *json_path,
    char *out,
    size_t cap) {
    if (!json_path || !out || cap == 0u) return false;
    FILE *fp = fopen(json_path, "rb");
    if (!fp) return false;

    char buf[4096];
    const size_t nread = fread(buf, 1u, sizeof(buf) - 1u, fp);
    fclose(fp);
    buf[nread] = '\0';

    const char *key = strstr(buf, "\"library_path\"");
    if (!key) return false;
    const char *p = key + strlen("\"library_path\"");
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return false;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return false;
    p++;

    char raw[GARNET_CL_PROBE_PATH_MAX];
    size_t rlen = 0u;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1] != '\0') p++;
        if (rlen + 1u >= sizeof(raw)) return false;
        raw[rlen++] = *p++;
    }
    if (*p != '"' || rlen == 0u) return false;
    raw[rlen] = '\0';

    if (raw[0] == '/') {
        const int n = snprintf(out, cap, "%s", raw);
        return n > 0 && (size_t)n < cap;
    }

    const char *rel = raw;
    if (rel[0] == '.' && rel[1] == '/') rel += 2;
    const char *slash = strrchr(json_path, '/');
    if (slash) {
        const size_t dir_len = (size_t)(slash - json_path);
        const int n = snprintf(out, cap, "%.*s/%s", (int)dir_len, json_path, rel);
        return n > 0 && (size_t)n < cap;
    }
    const int n = snprintf(out, cap, "%s", rel);
    return n > 0 && (size_t)n < cap;
}

static inline void garnet_cl_probe_append_icd_filenames(
    const char *vk_icd_filenames_env,
    char out[][GARNET_CL_PROBE_PATH_MAX],
    size_t max_out,
    size_t *count) {
    if (!vk_icd_filenames_env || vk_icd_filenames_env[0] == '\0') return;
    const char *p = vk_icd_filenames_env;
    while (*p) {
        const char *sep = strchr(p, ':');
        const size_t len = sep ? (size_t)(sep - p) : strlen(p);
        if (len > 0u && len < GARNET_CL_PROBE_PATH_MAX) {
            char entry[GARNET_CL_PROBE_PATH_MAX];
            memcpy(entry, p, len);
            entry[len] = '\0';
            char resolved[GARNET_CL_PROBE_PATH_MAX];
            if (garnet_cl_probe_is_json_file(entry, len) &&
                garnet_cl_parse_icd_json_library_path(entry, resolved, sizeof(resolved))) {
                garnet_cl_probe_push_unique(out, max_out, count, resolved);
            } else {
                garnet_cl_probe_push_unique(out, max_out, count, entry);
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
}

static inline void garnet_cl_probe_append_dir_list(
    const char *dir_list_env,
    const char *leaf_name,
    char out[][GARNET_CL_PROBE_PATH_MAX],
    size_t max_out,
    size_t *count) {
    if (!dir_list_env || dir_list_env[0] == '\0' || !leaf_name || leaf_name[0] == '\0') return;
    const char *p = dir_list_env;
    while (*p) {
        const char *sep = strchr(p, ':');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        while (len > 1u && p[len - 1u] == '/') len--;
        if (len > 0u && len + 1u + strlen(leaf_name) < GARNET_CL_PROBE_PATH_MAX) {
            char joined[GARNET_CL_PROBE_PATH_MAX];
            const int n = snprintf(joined, sizeof(joined), "%.*s/%s", (int)len, p, leaf_name);
            if (n > 0 && (size_t)n < sizeof(joined)) {
                garnet_cl_probe_push_unique(out, max_out, count, joined);
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
}

/* Builds the ordered Vulkan ICD probe list.
 * An explicit GARNET_OPENCL_VK_ICD override is fail-closed (only that path is tried). */
static inline size_t garnet_cl_vk_collect_icd_candidates(
    bool is_apple,
    const char *opencl_icd_env,
    const char *garnet_vk_icd_env,
    const char *vk_icd_filenames_env,
    const char *dyld_lib_path_env,
    char out[][GARNET_CL_PROBE_PATH_MAX],
    size_t max_out) {
    size_t count = 0u;
    if (!out || max_out == 0u) return 0u;

    if (opencl_icd_env && opencl_icd_env[0] != '\0') {
        garnet_cl_probe_push_unique(out, max_out, &count, opencl_icd_env);
        return count;
    }

    garnet_cl_probe_push_unique(out, max_out, &count, garnet_vk_icd_env);
    garnet_cl_probe_append_icd_filenames(vk_icd_filenames_env, out, max_out, &count);

    if (is_apple) {
        garnet_cl_probe_append_dir_list(dyld_lib_path_env, "libvulkan_radeon.dylib", out, max_out, &count);
        garnet_cl_probe_push_unique(
            out, max_out, &count,
            "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib");
        garnet_cl_probe_push_unique(
            out, max_out, &count,
            "/Library/Application Support/Garnet/libvulkan_radeon.dylib");
        garnet_cl_probe_push_unique(out, max_out, &count, "libvulkan_radeon.dylib");
        garnet_cl_probe_push_unique(out, max_out, &count, "/usr/local/lib/libvulkan_radeon.dylib");
    } else {
        garnet_cl_probe_push_unique(out, max_out, &count, "libvulkan_radeon.so");
        garnet_cl_probe_push_unique(out, max_out, &count, "libvulkan.so.1");
    }
    return count;
}

/* Builds the ordered clspv discovery list.
 * Explicit GARNET_OPENCL_CLSPV or GARNET_CLSPV overrides are fail-closed. */
static inline size_t garnet_cl_collect_clspv_candidates(
    const char *opencl_clspv_env,
    const char *garnet_clspv_env,
    const char *path_env,
    char out[][GARNET_CL_PROBE_PATH_MAX],
    size_t max_out) {
    size_t count = 0u;
    if (!out || max_out == 0u) return 0u;

    if (opencl_clspv_env && opencl_clspv_env[0] != '\0') {
        garnet_cl_probe_push_unique(out, max_out, &count, opencl_clspv_env);
        return count;
    }
    if (garnet_clspv_env && garnet_clspv_env[0] != '\0') {
        garnet_cl_probe_push_unique(out, max_out, &count, garnet_clspv_env);
        return count;
    }

    garnet_cl_probe_push_unique(
        out, max_out, &count,
        "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/clspv");
    garnet_cl_probe_push_unique(
        out, max_out, &count,
        "/Library/Application Support/Garnet/bin/clspv");
    garnet_cl_probe_push_unique(
        out, max_out, &count,
        "/Library/Application Support/Garnet/clspv");
    garnet_cl_probe_push_unique(out, max_out, &count, "/opt/garnet/bin/clspv");

    garnet_cl_probe_append_dir_list(path_env, "clspv", out, max_out, &count);
    garnet_cl_probe_push_unique(out, max_out, &count, "/usr/local/bin/clspv");
    return count;
}

/* Parses highest MHz advertised in AMDGPU sysfs pp_dpm_sclk output (e.g. "2: 3130Mhz *"). */
static inline uint32_t garnet_cl_parse_dpm_sclk_mhz(const char *text) {
    if (!text) return 0u;
    uint32_t max_mhz = 0u;
    const char *p = text;
    while (*p) {
        const char *colon = strchr(p, ':');
        const char *nl = strchr(p, '\n');
        if (colon && (!nl || colon < nl)) {
            const char *q = colon + 1;
            while (*q && isspace((unsigned char)*q)) q++;
            if (isdigit((unsigned char)*q)) {
                char *end = NULL;
                const unsigned long val = strtoul(q, &end, 10);
                if (end != q && val > 0ul && val <= 100000ul &&
                    (end[0] == 'M' || end[0] == 'm')) {
                    if ((uint32_t)val > max_mhz) max_mhz = (uint32_t)val;
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return max_mhz;
}

/* Derives CL_DEVICE_MAX_CLOCK_FREQUENCY dynamically from (1) explicit env override,
 * (2) OS/driver telemetry (e.g. sysfs pp_dpm_sclk), (3) sub-2ns core-clock timestampPeriod,
 * or (4) documented conservative non-zero fallback when none is exposed. */
static inline uint32_t garnet_cl_derive_max_clock_mhz(
    const char *env_override,
    uint32_t platform_mhz,
    float timestamp_period_ns) {
    if (env_override && env_override[0] != '\0') {
        char *end = NULL;
        const unsigned long v = strtoul(env_override, &end, 10);
        if (end != env_override && *end == '\0' && v >= 1ul && v <= 100000ul) {
            return (uint32_t)v;
        }
    }
    if (platform_mhz > 0u && platform_mhz <= 100000u) {
        return platform_mhz;
    }
    /* Sub-2ns timestampPeriod (>500 MHz) reflects a GPU core clock rather than a
     * fixed 25/100 MHz crystal refclk (10..40 ns). */
    if (isfinite(timestamp_period_ns) && timestamp_period_ns > 0.01f && timestamp_period_ns < 2.0f) {
        const double mhz = 1000.0 / (double)timestamp_period_ns;
        if (mhz >= 500.0 && mhz <= 100000.0) {
            return (uint32_t)(mhz + 0.5);
        }
    }
    return GARNET_CL_FALLBACK_MAX_CLOCK_MHZ;
}

#endif /* GARNET_CL_PROBE_PURE_H */
