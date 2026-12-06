/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_hotpath_dispatch.h - Unified pure-C11 runtime router coordinating modern
 * RADV graphics (dynamic rendering, shader objects + EDS3, descriptor buffers,
 * memoryless attachments), native GFX12 compute PM4 (dedicated compute queue),
 * and native GFX12 WS2D PM4 (Compute-2D and KGQ paths) with ordered per-CB
 * RADV<->PM4 commit segmentation, retired-serial IB ring allocation, mutex-safe
 * shader-cache access, serial retirement, and KGQ-to-RADV state re-emission.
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

#define GM_PM4_IB_RING_ALIGN    256u
#define GM_PM4_IB_RING_MAX_LIVE 64u

typedef enum {
    GM_ROUTE_LEGACY_RADV       = 0,
    GM_ROUTE_MODERN_RADV       = 1,
    GM_ROUTE_PM4_COMPUTE       = 2,
    GM_ROUTE_PM4_WS2D_COMPUTE  = 3,
    GM_ROUTE_PM4_WS2D_KGQ      = 4,
} gm_hotpath_route_t;

/* Injectable native PM4 IB submission & fence-wait transport (Mesa radv_darwin_*_v1 or mock). */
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
    int (*submit_ib_timeline_fn)(void *ctx,
                                 uint32_t hw_ip_type,
                                 uint32_t ctx_id,
                                 const uint32_t *ib_dw,
                                 uint32_t len_dw,
                                 const radv_darwin_timeline_dep_v1 *waits,
                                 uint32_t num_waits,
                                 const radv_darwin_timeline_dep_v1 *signals,
                                 uint32_t num_signals,
                                 uint64_t timeout_ns,
                                 uint64_t *out_seq,
                                 uint32_t *out_flags);
} gm_hotpath_submit_ops_t;

/* Per-slot retired-serial / GPU-timeline IB ring allocator (never overwrites in-flight GPU IBs). */
typedef struct {
    uint32_t offset;
    uint32_t size;
    uint32_t padding;
    uint32_t hw_ip_type;
    uint64_t seq;
    uint32_t tl_khandle;
    uint64_t tl_signal_val;
    bool     deferred;
    bool     committed;
    bool     occupied;
} gm_pm4_ib_slot_t;

typedef struct {
    gm_mutex_t       mu;
    uint32_t         capacity;
    uint32_t         head;
    uint32_t         tail;
    uint32_t         in_use;
    gm_pm4_ib_slot_t slots[GM_PM4_IB_RING_MAX_LIVE];
    uint32_t         slot_head;
    uint32_t         slot_count;
    uint64_t         alloc_ok;
    uint64_t         wrap_count;
    uint64_t         full_fallbacks;
    uint64_t         reclaimed_slots;
} gm_pm4_ib_ring_t;

/* Ordered per-CB segment queue ensuring PM4 never executes during encoding and
 * strictly preserves Metal encoder ordering across RADV <-> PM4 <-> RADV transitions. */
typedef enum {
    GM_CB_SEG_RADV_CMD = 0,
    GM_CB_SEG_PM4_IB   = 1,
} gm_cb_seg_kind_t;

typedef struct {
    gm_cb_seg_kind_t kind;
    VkCommandBuffer  radv_cmd;
    uint32_t        *pm4_ib_dw;
    uint32_t         pm4_len_dw;
    uint32_t         hw_ip_type;
    uint32_t         ctx_id;
    bool             is_kgq;
} gm_cb_seg_t;

typedef struct {
    gm_cb_seg_t *items;
    uint32_t     count;
    uint32_t     cap;
    bool         has_pm4;
    bool         used_gpu_timeline;
    bool         last_tl_valid;
    bool         last_tl_is_compute;
    uint64_t     last_tl_val;
    uint64_t     last_pm4_seq[4];
    uint32_t     last_pm4_flags[4];
    uint64_t     last_pm4_tl_val[4];
    uint32_t     executed_radv_segs;
    uint32_t     executed_pm4_segs;
    uint32_t     radv_to_pm4_waits;
    uint32_t     pm4_to_radv_waits;
    uint32_t     gpu_timeline_chains;
} gm_cb_seg_queue_t;

typedef struct {
    void *ctx;
    int (*submit_radv_seg_fn)(void *ctx, VkCommandBuffer cmd, uint64_t *out_wait_token);
    int (*wait_radv_seg_fn)(void *ctx, uint64_t wait_token);

    /* Optional GPU timeline syncobj bridge (zero CPU waits when populated). */
    uint32_t    gfx_tl_khandle;
    uint32_t    compute_tl_khandle;
    uint64_t    initial_gfx_wait_val;
    uint64_t    initial_compute_wait_val;
    uint32_t    initial_extra_wait_khandle;
    uint64_t    initial_extra_wait_val;
    VkSemaphore initial_extra_wait_sem;
    uint64_t (*next_tl_val_fn)(void *ctx, bool is_compute);
    int (*submit_radv_seg_timeline_fn)(void *ctx,
                                       VkCommandBuffer cmd,
                                       const radv_darwin_timeline_dep_v1 *waits,
                                       uint32_t num_waits,
                                       uint64_t sig_val);
} gm_cb_seg_radv_ops_t;

typedef struct {
    gm_vk_device_t         *vkd;
    gm_so_mgr_t            *so_mgr;
    gm_desc_buf_mgr_t      *db_mgr;
    gm_pm4_shader_cache_t  *pm4_cache;
    gm_mutex_t              pm4_cache_mu; /* Rank 4 */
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
    _Atomic uint64_t        aco_exports;
    _Atomic uint64_t        aco_export_fallbacks;
} gm_hotpath_router_t;

/* Parse GARNET_NATIVE_PM4_WS_MODE ("compute" | "kgq"); defaults to COMPUTE_2D. */
gm_pm4_ws2d_mode_t gm_hotpath_parse_ws_mode(const char *env_val);

/* Derive GFX12 GC version from PCI device ID (Navi44 vs Navi48). */
uint32_t gm_hotpath_derive_gc_version(uint32_t pci_device_id);

/* Initialize / destroy unified router from active device, managers, and env switches. */
void gm_hotpath_router_init(gm_hotpath_router_t *r,
                            gm_vk_device_t *vkd,
                            gm_so_mgr_t *so_mgr,
                            gm_desc_buf_mgr_t *db_mgr,
                            gm_pm4_shader_cache_t *pm4_cache,
                            uint32_t gc_version,
                            const gm_hotpath_submit_ops_t *submit_ops);
void gm_hotpath_router_destroy(gm_hotpath_router_t *r);

/* Command-buffer submission & completion retirement hooks (shader objects + desc rings). */
void     gm_hotpath_note_submit_serial(gm_hotpath_router_t *r, uint64_t submit_serial);
uint32_t gm_hotpath_reap_completed_serial(gm_hotpath_router_t *r, uint64_t completed_serial);

/* Fail-closed descriptor-buffer resource slice helper: returns false on ring exhaustion
 * so callers abort before vkCmdDraw* / vkCmdDispatch* instead of running unbound. */
bool gm_hotpath_prepare_desc_buf_slice(gm_hotpath_router_t *r,
                                       VkDeviceSize set_size,
                                       gm_db_slice_t *out_slice);

/* KGQ PM4 -> RADV full state re-emission barrier flag helpers. */
void gm_hotpath_mark_kgq_dirty(gm_hotpath_router_t *r);
bool gm_hotpath_consume_radv_reemit(gm_hotpath_router_t *r);

/* Thread-safe PM4 shader-cache lookup + VK_KHR_pipeline_binary / ELF64 ingestion.
 * Fails closed (NULL) on unrecognized formats (including RADV radv_shader_serialize blobs). */
const gm_pm4_shader_entry_t *gm_hotpath_lookup_pm4_shader(
    gm_hotpath_router_t *r,
    const uint8_t key[GM_PM4_SHA256_BYTES]);

const gm_pm4_shader_entry_t *gm_hotpath_ingest_vk_pipeline_binary(
    gm_hotpath_router_t *r,
    VkPipeline pipeline,
    const uint8_t key[GM_PM4_SHA256_BYTES],
    gm_pm4_fallback_reason_t *out_reason);

/* Export resident ACO GFX12 compute ISA VA, registers, and user-SGPR ABI via
 * Mesa 27 radv_darwin_export_compute_pm4_v1(). Caller MUST keep pipeline alive
 * for the GPU lifetime of any PM4 IB referencing out_pm4->code_va. */
bool gm_hotpath_export_compute_pm4(gm_hotpath_router_t *r,
                                   VkPipeline pipeline,
                                   radv_darwin_compute_pm4_v1 *out_pm4,
                                   gm_pm4_fallback_reason_t *out_reason);

/* Per-encoder / per-pass route selectors. */
gm_hotpath_route_t gm_hotpath_select_compute_route(
    gm_hotpath_router_t *r,
    const gm_pm4_compute_eligibility_t *elig,
    gm_pm4_fallback_reason_t *out_reason);

gm_hotpath_route_t gm_hotpath_select_compute_aco_route(
    gm_hotpath_router_t *r,
    const radv_darwin_compute_pm4_v1 *pm4,
    uint32_t threadgroup_mem_bytes,
    gm_pm4_fallback_reason_t *out_reason);

gm_hotpath_route_t gm_hotpath_select_render_route(
    gm_hotpath_router_t *r,
    bool is_ws,
    const gm_pm4_ws2d_pass_desc_t *ws_pass,
    gm_pm4_fallback_reason_t *out_reason);

/* Finalize and submit a native GFX12 compute PM4 IB directly (for standalone callers/tests). */
gm_pm4_status_t gm_hotpath_submit_compute_ib(gm_hotpath_router_t *r,
                                             gm_pm4_compute_encoder_t *enc,
                                             uint32_t ctx_id,
                                             uint64_t *out_seq);

/* Build and submit a native GFX12 WS2D PM4 pass directly (for standalone callers/tests). */
gm_pm4_status_t gm_hotpath_submit_ws2d_pass(gm_hotpath_router_t *r,
                                            const gm_pm4_ws2d_pass_desc_t *pass,
                                            uint32_t ctx_id,
                                            gm_pm4_ws2d_build_result_t *out_res,
                                            gm_pm4_fallback_reason_t *out_reason,
                                            uint64_t *out_seq);

/* IB ring with per-region GPU retirement tracking (fail-closed when full). */
void gm_pm4_ib_ring_init(gm_pm4_ib_ring_t *ring, uint32_t capacity_bytes);
void gm_pm4_ib_ring_destroy(gm_pm4_ib_ring_t *ring);
bool gm_pm4_ib_ring_alloc(gm_pm4_ib_ring_t *ring,
                          uint32_t bytes,
                          uint32_t *out_offset,
                          uint32_t *out_slot_token);
void gm_pm4_ib_ring_commit(gm_pm4_ib_ring_t *ring,
                           uint32_t slot_token,
                           uint32_t hw_ip_type,
                           uint64_t seq);
void gm_pm4_ib_ring_commit_timeline(gm_pm4_ib_ring_t *ring,
                                    uint32_t slot_token,
                                    uint32_t hw_ip_type,
                                    uint64_t seq,
                                    uint32_t tl_khandle,
                                    uint64_t tl_signal_val,
                                    bool deferred);
void gm_pm4_ib_ring_abort(gm_pm4_ib_ring_t *ring, uint32_t slot_token);
uint32_t gm_pm4_ib_ring_reclaim(gm_pm4_ib_ring_t *ring,
                                uint32_t hw_ip_type,
                                uint64_t completed_seq);
uint32_t gm_pm4_ib_ring_reclaim_timeline(gm_pm4_ib_ring_t *ring,
                                         uint32_t tl_khandle,
                                         uint64_t completed_val);
typedef bool (*gm_pm4_tl_query_fn)(void *ctx, uint32_t tl_khandle, uint64_t *out_completed_val);
uint32_t gm_pm4_ib_ring_reclaim_query(gm_pm4_ib_ring_t *ring,
                                      gm_pm4_tl_query_fn query_fn,
                                      void *ctx);

/* Ordered per-CB segment queue for RADV <-> PM4 <-> RADV commit-time execution. */
void gm_cb_seg_queue_init(gm_cb_seg_queue_t *q);
void gm_cb_seg_queue_destroy(gm_cb_seg_queue_t *q);
bool gm_cb_seg_prepend_radv(gm_cb_seg_queue_t *q, VkCommandBuffer cmd);
bool gm_cb_seg_push_radv(gm_cb_seg_queue_t *q, VkCommandBuffer cmd);
bool gm_cb_seg_push_pm4(gm_cb_seg_queue_t *q,
                        const uint32_t *ib_dw,
                        uint32_t len_dw,
                        uint32_t hw_ip_type,
                        uint32_t ctx_id,
                        bool is_kgq);
gm_pm4_status_t gm_cb_seg_queue_execute(gm_cb_seg_queue_t *q,
                                        gm_hotpath_router_t *r,
                                        const gm_cb_seg_radv_ops_t *radv_ops,
                                        uint64_t timeout_ns);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_HOTPATH_DISPATCH_H */
