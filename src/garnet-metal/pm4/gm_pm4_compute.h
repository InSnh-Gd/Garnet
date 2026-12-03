/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_compute.h - Pure Compute Native GFX12 PM4 Fast-Path IB Builder
 * for MLX / MPS / pure compute MTLComputeCommandEncoder workloads.
 *
 * Emits direct GFX1200/GFX1201 KCQ/UMQ PM4 packets bypassing VkCommandBuffer
 * and VkDescriptorSet, with strict dirty-state elision, bounds-checked IB
 * growth, per-encoder RADV fallback classification, and RDNA4N_SEL_SUBMIT
 * (RDNA4N_HW_IP_COMPUTE) wire framing.
 */
#ifndef GARNET_METAL_PM4_GM_PM4_COMPUTE_H
#define GARNET_METAL_PM4_GM_PM4_COMPUTE_H

#include "gm_pm4_shader_cache.h"
#include "../core/gm_radv_darwin_abi.h"
#include "GarnetNativeABI.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_PM4_COMPUTE_MAX_FASTPATH_TEX 4u

typedef enum {
    GM_PM4_BARRIER_EXECUTION = 0, /* CS_PARTIAL_FLUSH only */
    GM_PM4_BARRIER_BUFFER    = 1, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM (L2 WB/INV + GL1/GLV/GLK INV) */
    GM_PM4_BARRIER_TEXTURE   = 2, /* Buffer barrier + GLM metadata WB/INV */
    GM_PM4_BARRIER_DEVICE    = 3  /* CS_PARTIAL_FLUSH + ACQUIRE_MEM full 0x1C3F1 rinse */
} gm_pm4_barrier_scope_t;

/* Per-encoder eligibility descriptor evaluated before admitting native compute PM4. */
typedef struct {
    uint32_t                     gc_version;
    const gm_pm4_shader_entry_t *shader;
    uint32_t                     user_sgpr_count;
    uint32_t                     threadgroup_mem_bytes;
    uint32_t                     texture_count;
    bool                         dedicated_compute_queue; /* Must be true: never share RADV KGQ */
    bool                         uses_icb;
    bool                         uses_non_fastpath_sampler;
    const char                  *env_override; /* NULL => getenv("GARNET_NATIVE_PM4") */
} gm_pm4_compute_eligibility_t;

/* Per-dispatch ACO user-SGPR binding inputs matching radv_darwin_compute_user_sgpr_locs_v1. */
typedef struct {
    uint64_t       set_vas[RADV_DARWIN_COMPUTE_MAX_SETS];
    uint32_t       set_valid_mask;
    uint64_t       indirect_desc_va;
    const uint8_t *push_data;
    uint32_t       push_data_size;
    uint64_t       push_const_va;
    uint32_t       grid_size[3];
    uint64_t       grid_size_va;
    bool           is_indirect_dispatch;
    bool           is_compute_queue; /* true => KCQ (cs_state=1), false => KGQ (cs_state=0) */
} gm_pm4_aco_bindings_t;

/* Wire submit frame matching Garnet.kext RDNA4N_SEL_SUBMIT layout. */
typedef struct {
    struct rdna4n_cs_in hdr;
    struct rdna4n_cs_ib ib;
} gm_pm4_compute_submit_frame_t;

typedef struct {
    uint32_t *buf;
    uint32_t  len_dw;
    uint32_t  cap_dw;
    uint32_t  max_dw;
    bool      growable;
    bool      overflowed;
    uint32_t  gc_version;

    /* Pending desired compute state (either legacy shader-cache entry or Mesa ACO export) */
    const gm_pm4_shader_entry_t *pending_shader;
    radv_darwin_compute_pm4_v1   pending_aco;
    bool                         has_pending_aco;
    uint32_t  pending_threads[3];
    uint32_t  pending_start[3];
    uint32_t  pending_user_data[GM_GFX12_COMPUTE_MAX_USER_SGPRS];
    uint32_t  pending_user_mask;
    uint32_t  pending_user_count;

    /* Last emitted hardware state for dirty-state elision */
    bool      hw_state_valid;
    bool      hw_limits_emitted;
    uint64_t  hw_pgm_va;
    uint32_t  hw_rsrc1;
    uint32_t  hw_rsrc2;
    uint32_t  hw_rsrc3;
    uint32_t  hw_resource_limits;
    uint32_t  hw_threads[3];
    uint32_t  hw_start[3];
    uint32_t  hw_user_data[GM_GFX12_COMPUTE_MAX_USER_SGPRS];
    uint32_t  hw_user_valid_mask;

    /* Telemetry counters */
    uint32_t  dispatches_emitted;
    uint32_t  barriers_emitted;
    uint32_t  fences_emitted;
    uint32_t  pgm_elisions;
    uint32_t  rsrc_elisions;
    uint32_t  threads_elisions;
    uint32_t  user_data_elisions;
} gm_pm4_compute_encoder_t;

/* Evaluates whether an encoder/dispatch is eligible for native GFX12 compute PM4. */
gm_pm4_status_t gm_pm4_compute_check_eligibility(const gm_pm4_compute_eligibility_t *desc,
                                                 gm_pm4_fallback_reason_t *out_reason);

/* Fail-closed validation of an exported Mesa 27 ACO radv_darwin_compute_pm4_v1 descriptor. */
gm_pm4_status_t gm_pm4_compute_validate_aco(const radv_darwin_compute_pm4_v1 *pm4,
                                            uint32_t expected_gc_version,
                                            gm_pm4_fallback_reason_t *out_reason);

/* Evaluates ACO compute PM4 eligibility (runtime env, dedicated KCQ, LDS budget, SGPR ABI). */
gm_pm4_status_t gm_pm4_compute_check_aco_eligibility(const radv_darwin_compute_pm4_v1 *pm4,
                                                     uint32_t expected_gc_version,
                                                     uint32_t threadgroup_mem_bytes,
                                                     bool dedicated_compute_queue,
                                                     const char *env_override,
                                                     gm_pm4_fallback_reason_t *out_reason);

/* Bind an exported Mesa 27 ACO compute shader directly onto the PM4 encoder. */
gm_pm4_status_t gm_pm4_compute_set_aco_shader(gm_pm4_compute_encoder_t *enc,
                                              const radv_darwin_compute_pm4_v1 *pm4);

/* Populate COMPUTE_USER_DATA_0..15 strictly from pm4->user_sgpr_locs with address32_hi guards. */
gm_pm4_status_t gm_pm4_compute_encode_aco_user_sgprs(gm_pm4_compute_encoder_t *enc,
                                                     const radv_darwin_compute_pm4_v1 *pm4,
                                                     const gm_pm4_aco_bindings_t *binds,
                                                     gm_pm4_fallback_reason_t *out_reason);

/* Initialize encoder against a fixed caller-owned IB buffer (no heap allocation). */
gm_pm4_status_t gm_pm4_compute_encoder_init_fixed(gm_pm4_compute_encoder_t *enc,
                                                  uint32_t gc_version,
                                                  uint32_t *ib_buf,
                                                  uint32_t cap_dw);

/* Initialize encoder with a growable heap-backed IB up to max_dw (<= 0xFFFFF). */
gm_pm4_status_t gm_pm4_compute_encoder_init_growable(gm_pm4_compute_encoder_t *enc,
                                                     uint32_t gc_version,
                                                     uint32_t initial_cap_dw,
                                                     uint32_t max_dw);

/* Reset encoder state (reuses buffer without freeing); destroy frees heap IB if growable. */
void gm_pm4_compute_encoder_reset(gm_pm4_compute_encoder_t *enc);
void gm_pm4_compute_encoder_destroy(gm_pm4_compute_encoder_t *enc);

/* State binding APIs (dirty-tracked; no PM4 emitted until dispatch). */
gm_pm4_status_t gm_pm4_compute_set_shader(gm_pm4_compute_encoder_t *enc,
                                          const gm_pm4_shader_entry_t *shader);
gm_pm4_status_t gm_pm4_compute_set_threads(gm_pm4_compute_encoder_t *enc,
                                           uint32_t threads_x,
                                           uint32_t threads_y,
                                           uint32_t threads_z);
gm_pm4_status_t gm_pm4_compute_set_start(gm_pm4_compute_encoder_t *enc,
                                         uint32_t start_x,
                                         uint32_t start_y,
                                         uint32_t start_z);
gm_pm4_status_t gm_pm4_compute_set_bda_arg(gm_pm4_compute_encoder_t *enc,
                                           uint32_t sgpr_index,
                                           uint64_t gpu_va);
gm_pm4_status_t gm_pm4_compute_set_user_data(gm_pm4_compute_encoder_t *enc,
                                             uint32_t first_sgpr,
                                             const uint32_t *values,
                                             uint32_t count);

/* Dispatch / barrier / timeline fence emission. */
gm_pm4_status_t gm_pm4_compute_dispatch_direct(gm_pm4_compute_encoder_t *enc,
                                               uint32_t groups_x,
                                               uint32_t groups_y,
                                               uint32_t groups_z,
                                               bool partial_tg);

gm_pm4_status_t gm_pm4_compute_dispatch_indirect(gm_pm4_compute_encoder_t *enc,
                                                 uint64_t indirect_gpu_va,
                                                 bool partial_tg);

gm_pm4_status_t gm_pm4_compute_emit_barrier(gm_pm4_compute_encoder_t *enc,
                                            gm_pm4_barrier_scope_t scope);

gm_pm4_status_t gm_pm4_compute_emit_release_mem(gm_pm4_compute_encoder_t *enc,
                                                uint64_t fence_gpu_va,
                                                uint64_t timeline_value,
                                                bool interrupt,
                                                bool inv_l2);

/* Emits explicit GFX12 compute SH state reset + full device L2/L1/L0 cache sync. */
gm_pm4_status_t gm_pm4_compute_emit_state_reset(gm_pm4_compute_encoder_t *enc);

/* Emits trailing compute state reset + cache sync and pads IB to 8-dword alignment. */
gm_pm4_status_t gm_pm4_compute_encoder_finalize(gm_pm4_compute_encoder_t *enc);

/* Frames a validated RDNA4N_SEL_SUBMIT (RDNA4N_HW_IP_COMPUTE) wire payload. */
gm_pm4_status_t gm_pm4_compute_frame_submit(const gm_pm4_compute_encoder_t *enc,
                                            uint32_t ctx_id,
                                            uint64_t ib_gpu_va,
                                            bool has_fence,
                                            uint32_t fence_handle,
                                            uint32_t fence_offset,
                                            gm_pm4_compute_submit_frame_t *out_frame);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_PM4_GM_PM4_COMPUTE_H */
