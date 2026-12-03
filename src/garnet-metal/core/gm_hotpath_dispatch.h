/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_hotpath_dispatch.h - Unified pure-C11 runtime router coordinating modern
 * RADV graphics (dynamic rendering, shader objects + EDS3, descriptor buffers,
 * memoryless attachments), native GFX12 compute PM4 (dedicated compute queue),
 * and native GFX12 WS2D PM4 (Compute-2D and KGQ paths) with serial retirement
 * and KGQ-to-RADV full state re-emission handoffs.
 */
#ifndef GARNET_METAL_CORE_GM_HOTPATH_DISPATCH_H
#define GARNET_METAL_CORE_GM_HOTPATH_DISPATCH_H

#include "gm_dynamic_render.h"
#include "gm_shader_object.h"
#include "gm_desc_buffer.h"
#include "../pm4/gm_pm4_ws2d.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GM_ROUTE_LEGACY_RADV       = 0,
    GM_ROUTE_MODERN_RADV       = 1,
    GM_ROUTE_PM4_COMPUTE       = 2,
    GM_ROUTE_PM4_WS2D_COMPUTE  = 3,
    GM_ROUTE_PM4_WS2D_KGQ      = 4,
} gm_hotpath_route_t;

/* Injectable native PM4 IB submission & fence-wait transport (IOKit 'GRNT' or mock). */
typedef struct {
    void *ctx;
    int (*submit_ib_fn)(void *ctx,
                        uint32_t hw_ip_type,
                        uint32_t ctx_id,
                        const uint32_t *ib_dw,
                        uint32_t len_dw,
                        uint64_t *out_seq);
    int (*wait_seq_fn)(void *ctx,
                       uint32_t hw_ip_type,
                       uint64_t seq,
                       uint64_t timeout_ns);
} gm_hotpath_submit_ops_t;

typedef struct {
    gm_vk_device_t         *vkd;
    gm_so_mgr_t            *so_mgr;
    gm_desc_buf_mgr_t      *db_mgr;
    gm_pm4_shader_cache_t  *pm4_cache;
    gm_hotpath_submit_ops_t submit_ops;

    uint32_t                gc_version;
    bool                    pm4_compute_enabled;
    bool                    pm4_ws_enabled;
    gm_pm4_ws2d_mode_t      ws_pm4_mode;
    bool                    dedicated_compute_queue_ok;

    /* Set whenever a KGQ native PM4 IB executes; cleared when the next RADV
     * pass re-emits full dynamic state, pipeline, and descriptor bindings. */
    _Atomic bool            needs_radv_full_state_reemit;

    /* Telemetry counters. */
    _Atomic uint64_t        modern_radv_passes;
    _Atomic uint64_t        legacy_radv_passes;
    _Atomic uint64_t        pm4_compute_passes;
    _Atomic uint64_t        pm4_compute_fallbacks;
    _Atomic uint64_t        pm4_ws2d_compute_passes;
    _Atomic uint64_t        pm4_ws2d_kgq_passes;
    _Atomic uint64_t        pm4_ws2d_fallbacks;
    _Atomic uint64_t        radv_state_reemits;
    _Atomic uint64_t        vk_bin_ingests;
    _Atomic uint64_t        vk_bin_fallbacks;
} gm_hotpath_router_t;

/* Parse GARNET_NATIVE_PM4_WS_MODE ("compute" | "kgq"); defaults to COMPUTE_2D. */
gm_pm4_ws2d_mode_t gm_hotpath_parse_ws_mode(const char *env_val);

/* Derive GFX12 GC version from PCI device ID (Navi44 vs Navi48). */
uint32_t gm_hotpath_derive_gc_version(uint32_t pci_device_id);

/* Initialize unified router from active device, managers, and env switches. */
void gm_hotpath_router_init(gm_hotpath_router_t *r,
                            gm_vk_device_t *vkd,
                            gm_so_mgr_t *so_mgr,
                            gm_desc_buf_mgr_t *db_mgr,
                            gm_pm4_shader_cache_t *pm4_cache,
                            uint32_t gc_version,
                            const gm_hotpath_submit_ops_t *submit_ops);

/* Command-buffer submission & completion retirement hooks (shader objects + desc rings). */
void     gm_hotpath_note_submit_serial(gm_hotpath_router_t *r, uint64_t submit_serial);
uint32_t gm_hotpath_reap_completed_serial(gm_hotpath_router_t *r, uint64_t completed_serial);

/* KGQ PM4 -> RADV full state re-emission barrier flag helpers. */
void gm_hotpath_mark_kgq_dirty(gm_hotpath_router_t *r);
bool gm_hotpath_consume_radv_reemit(gm_hotpath_router_t *r);

/* Ingest a compiled VkPipeline binary (VK_KHR_pipeline_binary / ACO ELF64) into
 * the PM4 VRAM code-heap cache. Fails closed (NULL) if unavailable or invalid. */
const gm_pm4_shader_entry_t *gm_hotpath_ingest_vk_pipeline_binary(
    gm_hotpath_router_t *r,
    VkPipeline pipeline,
    const uint8_t key[GM_PM4_SHA256_BYTES],
    gm_pm4_fallback_reason_t *out_reason);

/* Per-encoder / per-pass route selectors. */
gm_hotpath_route_t gm_hotpath_select_compute_route(
    gm_hotpath_router_t *r,
    const gm_pm4_compute_eligibility_t *elig,
    gm_pm4_fallback_reason_t *out_reason);

gm_hotpath_route_t gm_hotpath_select_render_route(
    gm_hotpath_router_t *r,
    bool is_ws,
    const gm_pm4_ws2d_pass_desc_t *ws_pass,
    gm_pm4_fallback_reason_t *out_reason);

/* Finalize and submit a native GFX12 compute PM4 IB on the dedicated compute queue. */
gm_pm4_status_t gm_hotpath_submit_compute_ib(gm_hotpath_router_t *r,
                                             gm_pm4_compute_encoder_t *enc,
                                             uint32_t ctx_id,
                                             uint64_t *out_seq);

/* Build and submit a native GFX12 WS2D PM4 pass (Compute-2D or KGQ), latching
 * needs_radv_full_state_reemit whenever KGQ PM4 executes. */
gm_pm4_status_t gm_hotpath_submit_ws2d_pass(gm_hotpath_router_t *r,
                                            const gm_pm4_ws2d_pass_desc_t *pass,
                                            uint32_t ctx_id,
                                            gm_pm4_ws2d_build_result_t *out_res,
                                            gm_pm4_fallback_reason_t *out_reason,
                                            uint64_t *out_seq);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_HOTPATH_DISPATCH_H */
