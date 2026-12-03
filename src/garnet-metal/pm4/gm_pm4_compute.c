/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_compute.c - Pure Compute Native GFX12 PM4 Fast-Path IB Builder.
 */
#include "gm_pm4_compute.h"

#include <stdlib.h>
#include <string.h>

/* ---- Internal bounds-checked IB writer ---- */
static bool va_is_canonical_48(uint64_t va) {
    uint64_t hi = va >> 47;
    return hi == 0ull || hi == 0x1FFFFull;
}

static gm_pm4_status_t ib_reserve(gm_pm4_compute_encoder_t *enc, uint32_t need_dw) {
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

static inline void ib_put(gm_pm4_compute_encoder_t *enc, uint32_t dw) {
    enc->buf[enc->len_dw++] = dw;
}

static inline void emit_sh_seq(gm_pm4_compute_encoder_t *enc,
                               uint32_t byte_reg,
                               const uint32_t *vals,
                               uint32_t count) {
    ib_put(enc, gm_pm4_pkt3_compute(GM_PM4_OP_SET_SH_REG, count));
    ib_put(enc, gm_gfx12_sh_reg_off(byte_reg));
    for (uint32_t i = 0u; i < count; ++i) {
        ib_put(enc, vals[i]);
    }
}

/* ---- Eligibility gate ---- */
gm_pm4_status_t gm_pm4_compute_check_eligibility(const gm_pm4_compute_eligibility_t *desc,
                                                 gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!desc) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!gm_pm4_runtime_enabled(desc->env_override)) {
        if (out_reason) *out_reason = GM_PM4_FB_KILL_SWITCH;
        return GM_PM4_FALLBACK_RADV;
    }
    if (!gm_pm4_gc_is_gfx12(desc->gc_version)) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }
    if (!desc->dedicated_compute_queue) {
        if (out_reason) *out_reason = GM_PM4_FB_SHARED_QUEUE_FORBIDDEN;
        return GM_PM4_FALLBACK_RADV;
    }
    if (desc->uses_icb) {
        if (out_reason) *out_reason = GM_PM4_FB_INDIRECT_CMD_BUFFER;
        return GM_PM4_FALLBACK_RADV;
    }
    if (desc->uses_non_fastpath_sampler || desc->texture_count > GM_PM4_COMPUTE_MAX_FASTPATH_TEX) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_TEXTURE_SAMPLER;
        return GM_PM4_FALLBACK_RADV;
    }
    if (!desc->shader || !desc->shader->valid) {
        if (out_reason) *out_reason = GM_PM4_FB_UNCACHED_SHADER;
        return GM_PM4_FALLBACK_RADV;
    }
    if (desc->shader->meta.stage != GM_PM4_STAGE_COMPUTE ||
        desc->shader->meta.gc_version != desc->gc_version) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_FALLBACK_RADV;
    }
    if ((desc->shader->meta.rsrc2 & GM_GFX12_RSRC2_SCRATCH_EN) != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_SCRATCH_REQUIRED;
        return GM_PM4_FALLBACK_RADV;
    }
    if (desc->user_sgpr_count > GM_GFX12_COMPUTE_MAX_USER_SGPRS ||
        desc->shader->meta.user_sgpr_count > GM_GFX12_COMPUTE_MAX_USER_SGPRS) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_BINDING_COUNT;
        return GM_PM4_FALLBACK_RADV;
    }
    uint64_t total_lds = (uint64_t)desc->shader->meta.lds_blocks * 512ull +
                         (uint64_t)desc->threadgroup_mem_bytes;
    if (total_lds > GM_GFX12_MAX_LDS_BYTES) {
        if (out_reason) *out_reason = GM_PM4_FB_THREADGROUP_MEM_OVERFLOW;
        return GM_PM4_FALLBACK_RADV;
    }
    return GM_PM4_OK;
}

/* ---- Encoder lifecycle ---- */
static void reset_tracking(gm_pm4_compute_encoder_t *enc) {
    enc->len_dw = 0u;
    enc->overflowed = false;
    enc->pending_shader = NULL;
    enc->pending_threads[0] = 32u;
    enc->pending_threads[1] = 1u;
    enc->pending_threads[2] = 1u;
    enc->pending_start[0] = 0u;
    enc->pending_start[1] = 0u;
    enc->pending_start[2] = 0u;
    memset(enc->pending_user_data, 0, sizeof(enc->pending_user_data));
    enc->pending_user_mask = 0u;
    enc->pending_user_count = 0u;

    enc->hw_state_valid = false;
    enc->hw_limits_emitted = false;
    enc->hw_pgm_va = 0ull;
    enc->hw_rsrc1 = 0u;
    enc->hw_rsrc2 = 0u;
    enc->hw_rsrc3 = 0u;
    memset(enc->hw_threads, 0, sizeof(enc->hw_threads));
    memset(enc->hw_start, 0, sizeof(enc->hw_start));
    memset(enc->hw_user_data, 0, sizeof(enc->hw_user_data));
    enc->hw_user_valid_mask = 0u;

    enc->dispatches_emitted = 0u;
    enc->barriers_emitted = 0u;
    enc->fences_emitted = 0u;
    enc->pgm_elisions = 0u;
    enc->rsrc_elisions = 0u;
    enc->threads_elisions = 0u;
    enc->user_data_elisions = 0u;
}

gm_pm4_status_t gm_pm4_compute_encoder_init_fixed(gm_pm4_compute_encoder_t *enc,
                                                  uint32_t gc_version,
                                                  uint32_t *ib_buf,
                                                  uint32_t cap_dw) {
    if (!enc || !ib_buf || cap_dw == 0u || cap_dw > GM_GFX12_MAX_IB_DWORDS) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!gm_pm4_gc_is_gfx12(gc_version)) {
        return GM_PM4_FALLBACK_RADV;
    }
    memset(enc, 0, sizeof(*enc));
    enc->buf = ib_buf;
    enc->cap_dw = cap_dw;
    enc->max_dw = cap_dw;
    enc->growable = false;
    enc->gc_version = gc_version;
    reset_tracking(enc);
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_encoder_init_growable(gm_pm4_compute_encoder_t *enc,
                                                     uint32_t gc_version,
                                                     uint32_t initial_cap_dw,
                                                     uint32_t max_dw) {
    if (!enc || max_dw == 0u || max_dw > GM_GFX12_MAX_IB_DWORDS) {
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
    enc->buf = buf;
    enc->cap_dw = init_dw;
    enc->max_dw = max_dw;
    enc->growable = true;
    enc->gc_version = gc_version;
    reset_tracking(enc);
    return GM_PM4_OK;
}

void gm_pm4_compute_encoder_reset(gm_pm4_compute_encoder_t *enc) {
    if (!enc) return;
    reset_tracking(enc);
}

void gm_pm4_compute_encoder_destroy(gm_pm4_compute_encoder_t *enc) {
    if (!enc) return;
    if (enc->growable) {
        free(enc->buf);
    }
    memset(enc, 0, sizeof(*enc));
}

/* ---- State setters ---- */
gm_pm4_status_t gm_pm4_compute_set_shader(gm_pm4_compute_encoder_t *enc,
                                          const gm_pm4_shader_entry_t *shader) {
    if (!enc || !shader || !shader->valid) return GM_PM4_ERR_INVALID_ARG;
    if (shader->meta.stage != GM_PM4_STAGE_COMPUTE ||
        shader->meta.gc_version != enc->gc_version ||
        (shader->entry_gpu_va & (GM_GFX12_CODE_ALIGN_BYTES - 1u)) != 0ull) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    enc->pending_shader = shader;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_set_threads(gm_pm4_compute_encoder_t *enc,
                                           uint32_t threads_x,
                                           uint32_t threads_y,
                                           uint32_t threads_z) {
    if (!enc || threads_x == 0u || threads_y == 0u || threads_z == 0u) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (threads_x > 1024u || threads_y > 1024u || threads_z > 1024u) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    uint64_t total = (uint64_t)threads_x * (uint64_t)threads_y * (uint64_t)threads_z;
    if (total > 1024ull) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    enc->pending_threads[0] = threads_x;
    enc->pending_threads[1] = threads_y;
    enc->pending_threads[2] = threads_z;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_set_start(gm_pm4_compute_encoder_t *enc,
                                         uint32_t start_x,
                                         uint32_t start_y,
                                         uint32_t start_z) {
    if (!enc) return GM_PM4_ERR_INVALID_ARG;
    enc->pending_start[0] = start_x;
    enc->pending_start[1] = start_y;
    enc->pending_start[2] = start_z;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_set_bda_arg(gm_pm4_compute_encoder_t *enc,
                                           uint32_t sgpr_index,
                                           uint64_t gpu_va) {
    if (!enc || sgpr_index + 2u > GM_GFX12_COMPUTE_MAX_USER_SGPRS) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    uint32_t pair[2] = {
        (uint32_t)(gpu_va & 0xFFFFFFFFull),
        (uint32_t)(gpu_va >> 32)
    };
    return gm_pm4_compute_set_user_data(enc, sgpr_index, pair, 2u);
}

gm_pm4_status_t gm_pm4_compute_set_user_data(gm_pm4_compute_encoder_t *enc,
                                             uint32_t first_sgpr,
                                             const uint32_t *values,
                                             uint32_t count) {
    if (!enc || !values || count == 0u ||
        first_sgpr >= GM_GFX12_COMPUTE_MAX_USER_SGPRS ||
        count > GM_GFX12_COMPUTE_MAX_USER_SGPRS - first_sgpr) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        uint32_t idx = first_sgpr + i;
        enc->pending_user_data[idx] = values[i];
        enc->pending_user_mask |= (1u << idx);
    }
    if (first_sgpr + count > enc->pending_user_count) {
        enc->pending_user_count = first_sgpr + count;
    }
    return GM_PM4_OK;
}

/* ---- Dirty-state flush + dispatch emission ---- */
static uint32_t compute_user_data_dwords(uint32_t dirty_mask) {
    uint32_t dwords = 0u;
    uint32_t i = 0u;
    while (i < GM_GFX12_COMPUTE_MAX_USER_SGPRS) {
        if ((dirty_mask & (1u << i)) == 0u) {
            ++i;
            continue;
        }
        uint32_t run = 0u;
        while (i + run < GM_GFX12_COMPUTE_MAX_USER_SGPRS &&
               (dirty_mask & (1u << (i + run))) != 0u) {
            ++run;
        }
        dwords += 2u + run;
        i += run;
    }
    return dwords;
}

static gm_pm4_status_t flush_compute_state_and_reserve(gm_pm4_compute_encoder_t *enc,
                                                       uint32_t dispatch_dw) {
    if (!enc || !enc->pending_shader || !enc->pending_shader->valid) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    const gm_pm4_shader_entry_t *sh = enc->pending_shader;
    const bool need_pgm = !enc->hw_state_valid || (enc->hw_pgm_va != sh->entry_gpu_va);
    const bool need_rsrc12 = !enc->hw_state_valid ||
                             (enc->hw_rsrc1 != sh->meta.rsrc1) ||
                             (enc->hw_rsrc2 != sh->meta.rsrc2);
    const bool need_rsrc3 = !enc->hw_state_valid || (enc->hw_rsrc3 != sh->meta.rsrc3);
    const bool need_start = !enc->hw_state_valid ||
                            (enc->hw_start[0] != enc->pending_start[0]) ||
                            (enc->hw_start[1] != enc->pending_start[1]) ||
                            (enc->hw_start[2] != enc->pending_start[2]);
    const bool need_threads = !enc->hw_state_valid ||
                              (enc->hw_threads[0] != enc->pending_threads[0]) ||
                              (enc->hw_threads[1] != enc->pending_threads[1]) ||
                              (enc->hw_threads[2] != enc->pending_threads[2]);
    const bool need_limits = !enc->hw_limits_emitted;

    uint32_t dirty_user_mask = 0u;
    uint32_t elided_user_count = 0u;
    for (uint32_t i = 0u; i < GM_GFX12_COMPUTE_MAX_USER_SGPRS; ++i) {
        uint32_t bit = 1u << i;
        if ((enc->pending_user_mask & bit) == 0u) continue;
        if ((enc->hw_user_valid_mask & bit) != 0u &&
            enc->hw_user_data[i] == enc->pending_user_data[i]) {
            ++elided_user_count;
            continue;
        }
        dirty_user_mask |= bit;
    }

    uint32_t need_dw = dispatch_dw;
    if (need_pgm)     need_dw += 4u; /* header + off + LO + HI */
    if (need_rsrc12)  need_dw += 4u; /* header + off + RSRC1 + RSRC2 */
    if (need_rsrc3)   need_dw += 3u; /* header + off + RSRC3 */
    if (need_start)   need_dw += 5u; /* header + off + X + Y + Z */
    if (need_threads) need_dw += 5u; /* header + off + X + Y + Z */
    if (need_limits)  need_dw += 5u + 4u; /* RESOURCE_LIMITS+SE0+SE1 (5) + SE2+SE3 (4) */
    need_dw += compute_user_data_dwords(dirty_user_mask);

    /* Atomic reserve: if this fails, zero dwords are written and hw_state stays unchanged. */
    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    if (need_pgm) {
        uint32_t pgm[2] = {
            (uint32_t)(sh->entry_gpu_va >> 8),
            (uint32_t)(sh->entry_gpu_va >> 40)
        };
        emit_sh_seq(enc, GM_R_00B830_COMPUTE_PGM_LO, pgm, 2u);
        enc->hw_pgm_va = sh->entry_gpu_va;
    } else {
        ++enc->pgm_elisions;
    }

    if (need_rsrc12) {
        uint32_t r12[2] = { sh->meta.rsrc1, sh->meta.rsrc2 };
        emit_sh_seq(enc, GM_R_00B848_COMPUTE_PGM_RSRC1, r12, 2u);
        enc->hw_rsrc1 = sh->meta.rsrc1;
        enc->hw_rsrc2 = sh->meta.rsrc2;
    } else {
        ++enc->rsrc_elisions;
    }

    if (need_rsrc3) {
        uint32_t r3 = sh->meta.rsrc3;
        emit_sh_seq(enc, GM_R_00B8A0_COMPUTE_PGM_RSRC3, &r3, 1u);
        enc->hw_rsrc3 = sh->meta.rsrc3;
    }

    if (need_start) {
        emit_sh_seq(enc, GM_R_00B810_COMPUTE_START_X, enc->pending_start, 3u);
        memcpy(enc->hw_start, enc->pending_start, sizeof(enc->hw_start));
    }

    if (need_threads) {
        emit_sh_seq(enc, GM_R_00B81C_COMPUTE_NUM_THREAD_X, enc->pending_threads, 3u);
        memcpy(enc->hw_threads, enc->pending_threads, sizeof(enc->hw_threads));
    } else {
        ++enc->threads_elisions;
    }

    if (need_limits) {
        /* Matches verified RX 9060 XT compute_test.cpp sequence for Navi 44 & Navi 48. */
        uint32_t lim_se01[3] = { (1u << 24), 0xFFFFFFFFu, 0xFFFFFFFFu };
        uint32_t se23[2]     = { 0xFFFFFFFFu, 0xFFFFFFFFu };
        emit_sh_seq(enc, GM_R_00B854_COMPUTE_RESOURCE_LIMITS, lim_se01, 3u);
        emit_sh_seq(enc, GM_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2, se23, 2u);
        enc->hw_limits_emitted = true;
    }

    /* Emit coalesced contiguous runs of dirty COMPUTE_USER_DATA_k registers. */
    uint32_t i = 0u;
    while (i < GM_GFX12_COMPUTE_MAX_USER_SGPRS) {
        if ((dirty_user_mask & (1u << i)) == 0u) {
            ++i;
            continue;
        }
        uint32_t run = 0u;
        while (i + run < GM_GFX12_COMPUTE_MAX_USER_SGPRS &&
               (dirty_user_mask & (1u << (i + run))) != 0u) {
            ++run;
        }
        emit_sh_seq(enc, GM_R_00B900_COMPUTE_USER_DATA_0 + i * 4u,
                    &enc->pending_user_data[i], run);
        for (uint32_t j = 0u; j < run; ++j) {
            enc->hw_user_data[i + j] = enc->pending_user_data[i + j];
            enc->hw_user_valid_mask |= (1u << (i + j));
        }
        i += run;
    }
    enc->user_data_elisions += elided_user_count;
    enc->hw_state_valid = true;
    return GM_PM4_OK;
}

static uint32_t make_dispatch_initiator(const gm_pm4_shader_entry_t *sh, bool partial_tg) {
    uint32_t init = sh->meta.wave32 ? GM_GFX12_DISP_INITIATOR_W32 : GM_GFX12_DISP_INITIATOR_W64;
    if (partial_tg) init |= GM_GFX12_DISP_PARTIAL_TG_EN;
    return init;
}

gm_pm4_status_t gm_pm4_compute_dispatch_direct(gm_pm4_compute_encoder_t *enc,
                                               uint32_t groups_x,
                                               uint32_t groups_y,
                                               uint32_t groups_z,
                                               bool partial_tg) {
    if (!enc || groups_x == 0u || groups_y == 0u || groups_z == 0u) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    gm_pm4_status_t st = flush_compute_state_and_reserve(enc, 5u);
    if (st != GM_PM4_OK) return st;

    uint32_t initiator = make_dispatch_initiator(enc->pending_shader, partial_tg);
    ib_put(enc, gm_pm4_pkt3_compute(GM_PM4_OP_DISPATCH_DIRECT, 3u));
    ib_put(enc, groups_x);
    ib_put(enc, groups_y);
    ib_put(enc, groups_z);
    ib_put(enc, initiator);
    ++enc->dispatches_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_dispatch_indirect(gm_pm4_compute_encoder_t *enc,
                                                 uint64_t indirect_gpu_va,
                                                 bool partial_tg) {
    if (!enc || indirect_gpu_va == 0ull || (indirect_gpu_va & 3ull) != 0ull ||
        !va_is_canonical_48(indirect_gpu_va)) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    gm_pm4_status_t st = flush_compute_state_and_reserve(enc, 4u);
    if (st != GM_PM4_OK) return st;

    uint32_t initiator = make_dispatch_initiator(enc->pending_shader, partial_tg);
    ib_put(enc, gm_pm4_pkt3_compute(GM_PM4_OP_DISPATCH_INDIRECT, 2u));
    ib_put(enc, (uint32_t)(indirect_gpu_va & 0xFFFFFFFFull));
    ib_put(enc, (uint32_t)(indirect_gpu_va >> 32));
    ib_put(enc, initiator);
    ++enc->dispatches_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_emit_barrier(gm_pm4_compute_encoder_t *enc,
                                            gm_pm4_barrier_scope_t scope) {
    if (!enc) return GM_PM4_ERR_INVALID_ARG;
    uint32_t gcr_cntl = 0u;
    switch (scope) {
        case GM_PM4_BARRIER_EXECUTION:
            gcr_cntl = 0u;
            break;
        case GM_PM4_BARRIER_BUFFER:
            gcr_cntl = GM_GCR_CNTL_COMPUTE_BUFFER;
            break;
        case GM_PM4_BARRIER_TEXTURE:
            gcr_cntl = GM_GCR_CNTL_COMPUTE_TEXTURE;
            break;
        case GM_PM4_BARRIER_DEVICE:
            gcr_cntl = GM_GCR_CNTL_DEVICE_FULL;
            break;
        default:
            return GM_PM4_ERR_INVALID_ARG;
    }

    uint32_t need_dw = (gcr_cntl != 0u) ? 10u : 2u;
    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    /* EVENT_WRITE(CS_PARTIAL_FLUSH = 0x407) */
    ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u));
    ib_put(enc, GM_GFX12_EVENT_WORD_CS_PARTIAL_FLUSH);

    if (gcr_cntl != 0u) {
        /* 8-dword GFX12 ACQUIRE_MEM (matches compute_test.cpp & native_buffer_pure.h) */
        ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_ACQUIRE_MEM, 6u));
        ib_put(enc, 0u);          /* CP_COHER_CNTL (unused on GFX12 GCR path) */
        ib_put(enc, 0xFFFFFFFFu); /* GCR_SIZE */
        ib_put(enc, 0x00FFFFFFu); /* GCR_SIZE_HI */
        ib_put(enc, 0u);          /* GCR_BASE_LO */
        ib_put(enc, 0u);          /* GCR_BASE_HI */
        ib_put(enc, 10u);         /* POLL_INTERVAL */
        ib_put(enc, gcr_cntl);    /* GCR_CNTL */
    }
    ++enc->barriers_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_emit_release_mem(gm_pm4_compute_encoder_t *enc,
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

    uint32_t dw1 = gm_pm4_release_mem_dw1(GM_GFX12_EVENT_CACHE_FLUSH_AND_INV_TS, inv_l2);
    uint32_t dw2 = gm_pm4_release_mem_dw2(GM_RM_DATA_SEL_64BIT,
                                          interrupt ? GM_RM_INT_SEL_SEND_INT : GM_RM_INT_SEL_NONE);
    ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_RELEASE_MEM, 6u));
    ib_put(enc, dw1);
    ib_put(enc, dw2);
    ib_put(enc, (uint32_t)(fence_gpu_va & 0xFFFFFFF8ull));
    ib_put(enc, (uint32_t)(fence_gpu_va >> 32));
    ib_put(enc, (uint32_t)(timeline_value & 0xFFFFFFFFull));
    ib_put(enc, (uint32_t)(timeline_value >> 32));
    ib_put(enc, 0u);
    ++enc->fences_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_emit_state_reset(gm_pm4_compute_encoder_t *enc) {
    if (!enc) return GM_PM4_ERR_INVALID_ARG;
    /*
     * Dedicated compute-queue isolation epilogue:
     *   1. CS_PARTIAL_FLUSH + full GCR_CNTL (0x1C3F1) L2/GL1/GL0/I$ sync
     *   2. Reset COMPUTE_START_X/Y/Z=0 and RESOURCE_LIMITS/SE0..3 defaults
     *   3. Invalidate software dirty tracker so subsequent work starts clean
     */
    const uint32_t need_dw = 10u + 5u + 5u + 4u;
    gm_pm4_status_t st = ib_reserve(enc, need_dw);
    if (st != GM_PM4_OK) return st;

    ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_EVENT_WRITE, 0u));
    ib_put(enc, GM_GFX12_EVENT_WORD_CS_PARTIAL_FLUSH);
    ib_put(enc, gm_pm4_pkt3(GM_PM4_OP_ACQUIRE_MEM, 6u));
    ib_put(enc, 0u);
    ib_put(enc, 0xFFFFFFFFu);
    ib_put(enc, 0x00FFFFFFu);
    ib_put(enc, 0u);
    ib_put(enc, 0u);
    ib_put(enc, 10u);
    ib_put(enc, GM_GCR_CNTL_DEVICE_FULL);

    uint32_t zero3[3] = { 0u, 0u, 0u };
    uint32_t lim_def[3] = { 0u, 0xFFFFFFFFu, 0xFFFFFFFFu };
    uint32_t se23_def[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    emit_sh_seq(enc, GM_R_00B810_COMPUTE_START_X, zero3, 3u);
    emit_sh_seq(enc, GM_R_00B854_COMPUTE_RESOURCE_LIMITS, lim_def, 3u);
    emit_sh_seq(enc, GM_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2, se23_def, 2u);

    enc->hw_state_valid = false;
    enc->hw_limits_emitted = false;
    enc->hw_user_valid_mask = 0u;
    ++enc->barriers_emitted;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_encoder_finalize(gm_pm4_compute_encoder_t *enc) {
    if (!enc || enc->len_dw == 0u) return GM_PM4_ERR_INVALID_ARG;
    if (enc->dispatches_emitted > 0u && enc->hw_state_valid) {
        gm_pm4_status_t rst = gm_pm4_compute_emit_state_reset(enc);
        if (rst != GM_PM4_OK) return rst;
    }
    uint32_t pad = (8u - (enc->len_dw & 7u)) & 7u;
    if (pad > 0u) {
        gm_pm4_status_t st = ib_reserve(enc, pad);
        if (st != GM_PM4_OK) return st;
        for (uint32_t i = 0u; i < pad; ++i) {
            ib_put(enc, GM_PM4_PKT3_NOP1);
        }
    }
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_compute_frame_submit(const gm_pm4_compute_encoder_t *enc,
                                            uint32_t ctx_id,
                                            uint64_t ib_gpu_va,
                                            bool has_fence,
                                            uint32_t fence_handle,
                                            uint32_t fence_offset,
                                            gm_pm4_compute_submit_frame_t *out_frame) {
    if (!enc || !out_frame || enc->overflowed || enc->len_dw == 0u ||
        enc->len_dw > GM_GFX12_MAX_IB_DWORDS) {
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
    /* Dedicated compute-only queue + explicit cache/TLB sync boundary flag. */
    out_frame->ib.flags       = RDNA4N_IB_FLAG_EMIT_MEM_SYNC;
    out_frame->ib.va_start    = ib_gpu_va;
    out_frame->ib.ib_bytes    = enc->len_dw * 4u;
    out_frame->ib.ip_type     = RDNA4N_HW_IP_COMPUTE;
    out_frame->ib.ip_instance = 0u;
    out_frame->ib.ring        = 0u;
    return GM_PM4_OK;
}
