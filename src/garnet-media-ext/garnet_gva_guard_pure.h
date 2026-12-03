#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "../garnet-vt/garnet_vt_gate.h"

/* Fail-closed ABI and OS version guard for the thin AppleGVA -> Vulkan Video bridge
 * (GarnetVADriver.bundle). Prevents silent crashes or ABI drift when macOS changes
 * private AppleGVA tables, and keeps GarnetAccelerator IORegistry advertisement
 * strictly gated behind verified VCN5 + ABI readiness. */

#define GARNET_GVA_ABI_MIN_KERNEL_MINOR 15u

/* Verified macOS major version window (macOS 26.x x86_64 initial target).
 * Newer majors fail closed until re-probed with probe-applegva.sh. */
#define GARNET_GVA_OS_MAJOR_SUPPORTED 26u
#define GARNET_GVA_OS_MINOR_MAX       99u

enum garnet_gva_symbol_bit {
    GARNET_GVA_SYM_CREATE_ACCEL  = 1u << 0,
    GARNET_GVA_SYM_DESTROY_ACCEL = 1u << 1,
    GARNET_GVA_SYM_DECODE_FRAME  = 1u << 2,
    GARNET_GVA_SYM_QUERY_CAPS    = 1u << 3,
    GARNET_GVA_SYM_SURFACE_BIND  = 1u << 4,
};

#define GARNET_GVA_SYM_REQUIRED_DECODE \
    (GARNET_GVA_SYM_CREATE_ACCEL | GARNET_GVA_SYM_DESTROY_ACCEL | \
     GARNET_GVA_SYM_DECODE_FRAME | GARNET_GVA_SYM_QUERY_CAPS | \
     GARNET_GVA_SYM_SURFACE_BIND)

/* Codec advertisement bitmask for GarnetAccelerator IORegistry properties.
 * AV1 is intentionally omitted: x86_64 macOS ships no AppleGVA AV1 plugin,
 * so AV1 routes exclusively through MediaExtension + in-process libgarnetvt. */
enum garnet_gva_codec_mask {
    GARNET_GVA_CODEC_NONE = 0u,
    GARNET_GVA_CODEC_H264 = 1u << 0,
    GARNET_GVA_CODEC_HEVC = 1u << 1,
    GARNET_GVA_CODEC_VP9  = 1u << 2,
};

#define GARNET_GVA_CODEC_ALLOWED_MASK \
    (GARNET_GVA_CODEC_H264 | GARNET_GVA_CODEC_HEVC)

struct garnet_gva_os_version {
    uint32_t major;
    uint32_t minor;
    uint32_t patch;
    bool valid;
};

struct garnet_gva_probe_state {
    struct garnet_gva_os_version os;
    uint32_t abiMajor;
    uint32_t abiMinor;
    uint32_t infoFlags;
    uint32_t budgetFlags;
    uint32_t resolvedSymbols;
    uint32_t expectedStructBytes;
    uint32_t observedStructBytes;
    bool bundleVerified;
    bool gvaOptIn;
    bool vtDisabled;
};

struct garnet_gva_registry_plan {
    bool publishRendererId;
    bool publishCodecTable;
    bool publishXDecode;
    uint32_t codecMask;
};

static inline bool garnet_gva_parse_u32(const char **cursor, uint32_t *out) {
    if (!cursor || !*cursor || !out) return false;
    const char *p = *cursor;
    if (*p < '0' || *p > '9') return false;
    uint64_t val = 0;
    while (*p >= '0' && *p <= '9') {
        val = val * 10u + (uint64_t)(*p - '0');
        if (val > 0xFFFFu) return false;
        ++p;
    }
    *cursor = p;
    *out = (uint32_t)val;
    return true;
}

static inline struct garnet_gva_os_version garnet_gva_parse_os_version(const char *str) {
    struct garnet_gva_os_version v = {0};
    if (!str || !str[0]) return v;
    const char *p = str;
    if (!garnet_gva_parse_u32(&p, &v.major)) return v;
    if (*p == '.') {
        ++p;
        if (!garnet_gva_parse_u32(&p, &v.minor)) return v;
        if (*p == '.') {
            ++p;
            if (!garnet_gva_parse_u32(&p, &v.patch)) return v;
        }
    }
    if (*p != '\0') return v;
    v.valid = true;
    return v;
}

/* Fail closed on invalid, older, or unverified newer macOS majors (downgrade/upgrade guard). */
static inline bool garnet_gva_os_version_ok(struct garnet_gva_os_version os,
                                            uint32_t verifiedMinorMax) {
    if (!os.valid) return false;
    if (os.major != GARNET_GVA_OS_MAJOR_SUPPORTED) return false;
    const uint32_t cap = verifiedMinorMax <= GARNET_GVA_OS_MINOR_MAX ? verifiedMinorMax : GARNET_GVA_OS_MINOR_MAX;
    return os.minor <= cap;
}

/* Fail-closed readiness check executed before GarnetVADriver.bundle enters decode or
 * before advertising hardware GVA capabilities to AppleGVA/VideoToolbox. */
static inline bool garnet_gva_abi_ready(const struct garnet_gva_probe_state *st,
                                        uint32_t verifiedMinorMax) {
    if (!st || st->vtDisabled || !st->gvaOptIn || !st->bundleVerified) return false;
    if (!garnet_gva_os_version_ok(st->os, verifiedMinorMax)) return false;
    if (st->abiMajor <= 1u && st->abiMinor < GARNET_GVA_ABI_MIN_KERNEL_MINOR) return false;
    if ((st->infoFlags & GM_GRNT_INFO_FLAG_VIDEO) == 0u) return false;
    if ((st->infoFlags & (GM_GRNT_INFO_FLAG_HUNG | GARNET_VT_INFO_FLAG_KILL_SWITCH | GARNET_VT_INFO_FLAG_VT_DENIED)) != 0u) return false;
    if ((st->budgetFlags & GARNET_VT_BUDGET_APP) == 0u) return false;
    if ((st->resolvedSymbols & GARNET_GVA_SYM_REQUIRED_DECODE) != GARNET_GVA_SYM_REQUIRED_DECODE) return false;
    if (st->expectedStructBytes == 0u || st->observedStructBytes != st->expectedStructBytes) return false;
    return true;
}

/* Decide what Garnet.kext pre_register() may publish on GarnetAccelerator.
 * Never advertise IOGVA* keys unless VCN5 is active, the user opted in via garnet-gva=1,
 * and the companion GarnetVADriver.bundle passed ABI verification.
 * IOGVAXDecode (VP9 via AppleGVAVPXDecoder) remains OFF by default so VP9 stays clean-room
 * on MediaExtension + in-process WebKit.GPU unless explicitly requested. */
static inline struct garnet_gva_registry_plan garnet_gva_registry_policy(
    bool vcnReady, bool gvaBootArgOn, bool bundleAbiVerified,
    uint32_t requestedCodecs, bool allowXDecodeVp9) {
    struct garnet_gva_registry_plan plan = {0};
    if (!vcnReady || !gvaBootArgOn || !bundleAbiVerified) return plan;
    const uint32_t baseCodecs = requestedCodecs & GARNET_GVA_CODEC_ALLOWED_MASK;
    if (baseCodecs == GARNET_GVA_CODEC_NONE) return plan;
    plan.publishRendererId = true;
    plan.publishCodecTable = true;
    plan.codecMask = baseCodecs;
    if (allowXDecodeVp9 && (requestedCodecs & GARNET_GVA_CODEC_VP9) != 0u) {
        plan.publishXDecode = true;
        plan.codecMask |= GARNET_GVA_CODEC_VP9;
    }
    return plan;
}
