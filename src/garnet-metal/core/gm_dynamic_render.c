/*
 * gm_dynamic_render.c - VK_KHR_dynamic_rendering, VK_KHR_unified_image_layouts,
 * VK_KHR_dynamic_rendering_local_read, and MTLStorageModeMemoryless implementation.
 *
 * SPDX-License-Identifier: MIT
 */
#include "gm_dynamic_render.h"

static pthread_once_t g_dr_env_once = PTHREAD_ONCE_INIT;
static bool           g_dr_disabled_cached = false;
static bool           g_dr_unified_disabled_cached = false;
static bool           g_dr_unified_no_cached = false;

static void gm_dr_init_env_once(void) {
    const char *v = getenv("GARNET_DYNAMIC_RENDERING");
    g_dr_disabled_cached = (v && strcmp(v, "0") == 0);
    v = getenv("GARNET_UNIFIED_LAYOUT");
    g_dr_unified_disabled_cached = (v && strcmp(v, "0") == 0);
    v = getenv("GARNET_NO_UNIFIED_LAYOUT");
    g_dr_unified_no_cached = (v && strcmp(v, "1") == 0);
}

static bool gm_dr_env_disabled(const gm_vk_device_t *vkd, const char *key) {
    if (vkd && vkd->plat.getenv_fn) {
        const char *v = vkd->plat.getenv_fn(vkd->plat.ctx, key);
        return v && strcmp(v, "0") == 0;
    }
    pthread_once(&g_dr_env_once, gm_dr_init_env_once);
    if (strcmp(key, "GARNET_DYNAMIC_RENDERING") == 0) return g_dr_disabled_cached;
    if (strcmp(key, "GARNET_UNIFIED_LAYOUT") == 0) return g_dr_unified_disabled_cached;
    const char *v = getenv(key);
    return v && strcmp(v, "0") == 0;
}

static bool gm_dr_env_eq1(const gm_vk_device_t *vkd, const char *key) {
    if (vkd && vkd->plat.getenv_fn) {
        const char *v = vkd->plat.getenv_fn(vkd->plat.ctx, key);
        return v && strcmp(v, "1") == 0;
    }
    pthread_once(&g_dr_env_once, gm_dr_init_env_once);
    if (strcmp(key, "GARNET_NO_UNIFIED_LAYOUT") == 0) return g_dr_unified_no_cached;
    const char *v = getenv(key);
    return v && strcmp(v, "1") == 0;
}

bool gm_dr_is_enabled(const gm_vk_device_t *vkd) {
    if (!vkd || !vkd->ok || vkd->is_ws) return false;
    if (!vkd->feats.dynamic_rendering) return false;
    if (!vkd->vk.cmd_begin_rendering || !vkd->vk.cmd_end_rendering) return false;
    if (gm_dr_env_disabled(vkd, "GARNET_DYNAMIC_RENDERING")) return false;
    return true;
}

bool gm_dr_unified_layouts_enabled(const gm_vk_device_t *vkd) {
    if (!vkd || !vkd->ok) return false;
    if (vkd->is_ws) return false;
    if (!vkd->feats.unified_image_layouts) return false;
    if (gm_dr_env_disabled(vkd, "GARNET_UNIFIED_LAYOUT") ||
        gm_dr_env_eq1(vkd, "GARNET_NO_UNIFIED_LAYOUT")) return false;
    return true;
}

bool gm_dr_local_read_enabled(const gm_vk_device_t *vkd) {
    if (!gm_dr_is_enabled(vkd)) return false;
    if (!vkd->feats.dynamic_rendering_local_read) return false;
    if (!vkd->vk.cmd_set_rendering_attachment_locations ||
        !vkd->vk.cmd_set_rendering_input_attachment_indices) {
        return false;
    }
    return true;
}

static VkAttachmentLoadOp gm_dr_load_op(gm_mtl_load_action_t act,
                                        bool memoryless,
                                        uint32_t *pruned_loads) {
    if (memoryless && act == GM_MTL_LOAD_LOAD) {
        if (pruned_loads) (*pruned_loads)++;
        return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
    switch (act) {
    case GM_MTL_LOAD_LOAD:      return VK_ATTACHMENT_LOAD_OP_LOAD;
    case GM_MTL_LOAD_CLEAR:     return VK_ATTACHMENT_LOAD_OP_CLEAR;
    case GM_MTL_LOAD_DONT_CARE:
    default:                    return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
}

static VkAttachmentStoreOp gm_dr_store_op(gm_mtl_store_action_t act,
                                          bool memoryless,
                                          bool *wants_resolve,
                                          uint32_t *pruned_stores) {
    if (wants_resolve) *wants_resolve = false;
    switch (act) {
    case GM_MTL_STORE_STORE:
    case GM_MTL_STORE_UNKNOWN:
    case GM_MTL_STORE_CUSTOM_SAMPLE_DEPTH:
        if (memoryless) {
            if (pruned_stores) (*pruned_stores)++;
            return VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }
        return VK_ATTACHMENT_STORE_OP_STORE;
    case GM_MTL_STORE_MS_RESOLVE:
        if (wants_resolve) *wants_resolve = true;
        if (pruned_stores) (*pruned_stores)++;
        return VK_ATTACHMENT_STORE_OP_DONT_CARE;
    case GM_MTL_STORE_STORE_AND_MS_RESOLVE:
        if (wants_resolve) *wants_resolve = true;
        if (memoryless) {
            if (pruned_stores) (*pruned_stores)++;
            return VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }
        return VK_ATTACHMENT_STORE_OP_STORE;
    case GM_MTL_STORE_DONT_CARE:
    default:
        if (pruned_stores) (*pruned_stores)++;
        return VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
}

static VkResolveModeFlagBits gm_dr_depth_resolve_mode(gm_mtl_ms_depth_resolve_filter_t f) {
    switch (f) {
    case GM_MTL_DEPTH_RESOLVE_MIN:     return VK_RESOLVE_MODE_MIN_BIT;
    case GM_MTL_DEPTH_RESOLVE_MAX:     return VK_RESOLVE_MODE_MAX_BIT;
    case GM_MTL_DEPTH_RESOLVE_SAMPLE0:
    default:                           return VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    }
}

void gm_dr_bind_info_ptrs(gm_dr_built_pass_t *built) {
    if (!built) return;
    built->rendering_info.colorAttachmentCount = built->color_count;
    built->rendering_info.pColorAttachments = built->color_count ? built->color_atts : NULL;
    built->rendering_info.pDepthAttachment = built->has_depth ? &built->depth_att : NULL;
    built->rendering_info.pStencilAttachment = built->has_stencil ? &built->stencil_att : NULL;
}

bool gm_dr_build_rendering_info(const gm_vk_device_t *vkd,
                                const gm_dr_pass_desc_t *desc,
                                gm_dr_built_pass_t *out) {
    if (!desc || !out) return false;
    memset(out, 0, sizeof(*out));

    if (desc->render_area.extent.width == 0u || desc->render_area.extent.height == 0u)
        return false;
    if (desc->color_count > GM_DR_MAX_COLOR_ATTACHMENTS)
        return false;

    const bool unified = gm_dr_unified_layouts_enabled(vkd);
    out->unified_layout_used = unified;
    out->color_count = desc->color_count;

    const VkImageLayout color_layout = gm_dr_target_layout(unified, GM_LAYOUT_USE_COLOR_ATT);
    const VkImageLayout ds_rw_layout = gm_dr_target_layout(unified, GM_LAYOUT_USE_DEPTH_STENCIL);
    const VkImageLayout ds_ro_layout = gm_dr_target_layout(unified, GM_LAYOUT_USE_DEPTH_STENCIL_RO);

    for (uint32_t i = 0u; i < desc->color_count; ++i) {
        const gm_dr_color_att_desc_t *c = &desc->color[i];
        VkRenderingAttachmentInfo *dst = &out->color_atts[i];
        dst->sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        dst->pNext = NULL;

        if (c->view == VK_NULL_HANDLE) {
            dst->imageView = VK_NULL_HANDLE;
            dst->imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            dst->resolveMode = VK_RESOLVE_MODE_NONE;
            dst->resolveImageView = VK_NULL_HANDLE;
            dst->resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            dst->loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            dst->storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            continue;
        }

        if (c->is_read_only &&
            (c->store_action == GM_MTL_STORE_STORE ||
             c->store_action == GM_MTL_STORE_STORE_AND_MS_RESOLVE)) {
            return false;
        }

        bool wants_resolve = false;
        dst->imageView = c->view;
        dst->imageLayout = color_layout;
        dst->loadOp = gm_dr_load_op(c->load_action, c->memoryless, &out->pruned_load_count);
        dst->storeOp = gm_dr_store_op(c->store_action, c->memoryless, &wants_resolve,
                                      &out->pruned_store_count);
        dst->clearValue.color = c->clear_color;

        if (wants_resolve) {
            if (c->resolve_view == VK_NULL_HANDLE || c->sample_count <= 1u)
                return false;
            dst->resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            dst->resolveImageView = c->resolve_view;
            dst->resolveImageLayout = color_layout;
            out->resolve_count++;
        } else {
            dst->resolveMode = VK_RESOLVE_MODE_NONE;
            dst->resolveImageView = VK_NULL_HANDLE;
            dst->resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        }
        out->active_color_count++;
    }

    if (desc->depth.view != VK_NULL_HANDLE) {
        const gm_dr_depth_att_desc_t *d = &desc->depth;
        if (d->is_read_only &&
            (d->store_action == GM_MTL_STORE_STORE ||
             d->store_action == GM_MTL_STORE_STORE_AND_MS_RESOLVE)) {
            return false;
        }

        bool wants_resolve = false;
        out->has_depth = true;
        out->depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        out->depth_att.pNext = NULL;
        out->depth_att.imageView = d->view;
        out->depth_att.imageLayout = d->is_read_only ? ds_ro_layout : ds_rw_layout;
        out->depth_att.loadOp = gm_dr_load_op(d->load_action, d->memoryless, &out->pruned_load_count);
        out->depth_att.storeOp = gm_dr_store_op(d->store_action, d->memoryless, &wants_resolve,
                                                &out->pruned_store_count);
        out->depth_att.clearValue.depthStencil.depth = d->clear_depth;
        out->depth_att.clearValue.depthStencil.stencil = 0u;

        if (wants_resolve) {
            if (d->resolve_view == VK_NULL_HANDLE || d->sample_count <= 1u)
                return false;
            out->depth_att.resolveMode = gm_dr_depth_resolve_mode(d->resolve_filter);
            out->depth_att.resolveImageView = d->resolve_view;
            out->depth_att.resolveImageLayout = ds_rw_layout;
            out->resolve_count++;
        } else {
            out->depth_att.resolveMode = VK_RESOLVE_MODE_NONE;
            out->depth_att.resolveImageView = VK_NULL_HANDLE;
            out->depth_att.resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        }
    }

    if (desc->stencil.view != VK_NULL_HANDLE) {
        const gm_dr_stencil_att_desc_t *s = &desc->stencil;
        if (s->is_read_only &&
            (s->store_action == GM_MTL_STORE_STORE ||
             s->store_action == GM_MTL_STORE_STORE_AND_MS_RESOLVE)) {
            return false;
        }

        bool wants_resolve = false;
        out->has_stencil = true;
        out->stencil_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        out->stencil_att.pNext = NULL;
        out->stencil_att.imageView = s->view;
        out->stencil_att.imageLayout = s->is_read_only ? ds_ro_layout : ds_rw_layout;
        out->stencil_att.loadOp = gm_dr_load_op(s->load_action, s->memoryless, &out->pruned_load_count);
        out->stencil_att.storeOp = gm_dr_store_op(s->store_action, s->memoryless, &wants_resolve,
                                                  &out->pruned_store_count);
        out->stencil_att.clearValue.depthStencil.depth = 0.0f;
        out->stencil_att.clearValue.depthStencil.stencil = s->clear_stencil;

        if (wants_resolve) {
            if (s->resolve_view == VK_NULL_HANDLE || s->sample_count <= 1u)
                return false;
            out->stencil_att.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            out->stencil_att.resolveImageView = s->resolve_view;
            out->stencil_att.resolveImageLayout = ds_rw_layout;
            out->resolve_count++;
        } else {
            out->stencil_att.resolveMode = VK_RESOLVE_MODE_NONE;
            out->stencil_att.resolveImageView = VK_NULL_HANDLE;
            out->stencil_att.resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        }
    }

    out->rendering_info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    out->rendering_info.pNext = NULL;
    out->rendering_info.flags = desc->rendering_flags;
    out->rendering_info.renderArea = desc->render_area;
    out->rendering_info.layerCount = desc->layer_count ? desc->layer_count : 1u;
    out->rendering_info.viewMask = desc->view_mask;
    gm_dr_bind_info_ptrs(out);
    return true;
}

bool gm_dr_begin(const gm_vk_device_t *vkd, VkCommandBuffer cmd, gm_dr_built_pass_t *built) {
    if (!gm_dr_is_enabled(vkd) || cmd == VK_NULL_HANDLE || !built) return false;
    gm_dr_bind_info_ptrs(built);
    vkd->vk.cmd_begin_rendering(cmd, &built->rendering_info);
    return true;
}

bool gm_dr_end(const gm_vk_device_t *vkd, VkCommandBuffer cmd) {
    if (!gm_dr_is_enabled(vkd) || cmd == VK_NULL_HANDLE) return false;
    vkd->vk.cmd_end_rendering(cmd);
    return true;
}

/* ---- Unified VK_IMAGE_LAYOUT_GENERAL State Machine ---- */

VkImageLayout gm_dr_target_layout(bool unified_enabled, gm_layout_use_t use) {
    if (use == GM_LAYOUT_USE_UNDEFINED) return VK_IMAGE_LAYOUT_UNDEFINED;
    if (use == GM_LAYOUT_USE_PRESENT)   return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    if (unified_enabled)                return VK_IMAGE_LAYOUT_GENERAL;

    switch (use) {
    case GM_LAYOUT_USE_COLOR_ATT:        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    case GM_LAYOUT_USE_DEPTH_STENCIL:    return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    case GM_LAYOUT_USE_DEPTH_STENCIL_RO: return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    case GM_LAYOUT_USE_SHADER_READ:      return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case GM_LAYOUT_USE_STORAGE:          return VK_IMAGE_LAYOUT_GENERAL;
    case GM_LAYOUT_USE_TRANSFER_SRC:     return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case GM_LAYOUT_USE_TRANSFER_DST:     return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    default:                             return VK_IMAGE_LAYOUT_GENERAL;
    }
}

static void gm_dr_stage_access_for_use(gm_layout_use_t use,
                                       VkPipelineStageFlags2 *stage,
                                       VkAccessFlags2 *access,
                                       bool *is_write) {
    switch (use) {
    case GM_LAYOUT_USE_COLOR_ATT:
        *stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        *access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        *is_write = true;
        break;
    case GM_LAYOUT_USE_DEPTH_STENCIL:
        *stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                 VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        *access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                  VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        *is_write = true;
        break;
    case GM_LAYOUT_USE_DEPTH_STENCIL_RO:
        *stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                 VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        *access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        *is_write = false;
        break;
    case GM_LAYOUT_USE_SHADER_READ:
        *stage = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        *access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        *is_write = false;
        break;
    case GM_LAYOUT_USE_STORAGE:
        *stage = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        *access = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        *is_write = true;
        break;
    case GM_LAYOUT_USE_TRANSFER_SRC:
        *stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        *access = VK_ACCESS_2_TRANSFER_READ_BIT;
        *is_write = false;
        break;
    case GM_LAYOUT_USE_TRANSFER_DST:
        *stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        *access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        *is_write = true;
        break;
    case GM_LAYOUT_USE_HOST_WRITE:
        *stage = VK_PIPELINE_STAGE_2_HOST_BIT;
        *access = VK_ACCESS_2_HOST_WRITE_BIT;
        *is_write = true;
        break;
    case GM_LAYOUT_USE_PRESENT:
        *stage = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        *access = 0u;
        *is_write = false;
        break;
    case GM_LAYOUT_USE_UNDEFINED:
    default:
        *stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        *access = 0u;
        *is_write = false;
        break;
    }
}

void gm_dr_tracker_init(gm_image_layout_tracker_t *tr,
                        VkImage image,
                        VkImageAspectFlags aspect_mask,
                        bool unified_enabled) {
    if (!tr) return;
    memset(tr, 0, sizeof(*tr));
    tr->image = image;
    tr->aspect_mask = aspect_mask ? aspect_mask : VK_IMAGE_ASPECT_COLOR_BIT;
    tr->current_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    tr->last_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    tr->last_access = 0u;
    tr->last_use = GM_LAYOUT_USE_UNDEFINED;
    tr->unified_enabled = unified_enabled;
}

void gm_dr_tracker_note_use(gm_image_layout_tracker_t *tr,
                            VkImageLayout current_layout,
                            gm_layout_use_t use) {
    if (!tr) return;
    VkPipelineStageFlags2 st = 0u;
    VkAccessFlags2 acc = 0u;
    bool is_w = false;
    gm_dr_stage_access_for_use(use, &st, &acc, &is_w);
    tr->current_layout = current_layout;
    tr->last_use = use;
    tr->last_stage = st;
    tr->last_access = acc;
}

bool gm_dr_needs_memory_barrier(const gm_image_layout_tracker_t *tr,
                                gm_layout_use_t next_use) {
    if (!tr) return false;
    const VkImageLayout target = gm_dr_target_layout(tr->unified_enabled, next_use);
    VkPipelineStageFlags2 dst_stage = 0u, prev_stage = 0u;
    VkAccessFlags2 dst_access = 0u, prev_access = 0u;
    bool dst_write = false, prev_write = false;
    gm_dr_stage_access_for_use(next_use, &dst_stage, &dst_access, &dst_write);
    gm_dr_stage_access_for_use(tr->last_use, &prev_stage, &prev_access, &prev_write);
    const bool layout_changed = (tr->current_layout != target);
    const bool hazard = prev_write || dst_write || (tr->current_layout == VK_IMAGE_LAYOUT_UNDEFINED);
    return layout_changed || hazard;
}

bool gm_dr_plan_layout_transition(gm_image_layout_tracker_t *tr,
                                  gm_layout_use_t next_use,
                                  bool force_exec_barrier,
                                  VkImageMemoryBarrier2 *out_barrier) {
    if (!tr || !out_barrier) return false;

    const VkImageLayout target = gm_dr_target_layout(tr->unified_enabled, next_use);
    VkPipelineStageFlags2 dst_stage = 0u;
    VkAccessFlags2 dst_access = 0u;
    bool dst_write = false;
    gm_dr_stage_access_for_use(next_use, &dst_stage, &dst_access, &dst_write);

    VkPipelineStageFlags2 prev_stage = 0u;
    VkAccessFlags2 prev_access = 0u;
    bool prev_write = false;
    gm_dr_stage_access_for_use(tr->last_use, &prev_stage, &prev_access, &prev_write);

    const bool layout_changed = (tr->current_layout != target);
    const bool hazard = prev_write || dst_write || (tr->current_layout == VK_IMAGE_LAYOUT_UNDEFINED);

    /* Read-after-read with identical layout (including unified GENERAL across shader/RO/transfer_src)
     * needs neither a layout transition nor an execution/memory barrier. */
    if (!layout_changed && !hazard && !force_exec_barrier) {
        tr->transitions_elided++;
        tr->last_use = next_use;
        tr->last_stage |= dst_stage;
        tr->last_access |= dst_access;
        return false;
    }

    VkPipelineStageFlags2 src_stage = tr->last_stage ? tr->last_stage : prev_stage;
    VkAccessFlags2 src_access = prev_write ? (tr->last_access ? tr->last_access : prev_access) : 0u;
    if (prev_write) {
        src_stage |= prev_stage;
        src_access |= prev_access;
    } else if (force_exec_barrier && tr->current_layout != VK_IMAGE_LAYOUT_UNDEFINED) {
        /* External write (e.g. host/render/compute) without an intervening tracker update:
         * flush all writers so CB/DB/DCC/L2/host writes are visible to dst_stage. */
        src_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
        src_access = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_WRITE_BIT;
    }

    memset(out_barrier, 0, sizeof(*out_barrier));
    out_barrier->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    out_barrier->pNext = NULL;
    out_barrier->srcStageMask = src_stage;
    out_barrier->srcAccessMask = src_access;
    out_barrier->dstStageMask = dst_stage;
    out_barrier->dstAccessMask = dst_access;
    out_barrier->oldLayout = tr->current_layout;
    out_barrier->newLayout = target;
    out_barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    out_barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    out_barrier->image = tr->image;
    out_barrier->subresourceRange = (VkImageSubresourceRange){
        .aspectMask = tr->aspect_mask,
        .baseMipLevel = 0u,
        .levelCount = VK_REMAINING_MIP_LEVELS,
        .baseArrayLayer = 0u,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };

    tr->current_layout = target;
    tr->last_stage = dst_stage;
    tr->last_access = dst_access;
    tr->last_use = next_use;
    tr->transitions_emitted++;
    return true;
}

bool gm_dr_requires_midpass_split(bool unified_enabled,
                                  gm_layout_use_t active_att_use,
                                  gm_layout_use_t next_use) {
    if (next_use == GM_LAYOUT_USE_PRESENT) return true;
    if (unified_enabled) {
        /* With VK_KHR_unified_image_layouts, GENERAL satisfies attachment, shader-read,
         * and local-read simultaneously without a mid-pass layout split. */
        return false;
    }
    return gm_dr_target_layout(false, active_att_use) != gm_dr_target_layout(false, next_use);
}

/* ---- VK_KHR_dynamic_rendering_local_read Mapping ---- */

void gm_dr_local_read_identity(gm_dr_local_read_map_t *map, uint32_t color_count) {
    if (!map) return;
    memset(map, 0, sizeof(*map));
    if (color_count > GM_DR_MAX_COLOR_ATTACHMENTS)
        color_count = GM_DR_MAX_COLOR_ATTACHMENTS;
    map->color_count = color_count;
    for (uint32_t i = 0u; i < GM_DR_MAX_COLOR_ATTACHMENTS; ++i) {
        map->color_locations[i] = (i < color_count) ? i : GM_DR_ATTACHMENT_UNUSED;
        map->color_input_indices[i] = (i < color_count) ? i : GM_DR_ATTACHMENT_UNUSED;
    }
    map->depth_input_index = GM_DR_ATTACHMENT_UNUSED;
    map->stencil_input_index = GM_DR_ATTACHMENT_UNUSED;
    map->has_depth_input = false;
    map->has_stencil_input = false;
}

bool gm_dr_local_read_validate(const gm_dr_local_read_map_t *map) {
    if (!map || map->color_count > GM_DR_MAX_COLOR_ATTACHMENTS) return false;

    uint32_t loc_seen = 0u;
    uint32_t inp_seen = 0u;

    for (uint32_t i = 0u; i < map->color_count; ++i) {
        uint32_t loc = map->color_locations[i];
        if (loc != GM_DR_ATTACHMENT_UNUSED) {
            if (loc >= GM_DR_MAX_COLOR_ATTACHMENTS) return false;
            if (loc_seen & (1u << loc)) return false;
            loc_seen |= (1u << loc);
        }
        uint32_t inp = map->color_input_indices[i];
        if (inp != GM_DR_ATTACHMENT_UNUSED) {
            if (inp >= 32u) return false;
            if (inp_seen & (1u << inp)) return false;
            inp_seen |= (1u << inp);
        }
    }

    if (map->has_depth_input && map->depth_input_index != GM_DR_ATTACHMENT_UNUSED) {
        if (map->depth_input_index >= 32u) return false;
        if (inp_seen & (1u << map->depth_input_index)) return false;
        inp_seen |= (1u << map->depth_input_index);
    }

    if (map->has_stencil_input && map->stencil_input_index != GM_DR_ATTACHMENT_UNUSED) {
        if (map->stencil_input_index >= 32u) return false;
        if (inp_seen & (1u << map->stencil_input_index)) return false;
        inp_seen |= (1u << map->stencil_input_index);
    }

    return true;
}

bool gm_dr_cmd_apply_local_read(const gm_vk_device_t *vkd,
                                VkCommandBuffer cmd,
                                const gm_dr_local_read_map_t *map) {
    if (!gm_dr_local_read_enabled(vkd) || cmd == VK_NULL_HANDLE || !map) return false;
    if (!gm_dr_local_read_validate(map)) return false;

    VkRenderingAttachmentLocationInfoKHR loc_info = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR,
        .pNext = NULL,
        .colorAttachmentCount = map->color_count,
        .pColorAttachmentLocations = map->color_count ? map->color_locations : NULL,
    };

    uint32_t depth_idx = map->depth_input_index;
    uint32_t stencil_idx = map->stencil_input_index;
    VkRenderingInputAttachmentIndexInfoKHR inp_info = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR,
        .pNext = NULL,
        .colorAttachmentCount = map->color_count,
        .pColorAttachmentInputIndices = map->color_count ? map->color_input_indices : NULL,
        .pDepthInputAttachmentIndex = map->has_depth_input ? &depth_idx : NULL,
        .pStencilInputAttachmentIndex = map->has_stencil_input ? &stencil_idx : NULL,
    };

    vkd->vk.cmd_set_rendering_attachment_locations(cmd, &loc_info);
    vkd->vk.cmd_set_rendering_input_attachment_indices(cmd, &inp_info);
    return true;
}

/* ---- MTLStorageModeMemoryless Planning Helper ---- */

bool gm_memoryless_plan(const VkPhysicalDeviceMemoryProperties *mem_props,
                        const gm_memoryless_req_t *req,
                        gm_memoryless_plan_t *out) {
    if (!req || !out) return false;
    memset(out, 0, sizeof(*out));
    out->memory_type_index = -1;

    if (req->storage_mode != GM_MTL_STORAGE_MEMORYLESS) {
        out->valid = true;
        out->is_memoryless = false;
        out->uses_lazy_memory = false;
        out->effective_usage = req->requested_usage;
        out->required_mem_props = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        out->preferred_mem_props = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        if (mem_props && req->memory_type_bits) {
            out->memory_type_index = gm_vk_find_mem_type(
                mem_props, req->memory_type_bits,
                out->required_mem_props, out->preferred_mem_props, 0u);
        }
        return true;
    }

    /* Strip TRANSFER_SRC | TRANSFER_DST: memoryless attachments have no host/blit backing. */
    VkImageUsageFlags stripped =
        req->requested_usage & ~(VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    /* Ensure the right attachment bit is present (or requested).
     * Color memoryless MRTs (e.g. RenderBox coverage targets) may be read via
     * PushField::FetchedColor feedback loops when backed by real DEVICE_LOCAL VRAM;
     * Vulkan forbids combining TRANSIENT_ATTACHMENT_BIT with SAMPLED/FEEDBACK_LOOP. */
    const bool allow_fb_sample = req->allow_feedback_loop && !req->is_depth_stencil;
    const VkImageUsageFlags allowed_mask =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT |
        (req->allow_input_attachment ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0u) |
        (allow_fb_sample ? (VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) : 0u);

    if ((stripped & ~allowed_mask) != 0u) {
        out->valid = false;
        out->is_memoryless = true;
        out->reject_reason = "memoryless texture forbids non-transient usage (sampled/storage/host)";
        return false;
    }

    const VkImageUsageFlags att_bits =
        stripped & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    if (att_bits == 0u) {
        out->valid = false;
        out->is_memoryless = true;
        out->reject_reason = "memoryless texture requires color or depth/stencil attachment usage";
        return false;
    }
    if (req->is_depth_stencil && (stripped & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
        out->valid = false;
        out->is_memoryless = true;
        out->reject_reason = "depth/stencil memoryless texture cannot set COLOR_ATTACHMENT_BIT";
        return false;
    }

    const bool uses_fb_sample =
        (stripped & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT)) != 0u;
    out->is_memoryless = true;
    out->effective_usage = uses_fb_sample
        ? (stripped & ~(VkImageUsageFlags)VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)
        : (stripped | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
    out->required_mem_props = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    out->preferred_mem_props = uses_fb_sample
        ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
        : (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);

    if (mem_props) {
        if (req->memory_type_bits == 0u) {
            out->valid = false;
            out->reject_reason = "memory_type_bits is zero";
            return false;
        }
        int lazy_idx = uses_fb_sample ? -1 : gm_vk_find_mem_type(
            mem_props, req->memory_type_bits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT,
            VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (lazy_idx >= 0) {
            out->memory_type_index = lazy_idx;
            out->uses_lazy_memory = true;
        } else {
            int dev_idx = gm_vk_find_mem_type(
                mem_props, req->memory_type_bits,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            if (dev_idx < 0) {
                out->valid = false;
                out->reject_reason = "no DEVICE_LOCAL memory type matches memory_type_bits";
                return false;
            }
            out->memory_type_index = dev_idx;
            out->uses_lazy_memory = false;
        }
    }

    out->valid = true;
    return true;
}
