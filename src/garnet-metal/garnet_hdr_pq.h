/* garnet_hdr_pq.h: HDR10/10-bit display classification, ST.2084 PQ reference math,
 * primaries matrices, push-constant ABI, and pre-assembled Compute-PQ SPIR-V shader.
 */
#ifndef GARNET_HDR_PQ_H
#define GARNET_HDR_PQ_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef RDNA4S_FOURCC_BGRA
#define RDNA4S_FOURCC_BGRA 0x42475241u /* 'BGRA' */
#endif
#ifndef RDNA4S_FOURCC_L10R
#define RDNA4S_FOURCC_L10R 0x6C313072u /* 'l10r' kCVPixelFormatType_ARGB2101010LEPacked */
#endif
#ifndef RDNA4S_FOURCC_RGHA
#define RDNA4S_FOURCC_RGHA 0x52476841u /* 'RGhA' kCVPixelFormatType_64RGBAHalf */
#endif
#ifndef RDNA4S_FOURCC_W30R
#define RDNA4S_FOURCC_W30R 0x77333072u /* 'w30r' kCVPixelFormatType_30RGBLEPackedWideGamut */
#endif

#ifndef RDNA4N_SCAN_FMT_ARGB8888
#define RDNA4N_SCAN_FMT_ARGB8888 8u
#endif
#ifndef RDNA4N_SCAN_FMT_ARGB2101010
#define RDNA4N_SCAN_FMT_ARGB2101010 10u
#endif
#ifndef RDNA4N_SCANQ_HDR10
#define RDNA4N_SCANQ_HDR10 (1u << 8)
#endif
#ifndef RDNA4N_SCANQ_DUAL_SAME_GEOM
#define RDNA4N_SCANQ_DUAL_SAME_GEOM (1u << 9)
#endif
#ifndef RDNA4N_SCANQ_DUAL_ACTIVE
#define RDNA4N_SCANQ_DUAL_ACTIVE (1u << 10)
#endif
#ifndef RDNA4N_SEL_SCAN_REGISTER
#define RDNA4N_SEL_SCAN_REGISTER 11u
#endif

#define GARNET_HDR_REF_WHITE_DEFAULT_NITS 203.0f
#define GARNET_HDR_REF_WHITE_MIN_NITS     80.0f
#define GARNET_HDR_REF_WHITE_MAX_NITS     1000.0f
#define GARNET_HDR_PQ_MAX_NITS            10000.0f

#define GARNET_HDR_PQ_MODE_FP16            0u
#define GARNET_HDR_PQ_MODE_W30R            1u
#define GARNET_HDR_PQ_MODE_BGRA8_TO_L10R   2u
#define GARNET_HDR_PQ_MODE_SRGB_PQ_FP16    3u
#define GARNET_HDR_PQ_MODE_SRGB_PQ_W30R    4u
#define GARNET_HDR_PQ_MODE_SRGB_PQ_L10R    5u
#define GARNET_HDR_PQ_MODE_SDR_FP16        6u
#define GARNET_HDR_PQ_MODE_SDR_W30R        7u
#define GARNET_HDR_PQ_MODE_SDR_LIN_FP16    8u
#define GARNET_HDR_PQ_MODE_SDR_LIN_W30R    9u
#define GARNET_HDR_PQ_MODE_BGRA8_TO_L10R_HDR 10u
#define GARNET_HDR_PQ_MODE_SDR_FP16_BGRA8  11u
#define GARNET_HDR_PQ_MODE_SDR_LIN_FP16_BGRA8 12u

#define GARNET_HDR_PQ_LOCAL_SIZE_X 8u
#define GARNET_HDR_PQ_LOCAL_SIZE_Y 8u

#define GARNET_SCAN_MAX_CONSEC_REJECTS    3u
#define GARNET_SCAN_MAX_UNHEALTHY_TICKS   2u
#define GARNET_SCAN_IN_CB_REJECT_CAP      4u
#define GARNET_SCAN_REACQUIRE_COOLDOWN_NS UINT64_C(250000000)
#define GARNET_SCAN_L10R_UNLATCH_NS       UINT64_C(250000000)

typedef enum {
    GARNET_CS_UNKNOWN = 0,
    GARNET_CS_SDR = 1,
    GARNET_CS_ITUR_2100_PQ = 2,
    GARNET_CS_EXT_LINEAR_SRGB = 3,
    GARNET_CS_EXT_LINEAR_DISPLAY_P3 = 4,
    GARNET_CS_EXT_LINEAR_ITUR_2020 = 5,
    GARNET_CS_EXT_SRGB = 6,
} garnet_colorspace_t;

typedef enum {
    GARNET_SCAN_REJECT = 0,
    GARNET_SCAN_RAW_COPY = 1,
    GARNET_SCAN_COMPUTE_PQ_FP16 = 2,
    GARNET_SCAN_COMPUTE_PQ_W30R = 3,
    GARNET_SCAN_BGRA_TO_L10R = 4,
    GARNET_SCAN_COMPUTE_SRGB_PQ_FP16 = 5,
    GARNET_SCAN_COMPUTE_SRGB_PQ_W30R = 6,
    GARNET_SCAN_COMPUTE_SRGB_PQ_L10R = 7,
    GARNET_SCAN_COMPUTE_SDR_FP16 = 8,
    GARNET_SCAN_COMPUTE_SDR_W30R = 9,
    GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8 = 10,
} garnet_scan_action_t;

typedef struct {
    uint32_t consec_rejects;
    uint8_t  last_present_ok;
    uint8_t  releasing;
    uint8_t  dual_same_geom;
    uint8_t  dual_active;
    uint8_t  in_cb_reject_cnt;
    uint8_t  unhealthy_ticks;
    uint8_t  reserved[2];
    uint32_t in_cb_reject_sids[GARNET_SCAN_IN_CB_REJECT_CAP];
    uint64_t reacquire_after_ns;
} garnet_scan_health_t;

/* Matches std430 push-constant layout in garnet_hdr_pq_comp_spv (80 bytes). */
typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t srcPitchBytes;
    uint32_t dstPitchBytes;
    uint32_t mode;
    float    refWhiteNits;
    uint32_t srcOffsetBytes;
    uint32_t reserved;
    float    matRow0[4];
    float    matRow1[4];
    float    matRow2[4];
} garnet_hdr_pq_pc_t;

_Static_assert(sizeof(garnet_hdr_pq_pc_t) == 80u, "garnet_hdr_pq_pc_t size");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, width) == 0u, "pc.width");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, height) == 4u, "pc.height");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, srcPitchBytes) == 8u, "pc.srcPitchBytes");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, dstPitchBytes) == 12u, "pc.dstPitchBytes");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, mode) == 16u, "pc.mode");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, refWhiteNits) == 20u, "pc.refWhiteNits");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, srcOffsetBytes) == 24u, "pc.srcOffsetBytes");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, matRow0) == 32u, "pc.matRow0");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, matRow1) == 48u, "pc.matRow1");
_Static_assert(offsetof(garnet_hdr_pq_pc_t, matRow2) == 64u, "pc.matRow2");

static inline uint32_t garnet_fourcc_bpp(uint32_t fourcc) {
    if (fourcc == RDNA4S_FOURCC_BGRA || fourcc == RDNA4S_FOURCC_L10R || fourcc == RDNA4S_FOURCC_W30R)
        return 4u;
    if (fourcc == RDNA4S_FOURCC_RGHA)
        return 8u;
    return 0u;
}

static inline int garnet_scan_action_is_fp16(garnet_scan_action_t action) {
    return action == GARNET_SCAN_COMPUTE_PQ_FP16 ||
           action == GARNET_SCAN_COMPUTE_SRGB_PQ_FP16 ||
           action == GARNET_SCAN_COMPUTE_SDR_FP16 ||
           action == GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8;
}

static inline uint32_t garnet_scan_action_src_bpp(garnet_scan_action_t action) {
    if (garnet_scan_action_is_fp16(action)) return 8u;
    if (action == GARNET_SCAN_REJECT) return 0u;
    return 4u;
}

static inline int garnet_scan_action_uses_compute(garnet_scan_action_t action) {
    return action == GARNET_SCAN_COMPUTE_PQ_FP16 ||
           action == GARNET_SCAN_COMPUTE_PQ_W30R ||
           action == GARNET_SCAN_BGRA_TO_L10R ||
           action == GARNET_SCAN_COMPUTE_SRGB_PQ_FP16 ||
           action == GARNET_SCAN_COMPUTE_SRGB_PQ_W30R ||
           action == GARNET_SCAN_COMPUTE_SRGB_PQ_L10R ||
           action == GARNET_SCAN_COMPUTE_SDR_FP16 ||
           action == GARNET_SCAN_COMPUTE_SDR_W30R ||
           action == GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8;
}

static inline const char *garnet_hdr_action_name(garnet_scan_action_t action) {
    switch (action) {
    case GARNET_SCAN_RAW_COPY:             return "raw-copy";
    case GARNET_SCAN_COMPUTE_PQ_FP16:      return "compute-pq-fp16";
    case GARNET_SCAN_COMPUTE_PQ_W30R:      return "compute-pq-w30r";
    case GARNET_SCAN_BGRA_TO_L10R:         return "bgra-to-l10r";
    case GARNET_SCAN_COMPUTE_SRGB_PQ_FP16: return "compute-srgb-pq-fp16";
    case GARNET_SCAN_COMPUTE_SRGB_PQ_W30R: return "compute-srgb-pq-w30r";
    case GARNET_SCAN_COMPUTE_SRGB_PQ_L10R: return "compute-srgb-pq-l10r";
    case GARNET_SCAN_COMPUTE_SDR_FP16:     return "compute-sdr-fp16";
    case GARNET_SCAN_COMPUTE_SDR_W30R:     return "compute-sdr-w30r";
    case GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8: return "compute-sdr-fp16-bgra8";
    case GARNET_SCAN_REJECT:
    default:                               return "reject";
    }
}

static inline const char *garnet_hdr_mtl_fmt_name(uint32_t fourcc) {
    switch (fourcc) {
    case RDNA4S_FOURCC_BGRA: return "BGRA8Unorm";
    case RDNA4S_FOURCC_L10R: return "BGR10A2Unorm";
    case RDNA4S_FOURCC_RGHA: return "RGBA16Float";
    case RDNA4S_FOURCC_W30R: return "BGR10_XR";
    default:                 return "unknown";
    }
}

static inline garnet_colorspace_t garnet_hdr_parse_colorspace_name(const char *name) {
    if (!name || !name[0]) return GARNET_CS_UNKNOWN;
    if (!strcmp(name, "kCGColorSpaceITUR_2100_PQ") ||
        !strcmp(name, "kCGColorSpaceITUR_2020_PQ") ||
        !strcmp(name, "kCGColorSpaceITUR_2020_PQ_EOTF"))
        return GARNET_CS_ITUR_2100_PQ;
    if (!strcmp(name, "kCGColorSpaceExtendedLinearSRGB") ||
        !strcmp(name, "kCGColorSpaceLinearSRGB"))
        return GARNET_CS_EXT_LINEAR_SRGB;
    if (!strcmp(name, "kCGColorSpaceExtendedLinearDisplayP3") ||
        !strcmp(name, "kCGColorSpaceLinearDisplayP3"))
        return GARNET_CS_EXT_LINEAR_DISPLAY_P3;
    if (!strcmp(name, "kCGColorSpaceExtendedLinearITUR_2020") ||
        !strcmp(name, "kCGColorSpaceLinearITUR_2020"))
        return GARNET_CS_EXT_LINEAR_ITUR_2020;
    if (!strcmp(name, "kCGColorSpaceExtendedSRGB"))
        return GARNET_CS_EXT_SRGB;
    if (!strcmp(name, "kCGColorSpaceSRGB") ||
        !strcmp(name, "kCGColorSpaceDisplayP3") ||
        !strcmp(name, "kCGColorSpaceITUR_2020") ||
        !strcmp(name, "kCGColorSpaceITUR_709") ||
        !strcmp(name, "kCGColorSpaceGenericRGB"))
        return GARNET_CS_SDR;
    return GARNET_CS_UNKNOWN;
}

static inline int garnet_hdr_cs_is_ext_linear(garnet_colorspace_t cs) {
    return cs == GARNET_CS_EXT_LINEAR_SRGB ||
           cs == GARNET_CS_EXT_LINEAR_DISPLAY_P3 ||
           cs == GARNET_CS_EXT_LINEAR_ITUR_2020;
}

static inline int garnet_hdr_cs_is_srgb_gamma(garnet_colorspace_t cs) {
    return cs == GARNET_CS_EXT_SRGB || cs == GARNET_CS_SDR;
}

static inline uint32_t garnet_hdr_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u)  |  (uint32_t)p[3];
}

/* ICC profile 'cicp' tag parser (ISO 15076-1 / ITU-T H.273).
 * Parses explicit 'cicp' tags strictly (failing closed on HLG, non-RGB matrices, or
 * limited range), and maps valid EDID ICC v2 RGB profiles without 'cicp' to Rec.709/sRGB. */
static inline garnet_colorspace_t garnet_hdr_parse_icc_profile(const uint8_t *data, size_t len) {
    if (!data || len < 132u) return GARNET_CS_UNKNOWN;
    const uint32_t prof_size = garnet_hdr_be32(data + 0u);
    if (prof_size < 132u || (size_t)prof_size > len) return GARNET_CS_UNKNOWN;
    if (garnet_hdr_be32(data + 36u) != 0x61637370u /* 'acsp' */) return GARNET_CS_UNKNOWN;
    const uint32_t tag_count = garnet_hdr_be32(data + 128u);
    if (tag_count == 0u || tag_count > 1024u) return GARNET_CS_UNKNOWN;
    if (132ull + (uint64_t)tag_count * 12ull > (uint64_t)prof_size) return GARNET_CS_UNKNOWN;
    int all_tags_bounded = 1;
    for (uint32_t i = 0u; i < tag_count; ++i) {
        const uint8_t *ent = data + 132u + (size_t)i * 12u;
        const uint32_t sig = garnet_hdr_be32(ent + 0u);
        const uint32_t off = garnet_hdr_be32(ent + 4u);
        const uint32_t sz  = garnet_hdr_be32(ent + 8u);
        if (off < 128u || off > prof_size || sz > prof_size - off)
            all_tags_bounded = 0;
        if (sig != 0x63696370u /* 'cicp' */) continue;
        if (off < 128u || sz < 12u || off > prof_size || sz > prof_size - off)
            return GARNET_CS_UNKNOWN;
        const uint8_t *tag = data + off;
        if (garnet_hdr_be32(tag + 0u) != 0x63696370u /* 'cicp' */ ||
            garnet_hdr_be32(tag + 4u) != 0u)
            return GARNET_CS_UNKNOWN;
        const uint8_t primaries = tag[8];
        const uint8_t transfer  = tag[9];
        const uint8_t matrix    = tag[10];
        const uint8_t full_rng  = tag[11];
        if (matrix != 0u || full_rng != 1u) return GARNET_CS_UNKNOWN;
        if (transfer == 16u && primaries == 9u)
            return GARNET_CS_ITUR_2100_PQ;
        if (transfer == 8u) {
            if (primaries == 1u)  return GARNET_CS_EXT_LINEAR_SRGB;
            if (primaries == 12u) return GARNET_CS_EXT_LINEAR_DISPLAY_P3;
            if (primaries == 9u)  return GARNET_CS_EXT_LINEAR_ITUR_2020;
            return GARNET_CS_UNKNOWN;
        }
        if ((transfer == 13u || transfer == 1u) &&
            (primaries == 1u || primaries == 9u || primaries == 12u))
            return GARNET_CS_SDR;
        return GARNET_CS_UNKNOWN;
    }
    /* Standard macOS EDID / DisplayP3 / sRGB ICC v2.x and v4.x RGB profiles without 'cicp'. */
    if (all_tags_bounded && (data[8] == 2u || data[8] == 4u) &&
        garnet_hdr_be32(data + 16u) == 0x52474220u /* 'RGB ' */)
        return GARNET_CS_SDR;
    return GARNET_CS_UNKNOWN;
}

/* Fail-closed scanout classification against live HUBP format and HDR10 signaling state. */
static inline garnet_scan_action_t garnet_scan_classify(uint32_t live_fmt, uint32_t hdr_active,
                                                        uint32_t fourcc, garnet_colorspace_t cs) {
    if (live_fmt == RDNA4N_SCAN_FMT_ARGB8888) {
        if (fourcc == RDNA4S_FOURCC_BGRA) return GARNET_SCAN_RAW_COPY;
        if (fourcc == RDNA4S_FOURCC_RGHA) return GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8;
        return GARNET_SCAN_REJECT;
    }
    if (live_fmt != RDNA4N_SCAN_FMT_ARGB2101010)
        return GARNET_SCAN_REJECT;
    if (!hdr_active) {
        if (fourcc == RDNA4S_FOURCC_L10R) return GARNET_SCAN_RAW_COPY;
        if (fourcc == RDNA4S_FOURCC_BGRA) return GARNET_SCAN_BGRA_TO_L10R;
        if (fourcc == RDNA4S_FOURCC_W30R) return GARNET_SCAN_COMPUTE_SDR_W30R;
        if (fourcc == RDNA4S_FOURCC_RGHA) return GARNET_SCAN_COMPUTE_SDR_FP16;
        return GARNET_SCAN_REJECT;
    }
    if (fourcc == RDNA4S_FOURCC_L10R) {
        /* Under macOS HDR10, CoreDisplay already renders wire-format BT.2020 ST.2084 PQ into
         * its 10-bit 'l10r' scanout surface while tagging it with the display's EDID ICC RGB
         * profile (parsed as GARNET_CS_SDR). Pass both explicit PQ and display-ICC 'l10r'
         * straight through via RAW_COPY so we never double-PQ-encode or re-apply Rec.709->BT.2020. */
        if (cs == GARNET_CS_ITUR_2100_PQ || cs == GARNET_CS_SDR) return GARNET_SCAN_RAW_COPY;
        if (cs == GARNET_CS_EXT_SRGB) return GARNET_SCAN_COMPUTE_SRGB_PQ_L10R;
        return GARNET_SCAN_REJECT;
    }
    if (fourcc == RDNA4S_FOURCC_RGHA) {
        if (garnet_hdr_cs_is_ext_linear(cs)) return GARNET_SCAN_COMPUTE_PQ_FP16;
        if (garnet_hdr_cs_is_srgb_gamma(cs)) return GARNET_SCAN_COMPUTE_SRGB_PQ_FP16;
        return GARNET_SCAN_REJECT;
    }
    if (fourcc == RDNA4S_FOURCC_W30R) {
        if (garnet_hdr_cs_is_ext_linear(cs)) return GARNET_SCAN_COMPUTE_PQ_W30R;
        if (garnet_hdr_cs_is_srgb_gamma(cs)) return GARNET_SCAN_COMPUTE_SRGB_PQ_W30R;
        return GARNET_SCAN_REJECT;
    }
    if (fourcc == RDNA4S_FOURCC_BGRA)
        return GARNET_SCAN_BGRA_TO_L10R;
    return GARNET_SCAN_REJECT;
}

static inline int garnet_scan_action_is_native_10bit(uint32_t live_fmt, uint32_t hdr_active,
                                                     garnet_scan_action_t action, uint32_t fourcc) {
    if (live_fmt != RDNA4N_SCAN_FMT_ARGB2101010) return 0;
    if (!hdr_active) {
        return (action == GARNET_SCAN_RAW_COPY && fourcc == RDNA4S_FOURCC_L10R) ||
               (action == GARNET_SCAN_COMPUTE_SDR_W30R && fourcc == RDNA4S_FOURCC_W30R) ||
               (action == GARNET_SCAN_COMPUTE_SDR_FP16 && fourcc == RDNA4S_FOURCC_RGHA);
    }
    return ((action == GARNET_SCAN_RAW_COPY || action == GARNET_SCAN_COMPUTE_SRGB_PQ_L10R) &&
            fourcc == RDNA4S_FOURCC_L10R) ||
           ((action == GARNET_SCAN_COMPUTE_PQ_FP16 || action == GARNET_SCAN_COMPUTE_SRGB_PQ_FP16) &&
            fourcc == RDNA4S_FOURCC_RGHA) ||
           ((action == GARNET_SCAN_COMPUTE_PQ_W30R || action == GARNET_SCAN_COMPUTE_SRGB_PQ_W30R) &&
            fourcc == RDNA4S_FOURCC_W30R);
}

/* Generation-aware scanout classification: once native 10-bit/HDR output is active on
 * an ARGB2101010 plane ('l10r'/'RGhA'/'w30r'), reject secondary 8-bit 'BGRA' surfaces
 * so dual-format WindowServer surfaces never contend for scanout slots. */
static inline garnet_scan_action_t garnet_scan_classify_ex(uint32_t live_fmt,
                                                           uint32_t hdr_active,
                                                           uint32_t native_l10r_active,
                                                           uint32_t fourcc,
                                                           garnet_colorspace_t cs) {
    const garnet_scan_action_t act = garnet_scan_classify(live_fmt, hdr_active, fourcc, cs);
    if (act == GARNET_SCAN_BGRA_TO_L10R && native_l10r_active)
        return GARNET_SCAN_REJECT;
    return act;
}

static inline int garnet_hdr_src_geom_ok(garnet_scan_action_t action, uint32_t w, uint32_t h,
                                         uint32_t src_bpr, uint64_t alloc,
                                         uint32_t plane_w, uint32_t plane_h, uint32_t dst_pitch) {
    if (action == GARNET_SCAN_REJECT || !w || !h || w != plane_w || h != plane_h) return 0;
    if ((dst_pitch & 3u) != 0u || (uint64_t)dst_pitch < (uint64_t)w * 4u) return 0;
    if (action == GARNET_SCAN_RAW_COPY)
        return src_bpr == dst_pitch && alloc >= (uint64_t)src_bpr * (uint64_t)h;
    const uint64_t bpp = (uint64_t)garnet_scan_action_src_bpp(action);
    if (bpp == 0u || (src_bpr & 3u) != 0u || (uint64_t)src_bpr < (uint64_t)w * bpp) return 0;
    return alloc >= (uint64_t)src_bpr * (uint64_t)h;
}

static inline int garnet_hdr_ref_white_valid(float nits) {
    return nits >= GARNET_HDR_REF_WHITE_MIN_NITS && nits <= GARNET_HDR_REF_WHITE_MAX_NITS;
}

/* Metal MTLPixelFormat numeric constants for scanout pixel-format validation. */
#define GARNET_MTL_PF_BGRA8_UNORM      80u
#define GARNET_MTL_PF_BGRA8_UNORM_SRGB 81u
#define GARNET_MTL_PF_BGR10A2_UNORM    94u
#define GARNET_MTL_PF_RGBA16_FLOAT     115u
#define GARNET_MTL_PF_BGRA10_XR        552u
#define GARNET_MTL_PF_BGRA10_XR_SRGB   553u
#define GARNET_MTL_PF_BGR10_XR         554u
#define GARNET_MTL_PF_BGR10_XR_SRGB    555u

/* Shared fail-closed check verifying that a Metal texture or vsCache entry pixel format
 * matches the IOSurface fourcc before any raw copy, buffer-compute, or vsCache VRAM copy. */
static inline int garnet_scan_mtl_fmt_matches_fourcc(uint32_t fourcc, uint32_t mtl_fmt) {
    switch (fourcc) {
    case RDNA4S_FOURCC_BGRA:
        return mtl_fmt == GARNET_MTL_PF_BGRA8_UNORM ||
               mtl_fmt == GARNET_MTL_PF_BGRA8_UNORM_SRGB;
    case RDNA4S_FOURCC_L10R:
        return mtl_fmt == GARNET_MTL_PF_BGR10A2_UNORM;
    case RDNA4S_FOURCC_RGHA:
        return mtl_fmt == GARNET_MTL_PF_RGBA16_FLOAT;
    case RDNA4S_FOURCC_W30R:
        return mtl_fmt == GARNET_MTL_PF_BGR10_XR ||
               mtl_fmt == GARNET_MTL_PF_BGR10_XR_SRGB ||
               mtl_fmt == GARNET_MTL_PF_BGRA10_XR ||
               mtl_fmt == GARNET_MTL_PF_BGRA10_XR_SRGB;
    default:
        return 0;
    }
}

/* Fail-closed in-CB texture check: requires both identity swizzle and matching Metal
 * pixel format across raw copy, image compute, and buffer-compute fallback paths. */
static inline int garnet_scan_in_cb_tex_valid(uint32_t fourcc, uint32_t mtl_fmt, int swz_ident) {
    return swz_ident && garnet_scan_mtl_fmt_matches_fourcc(fourcc, mtl_fmt);
}

static inline float garnet_hdr_sanitize_ref_white(float nits) {
    return garnet_hdr_ref_white_valid(nits) ? nits : GARNET_HDR_REF_WHITE_DEFAULT_NITS;
}

/* Linear RGB primaries conversion to ITU-R BT.2020 (all D65 white point: row sums = 1.0). */
static inline int garnet_hdr_primaries_matrix(garnet_colorspace_t cs, float m[3][4]) {
    memset(m, 0, sizeof(float) * 12u);
    if (cs == GARNET_CS_EXT_LINEAR_SRGB || cs == GARNET_CS_EXT_SRGB || cs == GARNET_CS_SDR) {
        m[0][0] = 0.627403896f; m[0][1] = 0.329283038f; m[0][2] = 0.043313066f;
        m[1][0] = 0.069097289f; m[1][1] = 0.919540395f; m[1][2] = 0.011362316f;
        m[2][0] = 0.016391439f; m[2][1] = 0.088013308f; m[2][2] = 0.895595253f;
        return 1;
    }
    if (cs == GARNET_CS_EXT_LINEAR_DISPLAY_P3) {
        m[0][0] =  0.753833034f; m[0][1] = 0.198597369f; m[0][2] = 0.047569597f;
        m[1][0] =  0.045743849f; m[1][1] = 0.941777220f; m[1][2] = 0.012478931f;
        m[2][0] = -0.001210340f; m[2][1] = 0.017601717f; m[2][2] = 0.983608623f;
        return 1;
    }
    if (cs == GARNET_CS_EXT_LINEAR_ITUR_2020) {
        m[0][0] = 1.0f;
        m[1][1] = 1.0f;
        m[2][2] = 1.0f;
        return 1;
    }
    return 0;
}

/* Extended IEC 61966-2-1 sRGB EOTF (gamma -> linear Rec.709, odd-symmetric for wide gamut). */
static inline float garnet_srgb_eotf(float v) {
    if (isnan(v)) return 0.0f;
    const double a = fabs((double)v);
    double lin = 0.0;
    if (a <= 0.04045) {
        lin = a / 12.92;
    } else {
        double base = (a + 0.055) / 1.055;
        if (base > 1e6) base = 1e6;
        lin = pow(base, 2.4);
    }
    return v < 0.0f ? (float)(-lin) : (float)lin;
}

/* IEC 61966-2-1 sRGB OETF (linear [0, 1] -> gamma [0, 1]). */
static inline float garnet_srgb_oetf(float v) {
    if (!(v > 0.0f)) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    const double c = (double)v;
    const double e = (c <= 0.0031308) ? (c * 12.92) : (1.055 * pow(c, 1.0 / 2.4) - 0.055);
    if (e <= 0.0) return 0.0f;
    if (e >= 1.0) return 1.0f;
    return (float)e;
}

/* SMPTE ST.2084 inverse EOTF (nits -> [0, 1]), clamping [0, 10000] nits with no tone-mapping. */
static inline float garnet_pq_encode_nits(float nits) {
    if (!(nits > 0.0f)) return 0.0f;
    if (nits >= GARNET_HDR_PQ_MAX_NITS) return 1.0f;
    const double m1 = 2610.0 / 16384.0;
    const double m2 = (2523.0 / 4096.0) * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = (2413.0 / 4096.0) * 32.0;
    const double c3 = (2392.0 / 4096.0) * 32.0;
    const double y = (double)nits / 10000.0;
    const double ym1 = pow(y, m1);
    const double e = pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
    if (e <= 0.0) return 0.0f;
    if (e >= 1.0) return 1.0f;
    return (float)e;
}

static inline uint32_t garnet_pq_quant10(float pq) {
    if (!(pq > 0.0f)) return 0u;
    if (pq >= 1.0f) return 1023u;
    const uint32_t q = (uint32_t)(pq * 1023.0f + 0.5f);
    return q > 1023u ? 1023u : q;
}

/* 'w30r' (kCVPixelFormatType_30RGBLEPackedWideGamut): range [384..895] -> [0.0..1.0], divisor 511. */
static inline void garnet_hdr_decode_w30r(uint32_t px, float rgb[3]) {
    const uint32_t r10 = (px >> 20) & 0x3FFu;
    const uint32_t g10 = (px >> 10) & 0x3FFu;
    const uint32_t b10 =  px        & 0x3FFu;
    rgb[0] = ((float)r10 - 384.0f) / 511.0f;
    rgb[1] = ((float)g10 - 384.0f) / 511.0f;
    rgb[2] = ((float)b10 - 384.0f) / 511.0f;
}

static inline void garnet_hdr_decode_l10r(uint32_t px, float rgb[3]) {
    const uint32_t r10 = (px >> 20) & 0x3FFu;
    const uint32_t g10 = (px >> 10) & 0x3FFu;
    const uint32_t b10 =  px        & 0x3FFu;
    rgb[0] = (float)r10 / 1023.0f;
    rgb[1] = (float)g10 / 1023.0f;
    rgb[2] = (float)b10 / 1023.0f;
}

static inline float garnet_hdr_f16_to_f32(uint16_t h) {
    const uint32_t sign = (uint32_t)(h >> 15) << 31;
    const uint32_t exp = (uint32_t)((h >> 10) & 0x1Fu);
    const uint32_t mant = (uint32_t)(h & 0x3FFu);
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            uint32_t m = mant;
            int32_t e = -14;
            while ((m & 0x400u) == 0u) { m <<= 1; e--; }
            m &= 0x3FFu;
            bits = sign | ((uint32_t)(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        bits = sign | (0xFFu << 23) | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    memcpy(&out, &bits, sizeof out);
    return out;
}

static inline uint16_t garnet_hdr_f32_to_f16(float f) {
    uint32_t bits = 0u;
    memcpy(&bits, &f, sizeof bits);
    const uint16_t sign = (uint16_t)((bits >> 16) & 0x8000u);
    const int32_t exp = (int32_t)((bits >> 23) & 0xFFu) - 127;
    const uint32_t mant = bits & 0x7FFFFFu;
    if (exp == 128)
        return (uint16_t)(sign | 0x7C00u | (mant ? (uint16_t)((mant >> 13) | 1u) : 0u));
    if (exp > 15)
        return (uint16_t)(sign | 0x7C00u);
    if (exp < -14) {
        if (exp < -24) return sign;
        const uint32_t m = mant | 0x800000u;
        const uint32_t shift = (uint32_t)(-14 - exp) + 13u;
        const uint32_t half = 1u << (shift - 1u);
        const uint32_t rem = m & ((1u << shift) - 1u);
        uint32_t res = m >> shift;
        if (rem > half || (rem == half && (res & 1u))) res++;
        return (uint16_t)(sign | res);
    }
    uint32_t res = ((uint32_t)(exp + 15) << 10) | (mant >> 13);
    const uint32_t rem = mant & 0x1FFFu;
    if (rem > 0x1000u || (rem == 0x1000u && (res & 1u))) res++;
    return (uint16_t)(sign | res);
}

static inline uint32_t garnet_hdr_encode_argb2101010_pixel(float r, float g, float b,
                                                           garnet_colorspace_t cs,
                                                           float ref_white_nits) {
    float mat[3][4];
    if (!garnet_hdr_primaries_matrix(cs, mat)) return 0xC0000000u;
    if (garnet_hdr_cs_is_srgb_gamma(cs)) {
        r = garnet_srgb_eotf(r);
        g = garnet_srgb_eotf(g);
        b = garnet_srgb_eotf(b);
    }
    const float rw = garnet_hdr_sanitize_ref_white(ref_white_nits);
    const float r2020 = mat[0][0] * r + mat[0][1] * g + mat[0][2] * b;
    const float g2020 = mat[1][0] * r + mat[1][1] * g + mat[1][2] * b;
    const float b2020 = mat[2][0] * r + mat[2][1] * g + mat[2][2] * b;
    const uint32_t r10 = garnet_pq_quant10(garnet_pq_encode_nits(r2020 * rw));
    const uint32_t g10 = garnet_pq_quant10(garnet_pq_encode_nits(g2020 * rw));
    const uint32_t b10 = garnet_pq_quant10(garnet_pq_encode_nits(b2020 * rw));
    return (3u << 30) | (r10 << 20) | (g10 << 10) | b10;
}

static inline uint32_t garnet_sdr_encode_argb2101010_pixel(float r, float g, float b,
                                                           garnet_colorspace_t cs) {
    if (garnet_hdr_cs_is_ext_linear(cs)) {
        r = garnet_srgb_oetf(r);
        g = garnet_srgb_oetf(g);
        b = garnet_srgb_oetf(b);
    }
    const uint32_t r10 = garnet_pq_quant10(r);
    const uint32_t g10 = garnet_pq_quant10(g);
    const uint32_t b10 = garnet_pq_quant10(b);
    return (3u << 30) | (r10 << 20) | (g10 << 10) | b10;
}

static inline uint32_t garnet_sdr_w30r_to_l10r_pixel(uint32_t px, garnet_colorspace_t cs) {
    float rgb[3];
    garnet_hdr_decode_w30r(px, rgb);
    return garnet_sdr_encode_argb2101010_pixel(rgb[0], rgb[1], rgb[2], cs);
}

static inline uint32_t garnet_sdr_fp16_to_l10r_pixel(uint16_t r, uint16_t g, uint16_t b,
                                                     garnet_colorspace_t cs) {
    return garnet_sdr_encode_argb2101010_pixel(
        garnet_hdr_f16_to_f32(r), garnet_hdr_f16_to_f32(g), garnet_hdr_f16_to_f32(b), cs);
}

/* Pure integer SDR BGRA8 -> ARGB2101010 bit-expansion matching native_disp_pure.h. */
static inline uint32_t garnet_bgra8_to_l10r_pixel(uint32_t px) {
    const uint32_t a2  = (px >> 30u) & 3u;
    const uint32_t r8  = (px >> 16u) & 0xFFu;
    const uint32_t g8  = (px >> 8u)  & 0xFFu;
    const uint32_t b8  =  px         & 0xFFu;
    const uint32_t r10 = (r8 << 2u) | (r8 >> 6u);
    const uint32_t g10 = (g8 << 2u) | (g8 >> 6u);
    const uint32_t b10 = (b8 << 2u) | (b8 >> 6u);
    return (a2 << 30u) | (r10 << 20u) | (g10 << 10u) | b10;
}

/* Centered 4x4 ordered Bayer threshold in [1/32 .. 31/32], matching SPIR-V bit-ops. */
static inline float garnet_hdr_bayer4x4_01(uint32_t x, uint32_t y) {
    const uint32_t y0 = y & 1u;
    const uint32_t xy0 = (x ^ y) & 1u;
    const uint32_t x1 = x >> 1u;
    const uint32_t y1 = y >> 1u;
    const uint32_t b = (xy0 << 3u) | (y0 << 2u) | (((x1 ^ y1) & 1u) << 1u) | (y1 & 1u);
    return ((float)b + 0.5f) / 16.0f;
}

/* HDR-active BGRA8 fallback debanding with 4x4 ordered Bayer dithering (0->0, 255->1023). */
static inline uint32_t garnet_bgra8_to_l10r_hdr_dither_ch(uint32_t c8, float b01) {
    if (c8 == 0u) return 0u;
    if (c8 >= 255u) return 1023u;
    const float inv8 = 1023.0f / 255.0f;
    const float v = (float)c8 * inv8 + (b01 - 0.5f) * inv8 + 0.5f;
    if (v <= 0.0f) return 0u;
    if (v >= 1023.0f) return 1023u;
    return (uint32_t)v;
}

static inline uint32_t garnet_bgra8_to_l10r_hdr_dither_pixel(uint32_t px, uint32_t x, uint32_t y) {
    const float b01 = garnet_hdr_bayer4x4_01(x, y);
    const uint32_t a2  = (px >> 30u) & 3u;
    const uint32_t r10 = garnet_bgra8_to_l10r_hdr_dither_ch((px >> 16u) & 0xFFu, b01);
    const uint32_t g10 = garnet_bgra8_to_l10r_hdr_dither_ch((px >> 8u)  & 0xFFu, b01);
    const uint32_t b10 = garnet_bgra8_to_l10r_hdr_dither_ch( px         & 0xFFu, b01);
    return (a2 << 30u) | (r10 << 20u) | (g10 << 10u) | b10;
}

static inline int garnet_hdr_pq_fill_pc_ex(garnet_hdr_pq_pc_t *pc, garnet_scan_action_t action,
                                           garnet_colorspace_t cs, uint32_t width, uint32_t height,
                                           uint32_t src_pitch_bytes, uint32_t dst_pitch_bytes,
                                           uint32_t src_offset_bytes, float ref_white_nits,
                                           uint32_t hdr_active) {
    memset(pc, 0, sizeof *pc);
    if (!garnet_scan_action_uses_compute(action) || !width || !height)
        return 0;
    const uint64_t src_bpp = (uint64_t)garnet_scan_action_src_bpp(action);
    if (src_bpp == 0u || (src_pitch_bytes & 3u) != 0u ||
        (dst_pitch_bytes & 3u) != 0u || (src_offset_bytes & 3u) != 0u)
        return 0;
    if ((uint64_t)src_pitch_bytes < (uint64_t)width * src_bpp ||
        (uint64_t)dst_pitch_bytes < (uint64_t)width * 4u)
        return 0;
    if (action == GARNET_SCAN_BGRA_TO_L10R ||
        action == GARNET_SCAN_COMPUTE_SDR_FP16 ||
        action == GARNET_SCAN_COMPUTE_SDR_W30R ||
        action == GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8) {
        uint32_t mode = hdr_active
            ? GARNET_HDR_PQ_MODE_BGRA8_TO_L10R_HDR
            : GARNET_HDR_PQ_MODE_BGRA8_TO_L10R;
        if (action == GARNET_SCAN_COMPUTE_SDR_FP16) {
            mode = garnet_hdr_cs_is_ext_linear(cs)
                ? GARNET_HDR_PQ_MODE_SDR_LIN_FP16
                : GARNET_HDR_PQ_MODE_SDR_FP16;
        } else if (action == GARNET_SCAN_COMPUTE_SDR_W30R) {
            mode = garnet_hdr_cs_is_ext_linear(cs)
                ? GARNET_HDR_PQ_MODE_SDR_LIN_W30R
                : GARNET_HDR_PQ_MODE_SDR_W30R;
        } else if (action == GARNET_SCAN_COMPUTE_SDR_FP16_BGRA8) {
            mode = garnet_hdr_cs_is_ext_linear(cs)
                ? GARNET_HDR_PQ_MODE_SDR_LIN_FP16_BGRA8
                : GARNET_HDR_PQ_MODE_SDR_FP16_BGRA8;
        }
        pc->width = width;
        pc->height = height;
        pc->srcPitchBytes = src_pitch_bytes;
        pc->dstPitchBytes = dst_pitch_bytes;
        pc->mode = mode;
        pc->refWhiteNits = 0.0f;
        pc->srcOffsetBytes = src_offset_bytes;
        pc->reserved = 0u;
        return 1;
    }
    const int want_srgb_eotf = (action == GARNET_SCAN_COMPUTE_SRGB_PQ_FP16 ||
                                action == GARNET_SCAN_COMPUTE_SRGB_PQ_W30R ||
                                action == GARNET_SCAN_COMPUTE_SRGB_PQ_L10R);
    if (want_srgb_eotf ? !garnet_hdr_cs_is_srgb_gamma(cs) : !garnet_hdr_cs_is_ext_linear(cs))
        return 0;
    float mat[3][4];
    if (!garnet_hdr_primaries_matrix(cs, mat)) return 0;
    uint32_t mode = GARNET_HDR_PQ_MODE_FP16;
    if (action == GARNET_SCAN_COMPUTE_PQ_W30R)           mode = GARNET_HDR_PQ_MODE_W30R;
    else if (action == GARNET_SCAN_COMPUTE_SRGB_PQ_FP16) mode = GARNET_HDR_PQ_MODE_SRGB_PQ_FP16;
    else if (action == GARNET_SCAN_COMPUTE_SRGB_PQ_W30R) mode = GARNET_HDR_PQ_MODE_SRGB_PQ_W30R;
    else if (action == GARNET_SCAN_COMPUTE_SRGB_PQ_L10R) mode = GARNET_HDR_PQ_MODE_SRGB_PQ_L10R;
    pc->width = width;
    pc->height = height;
    pc->srcPitchBytes = src_pitch_bytes;
    pc->dstPitchBytes = dst_pitch_bytes;
    pc->mode = mode;
    pc->refWhiteNits = garnet_hdr_sanitize_ref_white(ref_white_nits);
    pc->srcOffsetBytes = src_offset_bytes;
    pc->reserved = 0u;
    memcpy(pc->matRow0, mat[0], sizeof pc->matRow0);
    memcpy(pc->matRow1, mat[1], sizeof pc->matRow1);
    memcpy(pc->matRow2, mat[2], sizeof pc->matRow2);
    return 1;
}

static inline int garnet_hdr_pq_fill_pc(garnet_hdr_pq_pc_t *pc, garnet_scan_action_t action,
                                        garnet_colorspace_t cs, uint32_t width, uint32_t height,
                                        uint32_t src_pitch_bytes, uint32_t dst_pitch_bytes,
                                        uint32_t src_offset_bytes, float ref_white_nits) {
    return garnet_hdr_pq_fill_pc_ex(pc, action, cs, width, height,
                                    src_pitch_bytes, dst_pitch_bytes,
                                    src_offset_bytes, ref_white_nits, 0u);
}

static inline void garnet_scan_health_reset(garnet_scan_health_t *h) {
    if (!h) return;
    memset(h, 0, sizeof *h);
}

static inline int garnet_scan_health_can_acquire(const garnet_scan_health_t *h, uint64_t now_ns) {
    if (!h || h->releasing) return 0;
    if (h->reacquire_after_ns != 0ull && now_ns < h->reacquire_after_ns) return 0;
    return 1;
}

static inline void garnet_scan_health_on_acquire(garnet_scan_health_t *h) {
    if (!h) return;
    h->consec_rejects = 0u;
    h->last_present_ok = 0u;
    h->releasing = 0u;
    h->dual_same_geom = 0u;
    h->in_cb_reject_cnt = 0u;
    h->unhealthy_ticks = 0u;
    h->reacquire_after_ns = 0ull;
}

static inline void garnet_scan_health_on_present_ok(garnet_scan_health_t *h) {
    if (!h) return;
    h->consec_rejects = 0u;
    h->last_present_ok = 1u;
    h->in_cb_reject_cnt = 0u;
    h->unhealthy_ticks = 0u;
}

static inline void garnet_scan_health_set_dual_active(garnet_scan_health_t *h, int dual_active) {
    if (!h) return;
    h->dual_active = dual_active ? 1u : 0u;
}

/* Identifies secondary-display surfaces when dual-display is active with distinct geometry
 * so Display 1 activity never poisons Display 0's consec_rejects or keepalive state. */
static inline int garnet_scan_health_is_secondary_surface(const garnet_scan_health_t *h,
                                                          uint32_t surf_w, uint32_t surf_h,
                                                          uint32_t plane_w, uint32_t plane_h) {
    if (!h || !h->dual_active || plane_w == 0u || plane_h == 0u) return 0;
    return (surf_w != plane_w || surf_h != plane_h) ? 1 : 0;
}

/* Records a rejected frame while HUBP0 is acquired; returns 1 once the release threshold is reached. */
static inline int garnet_scan_health_note_reject(garnet_scan_health_t *h) {
    if (!h) return 0;
    if (h->consec_rejects < UINT32_MAX) h->consec_rejects++;
    return h->consec_rejects >= GARNET_SCAN_MAX_CONSEC_REJECTS ? 1 : 0;
}

/* Records a reject from record_in_cb and remembers sid so the matching retire-time
 * try_present for the same frame does not double-count consec_rejects. */
static inline int garnet_scan_health_note_in_cb_reject(garnet_scan_health_t *h, uint32_t sid) {
    if (!h) return 0;
    if (h->in_cb_reject_cnt < GARNET_SCAN_IN_CB_REJECT_CAP) {
        h->in_cb_reject_sids[h->in_cb_reject_cnt++] = sid;
    } else {
        for (uint32_t i = 1u; i < GARNET_SCAN_IN_CB_REJECT_CAP; ++i)
            h->in_cb_reject_sids[i - 1u] = h->in_cb_reject_sids[i];
        h->in_cb_reject_sids[GARNET_SCAN_IN_CB_REJECT_CAP - 1u] = sid;
    }
    return garnet_scan_health_note_reject(h);
}

/* Consumes a matching pending in-CB reject for sid without double-counting; otherwise
 * counts the retire-time try_present reject normally. */
static inline int garnet_scan_health_note_try_present_reject(garnet_scan_health_t *h, uint32_t sid) {
    if (!h) return 0;
    for (uint32_t i = 0u; i < (uint32_t)h->in_cb_reject_cnt; ++i) {
        if (h->in_cb_reject_sids[i] == sid) {
            for (uint32_t j = i + 1u; j < (uint32_t)h->in_cb_reject_cnt; ++j)
                h->in_cb_reject_sids[j - 1u] = h->in_cb_reject_sids[j];
            h->in_cb_reject_cnt--;
            return 0;
        }
    }
    return garnet_scan_health_note_reject(h);
}

static inline void garnet_scan_health_begin_release(garnet_scan_health_t *h) {
    if (!h) return;
    h->releasing = 1u;
}

static inline void garnet_scan_health_on_release(garnet_scan_health_t *h,
                                                 uint64_t now_ns, uint64_t cooldown_ns) {
    if (!h) return;
    h->consec_rejects = 0u;
    h->last_present_ok = 0u;
    h->releasing = 0u;
    h->in_cb_reject_cnt = 0u;
    h->unhealthy_ticks = 0u;
    h->reacquire_after_ns = cooldown_ns ? (now_ns + cooldown_ns) : 0ull;
}

static inline void garnet_scan_health_note_dual_same_geom(garnet_scan_health_t *h,
                                                          uint64_t now_ns, uint64_t cooldown_ns) {
    if (!h) return;
    h->dual_same_geom = 1u;
    h->consec_rejects = 0u;
    h->last_present_ok = 0u;
    h->releasing = 0u;
    h->in_cb_reject_cnt = 0u;
    h->unhealthy_ticks = 0u;
    h->reacquire_after_ns = cooldown_ns ? (now_ns + cooldown_ns) : 0ull;
}

/* Keepalive stays active across legitimate static idle once a frame presented cleanly,
 * and stops immediately when any reject is pending, scanout is releasing, or dual-same-geom is active. */
static inline int garnet_scan_health_allow_keepalive(const garnet_scan_health_t *h) {
    if (!h) return 0;
    return !h->releasing && !h->dual_same_geom &&
           h->consec_rejects == 0u && h->last_present_ok != 0u;
}

/* Called on the 1 Hz keepalive tick while HUBP0 is acquired. When keepalive is suppressed
 * (1..2 unresolved rejects or zero successful presents after acquire), releases HUBP0 cleanly
 * after GARNET_SCAN_MAX_UNHEALTHY_TICKS (~2 s) instead of letting HUBP0 freeze for 5 s until
 * the kernel kIdleNs watchdog trips and permanently forces GM_SCANOUT_OFF. */
static inline int garnet_scan_health_note_unhealthy_tick(garnet_scan_health_t *h) {
    if (!h || h->releasing || h->dual_same_geom) return 0;
    if (garnet_scan_health_allow_keepalive(h)) {
        h->unhealthy_ticks = 0u;
        return 0;
    }
    if (h->unhealthy_ticks < UINT8_MAX) h->unhealthy_ticks++;
    return h->unhealthy_ticks >= GARNET_SCAN_MAX_UNHEALTHY_TICKS ? 1 : 0;
}

/* True when a live HUBP pixel format change is observed while HUBP0 is ACTIVE,
 * requiring slot release + re-registration rather than mutating live_fmt in place. */
static inline int garnet_scan_live_fmt_needs_rebind(int scanout_active,
                                                    uint32_t old_fmt,
                                                    uint32_t new_fmt) {
    return (scanout_active && old_fmt != new_fmt) ? 1 : 0;
}

/* Applies equally to HDR10 and SDR 10-bit so a transient native 10-bit frame never
 * permanently blocks subsequent 'BGRA' frames after 250 ms of absence. */
static inline int garnet_scan_should_unlatch_l10r(uint64_t now_ns, uint64_t last_l10r_ns,
                                                  uint64_t absence_ns) {
    if (last_l10r_ns == 0ull) return 1;
    if (now_ns < last_l10r_ns) return 0;
    return (now_ns - last_l10r_ns) >= absence_ns ? 1 : 0;
}

/* Returns 0 only for surfaces eligible for Display 0's active scanout plane; Display 1
 * and ineligible/releasing surfaces return 1 so DisplayPipe receives fresh DRAM contents. */
static inline int garnet_scan_surface_needs_vs_flush(int scanout_active,
                                                     const garnet_scan_health_t *h,
                                                     garnet_scan_action_t action,
                                                     int surf_geom_ok) {
    if (!scanout_active || !h || h->releasing || h->dual_same_geom || h->consec_rejects != 0u)
        return 1;
    return (action != GARNET_SCAN_REJECT && surf_geom_ok) ? 0 : 1;
}

static inline void garnet_hdr_pq_dispatch_groups(uint32_t width, uint32_t height,
                                                 uint32_t *gx, uint32_t *gy) {
    *gx = width ? ((width + GARNET_HDR_PQ_LOCAL_SIZE_X - 1u) / GARNET_HDR_PQ_LOCAL_SIZE_X) : 0u;
    *gy = height ? ((height + GARNET_HDR_PQ_LOCAL_SIZE_Y - 1u) / GARNET_HDR_PQ_LOCAL_SIZE_Y) : 0u;
}

/* Pre-assembled SPIR-V 1.5 compute shader (validated with spirv-val --target-env vulkan1.2 and vulkan1.3).
 * Bindings: set 0 binding 0 = uint[] source buffer (RGhA, w30r, l10r, or BGRA),
 *           set 0 binding 1 = uint[] destination ARGB2101010 VRAM scanout slot (in-place safe).
 * Modes 0..9: linear PQ, BGRA8->L10R, extended sRGB EOTF->PQ, and SDR10 clamp/OETF.
 * Push constants: garnet_hdr_pq_pc_t (80 B). Local workgroup size: 8x8x1.
 */
static const uint32_t garnet_hdr_pq_comp_spv[] = {
    0x07230203u, 0x00010500u, 0x00070000u, 0x00000165u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0009000fu, 0x00000005u, 0x00000002u, 0x6e69616du, 0x00000000u, 0x00000003u, 0x00000004u, 0x00000005u,
    0x00000006u, 0x00060010u, 0x00000002u, 0x00000011u, 0x00000008u, 0x00000008u, 0x00000001u, 0x00040047u,
    0x00000003u, 0x0000000bu, 0x0000001cu, 0x00040047u, 0x00000007u, 0x0000000bu, 0x00000019u, 0x00030047u,
    0x00000008u, 0x00000002u, 0x00050048u, 0x00000008u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u,
    0x00000008u, 0x00000001u, 0x00000023u, 0x00000004u, 0x00050048u, 0x00000008u, 0x00000002u, 0x00000023u,
    0x00000008u, 0x00050048u, 0x00000008u, 0x00000003u, 0x00000023u, 0x0000000cu, 0x00050048u, 0x00000008u,
    0x00000004u, 0x00000023u, 0x00000010u, 0x00050048u, 0x00000008u, 0x00000005u, 0x00000023u, 0x00000014u,
    0x00050048u, 0x00000008u, 0x00000006u, 0x00000023u, 0x00000018u, 0x00050048u, 0x00000008u, 0x00000007u,
    0x00000023u, 0x0000001cu, 0x00050048u, 0x00000008u, 0x00000008u, 0x00000023u, 0x00000020u, 0x00050048u,
    0x00000008u, 0x00000009u, 0x00000023u, 0x00000030u, 0x00050048u, 0x00000008u, 0x0000000au, 0x00000023u,
    0x00000040u, 0x00040047u, 0x00000009u, 0x00000006u, 0x00000004u, 0x00030047u, 0x0000000au, 0x00000002u,
    0x00050048u, 0x0000000au, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000005u, 0x00000022u,
    0x00000000u, 0x00040047u, 0x00000005u, 0x00000021u, 0x00000000u, 0x00040047u, 0x00000006u, 0x00000022u,
    0x00000000u, 0x00040047u, 0x00000006u, 0x00000021u, 0x00000001u, 0x00020013u, 0x0000000bu, 0x00030021u,
    0x0000000cu, 0x0000000bu, 0x00020014u, 0x0000000du, 0x00040017u, 0x0000000eu, 0x0000000du, 0x00000003u,
    0x00040015u, 0x0000000fu, 0x00000020u, 0x00000000u, 0x00040017u, 0x00000010u, 0x0000000fu, 0x00000003u,
    0x00040015u, 0x00000011u, 0x00000020u, 0x00000001u, 0x00030016u, 0x00000012u, 0x00000020u, 0x00040017u,
    0x00000013u, 0x00000012u, 0x00000002u, 0x00040017u, 0x00000014u, 0x00000012u, 0x00000003u, 0x00040017u,
    0x00000015u, 0x00000012u, 0x00000004u, 0x000d001eu, 0x00000008u, 0x0000000fu, 0x0000000fu, 0x0000000fu,
    0x0000000fu, 0x0000000fu, 0x00000012u, 0x0000000fu, 0x0000000fu, 0x00000015u, 0x00000015u, 0x00000015u,
    0x0003001du, 0x00000009u, 0x0000000fu, 0x0003001eu, 0x0000000au, 0x00000009u, 0x00040020u, 0x00000016u,
    0x00000001u, 0x00000010u, 0x00040020u, 0x00000017u, 0x00000001u, 0x0000000fu, 0x00040020u, 0x00000018u,
    0x00000009u, 0x00000008u, 0x00040020u, 0x00000019u, 0x00000009u, 0x0000000fu, 0x00040020u, 0x0000001au,
    0x00000009u, 0x00000012u, 0x00040020u, 0x0000001bu, 0x00000009u, 0x00000015u, 0x00040020u, 0x0000001cu,
    0x0000000cu, 0x0000000au, 0x00040020u, 0x0000001du, 0x0000000cu, 0x0000000fu, 0x0004003bu, 0x00000016u,
    0x00000003u, 0x00000001u, 0x0004003bu, 0x00000018u, 0x00000004u, 0x00000009u, 0x0004003bu, 0x0000001cu,
    0x00000005u, 0x0000000cu, 0x0004003bu, 0x0000001cu, 0x00000006u, 0x0000000cu, 0x0004002bu, 0x00000011u,
    0x0000001eu, 0x00000000u, 0x0004002bu, 0x00000011u, 0x0000001fu, 0x00000001u, 0x0004002bu, 0x00000011u,
    0x00000020u, 0x00000002u, 0x0004002bu, 0x00000011u, 0x00000021u, 0x00000003u, 0x0004002bu, 0x00000011u,
    0x00000022u, 0x00000004u, 0x0004002bu, 0x00000011u, 0x00000023u, 0x00000005u, 0x0004002bu, 0x00000011u,
    0x00000024u, 0x00000006u, 0x0004002bu, 0x00000011u, 0x00000025u, 0x00000008u, 0x0004002bu, 0x00000011u,
    0x00000026u, 0x00000009u, 0x0004002bu, 0x00000011u, 0x00000027u, 0x0000000au, 0x0004002bu, 0x0000000fu,
    0x00000028u, 0x00000000u, 0x0004002bu, 0x0000000fu, 0x00000029u, 0x00000001u, 0x0004002bu, 0x0000000fu,
    0x0000002au, 0x00000002u, 0x0004002bu, 0x0000000fu, 0x0000002bu, 0x00000003u, 0x0004002bu, 0x0000000fu,
    0x0000002cu, 0x00000004u, 0x0004002bu, 0x0000000fu, 0x0000002du, 0x00000005u, 0x0004002bu, 0x0000000fu,
    0x0000002eu, 0x00000006u, 0x0004002bu, 0x0000000fu, 0x0000002fu, 0x00000008u, 0x0004002bu, 0x0000000fu,
    0x00000030u, 0x00000009u, 0x0004002bu, 0x0000000fu, 0x00000031u, 0x0000000au, 0x0004002bu, 0x0000000fu,
    0x00000032u, 0x00000010u, 0x0004002bu, 0x0000000fu, 0x00000033u, 0x00000014u, 0x0004002bu, 0x0000000fu,
    0x00000034u, 0x0000001eu, 0x0004002bu, 0x0000000fu, 0x00000035u, 0x000000ffu, 0x0004002bu, 0x0000000fu,
    0x00000036u, 0x000003ffu, 0x0004002bu, 0x0000000fu, 0x00000037u, 0xc0000000u, 0x0004002bu, 0x0000000fu,
    0x00000038u, 0x0000000bu, 0x0004002bu, 0x0000000fu, 0x00000039u, 0x0000000cu, 0x0004002bu, 0x0000000fu,
    0x0000003au, 0xff000000u, 0x0006002cu, 0x00000010u, 0x0000003bu, 0x00000036u, 0x00000036u, 0x00000036u,
    0x0006002cu, 0x00000010u, 0x00000007u, 0x0000002fu, 0x0000002fu, 0x00000029u, 0x0004002bu, 0x00000012u,
    0x0000003cu, 0x00000000u, 0x0004002bu, 0x00000012u, 0x0000003du, 0x3f800000u, 0x0004002bu, 0x00000012u,
    0x0000003eu, 0x3f000000u, 0x0004002bu, 0x00000012u, 0x0000003fu, 0x43c00000u, 0x0004002bu, 0x00000012u,
    0x00000040u, 0x43ff8000u, 0x0004002bu, 0x00000012u, 0x00000041u, 0x437f0000u, 0x0004002bu, 0x00000012u,
    0x00000042u, 0x447fc000u, 0x0004002bu, 0x00000012u, 0x00000043u, 0x461c4000u, 0x0004002bu, 0x00000012u,
    0x00000044u, 0x38d1b717u, 0x0004002bu, 0x00000012u, 0x00000045u, 0x0da24260u, 0x0004002bu, 0x00000012u,
    0x00000046u, 0x49742400u, 0x0004002bu, 0x00000012u, 0x00000047u, 0x3e232000u, 0x0004002bu, 0x00000012u,
    0x00000048u, 0x429db000u, 0x0004002bu, 0x00000012u, 0x00000049u, 0x3f560000u, 0x0004002bu, 0x00000012u,
    0x0000004au, 0x4196d000u, 0x0004002bu, 0x00000012u, 0x0000004bu, 0x41958000u, 0x0004002bu, 0x00000012u,
    0x0000004cu, 0x3d25aee6u, 0x0004002bu, 0x00000012u, 0x0000004du, 0x3b4d2e1cu, 0x0004002bu, 0x00000012u,
    0x0000004eu, 0x414eb852u, 0x0004002bu, 0x00000012u, 0x0000004fu, 0x3d6147aeu, 0x0004002bu, 0x00000012u,
    0x00000050u, 0x3f870a3du, 0x0004002bu, 0x00000012u, 0x00000051u, 0x4019999au, 0x0004002bu, 0x00000012u,
    0x00000052u, 0x3ed55555u, 0x0006002cu, 0x00000014u, 0x00000053u, 0x0000003cu, 0x0000003cu, 0x0000003cu,
    0x0006002cu, 0x00000014u, 0x00000054u, 0x0000003du, 0x0000003du, 0x0000003du, 0x0006002cu, 0x00000014u,
    0x00000055u, 0x0000003eu, 0x0000003eu, 0x0000003eu, 0x0006002cu, 0x00000014u, 0x00000056u, 0x0000003fu,
    0x0000003fu, 0x0000003fu, 0x0006002cu, 0x00000014u, 0x00000057u, 0x00000040u, 0x00000040u, 0x00000040u,
    0x0006002cu, 0x00000014u, 0x00000058u, 0x00000042u, 0x00000042u, 0x00000042u, 0x0006002cu, 0x00000014u,
    0x00000059u, 0x00000043u, 0x00000043u, 0x00000043u, 0x0006002cu, 0x00000014u, 0x0000005au, 0x00000045u,
    0x00000045u, 0x00000045u, 0x0006002cu, 0x00000014u, 0x0000005bu, 0x00000046u, 0x00000046u, 0x00000046u,
    0x0006002cu, 0x00000014u, 0x0000005cu, 0x00000047u, 0x00000047u, 0x00000047u, 0x0006002cu, 0x00000014u,
    0x0000005du, 0x00000048u, 0x00000048u, 0x00000048u, 0x0006002cu, 0x00000014u, 0x0000005eu, 0x00000049u,
    0x00000049u, 0x00000049u, 0x0006002cu, 0x00000014u, 0x0000005fu, 0x0000004cu, 0x0000004cu, 0x0000004cu,
    0x0006002cu, 0x00000014u, 0x00000060u, 0x0000004du, 0x0000004du, 0x0000004du, 0x0006002cu, 0x00000014u,
    0x00000061u, 0x0000004eu, 0x0000004eu, 0x0000004eu, 0x0006002cu, 0x00000014u, 0x00000062u, 0x0000004fu,
    0x0000004fu, 0x0000004fu, 0x0006002cu, 0x00000014u, 0x00000063u, 0x00000050u, 0x00000050u, 0x00000050u,
    0x0006002cu, 0x00000014u, 0x00000064u, 0x00000051u, 0x00000051u, 0x00000051u, 0x0006002cu, 0x00000014u,
    0x00000065u, 0x00000052u, 0x00000052u, 0x00000052u, 0x0004002bu, 0x00000012u, 0x00000066u, 0x41800000u,
    0x0004002bu, 0x00000012u, 0x00000067u, 0x40806060u, 0x0006002cu, 0x00000014u, 0x00000068u, 0x0000003cu,
    0x0000003cu, 0x0000003cu, 0x0006002cu, 0x00000014u, 0x00000069u, 0x00000042u, 0x00000042u, 0x00000042u,
    0x0006002cu, 0x00000014u, 0x0000006au, 0x0000003eu, 0x0000003eu, 0x0000003eu, 0x0006002cu, 0x00000014u,
    0x0000006bu, 0x00000067u, 0x00000067u, 0x00000067u, 0x0006002cu, 0x00000010u, 0x0000006cu, 0x00000028u,
    0x00000028u, 0x00000028u, 0x0006002cu, 0x00000010u, 0x0000006du, 0x00000035u, 0x00000035u, 0x00000035u,
    0x0006002cu, 0x00000010u, 0x0000006eu, 0x00000036u, 0x00000036u, 0x00000036u, 0x00050036u, 0x0000000bu,
    0x00000002u, 0x00000000u, 0x0000000cu, 0x000200f8u, 0x0000006fu, 0x00050041u, 0x00000017u, 0x00000070u,
    0x00000003u, 0x00000028u, 0x0004003du, 0x0000000fu, 0x00000071u, 0x00000070u, 0x00050041u, 0x00000017u,
    0x00000072u, 0x00000003u, 0x00000029u, 0x0004003du, 0x0000000fu, 0x00000073u, 0x00000072u, 0x00050041u,
    0x00000019u, 0x00000074u, 0x00000004u, 0x0000001eu, 0x0004003du, 0x0000000fu, 0x00000075u, 0x00000074u,
    0x00050041u, 0x00000019u, 0x00000076u, 0x00000004u, 0x0000001fu, 0x0004003du, 0x0000000fu, 0x00000077u,
    0x00000076u, 0x000500aeu, 0x0000000du, 0x00000078u, 0x00000071u, 0x00000075u, 0x000500aeu, 0x0000000du,
    0x00000079u, 0x00000073u, 0x00000077u, 0x000500a6u, 0x0000000du, 0x0000007au, 0x00000078u, 0x00000079u,
    0x000300f7u, 0x0000007bu, 0x00000000u, 0x000400fau, 0x0000007au, 0x0000007bu, 0x0000007cu, 0x000200f8u,
    0x0000007cu, 0x00050041u, 0x00000019u, 0x0000007du, 0x00000004u, 0x00000024u, 0x0004003du, 0x0000000fu,
    0x0000007eu, 0x0000007du, 0x000500c2u, 0x0000000fu, 0x0000007fu, 0x0000007eu, 0x0000002au, 0x00050041u,
    0x00000019u, 0x00000080u, 0x00000004u, 0x00000020u, 0x0004003du, 0x0000000fu, 0x00000081u, 0x00000080u,
    0x000500c2u, 0x0000000fu, 0x00000082u, 0x00000081u, 0x0000002au, 0x00050084u, 0x0000000fu, 0x00000083u,
    0x00000073u, 0x00000082u, 0x00050080u, 0x0000000fu, 0x00000084u, 0x0000007fu, 0x00000083u, 0x00050041u,
    0x00000019u, 0x00000085u, 0x00000004u, 0x00000021u, 0x0004003du, 0x0000000fu, 0x00000086u, 0x00000085u,
    0x000500c2u, 0x0000000fu, 0x00000087u, 0x00000086u, 0x0000002au, 0x00050084u, 0x0000000fu, 0x00000088u,
    0x00000073u, 0x00000087u, 0x00050080u, 0x0000000fu, 0x00000089u, 0x00000088u, 0x00000071u, 0x00050041u,
    0x00000019u, 0x0000008au, 0x00000004u, 0x00000022u, 0x0004003du, 0x0000000fu, 0x0000008bu, 0x0000008au,
    0x000500c7u, 0x0000000fu, 0x0000008cu, 0x00000073u, 0x00000029u, 0x000500c6u, 0x0000000fu, 0x0000008du,
    0x00000071u, 0x00000073u, 0x000500c7u, 0x0000000fu, 0x0000008eu, 0x0000008du, 0x00000029u, 0x000500c2u,
    0x0000000fu, 0x0000008fu, 0x00000071u, 0x00000029u, 0x000500c2u, 0x0000000fu, 0x00000090u, 0x00000073u,
    0x00000029u, 0x000500c7u, 0x0000000fu, 0x00000091u, 0x00000090u, 0x00000029u, 0x000500c6u, 0x0000000fu,
    0x00000092u, 0x0000008fu, 0x00000090u, 0x000500c7u, 0x0000000fu, 0x00000093u, 0x00000092u, 0x00000029u,
    0x000500c4u, 0x0000000fu, 0x00000094u, 0x0000008eu, 0x0000002bu, 0x000500c4u, 0x0000000fu, 0x00000095u,
    0x0000008cu, 0x0000002au, 0x000500c4u, 0x0000000fu, 0x00000096u, 0x00000093u, 0x00000029u, 0x000500c5u,
    0x0000000fu, 0x00000097u, 0x00000094u, 0x00000095u, 0x000500c5u, 0x0000000fu, 0x00000098u, 0x00000096u,
    0x00000091u, 0x000500c5u, 0x0000000fu, 0x00000099u, 0x00000097u, 0x00000098u, 0x00040070u, 0x00000012u,
    0x0000009au, 0x00000099u, 0x00050081u, 0x00000012u, 0x0000009bu, 0x0000009au, 0x0000003eu, 0x00050088u,
    0x00000012u, 0x0000009cu, 0x0000009bu, 0x00000066u, 0x00060050u, 0x00000014u, 0x0000009du, 0x0000009cu,
    0x0000009cu, 0x0000009cu, 0x000500aau, 0x0000000du, 0x0000009eu, 0x0000008bu, 0x0000002au, 0x000500aau,
    0x0000000du, 0x0000009fu, 0x0000008bu, 0x00000031u, 0x000500a6u, 0x0000000du, 0x000000a0u, 0x0000009eu,
    0x0000009fu, 0x000300f7u, 0x000000a1u, 0x00000000u, 0x000400fau, 0x000000a0u, 0x000000a2u, 0x000000a3u,
    0x000200f8u, 0x000000a2u, 0x00050080u, 0x0000000fu, 0x000000a4u, 0x00000084u, 0x00000071u, 0x00060041u,
    0x0000001du, 0x000000a5u, 0x00000005u, 0x0000001eu, 0x000000a4u, 0x0004003du, 0x0000000fu, 0x000000a6u,
    0x000000a5u, 0x000500c2u, 0x0000000fu, 0x000000a7u, 0x000000a6u, 0x00000034u, 0x000500c7u, 0x0000000fu,
    0x000000a8u, 0x000000a7u, 0x0000002bu, 0x000500c2u, 0x0000000fu, 0x000000a9u, 0x000000a6u, 0x00000032u,
    0x000500c7u, 0x0000000fu, 0x000000aau, 0x000000a9u, 0x00000035u, 0x000500c2u, 0x0000000fu, 0x000000abu,
    0x000000a6u, 0x0000002fu, 0x000500c7u, 0x0000000fu, 0x000000acu, 0x000000abu, 0x00000035u, 0x000500c7u,
    0x0000000fu, 0x000000adu, 0x000000a6u, 0x00000035u, 0x000500c4u, 0x0000000fu, 0x000000aeu, 0x000000aau,
    0x0000002au, 0x000500c2u, 0x0000000fu, 0x000000afu, 0x000000aau, 0x0000002eu, 0x000500c5u, 0x0000000fu,
    0x000000b0u, 0x000000aeu, 0x000000afu, 0x000500c4u, 0x0000000fu, 0x000000b1u, 0x000000acu, 0x0000002au,
    0x000500c2u, 0x0000000fu, 0x000000b2u, 0x000000acu, 0x0000002eu, 0x000500c5u, 0x0000000fu, 0x000000b3u,
    0x000000b1u, 0x000000b2u, 0x000500c4u, 0x0000000fu, 0x000000b4u, 0x000000adu, 0x0000002au, 0x000500c2u,
    0x0000000fu, 0x000000b5u, 0x000000adu, 0x0000002eu, 0x000500c5u, 0x0000000fu, 0x000000b6u, 0x000000b4u,
    0x000000b5u, 0x000500c4u, 0x0000000fu, 0x000000b7u, 0x000000a8u, 0x00000034u, 0x000500c4u, 0x0000000fu,
    0x000000b8u, 0x000000b0u, 0x00000033u, 0x000500c5u, 0x0000000fu, 0x000000b9u, 0x000000b7u, 0x000000b8u,
    0x000500c4u, 0x0000000fu, 0x000000bau, 0x000000b3u, 0x00000031u, 0x000500c5u, 0x0000000fu, 0x000000bbu,
    0x000000b9u, 0x000000bau, 0x000500c5u, 0x0000000fu, 0x000000bcu, 0x000000bbu, 0x000000b6u, 0x00060050u,
    0x00000010u, 0x000000bdu, 0x000000aau, 0x000000acu, 0x000000adu, 0x00040070u, 0x00000014u, 0x000000beu,
    0x000000bdu, 0x00050085u, 0x00000014u, 0x000000bfu, 0x000000beu, 0x0000006bu, 0x00050083u, 0x00000014u,
    0x000000c0u, 0x0000009du, 0x0000006au, 0x00050085u, 0x00000014u, 0x000000c1u, 0x000000c0u, 0x0000006bu,
    0x00050081u, 0x00000014u, 0x000000c2u, 0x000000bfu, 0x000000c1u, 0x00050081u, 0x00000014u, 0x000000c3u,
    0x000000c2u, 0x0000006au, 0x0008000cu, 0x00000014u, 0x000000c4u, 0x00000001u, 0x0000002bu, 0x000000c3u,
    0x00000068u, 0x00000069u, 0x0004006du, 0x00000010u, 0x000000c5u, 0x000000c4u, 0x000500aau, 0x0000000eu,
    0x000000c6u, 0x000000bdu, 0x0000006cu, 0x000600a9u, 0x00000010u, 0x000000c7u, 0x000000c6u, 0x0000006cu,
    0x000000c5u, 0x000500aeu, 0x0000000eu, 0x000000c8u, 0x000000bdu, 0x0000006du, 0x000600a9u, 0x00000010u,
    0x000000c9u, 0x000000c8u, 0x0000006eu, 0x000000c7u, 0x00050051u, 0x0000000fu, 0x000000cau, 0x000000c9u,
    0x00000000u, 0x00050051u, 0x0000000fu, 0x000000cbu, 0x000000c9u, 0x00000001u, 0x00050051u, 0x0000000fu,
    0x000000ccu, 0x000000c9u, 0x00000002u, 0x000500c4u, 0x0000000fu, 0x000000cdu, 0x000000a8u, 0x00000034u,
    0x000500c4u, 0x0000000fu, 0x000000ceu, 0x000000cau, 0x00000033u, 0x000500c4u, 0x0000000fu, 0x000000cfu,
    0x000000cbu, 0x00000031u, 0x000500c5u, 0x0000000fu, 0x000000d0u, 0x000000cdu, 0x000000ceu, 0x000500c5u,
    0x0000000fu, 0x000000d1u, 0x000000d0u, 0x000000cfu, 0x000500c5u, 0x0000000fu, 0x000000d2u, 0x000000d1u,
    0x000000ccu, 0x000600a9u, 0x0000000fu, 0x000000d3u, 0x0000009fu, 0x000000d2u, 0x000000bcu, 0x00060041u,
    0x0000001du, 0x000000d4u, 0x00000006u, 0x0000001eu, 0x00000089u, 0x0003003eu, 0x000000d4u, 0x000000d3u,
    0x000200f9u, 0x000000a1u, 0x000200f8u, 0x000000a3u, 0x000500aau, 0x0000000du, 0x000000d5u, 0x0000008bu,
    0x00000028u, 0x000500aau, 0x0000000du, 0x000000d6u, 0x0000008bu, 0x0000002bu, 0x000500aau, 0x0000000du,
    0x000000d7u, 0x0000008bu, 0x0000002eu, 0x000500aau, 0x0000000du, 0x000000d8u, 0x0000008bu, 0x0000002fu,
    0x000500a6u, 0x0000000du, 0x000000d9u, 0x000000d5u, 0x000000d6u, 0x000500a6u, 0x0000000du, 0x000000dau,
    0x000000d7u, 0x000000d8u, 0x000500a6u, 0x0000000du, 0x000000dbu, 0x000000d9u, 0x000000dau, 0x000500aeu,
    0x0000000du, 0x000000dcu, 0x0000008bu, 0x00000038u, 0x000500a6u, 0x0000000du, 0x000000ddu, 0x000000dbu,
    0x000000dcu, 0x000300f7u, 0x000000deu, 0x00000000u, 0x000400fau, 0x000000ddu, 0x000000dfu, 0x000000e0u,
    0x000200f8u, 0x000000dfu, 0x000500c4u, 0x0000000fu, 0x000000e1u, 0x00000071u, 0x00000029u, 0x00050080u,
    0x0000000fu, 0x000000e2u, 0x00000084u, 0x000000e1u, 0x00060041u, 0x0000001du, 0x000000e3u, 0x00000005u,
    0x0000001eu, 0x000000e2u, 0x0004003du, 0x0000000fu, 0x000000e4u, 0x000000e3u, 0x0006000cu, 0x00000013u,
    0x000000e5u, 0x00000001u, 0x0000003eu, 0x000000e4u, 0x00050080u, 0x0000000fu, 0x000000e6u, 0x000000e2u,
    0x00000029u, 0x00060041u, 0x0000001du, 0x000000e7u, 0x00000005u, 0x0000001eu, 0x000000e6u, 0x0004003du,
    0x0000000fu, 0x000000e8u, 0x000000e7u, 0x0006000cu, 0x00000013u, 0x000000e9u, 0x00000001u, 0x0000003eu,
    0x000000e8u, 0x00050051u, 0x00000012u, 0x000000eau, 0x000000e5u, 0x00000000u, 0x00050051u, 0x00000012u,
    0x000000ebu, 0x000000e5u, 0x00000001u, 0x00050051u, 0x00000012u, 0x000000ecu, 0x000000e9u, 0x00000000u,
    0x00060050u, 0x00000014u, 0x000000edu, 0x000000eau, 0x000000ebu, 0x000000ecu, 0x000200f9u, 0x000000deu,
    0x000200f8u, 0x000000e0u, 0x00050080u, 0x0000000fu, 0x000000eeu, 0x00000084u, 0x00000071u, 0x00060041u,
    0x0000001du, 0x000000efu, 0x00000005u, 0x0000001eu, 0x000000eeu, 0x0004003du, 0x0000000fu, 0x000000f0u,
    0x000000efu, 0x000500c2u, 0x0000000fu, 0x000000f1u, 0x000000f0u, 0x00000033u, 0x000500c7u, 0x0000000fu,
    0x000000f2u, 0x000000f1u, 0x00000036u, 0x00040070u, 0x00000012u, 0x000000f3u, 0x000000f2u, 0x000500c2u,
    0x0000000fu, 0x000000f4u, 0x000000f0u, 0x00000031u, 0x000500c7u, 0x0000000fu, 0x000000f5u, 0x000000f4u,
    0x00000036u, 0x00040070u, 0x00000012u, 0x000000f6u, 0x000000f5u, 0x000500c7u, 0x0000000fu, 0x000000f7u,
    0x000000f0u, 0x00000036u, 0x00040070u, 0x00000012u, 0x000000f8u, 0x000000f7u, 0x00060050u, 0x00000014u,
    0x000000f9u, 0x000000f3u, 0x000000f6u, 0x000000f8u, 0x000500aau, 0x0000000du, 0x000000fau, 0x0000008bu,
    0x0000002du, 0x000300f7u, 0x000000fbu, 0x00000000u, 0x000400fau, 0x000000fau, 0x000000fcu, 0x000000fdu,
    0x000200f8u, 0x000000fcu, 0x00050088u, 0x00000014u, 0x000000feu, 0x000000f9u, 0x00000058u, 0x000200f9u,
    0x000000fbu, 0x000200f8u, 0x000000fdu, 0x00050083u, 0x00000014u, 0x000000ffu, 0x000000f9u, 0x00000056u,
    0x00050088u, 0x00000014u, 0x00000100u, 0x000000ffu, 0x00000057u, 0x000200f9u, 0x000000fbu, 0x000200f8u,
    0x000000fbu, 0x000700f5u, 0x00000014u, 0x00000101u, 0x000000feu, 0x000000fcu, 0x00000100u, 0x000000fdu,
    0x000200f9u, 0x000000deu, 0x000200f8u, 0x000000deu, 0x000700f5u, 0x00000014u, 0x00000102u, 0x000000edu,
    0x000000dfu, 0x00000101u, 0x000000fbu, 0x000500aeu, 0x0000000du, 0x00000103u, 0x0000008bu, 0x0000002eu,
    0x000300f7u, 0x00000104u, 0x00000000u, 0x000400fau, 0x00000103u, 0x00000105u, 0x00000106u, 0x000200f8u,
    0x00000105u, 0x000500beu, 0x0000000eu, 0x00000107u, 0x00000102u, 0x00000054u, 0x000600a9u, 0x00000014u,
    0x00000108u, 0x00000107u, 0x00000054u, 0x00000102u, 0x000500bau, 0x0000000eu, 0x00000109u, 0x00000102u,
    0x00000053u, 0x000600a9u, 0x00000014u, 0x0000010au, 0x00000109u, 0x00000108u, 0x00000053u, 0x000500aau,
    0x0000000du, 0x0000010bu, 0x0000008bu, 0x0000002fu, 0x000500aau, 0x0000000du, 0x0000010cu, 0x0000008bu,
    0x00000030u, 0x000500aau, 0x0000000du, 0x0000010du, 0x0000008bu, 0x00000039u, 0x000500a6u, 0x0000000du,
    0x0000010eu, 0x0000010bu, 0x0000010cu, 0x000500a6u, 0x0000000du, 0x0000010fu, 0x0000010eu, 0x0000010du,
    0x000300f7u, 0x00000110u, 0x00000000u, 0x000400fau, 0x0000010fu, 0x00000111u, 0x00000110u, 0x000200f8u,
    0x00000111u, 0x00050085u, 0x00000014u, 0x00000112u, 0x0000010au, 0x00000061u, 0x0008000cu, 0x00000014u,
    0x00000113u, 0x00000001u, 0x0000002bu, 0x0000010au, 0x0000005au, 0x00000054u, 0x0007000cu, 0x00000014u,
    0x00000114u, 0x00000001u, 0x0000001au, 0x00000113u, 0x00000065u, 0x00050085u, 0x00000014u, 0x00000115u,
    0x00000114u, 0x00000063u, 0x00050083u, 0x00000014u, 0x00000116u, 0x00000115u, 0x00000062u, 0x000500bcu,
    0x0000000eu, 0x00000117u, 0x0000010au, 0x00000060u, 0x000600a9u, 0x00000014u, 0x00000118u, 0x00000117u,
    0x00000112u, 0x00000116u, 0x0008000cu, 0x00000014u, 0x00000119u, 0x00000001u, 0x0000002bu, 0x00000118u,
    0x00000053u, 0x00000054u, 0x000200f9u, 0x00000110u, 0x000200f8u, 0x00000110u, 0x000700f5u, 0x00000014u,
    0x0000011au, 0x0000010au, 0x00000105u, 0x00000119u, 0x00000111u, 0x000200f9u, 0x00000104u, 0x000200f8u,
    0x00000106u, 0x000500aeu, 0x0000000du, 0x0000011bu, 0x0000008bu, 0x0000002bu, 0x000300f7u, 0x0000011cu,
    0x00000000u, 0x000400fau, 0x0000011bu, 0x0000011du, 0x0000011cu, 0x000200f8u, 0x0000011du, 0x0006000cu,
    0x00000014u, 0x0000011eu, 0x00000001u, 0x00000004u, 0x00000102u, 0x00050088u, 0x00000014u, 0x0000011fu,
    0x0000011eu, 0x00000061u, 0x00050081u, 0x00000014u, 0x00000120u, 0x0000011eu, 0x00000062u, 0x00050088u,
    0x00000014u, 0x00000121u, 0x00000120u, 0x00000063u, 0x0008000cu, 0x00000014u, 0x00000122u, 0x00000001u,
    0x0000002bu, 0x00000121u, 0x0000005au, 0x0000005bu, 0x0007000cu, 0x00000014u, 0x00000123u, 0x00000001u,
    0x0000001au, 0x00000122u, 0x00000064u, 0x000500bcu, 0x0000000eu, 0x00000124u, 0x0000011eu, 0x0000005fu,
    0x000500bau, 0x0000000eu, 0x00000125u, 0x0000011eu, 0x0000005fu, 0x000600a9u, 0x00000014u, 0x00000126u,
    0x00000125u, 0x00000123u, 0x00000053u, 0x000600a9u, 0x00000014u, 0x00000127u, 0x00000124u, 0x0000011fu,
    0x00000126u, 0x000500b8u, 0x0000000eu, 0x00000128u, 0x00000102u, 0x00000053u, 0x0004007fu, 0x00000014u,
    0x00000129u, 0x00000127u, 0x000600a9u, 0x00000014u, 0x0000012au, 0x00000128u, 0x00000129u, 0x00000127u,
    0x000200f9u, 0x0000011cu, 0x000200f8u, 0x0000011cu, 0x000700f5u, 0x00000014u, 0x0000012bu, 0x00000102u,
    0x00000106u, 0x0000012au, 0x0000011du, 0x00050041u, 0x0000001bu, 0x0000012cu, 0x00000004u, 0x00000025u,
    0x0004003du, 0x00000015u, 0x0000012du, 0x0000012cu, 0x0008004fu, 0x00000014u, 0x0000012eu, 0x0000012du,
    0x0000012du, 0x00000000u, 0x00000001u, 0x00000002u, 0x00050094u, 0x00000012u, 0x0000012fu, 0x0000012eu,
    0x0000012bu, 0x00050041u, 0x0000001bu, 0x00000130u, 0x00000004u, 0x00000026u, 0x0004003du, 0x00000015u,
    0x00000131u, 0x00000130u, 0x0008004fu, 0x00000014u, 0x00000132u, 0x00000131u, 0x00000131u, 0x00000000u,
    0x00000001u, 0x00000002u, 0x00050094u, 0x00000012u, 0x00000133u, 0x00000132u, 0x0000012bu, 0x00050041u,
    0x0000001bu, 0x00000134u, 0x00000004u, 0x00000027u, 0x0004003du, 0x00000015u, 0x00000135u, 0x00000134u,
    0x0008004fu, 0x00000014u, 0x00000136u, 0x00000135u, 0x00000135u, 0x00000000u, 0x00000001u, 0x00000002u,
    0x00050094u, 0x00000012u, 0x00000137u, 0x00000136u, 0x0000012bu, 0x00060050u, 0x00000014u, 0x00000138u,
    0x0000012fu, 0x00000133u, 0x00000137u, 0x00050041u, 0x0000001au, 0x00000139u, 0x00000004u, 0x00000023u,
    0x0004003du, 0x00000012u, 0x0000013au, 0x00000139u, 0x0005008eu, 0x00000014u, 0x0000013bu, 0x00000138u,
    0x0000013au, 0x0005008eu, 0x00000014u, 0x0000013cu, 0x0000013bu, 0x00000044u, 0x0008000cu, 0x00000014u,
    0x0000013du, 0x00000001u, 0x0000002bu, 0x0000013cu, 0x0000005au, 0x00000054u, 0x0007000cu, 0x00000014u,
    0x0000013eu, 0x00000001u, 0x0000001au, 0x0000013du, 0x0000005cu, 0x0005008eu, 0x00000014u, 0x0000013fu,
    0x0000013eu, 0x0000004au, 0x00050081u, 0x00000014u, 0x00000140u, 0x0000005eu, 0x0000013fu, 0x0005008eu,
    0x00000014u, 0x00000141u, 0x0000013eu, 0x0000004bu, 0x00050081u, 0x00000014u, 0x00000142u, 0x00000054u,
    0x00000141u, 0x00050088u, 0x00000014u, 0x00000143u, 0x00000140u, 0x00000142u, 0x0007000cu, 0x00000014u,
    0x00000144u, 0x00000001u, 0x0000001au, 0x00000143u, 0x0000005du, 0x0008000cu, 0x00000014u, 0x00000145u,
    0x00000001u, 0x0000002bu, 0x00000144u, 0x00000053u, 0x00000054u, 0x000500beu, 0x0000000eu, 0x00000146u,
    0x0000013bu, 0x00000059u, 0x000600a9u, 0x00000014u, 0x00000147u, 0x00000146u, 0x00000054u, 0x00000145u,
    0x000500bau, 0x0000000eu, 0x00000148u, 0x0000013bu, 0x00000053u, 0x000600a9u, 0x00000014u, 0x00000149u,
    0x00000148u, 0x00000147u, 0x00000053u, 0x000200f9u, 0x00000104u, 0x000200f8u, 0x00000104u, 0x000700f5u,
    0x00000014u, 0x0000014au, 0x0000011au, 0x00000110u, 0x00000149u, 0x0000011cu, 0x0005008eu, 0x00000014u,
    0x0000014bu, 0x0000014au, 0x00000042u, 0x00050081u, 0x00000014u, 0x0000014cu, 0x0000014bu, 0x0000009du,
    0x0004006du, 0x00000010u, 0x0000014du, 0x0000014cu, 0x0007000cu, 0x00000010u, 0x0000014eu, 0x00000001u,
    0x00000026u, 0x0000014du, 0x0000006eu, 0x00050051u, 0x0000000fu, 0x0000014fu, 0x0000014eu, 0x00000000u,
    0x000500c4u, 0x0000000fu, 0x00000150u, 0x0000014fu, 0x00000033u, 0x000500c5u, 0x0000000fu, 0x00000151u,
    0x00000037u, 0x00000150u, 0x00050051u, 0x0000000fu, 0x00000152u, 0x0000014eu, 0x00000001u, 0x000500c4u,
    0x0000000fu, 0x00000153u, 0x00000152u, 0x00000031u, 0x000500c5u, 0x0000000fu, 0x00000154u, 0x00000151u,
    0x00000153u, 0x00050051u, 0x0000000fu, 0x00000155u, 0x0000014eu, 0x00000002u, 0x000500c5u, 0x0000000fu,
    0x00000156u, 0x00000154u, 0x00000155u, 0x0005008eu, 0x00000014u, 0x00000157u, 0x0000014au, 0x00000041u,
    0x00050081u, 0x00000014u, 0x00000158u, 0x00000157u, 0x0000009du, 0x0004006du, 0x00000010u, 0x00000159u,
    0x00000158u, 0x0007000cu, 0x00000010u, 0x0000015au, 0x00000001u, 0x00000026u, 0x00000159u, 0x0000006du,
    0x00050051u, 0x0000000fu, 0x0000015bu, 0x0000015au, 0x00000000u, 0x000500c4u, 0x0000000fu, 0x0000015cu,
    0x0000015bu, 0x00000032u, 0x000500c5u, 0x0000000fu, 0x0000015du, 0x0000003au, 0x0000015cu, 0x00050051u,
    0x0000000fu, 0x0000015eu, 0x0000015au, 0x00000001u, 0x000500c4u, 0x0000000fu, 0x0000015fu, 0x0000015eu,
    0x0000002fu, 0x000500c5u, 0x0000000fu, 0x00000160u, 0x0000015du, 0x0000015fu, 0x00050051u, 0x0000000fu,
    0x00000161u, 0x0000015au, 0x00000002u, 0x000500c5u, 0x0000000fu, 0x00000162u, 0x00000160u, 0x00000161u,
    0x000600a9u, 0x0000000fu, 0x00000163u, 0x000000dcu, 0x00000162u, 0x00000156u, 0x00060041u, 0x0000001du,
    0x00000164u, 0x00000006u, 0x0000001eu, 0x00000089u, 0x0003003eu, 0x00000164u, 0x00000163u, 0x000200f9u,
    0x000000a1u, 0x000200f8u, 0x000000a1u, 0x000200f9u, 0x0000007bu, 0x000200f8u, 0x0000007bu, 0x000100fdu,
    0x00010038u
};


/* Pre-assembled SPIR-V 1.5 single-pass sampled-image compute shader
 * (validated with spirv-val --target-env vulkan1.2 and vulkan1.3).
 * Bindings: set 0 binding 0 = sampled texture2D (RGBA16Float, BGRA8Unorm, or BGR10A2Unorm),
 *           set 0 binding 1 = uint[] destination ARGB2101010 VRAM scanout slot.
 * Push constants: garnet_hdr_pq_pc_t (80 B). Local workgroup size: 8x8x1.
 */
static const uint32_t garnet_hdr_pq_img_comp_spv[] = {
    0x07230203u, 0x00010500u, 0x00070000u, 0x00000134u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0009000fu, 0x00000005u, 0x00000002u, 0x6e69616du, 0x00000000u, 0x00000003u, 0x00000004u, 0x00000005u,
    0x00000006u, 0x00060010u, 0x00000002u, 0x00000011u, 0x00000008u, 0x00000008u, 0x00000001u, 0x00040047u,
    0x00000003u, 0x0000000bu, 0x0000001cu, 0x00040047u, 0x00000007u, 0x0000000bu, 0x00000019u, 0x00030047u,
    0x00000008u, 0x00000002u, 0x00050048u, 0x00000008u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u,
    0x00000008u, 0x00000001u, 0x00000023u, 0x00000004u, 0x00050048u, 0x00000008u, 0x00000002u, 0x00000023u,
    0x00000008u, 0x00050048u, 0x00000008u, 0x00000003u, 0x00000023u, 0x0000000cu, 0x00050048u, 0x00000008u,
    0x00000004u, 0x00000023u, 0x00000010u, 0x00050048u, 0x00000008u, 0x00000005u, 0x00000023u, 0x00000014u,
    0x00050048u, 0x00000008u, 0x00000006u, 0x00000023u, 0x00000018u, 0x00050048u, 0x00000008u, 0x00000007u,
    0x00000023u, 0x0000001cu, 0x00050048u, 0x00000008u, 0x00000008u, 0x00000023u, 0x00000020u, 0x00050048u,
    0x00000008u, 0x00000009u, 0x00000023u, 0x00000030u, 0x00050048u, 0x00000008u, 0x0000000au, 0x00000023u,
    0x00000040u, 0x00040047u, 0x00000005u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000005u, 0x00000021u,
    0x00000000u, 0x00040047u, 0x00000009u, 0x00000006u, 0x00000004u, 0x00030047u, 0x0000000au, 0x00000002u,
    0x00050048u, 0x0000000au, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040048u, 0x0000000au, 0x00000000u,
    0x00000019u, 0x00030047u, 0x00000006u, 0x00000019u, 0x00040047u, 0x00000006u, 0x00000022u, 0x00000000u,
    0x00040047u, 0x00000006u, 0x00000021u, 0x00000001u, 0x00020013u, 0x0000000bu, 0x00030021u, 0x0000000cu,
    0x0000000bu, 0x00020014u, 0x0000000du, 0x00040017u, 0x0000000eu, 0x0000000du, 0x00000003u, 0x00040015u,
    0x0000000fu, 0x00000020u, 0x00000000u, 0x00040017u, 0x00000010u, 0x0000000fu, 0x00000003u, 0x00040017u,
    0x00000011u, 0x0000000fu, 0x00000004u, 0x00040015u, 0x00000012u, 0x00000020u, 0x00000001u, 0x00040017u,
    0x00000013u, 0x00000012u, 0x00000002u, 0x00030016u, 0x00000014u, 0x00000020u, 0x00040017u, 0x00000015u,
    0x00000014u, 0x00000003u, 0x00040017u, 0x00000016u, 0x00000014u, 0x00000004u, 0x000d001eu, 0x00000008u,
    0x0000000fu, 0x0000000fu, 0x0000000fu, 0x0000000fu, 0x0000000fu, 0x00000014u, 0x0000000fu, 0x0000000fu,
    0x00000016u, 0x00000016u, 0x00000016u, 0x00090019u, 0x00000017u, 0x00000014u, 0x00000001u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x0003001du, 0x00000009u, 0x0000000fu, 0x0003001eu,
    0x0000000au, 0x00000009u, 0x00040020u, 0x00000018u, 0x00000001u, 0x00000010u, 0x00040020u, 0x00000019u,
    0x00000001u, 0x0000000fu, 0x00040020u, 0x0000001au, 0x00000009u, 0x00000008u, 0x00040020u, 0x0000001bu,
    0x00000009u, 0x0000000fu, 0x00040020u, 0x0000001cu, 0x00000009u, 0x00000014u, 0x00040020u, 0x0000001du,
    0x00000009u, 0x00000016u, 0x00040020u, 0x0000001eu, 0x00000000u, 0x00000017u, 0x00040020u, 0x0000001fu,
    0x0000000cu, 0x0000000au, 0x00040020u, 0x00000020u, 0x0000000cu, 0x0000000fu, 0x0004003bu, 0x00000018u,
    0x00000003u, 0x00000001u, 0x0004003bu, 0x0000001au, 0x00000004u, 0x00000009u, 0x0004003bu, 0x0000001eu,
    0x00000005u, 0x00000000u, 0x0004003bu, 0x0000001fu, 0x00000006u, 0x0000000cu, 0x0004002bu, 0x00000012u,
    0x00000021u, 0x00000000u, 0x0004002bu, 0x00000012u, 0x00000022u, 0x00000001u, 0x0004002bu, 0x00000012u,
    0x00000023u, 0x00000003u, 0x0004002bu, 0x00000012u, 0x00000024u, 0x00000004u, 0x0004002bu, 0x00000012u,
    0x00000025u, 0x00000005u, 0x0004002bu, 0x00000012u, 0x00000026u, 0x00000008u, 0x0004002bu, 0x00000012u,
    0x00000027u, 0x00000009u, 0x0004002bu, 0x00000012u, 0x00000028u, 0x0000000au, 0x0004002bu, 0x0000000fu,
    0x00000029u, 0x00000000u, 0x0004002bu, 0x0000000fu, 0x0000002au, 0x00000001u, 0x0004002bu, 0x0000000fu,
    0x0000002bu, 0x00000002u, 0x0004002bu, 0x0000000fu, 0x0000002cu, 0x00000003u, 0x0004002bu, 0x0000000fu,
    0x0000002du, 0x00000006u, 0x0004002bu, 0x0000000fu, 0x0000002eu, 0x00000008u, 0x0004002bu, 0x0000000fu,
    0x0000002fu, 0x0000000au, 0x0004002bu, 0x0000000fu, 0x00000030u, 0x00000014u, 0x0004002bu, 0x0000000fu,
    0x00000031u, 0x0000001eu, 0x0004002bu, 0x0000000fu, 0x00000032u, 0x000000ffu, 0x0004002bu, 0x0000000fu,
    0x00000033u, 0x000003ffu, 0x0004002bu, 0x0000000fu, 0x00000034u, 0xc0000000u, 0x0004002bu, 0x0000000fu,
    0x00000035u, 0x00000009u, 0x0004002bu, 0x0000000fu, 0x00000036u, 0x0000000bu, 0x0004002bu, 0x0000000fu,
    0x00000037u, 0x0000000cu, 0x0004002bu, 0x0000000fu, 0x00000038u, 0x00000010u, 0x0004002bu, 0x0000000fu,
    0x00000039u, 0xff000000u, 0x0007002cu, 0x00000011u, 0x0000003au, 0x00000032u, 0x00000032u, 0x00000032u,
    0x00000032u, 0x0006002cu, 0x00000010u, 0x0000003bu, 0x00000033u, 0x00000033u, 0x00000033u, 0x0006002cu,
    0x00000010u, 0x00000007u, 0x0000002eu, 0x0000002eu, 0x0000002au, 0x0004002bu, 0x00000014u, 0x0000003cu,
    0x00000000u, 0x0004002bu, 0x00000014u, 0x0000003du, 0x3f800000u, 0x0004002bu, 0x00000014u, 0x0000003eu,
    0x3f000000u, 0x0004002bu, 0x00000014u, 0x0000003fu, 0x437f0000u, 0x0004002bu, 0x00000014u, 0x00000040u,
    0x447fc000u, 0x0004002bu, 0x00000014u, 0x00000041u, 0x461c4000u, 0x0004002bu, 0x00000014u, 0x00000042u,
    0x38d1b717u, 0x0004002bu, 0x00000014u, 0x00000043u, 0x0da24260u, 0x0004002bu, 0x00000014u, 0x00000044u,
    0x49742400u, 0x0004002bu, 0x00000014u, 0x00000045u, 0x3e232000u, 0x0004002bu, 0x00000014u, 0x00000046u,
    0x429db000u, 0x0004002bu, 0x00000014u, 0x00000047u, 0x3f560000u, 0x0004002bu, 0x00000014u, 0x00000048u,
    0x4196d000u, 0x0004002bu, 0x00000014u, 0x00000049u, 0x41958000u, 0x0004002bu, 0x00000014u, 0x0000004au,
    0x3d25aee6u, 0x0004002bu, 0x00000014u, 0x0000004bu, 0x3b4d2e1cu, 0x0004002bu, 0x00000014u, 0x0000004cu,
    0x414eb852u, 0x0004002bu, 0x00000014u, 0x0000004du, 0x3d6147aeu, 0x0004002bu, 0x00000014u, 0x0000004eu,
    0x3f870a3du, 0x0004002bu, 0x00000014u, 0x0000004fu, 0x4019999au, 0x0004002bu, 0x00000014u, 0x00000050u,
    0x3ed55555u, 0x0007002cu, 0x00000016u, 0x00000051u, 0x0000003cu, 0x0000003cu, 0x0000003cu, 0x0000003cu,
    0x0007002cu, 0x00000016u, 0x00000052u, 0x0000003eu, 0x0000003eu, 0x0000003eu, 0x0000003eu, 0x0006002cu,
    0x00000015u, 0x00000053u, 0x0000003cu, 0x0000003cu, 0x0000003cu, 0x0006002cu, 0x00000015u, 0x00000054u,
    0x0000003du, 0x0000003du, 0x0000003du, 0x0006002cu, 0x00000015u, 0x00000055u, 0x0000003eu, 0x0000003eu,
    0x0000003eu, 0x0006002cu, 0x00000015u, 0x00000056u, 0x00000041u, 0x00000041u, 0x00000041u, 0x0006002cu,
    0x00000015u, 0x00000057u, 0x00000043u, 0x00000043u, 0x00000043u, 0x0006002cu, 0x00000015u, 0x00000058u,
    0x00000044u, 0x00000044u, 0x00000044u, 0x0006002cu, 0x00000015u, 0x00000059u, 0x00000045u, 0x00000045u,
    0x00000045u, 0x0006002cu, 0x00000015u, 0x0000005au, 0x00000046u, 0x00000046u, 0x00000046u, 0x0006002cu,
    0x00000015u, 0x0000005bu, 0x00000047u, 0x00000047u, 0x00000047u, 0x0006002cu, 0x00000015u, 0x0000005cu,
    0x0000004au, 0x0000004au, 0x0000004au, 0x0006002cu, 0x00000015u, 0x0000005du, 0x0000004bu, 0x0000004bu,
    0x0000004bu, 0x0006002cu, 0x00000015u, 0x0000005eu, 0x0000004cu, 0x0000004cu, 0x0000004cu, 0x0006002cu,
    0x00000015u, 0x0000005fu, 0x0000004du, 0x0000004du, 0x0000004du, 0x0006002cu, 0x00000015u, 0x00000060u,
    0x0000004eu, 0x0000004eu, 0x0000004eu, 0x0006002cu, 0x00000015u, 0x00000061u, 0x0000004fu, 0x0000004fu,
    0x0000004fu, 0x0006002cu, 0x00000015u, 0x00000062u, 0x00000050u, 0x00000050u, 0x00000050u, 0x0004002bu,
    0x00000014u, 0x00000063u, 0x41800000u, 0x0004002bu, 0x00000014u, 0x00000064u, 0x40806060u, 0x0006002cu,
    0x00000015u, 0x00000065u, 0x0000003cu, 0x0000003cu, 0x0000003cu, 0x0006002cu, 0x00000015u, 0x00000066u,
    0x00000040u, 0x00000040u, 0x00000040u, 0x0006002cu, 0x00000015u, 0x00000067u, 0x0000003eu, 0x0000003eu,
    0x0000003eu, 0x0006002cu, 0x00000015u, 0x00000068u, 0x00000064u, 0x00000064u, 0x00000064u, 0x0006002cu,
    0x00000010u, 0x00000069u, 0x00000029u, 0x00000029u, 0x00000029u, 0x0006002cu, 0x00000010u, 0x0000006au,
    0x00000032u, 0x00000032u, 0x00000032u, 0x0006002cu, 0x00000010u, 0x0000006bu, 0x00000033u, 0x00000033u,
    0x00000033u, 0x00050036u, 0x0000000bu, 0x00000002u, 0x00000000u, 0x0000000cu, 0x000200f8u, 0x0000006cu,
    0x00050041u, 0x00000019u, 0x0000006du, 0x00000003u, 0x00000029u, 0x0004003du, 0x0000000fu, 0x0000006eu,
    0x0000006du, 0x00050041u, 0x00000019u, 0x0000006fu, 0x00000003u, 0x0000002au, 0x0004003du, 0x0000000fu,
    0x00000070u, 0x0000006fu, 0x00050041u, 0x0000001bu, 0x00000071u, 0x00000004u, 0x00000021u, 0x0004003du,
    0x0000000fu, 0x00000072u, 0x00000071u, 0x00050041u, 0x0000001bu, 0x00000073u, 0x00000004u, 0x00000022u,
    0x0004003du, 0x0000000fu, 0x00000074u, 0x00000073u, 0x000500aeu, 0x0000000du, 0x00000075u, 0x0000006eu,
    0x00000072u, 0x000500aeu, 0x0000000du, 0x00000076u, 0x00000070u, 0x00000074u, 0x000500a6u, 0x0000000du,
    0x00000077u, 0x00000075u, 0x00000076u, 0x000300f7u, 0x00000078u, 0x00000000u, 0x000400fau, 0x00000077u,
    0x00000078u, 0x00000079u, 0x000200f8u, 0x00000079u, 0x0004003du, 0x00000017u, 0x0000007au, 0x00000005u,
    0x0004007cu, 0x00000012u, 0x0000007bu, 0x0000006eu, 0x0004007cu, 0x00000012u, 0x0000007cu, 0x00000070u,
    0x00050050u, 0x00000013u, 0x0000007du, 0x0000007bu, 0x0000007cu, 0x0007005fu, 0x00000016u, 0x0000007eu,
    0x0000007au, 0x0000007du, 0x00000002u, 0x00000021u, 0x00050041u, 0x0000001bu, 0x0000007fu, 0x00000004u,
    0x00000023u, 0x0004003du, 0x0000000fu, 0x00000080u, 0x0000007fu, 0x000500c2u, 0x0000000fu, 0x00000081u,
    0x00000080u, 0x0000002bu, 0x00050084u, 0x0000000fu, 0x00000082u, 0x00000070u, 0x00000081u, 0x00050080u,
    0x0000000fu, 0x00000083u, 0x00000082u, 0x0000006eu, 0x00050041u, 0x0000001bu, 0x00000084u, 0x00000004u,
    0x00000024u, 0x0004003du, 0x0000000fu, 0x00000085u, 0x00000084u, 0x000500c7u, 0x0000000fu, 0x00000086u,
    0x00000070u, 0x0000002au, 0x000500c6u, 0x0000000fu, 0x00000087u, 0x0000006eu, 0x00000070u, 0x000500c7u,
    0x0000000fu, 0x00000088u, 0x00000087u, 0x0000002au, 0x000500c2u, 0x0000000fu, 0x00000089u, 0x0000006eu,
    0x0000002au, 0x000500c2u, 0x0000000fu, 0x0000008au, 0x00000070u, 0x0000002au, 0x000500c7u, 0x0000000fu,
    0x0000008bu, 0x0000008au, 0x0000002au, 0x000500c6u, 0x0000000fu, 0x0000008cu, 0x00000089u, 0x0000008au,
    0x000500c7u, 0x0000000fu, 0x0000008du, 0x0000008cu, 0x0000002au, 0x000500c4u, 0x0000000fu, 0x0000008eu,
    0x00000088u, 0x0000002cu, 0x000500c4u, 0x0000000fu, 0x0000008fu, 0x00000086u, 0x0000002bu, 0x000500c4u,
    0x0000000fu, 0x00000090u, 0x0000008du, 0x0000002au, 0x000500c5u, 0x0000000fu, 0x00000091u, 0x0000008eu,
    0x0000008fu, 0x000500c5u, 0x0000000fu, 0x00000092u, 0x00000090u, 0x0000008bu, 0x000500c5u, 0x0000000fu,
    0x00000093u, 0x00000091u, 0x00000092u, 0x00040070u, 0x00000014u, 0x00000094u, 0x00000093u, 0x00050081u,
    0x00000014u, 0x00000095u, 0x00000094u, 0x0000003eu, 0x00050088u, 0x00000014u, 0x00000096u, 0x00000095u,
    0x00000063u, 0x00060050u, 0x00000015u, 0x00000097u, 0x00000096u, 0x00000096u, 0x00000096u, 0x000500aau,
    0x0000000du, 0x00000098u, 0x00000085u, 0x0000002bu, 0x000500aau, 0x0000000du, 0x00000099u, 0x00000085u,
    0x0000002fu, 0x000500a6u, 0x0000000du, 0x0000009au, 0x00000098u, 0x00000099u, 0x000300f7u, 0x0000009bu,
    0x00000000u, 0x000400fau, 0x0000009au, 0x0000009cu, 0x0000009du, 0x000200f8u, 0x0000009cu, 0x0007000cu,
    0x00000016u, 0x0000009eu, 0x00000001u, 0x00000028u, 0x0000007eu, 0x00000051u, 0x0005008eu, 0x00000016u,
    0x0000009fu, 0x0000009eu, 0x0000003fu, 0x00050081u, 0x00000016u, 0x000000a0u, 0x0000009fu, 0x00000052u,
    0x0004006du, 0x00000011u, 0x000000a1u, 0x000000a0u, 0x0007000cu, 0x00000011u, 0x000000a2u, 0x00000001u,
    0x00000026u, 0x000000a1u, 0x0000003au, 0x00050051u, 0x0000000fu, 0x000000a3u, 0x000000a2u, 0x00000003u,
    0x000500c2u, 0x0000000fu, 0x000000a4u, 0x000000a3u, 0x0000002du, 0x000500c7u, 0x0000000fu, 0x000000a5u,
    0x000000a4u, 0x0000002cu, 0x00050051u, 0x0000000fu, 0x000000a6u, 0x000000a2u, 0x00000000u, 0x000500c4u,
    0x0000000fu, 0x000000a7u, 0x000000a6u, 0x0000002bu, 0x000500c2u, 0x0000000fu, 0x000000a8u, 0x000000a6u,
    0x0000002du, 0x000500c5u, 0x0000000fu, 0x000000a9u, 0x000000a7u, 0x000000a8u, 0x00050051u, 0x0000000fu,
    0x000000aau, 0x000000a2u, 0x00000001u, 0x000500c4u, 0x0000000fu, 0x000000abu, 0x000000aau, 0x0000002bu,
    0x000500c2u, 0x0000000fu, 0x000000acu, 0x000000aau, 0x0000002du, 0x000500c5u, 0x0000000fu, 0x000000adu,
    0x000000abu, 0x000000acu, 0x00050051u, 0x0000000fu, 0x000000aeu, 0x000000a2u, 0x00000002u, 0x000500c4u,
    0x0000000fu, 0x000000afu, 0x000000aeu, 0x0000002bu, 0x000500c2u, 0x0000000fu, 0x000000b0u, 0x000000aeu,
    0x0000002du, 0x000500c5u, 0x0000000fu, 0x000000b1u, 0x000000afu, 0x000000b0u, 0x000500c4u, 0x0000000fu,
    0x000000b2u, 0x000000a5u, 0x00000031u, 0x000500c4u, 0x0000000fu, 0x000000b3u, 0x000000a9u, 0x00000030u,
    0x000500c5u, 0x0000000fu, 0x000000b4u, 0x000000b2u, 0x000000b3u, 0x000500c4u, 0x0000000fu, 0x000000b5u,
    0x000000adu, 0x0000002fu, 0x000500c5u, 0x0000000fu, 0x000000b6u, 0x000000b4u, 0x000000b5u, 0x000500c5u,
    0x0000000fu, 0x000000b7u, 0x000000b6u, 0x000000b1u, 0x00060050u, 0x00000010u, 0x000000b8u, 0x000000a6u,
    0x000000aau, 0x000000aeu, 0x00040070u, 0x00000015u, 0x000000b9u, 0x000000b8u, 0x00050085u, 0x00000015u,
    0x000000bau, 0x000000b9u, 0x00000068u, 0x00050083u, 0x00000015u, 0x000000bbu, 0x00000097u, 0x00000067u,
    0x00050085u, 0x00000015u, 0x000000bcu, 0x000000bbu, 0x00000068u, 0x00050081u, 0x00000015u, 0x000000bdu,
    0x000000bau, 0x000000bcu, 0x00050081u, 0x00000015u, 0x000000beu, 0x000000bdu, 0x00000067u, 0x0008000cu,
    0x00000015u, 0x000000bfu, 0x00000001u, 0x0000002bu, 0x000000beu, 0x00000065u, 0x00000066u, 0x0004006du,
    0x00000010u, 0x000000c0u, 0x000000bfu, 0x000500aau, 0x0000000eu, 0x000000c1u, 0x000000b8u, 0x00000069u,
    0x000600a9u, 0x00000010u, 0x000000c2u, 0x000000c1u, 0x00000069u, 0x000000c0u, 0x000500aeu, 0x0000000eu,
    0x000000c3u, 0x000000b8u, 0x0000006au, 0x000600a9u, 0x00000010u, 0x000000c4u, 0x000000c3u, 0x0000006bu,
    0x000000c2u, 0x00050051u, 0x0000000fu, 0x000000c5u, 0x000000c4u, 0x00000000u, 0x00050051u, 0x0000000fu,
    0x000000c6u, 0x000000c4u, 0x00000001u, 0x00050051u, 0x0000000fu, 0x000000c7u, 0x000000c4u, 0x00000002u,
    0x000500c4u, 0x0000000fu, 0x000000c8u, 0x000000a5u, 0x00000031u, 0x000500c4u, 0x0000000fu, 0x000000c9u,
    0x000000c5u, 0x00000030u, 0x000500c4u, 0x0000000fu, 0x000000cau, 0x000000c6u, 0x0000002fu, 0x000500c5u,
    0x0000000fu, 0x000000cbu, 0x000000c8u, 0x000000c9u, 0x000500c5u, 0x0000000fu, 0x000000ccu, 0x000000cbu,
    0x000000cau, 0x000500c5u, 0x0000000fu, 0x000000cdu, 0x000000ccu, 0x000000c7u, 0x000600a9u, 0x0000000fu,
    0x000000ceu, 0x00000099u, 0x000000cdu, 0x000000b7u, 0x00060041u, 0x00000020u, 0x000000cfu, 0x00000006u,
    0x00000021u, 0x00000083u, 0x0003003eu, 0x000000cfu, 0x000000ceu, 0x000200f9u, 0x0000009bu, 0x000200f8u,
    0x0000009du, 0x0008004fu, 0x00000015u, 0x000000d0u, 0x0000007eu, 0x0000007eu, 0x00000000u, 0x00000001u,
    0x00000002u, 0x000500aeu, 0x0000000du, 0x000000d1u, 0x00000085u, 0x0000002du, 0x000300f7u, 0x000000d2u,
    0x00000000u, 0x000400fau, 0x000000d1u, 0x000000d3u, 0x000000d4u, 0x000200f8u, 0x000000d3u, 0x000500beu,
    0x0000000eu, 0x000000d5u, 0x000000d0u, 0x00000054u, 0x000600a9u, 0x00000015u, 0x000000d6u, 0x000000d5u,
    0x00000054u, 0x000000d0u, 0x000500bau, 0x0000000eu, 0x000000d7u, 0x000000d0u, 0x00000053u, 0x000600a9u,
    0x00000015u, 0x000000d8u, 0x000000d7u, 0x000000d6u, 0x00000053u, 0x000500aau, 0x0000000du, 0x000000d9u,
    0x00000085u, 0x0000002eu, 0x000500aau, 0x0000000du, 0x000000dau, 0x00000085u, 0x00000035u, 0x000500aau,
    0x0000000du, 0x000000dbu, 0x00000085u, 0x00000037u, 0x000500a6u, 0x0000000du, 0x000000dcu, 0x000000d9u,
    0x000000dau, 0x000500a6u, 0x0000000du, 0x000000ddu, 0x000000dcu, 0x000000dbu, 0x000300f7u, 0x000000deu,
    0x00000000u, 0x000400fau, 0x000000ddu, 0x000000dfu, 0x000000deu, 0x000200f8u, 0x000000dfu, 0x00050085u,
    0x00000015u, 0x000000e0u, 0x000000d8u, 0x0000005eu, 0x0008000cu, 0x00000015u, 0x000000e1u, 0x00000001u,
    0x0000002bu, 0x000000d8u, 0x00000057u, 0x00000054u, 0x0007000cu, 0x00000015u, 0x000000e2u, 0x00000001u,
    0x0000001au, 0x000000e1u, 0x00000062u, 0x00050085u, 0x00000015u, 0x000000e3u, 0x000000e2u, 0x00000060u,
    0x00050083u, 0x00000015u, 0x000000e4u, 0x000000e3u, 0x0000005fu, 0x000500bcu, 0x0000000eu, 0x000000e5u,
    0x000000d8u, 0x0000005du, 0x000600a9u, 0x00000015u, 0x000000e6u, 0x000000e5u, 0x000000e0u, 0x000000e4u,
    0x0008000cu, 0x00000015u, 0x000000e7u, 0x00000001u, 0x0000002bu, 0x000000e6u, 0x00000053u, 0x00000054u,
    0x000200f9u, 0x000000deu, 0x000200f8u, 0x000000deu, 0x000700f5u, 0x00000015u, 0x000000e8u, 0x000000d8u,
    0x000000d3u, 0x000000e7u, 0x000000dfu, 0x000200f9u, 0x000000d2u, 0x000200f8u, 0x000000d4u, 0x000500aeu,
    0x0000000du, 0x000000e9u, 0x00000085u, 0x0000002cu, 0x000300f7u, 0x000000eau, 0x00000000u, 0x000400fau,
    0x000000e9u, 0x000000ebu, 0x000000eau, 0x000200f8u, 0x000000ebu, 0x0006000cu, 0x00000015u, 0x000000ecu,
    0x00000001u, 0x00000004u, 0x000000d0u, 0x00050088u, 0x00000015u, 0x000000edu, 0x000000ecu, 0x0000005eu,
    0x00050081u, 0x00000015u, 0x000000eeu, 0x000000ecu, 0x0000005fu, 0x00050088u, 0x00000015u, 0x000000efu,
    0x000000eeu, 0x00000060u, 0x0008000cu, 0x00000015u, 0x000000f0u, 0x00000001u, 0x0000002bu, 0x000000efu,
    0x00000057u, 0x00000058u, 0x0007000cu, 0x00000015u, 0x000000f1u, 0x00000001u, 0x0000001au, 0x000000f0u,
    0x00000061u, 0x000500bcu, 0x0000000eu, 0x000000f2u, 0x000000ecu, 0x0000005cu, 0x000500bau, 0x0000000eu,
    0x000000f3u, 0x000000ecu, 0x0000005cu, 0x000600a9u, 0x00000015u, 0x000000f4u, 0x000000f3u, 0x000000f1u,
    0x00000053u, 0x000600a9u, 0x00000015u, 0x000000f5u, 0x000000f2u, 0x000000edu, 0x000000f4u, 0x000500b8u,
    0x0000000eu, 0x000000f6u, 0x000000d0u, 0x00000053u, 0x0004007fu, 0x00000015u, 0x000000f7u, 0x000000f5u,
    0x000600a9u, 0x00000015u, 0x000000f8u, 0x000000f6u, 0x000000f7u, 0x000000f5u, 0x000200f9u, 0x000000eau,
    0x000200f8u, 0x000000eau, 0x000700f5u, 0x00000015u, 0x000000f9u, 0x000000d0u, 0x000000d4u, 0x000000f8u,
    0x000000ebu, 0x00050041u, 0x0000001du, 0x000000fau, 0x00000004u, 0x00000026u, 0x0004003du, 0x00000016u,
    0x000000fbu, 0x000000fau, 0x0008004fu, 0x00000015u, 0x000000fcu, 0x000000fbu, 0x000000fbu, 0x00000000u,
    0x00000001u, 0x00000002u, 0x00050094u, 0x00000014u, 0x000000fdu, 0x000000fcu, 0x000000f9u, 0x00050041u,
    0x0000001du, 0x000000feu, 0x00000004u, 0x00000027u, 0x0004003du, 0x00000016u, 0x000000ffu, 0x000000feu,
    0x0008004fu, 0x00000015u, 0x00000100u, 0x000000ffu, 0x000000ffu, 0x00000000u, 0x00000001u, 0x00000002u,
    0x00050094u, 0x00000014u, 0x00000101u, 0x00000100u, 0x000000f9u, 0x00050041u, 0x0000001du, 0x00000102u,
    0x00000004u, 0x00000028u, 0x0004003du, 0x00000016u, 0x00000103u, 0x00000102u, 0x0008004fu, 0x00000015u,
    0x00000104u, 0x00000103u, 0x00000103u, 0x00000000u, 0x00000001u, 0x00000002u, 0x00050094u, 0x00000014u,
    0x00000105u, 0x00000104u, 0x000000f9u, 0x00060050u, 0x00000015u, 0x00000106u, 0x000000fdu, 0x00000101u,
    0x00000105u, 0x00050041u, 0x0000001cu, 0x00000107u, 0x00000004u, 0x00000025u, 0x0004003du, 0x00000014u,
    0x00000108u, 0x00000107u, 0x0005008eu, 0x00000015u, 0x00000109u, 0x00000106u, 0x00000108u, 0x0005008eu,
    0x00000015u, 0x0000010au, 0x00000109u, 0x00000042u, 0x0008000cu, 0x00000015u, 0x0000010bu, 0x00000001u,
    0x0000002bu, 0x0000010au, 0x00000057u, 0x00000054u, 0x0007000cu, 0x00000015u, 0x0000010cu, 0x00000001u,
    0x0000001au, 0x0000010bu, 0x00000059u, 0x0005008eu, 0x00000015u, 0x0000010du, 0x0000010cu, 0x00000048u,
    0x00050081u, 0x00000015u, 0x0000010eu, 0x0000005bu, 0x0000010du, 0x0005008eu, 0x00000015u, 0x0000010fu,
    0x0000010cu, 0x00000049u, 0x00050081u, 0x00000015u, 0x00000110u, 0x00000054u, 0x0000010fu, 0x00050088u,
    0x00000015u, 0x00000111u, 0x0000010eu, 0x00000110u, 0x0007000cu, 0x00000015u, 0x00000112u, 0x00000001u,
    0x0000001au, 0x00000111u, 0x0000005au, 0x0008000cu, 0x00000015u, 0x00000113u, 0x00000001u, 0x0000002bu,
    0x00000112u, 0x00000053u, 0x00000054u, 0x000500beu, 0x0000000eu, 0x00000114u, 0x00000109u, 0x00000056u,
    0x000600a9u, 0x00000015u, 0x00000115u, 0x00000114u, 0x00000054u, 0x00000113u, 0x000500bau, 0x0000000eu,
    0x00000116u, 0x00000109u, 0x00000053u, 0x000600a9u, 0x00000015u, 0x00000117u, 0x00000116u, 0x00000115u,
    0x00000053u, 0x000200f9u, 0x000000d2u, 0x000200f8u, 0x000000d2u, 0x000700f5u, 0x00000015u, 0x00000118u,
    0x000000e8u, 0x000000deu, 0x00000117u, 0x000000eau, 0x0005008eu, 0x00000015u, 0x00000119u, 0x00000118u,
    0x00000040u, 0x00050081u, 0x00000015u, 0x0000011au, 0x00000119u, 0x00000097u, 0x0004006du, 0x00000010u,
    0x0000011bu, 0x0000011au, 0x0007000cu, 0x00000010u, 0x0000011cu, 0x00000001u, 0x00000026u, 0x0000011bu,
    0x0000006bu, 0x00050051u, 0x0000000fu, 0x0000011du, 0x0000011cu, 0x00000000u, 0x000500c4u, 0x0000000fu,
    0x0000011eu, 0x0000011du, 0x00000030u, 0x000500c5u, 0x0000000fu, 0x0000011fu, 0x00000034u, 0x0000011eu,
    0x00050051u, 0x0000000fu, 0x00000120u, 0x0000011cu, 0x00000001u, 0x000500c4u, 0x0000000fu, 0x00000121u,
    0x00000120u, 0x0000002fu, 0x000500c5u, 0x0000000fu, 0x00000122u, 0x0000011fu, 0x00000121u, 0x00050051u,
    0x0000000fu, 0x00000123u, 0x0000011cu, 0x00000002u, 0x000500c5u, 0x0000000fu, 0x00000124u, 0x00000122u,
    0x00000123u, 0x000500aeu, 0x0000000du, 0x00000125u, 0x00000085u, 0x00000036u, 0x0005008eu, 0x00000015u,
    0x00000126u, 0x00000118u, 0x0000003fu, 0x00050081u, 0x00000015u, 0x00000127u, 0x00000126u, 0x00000097u,
    0x0004006du, 0x00000010u, 0x00000128u, 0x00000127u, 0x0007000cu, 0x00000010u, 0x00000129u, 0x00000001u,
    0x00000026u, 0x00000128u, 0x0000006au, 0x00050051u, 0x0000000fu, 0x0000012au, 0x00000129u, 0x00000000u,
    0x000500c4u, 0x0000000fu, 0x0000012bu, 0x0000012au, 0x00000038u, 0x000500c5u, 0x0000000fu, 0x0000012cu,
    0x00000039u, 0x0000012bu, 0x00050051u, 0x0000000fu, 0x0000012du, 0x00000129u, 0x00000001u, 0x000500c4u,
    0x0000000fu, 0x0000012eu, 0x0000012du, 0x0000002eu, 0x000500c5u, 0x0000000fu, 0x0000012fu, 0x0000012cu,
    0x0000012eu, 0x00050051u, 0x0000000fu, 0x00000130u, 0x00000129u, 0x00000002u, 0x000500c5u, 0x0000000fu,
    0x00000131u, 0x0000012fu, 0x00000130u, 0x000600a9u, 0x0000000fu, 0x00000132u, 0x00000125u, 0x00000131u,
    0x00000124u, 0x00060041u, 0x00000020u, 0x00000133u, 0x00000006u, 0x00000021u, 0x00000083u, 0x0003003eu,
    0x00000133u, 0x00000132u, 0x000200f9u, 0x0000009bu, 0x000200f8u, 0x0000009bu, 0x000200f9u, 0x00000078u,
    0x000200f8u, 0x00000078u, 0x000100fdu, 0x00010038u
};

#endif
