/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 * Portions adapted from Mesa (Copyright Advanced Micro Devices, Inc., MIT License).
 *
 * Full VCN 5.0 unified-ring DEC_MSG / ENC_MSG / SLICE_HEADER / parameter-set
 * builders for H.264, HEVC, and AV1 (zero stubs; fails closed on unsupported
 * profiles or malformed bitstreams so caller falls back to RADV Vulkan Video).
 */
#include "garnet_vcn5_native.h"
#include "garnet_vcn5_abi.h"
#include "garnet_vt_rbsp_writer.h"
#include "garnet_vcn5_av1_cdf.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_av1_decode.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265_encode.h"

#include <limits.h>
#include <string.h>

_Static_assert(GARNET_VCN5_RC_CQP == RENCODE_RATE_CONTROL_METHOD_NONE,
               "GARNET_VCN5_RC_CQP must match RENCODE_RATE_CONTROL_METHOD_NONE");
_Static_assert(GARNET_VCN5_RC_VBR == RENCODE_RATE_CONTROL_METHOD_VBR,
               "GARNET_VCN5_RC_VBR must match RENCODE_RATE_CONTROL_METHOD_VBR");
_Static_assert(GARNET_VCN5_RC_CBR == RENCODE_RATE_CONTROL_METHOD_CBR,
               "GARNET_VCN5_RC_CBR must match RENCODE_RATE_CONTROL_METHOD_CBR");

/* ---- Scan Order & Helper Tables (MIT Mesa vl_zscan_normal*) ---- */

static const uint8_t kZscanNormal16[16] = {
    0,  1,  4,  8,
    5,  2,  3,  6,
    9,  12, 13, 10,
    7,  11, 14, 15,
};

static const uint8_t kZscanNormal64[64] = {
    0,  1,  8,  16, 9,  2,  3,  10,
    17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

static uint8_t h264_level_idc_from_std(StdVideoH264LevelIdc lvl) {
    switch (lvl) {
    case STD_VIDEO_H264_LEVEL_IDC_1_0: return 10;
    case STD_VIDEO_H264_LEVEL_IDC_1_1: return 11;
    case STD_VIDEO_H264_LEVEL_IDC_1_2: return 12;
    case STD_VIDEO_H264_LEVEL_IDC_1_3: return 13;
    case STD_VIDEO_H264_LEVEL_IDC_2_0: return 20;
    case STD_VIDEO_H264_LEVEL_IDC_2_1: return 21;
    case STD_VIDEO_H264_LEVEL_IDC_2_2: return 22;
    case STD_VIDEO_H264_LEVEL_IDC_3_0: return 30;
    case STD_VIDEO_H264_LEVEL_IDC_3_1: return 31;
    case STD_VIDEO_H264_LEVEL_IDC_3_2: return 32;
    case STD_VIDEO_H264_LEVEL_IDC_4_0: return 40;
    case STD_VIDEO_H264_LEVEL_IDC_4_1: return 41;
    case STD_VIDEO_H264_LEVEL_IDC_4_2: return 42;
    case STD_VIDEO_H264_LEVEL_IDC_5_0: return 50;
    case STD_VIDEO_H264_LEVEL_IDC_5_1: return 51;
    case STD_VIDEO_H264_LEVEL_IDC_5_2: return 52;
    case STD_VIDEO_H264_LEVEL_IDC_6_0: return 60;
    case STD_VIDEO_H264_LEVEL_IDC_6_1: return 61;
    case STD_VIDEO_H264_LEVEL_IDC_6_2: return 62;
    default: return 41;
    }
}

static uint8_t h265_level_idc_from_std(StdVideoH265LevelIdc lvl) {
    static const uint8_t table[] = {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
    if ((unsigned)lvl < (unsigned)(sizeof(table) / sizeof(table[0])))
        return table[(unsigned)lvl];
    return 120;
}

static uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static uint32_t div_ceil_u32(uint32_t a, uint32_t b) {
    return (a + b - 1u) / b;
}

static uint32_t clog2_u32(uint32_t x) {
    uint32_t r = 0;
    uint32_t v = 1;
    while (v < x) {
        v <<= 1u;
        ++r;
    }
    return r;
}

/* ---- Big-Endian Bitstream / Template Writer ---- */

struct vcn5_bs_writer {
    uint32_t *words;
    uint32_t max_words;
    uint32_t word_idx;
    uint32_t shifter;
    uint32_t bits_in_shifter;
    uint32_t bits_output;
    bool overflow;
};

static void bsw_init(struct vcn5_bs_writer *w, uint32_t *words, uint32_t max_words) {
    memset(w, 0, sizeof(*w));
    w->words = words;
    w->max_words = max_words;
}

static void bsw_put_bits(struct vcn5_bs_writer *w, uint32_t value, uint32_t nbits) {
    if (nbits == 0u || w->overflow) return;
    for (uint32_t i = nbits; i > 0u; --i) {
        uint32_t bit = (value >> (i - 1u)) & 1u;
        w->shifter = (w->shifter << 1u) | bit;
        w->bits_in_shifter++;
        w->bits_output++;
        if (w->bits_in_shifter == 32u) {
            if (w->word_idx >= w->max_words) {
                w->overflow = true;
                return;
            }
            w->words[w->word_idx++] = w->shifter;
            w->shifter = 0u;
            w->bits_in_shifter = 0u;
        }
    }
}

static void bsw_put_ue(struct vcn5_bs_writer *w, uint32_t value) {
    uint32_t code = value + 1u;
    uint32_t bits = 0u;
    uint32_t tmp = code;
    while (tmp > 1u) {
        tmp >>= 1u;
        ++bits;
    }
    if (bits > 0u) bsw_put_bits(w, 0u, bits);
    bsw_put_bits(w, code, bits + 1u);
}

static void bsw_put_se(struct vcn5_bs_writer *w, int32_t value) {
    uint32_t code = (value <= 0) ? (uint32_t)(-2 * value) : (uint32_t)(2 * value - 1);
    bsw_put_ue(w, code);
}

/* Flush partial bits left-aligned into the next big-endian 32-bit word (matches radv_enc_flush_headers). */
static void bsw_flush_template_word(struct vcn5_bs_writer *w) {
    if (w->bits_in_shifter > 0u && !w->overflow) {
        if (w->word_idx >= w->max_words) {
            w->overflow = true;
            return;
        }
        w->words[w->word_idx++] = w->shifter << (32u - w->bits_in_shifter);
        w->shifter = 0u;
        w->bits_in_shifter = 0u;
    }
}

/* ---- AVCC / HVCC -> Annex-B & VCL Slice Offset Scanner ---- */

static bool is_vcl_nal(enum garnet_vcn5_codec codec, uint8_t first_byte) {
    if (codec == GARNET_VCN5_CODEC_H264) {
        uint8_t nal_type = first_byte & 0x1fu;
        return nal_type >= 1u && nal_type <= 5u;
    }
    if (codec == GARNET_VCN5_CODEC_HEVC) {
        uint8_t nal_type = (first_byte >> 1u) & 0x3fu;
        return nal_type <= 31u;
    }
    return false;
}

static size_t find_annex_b_start(const uint8_t *data, size_t len, size_t from, size_t *code_len_out) {
    for (size_t i = from; i + 3u <= len; ++i) {
        if (data[i] == 0x00u && data[i + 1u] == 0x00u) {
            if (data[i + 2u] == 0x01u) {
                if (code_len_out) *code_len_out = 3u;
                return i;
            }
            if (i + 4u <= len && data[i + 2u] == 0x00u && data[i + 3u] == 0x01u) {
                if (code_len_out) *code_len_out = 4u;
                return i;
            }
        }
    }
    return len;
}

bool garnet_vcn5_h26x_prepare_bitstream(enum garnet_vcn5_codec codec,
                                        const uint8_t *src, size_t src_bytes,
                                        uint32_t nal_length_size,
                                        uint8_t *dst, size_t dst_cap, size_t *out_bytes,
                                        uint32_t *out_slice_offsets, uint32_t max_slices,
                                        uint32_t *out_slice_count) {
    if (!src || !src_bytes || !dst || !out_bytes || !out_slice_offsets || !max_slices || !out_slice_count)
        return false;
    if (codec != GARNET_VCN5_CODEC_H264 && codec != GARNET_VCN5_CODEC_HEVC)
        return false;

    size_t written = 0u;
    uint32_t slices = 0u;

    if (nal_length_size == 1u || nal_length_size == 2u || nal_length_size == 4u) {
        size_t pos = 0u;
        while (pos + nal_length_size <= src_bytes) {
            uint32_t nalu_len = 0u;
            for (uint32_t k = 0; k < nal_length_size; ++k)
                nalu_len = (nalu_len << 8u) | (uint32_t)src[pos + k];
            pos += nal_length_size;
            if (nalu_len == 0u) continue;
            if (nalu_len > src_bytes - pos) return false;
            if (is_vcl_nal(codec, src[pos])) {
                if (slices >= max_slices) return false;
                if (written + 4u + nalu_len > dst_cap) return false;
                out_slice_offsets[slices++] = (uint32_t)written;
                dst[written++] = 0x00u;
                dst[written++] = 0x00u;
                dst[written++] = 0x00u;
                dst[written++] = 0x01u;
                memcpy(dst + written, src + pos, nalu_len);
                written += nalu_len;
            }
            pos += nalu_len;
        }
        if (pos != src_bytes) return false;
    } else if (nal_length_size == 0u) {
        size_t sc_len = 0u;
        size_t cur = find_annex_b_start(src, src_bytes, 0u, &sc_len);
        while (cur < src_bytes) {
            size_t payload = cur + sc_len;
            if (payload >= src_bytes) break;
            size_t next_sc_len = 0u;
            size_t next = find_annex_b_start(src, src_bytes, payload, &next_sc_len);
            size_t nalu_len = next - payload;
            if (nalu_len > 0u && is_vcl_nal(codec, src[payload])) {
                if (slices >= max_slices) return false;
                if (written + 4u + nalu_len > dst_cap) return false;
                out_slice_offsets[slices++] = (uint32_t)written;
                dst[written++] = 0x00u;
                dst[written++] = 0x00u;
                dst[written++] = 0x00u;
                dst[written++] = 0x01u;
                memcpy(dst + written, src + payload, nalu_len);
                written += nalu_len;
            }
            cur = next;
            sc_len = next_sc_len;
        }
    } else {
        return false;
    }

    if (slices == 0u || written == 0u) return false;
    *out_bytes = written;
    *out_slice_count = slices;
    return true;
}

/* ---- Shared Unified-Ring Decode Frame IB Emitter ---- */

static bool emit_unified_decode_ib(uint32_t *ib_words, uint32_t max_ib_words,
                                   uint32_t frame_flags,
                                   uint64_t msg_va, uint64_t target_va,
                                   uint64_t session_ctx_va, uint64_t bitstream_va,
                                   uint64_t codec_ctx_va, uint64_t table_va,
                                   uint32_t *out_ib_dwords) {
    if (!ib_words || max_ib_words < GARNET_VCN5_DEC_SESSION_IB_DW || !out_ib_dwords)
        return false;
    if ((msg_va & 255ull) || (session_ctx_va & 255ull) || (table_va & 255ull))
        return false;
    if (!target_va || !bitstream_va || codec_ctx_va != session_ctx_va + GARNET_VCN5_SESSION_CTX_BYTES)
        return false;

    memset(ib_words, 0, GARNET_VCN5_DEC_SESSION_IB_DW * sizeof(uint32_t));
    ib_words[0] = 16u;
    ib_words[1] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[2] = GARNET_VCN5_ENGINE_DECODE;
    ib_words[3] = GARNET_VCN5_DEC_SESSION_IB_DW * 4u;
    ib_words[4] = 140u;
    ib_words[5] = 1u;
    ib_words[6] = frame_flags;
    ib_words[7] = (uint32_t)(msg_va >> 32);
    ib_words[8] = (uint32_t)msg_va;
    ib_words[11] = (uint32_t)(target_va >> 32);
    ib_words[12] = (uint32_t)target_va;
    ib_words[13] = (uint32_t)(session_ctx_va >> 32);
    ib_words[14] = (uint32_t)session_ctx_va;
    ib_words[15] = (uint32_t)(bitstream_va >> 32);
    ib_words[16] = (uint32_t)bitstream_va;
    ib_words[17] = (uint32_t)(codec_ctx_va >> 32);
    ib_words[18] = (uint32_t)codec_ctx_va;
    /* Table address word matches rvcn_decode_buffer_t & garnet_vcn_ring.cpp:953:
     *   prob_tbl_buffer_address_hi/lo = frame[23..24] (AV1 Tier-2/Tier-3 / probability)
     *   it_sclr_table_buffer_address_hi/lo = frame[27..28] (H.264 / HEVC scaling) */
    if (frame_flags == GARNET_VCN5_DEC_FLAG_PROBABILITY ||
        frame_flags == GARNET_VCN5_DEC_FLAG_AV1_TIER3) {
        ib_words[23] = (uint32_t)(table_va >> 32);
        ib_words[24] = (uint32_t)table_va;
    } else {
        ib_words[27] = (uint32_t)(table_va >> 32);
        ib_words[28] = (uint32_t)table_va;
    }

    *out_ib_dwords = GARNET_VCN5_DEC_SESSION_IB_DW;
    return true;
}

#define GARNET_VCN5_DEC_MSG_HEADER_SIZE   40u
#define GARNET_VCN5_DEC_DECODE_OFFSET     72u
#define GARNET_VCN5_DEC_DECODE_T3_OFFSET  56u
#define GARNET_VCN5_DEC_DECODE_SIZE       188u
#define GARNET_VCN5_DEC_DPB_T2_OFFSET     260u
#define GARNET_VCN5_DEC_DPB_T2_SIZE       168u
#define GARNET_VCN5_DEC_CODEC_OFFSET      428u
#define GARNET_VCN5_DEC_CODEC_T3_OFFSET   244u
#define GARNET_VCN5_RDECODE_DITHER_RAND   2u

static bool validate_dec_surface_desc(const struct garnet_vcn5_dec_surface_desc *surf,
                                      uint32_t width, uint32_t height,
                                      uint32_t sample_bytes, bool tier3) {
    if (!surf || !width || !height || (sample_bytes != 1u && sample_bytes != 2u))
        return false;
    if (surf->db_y_pitch < width || surf->db_y_pitch > 65536u ||
        surf->db_aligned_height < height || (surf->db_aligned_height & 1u) != 0u ||
        surf->db_uv_pitch < (width + 1u) / 2u || surf->db_uv_pitch > 32768u)
        return false;
    const uint64_t min_db_luma = (uint64_t)surf->db_y_pitch * surf->db_aligned_height * sample_bytes;
    const uint64_t min_db_chroma = (uint64_t)surf->db_uv_pitch * 2ull * (surf->db_aligned_height / 2u) * sample_bytes;
    if (surf->db_luma_bytes < min_db_luma || surf->db_chroma_bytes < min_db_chroma ||
        surf->db_luma_bytes > UINT32_MAX - surf->db_chroma_bytes)
        return false;
    const uint32_t dt_y_rows = tier3
        ? align_up_u32(height, 16u / sample_bytes)
        : height;
    const uint32_t dt_uv_rows = tier3
        ? align_up_u32((height + 1u) / 2u, 8u)
        : (height + 1u) / 2u;
    const uint64_t min_dt_luma = (uint64_t)surf->dt_y_pitch * dt_y_rows * sample_bytes;
    const uint64_t min_dt_chroma = (uint64_t)surf->dt_uv_pitch * 2ull * dt_uv_rows * sample_bytes;
    if (surf->dt_y_pitch < width || surf->dt_y_pitch > 65536u ||
        surf->dt_uv_pitch < (width + 1u) / 2u || surf->dt_uv_pitch > 32768u ||
        surf->dt_chroma_offset < min_dt_luma ||
        surf->dt_chroma_offset > surf->dt_target_bytes ||
        min_dt_chroma > (uint64_t)surf->dt_target_bytes - surf->dt_chroma_offset)
        return false;
    if (tier3) {
        if ((surf->dt_y_pitch % 16u) != 0u || (surf->dt_uv_pitch % (16u / sample_bytes)) != 0u ||
            (surf->dt_chroma_offset & 255u) != 0u)
            return false;
    }
    return true;
}

static void fill_decode_header_and_common(uint8_t *msg_buf, uint32_t total_msg_bytes,
                                          uint32_t frame_flags, bool tier3,
                                          uint32_t codec_msg_type, uint32_t codec_msg_bytes,
                                          uint32_t stream_type, uint32_t session_handle,
                                          uint32_t width, uint32_t height,
                                          uint32_t bitstream_bytes,
                                          uint32_t codec_ctx_bytes,
                                          const struct garnet_vcn5_dec_surface_desc *surf,
                                          uint32_t dpb_array_size,
                                          uint64_t dpb_curr_va,
                                          const uint64_t *dpb_ref_vas, uint32_t dpb_ref_count) {
    memset(msg_buf, 0, total_msg_bytes);

    /* Exact layout validated by garnet_vcn_ring.cpp:976-1011:
     *   Tier-2 (num_buffers=3):
     *     [0..71]    rvcn_dec_message_header_t + 3 index entries (header_size=40)
     *     [72..259]  rvcn_dec_message_decode_t (188 bytes)
     *     [260..427] rvcn_dec_message_dynamic_dpb_t2_t (168 bytes)
     *     [428..]    codec message (AVC/HEVC/AV1)
     *   Tier-3 (AV1 UNIFIED_DT, num_buffers=2):
     *     [0..55]    rvcn_dec_message_header_t + 2 index entries (header_size=40)
     *     [56..243]  rvcn_dec_message_decode_t (188 bytes)
     *     [244..]    rvcn_dec_message_av1_t (3584 bytes) */
    const uint32_t decode_off = tier3 ? GARNET_VCN5_DEC_DECODE_T3_OFFSET : GARNET_VCN5_DEC_DECODE_OFFSET;
    const uint32_t codec_off = tier3 ? GARNET_VCN5_DEC_CODEC_T3_OFFSET : GARNET_VCN5_DEC_CODEC_OFFSET;

    rvcn_dec_message_header_t *hdr = (rvcn_dec_message_header_t *)msg_buf;
    rvcn_dec_message_decode_t *dec = (rvcn_dec_message_decode_t *)(msg_buf + decode_off);

    hdr->header_size = GARNET_VCN5_DEC_MSG_HEADER_SIZE;
    hdr->total_size = total_msg_bytes;
    hdr->num_buffers = tier3 ? 2u : 3u;
    hdr->msg_type = RDECODE_MSG_DECODE;
    hdr->stream_handle = session_handle;
    hdr->status_report_feedback_number = 0u; /* Required zero by garnet_vcn_ring.cpp:978 */

    /* Index 0: decode (offset 72 or 56, size 188) */
    hdr->index[0].message_id = RDECODE_MESSAGE_DECODE;
    hdr->index[0].offset = decode_off;
    hdr->index[0].size = GARNET_VCN5_DEC_DECODE_SIZE;
    hdr->index[0].filled = 0u;

    /* Index 1: codec message (offset 428 or 244) */
    hdr->index[1].message_id = codec_msg_type;
    hdr->index[1].offset = codec_off;
    hdr->index[1].size = codec_msg_bytes;
    hdr->index[1].filled = 0u;

    if (!tier3) {
        /* Index 2: dynamic DPB tier-2 (offset 260, size 168) */
        hdr->index[2].message_id = RDECODE_MESSAGE_DYNAMIC_DPB;
        hdr->index[2].offset = GARNET_VCN5_DEC_DPB_T2_OFFSET;
        hdr->index[2].size = GARNET_VCN5_DEC_DPB_T2_SIZE;
        hdr->index[2].filled = 0u;
    }

    dec->stream_type = stream_type;
    dec->decode_flags = tier3 ? RDECODE_FLAGS_UNIFIED_DT_MASK : RDECODE_FLAGS_USE_DYNAMIC_DPB_MASK;
    dec->width_in_samples = width;
    dec->height_in_samples = height;
    dec->bsd_size = bitstream_bytes;
    dec->dpb_size = 0u; /* Required zero by garnet_vcn_ring.cpp:1115 */
    dec->dt_size = surf->dt_target_bytes;
    dec->hw_ctxt_size = codec_ctx_bytes;
    dec->sw_ctxt_size = GARNET_VCN5_SESSION_CTX_BYTES;
    dec->decode_buffer_flags = frame_flags & ~GARNET_VCN5_DEC_FLAG_SESSION;
    dec->db_pitch = surf->db_y_pitch;
    dec->db_aligned_height = surf->db_aligned_height;
    /* VCN 5.0 Tier-2 DPB reference slots use GFX12 ADDR3_256B_2D tiling (ac_vcn_dec.c:2032,2070);
     * decode target output remains linear so zero-copy host/SDMA writeback is untiled. */
    dec->db_swizzle_mode = tier3 ? RDECODE_SW_MODE_LINEAR : RDECODE_VCN5_256B_D;
    dec->db_array_mode = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;
    dec->dt_pitch = surf->dt_y_pitch;
    dec->dt_uv_pitch = surf->dt_uv_pitch;
    dec->dt_swizzle_mode = RDECODE_SW_MODE_LINEAR;
    dec->dt_array_mode = RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11;
    dec->dt_chroma_top_offset = surf->dt_chroma_offset;
    dec->mif_wrc_en = 1u;
    dec->db_pitch_uv = surf->db_uv_pitch;

    if (!tier3) {
        rvcn_dec_message_dynamic_dpb_t2_t *dpb =
            (rvcn_dec_message_dynamic_dpb_t2_t *)(msg_buf + GARNET_VCN5_DEC_DPB_T2_OFFSET);
        dpb->dpbConfigFlags = 0u;
        dpb->dpbLumaPitch = surf->db_y_pitch;
        dpb->dpbLumaAlignedHeight = surf->db_aligned_height;
        dpb->dpbLumaAlignedSize = surf->db_luma_bytes;
        dpb->dpbChromaPitch = surf->db_uv_pitch;
        dpb->dpbChromaAlignedHeight = surf->db_aligned_height / 2u;
        dpb->dpbChromaAlignedSize = surf->db_chroma_bytes;
        dpb->dpbArraySize = (uint8_t)dpb_array_size;
        dpb->dpbCurrLo = (uint32_t)dpb_curr_va;
        dpb->dpbCurrHi = (uint32_t)(dpb_curr_va >> 32);
        for (uint32_t i = 0; i < dpb_ref_count && i < 16u; ++i) {
            dpb->dpbAddrLo[i] = (uint32_t)dpb_ref_vas[i];
            dpb->dpbAddrHi[i] = (uint32_t)(dpb_ref_vas[i] >> 32);
        }
    }
}

/* ---- 1. Real H.264 Decode Payload Builder (MIT Mesa build_avc_msg + get_h264_param) ---- */

bool garnet_vcn5_build_h264_dec_payload_ex(const struct garnet_vt_h264_parameters *params,
                                           const struct garnet_vt_h264_dpb *dpb,
                                           const uint8_t *annex_b, size_t annex_b_bytes,
                                           const uint32_t *slice_offsets, uint32_t slice_count,
                                           uint32_t session_handle,
                                           const struct garnet_vcn5_dec_surface_desc *surf,
                                           uint64_t msg_va, uint64_t target_va,
                                           uint64_t session_ctx_va, uint64_t bitstream_va,
                                           uint64_t codec_ctx_va, uint32_t codec_ctx_bytes,
                                           uint64_t table_va, const uint64_t dpb_slot_vas[17],
                                           uint32_t *ib_words, uint32_t max_ib_words,
                                           uint32_t *out_ib_dwords,
                                           uint8_t *msg_buf, size_t msg_buf_cap,
                                           uint8_t *table_buf, size_t table_buf_cap,
                                           struct garnet_vt_h264_dpb *out_next_dpb) {
    if (!params || !dpb || !annex_b || !annex_b_bytes || !slice_offsets || !slice_count ||
        !surf || !dpb_slot_vas || !msg_buf || msg_buf_cap < GARNET_VCN5_DEC_MSG_AVC_BYTES ||
        !table_buf || table_buf_cap < GARNET_VCN5_DEC_AVC_TABLE_BYTES || !out_next_dpb)
        return false;

    struct garnet_vt_h264_native_plan plan;
    if (garnet_vt_h264_plan_frame(params, annex_b, annex_b_bytes, slice_offsets, slice_count,
                                  dpb, &plan) != VK_SUCCESS)
        return false;

    const StdVideoH264SequenceParameterSet *sps = plan.sps;
    const StdVideoH264PictureParameterSet *pps = plan.pps;
    if (!sps || !pps || plan.setupSlot >= 17u) return false;
    if (sps->bit_depth_luma_minus8 != 0u || sps->bit_depth_chroma_minus8 != 0u ||
        sps->chroma_format_idc != STD_VIDEO_H264_CHROMA_FORMAT_IDC_420)
        return false;

    const uint32_t width = (sps->pic_width_in_mbs_minus1 + 1u) * 16u;
    const uint32_t height = (sps->pic_height_in_map_units_minus1 + 1u) * 16u;
    if (!validate_dec_surface_desc(surf, width, height, 1u, false))
        return false;
    const uint32_t dpb_array_size = sps->max_num_ref_frames;
    if (dpb_array_size > 16u || plan.refCount > dpb_array_size) return false;

    uint64_t ref_vas[16];
    memset(ref_vas, 0, sizeof(ref_vas));
    for (uint32_t i = 0; i < plan.refCount; ++i) {
        if (plan.refSlots[i] >= 17u || plan.refSlots[i] == plan.setupSlot ||
            !dpb_slot_vas[plan.refSlots[i]])
            return false;
        ref_vas[i] = dpb_slot_vas[plan.refSlots[i]];
    }
    const uint64_t curr_dpb_va = dpb_slot_vas[plan.setupSlot];
    if (!curr_dpb_va || (curr_dpb_va & 255ull)) return false;

    fill_decode_header_and_common(msg_buf, GARNET_VCN5_DEC_MSG_AVC_BYTES,
                                  GARNET_VCN5_DEC_FLAG_SCALING, false,
                                  RDECODE_MESSAGE_AVC, (uint32_t)sizeof(rvcn_dec_message_avc_t),
                                  GARNET_VCN5_DEC_STREAM_AVC, session_handle,
                                  width, height,
                                  (uint32_t)(annex_b_bytes - slice_offsets[0]),
                                  codec_ctx_bytes, surf,
                                  dpb_array_size, curr_dpb_va, ref_vas, plan.refCount);

    rvcn_dec_message_avc_t *msg =
        (rvcn_dec_message_avc_t *)(msg_buf + GARNET_VCN5_DEC_CODEC_OFFSET);
    memset(msg, 0, sizeof(*msg));

    switch (sps->profile_idc) {
    case STD_VIDEO_H264_PROFILE_IDC_BASELINE: msg->profile = RDECODE_H264_PROFILE_BASELINE; break;
    case STD_VIDEO_H264_PROFILE_IDC_MAIN:     msg->profile = RDECODE_H264_PROFILE_MAIN; break;
    case STD_VIDEO_H264_PROFILE_IDC_HIGH:     msg->profile = RDECODE_H264_PROFILE_HIGH; break;
    default: return false;
    }
    msg->level = h264_level_idc_from_std(sps->level_idc);

    msg->sps_info_flags |= ((uint32_t)sps->flags.direct_8x8_inference_flag)
                           << RDECODE_SPS_INFO_H264_DIRECT_8X8_INFERENCE_FLAG_SHIFT;
    msg->sps_info_flags |= ((uint32_t)sps->flags.mb_adaptive_frame_field_flag)
                           << RDECODE_SPS_INFO_H264_MB_ADAPTIVE_FRAME_FIELD_FLAG_SHIFT;
    msg->sps_info_flags |= ((uint32_t)sps->flags.frame_mbs_only_flag)
                           << RDECODE_SPS_INFO_H264_FRAME_MBS_ONLY_FLAG_SHIFT;
    msg->sps_info_flags |= ((uint32_t)sps->flags.delta_pic_order_always_zero_flag)
                           << RDECODE_SPS_INFO_H264_DELTA_PIC_ORDER_ALWAYS_ZERO_FLAG_SHIFT;
    msg->sps_info_flags |= ((uint32_t)sps->flags.gaps_in_frame_num_value_allowed_flag)
                           << RDECODE_SPS_INFO_H264_GAPS_IN_FRAME_NUM_VALUE_ALLOWED_FLAG_SHIFT;

    msg->pps_info_flags |= ((uint32_t)pps->flags.transform_8x8_mode_flag) << 0u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.redundant_pic_cnt_present_flag) << 1u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.constrained_intra_pred_flag) << 2u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.deblocking_filter_control_present_flag) << 3u;
    msg->pps_info_flags |= ((uint32_t)pps->weighted_bipred_idc & 3u) << 4u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.weighted_pred_flag) << 6u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.bottom_field_pic_order_in_frame_present_flag) << 7u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.entropy_coding_mode_flag) << 8u;

    msg->chroma_format = (uint8_t)sps->chroma_format_idc;
    msg->bit_depth_luma_minus8 = sps->bit_depth_luma_minus8;
    msg->bit_depth_chroma_minus8 = sps->bit_depth_chroma_minus8;
    msg->log2_max_frame_num_minus4 = sps->log2_max_frame_num_minus4;
    msg->pic_order_cnt_type = (uint8_t)sps->pic_order_cnt_type;
    msg->log2_max_pic_order_cnt_lsb_minus4 = sps->log2_max_pic_order_cnt_lsb_minus4;
    msg->num_ref_frames = sps->max_num_ref_frames;
    msg->pic_init_qp_minus26 = (uint8_t)pps->pic_init_qp_minus26;
    msg->pic_init_qs_minus26 = (uint8_t)pps->pic_init_qs_minus26;
    msg->chroma_qp_index_offset = (uint8_t)pps->chroma_qp_index_offset;
    msg->second_chroma_qp_index_offset = (uint8_t)pps->second_chroma_qp_index_offset;
    msg->num_slice_groups_minus1 = 0u;
    msg->slice_group_map_type = 0u;
    msg->num_ref_idx_l0_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
    msg->num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
    msg->slice_group_change_rate_minus1 = 0u;
    msg->frame_num = plan.picture.std.frame_num;
    msg->curr_field_order_cnt_list[0] = plan.picture.std.PicOrderCnt[0];
    msg->curr_field_order_cnt_list[1] = plan.picture.std.PicOrderCnt[1];
    msg->curr_pic_ref_frame_num = (uint8_t)plan.refCount;
    msg->decoded_pic_idx = (uint8_t)plan.setupSlot;

    memset(msg->ref_frame_list, 0xff, sizeof(msg->ref_frame_list));
    uint32_t used_for_ref = 0u;
    uint16_t non_existing = 0u;
    for (uint32_t i = 0; i < plan.refCount; ++i) {
        const StdVideoDecodeH264ReferenceInfo *ri = &plan.refInfos[i];
        msg->frame_num_list[i] = ri->FrameNum;
        msg->field_order_cnt_list[i][0] = ri->PicOrderCnt[0];
        msg->field_order_cnt_list[i][1] = ri->PicOrderCnt[1];
        msg->ref_frame_list[i] = (uint8_t)plan.refSlots[i];
        if (ri->flags.used_for_long_term_reference)
            msg->ref_frame_list[i] |= 0x80u;
        if (ri->flags.top_field_flag) used_for_ref |= (1u << (2u * i));
        if (ri->flags.bottom_field_flag) used_for_ref |= (1u << (2u * i + 1u));
        if (!ri->flags.top_field_flag && !ri->flags.bottom_field_flag)
            used_for_ref |= (3u << (2u * i));
        if (ri->flags.is_non_existing) non_existing |= (uint16_t)(1u << i);
    }
    msg->used_for_reference_flags = used_for_ref;
    msg->non_existing_frame_flags = non_existing;

    /* Populate rvcn_dec_avc_its_t scaling matrices in raster scan order (matching radv update_h264_scaling). */
    rvcn_dec_avc_its_t *its = (rvcn_dec_avc_its_t *)table_buf;
    memset(its, 0, sizeof(*its));
    for (unsigned i = 0; i < 6u; ++i) {
        for (unsigned j = 0; j < 16u; ++j)
            its->scaling_list_4x4[i][kZscanNormal16[j]] = plan.scaling4x4[i][j];
    }
    for (unsigned i = 0; i < 2u; ++i) {
        for (unsigned j = 0; j < 64u; ++j)
            its->scaling_list_8x8[i][kZscanNormal64[j]] = plan.scaling8x8[i][j];
    }

    if (!emit_unified_decode_ib(ib_words, max_ib_words, GARNET_VCN5_DEC_FLAG_SCALING,
                                msg_va, target_va, session_ctx_va,
                                bitstream_va + slice_offsets[0],
                                codec_ctx_va, table_va, out_ib_dwords))
        return false;

    *out_next_dpb = plan.nextDpb;
    return true;
}

bool garnet_vcn5_build_h264_dec_payload(const struct garnet_vt_h264_parameters *params,
                                        const struct garnet_vt_h264_dpb *dpb,
                                        const uint8_t *annex_b, size_t annex_b_bytes,
                                        const uint32_t *slice_offsets, uint32_t slice_count,
                                        uint32_t session_handle,
                                        uint32_t y_pitch, uint32_t uv_pitch, uint32_t chroma_offset,
                                        uint32_t target_bytes,
                                        uint64_t msg_va, uint64_t target_va,
                                        uint64_t session_ctx_va, uint64_t bitstream_va,
                                        uint64_t codec_ctx_va, uint32_t codec_ctx_bytes,
                                        uint64_t table_va, const uint64_t dpb_slot_vas[17],
                                        uint32_t *ib_words, uint32_t max_ib_words,
                                        uint32_t *out_ib_dwords,
                                        uint8_t *msg_buf, size_t msg_buf_cap,
                                        uint8_t *table_buf, size_t table_buf_cap,
                                        struct garnet_vt_h264_dpb *out_next_dpb) {
    if (!y_pitch || chroma_offset > target_bytes) return false;
    const uint32_t aligned_h = (chroma_offset / y_pitch) & ~15u;
    const struct garnet_vcn5_dec_surface_desc surf = {
        .db_y_pitch = y_pitch,
        .db_uv_pitch = uv_pitch,
        .db_aligned_height = aligned_h,
        .db_luma_bytes = chroma_offset,
        .db_chroma_bytes = target_bytes - chroma_offset,
        .dt_y_pitch = y_pitch,
        .dt_uv_pitch = uv_pitch,
        .dt_chroma_offset = chroma_offset,
        .dt_target_bytes = target_bytes,
    };
    return garnet_vcn5_build_h264_dec_payload_ex(
        params, dpb, annex_b, annex_b_bytes, slice_offsets, slice_count,
        session_handle, &surf, msg_va, target_va, session_ctx_va, bitstream_va,
        codec_ctx_va, codec_ctx_bytes, table_va, dpb_slot_vas,
        ib_words, max_ib_words, out_ib_dwords, msg_buf, msg_buf_cap,
        table_buf, table_buf_cap, out_next_dpb);
}

/* ---- 2. Real HEVC Decode Payload Builder (MIT Mesa build_hevc_msg + get_h265_param) ---- */

bool garnet_vcn5_build_hevc_dec_payload_ex(const struct garnet_vt_h265_parameters *params,
                                           const struct garnet_vt_h265_dpb *dpb,
                                           const uint8_t *annex_b, size_t annex_b_bytes,
                                           const uint32_t *slice_offsets, uint32_t slice_count,
                                           uint32_t session_handle, uint32_t bit_depth,
                                           const struct garnet_vcn5_dec_surface_desc *surf,
                                           uint64_t msg_va, uint64_t target_va,
                                           uint64_t session_ctx_va, uint64_t bitstream_va,
                                           uint64_t codec_ctx_va, uint32_t codec_ctx_bytes,
                                           uint64_t table_va, const uint64_t dpb_slot_vas[17],
                                           uint32_t *ib_words, uint32_t max_ib_words,
                                           uint32_t *out_ib_dwords,
                                           uint8_t *msg_buf, size_t msg_buf_cap,
                                           uint8_t *table_buf, size_t table_buf_cap,
                                           struct garnet_vt_h265_dpb *out_next_dpb) {
    if (!params || !dpb || !annex_b || !annex_b_bytes || !slice_offsets || !slice_count ||
        !surf || !dpb_slot_vas || !msg_buf || msg_buf_cap < GARNET_VCN5_DEC_MSG_HEVC_BYTES ||
        !table_buf || table_buf_cap < GARNET_VCN5_DEC_HEVC_TABLE_BYTES || !out_next_dpb)
        return false;

    struct garnet_vt_h265_native_plan plan;
    if (garnet_vt_h265_plan_frame(params, annex_b, annex_b_bytes, slice_offsets, slice_count,
                                  dpb, &plan) != VK_SUCCESS)
        return false;

    const StdVideoH265SequenceParameterSet *sps = plan.sps;
    const StdVideoH265PictureParameterSet *pps = plan.pps;
    if (!sps || !pps || plan.setupSlot >= 16u) return false;
    if (sps->chroma_format_idc != STD_VIDEO_H265_CHROMA_FORMAT_IDC_420 ||
        sps->bit_depth_luma_minus8 > 2u || sps->bit_depth_chroma_minus8 > 2u)
        return false;

    const uint32_t width = sps->pic_width_in_luma_samples;
    const uint32_t height = sps->pic_height_in_luma_samples;
    const uint32_t sample_bytes = (sps->bit_depth_luma_minus8 || sps->bit_depth_chroma_minus8) ? 2u : 1u;
    if (!validate_dec_surface_desc(surf, width, height, sample_bytes, false))
        return false;
    uint32_t dpb_array_size = plan.maxDecPicBufferingMinus1 + 1u;
    if (dpb_array_size > 15u) dpb_array_size = 15u;
    if (plan.refCount > dpb_array_size || plan.refCount > 15u) return false;

    uint64_t ref_vas[16];
    memset(ref_vas, 0, sizeof(ref_vas));
    uint8_t slot_to_list_idx[16];
    memset(slot_to_list_idx, 0xff, sizeof(slot_to_list_idx));
    for (uint32_t i = 0; i < plan.refCount; ++i) {
        uint32_t s = plan.refSlots[i];
        if (s >= 16u || s == plan.setupSlot || !dpb_slot_vas[s]) return false;
        ref_vas[i] = dpb_slot_vas[s];
        slot_to_list_idx[s] = (uint8_t)i;
    }
    const uint64_t curr_dpb_va = dpb_slot_vas[plan.setupSlot];
    if (!curr_dpb_va || (curr_dpb_va & 255ull)) return false;

    fill_decode_header_and_common(msg_buf, GARNET_VCN5_DEC_MSG_HEVC_BYTES,
                                  GARNET_VCN5_DEC_FLAG_SCALING, false,
                                  RDECODE_MESSAGE_HEVC, (uint32_t)sizeof(rvcn_dec_message_hevc_t),
                                  GARNET_VCN5_DEC_STREAM_HEVC, session_handle,
                                  width, height,
                                  (uint32_t)annex_b_bytes,
                                  codec_ctx_bytes, surf,
                                  dpb_array_size, curr_dpb_va, ref_vas, plan.refCount);

    rvcn_dec_message_hevc_t *msg =
        (rvcn_dec_message_hevc_t *)(msg_buf + GARNET_VCN5_DEC_CODEC_OFFSET);
    memset(msg, 0, sizeof(*msg));

    msg->sps_info_flags |= ((uint32_t)sps->flags.scaling_list_enabled_flag) << 0u;
    msg->sps_info_flags |= ((uint32_t)sps->flags.amp_enabled_flag) << 1u;
    msg->sps_info_flags |= ((uint32_t)sps->flags.sample_adaptive_offset_enabled_flag) << 2u;
    msg->sps_info_flags |= ((uint32_t)sps->flags.pcm_enabled_flag) << 3u;
    msg->sps_info_flags |= ((uint32_t)sps->flags.pcm_loop_filter_disabled_flag) << 4u;
    msg->sps_info_flags |= ((uint32_t)sps->flags.long_term_ref_pics_present_flag) << 5u;
    msg->sps_info_flags |= ((uint32_t)sps->flags.sps_temporal_mvp_enabled_flag) << 6u;
    msg->sps_info_flags |= ((uint32_t)sps->flags.strong_intra_smoothing_enabled_flag) << 7u;
    msg->sps_info_flags |= ((uint32_t)sps->flags.separate_colour_plane_flag) << 8u;
    msg->sps_info_flags |= (plan.picture.NumBitsForSTRefPicSetInSlice ? 1u : 0u) << 11u;

    msg->pps_info_flags |= ((uint32_t)pps->flags.dependent_slice_segments_enabled_flag) << 0u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.output_flag_present_flag) << 1u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.sign_data_hiding_enabled_flag) << 2u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.cabac_init_present_flag) << 3u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.constrained_intra_pred_flag) << 4u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.transform_skip_enabled_flag) << 5u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.cu_qp_delta_enabled_flag) << 6u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.pps_slice_chroma_qp_offsets_present_flag) << 7u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.weighted_pred_flag) << 8u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.weighted_bipred_flag) << 9u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.transquant_bypass_enabled_flag) << 10u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.tiles_enabled_flag) << 11u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.entropy_coding_sync_enabled_flag) << 12u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.uniform_spacing_flag) << 13u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.loop_filter_across_tiles_enabled_flag) << 14u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.pps_loop_filter_across_slices_enabled_flag) << 15u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.deblocking_filter_override_enabled_flag) << 16u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.pps_deblocking_filter_disabled_flag) << 17u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.lists_modification_present_flag) << 18u;
    msg->pps_info_flags |= ((uint32_t)pps->flags.slice_segment_header_extension_present_flag) << 19u;

    msg->chroma_format = (uint8_t)sps->chroma_format_idc;
    msg->bit_depth_luma_minus8 = sps->bit_depth_luma_minus8;
    msg->bit_depth_chroma_minus8 = sps->bit_depth_chroma_minus8;
    msg->log2_max_pic_order_cnt_lsb_minus4 = sps->log2_max_pic_order_cnt_lsb_minus4;
    msg->sps_max_dec_pic_buffering_minus1 = (uint8_t)plan.maxDecPicBufferingMinus1;
    msg->log2_min_luma_coding_block_size_minus3 = sps->log2_min_luma_coding_block_size_minus3;
    msg->log2_diff_max_min_luma_coding_block_size = sps->log2_diff_max_min_luma_coding_block_size;
    msg->log2_min_transform_block_size_minus2 = sps->log2_min_luma_transform_block_size_minus2;
    msg->log2_diff_max_min_transform_block_size = sps->log2_diff_max_min_luma_transform_block_size;
    msg->max_transform_hierarchy_depth_inter = sps->max_transform_hierarchy_depth_inter;
    msg->max_transform_hierarchy_depth_intra = sps->max_transform_hierarchy_depth_intra;
    if (sps->flags.pcm_enabled_flag) {
        msg->pcm_sample_bit_depth_luma_minus1 = sps->pcm_sample_bit_depth_luma_minus1;
        msg->pcm_sample_bit_depth_chroma_minus1 = sps->pcm_sample_bit_depth_chroma_minus1;
        msg->log2_min_pcm_luma_coding_block_size_minus3 = sps->log2_min_pcm_luma_coding_block_size_minus3;
        msg->log2_diff_max_min_pcm_luma_coding_block_size = sps->log2_diff_max_min_pcm_luma_coding_block_size;
    }
    msg->num_extra_slice_header_bits = pps->num_extra_slice_header_bits;
    msg->num_short_term_ref_pic_sets = sps->num_short_term_ref_pic_sets;
    msg->num_long_term_ref_pic_sps = sps->num_long_term_ref_pics_sps;
    msg->num_ref_idx_l0_default_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
    msg->num_ref_idx_l1_default_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
    msg->pps_cb_qp_offset = (int8_t)pps->pps_cb_qp_offset;
    msg->pps_cr_qp_offset = (int8_t)pps->pps_cr_qp_offset;
    msg->pps_beta_offset_div2 = (int8_t)pps->pps_beta_offset_div2;
    msg->pps_tc_offset_div2 = (int8_t)pps->pps_tc_offset_div2;
    msg->diff_cu_qp_delta_depth = pps->diff_cu_qp_delta_depth;
    msg->num_tile_columns_minus1 = pps->num_tile_columns_minus1;
    msg->num_tile_rows_minus1 = pps->num_tile_rows_minus1;
    msg->log2_parallel_merge_level_minus2 = pps->log2_parallel_merge_level_minus2;
    msg->st_rps_bits = plan.picture.NumBitsForSTRefPicSetInSlice;
    msg->init_qp_minus26 = (int8_t)pps->init_qp_minus26;
    msg->num_delta_pocs_ref_rps_idx = (uint8_t)plan.picture.NumDeltaPocsOfRefRpsIdx;
    msg->curr_idx = (uint8_t)plan.setupSlot;
    msg->curr_poc = plan.picture.PicOrderCntVal;
    msg->highestTid = 0xffu;
    msg->isNonRef = plan.picture.flags.IsReference ? 0u : 1u;

    if (sps->bit_depth_luma_minus8 || sps->bit_depth_chroma_minus8) {
        /* Kernel garnet_vcn_ring.cpp:1069 requires luma_10to8==0 && chroma_10to8==0; fail closed on 10->8! */
        if (bit_depth < 10u) return false;
        msg->p010_mode = 1u;
        msg->msb_mode = 1u;
    }

    for (unsigned i = 0; i < 19u; ++i)
        msg->column_width_minus1[i] = pps->column_width_minus1[i];
    for (unsigned i = 0; i < 21u; ++i)
        msg->row_height_minus1[i] = pps->row_height_minus1[i];

    memset(msg->ref_pic_list, 0x7f, sizeof(msg->ref_pic_list));
    for (uint32_t i = 0; i < plan.refCount; ++i) {
        msg->ref_pic_list[i] = (uint8_t)plan.refSlots[i];
        msg->poc_list[i] = plan.refInfos[i].PicOrderCntVal;
    }

    for (unsigned i = 0; i < 8u; ++i) {
        uint8_t b = plan.picture.RefPicSetStCurrBefore[i];
        uint8_t a = plan.picture.RefPicSetStCurrAfter[i];
        uint8_t l = plan.picture.RefPicSetLtCurr[i];
        if ((b != 0xffu && (b >= 16u || slot_to_list_idx[b] == 0xffu)) ||
            (a != 0xffu && (a >= 16u || slot_to_list_idx[a] == 0xffu)) ||
            (l != 0xffu && (l >= 16u || slot_to_list_idx[l] == 0xffu)))
            return false;
        msg->ref_pic_set_st_curr_before[i] = (b == 0xffu) ? 0xffu : slot_to_list_idx[b];
        msg->ref_pic_set_st_curr_after[i]  = (a == 0xffu) ? 0xffu : slot_to_list_idx[a];
        msg->ref_pic_set_lt_curr[i]        = (l == 0xffu) ? 0xffu : slot_to_list_idx[l];
    }

    memcpy(msg->ucScalingListDCCoefSizeID2, plan.scalingLists.ScalingListDCCoef16x16,
           sizeof(msg->ucScalingListDCCoefSizeID2));
    memcpy(msg->ucScalingListDCCoefSizeID3, plan.scalingLists.ScalingListDCCoef32x32,
           sizeof(msg->ucScalingListDCCoefSizeID3));

    rvcn_dec_hevc_its_t *its = (rvcn_dec_hevc_its_t *)table_buf;
    memset(its, 0, sizeof(*its));
    memcpy(its->scaling_list_4x4, plan.scalingLists.ScalingList4x4, sizeof(its->scaling_list_4x4));
    memcpy(its->scaling_list_8x8, plan.scalingLists.ScalingList8x8, sizeof(its->scaling_list_8x8));
    memcpy(its->scaling_list_16x16, plan.scalingLists.ScalingList16x16, sizeof(its->scaling_list_16x16));
    memcpy(its->scaling_list_32x32, plan.scalingLists.ScalingList32x32, sizeof(its->scaling_list_32x32));

    if (!emit_unified_decode_ib(ib_words, max_ib_words, GARNET_VCN5_DEC_FLAG_SCALING,
                                msg_va, target_va, session_ctx_va,
                                bitstream_va, codec_ctx_va, table_va, out_ib_dwords))
        return false;

    *out_next_dpb = plan.nextDpb;
    return true;
}

bool garnet_vcn5_build_hevc_dec_payload(const struct garnet_vt_h265_parameters *params,
                                        const struct garnet_vt_h265_dpb *dpb,
                                        const uint8_t *annex_b, size_t annex_b_bytes,
                                        const uint32_t *slice_offsets, uint32_t slice_count,
                                        uint32_t session_handle, uint32_t bit_depth,
                                        uint32_t y_pitch, uint32_t uv_pitch, uint32_t chroma_offset,
                                        uint32_t target_bytes,
                                        uint64_t msg_va, uint64_t target_va,
                                        uint64_t session_ctx_va, uint64_t bitstream_va,
                                        uint64_t codec_ctx_va, uint32_t codec_ctx_bytes,
                                        uint64_t table_va, const uint64_t dpb_slot_vas[17],
                                        uint32_t *ib_words, uint32_t max_ib_words,
                                        uint32_t *out_ib_dwords,
                                        uint8_t *msg_buf, size_t msg_buf_cap,
                                        uint8_t *table_buf, size_t table_buf_cap,
                                        struct garnet_vt_h265_dpb *out_next_dpb) {
    const uint32_t sample_bytes = (bit_depth >= 10u) ? 2u : 1u;
    if (!y_pitch || chroma_offset > target_bytes) return false;
    const uint32_t aligned_h = (chroma_offset / (y_pitch * sample_bytes)) & ~15u;
    const struct garnet_vcn5_dec_surface_desc surf = {
        .db_y_pitch = y_pitch,
        .db_uv_pitch = uv_pitch,
        .db_aligned_height = aligned_h,
        .db_luma_bytes = chroma_offset,
        .db_chroma_bytes = target_bytes - chroma_offset,
        .dt_y_pitch = y_pitch,
        .dt_uv_pitch = uv_pitch,
        .dt_chroma_offset = chroma_offset,
        .dt_target_bytes = target_bytes,
    };
    return garnet_vcn5_build_hevc_dec_payload_ex(
        params, dpb, annex_b, annex_b_bytes, slice_offsets, slice_count,
        session_handle, bit_depth, &surf, msg_va, target_va, session_ctx_va,
        bitstream_va, codec_ctx_va, codec_ctx_bytes, table_va, dpb_slot_vas,
        ib_words, max_ib_words, out_ib_dwords, msg_buf, msg_buf_cap,
        table_buf, table_buf_cap, out_next_dpb);
}

/* ---- 3. Real AV1 Decode Payload Builder (MIT Mesa build_av1_msg + get_av1_param) ---- */

void garnet_vcn5_init_av1_hw_ctx(uint8_t *hw_ctx_ptr, size_t hw_ctx_bytes) {
    garnet_vcn5_av1_init_probs_vcn5(hw_ctx_ptr, hw_ctx_bytes);
}

bool garnet_vcn5_build_av1_dec_payload_from_plan(const struct garnet_vt_av1_native_plan *plan,
                                                 size_t obu_len,
                                                 uint32_t session_handle, uint32_t bit_depth,
                                                 bool av1_tier3,
                                                 const struct garnet_vcn5_dec_surface_desc *surf,
                                                 uint64_t msg_va, uint64_t target_va,
                                                 uint64_t session_ctx_va, uint64_t bitstream_va,
                                                 uint64_t codec_ctx_va, uint32_t codec_ctx_bytes,
                                                 uint64_t table_va, const uint64_t dpb_slot_vas[9],
                                                 uint32_t *ib_words, uint32_t max_ib_words,
                                                 uint32_t *out_ib_dwords,
                                                 uint8_t *msg_buf, size_t msg_buf_cap,
                                                 uint8_t *table_buf, size_t table_buf_cap) {
    const uint32_t msg_bytes = av1_tier3 ? GARNET_VCN5_DEC_MSG_AV1_T3_BYTES : GARNET_VCN5_DEC_MSG_AV1_BYTES;
    if (!plan || plan->showExisting || !obu_len || !surf || !dpb_slot_vas ||
        !msg_buf || msg_buf_cap < msg_bytes ||
        !table_buf || table_buf_cap < GARNET_VCN5_DEC_AV1_TABLE_BYTES)
        return false;

    if (plan->setupSlot >= 9u || !plan->tileCount || plan->tileCount > 256u)
        return false;
    const uint64_t curr_dpb_va = dpb_slot_vas[plan->setupSlot];
    if (!curr_dpb_va || (curr_dpb_va & 255ull)) return false;

    const StdVideoAV1SequenceHeader *seq = &plan->sequence;
    const StdVideoDecodeAV1PictureInfo *pi = &plan->standard;
    const uint32_t seq_bd = plan->color.BitDepth >= 10u ? 10u : 8u;
    const uint32_t sample_bytes = (seq_bd > 8u) ? 2u : 1u;
    if (seq_bd > 8u && bit_depth < 10u) return false;
    const uint32_t max_w = seq->max_frame_width_minus_1 + 1u;
    const uint32_t max_h = seq->max_frame_height_minus_1 + 1u;
    if (!validate_dec_surface_desc(surf, plan->upscaledWidth, plan->height, sample_bytes, av1_tier3))
        return false;
    if (surf->db_y_pitch < max_w || surf->db_aligned_height < max_h ||
        surf->db_uv_pitch < (max_w + 1u) / 2u)
        return false;

    /* Build unique 8-slot ref_frame_map excluding curr_pic_idx (matching radv_video.c:1747-1764). */
    uint8_t ref_frame_map[8];
    uint64_t ref_vas[8];
    uint16_t used_slots = (uint16_t)(1u << plan->setupSlot);
    uint32_t map_idx = 0u;
    for (uint32_t s = 0; s < 9u && map_idx < 8u; ++s) {
        if ((plan->liveSlotMask & (1u << s)) && !(used_slots & (1u << s))) {
            if (!dpb_slot_vas[s] || (dpb_slot_vas[s] & 255ull)) return false;
            ref_frame_map[map_idx] = (uint8_t)s;
            ref_vas[map_idx] = dpb_slot_vas[s];
            used_slots |= (uint16_t)(1u << s);
            ++map_idx;
        }
    }
    for (uint32_t s = 0; s < 9u && map_idx < 8u; ++s) {
        if (!(used_slots & (1u << s))) {
            if (!dpb_slot_vas[s] || (dpb_slot_vas[s] & 255ull)) return false;
            ref_frame_map[map_idx] = (uint8_t)s;
            ref_vas[map_idx] = dpb_slot_vas[s];
            used_slots |= (uint16_t)(1u << s);
            ++map_idx;
        }
    }
    if (map_idx != 8u || used_slots != 0x1ffu) return false;

    /* Verify every active named reference slot is live and distinct from curr_pic_idx. */
    uint16_t mapped_ref_mask = 0u;
    if (!av1_tier3) {
        for (uint32_t i = 0; i < 8u; ++i)
            mapped_ref_mask |= (uint16_t)(1u << ref_frame_map[i]);
    } else {
        for (uint32_t s = 0; s < 9u; ++s) {
            if ((plan->liveSlotMask & (1u << s)) && s != plan->setupSlot)
                mapped_ref_mask |= (uint16_t)(1u << s);
        }
    }
    for (uint32_t i = 0; i < 7u; ++i) {
        if (plan->referenceNameSlotIndices[i] >= 0) {
            const uint32_t rslot = (uint32_t)plan->referenceNameSlotIndices[i];
            if (rslot >= 9u || rslot == plan->setupSlot || !(mapped_ref_mask & (1u << rslot)))
                return false;
        }
    }

    const uint32_t frame_flags = av1_tier3 ? GARNET_VCN5_DEC_FLAG_AV1_TIER3 : GARNET_VCN5_DEC_FLAG_PROBABILITY;
    fill_decode_header_and_common(msg_buf, msg_bytes,
                                  frame_flags, av1_tier3,
                                  RDECODE_MESSAGE_AV1, (uint32_t)sizeof(rvcn_dec_message_av1_t),
                                  GARNET_VCN5_DEC_STREAM_AV1, session_handle,
                                  plan->upscaledWidth, plan->height,
                                  (uint32_t)obu_len, codec_ctx_bytes, surf,
                                  8u, curr_dpb_va, ref_vas, 8u);

    rvcn_dec_message_av1_t *msg = (rvcn_dec_message_av1_t *)(msg_buf +
        (av1_tier3 ? GARNET_VCN5_DEC_CODEC_T3_OFFSET : GARNET_VCN5_DEC_CODEC_OFFSET));
    memset(msg, 0, sizeof(*msg));

    const uint32_t order_hint_bits = seq->flags.enable_order_hint ? (seq->order_hint_bits_minus_1 + 1u) : 0u;
    const uint8_t qm_y = plan->quant.flags.using_qmatrix ? plan->quant.qm_y : 0xffu;
    const uint8_t qm_u = plan->quant.flags.using_qmatrix ? plan->quant.qm_u : 0xffu;
    const uint8_t qm_v = plan->quant.flags.using_qmatrix ? plan->quant.qm_v : 0xffu;
    const uint32_t ref_frame_update = (pi->refresh_frame_flags != 0u) ? 1u : 0u;

    msg->frame_header_flags |= ((uint32_t)(plan->showFrame ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_SHOW_FRAME_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.disable_cdf_update ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_DISABLE_CDF_UPDATE_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(!pi->flags.disable_frame_end_update_cdf ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_REFRESH_FRAME_CONTEXT_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_INTRA_ONLY_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.allow_intrabc ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ALLOW_INTRABC_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.allow_high_precision_mv ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ALLOW_HIGH_PRECISION_MV_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(plan->color.flags.mono_chrome ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_MONOCHROME_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.skip_mode_present ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_SKIP_MODE_FLAG_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(qm_y != 0xffu ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_USING_QMATRIX_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(seq->flags.enable_filter_intra ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ENABLE_FILTER_INTRA_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(seq->flags.enable_intra_edge_filter ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ENABLE_INTRA_EDGE_FILTER_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(seq->flags.enable_interintra_compound ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ENABLE_INTERINTRA_COMPOUND_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(seq->flags.enable_masked_compound ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ENABLE_MASKED_COMPOUND_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.allow_warped_motion ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ALLOW_WARPED_MOTION_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(seq->flags.enable_dual_filter ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ENABLE_DUAL_FILTER_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(order_hint_bits != 0u ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ENABLE_ORDER_HINT_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(seq->flags.enable_jnt_comp ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ENABLE_JNT_COMP_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.use_ref_frame_mvs ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ALLOW_REF_FRAME_MVS_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.allow_screen_content_tools ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_ALLOW_SCREEN_CONTENT_TOOLS_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.force_integer_mv ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_CUR_FRAME_FORCE_INTEGER_MV_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(plan->loopFilter.flags.loop_filter_delta_enabled ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_MODE_REF_DELTA_ENABLED_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(plan->loopFilter.flags.loop_filter_delta_update ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_MODE_REF_DELTA_UPDATE_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.delta_q_present ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_DELTA_Q_PRESENT_FLAG_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.delta_lf_present ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_DELTA_LF_PRESENT_FLAG_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.reduced_tx_set ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_REDUCED_TX_SET_USED_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.segmentation_enabled ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_SEGMENTATION_ENABLED_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.segmentation_update_map ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_SEGMENTATION_UPDATE_MAP_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.segmentation_temporal_update ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_SEGMENTATION_TEMPORAL_UPDATE_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.delta_lf_multi ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_DELTA_LF_MULTI_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(pi->flags.is_motion_mode_switchable ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_SWITCHABLE_SKIP_MODE_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(!ref_frame_update ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_SKIP_REFERENCE_UPDATE_SHIFT);
    msg->frame_header_flags |= ((uint32_t)(!seq->flags.enable_ref_frame_mvs ? 1u : 0u)
                                << RDECODE_FRAME_HDR_INFO_AV1_DISABLE_REF_FRAME_MVS_SHIFT);

    msg->current_frame_id = pi->current_frame_id;
    msg->frame_offset = pi->OrderHint;
    msg->profile = (uint8_t)seq->seq_profile;
    msg->frame_type = (uint8_t)pi->frame_type;
    msg->primary_ref_frame = pi->primary_ref_frame;
    msg->curr_pic_idx = (uint8_t)plan->setupSlot;
    msg->sb_size = (uint8_t)seq->flags.use_128x128_superblock;
    msg->interp_filter = (uint8_t)pi->interpolation_filter;
    msg->filter_level[0] = plan->loopFilter.loop_filter_level[0];
    msg->filter_level[1] = plan->loopFilter.loop_filter_level[1];
    msg->filter_level_u = plan->loopFilter.loop_filter_level[2];
    msg->filter_level_v = plan->loopFilter.loop_filter_level[3];
    msg->sharpness_level = plan->loopFilter.loop_filter_sharpness;
    msg->mode_deltas[0] = plan->loopFilter.loop_filter_mode_deltas[0];
    msg->mode_deltas[1] = plan->loopFilter.loop_filter_mode_deltas[1];
    msg->base_qindex = plan->quant.base_q_idx;
    msg->y_dc_delta_q = plan->quant.DeltaQYDc;
    msg->u_dc_delta_q = plan->quant.DeltaQUDc;
    msg->v_dc_delta_q = plan->quant.DeltaQVDc;
    msg->u_ac_delta_q = plan->quant.DeltaQUAc;
    msg->v_ac_delta_q = plan->quant.DeltaQVAc;
    msg->qm_y = qm_y;
    msg->qm_u = qm_u;
    msg->qm_v = qm_v;
    msg->delta_q_res = (uint8_t)(1u << (pi->delta_q_res & 3u));
    msg->delta_lf_res = (uint8_t)(1u << (pi->delta_lf_res & 3u));
    msg->tile_cols = plan->tiles.TileCols;
    msg->tile_rows = plan->tiles.TileRows;
    msg->tx_mode = (uint8_t)pi->TxMode;
    msg->reference_mode = pi->flags.reference_select ? 2u : 0u;
    msg->chroma_format = plan->color.flags.mono_chrome ? 0u : 1u;
    msg->tile_size_bytes = 0xffu;
    msg->context_update_tile_id = plan->tiles.context_update_tile_id;
    msg->max_width = max_w;
    msg->max_height = max_h;
    msg->width = plan->codedWidth;
    msg->height = plan->height;
    msg->superres_upscaled_width = plan->upscaledWidth;
    msg->superres_scale_denominator = (uint8_t)(pi->flags.use_superres ? (9u + pi->coded_denom) : 8u);
    msg->order_hint_bits = (uint8_t)order_hint_bits;
    msg->bit_depth_luma_minus8 = (uint8_t)(seq_bd - 8u);
    msg->bit_depth_chroma_minus8 = (uint8_t)(seq_bd - 8u);
    if (seq_bd > 8u) {
        msg->p010_mode = 1u;
        msg->msb_mode = 1u;
    }

    const uint32_t sb_shift = seq->flags.use_128x128_superblock ? 5u : 4u;
    for (uint32_t i = 0; i <= plan->tiles.TileCols && i < 65u; ++i)
        msg->tile_col_start_sb[i] = (uint32_t)(plan->colStarts[i] >> sb_shift);
    for (uint32_t i = 0; i <= plan->tiles.TileRows && i < 65u; ++i)
        msg->tile_row_start_sb[i] = (uint32_t)(plan->rowStarts[i] >> sb_shift);

    for (uint32_t i = 0; i < 8u; ++i) {
        msg->ref_frame_map[i] = ref_frame_map[i];
        msg->ref_frame_offset[i] = 0u; /* Required zero by kernel validator garnet_vcn_ring.cpp:883 */
        msg->ref_deltas[i] = plan->loopFilter.loop_filter_ref_deltas[i];
        msg->global_motion[i].wmtype = plan->globalMotion.GmType[i];
        for (uint32_t j = 0; j < 6u; ++j)
            msg->global_motion[i].wmmat[j] = plan->globalMotion.gm_params[i][j];
    }

    for (uint32_t i = 0; i < 7u; ++i) {
        if (plan->referenceNameSlotIndices[i] < 0) {
            msg->frame_refs[i] = 0x7fu;
            msg->ref_frame_sign_bias[i] = 0u;
        } else {
            msg->frame_refs[i] = (uint8_t)plan->referenceNameSlotIndices[i];
            msg->ref_frame_sign_bias[i] = plan->refSlotSignBias[i];
        }
    }

    for (uint32_t i = 0; i < 8u; ++i) {
        int32_t seg_q = (int32_t)plan->quant.base_q_idx;
        if (plan->segmentation.FeatureEnabled[i] & 1u) {
            seg_q += plan->segmentation.FeatureData[i][0];
            if (seg_q < 0) seg_q = 0;
            if (seg_q > 255) seg_q = 255;
        }
        int32_t qidx = pi->flags.segmentation_enabled ? seg_q : (int32_t)plan->quant.base_q_idx;
        if (qidx == 0 && plan->quant.DeltaQYDc == 0 && plan->quant.DeltaQUDc == 0 &&
            plan->quant.DeltaQVDc == 0 && plan->quant.DeltaQUAc == 0 && plan->quant.DeltaQVAc == 0)
            msg->seg_lossless_flag |= (uint8_t)(1u << i);
        msg->feature_mask[i] = plan->segmentation.FeatureEnabled[i];
        for (uint32_t j = 0; j < 8u; ++j) {
            msg->feature_data[i][j] = plan->segmentation.FeatureData[i][j];
            if (plan->segmentation.FeatureEnabled[i] & (1u << j)) {
                msg->last_active_segid = (uint8_t)i;
                if (j >= 5u) msg->preskip_segid = 1u;
            }
        }
    }
    msg->coded_lossless = (msg->seg_lossless_flag == 0xffu) ? 1u : 0u;

    if (plan->hasCdef) {
        msg->cdef_damping = (uint8_t)(plan->cdef.cdef_damping_minus_3 + 3u);
        msg->cdef_bits = plan->cdef.cdef_bits;
        for (uint32_t i = 0; i < 8u; ++i) {
            msg->cdef_strengths[i] =
                (uint16_t)(((uint16_t)plan->cdef.cdef_y_pri_strength[i] << 2u) |
                           (plan->cdef.cdef_y_sec_strength[i] & 3u));
            msg->cdef_uv_strengths[i] =
                (uint16_t)(((uint16_t)plan->cdef.cdef_uv_pri_strength[i] << 2u) |
                           (plan->cdef.cdef_uv_sec_strength[i] & 3u));
        }
    } else {
        msg->cdef_damping = 3u;
    }

    if (plan->hasRestoration && pi->flags.UsesLr) {
        for (uint32_t i = 0; i < 3u; ++i) {
            msg->frame_restoration_type[i] = (uint8_t)plan->restoration.FrameRestorationType[i];
            msg->log2_restoration_unit_size_minus5[i] = (uint8_t)plan->restoration.LoopRestorationSize[i];
        }
    }

    for (uint32_t i = 0; i < plan->tileCount; ++i) {
        msg->tile_info[i].offset = plan->tileOffsets[i];
        msg->tile_info[i].size = plan->tileSizes[i];
    }

    rvcn_dec_av1_segment_fg_t *seg_fg = (rvcn_dec_av1_segment_fg_t *)table_buf;
    memset(seg_fg, 0, sizeof(*seg_fg));
    if (pi->flags.segmentation_enabled) {
        memcpy(seg_fg->seg.feature_data, plan->segmentation.FeatureData, sizeof(seg_fg->seg.feature_data));
        memcpy(seg_fg->seg.feature_mask, plan->segmentation.FeatureEnabled, sizeof(seg_fg->seg.feature_mask));
    }

    if (!emit_unified_decode_ib(ib_words, max_ib_words, frame_flags,
                                msg_va, target_va, session_ctx_va,
                                bitstream_va, codec_ctx_va, table_va, out_ib_dwords))
        return false;

    if (av1_tier3) {
        /* Emit RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER (0xC) matching garnet_vcn_ring.cpp:890-921.
         * Under UNIFIED_DT, any reference-refreshing frame MUST decode directly into curr_dpb_va
         * and omit setupSlot from the dynamic reflist (firmware never dual-writes a separate DPB slot). */
        if ((target_va & 255ull) != 0ull) return false;
        if (ref_frame_update != 0u && target_va != curr_dpb_va) return false;
        uint32_t t3_slots[9];
        uint32_t t3_count = 0u;
        for (uint32_t s = 0; s < 9u; ++s) {
            if ((plan->liveSlotMask & (1u << s)) && s != plan->setupSlot) {
                t3_slots[t3_count++] = s;
            }
        }
        const uint32_t total_dw = 43u + t3_count * 16u;
        if (max_ib_words < total_dw) return false;

        const uint32_t db_luma_exact = surf->db_y_pitch * surf->db_aligned_height * sample_bytes;
        const uint32_t db_chroma_h = surf->db_aligned_height / 2u;
        const uint32_t db_chroma_exact = surf->db_uv_pitch * 2u * db_chroma_h * sample_bytes;
        if ((surf->db_y_pitch % 16u) != 0u || (surf->db_aligned_height % (16u / sample_bytes)) != 0u ||
            (surf->db_uv_pitch % (16u / sample_bytes)) != 0u || (db_chroma_h % 8u) != 0u ||
            surf->db_luma_bytes < db_luma_exact || surf->db_chroma_bytes < db_chroma_exact ||
            (surf->db_luma_bytes & 255u) != 0u)
            return false;

        memset(ib_words + 39u, 0, (total_dw - 39u) * sizeof(uint32_t));
        ib_words[3] = total_dw * 4u;
        ib_words[39] = (total_dw - 39u) * 4u;
        ib_words[40] = RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER;
        ib_words[41] = ib_words[39] - 8u;
        ib_words[42] = t3_count;
        for (uint32_t i = 0; i < t3_count; ++i) {
            const uint32_t slot = t3_slots[i];
            const uint64_t luma_va = dpb_slot_vas[slot];
            const uint64_t chroma_va = luma_va + surf->db_luma_bytes;
            if (!luma_va || (luma_va & 255ull) || (chroma_va & 255ull)) return false;
            uint32_t *ref = ib_words + 43u + i * 16u;
            ref[0] = slot;
            ref[1] = surf->db_y_pitch;
            ref[2] = surf->db_aligned_height;
            ref[3] = db_luma_exact;
            ref[4] = (uint32_t)(luma_va >> 32);
            ref[5] = (uint32_t)luma_va;
            ref[6] = surf->db_uv_pitch;
            ref[7] = db_chroma_h;
            ref[8] = db_chroma_exact;
            ref[9] = (uint32_t)(chroma_va >> 32);
            ref[10] = (uint32_t)chroma_va;
        }
        *out_ib_dwords = total_dw;
    }

    return true;
}

bool garnet_vcn5_build_av1_dec_payload_ex(const struct garnet_vt_av1_parameters *params,
                                          const struct garnet_vt_av1_dpb *dpb,
                                          const uint8_t *obu_bytes, size_t obu_len,
                                          uint32_t coded_width, uint32_t coded_height,
                                          uint32_t session_handle, uint32_t bit_depth,
                                          bool av1_tier3,
                                          const struct garnet_vcn5_dec_surface_desc *surf,
                                          uint64_t msg_va, uint64_t target_va,
                                          uint64_t session_ctx_va, uint64_t bitstream_va,
                                          uint64_t codec_ctx_va, uint32_t codec_ctx_bytes,
                                          uint64_t table_va, const uint64_t dpb_slot_vas[9],
                                          uint32_t *ib_words, uint32_t max_ib_words,
                                          uint32_t *out_ib_dwords,
                                          uint8_t *msg_buf, size_t msg_buf_cap,
                                          uint8_t *table_buf, size_t table_buf_cap,
                                          struct garnet_vt_av1_dpb *out_next_dpb) {
    if (!params || !dpb || !obu_bytes || !obu_len || !out_next_dpb)
        return false;

    struct garnet_vt_av1_native_plan plan;
    VkExtent2D extent = { coded_width, coded_height };
    if (garnet_vt_av1_plan_frame(params, obu_bytes, obu_len, extent, dpb, &plan) != VK_SUCCESS)
        return false;

    if (!garnet_vcn5_build_av1_dec_payload_from_plan(
            &plan, obu_len, session_handle, bit_depth, av1_tier3, surf,
            msg_va, target_va, session_ctx_va, bitstream_va, codec_ctx_va,
            codec_ctx_bytes, table_va, dpb_slot_vas, ib_words, max_ib_words,
            out_ib_dwords, msg_buf, msg_buf_cap, table_buf, table_buf_cap))
        return false;

    *out_next_dpb = plan.nextDpb;
    return true;
}

bool garnet_vcn5_build_av1_dec_payload(const struct garnet_vt_av1_parameters *params,
                                       const struct garnet_vt_av1_dpb *dpb,
                                       const uint8_t *obu_bytes, size_t obu_len,
                                       uint32_t coded_width, uint32_t coded_height,
                                       uint32_t session_handle, uint32_t bit_depth,
                                       uint32_t y_pitch, uint32_t uv_pitch, uint32_t chroma_offset,
                                       uint32_t target_bytes,
                                       uint64_t msg_va, uint64_t target_va,
                                       uint64_t session_ctx_va, uint64_t bitstream_va,
                                       uint64_t codec_ctx_va, uint32_t codec_ctx_bytes,
                                       uint64_t table_va, const uint64_t dpb_slot_vas[9],
                                       uint32_t *ib_words, uint32_t max_ib_words,
                                       uint32_t *out_ib_dwords,
                                       uint8_t *msg_buf, size_t msg_buf_cap,
                                       uint8_t *table_buf, size_t table_buf_cap,
                                       struct garnet_vt_av1_dpb *out_next_dpb) {
    const uint32_t sample_bytes = (bit_depth >= 10u) ? 2u : 1u;
    if (!y_pitch || chroma_offset > target_bytes) return false;
    const uint32_t aligned_h = (chroma_offset / (y_pitch * sample_bytes)) & ~15u;
    const struct garnet_vcn5_dec_surface_desc surf = {
        .db_y_pitch = y_pitch,
        .db_uv_pitch = uv_pitch,
        .db_aligned_height = aligned_h,
        .db_luma_bytes = chroma_offset,
        .db_chroma_bytes = target_bytes - chroma_offset,
        .dt_y_pitch = y_pitch,
        .dt_uv_pitch = uv_pitch,
        .dt_chroma_offset = chroma_offset,
        .dt_target_bytes = target_bytes,
    };
    return garnet_vcn5_build_av1_dec_payload_ex(
        params, dpb, obu_bytes, obu_len, coded_width, coded_height,
        session_handle, bit_depth, false, &surf, msg_va, target_va,
        session_ctx_va, bitstream_va, codec_ctx_va, codec_ctx_bytes,
        table_va, dpb_slot_vas, ib_words, max_ib_words, out_ib_dwords,
        msg_buf, msg_buf_cap, table_buf, table_buf_cap, out_next_dpb);
}

/* ---- 4. Real H.264 / HEVC Encode Parameter Set Annex-B Serializers ---- */

size_t garnet_vcn5_serialize_h264_sps_pps(const struct garnet_vt_h264_encoder *enc,
                                          uint32_t width, uint32_t height,
                                          uint32_t profile_idc, uint32_t level_idc,
                                          bool cabac, bool full_range,
                                          uint8_t *out_buf, size_t out_cap) {
    if (!out_buf || out_cap < 32u || !width || !height) return 0u;

    uint32_t prof = profile_idc ? profile_idc : 100u;
    uint32_t lvl = level_idc ? level_idc : 41u;
    uint32_t log2_max_fn_m4 = 4u;
    uint32_t log2_max_poc_m4 = 4u;
    uint32_t max_refs = 1u;
    uint32_t mb_w = div_ceil_u32(width, 16u);
    uint32_t mb_h = div_ceil_u32(height, 16u);
    uint32_t crop_right = (mb_w * 16u - width) / 2u;
    uint32_t crop_bottom = (mb_h * 16u - height) / 2u;
    bool use_cabac = cabac;
    bool use_8x8 = (prof >= 100u);
    bool constrained_set1 = (prof == 66u || prof == 77u);
    bool vui_present = full_range;
    int32_t init_qp_m26 = 0;
    int32_t chroma_qp_off = 0;

    if (enc) {
        prof = (uint32_t)enc->sps.profile_idc;
        lvl = h264_level_idc_from_std(enc->sps.level_idc);
        log2_max_fn_m4 = enc->sps.log2_max_frame_num_minus4;
        log2_max_poc_m4 = enc->sps.log2_max_pic_order_cnt_lsb_minus4;
        max_refs = enc->sps.max_num_ref_frames ? enc->sps.max_num_ref_frames : 1u;
        mb_w = enc->sps.pic_width_in_mbs_minus1 + 1u;
        mb_h = enc->sps.pic_height_in_map_units_minus1 + 1u;
        crop_right = enc->sps.flags.frame_cropping_flag ? enc->sps.frame_crop_right_offset : 0u;
        crop_bottom = enc->sps.flags.frame_cropping_flag ? enc->sps.frame_crop_bottom_offset : 0u;
        use_cabac = enc->pps.flags.entropy_coding_mode_flag != 0;
        use_8x8 = enc->pps.flags.transform_8x8_mode_flag != 0;
        constrained_set1 = enc->sps.flags.constraint_set1_flag != 0;
        vui_present = enc->sps.flags.vui_parameters_present_flag != 0 && enc->sps.pSequenceParameterSetVui != NULL;
        init_qp_m26 = enc->pps.pic_init_qp_minus26;
        chroma_qp_off = enc->pps.chroma_qp_index_offset;
    }

    /* SPS (NALU type 7, nal_ref_idc 3 -> 0x67) */
    struct vcn5_rbsp_writer sps;
    uint8_t spsBytes[256];
    rw_init(&sps, spsBytes, sizeof(spsBytes));
    rw_put_bits(&sps, prof, 8u);
    rw_put_bits(&sps, (prof == 66u) ? 1u : 0u, 1u);   /* constraint_set0 */
    rw_put_bits(&sps, constrained_set1 ? 1u : 0u, 1u);/* constraint_set1 */
    rw_put_bits(&sps, 0u, 6u);                        /* constraint_set2..5 + reserved */
    rw_put_bits(&sps, lvl, 8u);
    rw_put_ue(&sps, 0u);                              /* seq_parameter_set_id */
    if (prof == 100u || prof == 110u || prof == 122u || prof == 244u) {
        rw_put_ue(&sps, 1u);                          /* chroma_format_idc = 4:2:0 */
        rw_put_ue(&sps, 0u);                          /* bit_depth_luma_minus8 */
        rw_put_ue(&sps, 0u);                          /* bit_depth_chroma_minus8 */
        rw_put_bits(&sps, 0u, 1u);                    /* qpprime_y_zero_transform_bypass_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* seq_scaling_matrix_present_flag */
    }
    rw_put_ue(&sps, log2_max_fn_m4);
    rw_put_ue(&sps, 0u);                              /* pic_order_cnt_type = 0 */
    rw_put_ue(&sps, log2_max_poc_m4);
    rw_put_ue(&sps, max_refs);
    rw_put_bits(&sps, 0u, 1u);                        /* gaps_in_frame_num_value_allowed_flag */
    rw_put_ue(&sps, mb_w - 1u);
    rw_put_ue(&sps, mb_h - 1u);
    rw_put_bits(&sps, 1u, 1u);                        /* frame_mbs_only_flag */
    rw_put_bits(&sps, 1u, 1u);                        /* direct_8x8_inference_flag */
    if (crop_right || crop_bottom) {
        rw_put_bits(&sps, 1u, 1u);
        rw_put_ue(&sps, 0u);
        rw_put_ue(&sps, crop_right);
        rw_put_ue(&sps, 0u);
        rw_put_ue(&sps, crop_bottom);
    } else {
        rw_put_bits(&sps, 0u, 1u);
    }
    if (vui_present) {
        bool vfr = enc && enc->sps.pSequenceParameterSetVui
                       ? (enc->sps.pSequenceParameterSetVui->flags.video_full_range_flag != 0)
                       : full_range;
        rw_put_bits(&sps, 1u, 1u);                    /* vui_parameters_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* aspect_ratio_info_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* overscan_info_present_flag */
        rw_put_bits(&sps, 1u, 1u);                    /* video_signal_type_present_flag */
        rw_put_bits(&sps, 5u, 3u);                    /* video_format = unspecified */
        rw_put_bits(&sps, vfr ? 1u : 0u, 1u);         /* video_full_range_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* colour_description_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* chroma_loc_info_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* timing_info_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* nal_hrd_parameters_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* vcl_hrd_parameters_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* pic_struct_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* bitstream_restriction_flag */
    } else {
        rw_put_bits(&sps, 0u, 1u);
    }
    rw_trailing_bits(&sps);

    /* PPS (NALU type 8, nal_ref_idc 3 -> 0x68) */
    struct vcn5_rbsp_writer pps;
    uint8_t ppsBytes[256];
    rw_init(&pps, ppsBytes, sizeof(ppsBytes));
    rw_put_ue(&pps, 0u);                              /* pic_parameter_set_id */
    rw_put_ue(&pps, 0u);                              /* seq_parameter_set_id */
    rw_put_bits(&pps, use_cabac ? 1u : 0u, 1u);       /* entropy_coding_mode_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* bottom_field_pic_order_in_frame_present_flag */
    rw_put_ue(&pps, 0u);                              /* num_slice_groups_minus1 */
    rw_put_ue(&pps, 0u);                              /* num_ref_idx_l0_default_active_minus1 */
    rw_put_ue(&pps, 0u);                              /* num_ref_idx_l1_default_active_minus1 */
    rw_put_bits(&pps, 0u, 1u);                        /* weighted_pred_flag */
    rw_put_bits(&pps, 0u, 2u);                        /* weighted_bipred_idc */
    rw_put_se(&pps, init_qp_m26);
    rw_put_se(&pps, 0);                               /* pic_init_qs_minus26 */
    rw_put_se(&pps, chroma_qp_off);
    rw_put_bits(&pps, 1u, 1u);                        /* deblocking_filter_control_present_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* constrained_intra_pred_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* redundant_pic_cnt_present_flag */
    if (prof >= 100u && use_8x8) {
        rw_put_bits(&pps, 1u, 1u);                    /* transform_8x8_mode_flag */
        rw_put_bits(&pps, 0u, 1u);                    /* pic_scaling_matrix_present_flag */
        rw_put_se(&pps, chroma_qp_off);               /* second_chroma_qp_index_offset */
    }
    rw_trailing_bits(&pps);

    const uint8_t sps_hdr = 0x67u;
    const uint8_t pps_hdr = 0x68u;
    size_t n1 = rw_emit_annex_b_nal(&sps_hdr, 1u, &sps, out_buf, out_cap);
    if (!n1) return 0u;
    size_t n2 = rw_emit_annex_b_nal(&pps_hdr, 1u, &pps, out_buf + n1, out_cap - n1);
    if (!n2) return 0u;
    return n1 + n2;
}


size_t garnet_vcn5_serialize_hevc_vps_sps_pps(const struct garnet_vt_h265_encoder *enc,
                                              uint32_t width, uint32_t height,
                                              uint32_t bit_depth, uint32_t level_idc,
                                              bool full_range,
                                              uint8_t *out_buf, size_t out_cap) {
    if (!out_buf || out_cap < 64u || !width || !height) return 0u;

    const bool is10 = (enc ? enc->sps.bit_depth_luma_minus8 > 0u : bit_depth >= 10u);
    const uint32_t prof = is10 ? 2u : 1u;
    const uint32_t lvl = enc ? h265_level_idc_from_std(enc->profile.general_level_idc)
                             : (level_idc ? level_idc : 120u);
    const uint32_t coded_w = enc ? enc->sps.pic_width_in_luma_samples : align_up_u32(width, 64u);
    const uint32_t coded_h = enc ? enc->sps.pic_height_in_luma_samples : align_up_u32(height, 16u);
    const uint32_t crop_r = (coded_w > width) ? ((coded_w - width) / 2u) : 0u;
    const uint32_t crop_b = (coded_h > height) ? ((coded_h - height) / 2u) : 0u;

    /* VPS (NALU type 32 -> 0x40 0x01) */
    struct vcn5_rbsp_writer vps;
    uint8_t vpsBytes[256];
    rw_init(&vps, vpsBytes, sizeof(vpsBytes));
    rw_put_bits(&vps, 0u, 4u);                        /* vps_video_parameter_set_id */
    rw_put_bits(&vps, 3u, 2u);                        /* base/internal flags */
    rw_put_bits(&vps, 0u, 6u);                        /* vps_max_layers_minus1 */
    rw_put_bits(&vps, 0u, 3u);                        /* vps_max_sub_layers_minus1 */
    rw_put_bits(&vps, 1u, 1u);                        /* vps_temporal_id_nesting_flag */
    rw_put_bits(&vps, 0xffffu, 16u);                  /* vps_reserved_0xffff_16bits */
    rw_hevc_ptl(&vps, prof, lvl);
    rw_put_bits(&vps, 0u, 1u);                        /* vps_sub_layer_ordering_info_present_flag */
    rw_put_ue(&vps, 1u);                              /* vps_max_dec_pic_buffering_minus1[0] */
    rw_put_ue(&vps, 0u);                              /* vps_max_num_reorder_pics[0] */
    rw_put_ue(&vps, 0u);                              /* vps_max_latency_increase_plus1[0] */
    rw_put_bits(&vps, 0u, 6u);                        /* vps_max_layer_id */
    rw_put_ue(&vps, 0u);                              /* vps_num_layer_sets_minus1 */
    rw_put_bits(&vps, 0u, 1u);                        /* vps_timing_info_present_flag */
    rw_put_bits(&vps, 0u, 1u);                        /* vps_extension_flag */
    rw_trailing_bits(&vps);

    /* SPS (NALU type 33 -> 0x42 0x01) */
    struct vcn5_rbsp_writer sps;
    uint8_t spsBytes[256];
    rw_init(&sps, spsBytes, sizeof(spsBytes));
    rw_put_bits(&sps, 0u, 4u);                        /* sps_video_parameter_set_id */
    rw_put_bits(&sps, 0u, 3u);                        /* sps_max_sub_layers_minus1 */
    rw_put_bits(&sps, 1u, 1u);                        /* sps_temporal_id_nesting_flag */
    rw_hevc_ptl(&sps, prof, lvl);
    rw_put_ue(&sps, 0u);                              /* sps_seq_parameter_set_id */
    rw_put_ue(&sps, 1u);                              /* chroma_format_idc = 4:2:0 */
    rw_put_ue(&sps, coded_w);
    rw_put_ue(&sps, coded_h);
    if (crop_r || crop_b) {
        rw_put_bits(&sps, 1u, 1u);                    /* conformance_window_flag */
        rw_put_ue(&sps, 0u);
        rw_put_ue(&sps, crop_r);
        rw_put_ue(&sps, 0u);
        rw_put_ue(&sps, crop_b);
    } else {
        rw_put_bits(&sps, 0u, 1u);
    }
    rw_put_ue(&sps, is10 ? 2u : 0u);                  /* bit_depth_luma_minus8 */
    rw_put_ue(&sps, is10 ? 2u : 0u);                  /* bit_depth_chroma_minus8 */
    rw_put_ue(&sps, 4u);                              /* log2_max_pic_order_cnt_lsb_minus4 */
    rw_put_bits(&sps, 0u, 1u);                        /* sps_sub_layer_ordering_info_present_flag */
    rw_put_ue(&sps, 1u);                              /* sps_max_dec_pic_buffering_minus1[0] */
    rw_put_ue(&sps, 0u);                              /* sps_max_num_reorder_pics[0] */
    rw_put_ue(&sps, 0u);                              /* sps_max_latency_increase_plus1[0] */
    rw_put_ue(&sps, 0u);                              /* log2_min_luma_coding_block_size_minus3 (8) */
    rw_put_ue(&sps, 3u);                              /* log2_diff_max_min_luma_coding_block_size (64) */
    rw_put_ue(&sps, 0u);                              /* log2_min_luma_transform_block_size_minus2 (4) */
    rw_put_ue(&sps, 3u);                              /* log2_diff_max_min_luma_transform_block_size (32) */
    rw_put_ue(&sps, 0u);                              /* max_transform_hierarchy_depth_inter */
    rw_put_ue(&sps, 0u);                              /* max_transform_hierarchy_depth_intra */
    rw_put_bits(&sps, 0u, 1u);                        /* scaling_list_enabled_flag */
    rw_put_bits(&sps, 0u, 1u);                        /* amp_enabled_flag */
    rw_put_bits(&sps, 0u, 1u);                        /* sample_adaptive_offset_enabled_flag */
    rw_put_bits(&sps, 0u, 1u);                        /* pcm_enabled_flag */
    rw_put_ue(&sps, 1u);                              /* num_short_term_ref_pic_sets = 1 */
    /* ST-RPS[0]: 1 negative pic (delta_poc = -1, used_by_curr = 1), 0 positive */
    rw_put_ue(&sps, 1u);                              /* num_negative_pics */
    rw_put_ue(&sps, 0u);                              /* num_positive_pics */
    rw_put_ue(&sps, 0u);                              /* delta_poc_s0_minus1[0] */
    rw_put_bits(&sps, 1u, 1u);                        /* used_by_curr_pic_s0_flag[0] */
    rw_put_bits(&sps, 0u, 1u);                        /* long_term_ref_pics_present_flag */
    rw_put_bits(&sps, 0u, 1u);                        /* sps_temporal_mvp_enabled_flag */
    rw_put_bits(&sps, 1u, 1u);                        /* strong_intra_smoothing_enabled_flag */
    if (full_range) {
        rw_put_bits(&sps, 1u, 1u);                    /* vui_parameters_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* aspect_ratio_info_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* overscan_info_present_flag */
        rw_put_bits(&sps, 1u, 1u);                    /* video_signal_type_present_flag */
        rw_put_bits(&sps, 5u, 3u);                    /* video_format */
        rw_put_bits(&sps, 1u, 1u);                    /* video_full_range_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* colour_description_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* chroma_loc_info_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* neutral_chroma_indication_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* field_seq_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* frame_field_info_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* default_display_window_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* vui_timing_info_present_flag */
        rw_put_bits(&sps, 0u, 1u);                    /* bitstream_restriction_flag */
    } else {
        rw_put_bits(&sps, 0u, 1u);
    }
    rw_put_bits(&sps, 0u, 1u);                        /* sps_extension_present_flag */
    rw_trailing_bits(&sps);

    /* PPS (NALU type 34 -> 0x44 0x01) */
    struct vcn5_rbsp_writer pps;
    uint8_t ppsBytes[256];
    rw_init(&pps, ppsBytes, sizeof(ppsBytes));
    rw_put_ue(&pps, 0u);                              /* pps_pic_parameter_set_id */
    rw_put_ue(&pps, 0u);                              /* pps_seq_parameter_set_id */
    rw_put_bits(&pps, 0u, 1u);                        /* dependent_slice_segments_enabled_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* output_flag_present_flag */
    rw_put_bits(&pps, 0u, 3u);                        /* num_extra_slice_header_bits */
    rw_put_bits(&pps, 0u, 1u);                        /* sign_data_hiding_enabled_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* cabac_init_present_flag */
    rw_put_ue(&pps, 0u);                              /* num_ref_idx_l0_default_active_minus1 */
    rw_put_ue(&pps, 0u);                              /* num_ref_idx_l1_default_active_minus1 */
    rw_put_se(&pps, 0);                               /* init_qp_minus26 */
    rw_put_bits(&pps, 0u, 1u);                        /* constrained_intra_pred_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* transform_skip_enabled_flag */
    const uint32_t cu_qp_delta_en = enc ? (enc->pps.flags.cu_qp_delta_enabled_flag ? 1u : 0u) : 1u;
    const uint32_t diff_cu_qp_delta_depth = enc ? (uint32_t)enc->pps.diff_cu_qp_delta_depth : 0u;
    const uint32_t lf_across = enc ? (enc->pps.flags.pps_loop_filter_across_slices_enabled_flag ? 1u : 0u) : 1u;
    rw_put_bits(&pps, cu_qp_delta_en, 1u);            /* cu_qp_delta_enabled_flag */
    if (cu_qp_delta_en) {
        rw_put_ue(&pps, diff_cu_qp_delta_depth);      /* diff_cu_qp_delta_depth */
    }
    rw_put_se(&pps, 0);                               /* pps_cb_qp_offset */
    rw_put_se(&pps, 0);                               /* pps_cr_qp_offset */
    rw_put_bits(&pps, 0u, 1u);                        /* pps_slice_chroma_qp_offsets_present_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* weighted_pred_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* weighted_bipred_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* transquant_bypass_enabled_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* tiles_enabled_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* entropy_coding_sync_enabled_flag */
    rw_put_bits(&pps, lf_across, 1u);                 /* pps_loop_filter_across_slices_enabled_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* deblocking_filter_control_present_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* pps_scaling_list_data_present_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* lists_modification_present_flag */
    rw_put_ue(&pps, 0u);                              /* log2_parallel_merge_level_minus2 */
    rw_put_bits(&pps, 0u, 1u);                        /* slice_segment_header_extension_present_flag */
    rw_put_bits(&pps, 0u, 1u);                        /* pps_extension_present_flag */
    rw_trailing_bits(&pps);

    const uint8_t vps_hdr[2] = {0x40u, 0x01u};
    const uint8_t sps_hdr[2] = {0x42u, 0x01u};
    const uint8_t pps_hdr[2] = {0x44u, 0x01u};
    size_t n1 = rw_emit_annex_b_nal(vps_hdr, 2u, &vps, out_buf, out_cap);
    if (!n1) return 0u;
    size_t n2 = rw_emit_annex_b_nal(sps_hdr, 2u, &sps, out_buf + n1, out_cap - n1);
    if (!n2) return 0u;
    size_t n3 = rw_emit_annex_b_nal(pps_hdr, 2u, &pps, out_buf + n1 + n2, out_cap - n1 - n2);
    if (!n3) return 0u;
    return n1 + n2 + n3;
}

/* ---- 5. Real VCN 5.0 Encode Session/RC Init & Per-Frame IB Builders ---- */

static void normalize_rc(const struct garnet_vcn5_encode_rc_params *in,
                         struct garnet_vcn5_encode_rc_params *out) {
    memset(out, 0, sizeof(*out));
    if (in) *out = *in;
    if (out->mode != GARNET_VCN5_RC_CQP && out->mode != GARNET_VCN5_RC_CBR &&
        out->mode != GARNET_VCN5_RC_VBR)
        out->mode = GARNET_VCN5_RC_CQP;
    if (!out->fps_num) out->fps_num = 30u;
    if (!out->fps_den) out->fps_den = 1u;
    if (out->qp_i <= 0 || out->qp_i > 51) out->qp_i = 24;
    if (out->qp_p <= 0 || out->qp_p > 51) out->qp_p = out->qp_i;
    if (out->min_qp <= 0 || out->min_qp > 51) out->min_qp = 1;
    if (out->max_qp <= 0 || out->max_qp > 51) out->max_qp = 51;
    if (out->min_qp > out->max_qp) out->min_qp = out->max_qp;
    if (out->initial_vbv_fullness > 64u) out->initial_vbv_fullness = 64u;
    if (out->mode != GARNET_VCN5_RC_CQP) {
        if (!out->target_bitrate) out->target_bitrate = 8000000u;
        if (out->peak_bitrate < out->target_bitrate) out->peak_bitrate = out->target_bitrate;
        if (!out->vbv_buffer_size) out->vbv_buffer_size = out->target_bitrate;
        if (!out->initial_vbv_fullness) out->initial_vbv_fullness = 64u;
    }
}

static bool emit_rc_per_pic(uint32_t *ib, uint32_t *p, uint32_t max_w,
                            const struct garnet_vcn5_encode_rc_params *rc, int32_t qp_override) {
    if (*p + 18u > max_w) return false;
    uint32_t qp_i = (uint32_t)((qp_override > 0 && qp_override <= 51) ? qp_override : rc->qp_i);
    uint32_t qp_p = (uint32_t)((qp_override > 0 && qp_override <= 51) ? qp_override : rc->qp_p);
    ib[(*p)++] = 72u;
    ib[(*p)++] = GARNET_VCN5_ENC_OP_RC_PER_PIC;
    ib[(*p)++] = qp_i;
    ib[(*p)++] = qp_p;
    ib[(*p)++] = qp_p;
    ib[(*p)++] = (uint32_t)rc->min_qp;
    ib[(*p)++] = (uint32_t)rc->max_qp;
    ib[(*p)++] = (uint32_t)rc->min_qp;
    ib[(*p)++] = (uint32_t)rc->max_qp;
    ib[(*p)++] = (uint32_t)rc->min_qp;
    ib[(*p)++] = (uint32_t)rc->max_qp;
    ib[(*p)++] = 0u; /* max_au_size_i */
    ib[(*p)++] = 0u; /* max_au_size_p */
    ib[(*p)++] = 0u; /* max_au_size_b */
    ib[(*p)++] = rc->filler_data ? 1u : 0u;
    ib[(*p)++] = 0u; /* skip_frame_enable */
    ib[(*p)++] = rc->enforce_hrd ? 1u : 0u;
    ib[(*p)++] = 0xffffffffu; /* qvbr_quality_level (required by garnet_vcn_ring.cpp:346) */
    return true;
}

static bool emit_slice_header_h264(uint32_t *ib, uint32_t *p, uint32_t max_w,
                                   const struct garnet_vcn5_encode_frame_desc *desc) {
    if (*p + 50u > max_w) return false;
    uint32_t tmpl[16];
    uint32_t inst[16];
    uint32_t nbits[16];
    memset(tmpl, 0, sizeof(tmpl));
    memset(inst, 0, sizeof(inst));
    memset(nbits, 0, sizeof(nbits));

    struct vcn5_bs_writer bw;
    bsw_init(&bw, tmpl, 16u);
    uint32_t inst_idx = 0u;
    uint32_t bits_copied = 0u;

    const bool is_idr = (desc->pic_type == GARNET_VCN5_ENC_PIC_IDR);
    const bool is_ref = desc->is_reference || is_idr;
    const uint32_t log2_max_fn = desc->h264_enc ? (desc->h264_enc->sps.log2_max_frame_num_minus4 + 4u) : 8u;
    const uint32_t log2_max_poc = desc->h264_enc ? (desc->h264_enc->sps.log2_max_pic_order_cnt_lsb_minus4 + 4u) : 8u;
    const bool cabac = desc->h264_enc ? (desc->h264_enc->pps.flags.entropy_coding_mode_flag != 0) : desc->cabac;
    const bool deblock_ctrl = desc->h264_enc ? (desc->h264_enc->pps.flags.deblocking_filter_control_present_flag != 0) : true;

    /* NAL unit header byte (0x65 IDR, 0x41 ref non-IDR, 0x01 non-ref) */
    bsw_put_bits(&bw, is_idr ? 0x65u : (is_ref ? 0x41u : 0x01u), 8u);
    bsw_flush_template_word(&bw);
    inst[inst_idx] = RENCODE_HEADER_INSTRUCTION_COPY;
    nbits[inst_idx] = bw.bits_output - bits_copied;
    bits_copied = bw.bits_output;
    ++inst_idx;

    inst[inst_idx++] = RENCODE_H264_HEADER_INST_FIRST_MB;

    /* slice_type: 7 (all-I) or 5 (all-P), pic_parameter_set_id = 0 */
    bsw_put_ue(&bw, is_idr ? 7u : 5u);
    bsw_put_ue(&bw, 0u);
    bsw_put_bits(&bw, desc->frame_num & ((1u << log2_max_fn) - 1u), log2_max_fn);
    if (is_idr) bsw_put_ue(&bw, desc->idr_pic_id);
    bsw_put_bits(&bw, (uint32_t)desc->poc & ((1u << log2_max_poc) - 1u), log2_max_poc);

    if (!is_idr) {
        bsw_put_bits(&bw, 0u, 1u); /* num_ref_idx_active_override_flag = 0 (matches PPS default 0 -> 1 L0 ref) */
        bsw_put_bits(&bw, 0u, 1u); /* ref_pic_list_modification_flag_l0 = 0 */
    }
    if (is_idr) {
        bsw_put_bits(&bw, 0u, 1u); /* no_output_of_prior_pics_flag */
        bsw_put_bits(&bw, 0u, 1u); /* long_term_reference_flag */
    } else if (is_ref) {
        bsw_put_bits(&bw, 0u, 1u); /* adaptive_ref_pic_marking_mode_flag */
    }
    if (!is_idr && cabac)
        bsw_put_ue(&bw, 0u);       /* cabac_init_idc */

    bsw_flush_template_word(&bw);
    inst[inst_idx] = RENCODE_HEADER_INSTRUCTION_COPY;
    nbits[inst_idx] = bw.bits_output - bits_copied;
    bits_copied = bw.bits_output;
    ++inst_idx;

    inst[inst_idx++] = RENCODE_H264_HEADER_INST_SLICE_QP_DELTA;

    if (deblock_ctrl) {
        bsw_put_ue(&bw, 0u);       /* disable_deblocking_filter_idc = 0 */
        bsw_put_se(&bw, 0);        /* slice_alpha_c0_offset_div2 */
        bsw_put_se(&bw, 0);        /* slice_beta_offset_div2 */
        bsw_flush_template_word(&bw);
        inst[inst_idx] = RENCODE_HEADER_INSTRUCTION_COPY;
        nbits[inst_idx] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ++inst_idx;
    }

    inst[inst_idx++] = RENCODE_HEADER_INSTRUCTION_END;
    if (bw.overflow || inst_idx > 16u) return false;

    ib[(*p)++] = 200u;
    ib[(*p)++] = GARNET_VCN5_ENC_OP_SLICE_HEADER;
    for (uint32_t i = 0; i < 16u; ++i) ib[(*p)++] = tmpl[i];
    for (uint32_t i = 0; i < 16u; ++i) {
        ib[(*p)++] = inst[i];
        ib[(*p)++] = nbits[i];
    }
    return true;
}

static bool emit_slice_header_hevc(uint32_t *ib, uint32_t *p, uint32_t max_w,
                                   const struct garnet_vcn5_encode_frame_desc *desc) {
    if (*p + 50u > max_w) return false;
    uint32_t tmpl[16];
    uint32_t inst[16];
    uint32_t nbits[16];
    memset(tmpl, 0, sizeof(tmpl));
    memset(inst, 0, sizeof(inst));
    memset(nbits, 0, sizeof(nbits));

    struct vcn5_bs_writer bw;
    bsw_init(&bw, tmpl, 16u);
    uint32_t inst_idx = 0u;
    uint32_t bits_copied = 0u;

    const bool is_idr = (desc->pic_type == GARNET_VCN5_ENC_PIC_IDR);
    const uint32_t nal_unit_type = is_idr ? 19u : 1u; /* IDR_W_RADL : TRAIL_R */
    const uint32_t log2_max_poc = desc->h265_enc ? (desc->h265_enc->sps.log2_max_pic_order_cnt_lsb_minus4 + 4u) : 8u;
    const uint32_t num_st_rps = desc->h265_enc ? desc->h265_enc->sps.num_short_term_ref_pic_sets : 1u;

    /* 2-byte HEVC NAL unit header */
    bsw_put_bits(&bw, 0u, 1u);
    bsw_put_bits(&bw, nal_unit_type, 6u);
    bsw_put_bits(&bw, 0u, 6u);
    bsw_put_bits(&bw, 1u, 3u); /* nuh_temporal_id_plus1 = 1 */
    bsw_flush_template_word(&bw);
    inst[inst_idx] = RENCODE_HEADER_INSTRUCTION_COPY;
    nbits[inst_idx] = bw.bits_output - bits_copied;
    bits_copied = bw.bits_output;
    ++inst_idx;

    inst[inst_idx++] = RENCODE_HEVC_HEADER_INST_FIRST_SLICE;

    if (is_idr) bsw_put_bits(&bw, 0u, 1u); /* no_output_of_prior_pics_flag */
    bsw_put_ue(&bw, 0u);                   /* slice_pic_parameter_set_id */
    bsw_flush_template_word(&bw);
    inst[inst_idx] = RENCODE_HEADER_INSTRUCTION_COPY;
    nbits[inst_idx] = bw.bits_output - bits_copied;
    bits_copied = bw.bits_output;
    ++inst_idx;

    inst[inst_idx++] = RENCODE_HEVC_HEADER_INST_SLICE_SEGMENT;
    inst[inst_idx++] = RENCODE_HEVC_HEADER_INST_DEP_SLICE_END;

    /* slice_type: 2 (I) or 1 (P) */
    bsw_put_ue(&bw, is_idr ? 2u : 1u);
    if (!is_idr) {
        bsw_put_bits(&bw, (uint32_t)desc->poc & ((1u << log2_max_poc) - 1u), log2_max_poc);
        if (num_st_rps > 0u) {
            bsw_put_bits(&bw, 1u, 1u); /* short_term_ref_pic_set_sps_flag = 1 */
            if (num_st_rps > 1u)
                bsw_put_bits(&bw, 0u, clog2_u32(num_st_rps));
        } else {
            bsw_put_bits(&bw, 0u, 1u); /* inline ST-RPS */
            bsw_put_ue(&bw, 1u);       /* num_negative_pics = 1 */
            bsw_put_ue(&bw, 0u);       /* num_positive_pics = 0 */
            bsw_put_ue(&bw, 0u);       /* delta_poc_s0_minus1 = 0 */
            bsw_put_bits(&bw, 1u, 1u); /* used_by_curr_pic_s0_flag = 1 */
        }
        bsw_put_bits(&bw, 0u, 1u);     /* num_ref_idx_active_override_flag = 0 */
        bsw_put_ue(&bw, 0u);           /* five_minus_max_num_merge_cand (MaxNumMergeCand = 5) */
    }

    bsw_flush_template_word(&bw);
    inst[inst_idx] = RENCODE_HEADER_INSTRUCTION_COPY;
    nbits[inst_idx] = bw.bits_output - bits_copied;
    bits_copied = bw.bits_output;
    ++inst_idx;

    inst[inst_idx++] = RENCODE_HEVC_HEADER_INST_SLICE_QP_DELTA;

    const bool lf_across = desc->h265_enc
                               ? (desc->h265_enc->pps.flags.pps_loop_filter_across_slices_enabled_flag != 0)
                               : true;
    if (lf_across) {
        /* pps_loop_filter_across_slices_enabled_flag = 1, deblocking enabled -> emit 1 bit */
        bsw_put_bits(&bw, 1u, 1u);         /* slice_loop_filter_across_slices_enabled_flag */
        bsw_flush_template_word(&bw);
        inst[inst_idx] = RENCODE_HEADER_INSTRUCTION_COPY;
        nbits[inst_idx] = bw.bits_output - bits_copied;
        bits_copied = bw.bits_output;
        ++inst_idx;
    }

    inst[inst_idx++] = RENCODE_HEADER_INSTRUCTION_END;
    if (bw.overflow || inst_idx > 16u) return false;

    ib[(*p)++] = 200u;
    ib[(*p)++] = GARNET_VCN5_ENC_OP_SLICE_HEADER;
    for (uint32_t i = 0; i < 16u; ++i) ib[(*p)++] = tmpl[i];
    for (uint32_t i = 0; i < 16u; ++i) {
        ib[(*p)++] = inst[i];
        ib[(*p)++] = nbits[i];
    }
    return true;
}

static uint32_t build_encode_rc_ib_impl(uint32_t *ib_words, uint32_t max_words,
                                        enum garnet_vcn5_codec codec,
                                        uint32_t coded_w, uint32_t coded_h,
                                        uint32_t pad_w, uint32_t pad_h,
                                        uint64_t session_ctx_va, uint32_t task_id,
                                        const struct garnet_vcn5_encode_rc_params *rc_in,
                                        bool include_session_init) {
    if (!ib_words || max_words < 80u || (session_ctx_va & 255ull)) return 0u;
    if (codec != GARNET_VCN5_CODEC_H264 && codec != GARNET_VCN5_CODEC_HEVC) return 0u;
    if (!coded_w || !coded_h || pad_w >= coded_w || pad_h >= coded_h) return 0u;

    struct garnet_vcn5_encode_rc_params rc;
    normalize_rc(rc_in, &rc);

    const uint32_t standard = (codec == GARNET_VCN5_CODEC_H264)
                                  ? GARNET_VCN5_ENC_STD_AVC
                                  : GARNET_VCN5_ENC_STD_HEVC;
    uint32_t p = 0u;

    /* Engine header */
    ib_words[p++] = 16u;
    ib_words[p++] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[p++] = GARNET_VCN5_ENGINE_ENCODE;
    ib_words[p++] = 0u;

    /* 0x01 Session Info */
    ib_words[p++] = 24u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_SESSION_INFO;
    ib_words[p++] = GARNET_VCN5_ENC_IFACE_VER;
    ib_words[p++] = (uint32_t)(session_ctx_va >> 32);
    ib_words[p++] = (uint32_t)session_ctx_va;
    ib_words[p++] = 0u;

    /* 0x02 Task Info (feedback = 0 for init/reinit) */
    uint32_t task_idx = p;
    ib_words[p++] = 20u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_TASK_INFO;
    ib_words[p++] = 0u;
    ib_words[p++] = task_id;
    ib_words[p++] = 0u;

    if (include_session_init) {
        /* 0x01000001 OP_INITIALIZE */
        ib_words[p++] = 8u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_INITIALIZE;
    }

    /* 0x03 Session Init (48 bytes) */
    ib_words[p++] = 48u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_SESSION_INIT;
    ib_words[p++] = standard;
    ib_words[p++] = coded_w;
    ib_words[p++] = coded_h;
    ib_words[p++] = pad_w;
    ib_words[p++] = pad_h;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;

    if (include_session_init) {
        /* 0x09 Quality Params (28 bytes zeros) */
        ib_words[p++] = 28u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_QUALITY;
        for (uint32_t i = 0; i < 5u; ++i) ib_words[p++] = 0u;

        /* 0x18 Latency (12 bytes) */
        ib_words[p++] = 12u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_LATENCY;
        ib_words[p++] = 0u;
    }

    /* 0x06 RC Session Init (16 bytes) */
    ib_words[p++] = 16u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_RC_SESSION;
    ib_words[p++] = (uint32_t)rc.mode;
    ib_words[p++] = rc.initial_vbv_fullness;

    /* 0x04 Layer Control (16 bytes) */
    ib_words[p++] = 16u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_LAYER_CTRL;
    ib_words[p++] = 1u;
    ib_words[p++] = 1u;

    /* 0x05 Layer Select (12 bytes) */
    ib_words[p++] = 12u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_LAYER_SELECT;
    ib_words[p++] = 0u;

    /* 0x07 RC Layer Init (40 bytes) */
    uint64_t avg_bits = ((uint64_t)rc.target_bitrate * rc.fps_den) / rc.fps_num;
    uint64_t peak_bits_int = ((uint64_t)rc.peak_bitrate * rc.fps_den) / rc.fps_num;
    ib_words[p++] = 40u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_RC_LAYER;
    ib_words[p++] = rc.target_bitrate;
    ib_words[p++] = rc.peak_bitrate;
    ib_words[p++] = rc.fps_num;
    ib_words[p++] = rc.fps_den;
    ib_words[p++] = rc.vbv_buffer_size;
    ib_words[p++] = (uint32_t)(avg_bits > UINT32_MAX ? UINT32_MAX : avg_bits);
    ib_words[p++] = (uint32_t)(peak_bits_int > UINT32_MAX ? UINT32_MAX : peak_bits_int);
    ib_words[p++] = 0u;

    /* 0x08 RC Per Pic (72 bytes) */
    if (!emit_rc_per_pic(ib_words, &p, max_words, &rc, rc.qp_i)) return 0u;

    /* 0x01000004 INIT_RC + 0x01000005 INIT_RC_VBV (+ 0x01000006 PRESET_SPEED on session open) */
    const uint32_t tail_words = include_session_init ? 6u : 4u;
    if (p + tail_words > max_words) return 0u;
    ib_words[p++] = 8u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_INIT_RC;
    ib_words[p++] = 8u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_INIT_RC_VBV;
    if (include_session_init) {
        ib_words[p++] = 8u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_PRESET_SPEED;
    }

    ib_words[3] = p * 4u;
    ib_words[task_idx + 2u] = (p - task_idx) * 4u;
    return p;
}

uint32_t garnet_vcn5_build_encode_init_rc_ib(uint32_t *ib_words, uint32_t max_words,
                                             enum garnet_vcn5_codec codec,
                                             uint32_t coded_w, uint32_t coded_h,
                                             uint32_t pad_w, uint32_t pad_h,
                                             uint64_t session_ctx_va, uint32_t task_id,
                                             const struct garnet_vcn5_encode_rc_params *rc_in) {
    return build_encode_rc_ib_impl(ib_words, max_words, codec, coded_w, coded_h, pad_w, pad_h,
                                   session_ctx_va, task_id, rc_in, true);
}

uint32_t garnet_vcn5_build_encode_reinit_rc_ib(uint32_t *ib_words, uint32_t max_words,
                                               enum garnet_vcn5_codec codec,
                                               uint32_t coded_w, uint32_t coded_h,
                                               uint32_t pad_w, uint32_t pad_h,
                                               uint64_t session_ctx_va, uint32_t task_id,
                                               const struct garnet_vcn5_encode_rc_params *rc_in) {
    return build_encode_rc_ib_impl(ib_words, max_words, codec, coded_w, coded_h, pad_w, pad_h,
                                   session_ctx_va, task_id, rc_in, false);
}

uint32_t garnet_vcn5_build_encode_frame_ib(uint32_t *ib_words, uint32_t max_words,
                                           const struct garnet_vcn5_encode_frame_desc *desc) {
    if (!ib_words || !desc || max_words < 1300u) return 0u;
    if (desc->codec != GARNET_VCN5_CODEC_H264 && desc->codec != GARNET_VCN5_CODEC_HEVC) return 0u;
    if (!desc->coded_width || !desc->coded_height || desc->pad_width >= desc->coded_width ||
        desc->pad_height >= desc->coded_height)
        return 0u;
    if ((desc->session_ctx_va & 255ull) || !desc->in_luma_va || !desc->in_chroma_va ||
        !desc->bs_va || !desc->bs_size || !desc->fb_va || !desc->allowed_max_bs ||
        desc->allowed_max_bs > desc->bs_size || desc->recon_idx >= 2u ||
        !desc->num_recon_slots || desc->num_recon_slots > 2u)
        return 0u;
    if (desc->codec == GARNET_VCN5_CODEC_H264 && desc->bit_depth > 8u) return 0u;
    if (desc->pic_type == GARNET_VCN5_ENC_PIC_P &&
        (desc->ref_l0_idx >= desc->num_recon_slots || desc->ref_l0_idx == desc->recon_idx))
        return 0u;

    struct garnet_vcn5_encode_rc_params rc;
    normalize_rc(&desc->rc, &rc);

    const uint32_t standard = (desc->codec == GARNET_VCN5_CODEC_H264)
                                  ? GARNET_VCN5_ENC_STD_AVC
                                  : GARNET_VCN5_ENC_STD_HEVC;
    const uint32_t depth_flag = (desc->bit_depth >= 10u) ? 1u : 0u;
    uint32_t p = 0u;

    /* Engine info header */
    ib_words[p++] = 16u;
    ib_words[p++] = GARNET_VCN5_PKT_ENGINE_INFO;
    ib_words[p++] = GARNET_VCN5_ENGINE_ENCODE;
    ib_words[p++] = 0u;

    /* 0x01 Session Info */
    ib_words[p++] = 24u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_SESSION_INFO;
    ib_words[p++] = GARNET_VCN5_ENC_IFACE_VER;
    ib_words[p++] = (uint32_t)(desc->session_ctx_va >> 32);
    ib_words[p++] = (uint32_t)desc->session_ctx_va;
    ib_words[p++] = 0u;

    /* 0x02 Task Info (feedback = 1) */
    uint32_t task_idx = p;
    ib_words[p++] = 20u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_TASK_INFO;
    ib_words[p++] = 0u;
    ib_words[p++] = desc->task_id;
    ib_words[p++] = 1u;

    /* 0x03 Session Init (48 bytes) */
    ib_words[p++] = 48u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_SESSION_INIT;
    ib_words[p++] = standard;
    ib_words[p++] = desc->coded_width;
    ib_words[p++] = desc->coded_height;
    ib_words[p++] = desc->pad_width;
    ib_words[p++] = desc->pad_height;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;

    /* 0x05 Layer Select */
    ib_words[p++] = 12u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_LAYER_SELECT;
    ib_words[p++] = 0u;

    /* 0x08 RC Per Pic (72 bytes) */
    if (!emit_rc_per_pic(ib_words, &p, max_words, &rc, desc->qp)) return 0u;

    if (desc->codec == GARNET_VCN5_CODEC_H264) {
        const uint32_t mbs = div_ceil_u32(desc->coded_width, 16u) * div_ceil_u32(desc->coded_height, 16u);
        const uint32_t prof = desc->h264_enc ? (uint32_t)desc->h264_enc->sps.profile_idc
                                             : (desc->profile_idc ? desc->profile_idc : 100u);
        const uint32_t lvl = desc->h264_enc ? h264_level_idc_from_std(desc->h264_enc->sps.level_idc)
                                            : (desc->level_idc ? desc->level_idc : 41u);
        const bool cabac = desc->h264_enc ? (desc->h264_enc->pps.flags.entropy_coding_mode_flag != 0) : desc->cabac;
        const bool t8x8 = desc->h264_enc ? (desc->h264_enc->pps.flags.transform_8x8_mode_flag != 0) : (prof >= 100u);

        /* 0x00200001 Slice Control H.264 (16 bytes, mode=0 FIXED_MBS) */
        ib_words[p++] = 16u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_H264_SLICE;
        ib_words[p++] = 0u;
        ib_words[p++] = mbs;

        /* 0x00200002 Spec Misc H.264 (48 bytes) */
        ib_words[p++] = 48u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_H264_SPEC;
        ib_words[p++] = 0u;           /* constrained_intra_pred */
        ib_words[p++] = cabac ? 1u : 0u;
        ib_words[p++] = 0u;           /* cabac_init_idc */
        ib_words[p++] = t8x8 ? 1u : 0u;
        ib_words[p++] = 1u;           /* half_pel */
        ib_words[p++] = 1u;           /* quarter_pel */
        ib_words[p++] = prof;
        ib_words[p++] = lvl;
        ib_words[p++] = 0u;           /* b_picture_enabled */
        ib_words[p++] = 0u;           /* weighted_bipred_idc */

        /* 0x00200004 Deblocking Filter H.264 (28 bytes) */
        ib_words[p++] = 28u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_H264_DEBLOCK;
        ib_words[p++] = 0u;
        ib_words[p++] = 0u;
        ib_words[p++] = 0u;
        ib_words[p++] = 0u;
        ib_words[p++] = 0u;

        /* 0x0b Slice Header (200 bytes) */
        if (!emit_slice_header_h264(ib_words, &p, max_words, desc)) return 0u;
    } else {
        const uint32_t ctbs = div_ceil_u32(desc->coded_width, 64u) * div_ceil_u32(desc->coded_height, 64u);
        const uint32_t min_cb = desc->h265_enc ? desc->h265_enc->sps.log2_min_luma_coding_block_size_minus3 : 0u;
        const uint32_t strong_intra = desc->h265_enc ? desc->h265_enc->sps.flags.strong_intra_smoothing_enabled_flag : 1u;
        const uint32_t cu_qp_delta = desc->h265_enc ? desc->h265_enc->pps.flags.cu_qp_delta_enabled_flag : 1u;

        /* 0x00100001 Slice Control HEVC (20 bytes, mode=0 FIXED_CTBS) */
        ib_words[p++] = 20u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_HEVC_SLICE;
        ib_words[p++] = 0u;
        ib_words[p++] = ctbs;
        ib_words[p++] = ctbs;

        /* 0x00100002 Spec Misc HEVC (48 bytes) */
        ib_words[p++] = 48u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_HEVC_SPEC;
        ib_words[p++] = min_cb;
        ib_words[p++] = 1u;           /* !amp_enabled */
        ib_words[p++] = strong_intra;
        ib_words[p++] = 0u;           /* constrained_intra_pred */
        ib_words[p++] = 0u;           /* cabac_init_flag */
        ib_words[p++] = 1u;           /* half_pel */
        ib_words[p++] = 1u;           /* quarter_pel */
        ib_words[p++] = 1u;           /* !transform_skip_enabled */
        ib_words[p++] = 0u;           /* reserved (VCN5) */
        ib_words[p++] = cu_qp_delta;

        const bool lf_across = desc->h265_enc
                                   ? (desc->h265_enc->pps.flags.pps_loop_filter_across_slices_enabled_flag != 0)
                                   : true;

        /* 0x00100003 Deblocking Filter HEVC (36 bytes) */
        ib_words[p++] = 36u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_HEVC_DEBLOCK;
        ib_words[p++] = lf_across ? 1u : 0u; /* loop_filter_across_slices_enabled */
        ib_words[p++] = 0u;           /* deblocking_filter_disabled */
        ib_words[p++] = 0u;           /* beta_offset_div2 */
        ib_words[p++] = 0u;           /* tc_offset_div2 */
        ib_words[p++] = 0u;           /* cb_qp_offset */
        ib_words[p++] = 0u;           /* cr_qp_offset */
        ib_words[p++] = 1u;           /* disable_sao */

        /* 0x0b Slice Header (200 bytes) */
        if (!emit_slice_header_hevc(ib_words, &p, max_words, desc)) return 0u;
    }

    /* 0x0c Input Format (36 bytes) */
    ib_words[p++] = 36u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_INPUT_FMT;
    ib_words[p++] = 0u;               /* color_volume */
    ib_words[p++] = 0u;               /* YUV */
    ib_words[p++] = 0u;               /* range (ignored) */
    ib_words[p++] = 0u;               /* 4:2:0 */
    ib_words[p++] = 0u;               /* chroma_loc */
    ib_words[p++] = depth_flag;
    ib_words[p++] = depth_flag;       /* 0 = NV12, 1 = P010 */

    /* 0x0d Output Format (28 bytes) */
    ib_words[p++] = 28u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_OUTPUT_FMT;
    ib_words[p++] = 0u;
    ib_words[p++] = desc->full_range ? 1u : 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = depth_flag;

    /* 0x10 Intra Refresh (20 bytes) + 0x14 QP Map (24 bytes) */
    ib_words[p++] = 20u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_INTRA_REFRESH;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;

    ib_words[p++] = 24u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_QP_MAP;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;

    /* 0x0f Enc Params (48 bytes) */
    ib_words[p++] = 48u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_ENC_PARAMS;
    ib_words[p++] = desc->pic_type;
    ib_words[p++] = desc->allowed_max_bs;
    ib_words[p++] = (uint32_t)(desc->in_luma_va >> 32);
    ib_words[p++] = (uint32_t)desc->in_luma_va;
    ib_words[p++] = (uint32_t)(desc->in_chroma_va >> 32);
    ib_words[p++] = (uint32_t)desc->in_chroma_va;
    ib_words[p++] = desc->in_luma_pitch;
    ib_words[p++] = desc->in_chroma_pitch;
    ib_words[p++] = 0u;               /* linear input */
    ib_words[p++] = desc->recon_idx;

    /* Codec picture control params */
    if (desc->codec == GARNET_VCN5_CODEC_H264) {
        /* 0x00200003 H.264 enc_params (308 bytes = 77 dwords) */
        ib_words[p++] = 308u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_H264_PIC_CTRL;
        ib_words[p++] = 0u;           /* picture_structure = FRAME */
        ib_words[p++] = (uint32_t)desc->poc;
        ib_words[p++] = (desc->is_reference || desc->pic_type == GARNET_VCN5_ENC_PIC_IDR) ? 1u : 0u;
        ib_words[p++] = 0u;           /* is_long_term */
        ib_words[p++] = 0u;           /* progressive */
        if (desc->pic_type == GARNET_VCN5_ENC_PIC_P) {
            ib_words[p++] = desc->ref_l0_idx;
            for (uint32_t i = 1u; i < 32u; ++i) ib_words[p++] = 0u;
            ib_words[p++] = 1u;       /* num_active_l0 */
        } else {
            ib_words[p++] = 0xffffffffu;
            for (uint32_t i = 1u; i < 32u; ++i) ib_words[p++] = 0u;
            ib_words[p++] = 0u;       /* num_active_l0 */
        }
        ib_words[p++] = 0xffffffffu;  /* ref_list1[0] */
        for (uint32_t i = 1u; i < 32u; ++i) ib_words[p++] = 0u;
        ib_words[p++] = 0u;           /* num_active_l1 */
        ib_words[p++] = 0u;           /* lsm[0].list */
        ib_words[p++] = 0u;           /* lsm[0].idx */
        ib_words[p++] = 1u;           /* lsm[1].list */
        ib_words[p++] = 0u;           /* lsm[1].idx */
    } else {
        /* 0x00100004 HEVC enc_params (76 bytes = 19 dwords) */
        ib_words[p++] = 76u;
        ib_words[p++] = GARNET_VCN5_ENC_OP_HEVC_PIC_CTRL;
        if (desc->pic_type == GARNET_VCN5_ENC_PIC_P) {
            ib_words[p++] = desc->ref_l0_idx;
            for (uint32_t i = 1u; i < 15u; ++i) ib_words[p++] = 0u;
            ib_words[p++] = 1u;
            ib_words[p++] = 0u;
        } else {
            ib_words[p++] = 0xffffffffu;
            for (uint32_t i = 1u; i < 15u; ++i) ib_words[p++] = 0u;
            ib_words[p++] = 0u;
            ib_words[p++] = 0u;
        }
    }

    /* 0x11 Context Buffer (4124 bytes = 1031 dwords, ctxVa = 0 for H.264/HEVC per garnet_vcn_ring.cpp:740) */
    if (p + 1031u + 20u > max_words) return 0u;
    ib_words[p++] = 4124u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_CTX_BUFFER;
    ib_words[p++] = 0u;
    ib_words[p++] = 0u;
    ib_words[p++] = desc->num_recon_slots;
    for (uint32_t i = 0; i < GARNET_VCN5_ENC_MAX_RECON; ++i) {
        if (i < desc->num_recon_slots && desc->dpb_luma_va[i]) {
            ib_words[p++] = (uint32_t)(desc->dpb_luma_va[i] >> 32);
            ib_words[p++] = (uint32_t)desc->dpb_luma_va[i];
            ib_words[p++] = desc->dpb_luma_pitch;
            ib_words[p++] = (uint32_t)(desc->dpb_chroma_va[i] >> 32);
            ib_words[p++] = (uint32_t)desc->dpb_chroma_va[i];
            ib_words[p++] = desc->dpb_luma_pitch / 2u;
            ib_words[p++] = 0u;
            ib_words[p++] = 0u;
            ib_words[p++] = 0u;
            ib_words[p++] = RDECODE_VCN5_256B_D;
            ib_words[p++] = (uint32_t)(desc->dpb_meta_va[i] >> 32);
            ib_words[p++] = (uint32_t)desc->dpb_meta_va[i];
            ib_words[p++] = GARNET_VCN5_ENC_META_BASE_BYTES;
            ib_words[p++] = GARNET_VCN5_ENC_META_BASE_BYTES + GARNET_VCN5_ENC_AV1_CDF_CTX_B;
            ib_words[p++] = 0u;
        } else {
            for (uint32_t k = 0; k < 15u; ++k) ib_words[p++] = 0u;
        }
    }
    /* Pre-encode slots (34 * 15) + 6 reserved zeros */
    for (uint32_t i = 0; i < GARNET_VCN5_ENC_MAX_RECON * 15u + 6u; ++i)
        ib_words[p++] = 0u;

    /* 0x12 Bitstream Buffer (28 bytes) */
    ib_words[p++] = 28u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_BITSTREAM;
    ib_words[p++] = 0u;
    ib_words[p++] = (uint32_t)(desc->bs_va >> 32);
    ib_words[p++] = (uint32_t)desc->bs_va;
    ib_words[p++] = desc->bs_size;
    ib_words[p++] = 0u;

    /* 0x15 Feedback Buffer (28 bytes) */
    ib_words[p++] = 28u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_FEEDBACK;
    ib_words[p++] = 0u;
    ib_words[p++] = (uint32_t)(desc->fb_va >> 32);
    ib_words[p++] = (uint32_t)desc->fb_va;
    ib_words[p++] = 16u;
    ib_words[p++] = GARNET_VCN5_ENC_FEEDBACK_BYTES;

    /* 0x01000003 OP_ENCODE */
    ib_words[p++] = 8u;
    ib_words[p++] = GARNET_VCN5_ENC_OP_ENCODE;

    ib_words[3] = p * 4u;
    ib_words[task_idx + 2u] = (p - task_idx) * 4u;
    return p;
}

/* ---- 6. Strict VCN 5.0 Encode Feedback Parser (MIT Mesa radv_query.c:2304-2332) ---- */

bool garnet_vcn5_parse_encode_feedback(const uint32_t fb_words[14],
                                       uint32_t max_bs_bytes,
                                       uint32_t *out_offset,
                                       uint32_t *out_bytes) {
    if (!fb_words || !out_offset || !out_bytes || !max_bs_bytes) return false;
    /* fb_words[1] == 1 indicates firmware completion status ready; never fall back to fb[0]. */
    if (fb_words[1] != 1u) return false;
    const uint32_t offset = fb_words[5];
    const uint32_t end_bytes = fb_words[6];
    const uint32_t start_bytes = fb_words[8];
    if (end_bytes <= start_bytes) return false;
    const uint32_t written = end_bytes - start_bytes;
    if (offset > max_bs_bytes || written > max_bs_bytes - offset) return false;
    *out_offset = offset;
    *out_bytes = written;
    return true;
}
