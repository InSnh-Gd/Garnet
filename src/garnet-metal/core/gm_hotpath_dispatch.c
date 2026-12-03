/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_hotpath_dispatch.c - Pure-C11 unified hot-path routing, serial retirement,
 * VK_KHR_pipeline_binary ingestion, and KGQ-to-RADV state handoff implementation.
 */
#include "gm_hotpath_dispatch.h"

#include <strings.h>

static const char *gm_hp_getenv(const gm_vk_device_t *vkd, const char *key) {
    if (vkd && vkd->plat.getenv_fn) return vkd->plat.getenv_fn(vkd->plat.ctx, key);
    return getenv(key);
}

gm_pm4_ws2d_mode_t gm_hotpath_parse_ws_mode(const char *env_val) {
    if (!env_val || !env_val[0]) return GM_PM4_WS2D_MODE_COMPUTE_2D;
    if (strcasecmp(env_val, "kgq") == 0 ||
        strcasecmp(env_val, "gfx") == 0 ||
        strcasecmp(env_val, "gfx_kgq") == 0) {
        return GM_PM4_WS2D_MODE_GFX_KGQ;
    }
    return GM_PM4_WS2D_MODE_COMPUTE_2D;
}

uint32_t gm_hotpath_derive_gc_version(uint32_t pci_device_id) {
    if ((pci_device_id & 0xFFF0u) == 0x7550u) {
        return GM_PM4_GC_12_0_1_NAVI48;
    }
    return GM_PM4_GC_12_0_0_NAVI44;
}

void gm_hotpath_router_init(gm_hotpath_router_t *r,
                            gm_vk_device_t *vkd,
                            gm_so_mgr_t *so_mgr,
                            gm_desc_buf_mgr_t *db_mgr,
                            gm_pm4_shader_cache_t *pm4_cache,
                            uint32_t gc_version,
                            const gm_hotpath_submit_ops_t *submit_ops) {
    if (!r) return;
    memset(r, 0, sizeof(*r));
    r->vkd = vkd;
    r->so_mgr = so_mgr;
    r->db_mgr = db_mgr;
    r->pm4_cache = pm4_cache;
    if (submit_ops) r->submit_ops = *submit_ops;

    if (gc_version != 0u) {
        r->gc_version = gc_version;
    } else if (vkd && vkd->props.deviceID != 0u) {
        r->gc_version = gm_hotpath_derive_gc_version(vkd->props.deviceID);
    } else {
        r->gc_version = GM_PM4_GC_12_0_0_NAVI44;
    }

    const char *pm4_env = gm_hp_getenv(vkd, "GARNET_NATIVE_PM4");
    const char *ws_env  = gm_hp_getenv(vkd, "GARNET_NATIVE_PM4_WS");
    const char *mode_env = gm_hp_getenv(vkd, "GARNET_NATIVE_PM4_WS_MODE");

    r->pm4_compute_enabled = gm_pm4_runtime_enabled(pm4_env);
    r->pm4_ws_enabled = gm_pm4_ws2d_runtime_enabled(pm4_env, ws_env, NULL);
    r->ws_pm4_mode = gm_hotpath_parse_ws_mode(mode_env);

    /* Dedicated compute-only queue required: never share RADV's primary graphics queue. */
    r->dedicated_compute_queue_ok =
        (vkd != NULL && vkd->ok && vkd->async_compute_on &&
         vkd->compute_q != VK_NULL_HANDLE && vkd->compute_qfi != vkd->gfx_qfi);

    atomic_init(&r->needs_radv_full_state_reemit, false);
    atomic_init(&r->modern_radv_passes, 0ull);
    atomic_init(&r->legacy_radv_passes, 0ull);
    atomic_init(&r->pm4_compute_passes, 0ull);
    atomic_init(&r->pm4_compute_fallbacks, 0ull);
    atomic_init(&r->pm4_ws2d_compute_passes, 0ull);
    atomic_init(&r->pm4_ws2d_kgq_passes, 0ull);
    atomic_init(&r->pm4_ws2d_fallbacks, 0ull);
    atomic_init(&r->radv_state_reemits, 0ull);
    atomic_init(&r->vk_bin_ingests, 0ull);
    atomic_init(&r->vk_bin_fallbacks, 0ull);
}

void gm_hotpath_note_submit_serial(gm_hotpath_router_t *r, uint64_t submit_serial) {
    if (!r || submit_serial == 0ull) return;
    if (r->so_mgr) {
        gm_so_mgr_set_serial(r->so_mgr, submit_serial);
    }
    if (r->db_mgr && r->db_mgr->mode == GM_DB_MODE_DESCRIPTOR_BUFFER) {
        (void)gm_db_end_frame(r->db_mgr, submit_serial);
    }
}

uint32_t gm_hotpath_reap_completed_serial(gm_hotpath_router_t *r, uint64_t completed_serial) {
    if (!r || completed_serial == 0ull) return 0u;
    uint32_t reaped = 0u;
    if (r->so_mgr) {
        reaped = gm_so_mgr_reap(r->so_mgr, completed_serial);
    }
    if (r->db_mgr && r->db_mgr->mode == GM_DB_MODE_DESCRIPTOR_BUFFER) {
        gm_db_reclaim(r->db_mgr, completed_serial);
    }
    return reaped;
}

void gm_hotpath_mark_kgq_dirty(gm_hotpath_router_t *r) {
    if (!r) return;
    atomic_store_explicit(&r->needs_radv_full_state_reemit, true, memory_order_release);
}

bool gm_hotpath_consume_radv_reemit(gm_hotpath_router_t *r) {
    if (!r) return false;
    bool was_dirty = atomic_exchange_explicit(&r->needs_radv_full_state_reemit,
                                              false, memory_order_acq_rel);
    if (was_dirty) {
        atomic_fetch_add_explicit(&r->radv_state_reemits, 1ull, memory_order_relaxed);
    }
    return was_dirty;
}

const gm_pm4_shader_entry_t *gm_hotpath_ingest_vk_pipeline_binary(
    gm_hotpath_router_t *r,
    VkPipeline pipeline,
    const uint8_t key[GM_PM4_SHA256_BYTES],
    gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!r || !r->pm4_cache || !key) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return NULL;
    }

    /* Fast path: already resident in VRAM code-heap or persistent disk cache. */
    const gm_pm4_shader_entry_t *cached = gm_pm4_shader_cache_lookup(r->pm4_cache, key);
    if (cached) return cached;

    if (!r->vkd || !r->vkd->ok || pipeline == VK_NULL_HANDLE) {
        atomic_fetch_add_explicit(&r->vk_bin_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = GM_PM4_FB_UNCACHED_SHADER;
        return NULL;
    }

#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    const gm_vk_device_t *vkd = r->vkd;
    if (!vkd->feats.pipeline_binary || !vkd->vk.create_pipeline_binaries ||
        !vkd->vk.get_pipeline_binary_data || !vkd->vk.destroy_pipeline_binary) {
        atomic_fetch_add_explicit(&r->vk_bin_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = GM_PM4_FB_UNCACHED_SHADER;
        return NULL;
    }

    VkPipelineBinaryCreateInfoKHR bci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR,
        .pipeline = pipeline,
    };
    VkPipelineBinaryHandlesInfoKHR hinfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR,
        .pipelineBinaryCount = 0u,
        .pPipelineBinaries = NULL,
    };
    if (vkd->vk.create_pipeline_binaries(vkd->dev, &bci, NULL, &hinfo) != VK_SUCCESS ||
        hinfo.pipelineBinaryCount == 0u) {
        atomic_fetch_add_explicit(&r->vk_bin_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = GM_PM4_FB_UNCACHED_SHADER;
        return NULL;
    }

    uint32_t cnt = hinfo.pipelineBinaryCount > 4u ? 4u : hinfo.pipelineBinaryCount;
    VkPipelineBinaryKHR bins[4] = { VK_NULL_HANDLE };
    hinfo.pipelineBinaryCount = cnt;
    hinfo.pPipelineBinaries = bins;
    if (vkd->vk.create_pipeline_binaries(vkd->dev, &bci, NULL, &hinfo) != VK_SUCCESS) {
        atomic_fetch_add_explicit(&r->vk_bin_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = GM_PM4_FB_UNCACHED_SHADER;
        return NULL;
    }

    const gm_pm4_shader_entry_t *ingested = NULL;
    const size_t max_payload = (size_t)GM_PM4_MAX_SHADER_BYTES + 4096u;
    for (uint32_t i = 0u; i < hinfo.pipelineBinaryCount && !ingested; ++i) {
        if (bins[i] == VK_NULL_HANDLE) continue;
        VkPipelineBinaryDataInfoKHR dinfo = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR,
            .pipelineBinary = bins[i],
        };
        VkPipelineBinaryKeyKHR vk_key = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR,
        };
        size_t sz = 0u;
        if (vkd->vk.get_pipeline_binary_data(vkd->dev, &dinfo, &vk_key, &sz, NULL) != VK_SUCCESS ||
            sz == 0u || sz > max_payload) {
            continue;
        }
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (!buf) continue;
        if (vkd->vk.get_pipeline_binary_data(vkd->dev, &dinfo, &vk_key, &sz, buf) == VK_SUCCESS &&
            sz > 0u) {
            if (gm_pm4_shader_cache_ingest_vk_binary(r->pm4_cache, key, buf, sz, &ingested) != GM_PM4_OK) {
                ingested = NULL;
                if (sz >= 64u && buf[0] == 0x7Fu && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F') {
                    if (gm_pm4_shader_cache_ingest_elf(r->pm4_cache, key, buf, sz, NULL, &ingested) != GM_PM4_OK) {
                        ingested = NULL;
                    }
                }
            }
        }
        free(buf);
    }

    for (uint32_t i = 0u; i < hinfo.pipelineBinaryCount; ++i) {
        if (bins[i] != VK_NULL_HANDLE) {
            vkd->vk.destroy_pipeline_binary(vkd->dev, bins[i], NULL);
        }
    }
    if (vkd->vk.release_captured_pipeline_data) {
        VkReleaseCapturedPipelineDataInfoKHR rinfo = {
            .sType = VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR,
            .pipeline = pipeline,
        };
        (void)vkd->vk.release_captured_pipeline_data(vkd->dev, &rinfo, NULL);
    }

    if (ingested) {
        atomic_fetch_add_explicit(&r->vk_bin_ingests, 1ull, memory_order_relaxed);
        return ingested;
    }
#else
    (void)pipeline;
#endif

    atomic_fetch_add_explicit(&r->vk_bin_fallbacks, 1ull, memory_order_relaxed);
    if (out_reason) *out_reason = GM_PM4_FB_UNCACHED_SHADER;
    return NULL;
}

gm_hotpath_route_t gm_hotpath_select_compute_route(
    gm_hotpath_router_t *r,
    const gm_pm4_compute_eligibility_t *elig,
    gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!r) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_ROUTE_LEGACY_RADV;
    }

    if (elig && r->pm4_compute_enabled && r->submit_ops.submit_ib_fn != NULL) {
        gm_pm4_compute_eligibility_t eff = *elig;
        if (!r->dedicated_compute_queue_ok) {
            eff.dedicated_compute_queue = false;
        }
        if (eff.gc_version == 0u) eff.gc_version = r->gc_version;
        if (eff.env_override == NULL && r->vkd) {
            eff.env_override = gm_hp_getenv(r->vkd, "GARNET_NATIVE_PM4");
        }
        gm_pm4_fallback_reason_t why = GM_PM4_FB_NONE;
        if (gm_pm4_compute_check_eligibility(&eff, &why) == GM_PM4_OK) {
            return GM_ROUTE_PM4_COMPUTE;
        }
        if (out_reason) *out_reason = why;
        atomic_fetch_add_explicit(&r->pm4_compute_fallbacks, 1ull, memory_order_relaxed);
    } else if (elig) {
        if (out_reason) {
            *out_reason = r->pm4_compute_enabled ? GM_PM4_FB_SHARED_QUEUE_FORBIDDEN
                                                 : GM_PM4_FB_KILL_SWITCH;
        }
        atomic_fetch_add_explicit(&r->pm4_compute_fallbacks, 1ull, memory_order_relaxed);
    }

    bool modern = (r->db_mgr && r->db_mgr->mode == GM_DB_MODE_DESCRIPTOR_BUFFER &&
                   gm_db_is_enabled(r->vkd));
    return modern ? GM_ROUTE_MODERN_RADV : GM_ROUTE_LEGACY_RADV;
}

gm_hotpath_route_t gm_hotpath_select_render_route(
    gm_hotpath_router_t *r,
    bool is_ws,
    const gm_pm4_ws2d_pass_desc_t *ws_pass,
    gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!r) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_ROUTE_LEGACY_RADV;
    }

    if (is_ws && ws_pass != NULL) {
        if (r->pm4_ws_enabled && r->submit_ops.submit_ib_fn != NULL) {
            gm_pm4_ws2d_pass_desc_t eff = *ws_pass;
            if (eff.gc_version == 0u) eff.gc_version = r->gc_version;
            if (eff.env_override == NULL && r->vkd) {
                eff.env_override = gm_hp_getenv(r->vkd, "GARNET_NATIVE_PM4");
            }
            if (eff.ws_env_override == NULL && r->vkd) {
                eff.ws_env_override = gm_hp_getenv(r->vkd, "GARNET_NATIVE_PM4_WS");
            }
            gm_pm4_fallback_reason_t why = GM_PM4_FB_NONE;
            if (gm_pm4_ws2d_can_handle(&eff, &why) == GM_PM4_OK) {
                return (eff.mode == GM_PM4_WS2D_MODE_GFX_KGQ)
                           ? GM_ROUTE_PM4_WS2D_KGQ
                           : GM_ROUTE_PM4_WS2D_COMPUTE;
            }
            if (out_reason) *out_reason = why;
            atomic_fetch_add_explicit(&r->pm4_ws2d_fallbacks, 1ull, memory_order_relaxed);
        } else {
            if (out_reason) {
                *out_reason = r->pm4_compute_enabled ? GM_PM4_FB_WS2D_OPT_IN_REQUIRED
                                                     : GM_PM4_FB_KILL_SWITCH;
            }
        }
    }

    bool modern = gm_dr_is_enabled(r->vkd) || gm_so_is_enabled(r->vkd) ||
                  (r->db_mgr && r->db_mgr->mode == GM_DB_MODE_DESCRIPTOR_BUFFER &&
                   gm_db_is_enabled(r->vkd));
    if (modern) {
        atomic_fetch_add_explicit(&r->modern_radv_passes, 1ull, memory_order_relaxed);
        return GM_ROUTE_MODERN_RADV;
    }
    atomic_fetch_add_explicit(&r->legacy_radv_passes, 1ull, memory_order_relaxed);
    return GM_ROUTE_LEGACY_RADV;
}

gm_pm4_status_t gm_hotpath_submit_compute_ib(gm_hotpath_router_t *r,
                                             gm_pm4_compute_encoder_t *enc,
                                             uint32_t ctx_id,
                                             uint64_t *out_seq) {
    if (out_seq) *out_seq = 0ull;
    if (!r || !enc) return GM_PM4_ERR_INVALID_ARG;
    if (!r->pm4_compute_enabled || !r->dedicated_compute_queue_ok || !r->submit_ops.submit_ib_fn) {
        atomic_fetch_add_explicit(&r->pm4_compute_fallbacks, 1ull, memory_order_relaxed);
        return GM_PM4_FALLBACK_RADV;
    }

    gm_pm4_status_t st = gm_pm4_compute_encoder_finalize(enc);
    if (st != GM_PM4_OK) return st;

    uint64_t seq = 0ull;
    int rc = r->submit_ops.submit_ib_fn(r->submit_ops.ctx, RDNA4N_HW_IP_COMPUTE,
                                        ctx_id, enc->buf, enc->len_dw, &seq);
    if (rc != 0) {
        atomic_fetch_add_explicit(&r->pm4_compute_fallbacks, 1ull, memory_order_relaxed);
        return GM_PM4_FALLBACK_RADV;
    }
    if (out_seq) *out_seq = seq;
    atomic_fetch_add_explicit(&r->pm4_compute_passes, 1ull, memory_order_relaxed);
    return GM_PM4_OK;
}

gm_pm4_status_t gm_hotpath_submit_ws2d_pass(gm_hotpath_router_t *r,
                                            const gm_pm4_ws2d_pass_desc_t *pass,
                                            uint32_t ctx_id,
                                            gm_pm4_ws2d_build_result_t *out_res,
                                            gm_pm4_fallback_reason_t *out_reason,
                                            uint64_t *out_seq) {
    if (out_seq) *out_seq = 0ull;
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!r || !pass) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!r->pm4_ws_enabled || !r->submit_ops.submit_ib_fn) {
        if (out_reason) {
            *out_reason = r->pm4_compute_enabled ? GM_PM4_FB_WS2D_OPT_IN_REQUIRED
                                                 : GM_PM4_FB_KILL_SWITCH;
        }
        atomic_fetch_add_explicit(&r->pm4_ws2d_fallbacks, 1ull, memory_order_relaxed);
        return GM_PM4_FALLBACK_RADV;
    }

    gm_pm4_ws2d_pass_desc_t eff = *pass;
    if (eff.gc_version == 0u) eff.gc_version = r->gc_version;
    if (eff.env_override == NULL && r->vkd) {
        eff.env_override = gm_hp_getenv(r->vkd, "GARNET_NATIVE_PM4");
    }
    if (eff.ws_env_override == NULL && r->vkd) {
        eff.ws_env_override = gm_hp_getenv(r->vkd, "GARNET_NATIVE_PM4_WS");
    }

    uint32_t ib_buf[4096];
    gm_pm4_ws2d_build_result_t built;
    memset(&built, 0, sizeof(built));
    gm_pm4_status_t st = gm_pm4_ws2d_build_pass(
        &eff, ib_buf, (uint32_t)(sizeof(ib_buf) / sizeof(ib_buf[0])),
        false, 0ull, 0ull, false, out_reason, &built);
    if (st != GM_PM4_OK) {
        atomic_fetch_add_explicit(&r->pm4_ws2d_fallbacks, 1ull, memory_order_relaxed);
        return st;
    }

    uint64_t seq = 0ull;
    int rc = r->submit_ops.submit_ib_fn(r->submit_ops.ctx, built.hw_ip_type,
                                        ctx_id, ib_buf, built.len_dw, &seq);
    if (rc != 0) {
        atomic_fetch_add_explicit(&r->pm4_ws2d_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
        return GM_PM4_FALLBACK_RADV;
    }

    /* Enforce barrier flag whenever KGQ PM4 modifies GFX register state before RADV. */
    if (built.needs_radv_full_state_reemit) {
        gm_hotpath_mark_kgq_dirty(r);
    }

    if (built.hw_ip_type == RDNA4N_HW_IP_GFX) {
        atomic_fetch_add_explicit(&r->pm4_ws2d_kgq_passes, 1ull, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&r->pm4_ws2d_compute_passes, 1ull, memory_order_relaxed);
    }
    if (out_res) *out_res = built;
    if (out_seq) *out_seq = seq;
    return GM_PM4_OK;
}
