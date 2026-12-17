/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_blit.h - Direct GFX12 (Navi 44 / GFX1200 and Navi 48 / GFX1201) PM4
 * Blit Command Builder (`PKT3_DMA_DATA` / CP_DMA) and per-CB RADV <-> PM4
 * GL2 coherency + timeline handoff tracker for MTLBlitCommandEncoder.
 *
 * Hardware packet layout matches AMD GFX12 CP PM4 specification
 * (cp_pm4_table_data_gfx12.json), Mesa RADV radv_cp_dma.c, and
 * src/garnet/src/amd/native_buffer_pure.h.
 *
 * GFX12 hardware invariants enforced here:
 *  1. CP_DMA routes through MALL (not GL2) on GFX12, so a full GL2/GL1/GL0
 *     ACQUIRE_MEM rinse (0x1C3F1) frames CP_DMA operations on both entry and
 *     exit whenever mixing with shader or RADV work.
 *  2. CP_DMA byte count per packet is chunked to 32736 bytes (32767 & ~31) to
 *     honor the GFX11/GFX12 CP_DMA chunk limit and 32-byte burst alignment.
 *  3. CP_DMA ignores PTE.D (GFX12 Inline DCC), so any tiled or DCC texture
 *     fails closed to RADV. Only provably linear, non-DCC 2D textures with
 *     known GPU VA and validated bounds/pitch are admitted.
 *  4. On MEC compute queues (RDNA4N_HW_IP_COMPUTE), DW1 bit 31 (CP_SYNC) and
 *     bit 0 (ENGINE_SEL) are reserved 0 and PFP_SYNC_ME does not exist; on
 *     GFX queues (RDNA4N_HW_IP_GFX), CP_SYNC is set on the final packet and
 *     followed by PFP_SYNC_ME before ACQUIRE_MEM.
 */
#ifndef GARNET_METAL_PM4_GM_PM4_BLIT_H
#define GARNET_METAL_PM4_GM_PM4_BLIT_H

#include "gm_pm4_shader_cache.h"
#include "GarnetNativeABI.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX12 PKT3_DMA_DATA (opcode 0x50, 7 dwords) local definitions ---- */
/* Defined locally so gm_pm4_gfx12_defs.h stays untouched for parallel work. */

#define GM_PM4_BLIT_DMA_PKT_DWORDS         7u
#define GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES    32736u          /* (32767u & ~31u), GFX11/12 erratum */
#define GM_PM4_BLIT_DMA_HW_BYTE_MASK       0x03FFFFFFu     /* 26-bit BYTE_COUNT[25:0] on GFX9+ */
#define GM_PM4_BLIT_ALIGN_BYTES            4u              /* 4-byte dword alignment */
#define GM_PM4_BLIT_MAX_OP_BYTES           (64ull << 20)   /* 64 MiB cap per PM4 blit op */
#define GM_PM4_BLIT_MAX_ROW_COPIES         4096u           /* Max uncoalesced 2D scanline packets */

/* DW1 (DMA_DATA control word) bitfields */
#define GM_DMA_DATA_ENGINE_ME              0u
#define GM_DMA_DATA_ENGINE_PFP             (1u << 0)
#define GM_DMA_DATA_SRC_TEMPORAL_SHIFT     13u
#define GM_DMA_DATA_DST_SEL_SHIFT          20u
#define GM_DMA_DATA_DST_TEMPORAL_SHIFT     25u
#define GM_DMA_DATA_SRC_SEL_SHIFT          29u
#define GM_DMA_DATA_CP_SYNC                (1u << 31)      /* GFX ME/PFP only; reserved 0 on MEC */

#define GM_DMA_DATA_TEMPORAL_RT            0u
#define GM_DMA_DATA_TEMPORAL_NT            1u
#define GM_DMA_DATA_TEMPORAL_HT            2u
#define GM_DMA_DATA_TEMPORAL_LU            3u

#define GM_DMA_DATA_SRC_SEL_SAS            0u
#define GM_DMA_DATA_SRC_SEL_DATA           2u              /* 32-bit constant fill pattern */
#define GM_DMA_DATA_SRC_SEL_TC_L2          3u              /* GFX12: MALL coherent source */

#define GM_DMA_DATA_DST_SEL_DAS            0u
#define GM_DMA_DATA_DST_SEL_NOWHERE        2u
#define GM_DMA_DATA_DST_SEL_TC_L2          3u              /* GFX12: MALL coherent destination */

#define GM_DMA_DATA_CTRL_FILL_BASE \
    ((GM_DMA_DATA_SRC_SEL_DATA << GM_DMA_DATA_SRC_SEL_SHIFT) | \
     (GM_DMA_DATA_DST_SEL_TC_L2 << GM_DMA_DATA_DST_SEL_SHIFT))

#define GM_DMA_DATA_CTRL_COPY_BASE \
    ((GM_DMA_DATA_SRC_SEL_TC_L2 << GM_DMA_DATA_SRC_SEL_SHIFT) | \
     (GM_DMA_DATA_DST_SEL_TC_L2 << GM_DMA_DATA_DST_SEL_SHIFT))

/* DW6 (DMA_DATA command word) bitfields */
#define GM_DMA_DATA_CMD_SAS_REG            (1u << 26)      /* 0 = memory, 1 = register */
#define GM_DMA_DATA_CMD_DAS_REG            (1u << 27)      /* 0 = memory, 1 = register */
#define GM_DMA_DATA_CMD_SAIC_NO_INC        (1u << 28)      /* 0 = increment, 1 = no-increment */
#define GM_DMA_DATA_CMD_DAIC_NO_INC        (1u << 29)      /* 0 = increment, 1 = no-increment */
#define GM_DMA_DATA_CMD_RAW_WAIT           (1u << 30)      /* Wait for prior CP_DMA writes */
#define GM_DMA_DATA_CMD_DIS_WC             (1u << 31)      /* Disable write confirmation */

/* Compile-time parity checks against RX 9060 XT native_buffer_pure.h constants. */
GM_PM4_STATIC_ASSERT(GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES == 32736u,
                     "GFX12 CP_DMA chunk size must match native_buffer_pure.h");
GM_PM4_STATIC_ASSERT(GM_DMA_DATA_CTRL_FILL_BASE == 0x40300000u,
                     "GFX12 CP_DMA fill control base parity");
GM_PM4_STATIC_ASSERT(GM_DMA_DATA_CTRL_COPY_BASE == 0x60300000u,
                     "GFX12 CP_DMA copy control base parity");
GM_PM4_STATIC_ASSERT(GM_DMA_DATA_CP_SYNC == 0x80000000u,
                     "GFX12 CP_DMA CP_SYNC bit parity");
GM_PM4_STATIC_ASSERT(GM_DMA_DATA_CMD_RAW_WAIT == (1u << 30),
                     "GFX12 CP_DMA RAW_WAIT bit parity");

static inline uint32_t gm_pm4_dma_data_ctrl(uint32_t src_sel,
                                            uint32_t dst_sel,
                                            uint32_t src_temporal,
                                            uint32_t dst_temporal,
                                            bool cp_sync,
                                            bool is_mec) {
    uint32_t w = ((src_sel & 0x3u) << GM_DMA_DATA_SRC_SEL_SHIFT) |
                 ((dst_sel & 0x3u) << GM_DMA_DATA_DST_SEL_SHIFT) |
                 ((src_temporal & 0x3u) << GM_DMA_DATA_SRC_TEMPORAL_SHIFT) |
                 ((dst_temporal & 0x3u) << GM_DMA_DATA_DST_TEMPORAL_SHIFT);
    if (cp_sync && !is_mec) {
        w |= GM_DMA_DATA_CP_SYNC;
    }
    return w;
}

static inline uint32_t gm_pm4_dma_data_cmd(uint32_t byte_count,
                                           bool sas_reg,
                                           bool das_reg,
                                           bool saic_no_inc,
                                           bool daic_no_inc,
                                           bool raw_wait,
                                           bool dis_wc) {
    uint32_t w = byte_count & GM_PM4_BLIT_DMA_HW_BYTE_MASK;
    if (sas_reg)     w |= GM_DMA_DATA_CMD_SAS_REG;
    if (das_reg)     w |= GM_DMA_DATA_CMD_DAS_REG;
    if (saic_no_inc) w |= GM_DMA_DATA_CMD_SAIC_NO_INC;
    if (daic_no_inc) w |= GM_DMA_DATA_CMD_DAIC_NO_INC;
    if (raw_wait)    w |= GM_DMA_DATA_CMD_RAW_WAIT;
    if (dis_wc)      w |= GM_DMA_DATA_CMD_DIS_WC;
    return w;
}

/* Replicate a fill byte across all 4 bytes of a 32-bit CP_DMA DATA word. */
static inline uint32_t gm_pm4_blit_fill_word(uint8_t value) {
    return (uint32_t)value * 0x01010101u;
}

/* ---- Structured eligibility / fallback reason codes ---- */
typedef enum {
    GM_PM4_BLIT_OK                     = 0,
    GM_PM4_BLIT_FB_DISABLED            = 1,
    GM_PM4_BLIT_FB_UNSUPPORTED_GPU     = 2,
    GM_PM4_BLIT_FB_NO_GPU_VA           = 3,
    GM_PM4_BLIT_FB_UNALIGNED           = 4,
    GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT  = 5,
    GM_PM4_BLIT_FB_MSAA                = 6,
    GM_PM4_BLIT_FB_DEPTH_STENCIL       = 7,
    GM_PM4_BLIT_FB_COMPRESSED          = 8,
    GM_PM4_BLIT_FB_HOST_IMPORT_SYNC    = 9,
    GM_PM4_BLIT_FB_SIZE_OVERFLOW       = 10,
    GM_PM4_BLIT_FB_TILED_DCC           = 11,
    GM_PM4_BLIT_FB_OVERLAP             = 12
} gm_pm4_blit_reason_t;

typedef enum {
    GM_PM4_BLIT_QUEUE_COMPUTE = 0, /* Dedicated MEC compute queue (RDNA4N_HW_IP_COMPUTE) */
    GM_PM4_BLIT_QUEUE_GFX     = 1  /* GFX ME/PFP queue (RDNA4N_HW_IP_GFX) */
} gm_pm4_blit_queue_t;

typedef enum {
    GM_PM4_BLIT_DIR_BUF_TO_TEX = 0,
    GM_PM4_BLIT_DIR_TEX_TO_BUF = 1
} gm_pm4_blit_tex_dir_t;

/* ---- Operation descriptors for eligibility classification and emission ---- */
typedef struct {
    uint32_t    gc_version;
    uint64_t    src_gpu_va;
    uint64_t    src_offset;
    uint64_t    src_buffer_len;
    uint64_t    dst_gpu_va;
    uint64_t    dst_offset;
    uint64_t    dst_buffer_len;
    uint64_t    size;
    bool        dst_read_only;
    bool        needs_host_import_sync;
    const char *global_env_override; /* NULL => getenv("GARNET_NATIVE_PM4") */
    const char *blit_env_override;   /* NULL => getenv("GARNET_NATIVE_PM4_BLIT") */
} gm_pm4_blit_buf_copy_desc_t;

typedef struct {
    uint32_t    gc_version;
    uint64_t    dst_gpu_va;
    uint64_t    dst_offset;
    uint64_t    dst_buffer_len;
    uint64_t    size;
    uint8_t     value;
    bool        dst_read_only;
    bool        needs_host_import_sync;
    const char *global_env_override;
    const char *blit_env_override;
} gm_pm4_blit_buf_fill_desc_t;

typedef struct {
    uint32_t              gc_version;
    gm_pm4_blit_tex_dir_t dir;

    /* Buffer side */
    uint64_t              buf_gpu_va;
    uint64_t              buf_offset;
    uint64_t              buf_len;
    uint64_t              buf_bytes_per_row;
    uint64_t              buf_bytes_per_image;

    /* Texture side (strictly linear non-DCC 2D backing only) */
    uint64_t              tex_gpu_va;          /* Base GPU VA of linear texture backing */
    uint64_t              tex_backing_len;     /* Byte extent available from tex_gpu_va */
    uint64_t              tex_bytes_per_row;   /* Linear row stride in bytes */
    uint32_t              tex_width;
    uint32_t              tex_height;
    uint32_t              tex_depth;
    uint32_t              mip_level;
    uint32_t              array_slice;
    uint32_t              sample_count;
    uint32_t              bpp;                 /* Uncompressed bytes per pixel (1/2/4/8/16) */
    uint32_t              block_dim;           /* Must be 1 (uncompressed) */
    uint32_t              swizzle_mode;        /* Must be 0 (linear) */
    uint32_t              blit_options;        /* Must be 0 (MTLBlitOptionNone) */

    /* Sub-region */
    uint32_t              origin_x;
    uint32_t              origin_y;
    uint32_t              origin_z;
    uint32_t              extent_w;
    uint32_t              extent_h;
    uint32_t              extent_d;

    /* Safety / layout flags */
    bool                  tex_is_linear;       /* Must be true (buffer-backed linear) */
    bool                  tex_has_dcc;         /* Must be false (never corrupt Inline DCC) */
    bool                  is_3d;               /* Must be false */
    bool                  is_compressed;       /* Must be false (BC/ASTC/ETC/PVRTC) */
    bool                  is_depth_stencil;    /* Must be false */
    bool                  is_planar_or_yuv;    /* Must be false */
    bool                  is_cross_format;     /* Must be false */
    bool                  is_iosurface;        /* Must be false */
    bool                  dst_read_only;       /* Must be false */
    bool                  needs_host_import_sync; /* Must be false */

    const char           *global_env_override;
    const char           *blit_env_override;
} gm_pm4_blit_buf_tex_desc_t;

/* Validated linear buffer <-> linear 2D texture transfer plan. */
typedef struct {
    uint64_t buf_start_va;
    uint64_t tex_start_va;
    uint64_t buf_row_stride;
    uint64_t tex_row_stride;
    uint64_t row_bytes;
    uint64_t total_bytes;
    uint32_t row_count;
    bool     coalesced_1d; /* True when pitches match tightly -> single contiguous transfer */
} gm_pm4_blit_buf_tex_plan_t;

/* ---- PM4 Blit IB encoder ---- */
typedef struct {
    uint32_t           *buf;
    uint32_t            len_dw;
    uint32_t            cap_dw;
    uint32_t            max_dw;
    bool                growable;
    bool                overflowed;
    uint32_t            gc_version;
    gm_pm4_blit_queue_t queue;

    /* Cache coherency state */
    bool                preamble_emitted;
    bool                pm4_dirty_gl2; /* True after DMA_DATA writes until GL2 WB+INV barrier */

    /* Telemetry counters */
    uint32_t            ops_emitted;
    uint32_t            dma_packets_emitted;
    uint32_t            barriers_emitted;
    uint32_t            fences_emitted;
    uint64_t            bytes_copied;
    uint64_t            bytes_filled;
} gm_pm4_blit_encoder_t;

/* Wire submit frame matching Garnet.kext RDNA4N_SEL_SUBMIT layout. */
typedef struct {
    struct rdna4n_cs_in hdr;
    struct rdna4n_cs_ib ib;
} gm_pm4_blit_submit_frame_t;

/* ---- Per-CB RADV <-> PM4 Blit transition & GL2 coherency tracker ---- */
typedef enum {
    GM_PM4_BLIT_CB_IDLE     = 0,
    GM_PM4_BLIT_CB_RADV     = 1,
    GM_PM4_BLIT_CB_PM4_BLIT = 2
} gm_pm4_blit_cb_domain_t;

typedef struct {
    gm_pm4_blit_cb_domain_t active_domain;
    bool                    pm4_dirty_gl2;
    bool                    radv_dirty_for_pm4;
    bool                    needs_radv_post_barrier;
    bool                    needs_timeline_handoff;
    uint32_t                radv_to_pm4_transitions;
    uint32_t                pm4_to_radv_transitions;
    uint32_t                gl2_flushes_emitted;
    uint32_t                timeline_handoffs;
} gm_pm4_blit_cb_sync_t;

/* ---- Runtime policy & diagnostics ---- */

/*
 * Respects GARNET_NATIVE_PM4 opt-in policy (default OFF until live RX 9060 XT
 * sign-off) with explicit GARNET_NATIVE_PM4_BLIT=0 kill-switch.
 * Enabled iff GARNET_NATIVE_PM4 is enabled AND GARNET_NATIVE_PM4_BLIT is not
 * explicitly disabled ("0", "false", "off", "no").
 */
bool gm_pm4_blit_runtime_enabled(const char *global_env_override,
                                 const char *blit_env_override);

const char *gm_pm4_blit_reason_str(gm_pm4_blit_reason_t reason);

/* ---- Eligibility classifiers (fail-closed) ---- */
gm_pm4_blit_reason_t gm_pm4_blit_classify_buf_copy(const gm_pm4_blit_buf_copy_desc_t *desc);
gm_pm4_blit_reason_t gm_pm4_blit_classify_buf_fill(const gm_pm4_blit_buf_fill_desc_t *desc);
gm_pm4_blit_reason_t gm_pm4_blit_classify_buf_tex(const gm_pm4_blit_buf_tex_desc_t *desc,
                                                  gm_pm4_blit_buf_tex_plan_t *out_plan);

/* ---- Encoder lifecycle ---- */
gm_pm4_status_t gm_pm4_blit_encoder_init_fixed(gm_pm4_blit_encoder_t *enc,
                                               uint32_t gc_version,
                                               gm_pm4_blit_queue_t queue,
                                               uint32_t *ib_buf,
                                               uint32_t cap_dw);

gm_pm4_status_t gm_pm4_blit_encoder_init_growable(gm_pm4_blit_encoder_t *enc,
                                                  uint32_t gc_version,
                                                  gm_pm4_blit_queue_t queue,
                                                  uint32_t initial_cap_dw,
                                                  uint32_t max_dw);

void gm_pm4_blit_encoder_destroy(gm_pm4_blit_encoder_t *enc);

/* ---- Blit packet emitters ---- */
gm_pm4_status_t gm_pm4_blit_copy_buffer(gm_pm4_blit_encoder_t *enc,
                                        const gm_pm4_blit_buf_copy_desc_t *desc,
                                        gm_pm4_blit_reason_t *out_reason);

gm_pm4_status_t gm_pm4_blit_fill_buffer(gm_pm4_blit_encoder_t *enc,
                                        const gm_pm4_blit_buf_fill_desc_t *desc,
                                        gm_pm4_blit_reason_t *out_reason);

gm_pm4_status_t gm_pm4_blit_copy_buf_tex(gm_pm4_blit_encoder_t *enc,
                                         const gm_pm4_blit_buf_tex_desc_t *desc,
                                         gm_pm4_blit_reason_t *out_reason);

/* Low-level GFX12 CP_DMA packet emitter with explicit SAIC/DAIC/RAW_WAIT/L2 control. */
gm_pm4_status_t gm_pm4_blit_emit_dma_data(gm_pm4_blit_encoder_t *enc,
                                          uint64_t src_addr_or_data,
                                          uint64_t dst_addr,
                                          uint32_t byte_count,
                                          bool is_fill,
                                          bool saic_no_inc,
                                          bool daic_no_inc,
                                          bool raw_wait,
                                          bool cp_sync);

/* Emits GFX12 GL2/GL1/GL0 writeback+invalidate barrier (preceded by PFP_SYNC_ME on GFX). */
gm_pm4_status_t gm_pm4_blit_emit_gl2_barrier(gm_pm4_blit_encoder_t *enc);

/* Emits 64-bit GFX12 RELEASE_MEM with GL2 WB (and optional GL2 INV) + optional interrupt. */
gm_pm4_status_t gm_pm4_blit_emit_release_mem(gm_pm4_blit_encoder_t *enc,
                                             uint64_t fence_gpu_va,
                                             uint64_t timeline_value,
                                             bool interrupt,
                                             bool inv_l2);

/* Emits trailing GL2 coherency barrier if pm4_dirty_gl2 and pads IB to 8-dword alignment. */
gm_pm4_status_t gm_pm4_blit_encoder_finalize(gm_pm4_blit_encoder_t *enc);

/* Frames a validated RDNA4N_SEL_SUBMIT payload for the finalized blit IB. */
gm_pm4_status_t gm_pm4_blit_frame_submit(const gm_pm4_blit_encoder_t *enc,
                                         uint32_t ctx_id,
                                         uint64_t ib_gpu_va,
                                         bool has_fence,
                                         uint32_t fence_handle,
                                         uint32_t fence_offset,
                                         gm_pm4_blit_submit_frame_t *out_frame);

/* ---- Per-CB RADV <-> PM4 transition helper ---- */
void gm_pm4_blit_cb_sync_init(gm_pm4_blit_cb_sync_t *sync);
void gm_pm4_blit_cb_note_radv_work(gm_pm4_blit_cb_sync_t *sync);
gm_pm4_status_t gm_pm4_blit_cb_enter_pm4(gm_pm4_blit_cb_sync_t *sync,
                                         gm_pm4_blit_encoder_t *enc);
void gm_pm4_blit_cb_note_pm4_write(gm_pm4_blit_cb_sync_t *sync);
gm_pm4_status_t gm_pm4_blit_cb_leave_pm4_for_radv(gm_pm4_blit_cb_sync_t *sync,
                                                  gm_pm4_blit_encoder_t *enc,
                                                  bool emit_release_mem,
                                                  uint64_t fence_gpu_va,
                                                  uint64_t timeline_value,
                                                  bool fence_interrupt);
bool gm_pm4_blit_cb_consume_radv_post_barrier(gm_pm4_blit_cb_sync_t *sync);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_PM4_GM_PM4_BLIT_H */
