#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef GM_NO_VULKAN
#define GM_NO_VULKAN 1
#define GARNET_VT_GATE_DEFINED_GM_NO_VULKAN 1
#endif
#include "../garnet-metal/core/gm_gate_policy.h"
#ifdef GARNET_VT_GATE_DEFINED_GM_NO_VULKAN
#undef GM_NO_VULKAN
#undef GARNET_VT_GATE_DEFINED_GM_NO_VULKAN
#endif
#include "../garnet/src/GarnetNativeABI.h"

_Static_assert(GM_GRNT_MAGIC == GARNETN_UC_TYPE, "GM_GRNT_MAGIC must match GARNETN_UC_TYPE");
_Static_assert(GM_GRNT_SEL_HELLO == RDNA4N_SEL_HELLO, "GM_GRNT_SEL_HELLO must match RDNA4N_SEL_HELLO");
_Static_assert(GM_GRNT_SEL_QUERYINFO == RDNA4N_SEL_QUERYINFO, "GM_GRNT_SEL_QUERYINFO must match RDNA4N_SEL_QUERYINFO");
_Static_assert(GM_GRNT_HELLO_MINOR_CAP == (uint64_t)RDNA4N_HELLO_F_MINOR, "GM_GRNT_HELLO_MINOR_CAP mismatch");
_Static_assert(sizeof(struct rdna4n_info) >= GM_GRNT_QUERYINFO_BYTES, "rdna4n_info must cover GM_GRNT_QUERYINFO_BYTES");
_Static_assert(sizeof(struct rdna4n_info) == 224u, "ABI v2.0 rdna4n_info must be 224 bytes");
_Static_assert(GM_GRNT_INFO_FLAG_HUNG == RDNA4N_INFO_HUNG, "GM_GRNT_INFO_FLAG_HUNG mismatch");
_Static_assert(GM_GRNT_INFO_FLAG_VIDEO == RDNA4N_CAP_VCN_UNIFIED, "GM_GRNT_INFO_FLAG_VIDEO mismatch");
_Static_assert(GM_GRNT_INFO_FLAG_READY == RDNA4N_INFO_READY, "GM_GRNT_INFO_FLAG_READY mismatch");
_Static_assert(GM_GRNT_BUDGET_VALID == RDNA4N_BUDGET_VALID, "GM_GRNT_BUDGET_VALID mismatch");
_Static_assert(GM_GRNT_BUDGET_APP == RDNA4N_BUDGET_APP, "GM_GRNT_BUDGET_APP mismatch");
_Static_assert(GM_GRNT_INFO_OFF_BUDGET_FLAGS ==
                   offsetof(struct rdna4n_info, reserved) + RDNA4N_INFO_R_BUDGET_FLAGS * sizeof(uint32_t),
               "GM_GRNT_INFO_OFF_BUDGET_FLAGS mismatch");
_Static_assert(GM_GRNT_INFO_OFF_BUDGET_CAP_LO ==
                   offsetof(struct rdna4n_info, reserved) + RDNA4N_INFO_R_BUDGET_CAP_LO * sizeof(uint32_t),
               "GM_GRNT_INFO_OFF_BUDGET_CAP_LO mismatch");
_Static_assert(GM_GRNT_INFO_OFF_BUDGET_CAP_HI ==
                   offsetof(struct rdna4n_info, reserved) + RDNA4N_INFO_R_BUDGET_CAP_HI * sizeof(uint32_t),
               "GM_GRNT_INFO_OFF_BUDGET_CAP_HI mismatch");

#define GARNET_VT_APP_MIN_EUID        501u
#define GARNET_VT_SVC_ACCEL           "GarnetAccelerator"
#define GARNET_VT_MESA_SETTER         "radv_darwin_set_service_class"
#define GARNET_VT_DENYLIST_PRIMARY    GM_PATH_DENY_DIR_PRIMARY "/" GM_PATH_DENY_FILENAME
#define GARNET_VT_DENYLIST_LEGACY     GM_PATH_DENY_DIR_LEGACY "/" GM_PATH_DENY_FILENAME
#define GARNET_VT_KR_EXCLUSIVE        0xe00002c5u /* kIOReturnExclusiveAccess */
#define GARNET_VT_PROBE_RETRIES       50

#define GARNET_VT_INFO_FLAG_KILL_SWITCH RDNA4N_INFO_KILL_SWITCH
#define GARNET_VT_INFO_FLAG_VT_ENABLED  RDNA4N_INFO_VT_ENABLED
#define GARNET_VT_INFO_FLAG_VT_DENIED   RDNA4N_INFO_VT_DENIED
#define GARNET_VT_BUDGET_APP            RDNA4N_BUDGET_APP

/* Normalize (abiMajor, abiMinor) for legacy >= 15 minor-version gates while
 * keeping ABI 1.14 failing closed and ABI 2.0+ unconditionally satisfying 1.15+. */
static inline uint32_t garnet_vt_effective_abi_minor(uint32_t abiMajor, uint32_t abiMinor) {
    if (abiMajor >= 2u) {
        return abiMinor <= (UINT32_MAX - 200u) ? (200u + abiMinor) : UINT32_MAX;
    }
    return abiMinor;
}

static inline gm_proc_class_t garnet_vt_classify_process(const char *execBasename, uint32_t euid) {
    if (execBasename && strcmp(execBasename, "WindowServer") == 0)
        return GM_PROC_WS;
    if (euid < GARNET_VT_APP_MIN_EUID)
        return GM_PROC_ROOT;
    return GM_PROC_OTHER;
}

static inline const char *garnet_vt_mesa_service_for_class(gm_proc_class_t cls) {
    return cls == GM_PROC_OTHER ? GARNET_VT_SVC_ACCEL : NULL;
}

static inline bool garnet_vt_probe_retry(uint32_t openRc, int tries) {
    return openRc == GARNET_VT_KR_EXCLUSIVE && tries < GARNET_VT_PROBE_RETRIES;
}

static inline gm_kill_state_t garnet_vt_kill_state(int statRc, int err) {
    if (statRc == 0) return GM_KILL_PRESENT;
    return (err == ENOENT || err == ENOTDIR) ? GM_KILL_ABSENT : GM_KILL_UNREADABLE;
}

static inline gm_kill_state_t garnet_vt_kill_state_pair(int primaryRc, int primaryErr,
                                                        int legacyRc, int legacyErr,
                                                        bool *usedLegacyOut) {
    if (usedLegacyOut) *usedLegacyOut = false;
    const gm_kill_state_t ps = garnet_vt_kill_state(primaryRc, primaryErr);
    if (ps != GM_KILL_ABSENT) return ps;
    const gm_kill_state_t ls = garnet_vt_kill_state(legacyRc, legacyErr);
    if (ls == GM_KILL_PRESENT && usedLegacyOut) *usedLegacyOut = true;
    return ls;
}

static inline bool garnet_vt_denylist_builtin_match(const char *bundleId, const char *procName) {
    if (gm_gate_vt_proc_denied(procName)) return true;
    static const char *const kBuiltinProcs[] = {
        "MTLCompilerService",
        "XPCCompilerService",
        "softwareupdated",
        "mdworker_shared",
        "mds_stores",
    };
    if (procName && procName[0]) {
        for (size_t i = 0u; i < sizeof(kBuiltinProcs) / sizeof(kBuiltinProcs[0]); ++i) {
            if (strcmp(procName, kBuiltinProcs[i]) == 0) return true;
        }
    }
    if (bundleId && bundleId[0] && strcmp(bundleId, "com.apple.MTLCompilerService") == 0)
        return true;
    return false;
}

static inline gm_deny_kind_t garnet_vt_denylist_line_matches(const char *line,
                                                             const char *bundleId,
                                                             const char *procName) {
    if (!line) return GM_DENY_NONE;
    const char *p = line;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0' || *p == '\n' || *p == '\r' || *p == '#') return GM_DENY_NONE;
    size_t len = strlen(p);
    while (len > 0u && (p[len - 1u] == '\n' || p[len - 1u] == '\r' ||
                        p[len - 1u] == ' ' || p[len - 1u] == '\t')) {
        --len;
    }
    if (len == 0u) return GM_DENY_NONE;
    if (len > 7u && strncmp(p, "bundle:", 7u) == 0) {
        const char *val = p + 7u;
        size_t vlen = len - 7u;
        while (vlen > 0u && (*val == ' ' || *val == '\t')) { ++val; --vlen; }
        if (vlen > 0u && bundleId && bundleId[0] &&
            strlen(bundleId) == vlen && strncmp(bundleId, val, vlen) == 0) {
            return GM_DENY_BUNDLE;
        }
    } else if (len > 5u && strncmp(p, "proc:", 5u) == 0) {
        const char *val = p + 5u;
        size_t vlen = len - 5u;
        while (vlen > 0u && (*val == ' ' || *val == '\t')) { ++val; --vlen; }
        if (vlen > 0u && procName && procName[0] &&
            strlen(procName) == vlen && strncmp(procName, val, vlen) == 0) {
            return GM_DENY_PROC;
        }
    } else if (memchr(p, '.', len) != NULL) {
        if (bundleId && bundleId[0] &&
            strlen(bundleId) == len && strncmp(bundleId, p, len) == 0) {
            return GM_DENY_BUNDLE;
        }
    } else {
        if (procName && procName[0] &&
            strlen(procName) == len && strncmp(procName, p, len) == 0) {
            return GM_DENY_PROC;
        }
    }
    return GM_DENY_NONE;
}

static inline gm_deny_kind_t garnet_vt_denylist_check_stream(FILE *fp,
                                                             const char *bundleId,
                                                             const char *procName) {
    if (!fp) return GM_DENY_NONE;
    char buf[512];
    while (fgets(buf, (int)sizeof(buf), fp) != NULL) {
        const size_t blen = strlen(buf);
        if (blen > 0u && buf[blen - 1u] != '\n') {
            int ch;
            while ((ch = fgetc(fp)) != EOF && ch != '\n') {}
        }
        const gm_deny_kind_t hit = garnet_vt_denylist_line_matches(buf, bundleId, procName);
        if (hit != GM_DENY_NONE) return hit;
    }
    return GM_DENY_NONE;
}

typedef int (*garnet_vt_sandbox_check_fn)(void *ctx, const char *op, const char *path);

static inline bool garnet_vt_sandbox_allows_path(garnet_vt_sandbox_check_fn checkFn,
                                                 void *checkCtx,
                                                 const char *op,
                                                 const char *path) {
    if (!checkFn || !op || !op[0] || !path || !path[0]) return true;
    return checkFn(checkCtx, op, path) == 0;
}

static inline gm_deny_kind_t garnet_vt_denylist_eval(gm_proc_class_t cls,
                                                     const char *path,
                                                     const char *bundleId,
                                                     const char *procName,
                                                     int *openErrOut) {
    if (openErrOut) *openErrOut = 0;
    if (cls != GM_PROC_OTHER) return GM_DENY_NONE;
    if (garnet_vt_denylist_builtin_match(bundleId, procName)) return GM_DENY_BUILTIN;
    if (!path || !path[0]) return GM_DENY_NONE;
    FILE *fp = fopen(path, "r");
    if (!fp) {
        if (openErrOut) *openErrOut = errno;
        return GM_DENY_NONE;
    }
    const gm_deny_kind_t hit = garnet_vt_denylist_check_stream(fp, bundleId, procName);
    fclose(fp);
    return hit;
}

static inline gm_deny_kind_t garnet_vt_denylist_eval_checked(gm_proc_class_t cls,
                                                             const char *path,
                                                             const char *bundleId,
                                                             const char *procName,
                                                             garnet_vt_sandbox_check_fn checkFn,
                                                             void *checkCtx,
                                                             int *openErrOut) {
    if (openErrOut) *openErrOut = 0;
    if (cls != GM_PROC_OTHER) return GM_DENY_NONE;
    if (garnet_vt_denylist_builtin_match(bundleId, procName)) return GM_DENY_BUILTIN;
    if (!path || !path[0]) return GM_DENY_NONE;
    if (!garnet_vt_sandbox_allows_path(checkFn, checkCtx, "file-read-data", path)) {
        if (openErrOut) *openErrOut = EPERM;
        return GM_DENY_NONE;
    }
    return garnet_vt_denylist_eval(cls, path, bundleId, procName, openErrOut);
}

static inline int garnet_vt_probe_path_checked(const char *path,
                                               garnet_vt_sandbox_check_fn checkFn,
                                               void *checkCtx,
                                               int (*statFn)(const char *, void *),
                                               void *statCtx,
                                               int *errOut) {
    if (errOut) *errOut = 0;
    if (!path || !path[0] || !statFn) {
        if (errOut) *errOut = EINVAL;
        return -1;
    }
    if (!garnet_vt_sandbox_allows_path(checkFn, checkCtx, "file-read-metadata", path)) {
        if (errOut) *errOut = EPERM;
        return -1;
    }
    const int rc = statFn(path, statCtx);
    if (errOut) *errOut = (rc == 0) ? 0 : errno;
    return rc;
}

static inline bool garnet_vt_video_sharing(gm_proc_class_t cls,
                                           const char *optIn,
                                           const char *disabled,
                                           uint32_t abiMinor,
                                           uint32_t infoFlags) {
    return cls == GM_PROC_OTHER &&
           !gm_gate_vt_env_disabled(optIn, disabled) &&
           abiMinor >= 15u &&
           (infoFlags & GM_GRNT_INFO_FLAG_VIDEO) != 0u &&
           (infoFlags & GARNET_VT_INFO_FLAG_KILL_SWITCH) == 0u &&
           (infoFlags & GARNET_VT_INFO_FLAG_VT_DENIED) == 0u &&
           ((optIn && strcmp(optIn, "1") == 0) ||
            (infoFlags & GARNET_VT_INFO_FLAG_VT_ENABLED) != 0u);
}

/* Sandbox-safe VT gate: readable kill-file and denylist checks remain enforced, while EPERM/EACCES
 * from Seatbelt defers cleanly to the kernel Hello+QueryInfo flags (GM_GRNT_INFO_FLAG_* / GARNET_VT_INFO_FLAG_*). */
static inline bool garnet_vt_gate_allows(gm_proc_class_t cls,
                                         const char *optIn,
                                         const char *disabled,
                                         gm_kill_state_t killState,
                                         int killErr,
                                         gm_deny_kind_t denyHit,
                                         int denyErr,
                                         bool haveProbe,
                                         uint32_t abiMinor,
                                         uint32_t infoFlags) {
    if (cls != GM_PROC_OTHER) return false;
    if (gm_gate_vt_env_disabled(optIn, disabled)) return false;
    if (killState == GM_KILL_PRESENT) return false;
    if (killState == GM_KILL_UNREADABLE && killErr != EPERM && killErr != EACCES) return false;
    if (denyHit != GM_DENY_NONE) return false;
    if (denyErr != 0 && denyErr != ENOENT && denyErr != ENOTDIR && denyErr != EPERM && denyErr != EACCES)
        return false;
    if (!haveProbe) return false;
    return garnet_vt_video_sharing(cls, optIn, disabled, abiMinor, infoFlags);
}

/* Pure helpers for VT encoder supported pixel formats, color code points, and benign NLE property keys. */
enum {
    GARNET_VT_CODEC_FOURCC_H264 = 0x61766331u, /* 'avc1' */
    GARNET_VT_CODEC_FOURCC_HEVC = 0x68766331u, /* 'hvc1' */
    GARNET_VT_CODEC_FOURCC_AV1  = 0x61763031u, /* 'av01' */

    GARNET_VT_PIXFMT_420V = 0x34323076u, /* '420v' */
    GARNET_VT_PIXFMT_420F = 0x34323066u, /* '420f' */
    GARNET_VT_PIXFMT_X420 = 0x78343230u, /* 'x420' */
    GARNET_VT_PIXFMT_XF20 = 0x78663230u, /* 'xf20' */
    GARNET_VT_PIXFMT_BGRA = 0x42475241u, /* 'BGRA' */
    GARNET_VT_PIXFMT_RGBA = 0x52474241u, /* 'RGBA' */
    GARNET_VT_PIXFMT_L10R = 0x6c313072u, /* 'l10r' */
};

static inline uint32_t garnet_vt_encoder_pixel_formats_for_depth(uint32_t codecFourCC,
                                                                 bool encodeRgb,
                                                                 uint32_t requiredDepth,
                                                                 uint32_t *outFourCCs,
                                                                 uint32_t maxCount) {
    uint32_t count = 0u;
    const bool tenBitCodec =
        codecFourCC == GARNET_VT_CODEC_FOURCC_HEVC || codecFourCC == GARNET_VT_CODEC_FOURCC_AV1;
    const bool allow8 = (requiredDepth == 0u || requiredDepth == 8u);
    const bool allow10 = tenBitCodec && (requiredDepth == 0u || requiredDepth == 10u);
    if (allow8) {
        const uint32_t base[2] = { GARNET_VT_PIXFMT_420V, GARNET_VT_PIXFMT_420F };
        for (uint32_t i = 0u; i < 2u; ++i) {
            if (outFourCCs && count < maxCount) outFourCCs[count] = base[i];
            ++count;
        }
    }
    if (allow10) {
        const uint32_t tenBit[2] = { GARNET_VT_PIXFMT_X420, GARNET_VT_PIXFMT_XF20 };
        for (uint32_t i = 0u; i < 2u; ++i) {
            if (outFourCCs && count < maxCount) outFourCCs[count] = tenBit[i];
            ++count;
        }
    }
    if (encodeRgb) {
        if (allow8) {
            /* Do not advertise synthetic 'RGBA' or mixed 8/10-bit 'l10r' in VT pixel-buffer
             * attributes; otherwise VideoToolbox falls back to 8-bit '420v' for AV1 P010 when
             * ProfileLevel is unset. Advertise 'l10r' only when the profile explicitly locks 10-bit. */
            if (outFourCCs && count < maxCount) outFourCCs[count] = GARNET_VT_PIXFMT_BGRA;
            ++count;
        }
        if (tenBitCodec && requiredDepth == 10u) {
            if (outFourCCs && count < maxCount) outFourCCs[count] = GARNET_VT_PIXFMT_L10R;
            ++count;
        }
    }
    return count;
}

static inline uint32_t garnet_vt_encoder_pixel_formats(uint32_t codecFourCC,
                                                       bool encodeRgb,
                                                       uint32_t *outFourCCs,
                                                       uint32_t maxCount) {
    return garnet_vt_encoder_pixel_formats_for_depth(codecFourCC, encodeRgb, 0u, outFourCCs, maxCount);
}

static inline uint32_t garnet_vt_h264_level_idc_for_extent(uint32_t width, uint32_t height) {
    const uint64_t mbs = (uint64_t)((width + 15u) / 16u) * (uint64_t)((height + 15u) / 16u);
    if (mbs > 36864ull) return 60u;
    if (mbs > 8192ull) return 51u;
    return 41u;
}

static inline uint32_t garnet_vt_h265_level_idc_for_extent(uint32_t width, uint32_t height) {
    const uint64_t pixels = (uint64_t)width * (uint64_t)height;
    if (pixels > 8912896ull) return 180u;
    if (pixels > 2228224ull) return 153u;
    return 120u;
}

static inline bool garnet_vt_color_code_policy(int32_t codePoint,
                                               bool *outSpecified,
                                               uint8_t *outCode) {
    if (codePoint <= 0 || codePoint > 255) return false;
    if (codePoint == 2) {
        /* Explicit Unspecified (code == 2): omit VUI color description instead of failing setup. */
        if (outSpecified) *outSpecified = false;
        if (outCode) *outCode = 2u;
        return true;
    }
    if (outSpecified) *outSpecified = true;
    if (outCode) *outCode = (uint8_t)codePoint;
    return true;
}

enum {
    GARNET_VT_PROP_OK            = 0,
    GARNET_VT_PROP_NOT_SUPPORTED = -12900, /* kVTPropertyNotSupportedErr */
    GARNET_VT_PROP_PARAMETER_ERR = -12902, /* kVTParameterErr */
};

static inline bool garnet_vt_is_benign_encoder_property_key(const char *key) {
    if (!key) return false;
    return strcmp(key, "CleanAperture") == 0 ||
           strcmp(key, "PixelAspectRatio") == 0 ||
           strcmp(key, "FieldCount") == 0 ||
           strcmp(key, "SourceFrameCount") == 0 ||
           strcmp(key, "ExpectedDuration") == 0 ||
           strcmp(key, "AllowOpenGOP") == 0 ||
           strcmp(key, "MoreFramesBeforeStart") == 0 ||
           strcmp(key, "MoreFramesAfterEnd") == 0 ||
           strcmp(key, "BaseLayerFrameRate") == 0;
}

static inline bool garnet_vt_is_preserve_alpha_property_key(const char *key) {
    if (!key) return false;
    return strcmp(key, "kVTCodecPropertyKey_PreserveAlphaChannel") == 0 ||
           strcmp(key, "PreserveAlphaChannel") == 0;
}

static inline bool garnet_vt_encoder_prop_mutable_post_init(const char *key) {
    if (!key) return false;
    return garnet_vt_is_benign_encoder_property_key(key) ||
           garnet_vt_is_preserve_alpha_property_key(key);
}

static inline int32_t garnet_vt_preserve_alpha_policy(uint32_t codecFourCC,
                                                      bool isBoolean,
                                                      bool preserveAlpha) {
    if (codecFourCC != GARNET_VT_CODEC_FOURCC_H264 &&
        codecFourCC != GARNET_VT_CODEC_FOURCC_HEVC &&
        codecFourCC != GARNET_VT_CODEC_FOURCC_AV1) {
        return GARNET_VT_PROP_NOT_SUPPORTED;
    }
    if (!isBoolean) return GARNET_VT_PROP_PARAMETER_ERR;
    /* VCN 5.0 H.264/HEVC/AV1 encoders do not encode alpha channels; fail closed on true. */
    return preserveAlpha ? GARNET_VT_PROP_NOT_SUPPORTED : GARNET_VT_PROP_OK;
}

static inline bool garnet_vt_preserve_alpha_default(bool hasStoredValue, bool storedValue) {
    return hasStoredValue ? storedValue : false;
}

static inline int32_t garnet_vt_field_count_policy(bool isExactInt, int64_t fieldCount) {
    if (!isExactInt || fieldCount <= 0) return GARNET_VT_PROP_PARAMETER_ERR;
    /* VCN 5.0 Vulkan Video encode is progressive-only; fail closed on interlaced FieldCount > 1. */
    return (fieldCount == 1) ? GARNET_VT_PROP_OK : GARNET_VT_PROP_NOT_SUPPORTED;
}

struct garnet_vt_sample_attachments {
    bool setNotSync;
    bool dependsOnOthers;
    bool setIsDependedOnByOthers;
    bool isDependedOnByOthers;
    bool earlierDisplayTimesAllowed;
};

/* Mirror Apple VideoToolbox's per-sample attachment dictionary on every emitted frame,
 * including IDR keyframes, so callers querying CMSampleBufferGetSampleAttachmentsArray(..., false)
 * always observe a 1-entry array instead of NULL on keyframes. */
static inline struct garnet_vt_sample_attachments
garnet_vt_encoded_sample_attachments(bool sync, bool isReference, bool earlierDisplayAllowed) {
    if (sync) {
        return (struct garnet_vt_sample_attachments){
            .setNotSync = false,
            .dependsOnOthers = false,
            .setIsDependedOnByOthers = false,
            .isDependedOnByOthers = false,
            .earlierDisplayTimesAllowed = false,
        };
    }
    return (struct garnet_vt_sample_attachments){
        .setNotSync = true,
        .dependsOnOthers = true,
        .setIsDependedOnByOthers = !isReference,
        .isDependedOnByOthers = false,
        .earlierDisplayTimesAllowed = isReference && earlierDisplayAllowed,
    };
}
