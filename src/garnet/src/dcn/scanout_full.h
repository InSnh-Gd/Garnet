// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_SCANOUT_FULL_H
#define GARNET_DCN_SCANOUT_FULL_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4_SF_MODE          9u
#define RDNA4_SF_MODE_RELEASE  10u
#define RDNA4_SF_VERSION       2u
#define RDNA4_SF_HDR_BYTES     256u
#define RDNA4_SF_BPP           4u
#define RDNA4_SF_MAX_PAYLOAD   (16u << 20)
#define RDNA4_SF_CHUNK_BYTES   (1u << 20)
#define RDNA4_SF_SW_LINEAR     0u
#define RDNA4_SF_SW_64KB_2D    3u

#define RDNA4_SF_F_FM_ON            0x01u
#define RDNA4_SF_F_FM_ENGAGED       0x02u
#define RDNA4_SF_F_FM_FRONT_DIFFERS 0x04u
#define RDNA4_SF_F_GEOM_DIFFERS     0x08u
#define RDNA4_SF_F_ARMED            0x10u
#define RDNA4_SF_F_WRITTEN_DURING   0x20u
#define RDNA4_SF_F_B_UNENGAGED      0x40u

enum {
    RDNA4_SF_OK = 0,
    RDNA4_SF_R_NO_CONTEXT = 1,
    RDNA4_SF_R_NO_DCN = 2,
    RDNA4_SF_R_OTG = 3,
    RDNA4_SF_R_TEST_PATTERN = 4,
    RDNA4_SF_R_FLIP_BUSY = 5,
    RDNA4_SF_R_FLIP_PENDING = 6,
    RDNA4_SF_R_RESTORE = 7,
    RDNA4_SF_R_FOREIGN = 8,
    RDNA4_SF_R_GEOM = 9,
    RDNA4_SF_R_STAGING = 10,
    RDNA4_SF_R_STAGING_BUSY = 11,
    RDNA4_SF_R_RETIRED = 12,
    RDNA4_SF_R_QUEUE = 13,
    RDNA4_SF_R_DCC = 14,
    RDNA4_SF_R_ALLOC = 15,
    RDNA4_SF_R_FENCE = 16,
    RDNA4_SF_R_RING = 17,
    RDNA4_SF_R_REFUSED = 18,
    RDNA4_SF_R_FENCES = 19,
    RDNA4_SF_R_CHANGED = 20,
    RDNA4_SF_R_ARG = 21,
    RDNA4_SF_R_COUNT = 22,
};

enum {
    RDNA4_SF_SUB_LANDED = 1,
    RDNA4_SF_SUB_TIMEOUT = 2,
    RDNA4_SF_SUB_REFUSED = 3,
    RDNA4_SF_SUB_RING = 4,
};

typedef struct rdna4_sf_dcn {
    uint32_t dcn_ok;
    uint32_t lit_otg;
    uint32_t pending;
    uint32_t fmt;
    uint32_t sw_mode;
    uint32_t vp_w;
    uint32_t vp_h;
    uint32_t vp_x;
    uint32_t vp_y;
    uint32_t pitch_px;
    uint32_t frame_count;
    uint64_t primary;
    uint64_t earliest;
} rdna4_sf_dcn;

typedef struct {
    uint32_t con_ok;
    uint32_t con_w;
    uint32_t con_h;
    uint32_t con_row_bytes;
    uint64_t a_mc;
    uint64_t a_off;
    uint64_t a_len;
    uint32_t fm_have_b;
    uint32_t fm_on;
    uint32_t fm_engaged;
    uint32_t fm_restore_req;
    uint32_t fm_a_copy_pending;
    uint32_t fm_test_held;
    uint64_t b_mc;
    uint64_t b_off;
    uint64_t b_len;
    uint64_t fm_front;
    uint32_t armed;
    uint32_t fc63_latched;
    uint32_t fc63_why;
    uint32_t fc89_state;
    uint32_t fc89_mode;
    uint32_t expected_primary_otg;
} rdna4_sf_ctx;

typedef struct {
    uint32_t which;
    uint32_t flags;
    uint64_t surf_mc;
    uint64_t surf_off;
    uint64_t buf_len;
    uint64_t bytes;
} rdna4_sf_plan;

typedef struct {
    void *ctx;
    uint32_t (*fence_next)(void *opaque);
    uint32_t (*submit)(void *opaque, uint64_t srcMc, uint64_t dstMc, uint32_t byteLen, uint32_t fenceVal);
    void (*retire)(void *opaque, uint32_t submitRc);
    void (*copy_out)(void *opaque, uint64_t destOff, uint32_t byteLen);
} rdna4_sf_ops;

// Fixed 256-byte little-endian binary capture header; field order is ABI-pinned.
typedef struct {
    char magic[8];
    uint32_t version;
    uint32_t hdr_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_bytes;
    uint32_t bpp;
    uint32_t dcn_format;
    uint32_t sw_mode;
    uint64_t surface_mc;
    uint64_t primary_mc;
    uint64_t payload_bytes;
    uint64_t surface_vram_off;
    uint32_t which;
    uint32_t flags;
    uint64_t fm_front;
    uint64_t a_mc;
    uint64_t b_mc;
    uint64_t uptime_us;
    uint64_t cal_sec;
    uint32_t cal_usec;
    uint32_t copy_us;
    uint32_t chunks;
    uint32_t fnv32;
    uint32_t con_w;
    uint32_t con_h;
    uint32_t con_row_bytes;
    uint32_t lit_otg;
    uint32_t fc_before;
    uint32_t fc_after;
    uint64_t seq;
    uint32_t writers_during;
    uint32_t reserved0;
    uint32_t vp_x;
    uint32_t vp_y;
    uint32_t fc63_latched;
    uint32_t fc63_why;
    uint32_t fc89_state;
    uint32_t fc89_mode;
    uint8_t reserved[56];
} rdna4_sf_hdr;

static inline const char *rdna4_sf_reason_name(uint32_t code) {
    switch (code) {
        case RDNA4_SF_OK:             return "captured";
        case RDNA4_SF_R_NO_CONTEXT:   return "bringup context unavailable";
        case RDNA4_SF_R_NO_DCN:       return "read-only DCN handle unready or read failed";
        case RDNA4_SF_R_OTG:          return "active pipe does not match primary OTG";
        case RDNA4_SF_R_TEST_PATTERN: return "diagnostic flip pattern active";
        case RDNA4_SF_R_FLIP_BUSY:    return "flip lock contended";
        case RDNA4_SF_R_FLIP_PENDING: return "flip in flight or primary/earliest mismatch";
        case RDNA4_SF_R_RESTORE:      return "flip restore pending";
        case RDNA4_SF_R_FOREIGN:      return "scanned address outside console A / back buffer B";
        case RDNA4_SF_R_GEOM:         return "unsupported surface format, tiling, or bounds";
        case RDNA4_SF_R_STAGING:      return "readback staging buffer not bound";
        case RDNA4_SF_R_STAGING_BUSY: return "fastcopy lock held";
        case RDNA4_SF_R_RETIRED:      return "readback buffer retired after missed fence";
        case RDNA4_SF_R_QUEUE:        return "SDMA queue unavailable";
        case RDNA4_SF_R_DCC:          return "SDMA DCC compression enabled";
        case RDNA4_SF_R_ALLOC:        return "capture allocation failed";
        case RDNA4_SF_R_FENCE:        return "SDMA fence timed out";
        case RDNA4_SF_R_RING:         return "SDMA ring emit or doorbell failed";
        case RDNA4_SF_R_REFUSED:      return "SDMA chunk rejected by bounds gate";
        case RDNA4_SF_R_FENCES:       return "fence sequence space exhausted";
        case RDNA4_SF_R_CHANGED:      return "scanned surface moved during capture";
        case RDNA4_SF_R_ARG:          return "invalid argument";
        default:                      return "?";
    }
}

static inline uint32_t rdna4_sf_fnv32(const uint8_t *buf, uint64_t byteCount) {
    uint32_t hash = 2166136261u;
    for (uint64_t idx = 0ULL; idx < byteCount; ++idx) {
        hash = (hash ^ (uint32_t)buf[idx]) * 16777619u;
    }
    return hash;
}

static inline uint64_t rdna4_sf_payload_bytes(uint32_t tilingMode,
                                              uint32_t pitchPixels,
                                              uint32_t widthPx,
                                              uint32_t heightPx) {
    if (widthPx == 0u || heightPx == 0u || pitchPixels == 0u || pitchPixels < widthPx ||
        widthPx > 16384u || heightPx > 16384u || pitchPixels > 16384u) {
        return 0ULL;
    }
    if (tilingMode == RDNA4_SF_SW_LINEAR) {
        return (uint64_t)pitchPixels * (uint64_t)RDNA4_SF_BPP * (uint64_t)heightPx;
    }
    if (tilingMode == RDNA4_SF_SW_64KB_2D) {
        const uint64_t tilesX = (uint64_t)((pitchPixels + 127u) >> 7);
        const uint64_t tilesY = (uint64_t)((heightPx + 127u) >> 7);
        return tilesX * tilesY * 65536ULL;
    }
    return 0ULL;
}

static inline uint32_t rdna4_sf_decide(const rdna4_sf_dcn *hw, const rdna4_sf_ctx *state, rdna4_sf_plan *planOut) {
    memset(planOut, 0, sizeof(*planOut));
    if (!hw || !state) {
        return RDNA4_SF_R_ARG;
    }
    if (!hw->dcn_ok) {
        return RDNA4_SF_R_NO_DCN;
    }
    if (hw->lit_otg >= 4u || state->expected_primary_otg >= 4u ||
        hw->lit_otg != state->expected_primary_otg) {
        return RDNA4_SF_R_OTG;
    }
    if (state->fm_test_held) {
        return RDNA4_SF_R_TEST_PATTERN;
    }
    if (hw->pending != 0u || hw->primary != hw->earliest) {
        return RDNA4_SF_R_FLIP_PENDING;
    }
    if (state->fm_restore_req || state->fm_a_copy_pending || (state->fm_engaged && !state->fm_on)) {
        return RDNA4_SF_R_RESTORE;
    }
    if (!state->con_ok || state->a_mc == 0ULL || state->a_len == 0ULL) {
        return RDNA4_SF_R_NO_CONTEXT;
    }

    if (hw->earliest == state->a_mc) {
        planOut->which = 1u;
        planOut->surf_mc = state->a_mc;
        planOut->surf_off = state->a_off;
        planOut->buf_len = state->a_len;
    } else if (state->fm_have_b && state->b_mc != 0ULL && state->b_len != 0ULL && hw->earliest == state->b_mc) {
        planOut->which = 2u;
        planOut->surf_mc = state->b_mc;
        planOut->surf_off = state->b_off;
        planOut->buf_len = state->b_len;
        if (!state->fm_engaged) {
            planOut->flags |= RDNA4_SF_F_B_UNENGAGED;
        }
    } else {
        return RDNA4_SF_R_FOREIGN;
    }

    if (hw->fmt != 8u && hw->fmt != 10u) {
        return RDNA4_SF_R_GEOM;
    }
    const uint64_t totalBytes = rdna4_sf_payload_bytes(hw->sw_mode, hw->pitch_px, hw->vp_w, hw->vp_h);
    if (totalBytes == 0ULL || (totalBytes & 3ULL) != 0ULL ||
        totalBytes > RDNA4_SF_MAX_PAYLOAD || totalBytes > planOut->buf_len) {
        return RDNA4_SF_R_GEOM;
    }
    planOut->bytes = totalBytes;

    if (state->fm_on) {
        planOut->flags |= RDNA4_SF_F_FM_ON;
    }
    if (state->fm_engaged) {
        planOut->flags |= RDNA4_SF_F_FM_ENGAGED;
        if (state->fm_front != hw->earliest) {
            planOut->flags |= RDNA4_SF_F_FM_FRONT_DIFFERS;
        }
    }
    if (hw->vp_w != state->con_w || hw->vp_h != state->con_h ||
        ((uint64_t)hw->pitch_px * 4ULL) != state->con_row_bytes) {
        planOut->flags |= RDNA4_SF_F_GEOM_DIFFERS;
    }
    if (state->armed) {
        planOut->flags |= RDNA4_SF_F_ARMED;
    }
    return RDNA4_SF_OK;
}

static inline uint32_t rdna4_sf_kick_ok(uint64_t srcMc,
                                        uint64_t dstMc,
                                        uint32_t byteLen,
                                        const rdna4_sf_plan *plan,
                                        uint64_t readbackMc,
                                        uint32_t readbackBytes) {
    if (!plan || plan->bytes == 0ULL || plan->surf_mc == 0ULL || readbackMc == 0ULL) {
        return 0u;
    }
    if (byteLen == 0u || (byteLen & 3u) != 0u || byteLen > readbackBytes || readbackBytes > RDNA4_SF_CHUNK_BYTES) {
        return 0u;
    }
    if (dstMc != readbackMc) {
        return 0u;
    }
    if (srcMc < plan->surf_mc || (srcMc + byteLen) < srcMc || (srcMc + byteLen) > (plan->surf_mc + plan->bytes)) {
        return 0u;
    }
    return 1u;
}

static inline uint32_t rdna4_sf_run(const rdna4_sf_ops *ops,
                                    const rdna4_sf_plan *plan,
                                    uint64_t readbackMc,
                                    uint32_t *chunkCountOut) {
    *chunkCountOut = 0u;
    if (!ops || !plan || plan->bytes == 0ULL) {
        return RDNA4_SF_R_ARG;
    }

    uint64_t cursor = 0ULL;
    while (cursor < plan->bytes) {
        const uint64_t rem = plan->bytes - cursor;
        const uint32_t chunkLen = (rem < RDNA4_SF_CHUNK_BYTES) ? (uint32_t)rem : RDNA4_SF_CHUNK_BYTES;
        const uint64_t chunkSrc = plan->surf_mc + cursor;
        if (!rdna4_sf_kick_ok(chunkSrc, readbackMc, chunkLen, plan, readbackMc, RDNA4_SF_CHUNK_BYTES)) {
            return RDNA4_SF_R_REFUSED;
        }
        const uint32_t fenceVal = ops->fence_next(ops->ctx);
        if (fenceVal == 0u) {
            return RDNA4_SF_R_FENCES;
        }
        const uint32_t rc = ops->submit(ops->ctx, chunkSrc, readbackMc, chunkLen, fenceVal);
        if (rc != RDNA4_SF_SUB_LANDED) {
            if (rc == RDNA4_SF_SUB_TIMEOUT || rc == RDNA4_SF_SUB_RING) {
                ops->retire(ops->ctx, rc);
            }
            if (rc == RDNA4_SF_SUB_TIMEOUT) {
                return RDNA4_SF_R_FENCE;
            }
            return (rc == RDNA4_SF_SUB_RING) ? RDNA4_SF_R_RING : RDNA4_SF_R_REFUSED;
        }
        ops->copy_out(ops->ctx, cursor, chunkLen);
        cursor += chunkLen;
        *chunkCountOut += 1u;
    }
    return RDNA4_SF_OK;
}

static inline void rdna4_sf_hdr_fill(rdna4_sf_hdr *hdr,
                                     const rdna4_sf_dcn *hw,
                                     const rdna4_sf_ctx *state,
                                     const rdna4_sf_plan *plan) {
    memset(hdr, 0, sizeof(*hdr));
    memcpy(hdr->magic, "N48SCAN1", 8);
    hdr->version = RDNA4_SF_VERSION;
    hdr->hdr_bytes = RDNA4_SF_HDR_BYTES;
    hdr->width = hw->vp_w;
    hdr->height = hw->vp_h;
    hdr->pitch_bytes = hw->pitch_px * RDNA4_SF_BPP;
    hdr->bpp = RDNA4_SF_BPP;
    hdr->dcn_format = hw->fmt;
    hdr->sw_mode = hw->sw_mode;
    hdr->surface_mc = hw->earliest;
    hdr->primary_mc = hw->primary;
    hdr->payload_bytes = plan->bytes;
    hdr->surface_vram_off = plan->surf_off;
    hdr->which = plan->which;
    hdr->flags = plan->flags;
    hdr->fm_front = state->fm_front;
    hdr->a_mc = state->a_mc;
    hdr->b_mc = state->fm_have_b ? state->b_mc : 0ULL;
    hdr->con_w = state->con_w;
    hdr->con_h = state->con_h;
    hdr->con_row_bytes = state->con_row_bytes;
    hdr->lit_otg = hw->lit_otg;
    hdr->vp_x = hw->vp_x;
    hdr->vp_y = hw->vp_y;
    hdr->fc63_latched = state->fc63_latched;
    hdr->fc63_why = state->fc63_why;
    hdr->fc89_state = state->fc89_state;
    hdr->fc89_mode = state->fc89_mode;
}

static inline uint32_t rdna4_sf_hdr_check(const rdna4_sf_hdr *hdr, uint64_t totalBytes) {
    if (totalBytes < RDNA4_SF_HDR_BYTES || memcmp(hdr->magic, "N48SCAN1", 8) != 0) {
        return 1u;
    }
    if (hdr->version != RDNA4_SF_VERSION || hdr->hdr_bytes != RDNA4_SF_HDR_BYTES) {
        return 2u;
    }
    if (hdr->payload_bytes > RDNA4_SF_MAX_PAYLOAD || (hdr->payload_bytes + RDNA4_SF_HDR_BYTES) != totalBytes) {
        return 3u;
    }
    if (hdr->bpp != RDNA4_SF_BPP) {
        return 4u;
    }
    const uint64_t expectedBytes =
        rdna4_sf_payload_bytes(hdr->sw_mode, hdr->pitch_bytes / RDNA4_SF_BPP, hdr->width, hdr->height);
    if (expectedBytes != hdr->payload_bytes) {
        return 4u;
    }
    return 0u;
}

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
static_assert(sizeof(rdna4_sf_hdr) == RDNA4_SF_HDR_BYTES, "rdna4_sf_hdr size mismatch");
#else
_Static_assert(sizeof(rdna4_sf_hdr) == RDNA4_SF_HDR_BYTES, "rdna4_sf_hdr size mismatch");
#endif

#endif // GARNET_DCN_SCANOUT_FULL_H
