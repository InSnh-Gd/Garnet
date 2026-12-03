/*
 * SPDX-License-Identifier: MIT
 * Copyright 2017-2020 Advanced Micro Devices, Inc.
 * Copyright (c) 2026 Garnet Contributors.
 *
 * VCN 5.0 unified-ring decode/encode firmware ABI structures and constants,
 * ported from MIT-licensed Mesa src/amd/common/ac_vcn_dec.h and ac_vcn_enc.h
 * and cross-checked at compile time against Garnet's kernel VCN 5.0 validator.
 */
#ifndef GARNET_VCN5_ABI_H
#define GARNET_VCN5_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Unified-Ring Engine Framing ---- */
#define GARNET_VCN5_SQ_ENGINE_INFO               0x30000001u
#define GARNET_VCN5_SQ_SIGNATURE                 0x30000002u
#define GARNET_VCN5_ENGINE_COMMON                1u
#define GARNET_VCN5_ENGINE_ENCODE                2u
#define GARNET_VCN5_ENGINE_DECODE                3u

/* ---- VCN 5.0 Decode IB & Message Constants ---- */
#define RDECODE_IB_PARAM_DECODE_BUFFER           0x00000001u
#define RDECODE_IB_PARAM_DYNAMIC_REFLIST_BUFFER  0x0000000Cu

#define RDECODE_CMDBUF_FLAGS_MSG_BUFFER              0x00000001u
#define RDECODE_CMDBUF_FLAGS_DPB_BUFFER              0x00000002u
#define RDECODE_CMDBUF_FLAGS_BITSTREAM_BUFFER        0x00000004u
#define RDECODE_CMDBUF_FLAGS_DECODING_TARGET_BUFFER  0x00000008u
#define RDECODE_CMDBUF_FLAGS_FEEDBACK_BUFFER         0x00000010u
#define RDECODE_CMDBUF_FLAGS_IT_SCALING_BUFFER       0x00000200u
#define RDECODE_CMDBUF_FLAGS_CONTEXT_BUFFER          0x00000800u
#define RDECODE_CMDBUF_FLAGS_PROB_TBL_BUFFER         0x00001000u
#define RDECODE_CMDBUF_FLAGS_SESSION_CONTEXT_BUFFER  0x00100000u
#define RDECODE_CMDBUF_FLAGS_REF_BUFFER              0x00200000u

#define RDECODE_MSG_CREATE                       0x00000000u
#define RDECODE_MSG_DECODE                       0x00000001u
#define RDECODE_MSG_DESTROY                      0x00000002u

#define RDECODE_CODEC_H264_PERF                  0x00000007u
#define RDECODE_CODEC_H265                       0x00000010u
#define RDECODE_CODEC_VP9                        0x00000011u
#define RDECODE_CODEC_AV1                        0x00000013u

#define RDECODE_MESSAGE_CREATE                   0x00000001u
#define RDECODE_MESSAGE_DECODE                   0x00000002u
#define RDECODE_MESSAGE_AVC                      0x00000006u
#define RDECODE_MESSAGE_HEVC                     0x0000000Du
#define RDECODE_MESSAGE_VP9                      0x0000000Eu
#define RDECODE_MESSAGE_DYNAMIC_DPB              0x00000010u
#define RDECODE_MESSAGE_AV1                      0x00000011u

#define RDECODE_ARRAY_MODE_ADDRLIB_SEL_GFX11     0x00000003u
#define RDECODE_SW_MODE_LINEAR                   0x00000000u
#define RDECODE_VCN5_256B_D                      0x00000001u

#define RDECODE_FLAGS_USE_DYNAMIC_DPB_MASK       0x00000001u
#define RDECODE_FLAGS_LOW_LATENCY_MASK           0x00000080u
#define RDECODE_FLAGS_UNIFIED_DT_MASK            0x00000200u

#define RDECODE_H264_PROFILE_BASELINE            0x00000000u
#define RDECODE_H264_PROFILE_MAIN                0x00000001u
#define RDECODE_H264_PROFILE_HIGH                0x00000002u

#define RDECODE_SPS_INFO_H264_DIRECT_8X8_INFERENCE_FLAG_SHIFT            0u
#define RDECODE_SPS_INFO_H264_MB_ADAPTIVE_FRAME_FIELD_FLAG_SHIFT         1u
#define RDECODE_SPS_INFO_H264_FRAME_MBS_ONLY_FLAG_SHIFT                  2u
#define RDECODE_SPS_INFO_H264_DELTA_PIC_ORDER_ALWAYS_ZERO_FLAG_SHIFT     3u
#define RDECODE_SPS_INFO_H264_GAPS_IN_FRAME_NUM_VALUE_ALLOWED_FLAG_SHIFT 5u
#define RDECODE_SPS_INFO_H264_EXTENSION_SUPPORT_FLAG_SHIFT               7u

#define RDECODE_FRAME_HDR_INFO_AV1_DISABLE_REF_FRAME_MVS_SHIFT        31u
#define RDECODE_FRAME_HDR_INFO_AV1_SKIP_REFERENCE_UPDATE_SHIFT        30u
#define RDECODE_FRAME_HDR_INFO_AV1_SWITCHABLE_SKIP_MODE_SHIFT         29u
#define RDECODE_FRAME_HDR_INFO_AV1_DELTA_LF_MULTI_SHIFT               28u
#define RDECODE_FRAME_HDR_INFO_AV1_SEGMENTATION_TEMPORAL_UPDATE_SHIFT 27u
#define RDECODE_FRAME_HDR_INFO_AV1_SEGMENTATION_UPDATE_MAP_SHIFT      26u
#define RDECODE_FRAME_HDR_INFO_AV1_SEGMENTATION_ENABLED_SHIFT         25u
#define RDECODE_FRAME_HDR_INFO_AV1_REDUCED_TX_SET_USED_SHIFT          24u
#define RDECODE_FRAME_HDR_INFO_AV1_DELTA_LF_PRESENT_FLAG_SHIFT        23u
#define RDECODE_FRAME_HDR_INFO_AV1_DELTA_Q_PRESENT_FLAG_SHIFT         22u
#define RDECODE_FRAME_HDR_INFO_AV1_MODE_REF_DELTA_UPDATE_SHIFT        21u
#define RDECODE_FRAME_HDR_INFO_AV1_MODE_REF_DELTA_ENABLED_SHIFT       20u
#define RDECODE_FRAME_HDR_INFO_AV1_CUR_FRAME_FORCE_INTEGER_MV_SHIFT   19u
#define RDECODE_FRAME_HDR_INFO_AV1_ALLOW_SCREEN_CONTENT_TOOLS_SHIFT   18u
#define RDECODE_FRAME_HDR_INFO_AV1_ALLOW_REF_FRAME_MVS_SHIFT          17u
#define RDECODE_FRAME_HDR_INFO_AV1_ENABLE_JNT_COMP_SHIFT              16u
#define RDECODE_FRAME_HDR_INFO_AV1_ENABLE_ORDER_HINT_SHIFT            15u
#define RDECODE_FRAME_HDR_INFO_AV1_ENABLE_DUAL_FILTER_SHIFT           14u
#define RDECODE_FRAME_HDR_INFO_AV1_ALLOW_WARPED_MOTION_SHIFT          13u
#define RDECODE_FRAME_HDR_INFO_AV1_ENABLE_MASKED_COMPOUND_SHIFT       12u
#define RDECODE_FRAME_HDR_INFO_AV1_ENABLE_INTERINTRA_COMPOUND_SHIFT   11u
#define RDECODE_FRAME_HDR_INFO_AV1_ENABLE_INTRA_EDGE_FILTER_SHIFT     10u
#define RDECODE_FRAME_HDR_INFO_AV1_ENABLE_FILTER_INTRA_SHIFT          9u
#define RDECODE_FRAME_HDR_INFO_AV1_USING_QMATRIX_SHIFT                8u
#define RDECODE_FRAME_HDR_INFO_AV1_SKIP_MODE_FLAG_SHIFT               7u
#define RDECODE_FRAME_HDR_INFO_AV1_MONOCHROME_SHIFT                   6u
#define RDECODE_FRAME_HDR_INFO_AV1_ALLOW_HIGH_PRECISION_MV_SHIFT      5u
#define RDECODE_FRAME_HDR_INFO_AV1_ALLOW_INTRABC_SHIFT                4u
#define RDECODE_FRAME_HDR_INFO_AV1_INTRA_ONLY_SHIFT                   3u
#define RDECODE_FRAME_HDR_INFO_AV1_REFRESH_FRAME_CONTEXT_SHIFT        2u
#define RDECODE_FRAME_HDR_INFO_AV1_DISABLE_CDF_UPDATE_SHIFT           1u
#define RDECODE_FRAME_HDR_INFO_AV1_SHOW_FRAME_SHIFT                   0u

#define RDECODE_SESSION_CONTEXT_SIZE             (128u * 1024u)
#define RDECODE_AV1_VCN5_HW_CTX_BYTES            36688896u

/* ---- VCN 5.0 Decode Firmware Structures ---- */

typedef struct rvcn_decode_buffer_s {
    uint32_t valid_buf_flag;
    uint32_t msg_buffer_address_hi;
    uint32_t msg_buffer_address_lo;
    uint32_t dpb_buffer_address_hi;
    uint32_t dpb_buffer_address_lo;
    uint32_t target_buffer_address_hi;
    uint32_t target_buffer_address_lo;
    uint32_t session_contex_buffer_address_hi;
    uint32_t session_contex_buffer_address_lo;
    uint32_t bitstream_buffer_address_hi;
    uint32_t bitstream_buffer_address_lo;
    uint32_t context_buffer_address_hi;
    uint32_t context_buffer_address_lo;
    uint32_t feedback_buffer_address_hi;
    uint32_t feedback_buffer_address_lo;
    uint32_t luma_hist_buffer_address_hi;
    uint32_t luma_hist_buffer_address_lo;
    uint32_t prob_tbl_buffer_address_hi;
    uint32_t prob_tbl_buffer_address_lo;
    uint32_t sclr_coeff_buffer_address_hi;
    uint32_t sclr_coeff_buffer_address_lo;
    uint32_t it_sclr_table_buffer_address_hi;
    uint32_t it_sclr_table_buffer_address_lo;
    uint32_t sclr_target_buffer_address_hi;
    uint32_t sclr_target_buffer_address_lo;
    uint32_t subsample_hi;
    uint32_t subsample_lo;
    uint32_t mpeg2_pic_param_buffer_address_hi;
    uint32_t mpeg2_pic_param_buffer_address_lo;
    uint32_t mpeg2_mb_control_buffer_address_hi;
    uint32_t mpeg2_mb_control_buffer_address_lo;
    uint32_t mpeg2_idct_coeff_buffer_address_hi;
    uint32_t mpeg2_idct_coeff_buffer_address_lo;
} rvcn_decode_buffer_t;

typedef struct rvcn_dec_message_index_s {
    uint32_t message_id;
    uint32_t offset;
    uint32_t size;
    uint32_t filled;
} rvcn_dec_message_index_t;

typedef struct rvcn_dec_message_header_s {
    uint32_t header_size;
    uint32_t total_size;
    uint32_t num_buffers;
    uint32_t msg_type;
    uint32_t stream_handle;
    uint32_t status_report_feedback_number;
    rvcn_dec_message_index_t index[1];
} rvcn_dec_message_header_t;

typedef struct rvcn_dec_message_create_s {
    uint32_t stream_type;
    uint32_t session_flags;
    uint32_t width_in_samples;
    uint32_t height_in_samples;
} rvcn_dec_message_create_t;

typedef struct rvcn_dec_message_decode_s {
    uint32_t stream_type;
    uint32_t decode_flags;
    uint32_t width_in_samples;
    uint32_t height_in_samples;
    uint32_t bsd_size;
    uint32_t dpb_size;
    uint32_t dt_size;
    uint32_t sct_size;
    uint32_t sc_coeff_size;
    uint32_t hw_ctxt_size;
    uint32_t sw_ctxt_size;
    uint32_t pic_param_size;
    uint32_t mb_cntl_size;
    uint32_t reserved0[4];
    uint32_t decode_buffer_flags;
    uint32_t db_pitch;
    uint32_t db_aligned_height;
    uint32_t db_tiling_mode;
    uint32_t db_swizzle_mode;
    uint32_t db_array_mode;
    uint32_t db_field_mode;
    uint32_t db_surf_tile_config;
    uint32_t dt_pitch;
    uint32_t dt_uv_pitch;
    uint32_t dt_tiling_mode;
    uint32_t dt_swizzle_mode;
    uint32_t dt_array_mode;
    uint32_t dt_field_mode;
    uint32_t dt_out_format;
    uint32_t dt_surf_tile_config;
    uint32_t dt_uv_surf_tile_config;
    uint32_t dt_luma_top_offset;
    uint32_t dt_luma_bottom_offset;
    uint32_t dt_chroma_top_offset;
    uint32_t dt_chroma_bottom_offset;
    uint32_t dt_chromaV_top_offset;
    uint32_t dt_chromaV_bottom_offset;
    uint32_t mif_wrc_en;
    uint32_t db_pitch_uv;
    uint8_t reserved1[20];
} rvcn_dec_message_decode_t;

typedef struct rvcn_dec_message_dynamic_dpb_t2_s {
    uint32_t dpbConfigFlags;
    uint32_t dpbLumaPitch;
    uint32_t dpbLumaAlignedHeight;
    uint32_t dpbLumaAlignedSize;
    uint32_t dpbChromaPitch;
    uint32_t dpbChromaAlignedHeight;
    uint32_t dpbChromaAlignedSize;
    uint32_t dpbArraySize;
    uint32_t dpbCurrLo;
    uint32_t dpbCurrHi;
    uint32_t dpbAddrLo[16];
    uint32_t dpbAddrHi[16];
} rvcn_dec_message_dynamic_dpb_t2_t;

typedef struct {
    uint16_t viewOrderIndex;
    uint16_t viewId;
    uint16_t numOfAnchorRefsInL0;
    uint16_t viewIdOfAnchorRefsInL0[15];
    uint16_t numOfAnchorRefsInL1;
    uint16_t viewIdOfAnchorRefsInL1[15];
    uint16_t numOfNonAnchorRefsInL0;
    uint16_t viewIdOfNonAnchorRefsInL0[15];
    uint16_t numOfNonAnchorRefsInL1;
    uint16_t viewIdOfNonAnchorRefsInL1[15];
} radeon_mvcElement_t;

typedef struct rvcn_dec_message_avc_s {
    uint32_t profile;
    uint32_t level;
    uint32_t sps_info_flags;
    uint32_t pps_info_flags;
    uint8_t chroma_format;
    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;
    uint8_t log2_max_frame_num_minus4;
    uint8_t pic_order_cnt_type;
    uint8_t log2_max_pic_order_cnt_lsb_minus4;
    uint8_t num_ref_frames;
    uint8_t reserved_8bit;
    int8_t pic_init_qp_minus26;
    int8_t pic_init_qs_minus26;
    int8_t chroma_qp_index_offset;
    int8_t second_chroma_qp_index_offset;
    uint8_t num_slice_groups_minus1;
    uint8_t slice_group_map_type;
    uint8_t num_ref_idx_l0_active_minus1;
    uint8_t num_ref_idx_l1_active_minus1;
    uint16_t slice_group_change_rate_minus1;
    uint16_t reserved_16bit_1;
    uint8_t scaling_list_4x4[6][16];
    uint8_t scaling_list_8x8[2][64];
    uint32_t frame_num;
    uint32_t frame_num_list[16];
    int32_t curr_field_order_cnt_list[2];
    int32_t field_order_cnt_list[16][2];
    uint32_t decoded_pic_idx;
    uint32_t curr_pic_ref_frame_num;
    uint8_t ref_frame_list[16];
    uint32_t reserved[122];
    struct {
        uint32_t numViews;
        uint32_t viewId0;
        radeon_mvcElement_t mvcElements[1];
    } mvc;
    uint16_t non_existing_frame_flags;
    uint32_t used_for_reference_flags;
} rvcn_dec_message_avc_t;

typedef struct rvcn_dec_message_hevc_s {
    uint32_t sps_info_flags;
    uint32_t pps_info_flags;
    uint8_t chroma_format;
    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;
    uint8_t log2_max_pic_order_cnt_lsb_minus4;
    uint8_t sps_max_dec_pic_buffering_minus1;
    uint8_t log2_min_luma_coding_block_size_minus3;
    uint8_t log2_diff_max_min_luma_coding_block_size;
    uint8_t log2_min_transform_block_size_minus2;
    uint8_t log2_diff_max_min_transform_block_size;
    uint8_t max_transform_hierarchy_depth_inter;
    uint8_t max_transform_hierarchy_depth_intra;
    uint8_t pcm_sample_bit_depth_luma_minus1;
    uint8_t pcm_sample_bit_depth_chroma_minus1;
    uint8_t log2_min_pcm_luma_coding_block_size_minus3;
    uint8_t log2_diff_max_min_pcm_luma_coding_block_size;
    uint8_t num_extra_slice_header_bits;
    uint8_t num_short_term_ref_pic_sets;
    uint8_t num_long_term_ref_pic_sps;
    uint8_t num_ref_idx_l0_default_active_minus1;
    uint8_t num_ref_idx_l1_default_active_minus1;
    int8_t pps_cb_qp_offset;
    int8_t pps_cr_qp_offset;
    int8_t pps_beta_offset_div2;
    int8_t pps_tc_offset_div2;
    uint8_t diff_cu_qp_delta_depth;
    uint8_t num_tile_columns_minus1;
    uint8_t num_tile_rows_minus1;
    uint8_t log2_parallel_merge_level_minus2;
    uint16_t column_width_minus1[19];
    uint16_t row_height_minus1[21];
    int8_t init_qp_minus26;
    uint8_t num_delta_pocs_ref_rps_idx;
    uint8_t curr_idx;
    uint8_t reserved[1];
    int32_t curr_poc;
    uint8_t ref_pic_list[16];
    int32_t poc_list[16];
    uint8_t ref_pic_set_st_curr_before[8];
    uint8_t ref_pic_set_st_curr_after[8];
    uint8_t ref_pic_set_lt_curr[8];
    uint8_t ucScalingListDCCoefSizeID2[6];
    uint8_t ucScalingListDCCoefSizeID3[2];
    uint8_t highestTid;
    uint8_t isNonRef;
    uint8_t p010_mode;
    uint8_t msb_mode;
    uint8_t luma_10to8;
    uint8_t chroma_10to8;
    uint8_t hevc_reserved[2];
    uint8_t direct_reflist[2][15];
    uint32_t st_rps_bits;
    uint8_t reserved_1[15];
} rvcn_dec_message_hevc_t;

typedef struct {
    uint32_t wmtype;
    int32_t wmmat[8];
    int16_t alpha, beta, gamma, delta;
} rvcn_dec_warped_motion_params_t;

typedef struct {
    uint8_t apply_grain;
    uint8_t scaling_points_y[14][2];
    uint8_t num_y_points;
    uint8_t scaling_points_cb[10][2];
    uint8_t num_cb_points;
    uint8_t scaling_points_cr[10][2];
    uint8_t num_cr_points;
    uint8_t scaling_shift;
    uint8_t ar_coeff_lag;
    int8_t ar_coeffs_y[24];
    int8_t ar_coeffs_cb[25];
    int8_t ar_coeffs_cr[25];
    uint8_t ar_coeff_shift;
    uint8_t cb_mult;
    uint8_t cb_luma_mult;
    uint16_t cb_offset;
    uint8_t cr_mult;
    uint8_t cr_luma_mult;
    uint16_t cr_offset;
    uint8_t overlap_flag;
    uint8_t clip_to_restricted_range;
    uint8_t bit_depth_minus_8;
    uint8_t chroma_scaling_from_luma;
    uint8_t grain_scale_shift;
    uint16_t random_seed;
} rvcn_dec_film_grain_params_t;

typedef struct rvcn_dec_av1_tile_info_s {
    uint32_t offset;
    uint32_t size;
} rvcn_dec_av1_tile_info_t;

typedef struct rvcn_dec_message_av1_s {
    uint32_t frame_header_flags;
    uint32_t current_frame_id;
    uint32_t frame_offset;
    uint8_t profile;
    uint8_t is_annexb;
    uint8_t frame_type;
    uint8_t primary_ref_frame;
    uint8_t curr_pic_idx;
    uint8_t sb_size;
    uint8_t interp_filter;
    uint8_t filter_level[2];
    uint8_t filter_level_u;
    uint8_t filter_level_v;
    uint8_t sharpness_level;
    int8_t ref_deltas[8];
    int8_t mode_deltas[2];
    uint8_t base_qindex;
    int8_t y_dc_delta_q;
    int8_t u_dc_delta_q;
    int8_t v_dc_delta_q;
    int8_t u_ac_delta_q;
    int8_t v_ac_delta_q;
    int8_t qm_y;
    int8_t qm_u;
    int8_t qm_v;
    int8_t delta_q_res;
    int8_t delta_lf_res;
    uint8_t tile_cols;
    uint8_t tile_rows;
    uint8_t tx_mode;
    uint8_t reference_mode;
    uint8_t chroma_format;
    uint32_t tile_size_bytes;
    uint32_t context_update_tile_id;
    uint32_t tile_col_start_sb[65];
    uint32_t tile_row_start_sb[65];
    uint32_t max_width;
    uint32_t max_height;
    uint32_t width;
    uint32_t height;
    uint32_t superres_upscaled_width;
    uint8_t superres_scale_denominator;
    uint8_t order_hint_bits;
    uint8_t ref_frame_map[8];
    uint32_t ref_frame_offset[8];
    uint8_t frame_refs[7];
    uint8_t ref_frame_sign_bias[7];
    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;
    int32_t feature_data[8][8];
    uint8_t feature_mask[8];
    uint8_t cdef_damping;
    uint8_t cdef_bits;
    uint16_t cdef_strengths[16];
    uint16_t cdef_uv_strengths[16];
    uint8_t frame_restoration_type[3];
    uint8_t log2_restoration_unit_size_minus5[3];
    uint8_t p010_mode;
    uint8_t msb_mode;
    uint8_t luma_10to8;
    uint8_t chroma_10to8;
    uint8_t preskip_segid;
    uint8_t last_active_segid;
    uint8_t seg_lossless_flag;
    uint8_t coded_lossless;
    rvcn_dec_film_grain_params_t film_grain;
    uint32_t uncompressed_header_size;
    rvcn_dec_warped_motion_params_t global_motion[8];
    rvcn_dec_av1_tile_info_t tile_info[256];
    uint8_t reserved[3];
    uint32_t av1_intrabc_workaround;
} rvcn_dec_message_av1_t;

typedef struct rvcn_dec_avc_its_s {
    uint8_t scaling_list_4x4[6][16];
    uint8_t scaling_list_8x8[2][64];
} rvcn_dec_avc_its_t;

typedef struct rvcn_dec_hevc_its_s {
    uint8_t scaling_list_4x4[6][16];
    uint8_t scaling_list_8x8[6][64];
    uint8_t scaling_list_16x16[6][64];
    uint8_t scaling_list_32x32[2][64];
} rvcn_dec_hevc_its_t;

typedef struct rvcn_dec_av1_fg_init_buf_s {
    int16_t luma_grain_block[64][96];
    int16_t cb_grain_block[32][48];
    int16_t cr_grain_block[32][48];
    int16_t scaling_lut_y[256];
    int16_t scaling_lut_cb[256];
    int16_t scaling_lut_cr[256];
    uint16_t temp_tile_left_seed[256];
} rvcn_dec_av1_fg_init_buf_t;

typedef struct rvcn_dec_av1_segment_fg_s {
    union {
        struct {
            uint8_t feature_data[128];
            uint8_t feature_mask[8];
        } seg;
        uint8_t segment_data[256];
    };
    rvcn_dec_av1_fg_init_buf_t fg_buf;
} rvcn_dec_av1_segment_fg_t;

/* Compile-time ABI lock against Mesa ac_vcn_dec.h and Garnet garnet_vcn_ring.cpp */
_Static_assert(sizeof(rvcn_decode_buffer_t) == 132u, "rvcn_decode_buffer_t size");
_Static_assert(sizeof(rvcn_dec_message_header_t) == 40u, "rvcn_dec_message_header_t size");
_Static_assert(sizeof(rvcn_dec_message_create_t) == 16u, "rvcn_dec_message_create_t size");
_Static_assert(sizeof(rvcn_dec_message_decode_t) == 188u, "rvcn_dec_message_decode_t size");
_Static_assert(sizeof(rvcn_dec_message_dynamic_dpb_t2_t) == 168u, "rvcn_dec_message_dynamic_dpb_t2_t size");
_Static_assert(428u + sizeof(rvcn_dec_message_avc_t) == 1552u, "kAvcMessageBytes parity");
_Static_assert(428u + sizeof(rvcn_dec_message_hevc_t) == 724u, "kHevcMessageBytes parity");
_Static_assert(428u + sizeof(rvcn_dec_message_av1_t) == 4012u, "kAv1MessageBytes parity");
_Static_assert(sizeof(rvcn_dec_avc_its_t) == 224u, "AVC scaling table bytes");
_Static_assert(sizeof(rvcn_dec_hevc_its_t) == 992u, "HEVC scaling table bytes");
_Static_assert(sizeof(rvcn_dec_av1_segment_fg_t) == 20736u, "kAv1TableBytes parity");
_Static_assert(offsetof(rvcn_dec_message_avc_t, decoded_pic_idx) == 464u, "AVC decoded_pic_idx offset");
_Static_assert(offsetof(rvcn_dec_message_avc_t, curr_pic_ref_frame_num) == 468u, "AVC curr_pic_ref_frame_num offset");
_Static_assert(offsetof(rvcn_dec_message_avc_t, ref_frame_list) == 472u, "AVC ref_frame_list offset");
_Static_assert(offsetof(rvcn_dec_message_avc_t, non_existing_frame_flags) == 1116u, "AVC non_existing_frame_flags offset");
_Static_assert(offsetof(rvcn_dec_message_avc_t, used_for_reference_flags) == 1120u, "AVC used_for_reference_flags offset");
_Static_assert(offsetof(rvcn_dec_message_hevc_t, curr_idx) == 118u, "HEVC curr_idx offset");
_Static_assert(offsetof(rvcn_dec_message_hevc_t, ref_pic_list) == 124u, "HEVC ref_pic_list offset");
_Static_assert(offsetof(rvcn_dec_message_hevc_t, ref_pic_set_st_curr_before) == 204u, "HEVC RPS offset");
_Static_assert(offsetof(rvcn_dec_message_hevc_t, p010_mode) == 238u, "HEVC p010_mode offset");
_Static_assert(offsetof(rvcn_dec_message_av1_t, tile_cols) == 45u, "AV1 tile_cols offset");
_Static_assert(offsetof(rvcn_dec_message_av1_t, tile_col_start_sb) == 60u, "AV1 tile_col_start_sb offset");
_Static_assert(offsetof(rvcn_dec_message_av1_t, max_width) == 580u, "AV1 max_width offset");
_Static_assert(offsetof(rvcn_dec_message_av1_t, ref_frame_map) == 602u, "AV1 ref_frame_map offset");
_Static_assert(offsetof(rvcn_dec_message_av1_t, frame_refs) == 644u, "AV1 frame_refs offset");
_Static_assert(offsetof(rvcn_dec_message_av1_t, bit_depth_luma_minus8) == 658u, "AV1 bit_depth offset");
_Static_assert(offsetof(rvcn_dec_message_av1_t, tile_info) == 1528u, "AV1 tile_info offset");

/* ---- VCN 5.0 Encode IB Opcodes & Constants (ac_vcn_enc.h / garnet_vcn_ring.cpp) ---- */
#define RENCODE_VCN5_IFACE_VERSION               0x0001000Au

#define RENCODE_IB_PARAM_SESSION_INFO            0x00000001u
#define RENCODE_IB_PARAM_TASK_INFO               0x00000002u
#define RENCODE_IB_PARAM_SESSION_INIT            0x00000003u
#define RENCODE_IB_PARAM_LAYER_CONTROL           0x00000004u
#define RENCODE_IB_PARAM_LAYER_SELECT            0x00000005u
#define RENCODE_IB_PARAM_RATE_CONTROL_SESSION    0x00000006u
#define RENCODE_IB_PARAM_RATE_CONTROL_LAYER      0x00000007u
#define RENCODE_IB_PARAM_RATE_CONTROL_PER_PIC    0x00000008u
#define RENCODE_IB_PARAM_QUALITY_PARAMS          0x00000009u
#define RENCODE_IB_PARAM_SLICE_HEADER            0x0000000Bu
#define RENCODE_IB_PARAM_INPUT_FORMAT            0x0000000Cu
#define RENCODE_IB_PARAM_OUTPUT_FORMAT           0x0000000Du
#define RENCODE_IB_PARAM_ENCODE_PARAMS           0x0000000Fu
#define RENCODE_IB_PARAM_INTRA_REFRESH           0x00000010u
#define RENCODE_IB_PARAM_ENCODE_CONTEXT          0x00000011u
#define RENCODE_IB_PARAM_VIDEO_BITSTREAM_BUFFER  0x00000012u
#define RENCODE_IB_PARAM_QP_MAP                  0x00000014u
#define RENCODE_IB_PARAM_FEEDBACK_BUFFER         0x00000015u
#define RENCODE_IB_PARAM_ENCODE_LATENCY          0x00000018u

#define RENCODE_HEVC_IB_PARAM_SLICE_CONTROL      0x00100001u
#define RENCODE_HEVC_IB_PARAM_SPEC_MISC          0x00100002u
#define RENCODE_HEVC_IB_PARAM_DEBLOCKING_FILTER  0x00100003u
#define RENCODE_HEVC_IB_PARAM_ENCODE_PARAMS      0x00100004u

#define RENCODE_H264_IB_PARAM_SLICE_CONTROL      0x00200001u
#define RENCODE_H264_IB_PARAM_SPEC_MISC          0x00200002u
#define RENCODE_H264_IB_PARAM_ENCODE_PARAMS      0x00200003u
#define RENCODE_H264_IB_PARAM_DEBLOCKING_FILTER  0x00200004u

#define RENCODE_IB_OP_INITIALIZE                 0x01000001u
#define RENCODE_IB_OP_CLOSE_SESSION              0x01000002u
#define RENCODE_IB_OP_ENCODE                     0x01000003u
#define RENCODE_IB_OP_INIT_RC                    0x01000004u
#define RENCODE_IB_OP_INIT_RC_VBV_BUFFER_LEVEL   0x01000005u
#define RENCODE_IB_OP_SET_SPEED_ENCODING_MODE    0x01000006u
#define RENCODE_IB_OP_SET_BALANCE_ENCODING_MODE  0x01000007u
#define RENCODE_IB_OP_SET_QUALITY_ENCODING_MODE  0x01000008u

#define RENCODE_ENCODE_STANDARD_HEVC             0u
#define RENCODE_ENCODE_STANDARD_H264             1u

#define RENCODE_RATE_CONTROL_METHOD_NONE         0u
#define RENCODE_RATE_CONTROL_METHOD_VBR          2u
#define RENCODE_RATE_CONTROL_METHOD_CBR          3u

#define RENCODE_PICTURE_TYPE_B                   0u
#define RENCODE_PICTURE_TYPE_P                   1u
#define RENCODE_PICTURE_TYPE_I                   2u

#define RENCODE_HEADER_INSTRUCTION_END           0x00000000u
#define RENCODE_HEADER_INSTRUCTION_COPY          0x00000001u
#define RENCODE_HEVC_HEADER_INST_DEP_SLICE_END   0x00010000u
#define RENCODE_HEVC_HEADER_INST_FIRST_SLICE     0x00010001u
#define RENCODE_HEVC_HEADER_INST_SLICE_SEGMENT   0x00010002u
#define RENCODE_HEVC_HEADER_INST_SLICE_QP_DELTA  0x00010003u
#define RENCODE_HEVC_HEADER_INST_SAO_ENABLE      0x00010004u
#define RENCODE_HEVC_HEADER_INST_LF_ACROSS_SLICE 0x00010005u
#define RENCODE_H264_HEADER_INST_FIRST_MB        0x00020000u
#define RENCODE_H264_HEADER_INST_SLICE_QP_DELTA  0x00020001u

#define RENCODE_FEEDBACK_DATA_DWORDS             14u
#define RENCODE_FEEDBACK_DATA_BYTES              (RENCODE_FEEDBACK_DATA_DWORDS * 4u)

#ifdef __cplusplus
}
#endif

#endif /* GARNET_VCN5_ABI_H */
