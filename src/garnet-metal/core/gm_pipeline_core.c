/*
 * gm_pipeline_core.c - Pipeline core: open-addressing compute
 * specialization hash table, 256-entry Render PSO LRU, GPL/GRBA cache merge,
 * graphics-only opt-in async PSO, WS pre-warm planner, and CoreML/MPS WMMA hook.
 */
#include "gm_pipeline_core.h"

#include <ctype.h>

static bool gm_pipe_env_eq(const gm_vk_device_t *vkd, const char *key, const char *val) {
    const char *v = (vkd && vkd->plat.getenv_fn)
        ? vkd->plat.getenv_fn(vkd->plat.ctx, key) : getenv(key);
    return v && strcmp(v, val) == 0;
}

static const char *gm_pipe_env_str(const gm_vk_device_t *vkd, const char *key) {
    return (vkd && vkd->plat.getenv_fn) ? vkd->plat.getenv_fn(vkd->plat.ctx, key) : getenv(key);
}

/* ---- C11 Open-Addressing Compute Specialization Hash Table ---- */

static uint32_t gm_comp_spec_hash(const gm_comp_spec_key_t *k) {
    uint64_t h = gm_fnv1a64(k, sizeof(*k));
    uint32_t h32 = (uint32_t)(h ^ (h >> 32u));
    return h32 ? h32 : 1u;
}

static bool gm_comp_spec_eq(const gm_comp_spec_key_t *a, const gm_comp_spec_key_t *b) {
    return a->local[0] == b->local[0] &&
           a->local[1] == b->local[1] &&
           a->local[2] == b->local[2] &&
           a->multi_region_flags == b->multi_region_flags;
}

void gm_comp_spec_init(gm_comp_spec_table_t *t, uint32_t initial_cap) {
    if (!t) return;
    memset(t, 0, sizeof(*t));
    uint32_t cap = 16u;
    while (cap < initial_cap && cap < (1u << 20)) cap <<= 1u;
    t->slots = (gm_comp_spec_slot_t *)calloc(cap, sizeof(*t->slots));
    t->cap = t->slots ? cap : 0u;
    gm_mutex_init(&t->mu, GM_LOCK_RANK_CACHE, "comp_spec_mu");
}

void gm_comp_spec_destroy(gm_comp_spec_table_t *t, gm_vk_device_t *vkd) {
    if (!t) return;
    gm_mutex_lock(&t->mu);
    if (t->slots && vkd && vkd->vk.destroy_pipeline) {
        for (uint32_t i = 0u; i < t->cap; ++i) {
            if (t->slots[i].occupied && t->slots[i].pipeline != VK_NULL_HANDLE) {
                vkd->vk.destroy_pipeline(vkd->dev, t->slots[i].pipeline, NULL);
            }
        }
    }
    free(t->slots);
    t->slots = NULL;
    t->cap = 0u;
    t->count = 0u;
    gm_mutex_unlock(&t->mu);
    gm_mutex_destroy(&t->mu);
}

static bool gm_comp_spec_rehash_locked(gm_comp_spec_table_t *t, uint32_t new_cap) {
    gm_comp_spec_slot_t *ns = (gm_comp_spec_slot_t *)calloc(new_cap, sizeof(*ns));
    if (!ns) return false;
    uint32_t mask = new_cap - 1u;
    for (uint32_t i = 0u; i < t->cap; ++i) {
        if (!t->slots[i].occupied) continue;
        uint32_t idx = t->slots[i].hash & mask;
        while (ns[idx].occupied) idx = (idx + 1u) & mask;
        ns[idx] = t->slots[i];
    }
    free(t->slots);
    t->slots = ns;
    t->cap = new_cap;
    return true;
}

VkPipeline gm_comp_spec_lookup(gm_comp_spec_table_t *t, const gm_comp_spec_key_t *key) {
    if (!t || !key) return VK_NULL_HANDLE;
    uint32_t h = gm_comp_spec_hash(key);
    gm_mutex_lock(&t->mu);
    VkPipeline found = VK_NULL_HANDLE;
    if (t->slots && t->cap > 0u) {
        uint32_t mask = t->cap - 1u;
        uint32_t idx = h & mask;
        for (uint32_t probe = 0u; probe < t->cap; ++probe) {
            gm_comp_spec_slot_t *s = &t->slots[idx];
            if (!s->occupied) break;
            if (s->hash == h && gm_comp_spec_eq(&s->key, key)) {
                found = s->pipeline;
                break;
            }
            idx = (idx + 1u) & mask;
        }
    }
    gm_mutex_unlock(&t->mu);
    return found;
}

VkPipeline gm_comp_spec_insert_or_get(gm_comp_spec_table_t *t, const gm_comp_spec_key_t *key,
                                      VkPipeline pipe, bool *out_inserted) {
    if (out_inserted) *out_inserted = false;
    if (!t || !key || pipe == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    uint32_t h = gm_comp_spec_hash(key);
    gm_mutex_lock(&t->mu);
    if (!t->slots || t->cap == 0u) {
        if (!gm_comp_spec_rehash_locked(t, 16u)) {
            gm_mutex_unlock(&t->mu);
            return VK_NULL_HANDLE;
        }
    }
    if ((t->count + 1u) * 10u >= t->cap * 7u) {
        if (!gm_comp_spec_rehash_locked(t, t->cap * 2u)) {
            gm_mutex_unlock(&t->mu);
            return VK_NULL_HANDLE;
        }
    }
    uint32_t mask = t->cap - 1u;
    uint32_t idx = h & mask;
    for (uint32_t probe = 0u; probe < t->cap; ++probe) {
        gm_comp_spec_slot_t *s = &t->slots[idx];
        if (!s->occupied) {
            s->key = *key;
            s->pipeline = pipe;
            s->hash = h;
            s->occupied = 1u;
            t->count++;
            gm_mutex_unlock(&t->mu);
            if (out_inserted) *out_inserted = true;
            return pipe;
        }
        if (s->hash == h && gm_comp_spec_eq(&s->key, key)) {
            /* Return existing pipeline without overwriting so caller destroys its duplicate. */
            VkPipeline existing = s->pipeline;
            gm_mutex_unlock(&t->mu);
            if (out_inserted) *out_inserted = false;
            return existing;
        }
        idx = (idx + 1u) & mask;
    }
    gm_mutex_unlock(&t->mu);
    return VK_NULL_HANDLE;
}

bool gm_comp_spec_insert(gm_comp_spec_table_t *t, const gm_comp_spec_key_t *key, VkPipeline pipe) {
    bool inserted = false;
    VkPipeline res = gm_comp_spec_insert_or_get(t, key, pipe, &inserted);
    return res != VK_NULL_HANDLE && inserted;
}

/* ---- Pipeline Manager ---- */

gm_wmma_policy_t gm_wmma_parse_policy(bool is_ws, const char *wmma_env, const char *fp32_env) {
    gm_wmma_policy_t pol;
    memset(&pol, 0, sizeof(pol));
    pol.is_ws = is_ws;
    if (is_ws) {
        /* M4EX06: WindowServer never activates MPS/CoreML WMMA interception. */
        pol.enabled = false;
        pol.fp32_mode = GM_FP32_MODE_EXACT;
        pol.conv_fp32_mode = GARNET_MPS_WMMA_OFF;
        return pol;
    }
    /* FP16/BF16/INT8 GEMM & FP16 Conv2D are default ON; GARNET_MPS_WMMA=0 disables. */
    pol.enabled = !(wmma_env && (strcmp(wmma_env, "0") == 0 ||
                                 strcmp(wmma_env, "off") == 0 ||
                                 strcmp(wmma_env, "false") == 0));

    /* Pure FP32 defaults strictly to exact FP32 tiled SGEMM; opt-in via GARNET_MPS_FP32_MODE. */
    pol.fp32_mode = GM_FP32_MODE_EXACT;
    if (fp32_env && fp32_env[0]) {
        if (strcmp(fp32_env, "bf16split") == 0 || strcmp(fp32_env, "split") == 0)
            pol.fp32_mode = GM_FP32_MODE_BF16SPLIT;
        else if (strcmp(fp32_env, "fp16") == 0 || strcmp(fp32_env, "fast") == 0)
            pol.fp32_mode = GM_FP32_MODE_FP16;
    }

    pol.conv_fp32_mode = pol.enabled ? garnet_mps_wmma_parse_mode(0, wmma_env) : GARNET_MPS_WMMA_OFF;
    if (pol.enabled && pol.conv_fp32_mode == GARNET_MPS_WMMA_OFF) {
        if (pol.fp32_mode == GM_FP32_MODE_BF16SPLIT)
            pol.conv_fp32_mode = GARNET_MPS_WMMA_FP32_SPLIT;
        else if (pol.fp32_mode == GM_FP32_MODE_FP16)
            pol.conv_fp32_mode = GARNET_MPS_WMMA_BF16_FAST;
    }
    return pol;
}

void gm_pipeline_mgr_init(gm_pipeline_mgr_t *mgr, gm_vk_device_t *vkd, long ncpu) {
    if (!mgr) return;
    memset(mgr, 0, sizeof(*mgr));
    mgr->vkd = vkd;
    gm_fast_mutex_init(&mgr->pso_cache_mu, GM_LOCK_RANK_CACHE, "pso_cache_mu");
    gm_fast_mutex_init(&mgr->gpl_cache_mu, GM_LOCK_RANK_CACHE, "gpl_cache_mu");

    mgr->render_pso_cache_on = !gm_pipe_env_eq(vkd, "GARNET_NO_RENDER_PSO_CACHE", "1");
    mgr->comp_pso_cache_on   = !gm_pipe_env_eq(vkd, "GARNET_NO_COMP_PSO_CACHE", "1");
    mgr->app_async_pso_on    = !(vkd && vkd->is_ws) && gm_pipe_env_eq(vkd, "GARNET_APP_ASYNC_PSO", "1");
    mgr->prewarm_enabled     = !gm_pipe_env_eq(vkd, "GARNET_ASYNC_PREWARM", "0");

    long w = ncpu / 2;
    if (w < 1) w = 1;
    if (w > 4) w = 4;
    mgr->prewarm_workers = (uint32_t)w;

    garnet_gpl_cache_init(&mgr->gpl_cache);
    mgr->wmma_policy = gm_wmma_parse_policy(
        vkd ? vkd->is_ws : false,
        gm_pipe_env_str(vkd, "GARNET_MPS_WMMA"),
        gm_pipe_env_str(vkd, "GARNET_MPS_FP32_MODE"));
}

void gm_pipeline_mgr_destroy(gm_pipeline_mgr_t *mgr) {
    if (!mgr) return;
    gm_comp_pipe_entry_t *to_drop[GM_COMP_PIPE_CACHE_CAP];
    uint32_t ndrop = 0u;
    gm_fast_mutex_lock(&mgr->pso_cache_mu);
    for (uint32_t i = 0u; i < GM_COMP_PIPE_CACHE_CAP; ++i) {
        if (mgr->comp_pipe_cache.slots[i]) {
            to_drop[ndrop++] = mgr->comp_pipe_cache.slots[i];
            mgr->comp_pipe_cache.slots[i] = NULL;
        }
    }
    mgr->comp_pipe_cache.count = 0u;
    gm_fast_mutex_unlock(&mgr->pso_cache_mu);
    const bool dev_alive = (mgr->vkd && mgr->vkd->ok && mgr->vkd->vk.destroy_pipeline);
    for (uint32_t i = 0u; i < ndrop; ++i) {
        gm_comp_pipe_entry_release(to_drop[i], dev_alive);
    }
    gm_fast_mutex_destroy(&mgr->gpl_cache_mu);
    gm_fast_mutex_destroy(&mgr->pso_cache_mu);
    memset(mgr, 0, sizeof(*mgr));
}

static uint32_t gm_comp_pipe_key_hash(const gm_comp_pipe_key_t *k) {
    uint32_t sc = k->spec_count <= GM_COMP_PIPE_MAX_SPEC ? k->spec_count : GM_COMP_PIPE_MAX_SPEC;
    uint64_t h = gm_fnv1a64(k, offsetof(gm_comp_pipe_key_t, spec_vals));
    if (sc > 0u) h = gm_fnv1a64_update(h, k->spec_vals, sc * sizeof(k->spec_vals[0]));
    uint32_t h32 = (uint32_t)(h ^ (h >> 32u));
    return h32 ? h32 : 1u;
}

static bool gm_comp_pipe_key_eq(const gm_comp_pipe_key_t *a, const gm_comp_pipe_key_t *b) {
    if (a->dev != b->dev ||
        a->layout_hash != b->layout_hash ||
        a->pipeline_flags != b->pipeline_flags ||
        a->stage_flags != b->stage_flags ||
        a->req_subgroup_size != b->req_subgroup_size ||
        a->local[0] != b->local[0] ||
        a->local[1] != b->local[1] ||
        a->local[2] != b->local[2] ||
        a->spec_count != b->spec_count) {
        return false;
    }
    if (memcmp(a->spv_sha, b->spv_sha, sizeof(a->spv_sha)) != 0) return false;
    uint32_t sc = a->spec_count <= GM_COMP_PIPE_MAX_SPEC ? a->spec_count : GM_COMP_PIPE_MAX_SPEC;
    if (sc > 0u && memcmp(a->spec_vals, b->spec_vals, sc * sizeof(a->spec_vals[0])) != 0) {
        return false;
    }
    return true;
}

void gm_comp_pipe_entry_release(gm_comp_pipe_entry_t *entry, bool device_alive) {
    if (!entry) return;
    uint32_t prev = atomic_fetch_sub_explicit(&entry->refcnt, 1u, memory_order_acq_rel);
    if (prev == 1u) {
        if (device_alive && entry->pipeline != VK_NULL_HANDLE &&
            entry->vkd && entry->vkd->ok && entry->vkd->vk.destroy_pipeline) {
            entry->vkd->vk.destroy_pipeline(entry->vkd->dev, entry->pipeline, NULL);
        }
        free(entry);
    }
}

gm_comp_pipe_entry_t *gm_comp_pipe_cache_lookup(gm_pipeline_mgr_t *mgr,
                                                const gm_comp_pipe_key_t *key) {
    if (!mgr || !mgr->comp_pso_cache_on || !key || key->spec_count > GM_COMP_PIPE_MAX_SPEC)
        return NULL;
    uint32_t h = gm_comp_pipe_key_hash(key);
    gm_fast_mutex_lock(&mgr->pso_cache_mu);
    gm_comp_pipe_entry_t *hit = NULL;
    for (uint32_t i = 0u; i < GM_COMP_PIPE_CACHE_CAP; ++i) {
        gm_comp_pipe_entry_t *e = mgr->comp_pipe_cache.slots[i];
        if (!e || e->hash != h) continue;
        if (gm_comp_pipe_key_eq(&e->key, key)) {
            e->lru = ++mgr->comp_pipe_cache.lru_seq;
            atomic_fetch_add_explicit(&e->refcnt, 1u, memory_order_acq_rel);
            mgr->comp_pipe_cache.hits++;
            hit = e;
            break;
        }
    }
    if (!hit) mgr->comp_pipe_cache.misses++;
    gm_fast_mutex_unlock(&mgr->pso_cache_mu);
    return hit;
}

gm_comp_pipe_entry_t *gm_comp_pipe_cache_insert_or_get(gm_pipeline_mgr_t *mgr,
                                                       const gm_comp_pipe_key_t *key,
                                                       VkPipeline pipe,
                                                       bool *out_inserted) {
    if (out_inserted) *out_inserted = false;
    if (!mgr || !mgr->comp_pso_cache_on || !key ||
        key->spec_count > GM_COMP_PIPE_MAX_SPEC || pipe == VK_NULL_HANDLE) {
        return NULL;
    }
    gm_comp_pipe_entry_t *fresh = (gm_comp_pipe_entry_t *)calloc(1u, sizeof(*fresh));
    if (!fresh) return NULL;
    uint32_t h = gm_comp_pipe_key_hash(key);
    fresh->key = *key;
    if (fresh->key.spec_count < GM_COMP_PIPE_MAX_SPEC) {
        memset(&fresh->key.spec_vals[fresh->key.spec_count], 0,
               (GM_COMP_PIPE_MAX_SPEC - fresh->key.spec_count) * sizeof(fresh->key.spec_vals[0]));
    }
    fresh->pipeline = pipe;
    fresh->vkd = mgr->vkd;
    atomic_init(&fresh->refcnt, 2u); /* 1 table ref + 1 caller ref */
    fresh->hash = h;

    gm_comp_pipe_entry_t *evicted = NULL;
    gm_fast_mutex_lock(&mgr->pso_cache_mu);
    uint32_t victim = 0u;
    bool found_empty = false;
    uint64_t best_lru = UINT64_MAX;
    for (uint32_t i = 0u; i < GM_COMP_PIPE_CACHE_CAP; ++i) {
        gm_comp_pipe_entry_t *e = mgr->comp_pipe_cache.slots[i];
        if (!e) {
            if (!found_empty) {
                victim = i;
                found_empty = true;
            }
            continue;
        }
        if (e->hash == h && gm_comp_pipe_key_eq(&e->key, key)) {
            e->lru = ++mgr->comp_pipe_cache.lru_seq;
            atomic_fetch_add_explicit(&e->refcnt, 1u, memory_order_acq_rel);
            mgr->comp_pipe_cache.hits++;
            gm_fast_mutex_unlock(&mgr->pso_cache_mu);
            free(fresh);
            if (out_inserted) *out_inserted = false;
            return e;
        }
        if (!found_empty && e->lru < best_lru) {
            best_lru = e->lru;
            victim = i;
        }
    }
    evicted = mgr->comp_pipe_cache.slots[victim];
    fresh->lru = ++mgr->comp_pipe_cache.lru_seq;
    mgr->comp_pipe_cache.slots[victim] = fresh;
    if (!evicted) mgr->comp_pipe_cache.count++;
    else mgr->comp_pipe_cache.evictions++;
    gm_fast_mutex_unlock(&mgr->pso_cache_mu);

    if (evicted) gm_comp_pipe_entry_release(evicted, true);
    if (out_inserted) *out_inserted = true;
    return fresh;
}

void *gm_render_pso_cache_lookup_retained(gm_pipeline_mgr_t *mgr,
                                          const garnet_render_pso_key_t *key,
                                          void (*retain_fn)(void *)) {
    if (!mgr || !mgr->render_pso_cache_on || !key) return NULL;
    gm_fast_mutex_lock(&mgr->pso_cache_mu);
    void *hit = garnet_render_pso_cache_get(&mgr->render_lru, key);
    if (hit) {
        if (retain_fn) retain_fn(hit);
        mgr->render_pso_hits++;
    } else {
        mgr->render_pso_misses++;
    }
    gm_fast_mutex_unlock(&mgr->pso_cache_mu);
    return hit;
}

void *gm_render_pso_cache_lookup(gm_pipeline_mgr_t *mgr, const garnet_render_pso_key_t *key) {
    return gm_render_pso_cache_lookup_retained(mgr, key, NULL);
}

void *gm_render_pso_cache_insert(gm_pipeline_mgr_t *mgr, const garnet_render_pso_key_t *key, void *val) {
    if (!mgr || !mgr->render_pso_cache_on || !key || !val) return NULL;
    gm_fast_mutex_lock(&mgr->pso_cache_mu);
    void *evicted = NULL;
    garnet_render_pso_cache_put(&mgr->render_lru, key, val, &evicted);
    gm_fast_mutex_unlock(&mgr->pso_cache_mu);
    return evicted;
}

bool gm_render_pso_cache_admit(const gm_pipeline_mgr_t *mgr,
                               bool is_render_fallback, bool is_tess, bool is_icb,
                               bool has_vft, bool has_rt) {
    if (!mgr || !mgr->render_pso_cache_on) return false;
    if (is_render_fallback || is_tess || is_icb || has_vft || has_rt) return false;
    return true;
}

bool gm_comp_pso_cache_admit(const gm_pipeline_mgr_t *mgr,
                             bool wants_reflection, bool is_icb, bool has_vft, bool is_rt) {
    if (!mgr || !mgr->comp_pso_cache_on) return false;
    /* Labeled compute pipelines (CoreML, Skia, ANGLE) ARE cached; exclude only special variants. */
    if (wants_reflection || is_icb || has_vft || is_rt) return false;
    return true;
}

VkResult gm_pipeline_merge_grba_cache(gm_pipeline_mgr_t *mgr, const void *blob, size_t len) {
    if (!mgr || !mgr->vkd || !mgr->vkd->ok || !blob || len < 12u) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (memcmp(blob, "GRBA", 4u) != 0) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (mgr->vkd->pc == VK_NULL_HANDLE || !mgr->vkd->vk.create_pipeline_cache ||
        !mgr->vkd->vk.merge_pipeline_caches || !mgr->vkd->vk.destroy_pipeline_cache) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    VkPipelineCacheCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = len - 12u,
        .pInitialData = (const uint8_t *)blob + 12u,
    };
    VkPipelineCache tmp = VK_NULL_HANDLE;
    VkResult r = mgr->vkd->vk.create_pipeline_cache(mgr->vkd->dev, &ci, NULL, &tmp);
    if (r != VK_SUCCESS) return r;
    r = mgr->vkd->vk.merge_pipeline_caches(mgr->vkd->dev, mgr->vkd->pc, 1u, &tmp);
    mgr->vkd->vk.destroy_pipeline_cache(mgr->vkd->dev, tmp, NULL);
    if (r == VK_SUCCESS) mgr->grba_merges++;
    return r;
}

VkResult gm_render_pso_try_fast_or_placeholder(gm_pipeline_mgr_t *mgr,
                                               const VkGraphicsPipelineCreateInfo *ci,
                                               VkPipeline placeholder,
                                               gm_render_pso_fast_t *pso_out,
                                               bool *needs_bg_compile_out) {
    if (needs_bg_compile_out) *needs_bg_compile_out = false;
    if (!mgr || !mgr->vkd || !ci || !pso_out || !mgr->vkd->vk.create_graphics_pipelines)
        return VK_ERROR_INITIALIZATION_FAILED;

    if (mgr->app_async_pso_on && mgr->vkd->feats.pipeline_cache_control &&
        placeholder != VK_NULL_HANDLE) {
        VkGraphicsPipelineCreateInfo fast_ci = *ci;
        fast_ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        VkPipeline pipe = VK_NULL_HANDLE;
        VkResult r = mgr->vkd->vk.create_graphics_pipelines(
            mgr->vkd->dev, mgr->vkd->pc, 1u, &fast_ci, NULL, &pipe);
        if (r == VK_SUCCESS && pipe != VK_NULL_HANDLE) {
            atomic_store_explicit(&pso_out->vk_pipeline, (uintptr_t)pipe, memory_order_release);
            pso_out->async_pending = false;
            mgr->async_fast_hits++;
            return VK_SUCCESS;
        }
        if (r == VK_PIPELINE_COMPILE_REQUIRED) {
            pso_out->placeholder = placeholder;
            atomic_store_explicit(&pso_out->vk_pipeline, (uintptr_t)placeholder, memory_order_release);
            pso_out->async_pending = true;
            mgr->async_placeholders_installed++;
            if (needs_bg_compile_out) *needs_bg_compile_out = true;
            return VK_PIPELINE_COMPILE_REQUIRED;
        }
        return r;
    }

    /* Synchronous compilation path. */
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = mgr->vkd->vk.create_graphics_pipelines(
        mgr->vkd->dev, mgr->vkd->pc, 1u, ci, NULL, &pipe);
    if (r == VK_SUCCESS && pipe != VK_NULL_HANDLE) {
        atomic_store_explicit(&pso_out->vk_pipeline, (uintptr_t)pipe, memory_order_release);
        pso_out->async_pending = false;
    }
    return r;
}

void gm_render_pso_publish_async(gm_render_pso_fast_t *pso, VkPipeline real_pipe) {
    if (!pso || real_pipe == VK_NULL_HANDLE) return;
    atomic_store_explicit(&pso->vk_pipeline, (uintptr_t)real_pipe, memory_order_release);
    pso->async_pending = false;
}

uint32_t gm_pipeline_ws_prewarm_variants(const gm_pipeline_mgr_t *mgr,
                                         uint32_t *out_color_fmts,
                                         uint32_t *out_depth_fmts,
                                         uint32_t max_variants) {
    if (!mgr || !mgr->prewarm_enabled || !out_color_fmts || !out_depth_fmts) return 0u;
    static const uint32_t k_colors[] = { 80u /* BGRA8 */, 115u /* RGBA16F */, 94u /* BGR10A2 */ };
    static const uint32_t k_depths[] = { 0u, 252u /* Depth32Float */ };
    uint32_t n = 0u;
    for (size_t c = 0u; c < 3u && n < max_variants; ++c) {
        for (size_t d = 0u; d < 2u && n < max_variants; ++d) {
            out_color_fmts[n] = k_colors[c];
            out_depth_fmts[n] = k_depths[d];
            n++;
        }
    }
    return n;
}

/* ---- CoreML / MPS / MPSGraph WMMA Recognizer & Dispatch Hook ---- */

static bool gm_parse_gemm_suffix(const char *s, bool *trans_a, bool *trans_b, bool *aligned) {
    *trans_a = false;
    *trans_b = false;
    *aligned = false;
    if (strstr(s, "NT") != NULL) { *trans_a = false; *trans_b = true; }
    else if (strstr(s, "TN") != NULL) { *trans_a = true; *trans_b = false; }
    else if (strstr(s, "TT") != NULL) { *trans_a = true; *trans_b = true; }
    else if (strstr(s, "NN") != NULL) { *trans_a = false; *trans_b = false; }
    else return false;
    *aligned = (strstr(s, "unaligned") == NULL);
    return true;
}

bool gm_wmma_classify_kernel(const char *fn_name,
                             const rdna4x_v4_bind_plan_t *plan,
                             const uint32_t *spv_words,
                             size_t spv_word_count,
                             gm_wmma_kernel_meta_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!fn_name || !fn_name[0]) return false;

    /* 1. Apple MPSMatrixMultiplication / MPSNDArrayMatrixMultiplication / CoreML GEMM kernels. */
    bool is_f16      = strstr(fn_name, "f16MatrixMultiply") != NULL ||
                       (strstr(fn_name, "NDArrayMatrixMultiply") != NULL &&
                        (strstr(fn_name, "fp16") != NULL || strstr(fn_name, "f16") != NULL));
    bool is_f1632    = strstr(fn_name, "f1632MatrixMultiply") != NULL;
    bool is_bf16     = strstr(fn_name, "bf16MatrixMultiply") != NULL ||
                       (strstr(fn_name, "NDArrayMatrixMultiply") != NULL && strstr(fn_name, "bf16") != NULL);
    bool is_fp8_e4m3 = (strstr(fn_name, "MatrixMultiply") != NULL ||
                        strstr(fn_name, "MatrixMultiplication") != NULL) &&
                       (strstr(fn_name, "fp8e4m3") != NULL || strstr(fn_name, "f8e4m3") != NULL);
    bool is_fp8_e5m2 = (strstr(fn_name, "MatrixMultiply") != NULL ||
                        strstr(fn_name, "MatrixMultiplication") != NULL) &&
                       (strstr(fn_name, "fp8e5m2") != NULL || strstr(fn_name, "f8e5m2") != NULL);
    bool is_i8       = strstr(fn_name, "i8MatrixMultiply") != NULL;
    bool is_f32      = (strstr(fn_name, "f32MatrixMultiply") != NULL) ||
                       (strncmp(fn_name, "MatrixMultiply", 14u) == 0);
    if (is_f16 || is_f1632 || is_bf16 || is_fp8_e4m3 || is_fp8_e5m2 || is_i8 || is_f32) {
        if (!gm_parse_gemm_suffix(fn_name, &out->trans_a, &out->trans_b, &out->aligned))
            return false;
        /* Verify 5-buffer binding contract (0=A, 1=B, 2=C, 3=D, 4=params) when plan is provided. */
        if (plan) {
            uint32_t mask = 0u;
            for (uint32_t i = 0u; i < plan->nset0; ++i) {
                if (plan->set0[i].source_kind == RDNA4X_V4_SET0_SRC_BUFFER &&
                    plan->set0[i].slot_index < 31u) {
                    mask |= (1u << plan->set0[i].slot_index);
                }
            }
            const uint32_t req = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4);
            if ((mask & req) != req) return false;
        }
        if (is_fp8_e4m3) out->op_kind = GM_WMMA_OP_GEMM_FP8_E4M3;
        else if (is_fp8_e5m2) out->op_kind = GM_WMMA_OP_GEMM_FP8_E5M2;
        else if (is_f1632) out->op_kind = GM_WMMA_OP_GEMM_F1632;
        else if (is_bf16) out->op_kind = GM_WMMA_OP_GEMM_BF16;
        else if (is_f16) out->op_kind = GM_WMMA_OP_GEMM_FP16;
        else if (is_i8) out->op_kind = GM_WMMA_OP_GEMM_INT8;
        else out->op_kind = GM_WMMA_OP_GEMM_FP32;
        out->eligible = true;
        return true;
    }

    /* 2. CoreML / MPSGraph NCHW Conv2D / Winograd kernels (FP16 and FP32). */
    if (strstr(fn_name, "ndArrayConvolution2DAMD_NCHW") != NULL ||
        strstr(fn_name, "ndArrayWinogradAMD_NCHW") != NULL ||
        strstr(fn_name, "MPSGraphConvolution2D_NCHW") != NULL) {
        bool is_f16_nchw = (strstr(fn_name, "half") != NULL || strstr(fn_name, "HALF") != NULL ||
                            strstr(fn_name, "f16") != NULL || strstr(fn_name, "F16") != NULL ||
                            strstr(fn_name, "fp16") != NULL || strstr(fn_name, "FP16") != NULL);
        if (!is_f16_nchw && spv_words && spv_word_count >= 5u && spv_words[0] == 0x07230203u) {
            for (size_t pos = 5u; pos < spv_word_count;) {
                uint32_t wc = spv_words[pos] >> 16u;
                uint32_t op = spv_words[pos] & 0xffffu;
                if (wc == 0u || pos + wc > spv_word_count) break;
                if (op == 22u && wc >= 3u && spv_words[pos + 2u] == 16u) {
                    is_f16_nchw = true;
                    break;
                }
                pos += wc;
            }
        }
        out->op_kind = is_f16_nchw ? GM_WMMA_OP_CONV_NCHW_FP16 : GM_WMMA_OP_CONV_NCHW_FP32;
        out->eligible = true;
        return true;
    }

    /* 3. MPSGraph NHWC Conv2D (`AMDConvolution::ndArrayConvolution2DAMD_NHWC`). */
    if (strcmp(fn_name, GARNET_MPS_WMMA_KERNEL_NAME) == 0) {
        if (plan && spv_words && spv_word_count >= 5u) {
            if (garnet_mps_wmma_match_spv(fn_name, plan, spv_words, spv_word_count, &out->conv_info)) {
                out->op_kind = GM_WMMA_OP_CONV_NHWC_FP32;
                out->eligible = true;
                return true;
            }
        }
        /* FP16 NHWC Conv2D variant (has Float16 in SPIR-V). */
        if (spv_words && spv_word_count >= 5u && spv_words[0] == 0x07230203u) {
            for (size_t pos = 5u; pos < spv_word_count;) {
                uint32_t wc = spv_words[pos] >> 16u;
                uint32_t op = spv_words[pos] & 0xffffu;
                if (wc == 0u || pos + wc > spv_word_count) break;
                if (op == 22u && wc >= 3u && spv_words[pos + 2u] == 16u) {
                    out->op_kind = GM_WMMA_OP_CONV_NHWC_FP16;
                    out->eligible = true;
                    return true;
                }
                pos += wc;
            }
        }
    }
    return false;
}

bool gm_wmma_plan_dispatch(const gm_pipeline_mgr_t *mgr,
                           const gm_wmma_kernel_meta_t *kmeta,
                           const gm_wmma_dispatch_req_t *req,
                           gm_wmma_dispatch_plan_t *plan_out) {
    if (!mgr || !kmeta || !kmeta->eligible || !req || !plan_out) return false;
    memset(plan_out, 0, sizeof(*plan_out));

    /* Permanently disabled in WindowServer (M4EX06) or when kill-switch GARNET_MPS_WMMA=0. */
    if (mgr->wmma_policy.is_ws || !mgr->wmma_policy.enabled) return false;
    if (!mgr->vkd || !mgr->vkd->ok) return false;
    if (!mgr->vkd->feats.cooperative_matrix || !mgr->vkd->feats.subgroup_size_control ||
        !mgr->vkd->feats.compute_full_subgroups || !mgr->vkd->feats.push_descriptor) {
        return false;
    }

    /* Fail closed on read-only output buffer. */
    if (req->d_read_only) return false;

    if (gm_wmma_op_is_gemm(kmeta->op_kind)) {
        if ((kmeta->op_kind == GM_WMMA_OP_GEMM_FP8_E4M3 || kmeta->op_kind == GM_WMMA_OP_GEMM_FP8_E5M2) &&
            !mgr->vkd->feats.shader_float8) {
            return false;
        }
        if (!req->params_ptr || req->params_len < sizeof(gm_mps_gemm_params_t)) return false;
        if (!req->ids[0] || !req->ids[1] || !req->ids[3]) return false;
        /* Non-overlapping output D != A, B. */
        if (req->ids[3] == req->ids[0] || req->ids[3] == req->ids[1]) return false;

        gm_mps_gemm_params_t p;
        memcpy(&p, req->params_ptr, sizeof(p));
        /* Strict profitability & alignment contract: M, N, K >= 16. */
        if (p.result_rows < 16u || p.result_cols < 16u || p.inner_dim < 16u) return false;
        if (p.result_rows > 65536u || p.result_cols > 65536u || p.inner_dim > 65536u) return false;

        uint32_t elem_in = (kmeta->op_kind == GM_WMMA_OP_GEMM_INT8 ||
                            kmeta->op_kind == GM_WMMA_OP_GEMM_FP8_E4M3 ||
                            kmeta->op_kind == GM_WMMA_OP_GEMM_FP8_E5M2) ? 1u
                         : (kmeta->op_kind == GM_WMMA_OP_GEMM_FP32) ? 4u : 2u;
        uint32_t elem_out = (kmeta->op_kind == GM_WMMA_OP_GEMM_FP16) ? 2u : 4u;
        uint32_t min_lda = (kmeta->trans_a ? p.result_rows : p.inner_dim) * elem_in;
        uint32_t min_ldb = (kmeta->trans_b ? p.inner_dim : p.result_cols) * elem_in;
        uint32_t min_ldd = p.result_cols * elem_out;
        if (p.lda_bytes < min_lda || p.ldb_bytes < min_ldb || p.ldd_bytes < min_ldd) return false;
        if ((p.lda_bytes % elem_in) != 0u || (p.ldb_bytes % elem_in) != 0u ||
            (p.ldd_bytes % elem_out) != 0u) return false;

        uint32_t batch = req->batch ? req->batch : 1u;
        if (batch > 1u && (req->batch_stride_a == 0ull || req->batch_stride_b == 0ull ||
                           req->batch_stride_d == 0ull)) {
            return false; /* Fail-closed if batch > 1 without valid batch strides. */
        }

        plan_out->op_kind = kmeta->op_kind;
        plan_out->fp32_mode = (kmeta->op_kind == GM_WMMA_OP_GEMM_FP32)
            ? mgr->wmma_policy.fp32_mode : GM_FP32_MODE_EXACT;
        plan_out->use_bdirect = (kmeta->op_kind != GM_WMMA_OP_GEMM_FP32) ||
                                (mgr->wmma_policy.fp32_mode != GM_FP32_MODE_EXACT);
        plan_out->m = p.result_rows;
        plan_out->n = p.result_cols;
        plan_out->k = p.inner_dim;
        plan_out->alpha = p.alpha;
        plan_out->beta = p.beta;
        plan_out->grid_x = (p.result_cols + 127u) / 128u;
        plan_out->grid_y = (p.result_rows + 127u) / 128u;
        plan_out->grid_z = batch;
        return true;
    }

    if (kmeta->op_kind == GM_WMMA_OP_CONV_NHWC_FP16 ||
        kmeta->op_kind == GM_WMMA_OP_CONV_NCHW_FP16) {
        if (!req->ids[0] || !req->ids[1] || !req->ids[2]) return false;
        if (req->ids[2] == req->ids[0] || req->ids[2] == req->ids[1]) return false;
        uint32_t batch = req->batch ? req->batch : 1u;
        plan_out->op_kind = kmeta->op_kind;
        plan_out->use_bdirect = true;
        plan_out->grid_x = req->grid[0] ? req->grid[0] : 1u;
        plan_out->grid_y = req->grid[1] ? req->grid[1] : 1u;
        plan_out->grid_z = batch;
        return true;
    }

    if (kmeta->op_kind == GM_WMMA_OP_CONV_NHWC_FP32 ||
        kmeta->op_kind == GM_WMMA_OP_CONV_NCHW_FP32) {
        if (mgr->wmma_policy.conv_fp32_mode == GARNET_MPS_WMMA_OFF) return false;
        plan_out->op_kind = kmeta->op_kind;
        plan_out->fp32_mode = (mgr->wmma_policy.conv_fp32_mode == GARNET_MPS_WMMA_FP32_SPLIT)
            ? GM_FP32_MODE_BF16SPLIT : GM_FP32_MODE_FP16;
        plan_out->use_bdirect = true;
        plan_out->grid_x = req->grid[0] ? req->grid[0] : 1u;
        plan_out->grid_y = req->grid[1] ? req->grid[1] : 1u;
        plan_out->grid_z = req->batch ? req->batch : 1u;
        return true;
    }
    return false;
}

bool gm_wmma_dispatch_hook(gm_pipeline_mgr_t *mgr,
                           const gm_compute_pso_fast_t *pso,
                           const gm_wmma_dispatch_req_t *req,
                           VkCommandBuffer cmd,
                           VkPipeline wmma_pipe,
                           VkPipelineLayout wmma_layout,
                           gm_wmma_dispatch_plan_t *plan_out) {
    if (!mgr || !pso || !req || cmd == VK_NULL_HANDLE ||
        wmma_pipe == VK_NULL_HANDLE || wmma_layout == VK_NULL_HANDLE) {
        if (mgr) mgr->wmma_fallbacks++;
        return false;
    }
    gm_wmma_dispatch_plan_t local_plan;
    if (!gm_wmma_plan_dispatch(mgr, &pso->wmma, req, &local_plan)) {
        mgr->wmma_fallbacks++;
        return false;
    }
    if (!mgr->vkd->vk.cmd_bind_pipeline || !mgr->vkd->vk.cmd_push_descriptor_set ||
        !mgr->vkd->vk.cmd_push_constants || !mgr->vkd->vk.cmd_dispatch) {
        mgr->wmma_fallbacks++;
        return false;
    }

    VkDescriptorBufferInfo dbi[5];
    VkWriteDescriptorSet writes[5];
    uint32_t nbufs = gm_wmma_op_is_gemm(local_plan.op_kind) ? 4u : 3u;
    for (uint32_t i = 0u; i < nbufs; ++i) {
        dbi[i] = (VkDescriptorBufferInfo){
            .buffer = req->bufs[i],
            .offset = req->offsets[i],
            .range  = req->lengths[i] ? req->lengths[i] : VK_WHOLE_SIZE,
        };
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = i,
            .descriptorCount = 1u,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &dbi[i],
        };
    }

    mgr->vkd->vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, wmma_pipe);
    mgr->vkd->vk.cmd_push_descriptor_set(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                         wmma_layout, 0u, nbufs, writes);
    mgr->vkd->vk.cmd_push_constants(cmd, wmma_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                                    0u, (uint32_t)sizeof(local_plan), &local_plan);
    mgr->vkd->vk.cmd_dispatch(cmd, local_plan.grid_x, local_plan.grid_y, local_plan.grid_z);

    if (plan_out) *plan_out = local_plan;
    mgr->wmma_dispatches++;
    return true;
}
