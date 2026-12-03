#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../garnet-vt/garnet_vt_gate.h"

#define GARNET_ME_FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8)  |  (uint32_t)(uint8_t)(d))

#define GARNET_ME_CODEC_AV1 GARNET_ME_FOURCC('a', 'v', '0', '1')
#define GARNET_ME_CODEC_VP9 GARNET_ME_FOURCC('v', 'p', '0', '9')

#define GARNET_ME_PIXEL_NV12_VIDEO GARNET_ME_FOURCC('4', '2', '0', 'v')
#define GARNET_ME_PIXEL_NV12_FULL  GARNET_ME_FOURCC('4', '2', '0', 'f')
#define GARNET_ME_PIXEL_P010_VIDEO GARNET_ME_FOURCC('x', '4', '2', '0')
#define GARNET_ME_PIXEL_P010_FULL  GARNET_ME_FOURCC('x', 'f', '2', '0')

/* VCN 5.0 linear surface alignment (matches RADV VID_DEFAULT_ALIGNMENT) and decode bounds. */
#define GARNET_ME_ROW_ALIGNMENT    256u
#define GARNET_ME_MAX_WIDTH        8192u
#define GARNET_ME_MAX_HEIGHT       4352u
#define GARNET_ME_MAX_SAMPLE_BYTES (32u << 20)
#define GARNET_ME_ABI_MINOR_MIN    15u
#define GARNET_ME_INFLIGHT_SLOTS   3u
#define GARNET_ME_DEFAULT_FRAME_NS 16666667ull

/* Numeric values match Apple MediaExtension MEError.h (MediaExtensionErrorDomain). */
enum garnet_me_error {
    GARNET_ME_OK                  = 0,
    GARNET_ME_ERR_UNSUPPORTED     = -19320,
    GARNET_ME_ERR_ALLOCATION      = -19321,
    GARNET_ME_ERR_INVALID_PARAM   = -19322,
    GARNET_ME_ERR_PARSING         = -19323,
    GARNET_ME_ERR_INTERNAL        = -19324,
    GARNET_ME_ERR_REF_MISSING     = -19331,
};

/* Numeric subset of Vulkan VkResult values mapped at the MediaExtension boundary. */
enum garnet_me_vk_status {
    GARNET_ME_VK_SUCCESS              = 0,
    GARNET_ME_VK_INCOMPLETE           = 5,
    GARNET_ME_VK_ERR_HOST_OOM         = -1,
    GARNET_ME_VK_ERR_DEVICE_OOM       = -2,
    GARNET_ME_VK_ERR_FEATURE          = -8,
    GARNET_ME_VK_ERR_FORMAT           = -11,
    GARNET_ME_VK_ERR_LAYOUT_KHR       = -1000023001,
    GARNET_ME_VK_ERR_PROFILE_FMT_KHR  = -1000023003,
    GARNET_ME_VK_ERR_INVALID_STD_KHR  = -1000299000,
};

struct garnet_me_format_key {
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint8_t bitDepth;
    bool fullRange;
};

struct garnet_me_frame_outcome {
    bool emitBuffer;
    bool dropped;
    int32_t meError;
};

/* MediaExtension video decoders handle supplemental formats (AV1/VP9) only.
 * Built-in H.264/HEVC decoders outrank MediaExtension on macOS and are rejected here. */
static inline bool garnet_me_codec_supported(uint32_t fourcc) {
    return fourcc == GARNET_ME_CODEC_AV1 || fourcc == GARNET_ME_CODEC_VP9;
}

static inline bool garnet_me_dimensions_valid(int32_t width, int32_t height) {
    return width > 0 && height > 0 &&
           (uint32_t)width <= GARNET_ME_MAX_WIDTH &&
           (uint32_t)height <= GARNET_ME_MAX_HEIGHT;
}

static inline bool garnet_me_resolve_output_extent(uint32_t frameWidth, uint32_t frameHeight,
                                                   uint32_t codedWidth, uint32_t codedHeight,
                                                   uint32_t *outWidth, uint32_t *outHeight) {
    if (!outWidth || !outHeight) return false;
    const uint32_t w = (frameWidth && frameHeight) ? frameWidth : codedWidth;
    const uint32_t h = (frameWidth && frameHeight) ? frameHeight : codedHeight;
    if (!w || !h || w > GARNET_ME_MAX_WIDTH || h > GARNET_ME_MAX_HEIGHT ||
        w > codedWidth || h > codedHeight)
        return false;
    *outWidth = w;
    *outHeight = h;
    return true;
}

static inline uint32_t garnet_me_pixel_format(uint8_t bitDepth, bool fullRange) {
    if (bitDepth == 8u) return fullRange ? GARNET_ME_PIXEL_NV12_FULL : GARNET_ME_PIXEL_NV12_VIDEO;
    /* 10-bit and 12-bit 4:2:0 both deliver into 16-bit MSB-aligned P010/P012 CoreVideo IOSurfaces. */
    if (bitDepth == 10u || bitDepth == 12u) return fullRange ? GARNET_ME_PIXEL_P010_FULL : GARNET_ME_PIXEL_P010_VIDEO;
    return 0u;
}

static inline uint64_t garnet_me_frame_budget_ns(int64_t durationValue, int32_t timescale) {
    if (durationValue <= 0 || timescale <= 0) return GARNET_ME_DEFAULT_FRAME_NS;
    const double ns = ((double)durationValue * 1e9) / (double)timescale;
    if (!(ns >= 100000.0 && ns <= 10000000000.0)) return GARNET_ME_DEFAULT_FRAME_NS;
    return (uint64_t)(ns + 0.5);
}

static inline bool garnet_me_is_slow_frame(uint64_t elapsedNs, uint64_t frameBudgetNs) {
    const uint64_t budget = frameBudgetNs ? frameBudgetNs : GARNET_ME_DEFAULT_FRAME_NS;
    return elapsedNs > budget;
}

static inline bool garnet_me_can_accept_format(const struct garnet_me_format_key *current,
                                               const struct garnet_me_format_key *incoming) {
    if (!current || !incoming) return false;
    return garnet_me_codec_supported(incoming->codec) &&
           current->codec == incoming->codec &&
           current->width == incoming->width &&
           current->height == incoming->height &&
           current->bitDepth == incoming->bitDepth &&
           current->fullRange == incoming->fullRange;
}

static inline bool garnet_me_path_has_dotdot(const char *path, size_t len) {
    for (size_t i = 0; i < len; ) {
        while (i < len && path[i] == '/') ++i;
        size_t start = i;
        while (i < len && path[i] != '/') ++i;
        if (i - start == 2u && path[start] == '.' && path[start + 1u] == '.') return true;
    }
    return false;
}

/* Resolve <bundle>/Contents/MacOS/GarnetVideoDec -> <bundle>/Contents/Resources/libvulkan_radeon.dylib.
 * Keeps RADV inside the extension's own bundle so media-extension-video-decoder.sb allows mapping it. */
static inline bool garnet_me_radv_path(const char *execPath, char *outPath, size_t capacity) {
    static const char execSuffix[] = "/Contents/MacOS/GarnetVideoDec";
    static const char radvSuffix[] = "/Contents/Resources/libvulkan_radeon.dylib";
    if (!execPath || !outPath || capacity == 0u || execPath[0] != '/') return false;
    const size_t bytes = strlen(execPath);
    const size_t suffixBytes = sizeof(execSuffix) - 1u;
    if (bytes <= suffixBytes || garnet_me_path_has_dotdot(execPath, bytes)) return false;
    const size_t prefix = bytes - suffixBytes;
    if (strcmp(execPath + prefix, execSuffix) != 0) return false;
    if (prefix >= capacity || sizeof(radvSuffix) > capacity - prefix) return false;
    memcpy(outPath, execPath, prefix);
    memcpy(outPath + prefix, radvSuffix, sizeof(radvSuffix));
    return true;
}

static inline bool garnet_me_abi_version_ok(uint32_t abiMajor, uint32_t abiMinor) {
    return abiMajor > 1u || abiMinor >= GARNET_ME_ABI_MINOR_MIN;
}

/* Native VCN 5.0 primary eligibility for MediaExtension: AV1 8/10-bit non-film-grain
 * when GARNET_VCN_NATIVE != 0 and ABI v2.0 multi-submit caps are present; VP9 and
 * edge profiles automatically fall back to RADV Vulkan Video. */
static inline bool garnet_me_should_try_native_vcn5(uint32_t codec, uint8_t bitDepth,
                                                    bool filmGrain, bool envEnabled,
                                                    uint32_t infoFlags, uint32_t videoFlags,
                                                    uint32_t codecDisableMask) {
    if (!envEnabled) return false;
    if (codec != GARNET_ME_CODEC_AV1) return false;
    if ((bitDepth != 8u && bitDepth != 10u) || filmGrain) return false;
    if ((infoFlags & (RDNA4N_CAP_VCN_UNIFIED | RDNA4N_CAP_VCN5_MULTI_SUBMIT)) !=
        (RDNA4N_CAP_VCN_UNIFIED | RDNA4N_CAP_VCN5_MULTI_SUBMIT)) {
        return false;
    }
    if ((videoFlags & (RDNA4N_VIDEO_DECODE | RDNA4N_VIDEO_MULTI_SUBMIT)) !=
        (RDNA4N_VIDEO_DECODE | RDNA4N_VIDEO_MULTI_SUBMIT)) {
        return false;
    }
    if ((codecDisableMask & RDNA4N_VIDEO_DISABLE_AV1) != 0u) return false;
    return true;
}

/* Sandbox-safe kernel gate for the user-elected MediaExtension process.
 * Unlike passive in-process Metal hooking, user election in System Settings already expresses opt-in,
 * so GARNET_VT_INFO_FLAG_VT_ENABLED is not required, while every kill-switch, hang, VCN capability,
 * kernel VT denylist, and APP budget boundary still fails closed. */
static inline bool garnet_me_gate_allows(uint32_t euid, const char *disabledEnv,
                                         gm_kill_state_t killState, int killErr,
                                         bool haveProbe, uint32_t abiMinor,
                                         uint32_t infoFlags, uint32_t budgetFlags) {
    if (euid < GARNET_VT_APP_MIN_EUID) return false;
    if (disabledEnv && strcmp(disabledEnv, "1") == 0) return false;
    if (killState == GM_KILL_PRESENT) return false;
    if (killState == GM_KILL_UNREADABLE && killErr != EPERM && killErr != EACCES) return false;
    if (!haveProbe || abiMinor < GARNET_ME_ABI_MINOR_MIN) return false;
    if ((infoFlags & GM_GRNT_INFO_FLAG_VIDEO) == 0u) return false;
    if ((infoFlags & (GM_GRNT_INFO_FLAG_HUNG | GARNET_VT_INFO_FLAG_KILL_SWITCH | GARNET_VT_INFO_FLAG_VT_DENIED)) != 0u) return false;
    if ((budgetFlags & GARNET_VT_BUDGET_APP) == 0u) return false;
    return true;
}

static inline int32_t garnet_me_map_vk_error(int32_t vkResult, bool poisoned) {
    if (vkResult == GARNET_ME_VK_SUCCESS && !poisoned) return GARNET_ME_OK;
    if (poisoned) return GARNET_ME_ERR_INTERNAL;
    switch (vkResult) {
    case GARNET_ME_VK_ERR_HOST_OOM:
    case GARNET_ME_VK_ERR_DEVICE_OOM:
        return GARNET_ME_ERR_ALLOCATION;
    case GARNET_ME_VK_ERR_FEATURE:
    case GARNET_ME_VK_ERR_FORMAT:
    case GARNET_ME_VK_ERR_LAYOUT_KHR:
    case GARNET_ME_VK_ERR_PROFILE_FMT_KHR:
        return GARNET_ME_ERR_UNSUPPORTED;
    case GARNET_ME_VK_ERR_INVALID_STD_KHR:
    case GARNET_ME_VK_INCOMPLETE:
        return GARNET_ME_ERR_PARSING;
    default:
        return GARNET_ME_ERR_INTERNAL;
    }
}

static inline struct garnet_me_frame_outcome garnet_me_decide_frame_outcome(
    int32_t vkDecodeResult, int32_t vkRetireResult,
    bool hasOutput, bool doNotOutputFrame, bool poisoned) {
    if (vkDecodeResult != GARNET_ME_VK_SUCCESS || vkRetireResult != GARNET_ME_VK_SUCCESS || poisoned) {
        const int32_t primary = vkDecodeResult != GARNET_ME_VK_SUCCESS ? vkDecodeResult : vkRetireResult;
        return (struct garnet_me_frame_outcome){
            .emitBuffer = false,
            .dropped = false,
            .meError = garnet_me_map_vk_error(primary, poisoned || vkRetireResult != GARNET_ME_VK_SUCCESS),
        };
    }
    if (!hasOutput || doNotOutputFrame) {
        return (struct garnet_me_frame_outcome){
            .emitBuffer = false,
            .dropped = true,
            .meError = GARNET_ME_OK,
        };
    }
    return (struct garnet_me_frame_outcome){
        .emitBuffer = true,
        .dropped = false,
        .meError = GARNET_ME_OK,
    };
}
