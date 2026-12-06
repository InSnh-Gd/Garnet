/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_hotpath_dispatch.c - Pure-C11 unified hot-path routing, ordered CB
 * commit segmentation (RADV <-> PM4 <-> RADV), retired-serial IB ring
 * allocation, fail-closed VK_KHR_pipeline_binary / ELF64 ingestion, serial
 * retirement, and KGQ-to-RADV state handoff implementation.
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
    gm_mutex_init(&r->pm4_cache_mu, GM_LOCK_RANK_CACHE, "pm4_shader_cache_mu");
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
    atomic_init(&r->aco_exports, 0ull);
    atomic_init(&r->aco_export_fallbacks, 0ull);
}

void gm_hotpath_router_destroy(gm_hotpath_router_t *r) {
    if (!r) return;
    gm_mutex_destroy(&r->pm4_cache_mu);
}

void gm_hotpath_note_submit_serial(gm_hotpath_router_t *r, uint64_t submit_serial) {
    if (!r || submit_serial == 0ull) return;
    if (r->so_mgr) {
        gm_so_mgr_set_serial(r->so_mgr, submit_serial);
    }
    if (r->db_mgr && gm_db_get_mode(r->db_mgr) == GM_DB_MODE_DESCRIPTOR_BUFFER) {
        (void)gm_db_end_frame(r->db_mgr, submit_serial);
    }
}

uint32_t gm_hotpath_reap_completed_serial(gm_hotpath_router_t *r, uint64_t completed_serial) {
    if (!r || completed_serial == 0ull) return 0u;
    uint32_t reaped = 0u;
    if (r->so_mgr) {
        reaped = gm_so_mgr_reap(r->so_mgr, completed_serial);
    }
    if (r->db_mgr && gm_db_get_mode(r->db_mgr) == GM_DB_MODE_DESCRIPTOR_BUFFER) {
        gm_db_reclaim(r->db_mgr, completed_serial);
    }
    return reaped;
}

bool gm_hotpath_prepare_desc_buf_slice(gm_hotpath_router_t *r,
                                       VkDeviceSize set_size,
                                       gm_db_slice_t *out_slice) {
    if (out_slice) memset(out_slice, 0, sizeof(*out_slice));
    if (!r || !r->db_mgr || !out_slice || set_size == 0u) return false;
    bool slice_ok = gm_db_alloc_resource_slice(r->db_mgr, set_size, out_slice);
    return gm_db_select_draw_path(r->db_mgr, slice_ok) == GM_DB_MODE_DESCRIPTOR_BUFFER;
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

const gm_pm4_shader_entry_t *gm_hotpath_lookup_pm4_shader(
    gm_hotpath_router_t *r,
    const uint8_t key[GM_PM4_SHA256_BYTES]) {
    if (!r || !r->pm4_cache || !key) return NULL;
    gm_mutex_lock(&r->pm4_cache_mu);
    const gm_pm4_shader_entry_t *cached = gm_pm4_shader_cache_lookup(r->pm4_cache, key);
    gm_mutex_unlock(&r->pm4_cache_mu);
    return cached;
}

/* Validate binary framing before handing bytes to PM4 shader ingestion.
 * NOTE: Mesa RADV's vkGetPipelineBinaryDataKHR emits a radv_shader_serialize()
 * Mesa blob (not raw ELF64 or GM_PM4_VKBIN_MAGIC). Reject any unrecognized blob
 * upfront so we fail closed to RADV without passing non-ELF bytes to the parser. */
static bool gm_is_valid_amdgpu_elf64(const uint8_t *buf, size_t sz) {
    if (!buf || sz < 64u) return false;
    if (buf[0] != 0x7Fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') return false;
    if (buf[4] != 2u || buf[5] != 1u) return false; /* ELFCLASS64, ELFDATA2LSB */
    uint16_t e_machine = (uint16_t)buf[18] | ((uint16_t)buf[19] << 8);
    return e_machine == 224u; /* EM_AMDGPU */
}

static bool gm_is_gm_vkbin_blob(const uint8_t *buf, size_t sz) {
    if (!buf || sz < sizeof(gm_pm4_vk_binary_hdr_t)) return false;
    uint32_t magic = 0u;
    memcpy(&magic, buf, sizeof(magic));
    return magic == GM_PM4_VKBIN_MAGIC;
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
    const gm_pm4_shader_entry_t *cached = gm_hotpath_lookup_pm4_shader(r, key);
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
            if (gm_is_gm_vkbin_blob(buf, sz)) {
                gm_mutex_lock(&r->pm4_cache_mu);
                if (gm_pm4_shader_cache_ingest_vk_binary(r->pm4_cache, key, buf, sz, &ingested) != GM_PM4_OK) {
                    ingested = NULL;
                }
                gm_mutex_unlock(&r->pm4_cache_mu);
            } else if (gm_is_valid_amdgpu_elf64(buf, sz)) {
                gm_mutex_lock(&r->pm4_cache_mu);
                if (gm_pm4_shader_cache_ingest_elf(r->pm4_cache, key, buf, sz, NULL, &ingested) != GM_PM4_OK) {
                    ingested = NULL;
                }
                gm_mutex_unlock(&r->pm4_cache_mu);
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

bool gm_hotpath_export_compute_pm4(gm_hotpath_router_t *r,
                                   VkPipeline pipeline,
                                   radv_darwin_compute_pm4_v1 *out_pm4,
                                   gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (out_pm4) memset(out_pm4, 0, sizeof(*out_pm4));
    if (!r || !r->vkd || !r->vkd->ok || pipeline == VK_NULL_HANDLE || !out_pm4) {
        if (r) atomic_fetch_add_explicit(&r->aco_export_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = GM_PM4_FB_ACO_EXPORT_FAILED;
        return false;
    }
    if (!r->vkd->vk.radv_export_compute_pm4_v1) {
        atomic_fetch_add_explicit(&r->aco_export_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = GM_PM4_FB_ACO_EXPORT_FAILED;
        return false;
    }

    radv_darwin_compute_pm4_v1 tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (r->vkd->vk.radv_export_compute_pm4_v1(r->vkd->dev, pipeline, &tmp) != 0) {
        atomic_fetch_add_explicit(&r->aco_export_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = GM_PM4_FB_ACO_EXPORT_FAILED;
        return false;
    }
    gm_pm4_fallback_reason_t why = GM_PM4_FB_NONE;
    if (gm_pm4_compute_validate_aco(&tmp, r->gc_version, &why) != GM_PM4_OK) {
        atomic_fetch_add_explicit(&r->aco_export_fallbacks, 1ull, memory_order_relaxed);
        if (out_reason) *out_reason = why;
        return false;
    }
    *out_pm4 = tmp;
    atomic_fetch_add_explicit(&r->aco_exports, 1ull, memory_order_relaxed);
    return true;
}

gm_hotpath_route_t gm_hotpath_select_compute_aco_route(
    gm_hotpath_router_t *r,
    const radv_darwin_compute_pm4_v1 *pm4,
    uint32_t threadgroup_mem_bytes,
    gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!r) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_ROUTE_LEGACY_RADV;
    }

    const bool has_submit = (r->submit_ops.submit_ib_fn != NULL ||
                             r->submit_ops.submit_ib_timeline_fn != NULL);
    if (pm4 && r->pm4_compute_enabled && has_submit) {
        const char *env = r->vkd ? gm_hp_getenv(r->vkd, "GARNET_NATIVE_PM4") : NULL;
        gm_pm4_fallback_reason_t why = GM_PM4_FB_NONE;
        if (gm_pm4_compute_check_aco_eligibility(pm4, r->gc_version, threadgroup_mem_bytes,
                                                 r->dedicated_compute_queue_ok, env, &why) == GM_PM4_OK) {
            return GM_ROUTE_PM4_COMPUTE;
        }
        if (out_reason) *out_reason = why;
        atomic_fetch_add_explicit(&r->pm4_compute_fallbacks, 1ull, memory_order_relaxed);
    } else if (pm4) {
        if (out_reason) {
            *out_reason = r->pm4_compute_enabled ? GM_PM4_FB_SHARED_QUEUE_FORBIDDEN
                                                 : GM_PM4_FB_KILL_SWITCH;
        }
        atomic_fetch_add_explicit(&r->pm4_compute_fallbacks, 1ull, memory_order_relaxed);
    }

    bool modern = (r->db_mgr && gm_db_get_mode(r->db_mgr) == GM_DB_MODE_DESCRIPTOR_BUFFER &&
                   gm_db_is_enabled(r->vkd));
    return modern ? GM_ROUTE_MODERN_RADV : GM_ROUTE_LEGACY_RADV;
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

    bool modern = (r->db_mgr && gm_db_get_mode(r->db_mgr) == GM_DB_MODE_DESCRIPTOR_BUFFER &&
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
                  (r->db_mgr && gm_db_get_mode(r->db_mgr) == GM_DB_MODE_DESCRIPTOR_BUFFER &&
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

    uint32_t *ib = (uint32_t *)malloc(8192u * sizeof(uint32_t));
    if (!ib) return GM_PM4_ERR_OOM;

    gm_pm4_ws2d_build_result_t res;
    memset(&res, 0, sizeof(res));
    gm_pm4_status_t st = gm_pm4_ws2d_build_pass(&eff, ib, 8192u,
                                                false, 0ull, 0ull, false,
                                                out_reason, &res);
    if (st != GM_PM4_OK) {
        free(ib);
        atomic_fetch_add_explicit(&r->pm4_ws2d_fallbacks, 1ull, memory_order_relaxed);
        return st;
    }

    uint64_t seq = 0ull;
    int rc = r->submit_ops.submit_ib_fn(r->submit_ops.ctx, res.hw_ip_type,
                                        ctx_id, ib, res.len_dw, &seq);
    free(ib);
    if (rc != 0) {
        if (out_reason) *out_reason = GM_PM4_FB_WS2D_UNSUPPORTED_OP;
        atomic_fetch_add_explicit(&r->pm4_ws2d_fallbacks, 1ull, memory_order_relaxed);
        return GM_PM4_FALLBACK_RADV;
    }

    if (res.needs_radv_full_state_reemit) {
        gm_hotpath_mark_kgq_dirty(r);
        atomic_fetch_add_explicit(&r->pm4_ws2d_kgq_passes, 1ull, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&r->pm4_ws2d_compute_passes, 1ull, memory_order_relaxed);
    }
    if (out_res) *out_res = res;
    if (out_seq) *out_seq = seq;
    return GM_PM4_OK;
}

/* ---- Retired-Serial IB Ring Allocator ---- */

void gm_pm4_ib_ring_init(gm_pm4_ib_ring_t *ring, uint32_t capacity_bytes) {
    if (!ring) return;
    memset(ring, 0, sizeof(*ring));
    gm_mutex_init(&ring->mu, GM_LOCK_RANK_POOL, "pm4_ib_ring_mu");
    ring->capacity = capacity_bytes & ~(GM_PM4_IB_RING_ALIGN - 1u);
}

void gm_pm4_ib_ring_destroy(gm_pm4_ib_ring_t *ring) {
    if (!ring) return;
    gm_mutex_destroy(&ring->mu);
}

bool gm_pm4_ib_ring_alloc(gm_pm4_ib_ring_t *ring,
                          uint32_t bytes,
                          uint32_t *out_offset,
                          uint32_t *out_slot_token) {
    if (out_offset) *out_offset = 0u;
    if (out_slot_token) *out_slot_token = UINT32_MAX;
    if (!ring || bytes == 0u) return false;

    const uint32_t aligned = (bytes + (GM_PM4_IB_RING_ALIGN - 1u)) & ~(GM_PM4_IB_RING_ALIGN - 1u);
    if (aligned == 0u) return false;
    gm_mutex_lock(&ring->mu);
    if (ring->capacity == 0u || aligned > ring->capacity ||
        ring->slot_count >= GM_PM4_IB_RING_MAX_LIVE) {
        ring->full_fallbacks++;
        gm_mutex_unlock(&ring->mu);
        return false;
    }

    uint32_t off = ring->head;
    uint32_t pad = 0u;
    if (off + aligned > ring->capacity) {
        pad = ring->capacity - off;
        off = 0u;
        /* Wrapping requires both the skipped tail padding and the wrapped region to fit
         * without overlapping the oldest unretired IB at ring->tail. */
        if (ring->in_use + pad + aligned > ring->capacity) {
            ring->full_fallbacks++;
            gm_mutex_unlock(&ring->mu);
            return false;
        }
        ring->wrap_count++;
    } else if (ring->in_use + aligned > ring->capacity) {
        ring->full_fallbacks++;
        gm_mutex_unlock(&ring->mu);
        return false;
    }

    uint32_t slot_idx = (ring->slot_head + ring->slot_count) % GM_PM4_IB_RING_MAX_LIVE;
    ring->slots[slot_idx] = (gm_pm4_ib_slot_t){
        .offset = off,
        .size = aligned,
        .padding = pad,
        .hw_ip_type = 0u,
        .seq = 0ull,
        .committed = false,
        .occupied = true,
    };
    ring->slot_count++;
    ring->head = (off + aligned) % ring->capacity;
    ring->in_use += pad + aligned;
    ring->alloc_ok++;

    if (out_offset) *out_offset = off;
    if (out_slot_token) *out_slot_token = slot_idx;
    gm_mutex_unlock(&ring->mu);
    return true;
}

void gm_pm4_ib_ring_commit(gm_pm4_ib_ring_t *ring,
                           uint32_t slot_token,
                           uint32_t hw_ip_type,
                           uint64_t seq) {
    if (!ring || slot_token >= GM_PM4_IB_RING_MAX_LIVE) return;
    gm_mutex_lock(&ring->mu);
    gm_pm4_ib_slot_t *s = &ring->slots[slot_token];
    if (s->occupied) {
        s->hw_ip_type = hw_ip_type;
        s->seq = seq;
        s->tl_khandle = 0u;
        s->tl_signal_val = 0ull;
        s->deferred = false;
        s->committed = true;
    }
    gm_mutex_unlock(&ring->mu);
}

void gm_pm4_ib_ring_commit_timeline(gm_pm4_ib_ring_t *ring,
                                    uint32_t slot_token,
                                    uint32_t hw_ip_type,
                                    uint64_t seq,
                                    uint32_t tl_khandle,
                                    uint64_t tl_signal_val,
                                    bool deferred) {
    if (!ring || slot_token >= GM_PM4_IB_RING_MAX_LIVE) return;
    gm_mutex_lock(&ring->mu);
    gm_pm4_ib_slot_t *s = &ring->slots[slot_token];
    if (s->occupied) {
        s->hw_ip_type = hw_ip_type;
        s->seq = seq;
        s->tl_khandle = tl_khandle;
        s->tl_signal_val = tl_signal_val;
        s->deferred = deferred;
        s->committed = true;
    }
    gm_mutex_unlock(&ring->mu);
}

void gm_pm4_ib_ring_abort(gm_pm4_ib_ring_t *ring, uint32_t slot_token) {
    if (!ring || slot_token >= GM_PM4_IB_RING_MAX_LIVE) return;
    gm_mutex_lock(&ring->mu);
    if (ring->slot_count > 0u) {
        uint32_t last_idx = (ring->slot_head + ring->slot_count - 1u) % GM_PM4_IB_RING_MAX_LIVE;
        if (slot_token == last_idx && ring->slots[last_idx].occupied && !ring->slots[last_idx].committed) {
            gm_pm4_ib_slot_t *s = &ring->slots[last_idx];
            uint32_t total = s->padding + s->size;
            ring->in_use = (total <= ring->in_use) ? (ring->in_use - total) : 0u;
            ring->head = (s->padding > 0u) ? (ring->capacity - s->padding) : s->offset;
            memset(s, 0, sizeof(*s));
            ring->slot_count--;
        } else if (ring->slots[slot_token].occupied) {
            /* Out-of-order abort: mark seq=0, non-deferred, no timeline so reclaim frees it once FIFO head reaches it. */
            ring->slots[slot_token].seq = 0ull;
            ring->slots[slot_token].tl_khandle = 0u;
            ring->slots[slot_token].tl_signal_val = 0ull;
            ring->slots[slot_token].deferred = false;
            ring->slots[slot_token].committed = true;
        }
    }
    gm_mutex_unlock(&ring->mu);
}

static void gm_pm4_ib_ring_pop_head_locked(gm_pm4_ib_ring_t *ring) {
    gm_pm4_ib_slot_t *s = &ring->slots[ring->slot_head];
    uint32_t total = s->padding + s->size;
    ring->in_use = (total <= ring->in_use) ? (ring->in_use - total) : 0u;
    ring->tail = (s->offset + s->size) % ring->capacity;
    memset(s, 0, sizeof(*s));
    ring->slot_head = (ring->slot_head + 1u) % GM_PM4_IB_RING_MAX_LIVE;
    ring->slot_count--;
    ring->reclaimed_slots++;
}

uint32_t gm_pm4_ib_ring_reclaim(gm_pm4_ib_ring_t *ring,
                                uint32_t hw_ip_type,
                                uint64_t completed_seq) {
    if (!ring) return 0u;
    uint32_t freed = 0u;
    gm_mutex_lock(&ring->mu);
    while (ring->slot_count > 0u) {
        gm_pm4_ib_slot_t *s = &ring->slots[ring->slot_head];
        if (!s->occupied || !s->committed) break;
        /* NEVER reclaim a DEFERRED (out_seqno==0) or timeline-only slot via seqno path. */
        if (s->deferred || (s->tl_khandle != 0u && s->seq == 0ull)) break;
        if (s->seq != 0ull) {
            if (hw_ip_type != UINT32_MAX && s->hw_ip_type != hw_ip_type) break;
            if (s->seq > completed_seq) break;
        }
        gm_pm4_ib_ring_pop_head_locked(ring);
        freed++;
    }
    gm_mutex_unlock(&ring->mu);
    return freed;
}

uint32_t gm_pm4_ib_ring_reclaim_timeline(gm_pm4_ib_ring_t *ring,
                                         uint32_t tl_khandle,
                                         uint64_t completed_val) {
    if (!ring || tl_khandle == 0u) return 0u;
    uint32_t freed = 0u;
    gm_mutex_lock(&ring->mu);
    while (ring->slot_count > 0u) {
        gm_pm4_ib_slot_t *s = &ring->slots[ring->slot_head];
        if (!s->occupied || !s->committed) break;
        const bool is_aborted = (!s->deferred && s->tl_khandle == 0u && s->seq == 0ull);
        if (!is_aborted) {
            if (s->tl_khandle != tl_khandle) break;
            if (s->tl_signal_val > completed_val) break;
        }
        gm_pm4_ib_ring_pop_head_locked(ring);
        freed++;
    }
    gm_mutex_unlock(&ring->mu);
    return freed;
}

uint32_t gm_pm4_ib_ring_reclaim_query(gm_pm4_ib_ring_t *ring,
                                      gm_pm4_tl_query_fn query_fn,
                                      void *ctx) {
    if (!ring || !query_fn) return 0u;
    uint32_t freed = 0u;
    for (;;) {
        uint32_t kh = 0u;
        uint64_t target = 0ull;
        bool need_query = false;

        gm_mutex_lock(&ring->mu);
        while (ring->slot_count > 0u) {
            gm_pm4_ib_slot_t *s = &ring->slots[ring->slot_head];
            if (!s->occupied || !s->committed) break;
            if (!s->deferred && s->tl_khandle == 0u && s->seq == 0ull) {
                gm_pm4_ib_ring_pop_head_locked(ring);
                freed++;
                continue;
            }
            if (s->tl_khandle != 0u) {
                kh = s->tl_khandle;
                target = s->tl_signal_val;
                need_query = true;
            }
            break;
        }
        gm_mutex_unlock(&ring->mu);

        if (!need_query) break;

        /* Query Vulkan/kernel timeline counter OUTSIDE Rank-5 ring->mu. */
        uint64_t completed = 0ull;
        if (!query_fn(ctx, kh, &completed) || completed < target) {
            break;
        }

        gm_mutex_lock(&ring->mu);
        bool popped = false;
        while (ring->slot_count > 0u) {
            gm_pm4_ib_slot_t *s = &ring->slots[ring->slot_head];
            if (!s->occupied || !s->committed) break;
            if (!s->deferred && s->tl_khandle == 0u && s->seq == 0ull) {
                gm_pm4_ib_ring_pop_head_locked(ring);
                freed++;
                popped = true;
                continue;
            }
            if (s->tl_khandle == kh && s->tl_signal_val <= completed) {
                gm_pm4_ib_ring_pop_head_locked(ring);
                freed++;
                popped = true;
                continue;
            }
            break;
        }
        gm_mutex_unlock(&ring->mu);
        if (!popped) break;
    }
    return freed;
}

/* ---- Ordered Per-CB Segment Queue (RADV <-> PM4 <-> RADV) ---- */

void gm_cb_seg_queue_init(gm_cb_seg_queue_t *q) {
    if (!q) return;
    memset(q, 0, sizeof(*q));
}

void gm_cb_seg_queue_destroy(gm_cb_seg_queue_t *q) {
    if (!q) return;
    for (uint32_t i = 0u; i < q->count; ++i) {
        free(q->items[i].pm4_ib_dw);
        q->items[i].pm4_ib_dw = NULL;
    }
    free(q->items);
    memset(q, 0, sizeof(*q));
}

static bool gm_cb_seg_grow(gm_cb_seg_queue_t *q) {
    if (q->count < q->cap) return true;
    uint32_t new_cap = q->cap ? (q->cap * 2u) : 8u;
    if (new_cap > 4096u) return false;
    gm_cb_seg_t *ni = (gm_cb_seg_t *)realloc(q->items, (size_t)new_cap * sizeof(gm_cb_seg_t));
    if (!ni) return false;
    q->items = ni;
    q->cap = new_cap;
    return true;
}

bool gm_cb_seg_prepend_radv(gm_cb_seg_queue_t *q, VkCommandBuffer cmd) {
    if (!q || cmd == VK_NULL_HANDLE) return false;
    if (!gm_cb_seg_grow(q)) return false;
    if (q->count > 0u) {
        memmove(&q->items[1], &q->items[0], (size_t)q->count * sizeof(gm_cb_seg_t));
    }
    q->items[0] = (gm_cb_seg_t){
        .kind = GM_CB_SEG_RADV_CMD,
        .radv_cmd = cmd,
    };
    q->count++;
    return true;
}

bool gm_cb_seg_push_radv(gm_cb_seg_queue_t *q, VkCommandBuffer cmd) {
    if (!q || cmd == VK_NULL_HANDLE) return false;
    if (!gm_cb_seg_grow(q)) return false;
    q->items[q->count++] = (gm_cb_seg_t){
        .kind = GM_CB_SEG_RADV_CMD,
        .radv_cmd = cmd,
    };
    return true;
}

bool gm_cb_seg_push_pm4(gm_cb_seg_queue_t *q,
                        const uint32_t *ib_dw,
                        uint32_t len_dw,
                        uint32_t hw_ip_type,
                        uint32_t ctx_id,
                        bool is_kgq) {
    if (!q || !ib_dw || len_dw == 0u) return false;
    if (!gm_cb_seg_grow(q)) return false;
    uint32_t *copy = (uint32_t *)malloc((size_t)len_dw * sizeof(uint32_t));
    if (!copy) return false;
    memcpy(copy, ib_dw, (size_t)len_dw * sizeof(uint32_t));
    q->items[q->count++] = (gm_cb_seg_t){
        .kind = GM_CB_SEG_PM4_IB,
        .pm4_ib_dw = copy,
        .pm4_len_dw = len_dw,
        .hw_ip_type = hw_ip_type,
        .ctx_id = ctx_id,
        .is_kgq = is_kgq,
    };
    q->has_pm4 = true;
    return true;
}

gm_pm4_status_t gm_cb_seg_queue_execute(gm_cb_seg_queue_t *q,
                                        gm_hotpath_router_t *r,
                                        const gm_cb_seg_radv_ops_t *radv_ops,
                                        uint64_t timeout_ns) {
    if (!q || !r) return GM_PM4_ERR_INVALID_ARG;

    /* GPU-only timeline semaphore chaining (ZERO CPU waits across RADV <-> PM4 <-> RADV)
     * whenever both exported syncobj handles and timeline submission callbacks are available. */
    const bool use_gpu_tl =
        (radv_ops != NULL &&
         radv_ops->gfx_tl_khandle != 0u &&
         radv_ops->compute_tl_khandle != 0u &&
         radv_ops->next_tl_val_fn != NULL &&
         radv_ops->submit_radv_seg_timeline_fn != NULL &&
         r->submit_ops.submit_ib_timeline_fn != NULL);

    if (use_gpu_tl) {
        bool last_valid = false;
        bool last_is_compute = false;
        uint64_t last_val = 0ull;

        for (uint32_t i = 0u; i < q->count; ++i) {
            const gm_cb_seg_t *seg = &q->items[i];
            radv_darwin_timeline_dep_v1 waits[3];
            uint32_t nwaits = 0u;
            if (last_valid) {
                waits[nwaits++] = (radv_darwin_timeline_dep_v1){
                    .syncobj_handle = last_is_compute ? radv_ops->compute_tl_khandle
                                                      : radv_ops->gfx_tl_khandle,
                    .flags = 0u,
                    .value = last_val,
                };
            } else {
                /* First segment of CB: preserve Metal FIFO queue order against prior CBs on GPU. */
                if (radv_ops->initial_gfx_wait_val > 0ull) {
                    waits[nwaits++] = (radv_darwin_timeline_dep_v1){
                        .syncobj_handle = radv_ops->gfx_tl_khandle,
                        .flags = 0u,
                        .value = radv_ops->initial_gfx_wait_val,
                    };
                }
                if (radv_ops->initial_compute_wait_val > 0ull) {
                    waits[nwaits++] = (radv_darwin_timeline_dep_v1){
                        .syncobj_handle = radv_ops->compute_tl_khandle,
                        .flags = 0u,
                        .value = radv_ops->initial_compute_wait_val,
                    };
                }
                if (radv_ops->initial_extra_wait_khandle != 0u &&
                    radv_ops->initial_extra_wait_val > 0ull) {
                    waits[nwaits++] = (radv_darwin_timeline_dep_v1){
                        .syncobj_handle = radv_ops->initial_extra_wait_khandle,
                        .flags = 0u,
                        .value = radv_ops->initial_extra_wait_val,
                    };
                }
            }

            if (seg->kind == GM_CB_SEG_RADV_CMD) {
                uint64_t sig_val = radv_ops->next_tl_val_fn(radv_ops->ctx, false);
                if (sig_val == 0ull) return GM_PM4_ERR_INVALID_ARG;
                if (radv_ops->submit_radv_seg_timeline_fn(radv_ops->ctx, seg->radv_cmd,
                                                          nwaits ? waits : NULL, nwaits,
                                                          sig_val) != 0) {
                    return GM_PM4_ERR_INVALID_ARG;
                }
                if (last_valid) q->gpu_timeline_chains++;
                q->executed_radv_segs++;
                last_valid = true;
                last_is_compute = false;
                last_val = sig_val;
            } else {
                const bool seg_is_compute = (!seg->is_kgq && seg->hw_ip_type == RDNA4N_HW_IP_COMPUTE);
                const uint32_t sig_khandle = seg_is_compute ? radv_ops->compute_tl_khandle
                                                            : radv_ops->gfx_tl_khandle;
                uint64_t sig_val = radv_ops->next_tl_val_fn(radv_ops->ctx, seg_is_compute);
                if (sig_val == 0ull) return GM_PM4_ERR_INVALID_ARG;
                radv_darwin_timeline_dep_v1 sig_dep = {
                    .syncobj_handle = sig_khandle,
                    .flags = 0u,
                    .value = sig_val,
                };
                uint64_t seq = 0ull;
                uint32_t out_flags = 0u;
                if (r->submit_ops.submit_ib_timeline_fn(r->submit_ops.ctx, seg->hw_ip_type,
                                                        seg->ctx_id, seg->pm4_ib_dw, seg->pm4_len_dw,
                                                        nwaits ? waits : NULL, nwaits,
                                                        &sig_dep, 1u, timeout_ns,
                                                        &seq, &out_flags) != 0) {
                    return GM_PM4_FALLBACK_RADV;
                }
                if (seg->is_kgq) {
                    gm_hotpath_mark_kgq_dirty(r);
                    atomic_fetch_add_explicit(&r->pm4_ws2d_kgq_passes, 1ull, memory_order_relaxed);
                } else if (seg->hw_ip_type == RDNA4N_HW_IP_COMPUTE) {
                    atomic_fetch_add_explicit(&r->pm4_compute_passes, 1ull, memory_order_relaxed);
                }
                if (seg->hw_ip_type < 4u) {
                    q->last_pm4_seq[seg->hw_ip_type] = seq;
                    q->last_pm4_flags[seg->hw_ip_type] = out_flags;
                    q->last_pm4_tl_val[seg->hw_ip_type] = sig_val;
                }
                if (last_valid) q->gpu_timeline_chains++;
                q->executed_pm4_segs++;
                last_valid = true;
                last_is_compute = seg_is_compute;
                last_val = sig_val;
            }
        }
        q->used_gpu_timeline = true;
        q->last_tl_valid = last_valid;
        q->last_tl_is_compute = last_is_compute;
        q->last_tl_val = last_val;
        return GM_PM4_OK;
    }

    /* Legacy CPU-wait fallback when kernel timeline syncobj export is unavailable (-ENOSYS). */
    bool has_pending_radv = false;
    uint64_t pending_radv_token = 0ull;
    bool has_pending_pm4 = false;
    uint32_t pending_pm4_ip = 0u;
    uint64_t pending_pm4_seq = 0ull;

    for (uint32_t i = 0u; i < q->count; ++i) {
        const gm_cb_seg_t *seg = &q->items[i];
        if (seg->kind == GM_CB_SEG_RADV_CMD) {
            if (!radv_ops || !radv_ops->submit_radv_seg_fn) return GM_PM4_ERR_INVALID_ARG;
            if (has_pending_pm4) {
                if (!r->submit_ops.wait_seq_fn) return GM_PM4_FALLBACK_RADV;
                if (r->submit_ops.wait_seq_fn(r->submit_ops.ctx, pending_pm4_ip,
                                              pending_pm4_seq, timeout_ns) != 0) {
                    return GM_PM4_ERR_INVALID_ARG;
                }
                q->pm4_to_radv_waits++;
                has_pending_pm4 = false;
            }
            uint64_t tok = 0ull;
            if (radv_ops->submit_radv_seg_fn(radv_ops->ctx, seg->radv_cmd, &tok) != 0) {
                return GM_PM4_ERR_INVALID_ARG;
            }
            q->executed_radv_segs++;
            has_pending_radv = true;
            pending_radv_token = tok;
        } else {
            if (!r->submit_ops.submit_ib_fn) return GM_PM4_FALLBACK_RADV;
            if (has_pending_pm4 && pending_pm4_ip != seg->hw_ip_type) {
                if (!r->submit_ops.wait_seq_fn) return GM_PM4_FALLBACK_RADV;
                if (r->submit_ops.wait_seq_fn(r->submit_ops.ctx, pending_pm4_ip,
                                              pending_pm4_seq, timeout_ns) != 0) {
                    return GM_PM4_ERR_INVALID_ARG;
                }
                has_pending_pm4 = false;
            }
            if (has_pending_radv) {
                if (!radv_ops || !radv_ops->wait_radv_seg_fn) return GM_PM4_ERR_INVALID_ARG;
                if (radv_ops->wait_radv_seg_fn(radv_ops->ctx, pending_radv_token) != 0) {
                    return GM_PM4_ERR_INVALID_ARG;
                }
                q->radv_to_pm4_waits++;
                has_pending_radv = false;
            }
            uint64_t seq = 0ull;
            if (r->submit_ops.submit_ib_fn(r->submit_ops.ctx, seg->hw_ip_type,
                                           seg->ctx_id, seg->pm4_ib_dw, seg->pm4_len_dw, &seq) != 0) {
                return GM_PM4_FALLBACK_RADV;
            }
            if (seg->is_kgq) {
                gm_hotpath_mark_kgq_dirty(r);
                atomic_fetch_add_explicit(&r->pm4_ws2d_kgq_passes, 1ull, memory_order_relaxed);
            } else if (seg->hw_ip_type == RDNA4N_HW_IP_COMPUTE) {
                atomic_fetch_add_explicit(&r->pm4_compute_passes, 1ull, memory_order_relaxed);
            }
            if (seg->hw_ip_type < 4u) {
                q->last_pm4_seq[seg->hw_ip_type] = seq;
            }
            q->executed_pm4_segs++;
            has_pending_pm4 = true;
            pending_pm4_ip = seg->hw_ip_type;
            pending_pm4_seq = seq;
        }
    }
    return GM_PM4_OK;
}
