/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Direct Native VCN 5.0 userspace client, unified-ring RB_CMD / DEC_MSG / ENC_MSG
 * IB builder, multi-concurrent per-job fence scheduler, and strict fail-closed
 * automatic fallback policy to RADV Vulkan Video.
 */
#ifndef GARNET_VCN5_NATIVE_H
#define GARNET_VCN5_NATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "GarnetNativeABI.h"
#include "amd/garnet_vcn_queue_pure.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Protocol & Hardware Constants (strictly matching garnet_vcn_ring.cpp) ---- */
#define GARNET_VCN5_MAX_INFLIGHT         RDNA4N_VCN_MAX_INFLIGHT        /* 32 (ring ceiling) */
#define GARNET_VCN5_MAX_OWNER_INFLIGHT   GARNET_VCN_QUEUE_MAX_PER_OWNER /* 16 (per-owner kernel cap) */
#define GARNET_VCN5_SESSION_CTX_BYTES    131072u /* 128 KiB (kProbeScratchBytes) */
#define GARNET_VCN5_DEFAULT_TIMEOUT_NS   RDNA4N_WAIT_CAP_NS

#define GARNET_VCN5_ENGINE_COMMON        1u
#define GARNET_VCN5_ENGINE_ENCODE        2u
#define GARNET_VCN5_ENGINE_DECODE        3u

#define GARNET_VCN5_PKT_ENGINE_INFO      0x30000001u
#define GARNET_VCN5_PKT_SIGNATURE        0x30000002u
#define GARNET_VCN5_PKT_COMMON_WRITE32   0x33000001u
#define GARNET_VCN5_PKT_COMMON_WRITE64   0x31000001u

/* Decode stream types & frame flags */
#define GARNET_VCN5_DEC_STREAM_AVC       7u
#define GARNET_VCN5_DEC_STREAM_HEVC      0x10u
#define GARNET_VCN5_DEC_STREAM_VP9       0x11u
#define GARNET_VCN5_DEC_STREAM_AV1       0x13u

#define GARNET_VCN5_DEC_FLAG_SESSION     0x100000u
#define GARNET_VCN5_DEC_FLAG_SESSION_MSG 0x100001u
#define GARNET_VCN5_DEC_FLAG_SCALING     (GARNET_VCN5_DEC_FLAG_SESSION | 0x0a0du)
#define GARNET_VCN5_DEC_FLAG_PROBABILITY (GARNET_VCN5_DEC_FLAG_SESSION | 0x180du)
#define GARNET_VCN5_DEC_FLAG_AV1_TIER3   (GARNET_VCN5_DEC_FLAG_PROBABILITY | 0x200000u)

#define GARNET_VCN5_DEC_SESSION_IB_DW    39u
#define GARNET_VCN5_DEC_SESSION_MSG_DW   14u
#define GARNET_VCN5_DEC_MSG_AVC_BYTES    1552u
#define GARNET_VCN5_DEC_MSG_HEVC_BYTES   724u
#define GARNET_VCN5_DEC_MSG_AV1_BYTES    4012u
#define GARNET_VCN5_DEC_MSG_AV1_T3_BYTES 3828u
#define GARNET_VCN5_DEC_AV1_TABLE_BYTES  20736u
#define GARNET_VCN5_DEC_HEVC_TABLE_BYTES 992u
#define GARNET_VCN5_DEC_AVC_TABLE_BYTES  224u
#define GARNET_VCN5_DEC_AV1_CTX_BYTES    36688896u

/* Encode standards & opcodes */
#define GARNET_VCN5_ENC_STD_HEVC         0u
#define GARNET_VCN5_ENC_STD_AVC          1u
#define GARNET_VCN5_ENC_STD_AV1          2u

#define GARNET_VCN5_ENC_IFACE_VER        0x1000au
#define GARNET_VCN5_ENC_FEEDBACK_BYTES   56u /* 14 * sizeof(uint32_t) */
#define GARNET_VCN5_ENC_MAX_RECON        34u
#define GARNET_VCN5_ENC_META_BASE_BYTES  1024u
#define GARNET_VCN5_ENC_AV1_CDF_CTX_B    22528u

#define GARNET_VCN5_ENC_OP_SESSION_INFO  0x00000001u
#define GARNET_VCN5_ENC_OP_TASK_INFO     0x00000002u
#define GARNET_VCN5_ENC_OP_SESSION_INIT  0x00000003u
#define GARNET_VCN5_ENC_OP_LAYER_CTRL    0x00000004u
#define GARNET_VCN5_ENC_OP_LAYER_SELECT  0x00000005u
#define GARNET_VCN5_ENC_OP_RC_SESSION    0x00000006u
#define GARNET_VCN5_ENC_OP_RC_LAYER      0x00000007u
#define GARNET_VCN5_ENC_OP_RC_PER_PIC    0x00000008u
#define GARNET_VCN5_ENC_OP_QUALITY       0x00000009u
#define GARNET_VCN5_ENC_OP_SLICE_HEADER  0x0000000bu
#define GARNET_VCN5_ENC_OP_INPUT_FMT     0x0000000cu
#define GARNET_VCN5_ENC_OP_OUTPUT_FMT    0x0000000du
#define GARNET_VCN5_ENC_OP_ENC_PARAMS    0x0000000fu
#define GARNET_VCN5_ENC_OP_INTRA_REFRESH 0x00000010u
#define GARNET_VCN5_ENC_OP_CTX_BUFFER    0x00000011u
#define GARNET_VCN5_ENC_OP_BITSTREAM     0x00000012u
#define GARNET_VCN5_ENC_OP_QP_MAP        0x00000014u
#define GARNET_VCN5_ENC_OP_FEEDBACK      0x00000015u
#define GARNET_VCN5_ENC_OP_LATENCY       0x00000018u
#define GARNET_VCN5_ENC_OP_HEVC_SLICE    0x00100001u
#define GARNET_VCN5_ENC_OP_HEVC_SPEC     0x00100002u
#define GARNET_VCN5_ENC_OP_HEVC_DEBLOCK  0x00100003u
#define GARNET_VCN5_ENC_OP_HEVC_PIC_CTRL 0x00100004u
#define GARNET_VCN5_ENC_OP_H264_SLICE    0x00200001u
#define GARNET_VCN5_ENC_OP_H264_SPEC     0x00200002u
#define GARNET_VCN5_ENC_OP_H264_PIC_CTRL 0x00200003u
#define GARNET_VCN5_ENC_OP_H264_DEBLOCK  0x00200004u
#define GARNET_VCN5_ENC_OP_INITIALIZE    0x01000001u
#define GARNET_VCN5_ENC_OP_CLOSE         0x01000002u
#define GARNET_VCN5_ENC_OP_ENCODE        0x01000003u
#define GARNET_VCN5_ENC_OP_INIT_RC       0x01000004u
#define GARNET_VCN5_ENC_OP_INIT_RC_VBV   0x01000005u
#define GARNET_VCN5_ENC_OP_PRESET_SPEED  0x01000006u

#define GARNET_VCN5_ENC_PIC_B            0u
#define GARNET_VCN5_ENC_PIC_P            1u
#define GARNET_VCN5_ENC_PIC_IDR          2u

/* FourCCs matching VideoToolbox / AppleGVA / MediaExtension */
#define GARNET_VCN5_FOURCC_AVC1          0x61766331u /* 'avc1' */
#define GARNET_VCN5_FOURCC_HVC1          0x68766331u /* 'hvc1' */
#define GARNET_VCN5_FOURCC_AV01          0x61763031u /* 'av01' */
#define GARNET_VCN5_FOURCC_VP09          0x76703039u /* 'vp09' */

/* Forward declarations for codec parameter & DPB state structs (garnet-vt) */
struct garnet_vt_h264_parameters;
struct garnet_vt_h264_dpb;
struct garnet_vt_h265_parameters;
struct garnet_vt_h265_dpb;
struct garnet_vt_av1_parameters;
struct garnet_vt_av1_dpb;
struct garnet_vt_av1_native_plan;
struct garnet_vt_h264_encoder;
struct garnet_vt_h265_encoder;

/* ---- Status, Fallback Reason, Codec & Profile Descriptions ---- */

enum garnet_vcn5_status {
    GARNET_VCN5_OK = 0,
    GARNET_VCN5_ERR_INVALID_ARG = -1,
    GARNET_VCN5_ERR_DISABLED = -2,
    GARNET_VCN5_ERR_OPEN = -3,
    GARNET_VCN5_ERR_ABI_MISMATCH = -4,
    GARNET_VCN5_ERR_NO_CAP = -5,
    GARNET_VCN5_ERR_UNSUPPORTED_PROFILE = -6,
    GARNET_VCN5_ERR_NO_MEMORY = -7,
    GARNET_VCN5_ERR_BO_ALLOC = -8,
    GARNET_VCN5_ERR_VA_MAP = -9,
    GARNET_VCN5_ERR_INVALID_IB = -10,
    GARNET_VCN5_ERR_BUSY = -11,
    GARNET_VCN5_ERR_SUBMIT = -12,
    GARNET_VCN5_ERR_WAIT = -13,
    GARNET_VCN5_ERR_TIMEOUT = -14,
    GARNET_VCN5_ERR_POISONED = -15,
};

enum garnet_vcn5_fallback_reason {
    GARNET_VCN5_FALLBACK_NONE = 0,
    GARNET_VCN5_FALLBACK_ENV_DISABLED = 1,
    GARNET_VCN5_FALLBACK_OPEN_FAILED = 2,
    GARNET_VCN5_FALLBACK_ABI_MISMATCH = 3,
    GARNET_VCN5_FALLBACK_NO_CAP_MULTI_SUBMIT = 4,
    GARNET_VCN5_FALLBACK_UNSUPPORTED_PROFILE = 5,
    GARNET_VCN5_FALLBACK_SESSION_INIT_ERROR = 6,
    GARNET_VCN5_FALLBACK_SUBMIT_ERROR = 7,
    GARNET_VCN5_FALLBACK_WAIT_ERROR = 8,
    GARNET_VCN5_FALLBACK_TIMEOUT = 9,
};

enum garnet_vcn5_codec {
    GARNET_VCN5_CODEC_NONE = 0,
    GARNET_VCN5_CODEC_H264 = 1,
    GARNET_VCN5_CODEC_HEVC = 2,
    GARNET_VCN5_CODEC_AV1  = 3,
    GARNET_VCN5_CODEC_VP9  = 4,
};

enum garnet_vcn5_direction {
    GARNET_VCN5_DIR_DECODE = 0,
    GARNET_VCN5_DIR_ENCODE = 1,
};

enum garnet_vcn5_rc_mode {
    GARNET_VCN5_RC_CQP = 0,
    GARNET_VCN5_RC_VBR = 2,
    GARNET_VCN5_RC_CBR = 3,
};

struct garnet_vcn5_encode_rc_params {
    enum garnet_vcn5_rc_mode mode;
    uint32_t target_bitrate;
    uint32_t peak_bitrate;
    uint32_t fps_num;
    uint32_t fps_den;
    uint32_t vbv_buffer_size;
    uint32_t initial_vbv_fullness; /* 0..64 */
    int32_t qp_i;
    int32_t qp_p;
    int32_t min_qp;
    int32_t max_qp;
    bool filler_data;
    bool enforce_hrd;
};

struct garnet_vcn5_profile_desc {
    enum garnet_vcn5_codec codec;
    enum garnet_vcn5_direction direction;
    uint32_t width;
    uint32_t height;
    uint32_t bit_depth;    /* 8 or 10 */
    bool full_range;
    bool is_rgb_input;     /* encode only: RGB input falls back to Vulkan Video */
    bool has_b_frames;     /* encode only: reordered B-frames fall back to Vulkan Video */
    bool film_grain;       /* AV1 film grain falls back to Vulkan Video */
    uint32_t profile_idc;  /* H.264: 66/77/100; HEVC: 1/2 (0 = default) */
    uint32_t level_idc;    /* H.264: e.g. 40/41/51; HEVC: e.g. 120/150 (0 = default) */
    bool cabac;            /* H.264 encode entropy mode (false = CAVLC / true = CABAC) */
    struct garnet_vcn5_encode_rc_params rc;
};

/* ---- Injectable 'GRNT' ABI v2.0 Transport Seam (IOKit on macOS, mock on host tests) ---- */

struct garnet_vcn5_transport {
    void *user_ctx;
    int32_t (*open_session)(void *user_ctx, const char *service_name, uint64_t *out_conn);
    void (*close_session)(void *user_ctx, uint64_t conn);
    int32_t (*hello)(void *user_ctx, uint64_t conn, uint64_t client_abi, uint64_t client_flags,
                     uint64_t out4[4]);
    int32_t (*query_info)(void *user_ctx, uint64_t conn, struct rdna4n_info *out_info);
    int32_t (*query_video)(void *user_ctx, uint64_t conn, struct rdna4n_video_info *out_video);
    int32_t (*bo_create)(void *user_ctx, uint64_t conn, const struct rdna4n_gem_create_in *in,
                         uint64_t out4[4]);
    int32_t (*bo_map)(void *user_ctx, uint64_t conn, uint32_t handle, uint64_t size,
                      void **out_cpu_ptr);
    void (*bo_unmap)(void *user_ctx, uint64_t conn, uint32_t handle, void *cpu_ptr, uint64_t size);
    int32_t (*bo_free)(void *user_ctx, uint64_t conn, uint32_t handle);
    int32_t (*gem_va)(void *user_ctx, uint64_t conn, const struct rdna4n_gem_va *in);
    int32_t (*ctx_op)(void *user_ctx, uint64_t conn, const struct rdna4n_ctx *in,
                      struct rdna4n_ctx *out);
    int32_t (*submit)(void *user_ctx, uint64_t conn, const void *cs_buf, uint32_t cs_bytes,
                      uint64_t *out_seq);
    int32_t (*wait_seq)(void *user_ctx, uint64_t conn, uint64_t seq, uint64_t timeout_ns,
                        uint64_t flags, uint64_t out3[3]);
    /* Optional ABI 1.9+/1.17+ zero-CPU host-page import & async SDMA submit hooks */
    int32_t (*bo_import_host)(void *user_ctx, uint64_t conn, uint64_t host_va, uint64_t size,
                              uint64_t vm_flags, uint64_t gpu_va, uint64_t out4[4]);
    int32_t (*sdma_submit)(void *user_ctx, uint64_t conn, const void *sdma_buf, uint32_t sdma_bytes,
                           struct rdna4n_sdma_submit_out *out_submit);
};

/* ---- Tracked BO & Client / Session Diagnostics ---- */

struct garnet_vcn5_bo {
    uint32_t handle;
    uint32_t domain;
    uint32_t placement;
    uint32_t tracker_index;
    uint64_t size;
    uint64_t gpu_va;
    void *cpu_ptr;
    bool mapped_va;
    bool mapped_cpu;
    bool host_imported;
    bool active;
    bool quarantined;
};

struct garnet_vcn5_stats {
    uint32_t active_bos;
    uint32_t quarantined_bos;
    uint32_t active_jobs;
    uint32_t vcn_instances;
    uint32_t vcn_flags;
    uint64_t total_bo_allocs;
    uint64_t total_bo_frees;
    uint64_t total_submits;
    uint64_t total_retires;
    uint64_t total_busy_retries;
    uint64_t total_zero_copy_direct;
    uint64_t total_zero_copy_sdma;
    uint64_t total_cpu_copy_fallbacks;
    enum garnet_vcn5_fallback_reason fallback_reason;
};

struct garnet_vcn5_dec_surface_desc {
    /* Internal DPB geometry (VRAM dpb_slot_bos[]) */
    uint32_t db_y_pitch;
    uint32_t db_uv_pitch;
    uint32_t db_aligned_height;
    uint32_t db_luma_bytes;
    uint32_t db_chroma_bytes;
    /* Decode target geometry (host-imported IOSurface BO or GTT staging target_bo) */
    uint32_t dt_y_pitch;
    uint32_t dt_uv_pitch;
    uint32_t dt_chroma_offset;
    uint32_t dt_target_bytes;
};

/* ---- Packet Builder Descriptors (strictly matching garnet_vcn_ring.cpp) ---- */

struct garnet_vcn5_decode_frame_desc {
    enum garnet_vcn5_codec codec;
    uint32_t session_handle;
    uint32_t width;
    uint32_t height;
    uint32_t bit_depth;          /* 8 or 10 */
    uint32_t bitstream_bytes;
    uint32_t target_bytes;
    uint32_t codec_ctx_bytes;
    uint32_t y_pitch;            /* pixels/samples per row */
    uint32_t uv_pitch;           /* chroma pairs per row */
    uint32_t chroma_offset;      /* byte offset of UV plane inside target_va */
    uint32_t dpb_array_size;     /* <= 16 (8 for AV1 Tier-2) */
    uint32_t current_slot;
    uint32_t active_ref_count;
    uint8_t ref_slots[16];       /* 0xff/0x7f for unused */
    uint64_t ref_vas[16];        /* 256B-aligned Tier-2 ref VAs */
    uint64_t msg_va;             /* 256B-aligned */
    uint64_t target_va;          /* 256B-aligned */
    uint64_t session_ctx_va;     /* 256B-aligned, 128 KiB */
    uint64_t bitstream_va;
    uint64_t codec_ctx_va;       /* MUST equal session_ctx_va + 128 KiB */
    uint64_t table_va;           /* 256B-aligned scaling/prob table VA */
    uint64_t dpb_current_va;     /* 256B-aligned Tier-2 current DPB VA */
    /* AV1-specific fields */
    bool av1_tier3;
    bool av1_sb_128;
    uint32_t av1_tile_cols;      /* 1..64 */
    uint32_t av1_tile_rows;      /* 1..64 */
    uint32_t av1_tile_offset;
    uint32_t av1_tile_size;
    uint32_t av1_t3_ref_count;   /* 0..9 */
    uint64_t av1_t3_luma_vas[9];
    uint64_t av1_t3_chroma_vas[9];
    uint32_t av1_t3_slots[9];
};

struct garnet_vcn5_encode_frame_desc {
    enum garnet_vcn5_codec codec; /* H264 or HEVC */
    uint32_t coded_width;
    uint32_t coded_height;
    uint32_t pad_width;
    uint32_t pad_height;
    uint32_t bit_depth;           /* 8 or 10 (HEVC only) */
    bool full_range;
    uint32_t pic_type;            /* GARNET_VCN5_ENC_PIC_IDR / P */
    uint32_t task_id;
    uint32_t allowed_max_bs;
    uint32_t bs_size;
    uint32_t in_luma_pitch;
    uint32_t in_chroma_pitch;
    uint32_t recon_idx;           /* 0..33 */
    uint32_t num_recon_slots;     /* 1..34 */
    uint32_t ref_l0_idx;          /* used when pic_type == P */
    uint64_t session_ctx_va;      /* 256B-aligned, 128 KiB */
    uint64_t in_luma_va;          /* 4B-aligned */
    uint64_t in_chroma_va;        /* 4B-aligned */
    uint64_t bs_va;               /* 4B-aligned */
    uint64_t fb_va;               /* 4B-aligned */
    uint32_t dpb_luma_pitch;      /* 256B-aligned >= minDpbPitch */
    uint64_t dpb_luma_va[2];      /* 256B-aligned */
    uint64_t dpb_chroma_va[2];    /* 256B-aligned, > dpb_luma_va */
    uint64_t dpb_meta_va[2];      /* 256B-aligned, > dpb_chroma_va */
    /* Real per-frame codec & rate control fields */
    uint32_t frame_num;
    int32_t poc;
    uint16_t idr_pic_id;
    int32_t qp;
    uint32_t profile_idc;
    uint32_t level_idc;
    bool cabac;
    bool is_reference;
    struct garnet_vcn5_encode_rc_params rc;
    const struct garnet_vt_h264_encoder *h264_enc;
    const struct garnet_vt_h265_encoder *h265_enc;
};

/* ---- High-Level Decode / Encode Job Submission Structs ---- */

typedef bool (*garnet_vcn5_copy_output_fn)(void *cb_ctx,
                                           const uint8_t *src_plane,
                                           uint32_t width,
                                           uint32_t height,
                                           uint32_t y_pitch,
                                           uint32_t uv_pitch,
                                           uint32_t chroma_offset,
                                           uint32_t bit_depth);

typedef void (*garnet_vcn5_release_output_fn)(void *cb_ctx);

struct garnet_vcn5_decode_job {
    const uint8_t *bitstream;
    size_t bitstream_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t y_pitch;
    uint32_t uv_pitch;
    uint32_t chroma_offset;
    void *output_buf;             /* optional CPU destination copied row-by-row on completion */
    size_t output_buf_bytes;
    uint32_t output_y_pitch;      /* destination Y row stride in bytes (0 = width * sample_bytes) */
    uint32_t output_uv_pitch;     /* destination UV row stride in bytes (0 = output_y_pitch) */
    uint32_t output_chroma_offset;/* destination UV byte offset inside output_buf */
    /* Optional host-backing range for zero-CPU RDNA4N_SEL_BO_IMPORT_HOST writeback
     * (e.g. IOSurface base address & alloc size; page-aligned internally with fail-closed fallback). */
    void *zero_copy_host_base;
    size_t zero_copy_host_bytes;
    size_t zero_copy_plane0_offset;
    garnet_vcn5_copy_output_fn copy_output_cb;
    garnet_vcn5_release_output_fn release_output_cb;
    void *copy_output_ctx;
    bool is_idr;
    uint32_t dpb_slot;
    uint32_t av1_tile_cols;
    uint32_t av1_tile_rows;
    bool av1_sb_128;
    bool av1_tier3;
    uint64_t timeout_ns;
    /* Real codec parameter sets & DPB state (required for real VCN 5.0 DEC_MSG) */
    uint32_t nal_length_size;     /* 0 = Annex-B, 1/2/4 = AVCC/HVCC length-prefixed */
    const uint32_t *slice_offsets;
    uint32_t slice_count;
    const struct garnet_vt_h264_parameters *h264_params;
    struct garnet_vt_h264_dpb *h264_dpb;
    const struct garnet_vt_h265_parameters *h265_params;
    struct garnet_vt_h265_dpb *h265_dpb;
    const struct garnet_vt_av1_parameters *av1_params;
    struct garnet_vt_av1_dpb *av1_dpb;
};

struct garnet_vcn5_encode_job {
    const void *input_luma;
    size_t input_luma_bytes;
    const void *input_chroma;
    size_t input_chroma_bytes;
    uint32_t luma_pitch;
    uint32_t chroma_pitch;
    bool force_keyframe;
    int32_t qp;
    uint8_t *out_bitstream;
    size_t out_bitstream_capacity;
    uint64_t timeout_ns;
    /* Real encoder parameters & framing options */
    const struct garnet_vt_h264_encoder *h264_enc;
    const struct garnet_vt_h265_encoder *h265_enc;
    bool prepend_param_sets;      /* true: prepend Annex-B SPS/PPS(/VPS) on IDR frames */
    bool has_rc_override;
    struct garnet_vcn5_encode_rc_params rc_override;
};

struct garnet_vcn5_client;
struct garnet_vcn5_session;

/* ---- Environment, Capability & Profile Policy ---- */

bool garnet_vcn5_native_env_enabled(const char *env_val);
bool garnet_vcn5_native_enabled(void);
bool garnet_vcn5_zero_copy_env_enabled(const char *env_val);
bool garnet_vcn5_zero_copy_enabled(void);
bool garnet_vcn5_native_decode_opt_in_enabled(void);
enum garnet_vcn5_codec garnet_vcn5_codec_from_fourcc(uint32_t fourcc);
const char *garnet_vcn5_fallback_reason_str(enum garnet_vcn5_fallback_reason reason);

bool garnet_vcn5_profile_supported(const struct garnet_vcn5_profile_desc *desc,
                                   uint32_t vcn_flags,
                                   uint32_t codec_disable_mask,
                                   enum garnet_vcn5_fallback_reason *reason_out);

/* Override default transport (pass NULL to restore platform default). */
void garnet_vcn5_set_transport(const struct garnet_vcn5_transport *transport);

/* ---- Unified-Ring IB & Real Codec Message Builders & Validators ---- */

uint32_t garnet_vcn5_build_common_fence_ib(uint32_t *ib_words, uint32_t max_words,
                                           uint64_t addr, uint32_t value);

uint32_t garnet_vcn5_build_decode_session_ib(uint32_t *ib_words, uint32_t max_words,
                                             uint32_t *msg_words, uint32_t max_msg_words,
                                             bool destroy, uint32_t session_handle,
                                             enum garnet_vcn5_codec codec,
                                             uint32_t width, uint32_t height,
                                             uint64_t msg_va, uint64_t session_ctx_va);

uint32_t garnet_vcn5_build_decode_frame_ib(uint32_t *ib_words, uint32_t max_words,
                                           uint32_t *msg_words, uint32_t max_msg_words,
                                           const struct garnet_vcn5_decode_frame_desc *desc);

uint32_t garnet_vcn5_build_encode_session_ib(uint32_t *ib_words, uint32_t max_words,
                                             bool close_session,
                                             enum garnet_vcn5_codec codec,
                                             uint32_t coded_w, uint32_t coded_h,
                                             uint32_t pad_w, uint32_t pad_h,
                                             uint64_t session_ctx_va, uint32_t task_id);

uint32_t garnet_vcn5_build_encode_init_rc_ib(uint32_t *ib_words, uint32_t max_words,
                                             enum garnet_vcn5_codec codec,
                                             uint32_t coded_w, uint32_t coded_h,
                                             uint32_t pad_w, uint32_t pad_h,
                                             uint64_t session_ctx_va, uint32_t task_id,
                                             const struct garnet_vcn5_encode_rc_params *rc);

uint32_t garnet_vcn5_build_encode_reinit_rc_ib(uint32_t *ib_words, uint32_t max_words,
                                               enum garnet_vcn5_codec codec,
                                               uint32_t coded_w, uint32_t coded_h,
                                               uint32_t pad_w, uint32_t pad_h,
                                               uint64_t session_ctx_va, uint32_t task_id,
                                               const struct garnet_vcn5_encode_rc_params *rc);

uint32_t garnet_vcn5_build_encode_frame_ib(uint32_t *ib_words, uint32_t max_words,
                                           const struct garnet_vcn5_encode_frame_desc *desc);

bool garnet_vcn5_validate_ib(const uint32_t *words, uint32_t word_count, uint32_t engine_mask);

/* Real MIT Mesa-ported codec payload builders (garnet_vcn5_codecs.c) */
bool garnet_vcn5_h26x_prepare_bitstream(enum garnet_vcn5_codec codec,
                                        const uint8_t *src, size_t src_bytes,
                                        uint32_t nal_length_size,
                                        uint8_t *dst, size_t dst_cap, size_t *out_bytes,
                                        uint32_t *out_slice_offsets, uint32_t max_slices,
                                        uint32_t *out_slice_count);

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
                                        struct garnet_vt_h264_dpb *out_next_dpb);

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
                                        struct garnet_vt_h265_dpb *out_next_dpb);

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
                                       struct garnet_vt_av1_dpb *out_next_dpb);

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
                                           struct garnet_vt_h264_dpb *out_next_dpb);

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
                                           struct garnet_vt_h265_dpb *out_next_dpb);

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
                                                 uint8_t *table_buf, size_t table_buf_cap);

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
                                          struct garnet_vt_av1_dpb *out_next_dpb);

void garnet_vcn5_init_av1_hw_ctx(uint8_t *hw_ctx_ptr, size_t hw_ctx_bytes);

size_t garnet_vcn5_serialize_h264_sps_pps(const struct garnet_vt_h264_encoder *enc,
                                          uint32_t width, uint32_t height,
                                          uint32_t profile_idc, uint32_t level_idc,
                                          bool cabac, bool full_range,
                                          uint8_t *out_buf, size_t out_cap);

size_t garnet_vcn5_serialize_hevc_vps_sps_pps(const struct garnet_vt_h265_encoder *enc,
                                              uint32_t width, uint32_t height,
                                              uint32_t bit_depth, uint32_t level_idc,
                                              bool full_range,
                                              uint8_t *out_buf, size_t out_cap);

bool garnet_vcn5_parse_encode_feedback(const uint32_t fb_words[14],
                                       uint32_t max_bs_bytes,
                                       uint32_t *out_offset,
                                       uint32_t *out_bytes);

/* ---- Low-Level 'GRNT' ABI v2.0 Native VCN 5.0 Client ---- */

enum garnet_vcn5_status garnet_vcn5_client_open(const struct garnet_vcn5_transport *transport_opt,
                                                struct garnet_vcn5_client **out_client,
                                                enum garnet_vcn5_fallback_reason *out_reason);

void garnet_vcn5_client_close(struct garnet_vcn5_client *client);

enum garnet_vcn5_status garnet_vcn5_bo_alloc(struct garnet_vcn5_client *client,
                                             uint64_t size, uint64_t alignment,
                                             uint64_t domains, uint64_t domain_flags,
                                             uint32_t vm_flags,
                                             struct garnet_vcn5_bo *out_bo);

enum garnet_vcn5_status garnet_vcn5_bo_import_host(struct garnet_vcn5_client *client,
                                                   uint64_t host_va, uint64_t size,
                                                   uint32_t vm_flags,
                                                   struct garnet_vcn5_bo *out_bo);

void garnet_vcn5_bo_free(struct garnet_vcn5_client *client, struct garnet_vcn5_bo *bo);
void garnet_vcn5_bo_quarantine(struct garnet_vcn5_client *client, struct garnet_vcn5_bo *bo);

enum garnet_vcn5_status garnet_vcn5_client_submit_ib(struct garnet_vcn5_client *client,
                                                     const struct garnet_vcn5_bo *ib_bo,
                                                     uint32_t ib_dwords,
                                                     uint64_t *out_job_id);

enum garnet_vcn5_status garnet_vcn5_client_wait_job(struct garnet_vcn5_client *client,
                                                    uint64_t job_id,
                                                    uint64_t timeout_ns,
                                                    bool *out_done);

enum garnet_vcn5_status garnet_vcn5_client_flush(struct garnet_vcn5_client *client,
                                                 uint64_t timeout_ns);

void garnet_vcn5_client_get_stats(const struct garnet_vcn5_client *client,
                                  struct garnet_vcn5_stats *out_stats);

const struct rdna4n_video_info *garnet_vcn5_client_video_info(const struct garnet_vcn5_client *client);

/* ---- High-Level Native VCN 5.0 Decode/Encode Session (Multi-Concurrent, Zero-Leak) ---- */

enum garnet_vcn5_status garnet_vcn5_session_open(const struct garnet_vcn5_profile_desc *profile,
                                                 const struct garnet_vcn5_transport *transport_opt,
                                                 struct garnet_vcn5_session **out_session,
                                                 enum garnet_vcn5_fallback_reason *out_reason);

void garnet_vcn5_session_close(struct garnet_vcn5_session *session);

enum garnet_vcn5_status garnet_vcn5_session_submit_decode(struct garnet_vcn5_session *session,
                                                          const struct garnet_vcn5_decode_job *job,
                                                          uint64_t *out_fence);

enum garnet_vcn5_status garnet_vcn5_session_submit_encode(struct garnet_vcn5_session *session,
                                                          const struct garnet_vcn5_encode_job *job,
                                                          uint64_t *out_fence);

enum garnet_vcn5_status garnet_vcn5_session_query_fence(struct garnet_vcn5_session *session,
                                                        uint64_t fence,
                                                        bool wait,
                                                        uint64_t timeout_ns,
                                                        bool *out_done,
                                                        size_t *out_encoded_bytes);

enum garnet_vcn5_status garnet_vcn5_session_flush(struct garnet_vcn5_session *session,
                                                  uint64_t timeout_ns);

void garnet_vcn5_session_get_stats(const struct garnet_vcn5_session *session,
                                   struct garnet_vcn5_stats *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_VCN5_NATIVE_H */
