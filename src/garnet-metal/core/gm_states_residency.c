/*
 * gm_states_residency.c - Implementation of hardware sampler deduplication,
 * budget accounting, depth-stencil Vulkan state conversion, and residency snapshots.
 */
#include "gm_states_residency.h"

#include <math.h>

static VkSamplerAddressMode gm_vk_addr_mode(uint8_t m) {
    switch (m) {
    case 0u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 1u: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    case 2u: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 3u: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; /* ClampToZero */
    case 5u: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; /* ClampToBorderColor */
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

static VkBorderColor gm_vk_border_color(uint8_t border, bool is_integer,
                                        bool custom_border, bool can_custom) {
    if (custom_border) {
        if (can_custom) {
            return is_integer ? VK_BORDER_COLOR_INT_CUSTOM_EXT
                              : VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        }
        return is_integer ? VK_BORDER_COLOR_INT_TRANSPARENT_BLACK
                          : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    if (border == 0u) {
        return is_integer ? VK_BORDER_COLOR_INT_TRANSPARENT_BLACK
                          : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    if (border == 1u) {
        return is_integer ? VK_BORDER_COLOR_INT_OPAQUE_BLACK
                          : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    }
    return is_integer ? VK_BORDER_COLOR_INT_OPAQUE_WHITE
                      : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
}

void gm_sampler_mgr_init(gm_sampler_mgr_t *mgr, gm_vk_device_t *vkd, uint32_t max_budget) {
    if (!mgr) return;
    memset(mgr, 0, sizeof(*mgr));
    mgr->vkd = vkd;
    mgr->max_budget = max_budget ? max_budget : 4096u;
    gm_mutex_init(&mgr->sampler_mu, GM_LOCK_RANK_CACHE, "sampler_mu");
}

void gm_sampler_mgr_destroy(gm_sampler_mgr_t *mgr) {
    if (!mgr) return;
    gm_mutex_lock(&mgr->sampler_mu);
    for (uint32_t i = 0u; i < GM_SAMPLER_CACHE_CAP; ++i) {
        if (mgr->entries[i].occupied && mgr->entries[i].vk_sampler != VK_NULL_HANDLE) {
            if (mgr->vkd && mgr->vkd->vk.destroy_sampler)
                mgr->vkd->vk.destroy_sampler(mgr->vkd->dev, mgr->entries[i].vk_sampler, NULL);
        }
    }
    memset(mgr->entries, 0, sizeof(mgr->entries));
    mgr->actual_count = 0u;
    gm_mutex_unlock(&mgr->sampler_mu);
    gm_mutex_destroy(&mgr->sampler_mu);
}

bool gm_sampler_key_valid(const gm_sampler_key_t *k) {
    if (!k) return false;
    if (isnan(k->lod_min_clamp) || isnan(k->lod_max_clamp)) return false;
    if (k->lod_min_clamp < 0.0f || k->lod_max_clamp < k->lod_min_clamp) return false;
    if (k->max_anisotropy == 0u || k->max_anisotropy > 16u) return false;
    if (k->min_filter > 1u || k->mag_filter > 1u || k->mip_filter > 2u) return false;
    return true;
}

bool gm_sampler_lod_clamp_bias_is_noop(const gm_sampler_key_t *k,
                                       float lod_min, float lod_max, float mip_lod_bias) {
    if (!k) return false;
    if (isnan(lod_min) || isnan(lod_max) || isnan(mip_lod_bias)) return false;
    const bool norm = (k->normalized_coords != 0u);
    const float eff_bias = norm ? mip_lod_bias : 0.0f;
    const float cur_bias = norm ? k->mip_lod_bias : 0.0f;
    if (eff_bias != cur_bias) return false;
    if (k->mip_filter == 0u || !norm) return true;
    if (lod_min < 0.0f || lod_max < lod_min) return false;
    const float eff_req_max = (lod_max > 1000.0f) ? 1000.0f : lod_max;
    const float eff_cur_max = (k->lod_max_clamp > 1000.0f) ? 1000.0f : k->lod_max_clamp;
    return lod_min == k->lod_min_clamp && eff_req_max == eff_cur_max;
}

bool gm_sampler_lod_clamp_is_noop(const gm_sampler_key_t *k, float lod_min, float lod_max) {
    return gm_sampler_lod_clamp_bias_is_noop(k, lod_min, lod_max, k ? k->mip_lod_bias : 0.0f);
}

VkSamplerCreateInfo gm_sampler_fallback_ci(void) {
    return (VkSamplerCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .mipLodBias = 0.0f,
        .anisotropyEnable = VK_FALSE,
        .maxAnisotropy = 1.0f,
        .compareEnable = VK_FALSE,
        .compareOp = VK_COMPARE_OP_NEVER,
        .minLod = 0.0f,
        .maxLod = 0.0f,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
        .unnormalizedCoordinates = VK_FALSE,
    };
}

static bool gm_sampler_key_eq(const gm_sampler_key_t *a, const gm_sampler_key_t *b) {
    return a->min_filter == b->min_filter &&
           a->mag_filter == b->mag_filter &&
           a->mip_filter == b->mip_filter &&
           a->s_addr == b->s_addr &&
           a->t_addr == b->t_addr &&
           a->r_addr == b->r_addr &&
           a->border_color == b->border_color &&
           a->normalized_coords == b->normalized_coords &&
           a->compare_func == b->compare_func &&
           a->max_anisotropy == b->max_anisotropy &&
           a->is_compare_variant == b->is_compare_variant &&
           a->is_integer_variant == b->is_integer_variant &&
           a->reduction_mode == b->reduction_mode &&
           a->is_vk_ci == b->is_vk_ci &&
           a->custom_border == b->custom_border &&
           a->force_seams_cubemap == b->force_seams_cubemap &&
           a->lod_min_clamp == b->lod_min_clamp &&
           a->lod_max_clamp == b->lod_max_clamp &&
           a->mip_lod_bias == b->mip_lod_bias &&
           memcmp(a->custom_border_color, b->custom_border_color,
                  sizeof(a->custom_border_color)) == 0;
}

static VkResult gm_sampler_acquire_with_ci(gm_sampler_mgr_t *mgr, const gm_sampler_key_t *k,
                                           const VkSamplerCreateInfo *sci, VkSampler *out) {
    if (out) *out = VK_NULL_HANDLE;
    if (!mgr || !mgr->vkd || !k || !sci || !out)
        return VK_ERROR_INITIALIZATION_FAILED;

    gm_mutex_lock(&mgr->sampler_mu);
    int empty = -1;
    for (uint32_t i = 0u; i < GM_SAMPLER_CACHE_CAP; ++i) {
        if (!mgr->entries[i].occupied) {
            if (empty < 0) empty = (int)i;
            continue;
        }
        if (gm_sampler_key_eq(&mgr->entries[i].key, k)) {
            mgr->entries[i].refcnt++;
            *out = mgr->entries[i].vk_sampler;
            gm_mutex_unlock(&mgr->sampler_mu);
            return VK_SUCCESS;
        }
    }
    uint32_t committed = mgr->actual_count + mgr->reserved_count - mgr->reserved_actual;
    if (empty < 0 || committed >= mgr->max_budget) {
        gm_mutex_unlock(&mgr->sampler_mu);
        return VK_ERROR_TOO_MANY_OBJECTS;
    }

    VkSampler smp = VK_NULL_HANDLE;
    VkResult r = mgr->vkd->vk.create_sampler
        ? mgr->vkd->vk.create_sampler(mgr->vkd->dev, sci, NULL, &smp)
        : VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) {
        gm_mutex_unlock(&mgr->sampler_mu);
        return r;
    }

    mgr->entries[empty] = (gm_sampler_entry_t){
        .key = *k,
        .vk_sampler = smp,
        .refcnt = 1u,
        .occupied = true,
    };
    mgr->actual_count++;
    *out = smp;
    gm_mutex_unlock(&mgr->sampler_mu);
    return VK_SUCCESS;
}

VkResult gm_sampler_acquire(gm_sampler_mgr_t *mgr, const gm_sampler_key_t *k, VkSampler *out) {
    if (out) *out = VK_NULL_HANDLE;
    if (!mgr || !mgr->vkd || !gm_sampler_key_valid(k) || !out)
        return VK_ERROR_INITIALIZATION_FAILED;

    const bool is_int = (k->is_integer_variant != 0u);
    const bool unnorm = (!is_int && k->normalized_coords == 0u);
    const bool no_mip = (k->mip_filter == 0u || unnorm);
    const float clamped_max_lod = no_mip ? 0.0f
        : (k->lod_max_clamp > 1000.0f ? 1000.0f : k->lod_max_clamp);
    const bool allow_aniso = (!is_int && !unnorm && k->max_anisotropy > 1u);
    const bool allow_cmp = (!is_int && !unnorm && k->is_compare_variant != 0u);

    const bool can_custom =
        mgr->vkd->feats.custom_border_colors && mgr->vkd->feats.custom_border_color_without_format;
    const bool want_custom = (k->custom_border != 0u || k->border_color == 3u);
    const bool use_custom = want_custom && can_custom;

    VkSamplerCustomBorderColorCreateInfoEXT cbci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT,
        .format = VK_FORMAT_UNDEFINED,
    };
    if (use_custom) {
        memcpy(cbci.customBorderColor.uint32, k->custom_border_color,
               sizeof(cbci.customBorderColor.uint32));
    }

    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = use_custom ? &cbci : NULL,
        .magFilter = is_int ? VK_FILTER_NEAREST
                            : (k->mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST),
        .minFilter = is_int ? VK_FILTER_NEAREST
                            : (k->min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST),
        .mipmapMode = (is_int || unnorm) ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                                         : ((k->mip_filter == 2u) ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                                  : VK_SAMPLER_MIPMAP_MODE_NEAREST),
        .addressModeU = gm_vk_addr_mode(k->s_addr),
        .addressModeV = gm_vk_addr_mode(k->t_addr),
        .addressModeW = gm_vk_addr_mode(k->r_addr),
        .mipLodBias = unnorm ? 0.0f : k->mip_lod_bias,
        .anisotropyEnable = allow_aniso ? VK_TRUE : VK_FALSE,
        .maxAnisotropy = allow_aniso ? (float)k->max_anisotropy : 1.0f,
        .compareEnable = allow_cmp ? VK_TRUE : VK_FALSE,
        .compareOp = allow_cmp ? gm_depth_compare_op(k->compare_func) : VK_COMPARE_OP_NEVER,
        .minLod = no_mip ? 0.0f : k->lod_min_clamp,
        .maxLod = clamped_max_lod,
        .borderColor = gm_vk_border_color(k->border_color, is_int, want_custom, can_custom),
        .unnormalizedCoordinates = unnorm ? VK_TRUE : VK_FALSE,
    };
    return gm_sampler_acquire_with_ci(mgr, k, &sci, out);
}

VkResult gm_sampler_acquire_ci(gm_sampler_mgr_t *mgr, const VkSamplerCreateInfo *ci, VkSampler *out) {
    if (out) *out = VK_NULL_HANDLE;
    if (!mgr || !mgr->vkd || !ci || !out)
        return VK_ERROR_INITIALIZATION_FAILED;
    gm_sampler_key_t k;
    memset(&k, 0, sizeof(k));
    k.min_filter = (uint8_t)ci->minFilter;
    k.mag_filter = (uint8_t)ci->magFilter;
    k.mip_filter = (uint8_t)ci->mipmapMode;
    k.s_addr = (uint8_t)ci->addressModeU;
    k.t_addr = (uint8_t)ci->addressModeV;
    k.r_addr = (uint8_t)ci->addressModeW;
    k.border_color = (uint8_t)ci->borderColor;
    k.normalized_coords = ci->unnormalizedCoordinates ? 0u : 1u;
    k.compare_func = (uint8_t)ci->compareOp;
    k.max_anisotropy = ci->anisotropyEnable
        ? (uint8_t)(ci->maxAnisotropy > 16.0f ? 16u : (ci->maxAnisotropy < 1.0f ? 1u : (uint32_t)ci->maxAnisotropy))
        : 1u;
    k.is_compare_variant = ci->compareEnable ? 1u : 0u;
    k.is_vk_ci = 1u;
    k.lod_min_clamp = ci->minLod;
    k.lod_max_clamp = ci->maxLod;
    k.mip_lod_bias = ci->mipLodBias;
    for (const VkBaseInStructure *n = (const VkBaseInStructure *)ci->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO) {
            const VkSamplerReductionModeCreateInfo *rm = (const VkSamplerReductionModeCreateInfo *)n;
            k.reduction_mode = (uint8_t)rm->reductionMode;
        } else if (n->sType == VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT) {
            const VkSamplerCustomBorderColorCreateInfoEXT *cbc =
                (const VkSamplerCustomBorderColorCreateInfoEXT *)n;
            k.custom_border = 1u;
            memcpy(k.custom_border_color, cbc->customBorderColor.uint32,
                   sizeof(k.custom_border_color));
        }
    }
    return gm_sampler_acquire_with_ci(mgr, &k, ci, out);
}

void gm_sampler_release(gm_sampler_mgr_t *mgr, VkSampler sampler) {
    if (!mgr || sampler == VK_NULL_HANDLE) return;
    gm_mutex_lock(&mgr->sampler_mu);
    for (uint32_t i = 0u; i < GM_SAMPLER_CACHE_CAP; ++i) {
        if (mgr->entries[i].occupied && mgr->entries[i].vk_sampler == sampler) {
            if (mgr->entries[i].refcnt > 0u) mgr->entries[i].refcnt--;
            if (mgr->entries[i].refcnt == 0u) {
                if (mgr->vkd && mgr->vkd->vk.destroy_sampler)
                    mgr->vkd->vk.destroy_sampler(mgr->vkd->dev, sampler, NULL);
                memset(&mgr->entries[i], 0, sizeof(mgr->entries[i]));
                if (mgr->actual_count > 0u) mgr->actual_count--;
            }
            break;
        }
    }
    gm_mutex_unlock(&mgr->sampler_mu);
}

static VkStencilOpState gm_build_stencil_face(const gm_stencil_desc_t *d) {
    VkStencilOpState s;
    memset(&s, 0, sizeof(s));
    if (!d) {
        s.failOp = VK_STENCIL_OP_KEEP;
        s.passOp = VK_STENCIL_OP_KEEP;
        s.depthFailOp = VK_STENCIL_OP_KEEP;
        s.compareOp = VK_COMPARE_OP_ALWAYS;
        return s;
    }
    s.failOp      = gm_stencil_op(d->stencil_fail_op);
    s.passOp      = gm_stencil_op(d->depth_stencil_pass_op);
    s.depthFailOp = gm_stencil_op(d->depth_fail_op);
    s.compareOp   = gm_depth_compare_op(d->compare_fn);
    s.compareMask = d->read_mask;
    s.writeMask   = d->write_mask;
    return s;
}

void gm_depth_stencil_build(uint32_t depth_compare_fn, bool depth_write,
                            const gm_stencil_desc_t *front,
                            const gm_stencil_desc_t *back,
                            gm_depth_stencil_state_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->depth_compare_op   = gm_depth_compare_op(depth_compare_fn);
    out->depth_write_enable = depth_write;
    out->depth_test_enable  = depth_write || (out->depth_compare_op != VK_COMPARE_OP_ALWAYS);
    out->stencil_test_enable = (front != NULL || back != NULL);
    out->front = gm_build_stencil_face(front);
    out->back  = gm_build_stencil_face(back);
}

static bool gm_stencil_op_reads_existing(VkStencilOp op) {
    return op == VK_STENCIL_OP_INVERT ||
           op == VK_STENCIL_OP_INCREMENT_AND_CLAMP ||
           op == VK_STENCIL_OP_DECREMENT_AND_CLAMP ||
           op == VK_STENCIL_OP_INCREMENT_AND_WRAP ||
           op == VK_STENCIL_OP_DECREMENT_AND_WRAP;
}

static bool gm_stencil_face_reads(const VkStencilOpState *f) {
    if (!f) return false;
    if (f->compareOp != VK_COMPARE_OP_ALWAYS && f->compareOp != VK_COMPARE_OP_NEVER &&
        f->compareMask != 0u) {
        return true;
    }
    if (f->writeMask != 0u &&
        (gm_stencil_op_reads_existing(f->failOp) ||
         gm_stencil_op_reads_existing(f->passOp) ||
         gm_stencil_op_reads_existing(f->depthFailOp))) {
        return true;
    }
    return false;
}

static bool gm_stencil_face_writes(const VkStencilOpState *f) {
    if (!f || f->writeMask == 0u) return false;
    return f->failOp != VK_STENCIL_OP_KEEP ||
           f->passOp != VK_STENCIL_OP_KEEP ||
           f->depthFailOp != VK_STENCIL_OP_KEEP;
}

bool gm_depth_stencil_reads_depth(const gm_depth_stencil_state_t *st) {
    if (!st) return false;
    return st->depth_compare_op != VK_COMPARE_OP_ALWAYS &&
           st->depth_compare_op != VK_COMPARE_OP_NEVER;
}

bool gm_depth_stencil_writes_depth(const gm_depth_stencil_state_t *st) {
    if (!st) return false;
    return st->depth_write_enable;
}

bool gm_depth_stencil_reads_stencil(const gm_depth_stencil_state_t *st) {
    if (!st || !st->stencil_test_enable) return false;
    return gm_stencil_face_reads(&st->front) || gm_stencil_face_reads(&st->back);
}

bool gm_depth_stencil_writes_stencil(const gm_depth_stencil_state_t *st) {
    if (!st || !st->stencil_test_enable) return false;
    return gm_stencil_face_writes(&st->front) || gm_stencil_face_writes(&st->back);
}

void gm_residency_init(gm_residency_snapshot_t *rs) {
    if (rs) memset(rs, 0, sizeof(*rs));
}

void gm_residency_destroy(gm_residency_snapshot_t *rs) {
    if (!rs) return;
    free(rs->allocations);
    free(rs->kinds);
    free(rs->non_async_textures);
    free(rs->heaps);
    memset(rs, 0, sizeof(*rs));
}

static bool gm_residency_side_push_unique(uintptr_t **arr, uint32_t *count, uint32_t *cap, uintptr_t id) {
    if (*count == *cap) {
        uint32_t nc = *cap ? (*cap * 2u) : 8u;
        uintptr_t *na = (uintptr_t *)realloc(*arr, nc * sizeof(*na));
        if (!na) return false;
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*count)++] = id;
    return true;
}

static bool gm_residency_side_push(uintptr_t **arr, uint32_t *count, uint32_t *cap, uintptr_t id) {
    for (uint32_t i = 0u; i < *count; ++i) {
        if ((*arr)[i] == id) return true;
    }
    return gm_residency_side_push_unique(arr, count, cap, id);
}

static void gm_residency_side_remove(uintptr_t *arr, uint32_t *count, uintptr_t id) {
    for (uint32_t i = 0u; i < *count; ++i) {
        if (arr[i] == id) {
            arr[i] = arr[*count - 1u];
            (*count)--;
            return;
        }
    }
}

bool gm_residency_reserve(gm_residency_snapshot_t *rs, uint32_t capacity) {
    if (!rs) return false;
    if (capacity <= rs->cap) return true;
    uintptr_t *na = (uintptr_t *)realloc(rs->allocations, capacity * sizeof(*na));
    if (!na) return false;
    rs->allocations = na;
    uint8_t *nk = (uint8_t *)realloc(rs->kinds, capacity * sizeof(*nk));
    if (!nk) return false;
    rs->kinds = nk;
    rs->cap = capacity;
    return true;
}

static bool gm_residency_append_entry(gm_residency_snapshot_t *rs, uintptr_t alloc_id,
                                      gm_res_alloc_kind_t kind, bool unique) {
    if (rs->count == rs->cap) {
        uint32_t nc = rs->cap ? rs->cap * 2u : 16u;
        if (!gm_residency_reserve(rs, nc)) return false;
    }
    if (kind == GM_RES_KIND_TEXTURE_NON_ASYNC) {
        bool ok = unique
            ? gm_residency_side_push_unique(&rs->non_async_textures, &rs->non_async_tex_count,
                                            &rs->non_async_tex_cap, alloc_id)
            : gm_residency_side_push(&rs->non_async_textures, &rs->non_async_tex_count,
                                     &rs->non_async_tex_cap, alloc_id);
        if (!ok) return false;
        rs->has_non_async_textures = true;
    } else if (kind == GM_RES_KIND_HEAP) {
        bool ok = unique
            ? gm_residency_side_push_unique(&rs->heaps, &rs->heap_count, &rs->heap_cap, alloc_id)
            : gm_residency_side_push(&rs->heaps, &rs->heap_count, &rs->heap_cap, alloc_id);
        if (!ok) return false;
        rs->has_heaps = true;
    } else if (kind == GM_RES_KIND_BUFFER) {
        rs->buffer_count++;
    }
    rs->allocations[rs->count] = alloc_id;
    rs->kinds[rs->count] = (uint8_t)kind;
    rs->count++;
    rs->generation++;
    return true;
}

bool gm_residency_add_typed(gm_residency_snapshot_t *rs, uintptr_t alloc_id, gm_res_alloc_kind_t kind) {
    if (!rs || !alloc_id) return false;
    for (uint32_t i = 0u; i < rs->count; ++i) {
        if (rs->allocations[i] == alloc_id) return true;
    }
    return gm_residency_append_entry(rs, alloc_id, kind, false);
}

bool gm_residency_add_typed_unique(gm_residency_snapshot_t *rs, uintptr_t alloc_id, gm_res_alloc_kind_t kind) {
    if (!rs || !alloc_id) return false;
    return gm_residency_append_entry(rs, alloc_id, kind, true);
}

bool gm_residency_remove(gm_residency_snapshot_t *rs, uintptr_t alloc_id) {
    if (!rs || !alloc_id) return false;
    for (uint32_t i = 0u; i < rs->count; ++i) {
        if (rs->allocations[i] == alloc_id) {
            gm_res_alloc_kind_t k = (gm_res_alloc_kind_t)rs->kinds[i];
            if (k == GM_RES_KIND_TEXTURE_NON_ASYNC) {
                gm_residency_side_remove(rs->non_async_textures, &rs->non_async_tex_count, alloc_id);
                rs->has_non_async_textures = (rs->non_async_tex_count > 0u);
            } else if (k == GM_RES_KIND_HEAP) {
                gm_residency_side_remove(rs->heaps, &rs->heap_count, alloc_id);
                rs->has_heaps = (rs->heap_count > 0u);
            } else if (k == GM_RES_KIND_BUFFER && rs->buffer_count > 0u) {
                rs->buffer_count--;
            }
            rs->allocations[i] = rs->allocations[rs->count - 1u];
            rs->kinds[i] = rs->kinds[rs->count - 1u];
            rs->count--;
            rs->generation++;
            return true;
        }
    }
    return false;
}

bool gm_residency_needs_per_dispatch_scan(const gm_residency_snapshot_t *rs) {
    if (!rs) return false;
    return rs->has_non_async_textures || rs->has_heaps;
}

bool gm_residency_needs_per_dispatch_scan_ex(const gm_residency_snapshot_t *rs,
                                             bool any_heap_has_textures) {
    if (!rs) return false;
    return rs->has_non_async_textures || (rs->has_heaps && any_heap_has_textures);
}

bool gm_residency_list_needs_per_dispatch_scan(const gm_residency_snapshot_t *const *sets,
                                               uint32_t set_count) {
    if (!sets || set_count == 0u) return false;
    for (uint32_t i = 0u; i < set_count; ++i) {
        if (gm_residency_needs_per_dispatch_scan(sets[i]))
            return true;
    }
    return false;
}

void gm_residency_attach_to_cb(const gm_residency_snapshot_t *rs, gm_cb_state_t *cb) {
    if (!rs || !cb || rs->count == 0u) return;
    /* Residency sets can expose BDA buffers outside per-CB touch lists: require a
     * global Managed drain before submit while keeping the CB PM4-eligible. */
    gm_cb_mark_global_managed_drain(cb);
}
