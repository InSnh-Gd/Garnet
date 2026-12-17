/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_blit.c - Direct GFX12 PM4 Blit Command Builder (PKT3_DMA_DATA / CP_DMA)
 * and per-CB RADV <-> PM4 GL2 coherency + timeline handoff tracker.
 */
#include "gm_pm4_blit.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ---- Internal helpers ---- */
static bool str_eq_nocase(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool va_is_canonical_48(uint64_t va) {
    uint64_t hi = va >> 47;
    return hi == 0ull || hi == 0x1FFFFull;
}

static bool va_range_valid(uint64_t base, uint64_t offset, uint64_t len, uint64_t *out_start) {
    if (base == 0ull || len == 0ull) return false;
    if (offset > UINT64_MAX - base) return false;
    uint64_t start = base + offset;
    if (len - 1ull > UINT64_MAX - start) return false;
    uint64_t last = start + (len - 1ull);
    if (!va_is_canonical_48(start) || !va_is_canonical_48(last)) return false;
    if ((start >> 47) != (last >> 47)) return false;
    if (out_start) *out_start = start;
    return true;
}

static bool va_ranges_overlap(uint64_t a_start, uint64_t a_len,
                              uint64_t b_start, uint64_t b_len) {
    if (a_len == 0ull || b_len == 0ull) return false;
    uint64_t a_last = a_start + (a_len - 1ull);
    uint64_t b_last = b_start + (b_len - 1ull);
    return a_start <= b_last && b_start <= a_last;
}

static gm_pm4_status_t ib_reserve(gm_pm4_blit_encoder_t *enc, uint32_t need_dw) {
    if (!enc) return GM_PM4_ERR_INVALID_ARG;
    if (enc->overflowed) return GM_PM4_ERR_IB_OVERFLOW;
    if (need_dw > enc->max_dw || enc->len_dw > enc->max_dw - need_dw) {
        enc->overflowed = true;
        return GM_PM4_ERR_IB_OVERFLOW;
    }
    uint32_t target = enc->len_dw + need_dw;
    if (target <= enc->cap_dw) return GM_PM4_OK;
    if (!enc->growable) {
        enc->overflowed = true;
        return GM_PM4_ERR_IB_OVERFLOW;
    }
    uint32_t new_cap = enc->cap_dw ? enc->cap_dw : 64u;
    while (new_cap < target) {
        if (new_cap > enc->max_dw / 2u) {
            new_cap = enc->max_dw;
            break;
        }
        new_cap *= 2u;
    }
    if (new_cap < target) {
        enc->overflowed = true;
        return GM_PM4_ERR_IB_OVERFLOW;
    }
    uint32_t *new_buf = (uint32_t *)realloc(enc->buf, (size_t)new_cap * sizeof(uint32_t));
    if (!new_buf) {
        enc->overflowed = true;
        return GM_PM4_ERR_OOM;
    }
    enc->buf = new_buf;
    enc->cap_dw = new_cap;
    return GM_PM4_OK;
}

static inline void ib_put(gm_pm4_blit_encoder_t *enc, uint32_t dw) {
    enc->buf[enc->len_dw++] = dw;
}

static void emit_acquire_mem_full(gm_pm4_blit_encoder_t *enc) {
    /* 8-dword GFX12 ACQUIRE_MEM full GL2/GL1/GLV/GLK/GLM/GLI rinse (0x1C3F1). */
    ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_ACQUIRE_MEM, 6u));
    ib_put(enc, 0u);
    ib_put(enc, 0xFFFFFFFFu);
    ib_put(enc, 0x00FFFFFFu);
    ib_put(enc, 0u);
    ib_put(enc, 0u);
    ib_put(enc, 10u);
    ib_put(enc, GM_GCR_CNTL_DEVICE_FULL);
}

static void emit_dma_packet_unchecked(gm_pm4_blit_encoder_t *enc,
                                      uint64_t src_addr_or_data,
                                      uint64_t dst_addr,
                                      uint32_t byte_count,
                                      bool is_fill,
                                      bool saic_no_inc,
                                      bool daic_no_inc,
                                      bool raw_wait,
                                      bool cp_sync) {
    const bool is_mec = (enc->queue == GM_PM4_BLIT_QUEUE_COMPUTE);
    const uint32_t src_sel = is_fill ? GM_DMA_DATA_SRC_SEL_DATA : GM_DMA_DATA_SRC_SEL_TC_L2;
    const uint32_t ctrl = gm_pm4_dma_data_ctrl(src_sel,
                                               GM_DMA_DATA_DST_SEL_TC_L2,
                                               GM_DMA_DATA_TEMPORAL_RT,
                                               GM_DMA_DATA_TEMPORAL_RT,
                                               cp_sync,
                                               is_mec);
    const uint32_t cmd = gm_pm4_dma_data_cmd(byte_count,
                                             false, false,
                                             saic_no_inc, daic_no_inc,
                                             raw_wait, false);
    ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_DMA_DATA, 5u));
    ib_put(enc, ctrl);
    ib_put(enc, (uint32_t)(src_addr_or_data & 0xFFFFFFFFull));
    ib_put(enc, is_fill ? 0u : (uint32_t)(src_addr_or_data >> 32));
    ib_put(enc, (uint32_t)(dst_addr & 0xFFFFFFFFull));
    ib_put(enc, (uint32_t)(dst_addr >> 32));
    ib_put(enc, cmd);
    ++enc->dma_packets_emitted;
}

static bool bpp_is_supported_linear(uint32_t bpp) {
    return bpp == 1u || bpp == 2u || bpp == 4u || bpp == 8u || bpp == 16u;
}

/* ---- Runtime policy & diagnostics ---- */
bool gm_pm4_blit_runtime_enabled(const char *global_env_override,
                                 const char *blit_env_override) {
    if (!gm_pm4_runtime_enabled(global_env_override)) {
        return false;
    }
    const char *bval = blit_env_override ? blit_env_override : getenv("GARNET_NATIVE_PM4_BLIT");
    if (!bval || bval[0] == '\0') {
        return true;
    }
    if (strcmp(bval, "0") == 0 ||
        str_eq_nocase(bval, "false") ||
        str_eq_nocase(bval, "off") ||
        str_eq_nocase(bval, "no")) {
        return false;
    }
    return strcmp(bval, "1") == 0 ||
           str_eq_nocase(bval, "true") ||
           str_eq_nocase(bval, "on") ||
           str_eq_nocase(bval, "yes");
}

const char *gm_pm4_blit_reason_str(gm_pm4_blit_reason_t reason) {
    switch (reason) {
        case GM_PM4_BLIT_OK:                    return "ok";
        case GM_PM4_BLIT_FB_DISABLED:           return "disabled";
        case GM_PM4_BLIT_FB_UNSUPPORTED_GPU:    return "unsupported-gpu";
        case GM_PM4_BLIT_FB_NO_GPU_VA:          return "no-gpu-va";
        case GM_PM4_BLIT_FB_UNALIGNED:          return "unaligned";
        case GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT: return "unsupported-format";
        case GM_PM4_BLIT_FB_MSAA:               return "msaa";
        case GM_PM4_BLIT_FB_DEPTH_STENCIL:      return "depth-stencil";
        case GM_PM4_BLIT_FB_COMPRESSED:         return "compressed";
        case GM_PM4_BLIT_FB_HOST_IMPORT_SYNC:   return "host-import-sync";
        case GM_PM4_BLIT_FB_SIZE_OVERFLOW:      return "size-overflow";
        case GM_PM4_BLIT_FB_TILED_DCC:          return "tiled-dcc";
        case GM_PM4_BLIT_FB_OVERLAP:            return "overlap";
        default:                                return "unknown";
    }
}

/* ---- Eligibility classifiers ---- */
gm_pm4_blit_reason_t gm_pm4_blit_classify_buf_copy(const gm_pm4_blit_buf_copy_desc_t *desc) {
    if (!desc) return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    if (!gm_pm4_blit_runtime_enabled(desc->global_env_override, desc->blit_env_override)) {
        return GM_PM4_BLIT_FB_DISABLED;
    }
    if (!gm_pm4_gc_is_gfx12(desc->gc_version)) {
        return GM_PM4_BLIT_FB_UNSUPPORTED_GPU;
    }
    if (desc->dst_read_only || desc->needs_host_import_sync) {
        return GM_PM4_BLIT_FB_HOST_IMPORT_SYNC;
    }
    if (desc->size == 0ull || desc->size > GM_PM4_BLIT_MAX_OP_BYTES) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }
    if (desc->src_offset > desc->src_buffer_len ||
        desc->size > desc->src_buffer_len - desc->src_offset ||
        desc->dst_offset > desc->dst_buffer_len ||
        desc->size > desc->dst_buffer_len - desc->dst_offset) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }
    if (desc->src_gpu_va == 0ull || desc->dst_gpu_va == 0ull) {
        return GM_PM4_BLIT_FB_NO_GPU_VA;
    }
    uint64_t src_addr = 0ull, dst_addr = 0ull;
    if (!va_range_valid(desc->src_gpu_va, desc->src_offset, desc->size, &src_addr) ||
        !va_range_valid(desc->dst_gpu_va, desc->dst_offset, desc->size, &dst_addr)) {
        return GM_PM4_BLIT_FB_NO_GPU_VA;
    }
    if (((src_addr | dst_addr | desc->size) & (GM_PM4_BLIT_ALIGN_BYTES - 1u)) != 0ull) {
        return GM_PM4_BLIT_FB_UNALIGNED;
    }
    if (va_ranges_overlap(src_addr, desc->size, dst_addr, desc->size)) {
        return GM_PM4_BLIT_FB_OVERLAP;
    }
    return GM_PM4_BLIT_OK;
}

gm_pm4_blit_reason_t gm_pm4_blit_classify_buf_fill(const gm_pm4_blit_buf_fill_desc_t *desc) {
    if (!desc) return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    if (!gm_pm4_blit_runtime_enabled(desc->global_env_override, desc->blit_env_override)) {
        return GM_PM4_BLIT_FB_DISABLED;
    }
    if (!gm_pm4_gc_is_gfx12(desc->gc_version)) {
        return GM_PM4_BLIT_FB_UNSUPPORTED_GPU;
    }
    if (desc->dst_read_only || desc->needs_host_import_sync) {
        return GM_PM4_BLIT_FB_HOST_IMPORT_SYNC;
    }
    if (desc->size == 0ull || desc->size > GM_PM4_BLIT_MAX_OP_BYTES) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }
    if (desc->dst_offset > desc->dst_buffer_len ||
        desc->size > desc->dst_buffer_len - desc->dst_offset) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }
    if (desc->dst_gpu_va == 0ull) {
        return GM_PM4_BLIT_FB_NO_GPU_VA;
    }
    uint64_t dst_addr = 0ull;
    if (!va_range_valid(desc->dst_gpu_va, desc->dst_offset, desc->size, &dst_addr)) {
        return GM_PM4_BLIT_FB_NO_GPU_VA;
    }
    /* CP_DMA DATA mode writes 32-bit words; fail closed to RADV on non-4B edges. */
    if (((dst_addr | desc->size) & (GM_PM4_BLIT_ALIGN_BYTES - 1u)) != 0ull) {
        return GM_PM4_BLIT_FB_UNALIGNED;
    }
    return GM_PM4_BLIT_OK;
}

gm_pm4_blit_reason_t gm_pm4_blit_classify_buf_tex(const gm_pm4_blit_buf_tex_desc_t *desc,
                                                  gm_pm4_blit_buf_tex_plan_t *out_plan) {
    if (out_plan) memset(out_plan, 0, sizeof(*out_plan));
    if (!desc) return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    if (!gm_pm4_blit_runtime_enabled(desc->global_env_override, desc->blit_env_override)) {
        return GM_PM4_BLIT_FB_DISABLED;
    }
    if (!gm_pm4_gc_is_gfx12(desc->gc_version)) {
        return GM_PM4_BLIT_FB_UNSUPPORTED_GPU;
    }
    if (desc->dir != GM_PM4_BLIT_DIR_BUF_TO_TEX && desc->dir != GM_PM4_BLIT_DIR_TEX_TO_BUF) {
        return GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT;
    }
    if (desc->dst_read_only || desc->needs_host_import_sync || desc->is_iosurface) {
        return GM_PM4_BLIT_FB_HOST_IMPORT_SYNC;
    }
    if (desc->sample_count != 1u) {
        return GM_PM4_BLIT_FB_MSAA;
    }
    if (desc->is_depth_stencil || desc->blit_options != 0u) {
        return GM_PM4_BLIT_FB_DEPTH_STENCIL;
    }
    if (desc->is_compressed || desc->block_dim != 1u) {
        return GM_PM4_BLIT_FB_COMPRESSED;
    }
    /* CP_DMA ignores PTE.D (GFX12 Inline DCC); fail closed on any non-linear or DCC texture. */
    if (!desc->tex_is_linear || desc->tex_has_dcc || desc->swizzle_mode != 0u) {
        return GM_PM4_BLIT_FB_TILED_DCC;
    }
    if (desc->is_planar_or_yuv || desc->is_cross_format || desc->is_3d ||
        !bpp_is_supported_linear(desc->bpp) ||
        desc->mip_level != 0u || desc->array_slice != 0u ||
        desc->tex_depth != 1u || desc->origin_z != 0u || desc->extent_d != 1u) {
        return GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT;
    }
    if (desc->tex_width == 0u || desc->tex_height == 0u ||
        desc->extent_w == 0u || desc->extent_h == 0u) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }
    if ((uint64_t)desc->origin_x + (uint64_t)desc->extent_w > (uint64_t)desc->tex_width ||
        (uint64_t)desc->origin_y + (uint64_t)desc->extent_h > (uint64_t)desc->tex_height) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }

    const uint64_t row_bytes = (uint64_t)desc->extent_w * (uint64_t)desc->bpp;
    const uint64_t full_tex_row = (uint64_t)desc->tex_width * (uint64_t)desc->bpp;
    if (row_bytes == 0ull || desc->tex_bytes_per_row < full_tex_row) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }

    uint64_t eff_buf_bpr = desc->buf_bytes_per_row;
    if (eff_buf_bpr == 0ull) {
        if (desc->extent_h > 1u) return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        eff_buf_bpr = row_bytes;
    } else if (eff_buf_bpr < row_bytes) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }

    if (row_bytes > GM_PM4_BLIT_MAX_OP_BYTES / (uint64_t)desc->extent_h) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }
    const uint64_t total_bytes = row_bytes * (uint64_t)desc->extent_h;
    if (total_bytes == 0ull || total_bytes > GM_PM4_BLIT_MAX_OP_BYTES) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }

    uint64_t buf_span = row_bytes;
    if (desc->extent_h > 1u) {
        const uint64_t prev_rows = (uint64_t)(desc->extent_h - 1u);
        if (eff_buf_bpr > (UINT64_MAX - row_bytes) / prev_rows) {
            return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        }
        buf_span = prev_rows * eff_buf_bpr + row_bytes;
    }
    if (desc->buf_offset > desc->buf_len || buf_span > desc->buf_len - desc->buf_offset) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }

    const uint64_t ox_bytes = (uint64_t)desc->origin_x * (uint64_t)desc->bpp;
    if ((uint64_t)desc->origin_y > 0ull &&
        desc->tex_bytes_per_row > (UINT64_MAX - ox_bytes) / (uint64_t)desc->origin_y) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }
    const uint64_t tex_first_off = (uint64_t)desc->origin_y * desc->tex_bytes_per_row + ox_bytes;

    uint64_t tex_span = row_bytes;
    if (desc->extent_h > 1u) {
        const uint64_t prev_rows = (uint64_t)(desc->extent_h - 1u);
        if (desc->tex_bytes_per_row > (UINT64_MAX - row_bytes) / prev_rows) {
            return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        }
        tex_span = prev_rows * desc->tex_bytes_per_row + row_bytes;
    }
    if (tex_first_off > desc->tex_backing_len ||
        tex_span > desc->tex_backing_len - tex_first_off) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }

    if (desc->buf_gpu_va == 0ull || desc->tex_gpu_va == 0ull) {
        return GM_PM4_BLIT_FB_NO_GPU_VA;
    }
    uint64_t buf_start_va = 0ull, tex_start_va = 0ull;
    if (!va_range_valid(desc->buf_gpu_va, desc->buf_offset, buf_span, &buf_start_va) ||
        !va_range_valid(desc->tex_gpu_va, tex_first_off, tex_span, &tex_start_va)) {
        return GM_PM4_BLIT_FB_NO_GPU_VA;
    }

    const bool coalesced =
        (desc->extent_h == 1u) ||
        (desc->origin_x == 0u && desc->extent_w == desc->tex_width &&
         eff_buf_bpr == row_bytes && desc->tex_bytes_per_row == row_bytes);

    if (!coalesced && desc->extent_h > GM_PM4_BLIT_MAX_ROW_COPIES) {
        return GM_PM4_BLIT_FB_SIZE_OVERFLOW;
    }

    if (((buf_start_va | tex_start_va | row_bytes) & (GM_PM4_BLIT_ALIGN_BYTES - 1u)) != 0ull) {
        return GM_PM4_BLIT_FB_UNALIGNED;
    }
    if (!coalesced &&
        ((eff_buf_bpr | desc->tex_bytes_per_row) & (GM_PM4_BLIT_ALIGN_BYTES - 1u)) != 0ull) {
        return GM_PM4_BLIT_FB_UNALIGNED;
    }
    if (va_ranges_overlap(buf_start_va, buf_span, tex_start_va, tex_span)) {
        return GM_PM4_BLIT_FB_OVERLAP;
    }

    if (out_plan) {
        out_plan->buf_start_va   = buf_start_va;
        out_plan->tex_start_va   = tex_start_va;
        out_plan->buf_row_stride = eff_buf_bpr;
        out_plan->tex_row_stride = desc->tex_bytes_per_row;
        out_plan->row_bytes      = row_bytes;
        out_plan->total_bytes    = total_bytes;
        out_plan->row_count      = desc->extent_h;
        out_plan->coalesced_1d   = coalesced;
    }
    return GM_PM4_BLIT_OK;
}

/* ---- Encoder lifecycle ---- */
gm_pm4_status_t gm_pm4_blit_encoder_init_fixed(gm_pm4_blit_encoder_t *enc,
                                               uint32_t gc_version,
                                               gm_pm4_blit_queue_t queue,
                                               uint32_t *ib_buf,
                                               uint32_t cap_dw) {
    if (!enc || !ib_buf || cap_dw == 0u || cap_dw > GM_GFX12_MAX_IB_DWORDS) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (queue != GM_PM4_BLIT_QUEUE_COMPUTE && queue != GM_PM4_BLIT_QUEUE_GFX) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!gm_pm4_gc_is_gfx12(gc_version)) {
        return GM_PM4_FALLBACK_RADV;
    }
    memset(enc, 0, sizeof(*enc));
    enc->buf        = ib_buf;
    enc->cap_dw     = cap_dw;
    enc->max_dw     = cap_dw;
    enc->growable   = false;
    enc->gc_version = gc_version;
    enc->queue      = queue;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_blit_encoder_init_growable(gm_pm4_blit_encoder_t *enc,
                                                  uint32_t gc_version,
                                                  gm_pm4_blit_queue_t queue,
                                                  uint32_t initial_cap_dw,
                                                  uint32_t max_dw) {
    if (!enc || max_dw == 0u || max_dw > GM_GFX12_MAX_IB_DWORDS) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (queue != GM_PM4_BLIT_QUEUE_COMPUTE && queue != GM_PM4_BLIT_QUEUE_GFX) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!gm_pm4_gc_is_gfx12(gc_version)) {
        return GM_PM4_FALLBACK_RADV;
    }
    uint32_t init_dw = initial_cap_dw ? initial_cap_dw : 256u;
    if (init_dw > max_dw) init_dw = max_dw;
    uint32_t *buf = (uint32_t *)malloc((size_t)init_dw * sizeof(uint32_t));
    if (!buf) return GM_PM4_ERR_OOM;

    memset(enc, 0, sizeof(*enc));
    enc->buf        = buf;
    enc->cap_dw     = init_dw;
    enc->max_dw     = max_dw;
    enc->growable   = true;
    enc->gc_version = gc_version;
    enc->queue      = queue;
    return GM_PM4_OK;
}

void gm_pm4_blit_encoder_destroy(gm_pm4_blit_encoder_t *enc) {
    if (!enc) return;
    if (enc->growable) {
        free(enc->buf);
    }
    memset(enc, 0, sizeof(*enc));
}

/* ---- Blit packet emitters ---- */
gm_pm4_status_t gm_pm4_blit_emit_dma_data(gm_pm4_blit_encoder_t *enc,
                                          uint64_t src_addr_or_data,
                                          uint64_t dst_addr,
                                          uint32_t byte_count,
                                          bool is_fill,
                                          bool saic_no_inc,
                                          bool daic_no_inc,
                                          bool raw_wait,
                                          bool cp_sync) {
    if (!enc || byte_count == 0u || byte_count > GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (dst_addr == 0ull || !va_range_valid(dst_addr, 0ull, byte_count, NULL)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!is_fill && (src_addr_or_data == 0ull ||
                     !va_range_valid(src_addr_or_data, 0ull, byte_count, NULL))) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    const uint32_t need_dw = (enc->preamble_emitted ? 0u : 8u) + GM_PM4_BLIT_DMA_PKT_DWORDS;
    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    if (!enc->preamble_emitted) {
        emit_acquire_mem_full(enc);
        enc->preamble_emitted = true;
        ++enc->barriers_emitted;
    }
    emit_dma_packet_unchecked(enc, src_addr_or_data, dst_addr, byte_count,
                              is_fill, saic_no_inc, daic_no_inc, raw_wait, cp_sync);
    enc->pm4_dirty_gl2 = true;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_blit_copy_buffer(gm_pm4_blit_encoder_t *enc,
                                        const gm_pm4_blit_buf_copy_desc_t *desc,
                                        gm_pm4_blit_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_BLIT_OK;
    if (!enc || !desc) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        return GM_PM4_ERR_INVALID_ARG;
    }
    gm_pm4_blit_reason_t reason = gm_pm4_blit_classify_buf_copy(desc);
    if (reason != GM_PM4_BLIT_OK) {
        if (out_reason) *out_reason = reason;
        return GM_PM4_FALLBACK_RADV;
    }
    if (desc->gc_version != enc->gc_version) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }

    const uint64_t packets64 =
        (desc->size + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
        (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES;
    if (packets64 > (uint64_t)(GM_GFX12_MAX_IB_DWORDS / GM_PM4_BLIT_DMA_PKT_DWORDS)) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        return GM_PM4_ERR_IB_OVERFLOW;
    }
    const uint32_t need_dw =
        (enc->preamble_emitted ? 0u : 8u) + (uint32_t)packets64 * GM_PM4_BLIT_DMA_PKT_DWORDS;
    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    if (!enc->preamble_emitted) {
        emit_acquire_mem_full(enc);
        enc->preamble_emitted = true;
        ++enc->barriers_emitted;
    }

    const uint64_t src_base = desc->src_gpu_va + desc->src_offset;
    const uint64_t dst_base = desc->dst_gpu_va + desc->dst_offset;
    for (uint64_t off = 0ull; off < desc->size; ) {
        const uint64_t rem = desc->size - off;
        const uint32_t chunk = (rem > (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES)
            ? GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES : (uint32_t)rem;
        const bool last = (off + (uint64_t)chunk >= desc->size);
        const bool raw_wait = (off == 0ull);
        emit_dma_packet_unchecked(enc,
                                  src_base + off,
                                  dst_base + off,
                                  chunk,
                                  false, false, false,
                                  raw_wait,
                                  last);
        off += (uint64_t)chunk;
    }
    enc->pm4_dirty_gl2 = true;
    ++enc->ops_emitted;
    enc->bytes_copied += desc->size;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_blit_fill_buffer(gm_pm4_blit_encoder_t *enc,
                                        const gm_pm4_blit_buf_fill_desc_t *desc,
                                        gm_pm4_blit_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_BLIT_OK;
    if (!enc || !desc) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        return GM_PM4_ERR_INVALID_ARG;
    }
    gm_pm4_blit_reason_t reason = gm_pm4_blit_classify_buf_fill(desc);
    if (reason != GM_PM4_BLIT_OK) {
        if (out_reason) *out_reason = reason;
        return GM_PM4_FALLBACK_RADV;
    }
    if (desc->gc_version != enc->gc_version) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }

    const uint64_t packets64 =
        (desc->size + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
        (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES;
    if (packets64 > (uint64_t)(GM_GFX12_MAX_IB_DWORDS / GM_PM4_BLIT_DMA_PKT_DWORDS)) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        return GM_PM4_ERR_IB_OVERFLOW;
    }
    const uint32_t need_dw =
        (enc->preamble_emitted ? 0u : 8u) + (uint32_t)packets64 * GM_PM4_BLIT_DMA_PKT_DWORDS;
    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    if (!enc->preamble_emitted) {
        emit_acquire_mem_full(enc);
        enc->preamble_emitted = true;
        ++enc->barriers_emitted;
    }

    const uint32_t pattern = gm_pm4_blit_fill_word(desc->value);
    const uint64_t dst_base = desc->dst_gpu_va + desc->dst_offset;
    const bool prior_ops = (enc->ops_emitted > 0u);
    for (uint64_t off = 0ull; off < desc->size; ) {
        const uint64_t rem = desc->size - off;
        const uint32_t chunk = (rem > (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES)
            ? GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES : (uint32_t)rem;
        const bool last = (off + (uint64_t)chunk >= desc->size);
        const bool raw_wait = (prior_ops && off == 0ull);
        emit_dma_packet_unchecked(enc,
                                  (uint64_t)pattern,
                                  dst_base + off,
                                  chunk,
                                  true, false, false,
                                  raw_wait,
                                  last);
        off += (uint64_t)chunk;
    }
    enc->pm4_dirty_gl2 = true;
    ++enc->ops_emitted;
    enc->bytes_filled += desc->size;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_blit_copy_buf_tex(gm_pm4_blit_encoder_t *enc,
                                         const gm_pm4_blit_buf_tex_desc_t *desc,
                                         gm_pm4_blit_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_BLIT_OK;
    if (!enc || !desc) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        return GM_PM4_ERR_INVALID_ARG;
    }
    gm_pm4_blit_buf_tex_plan_t plan;
    gm_pm4_blit_reason_t reason = gm_pm4_blit_classify_buf_tex(desc, &plan);
    if (reason != GM_PM4_BLIT_OK) {
        if (out_reason) *out_reason = reason;
        return GM_PM4_FALLBACK_RADV;
    }
    if (desc->gc_version != enc->gc_version) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }

    uint64_t total_packets64 = 0ull;
    if (plan.coalesced_1d) {
        total_packets64 =
            (plan.total_bytes + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
            (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES;
    } else {
        const uint64_t per_row =
            (plan.row_bytes + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
            (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES;
        total_packets64 = per_row * (uint64_t)plan.row_count;
    }
    if (total_packets64 == 0ull ||
        total_packets64 > (uint64_t)(GM_GFX12_MAX_IB_DWORDS / GM_PM4_BLIT_DMA_PKT_DWORDS)) {
        if (out_reason) *out_reason = GM_PM4_BLIT_FB_SIZE_OVERFLOW;
        return GM_PM4_ERR_IB_OVERFLOW;
    }

    const uint32_t need_dw =
        (enc->preamble_emitted ? 0u : 8u) +
        (uint32_t)total_packets64 * GM_PM4_BLIT_DMA_PKT_DWORDS;
    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    if (!enc->preamble_emitted) {
        emit_acquire_mem_full(enc);
        enc->preamble_emitted = true;
        ++enc->barriers_emitted;
    }

    const bool buf_to_tex = (desc->dir == GM_PM4_BLIT_DIR_BUF_TO_TEX);
    if (plan.coalesced_1d) {
        const uint64_t src_base = buf_to_tex ? plan.buf_start_va : plan.tex_start_va;
        const uint64_t dst_base = buf_to_tex ? plan.tex_start_va : plan.buf_start_va;
        for (uint64_t off = 0ull; off < plan.total_bytes; ) {
            const uint64_t rem = plan.total_bytes - off;
            const uint32_t chunk = (rem > (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES)
                ? GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES : (uint32_t)rem;
            const bool last = (off + (uint64_t)chunk >= plan.total_bytes);
            emit_dma_packet_unchecked(enc,
                                      src_base + off,
                                      dst_base + off,
                                      chunk,
                                      false, false, false,
                                      off == 0ull,
                                      last);
            off += (uint64_t)chunk;
        }
    } else {
        for (uint32_t row = 0u; row < plan.row_count; ++row) {
            const uint64_t bva = plan.buf_start_va + (uint64_t)row * plan.buf_row_stride;
            const uint64_t tva = plan.tex_start_va + (uint64_t)row * plan.tex_row_stride;
            const uint64_t src_row = buf_to_tex ? bva : tva;
            const uint64_t dst_row = buf_to_tex ? tva : bva;
            for (uint64_t off = 0ull; off < plan.row_bytes; ) {
                const uint64_t rem = plan.row_bytes - off;
                const uint32_t chunk = (rem > (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES)
                    ? GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES : (uint32_t)rem;
                const bool last_row = (row + 1u == plan.row_count);
                const bool last_chunk = (off + (uint64_t)chunk >= plan.row_bytes);
                emit_dma_packet_unchecked(enc,
                                          src_row + off,
                                          dst_row + off,
                                          chunk,
                                          false, false, false,
                                          row == 0u && off == 0ull,
                                          last_row && last_chunk);
                off += (uint64_t)chunk;
            }
        }
    }

    enc->pm4_dirty_gl2 = true;
    ++enc->ops_emitted;
    enc->bytes_copied += plan.total_bytes;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_blit_emit_gl2_barrier(gm_pm4_blit_encoder_t *enc) {
    if (!enc) return GM_PM4_ERR_INVALID_ARG;
    const bool is_gfx = (enc->queue == GM_PM4_BLIT_QUEUE_GFX);
    /* GFX emits PFP_SYNC_ME (2 dw) + ACQUIRE_MEM (8 dw); MEC has no PFP. */
    const uint32_t need_dw = is_gfx ? 10u : 8u;
    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    if (is_gfx) {
        ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_PFP_SYNC_ME, 0u));
        ib_put(enc, 0u);
    }
    emit_acquire_mem_full(enc);
    enc->pm4_dirty_gl2 = false;
    ++enc->barriers_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_blit_emit_release_mem(gm_pm4_blit_encoder_t *enc,
                                             uint64_t fence_gpu_va,
                                             uint64_t timeline_value,
                                             bool interrupt,
                                             bool inv_l2) {
    if (!enc || fence_gpu_va == 0ull || (fence_gpu_va & 7ull) != 0ull ||
        !va_is_canonical_48(fence_gpu_va)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    gm_pm4_status_t st = ib_reserve(enc, 8u);
    if (st != GM_PM4_OK) return st;

    const uint32_t dw1 = gm_pm4_release_mem_dw1(GM_GFX12_EVENT_CACHE_FLUSH_AND_INV_TS, inv_l2);
    const uint32_t dw2 = gm_pm4_release_mem_dw2(
        GM_RM_DATA_SEL_64BIT,
        interrupt ? GM_RM_INT_SEL_SEND_INT : GM_RM_INT_SEL_NONE);
    ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_RELEASE_MEM, 6u));
    ib_put(enc, dw1);
    ib_put(enc, dw2);
    ib_put(enc, (uint32_t)(fence_gpu_va & 0xFFFFFFF8ull));
    ib_put(enc, (uint32_t)(fence_gpu_va >> 32));
    ib_put(enc, (uint32_t)(timeline_value & 0xFFFFFFFFull));
    ib_put(enc, (uint32_t)(timeline_value >> 32));
    ib_put(enc, 0u);
    if (inv_l2) {
        enc->pm4_dirty_gl2 = false;
    }
    ++enc->fences_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_blit_encoder_finalize(gm_pm4_blit_encoder_t *enc) {
    if (!enc || enc->len_dw == 0u) return GM_PM4_ERR_INVALID_ARG;
    if (enc->overflowed) return GM_PM4_ERR_IB_OVERFLOW;
    const bool need_gl2 = enc->pm4_dirty_gl2;
    const uint32_t gl2_dw = need_gl2 ? ((enc->queue == GM_PM4_BLIT_QUEUE_GFX) ? 10u : 8u) : 0u;
    const uint32_t post_len = enc->len_dw + gl2_dw;
    const uint32_t pad = (8u - (post_len & 7u)) & 7u;
    if (gl2_dw + pad > 0u) {
        gm_pm4_status_t st = ib_reserve(enc, gl2_dw + pad);
        if (st != GM_PM4_OK) return st;
    }
    if (need_gl2) {
        gm_pm4_status_t st = gm_pm4_blit_emit_gl2_barrier(enc);
        if (st != GM_PM4_OK) return st;
    }
    for (uint32_t i = 0u; i < pad; ++i) {
        ib_put(enc, GM_PM4_PKT3_NOP1);
    }
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_blit_frame_submit(const gm_pm4_blit_encoder_t *enc,
                                         uint32_t ctx_id,
                                         uint64_t ib_gpu_va,
                                         bool has_fence,
                                         uint32_t fence_handle,
                                         uint32_t fence_offset,
                                         gm_pm4_blit_submit_frame_t *out_frame) {
    if (!enc || !out_frame || enc->overflowed || enc->len_dw == 0u ||
        enc->len_dw > GM_GFX12_MAX_IB_DWORDS || (enc->len_dw & 7u) != 0u) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (ctx_id == 0u || ib_gpu_va == 0ull || (ib_gpu_va & 3ull) != 0ull ||
        !va_is_canonical_48(ib_gpu_va)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (has_fence && (fence_handle == 0u || (fence_offset & 7u) != 0u)) {
        return GM_PM4_ERR_INVALID_ARG;
    }

    memset(out_frame, 0, sizeof(*out_frame));
    out_frame->hdr.abi          = RDNA4N_ABI_VERSION;
    out_frame->hdr.ctx_id       = ctx_id;
    out_frame->hdr.num_ibs      = 1u;
    out_frame->hdr.flags        = has_fence ? RDNA4N_CS_HAS_FENCE : 0u;
    out_frame->hdr.fence_handle = has_fence ? fence_handle : 0u;
    out_frame->hdr.fence_offset = has_fence ? fence_offset : 0u;
    out_frame->hdr.reserved     = 0ull;

    out_frame->ib._pad        = 0u;
    out_frame->ib.flags       = RDNA4N_IB_FLAG_EMIT_MEM_SYNC;
    out_frame->ib.va_start    = ib_gpu_va;
    out_frame->ib.ib_bytes    = enc->len_dw * 4u;
    out_frame->ib.ip_type     = (enc->queue == GM_PM4_BLIT_QUEUE_COMPUTE)
                                    ? RDNA4N_HW_IP_COMPUTE : RDNA4N_HW_IP_GFX;
    out_frame->ib.ip_instance = 0u;
    out_frame->ib.ring        = 0u;
    return GM_PM4_OK;
}

/* ---- Per-CB RADV <-> PM4 Blit transition helper ---- */
void gm_pm4_blit_cb_sync_init(gm_pm4_blit_cb_sync_t *sync) {
    if (!sync) return;
    memset(sync, 0, sizeof(*sync));
    sync->active_domain = GM_PM4_BLIT_CB_IDLE;
}

void gm_pm4_blit_cb_note_radv_work(gm_pm4_blit_cb_sync_t *sync) {
    if (!sync) return;
    if (sync->active_domain == GM_PM4_BLIT_CB_PM4_BLIT) {
        ++sync->pm4_to_radv_transitions;
        sync->needs_timeline_handoff = true;
    }
    sync->active_domain = GM_PM4_BLIT_CB_RADV;
    sync->radv_dirty_for_pm4 = true;
}

gm_pm4_status_t gm_pm4_blit_cb_enter_pm4(gm_pm4_blit_cb_sync_t *sync,
                                         gm_pm4_blit_encoder_t *enc) {
    if (!sync || !enc) return GM_PM4_ERR_INVALID_ARG;
    if (enc->overflowed) return GM_PM4_ERR_IB_OVERFLOW;
    if (sync->active_domain == GM_PM4_BLIT_CB_RADV || sync->radv_dirty_for_pm4) {
        if (!enc->preamble_emitted) {
            gm_pm4_status_t st = ib_reserve(enc, 8u);
            if (st != GM_PM4_OK) return st;
            emit_acquire_mem_full(enc);
            enc->preamble_emitted = true;
            ++enc->barriers_emitted;
            ++sync->gl2_flushes_emitted;
        }
        ++sync->radv_to_pm4_transitions;
        ++sync->timeline_handoffs;
        sync->needs_timeline_handoff = true;
        sync->radv_dirty_for_pm4 = false;
    }
    sync->active_domain = GM_PM4_BLIT_CB_PM4_BLIT;
    return GM_PM4_OK;
}

void gm_pm4_blit_cb_note_pm4_write(gm_pm4_blit_cb_sync_t *sync) {
    if (!sync) return;
    sync->active_domain = GM_PM4_BLIT_CB_PM4_BLIT;
    sync->pm4_dirty_gl2 = true;
}

gm_pm4_status_t gm_pm4_blit_cb_leave_pm4_for_radv(gm_pm4_blit_cb_sync_t *sync,
                                                  gm_pm4_blit_encoder_t *enc,
                                                  bool emit_release_mem,
                                                  uint64_t fence_gpu_va,
                                                  uint64_t timeline_value,
                                                  bool fence_interrupt) {
    if (!sync || !enc) return GM_PM4_ERR_INVALID_ARG;
    if (enc->overflowed) return GM_PM4_ERR_IB_OVERFLOW;
    if (emit_release_mem && (fence_gpu_va == 0ull || (fence_gpu_va & 7ull) != 0ull ||
                             !va_is_canonical_48(fence_gpu_va))) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    const bool need_gl2 = sync->pm4_dirty_gl2 || enc->pm4_dirty_gl2;
    const uint32_t gl2_dw = need_gl2 ? ((enc->queue == GM_PM4_BLIT_QUEUE_GFX) ? 10u : 8u) : 0u;
    const uint32_t rm_dw = emit_release_mem ? 8u : 0u;
    if (gl2_dw + rm_dw > 0u) {
        /* Reserve both barrier and RELEASE_MEM together so failure writes zero dwords. */
        gm_pm4_status_t st = ib_reserve(enc, gl2_dw + rm_dw);
        if (st != GM_PM4_OK) return st;
    }
    if (need_gl2) {
        gm_pm4_status_t st = gm_pm4_blit_emit_gl2_barrier(enc);
        if (st != GM_PM4_OK) return st;
        sync->pm4_dirty_gl2 = false;
        ++sync->gl2_flushes_emitted;
    }
    if (emit_release_mem) {
        gm_pm4_status_t st = gm_pm4_blit_emit_release_mem(enc, fence_gpu_va, timeline_value,
                                                          fence_interrupt, true);
        if (st != GM_PM4_OK) return st;
    }
    sync->needs_radv_post_barrier = true;
    sync->needs_timeline_handoff  = true;
    ++sync->pm4_to_radv_transitions;
    ++sync->timeline_handoffs;
    sync->active_domain = GM_PM4_BLIT_CB_RADV;
    return GM_PM4_OK;
}

bool gm_pm4_blit_cb_consume_radv_post_barrier(gm_pm4_blit_cb_sync_t *sync) {
    if (!sync || !sync->needs_radv_post_barrier) return false;
    sync->needs_radv_post_barrier = false;
    return true;
}
