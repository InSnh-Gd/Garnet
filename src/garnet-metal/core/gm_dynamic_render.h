/*
 * gm_dynamic_render.h - VK_KHR_dynamic_rendering, VK_KHR_unified_image_layouts,
 * VK_KHR_dynamic_rendering_local_read, and MTLStorageModeMemoryless planning helpers.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef GARNET_METAL_CORE_GM_DYNAMIC_RENDER_H
#define GARNET_METAL_CORE_GM_DYNAMIC_RENDER_H

#include "gm_vk_device.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_DR_MAX_COLOR_ATTACHMENTS 8u
#define GM_DR_ATTACHMENT_UNUSED     VK_ATTACHMENT_UNUSED

/* Pure-C mirrors of Apple Metal render-pass load/store/resolve/storage enums. */
typedef enum {
    GM_MTL_LOAD_DONT_CARE = 0,
    GM_MTL_LOAD_LOAD      = 1,
    GM_MTL_LOAD_CLEAR     = 2,
} gm_mtl_load_action_t;

typedef enum {
    GM_MTL_STORE_DONT_CARE               = 0,
    GM_MTL_STORE_STORE                   = 1,
    GM_MTL_STORE_MS_RESOLVE              = 2,
    GM_MTL_STORE_STORE_AND_MS_RESOLVE    = 3,
    GM_MTL_STORE_UNKNOWN                 = 4,
    GM_MTL_STORE_CUSTOM_SAMPLE_DEPTH     = 5,
} gm_mtl_store_action_t;

typedef enum {
    GM_MTL_DEPTH_RESOLVE_SAMPLE0 = 0,
    GM_MTL_DEPTH_RESOLVE_MIN     = 1,
    GM_MTL_DEPTH_RESOLVE_MAX     = 2,
} gm_mtl_ms_depth_resolve_filter_t;

typedef enum {
    GM_MTL_STORAGE_SHARED     = 0,
    GM_MTL_STORAGE_MANAGED    = 1,
    GM_MTL_STORAGE_PRIVATE    = 2,
    GM_MTL_STORAGE_MEMORYLESS = 3,
} gm_mtl_storage_mode_t;

/* Attachment descriptors translated directly into VkRenderingAttachmentInfo. */
typedef struct {
    VkImageView           view;
    VkImageView           resolve_view;
    VkFormat              format;
    uint32_t              sample_count;
    gm_mtl_load_action_t  load_action;
    gm_mtl_store_action_t store_action;
    VkClearColorValue     clear_color;
    bool                  memoryless;
    bool                  is_read_only;
} gm_dr_color_att_desc_t;

typedef struct {
    VkImageView                      view;
    VkImageView                      resolve_view;
    VkFormat                         format;
    uint32_t                         sample_count;
    gm_mtl_load_action_t             load_action;
    gm_mtl_store_action_t            store_action;
    gm_mtl_ms_depth_resolve_filter_t resolve_filter;
    float                            clear_depth;
    bool                             memoryless;
    bool                             is_read_only;
} gm_dr_depth_att_desc_t;

typedef struct {
    VkImageView           view;
    VkImageView           resolve_view;
    VkFormat              format;
    uint32_t              sample_count;
    gm_mtl_load_action_t  load_action;
    gm_mtl_store_action_t store_action;
    uint32_t              clear_stencil;
    bool                  memoryless;
    bool                  is_read_only;
} gm_dr_stencil_att_desc_t;

typedef struct {
    VkRect2D                 render_area;
    uint32_t                 layer_count;
    uint32_t                 view_mask;
    VkRenderingFlags         rendering_flags;
    uint32_t                 color_count;
    gm_dr_color_att_desc_t   color[GM_DR_MAX_COLOR_ATTACHMENTS];
    gm_dr_depth_att_desc_t   depth;
    gm_dr_stencil_att_desc_t stencil;
} gm_dr_pass_desc_t;

/* Self-contained VkRenderingInfo bundle (zero VkRenderPass / VkFramebuffer creation). */
typedef struct {
    VkRenderingAttachmentInfo color_atts[GM_DR_MAX_COLOR_ATTACHMENTS];
    VkRenderingAttachmentInfo depth_att;
    VkRenderingAttachmentInfo stencil_att;
    VkRenderingInfo           rendering_info;
    uint32_t                  color_count;
    uint32_t                  active_color_count;
    uint32_t                  pruned_store_count;
    uint32_t                  pruned_load_count;
    uint32_t                  resolve_count;
    bool                      has_depth;
    bool                      has_stencil;
    bool                      unified_layout_used;
} gm_dr_built_pass_t;

/* Unified VK_IMAGE_LAYOUT_GENERAL image usage state machine. */
typedef enum {
    GM_LAYOUT_USE_UNDEFINED       = 0,
    GM_LAYOUT_USE_COLOR_ATT       = 1,
    GM_LAYOUT_USE_DEPTH_STENCIL   = 2,
    GM_LAYOUT_USE_DEPTH_STENCIL_RO = 3,
    GM_LAYOUT_USE_SHADER_READ     = 4,
    GM_LAYOUT_USE_STORAGE         = 5,
    GM_LAYOUT_USE_TRANSFER_SRC    = 6,
    GM_LAYOUT_USE_TRANSFER_DST    = 7,
    GM_LAYOUT_USE_PRESENT         = 8,
    GM_LAYOUT_USE_HOST_WRITE      = 9,
} gm_layout_use_t;

typedef struct {
    VkImage               image;
    VkImageAspectFlags    aspect_mask;
    VkImageLayout         current_layout;
    VkPipelineStageFlags2 last_stage;
    VkAccessFlags2        last_access;
    gm_layout_use_t       last_use;
    bool                  unified_enabled;
    uint32_t              transitions_emitted;
    uint32_t              transitions_elided;
} gm_image_layout_tracker_t;

/* In-pass local-read attachment mapping (VK_KHR_dynamic_rendering_local_read). */
typedef struct {
    uint32_t color_count;
    uint32_t color_locations[GM_DR_MAX_COLOR_ATTACHMENTS];
    uint32_t color_input_indices[GM_DR_MAX_COLOR_ATTACHMENTS];
    uint32_t depth_input_index;
    uint32_t stencil_input_index;
    bool     has_depth_input;
    bool     has_stencil_input;
} gm_dr_local_read_map_t;

/* MTLStorageModeMemoryless planning request and result. */
typedef struct {
    gm_mtl_storage_mode_t storage_mode;
    VkImageUsageFlags     requested_usage;
    uint32_t              memory_type_bits;
    uint32_t              sample_count;
    bool                  is_depth_stencil;
    bool                  allow_input_attachment;
    bool                  allow_feedback_loop;
} gm_memoryless_req_t;

typedef struct {
    bool                  valid;
    bool                  is_memoryless;
    bool                  uses_lazy_memory;
    VkImageUsageFlags     effective_usage;
    VkMemoryPropertyFlags required_mem_props;
    VkMemoryPropertyFlags preferred_mem_props;
    int                   memory_type_index;
    const char           *reject_reason;
} gm_memoryless_plan_t;

/* Capability and runtime kill-switch queries (fail closed). */
bool gm_dr_is_enabled(const gm_vk_device_t *vkd);
bool gm_dr_unified_layouts_enabled(const gm_vk_device_t *vkd);
bool gm_dr_local_read_enabled(const gm_vk_device_t *vkd);

/* Translate Metal render pass descriptor into VkRenderingInfo (zero VkRenderPass). */
bool gm_dr_build_rendering_info(const gm_vk_device_t *vkd,
                                const gm_dr_pass_desc_t *desc,
                                gm_dr_built_pass_t *out);

/* Re-bind internal pointers inside gm_dr_built_pass_t after struct copy. */
void gm_dr_bind_info_ptrs(gm_dr_built_pass_t *built);

/* Emit vkCmdBeginRendering / vkCmdEndRendering (fail-closed if disabled). */
bool gm_dr_begin(const gm_vk_device_t *vkd, VkCommandBuffer cmd, gm_dr_built_pass_t *built);
bool gm_dr_end(const gm_vk_device_t *vkd, VkCommandBuffer cmd);

/* Unified layout state machine (eliminates ping-pong barriers and mid-pass splits). */
VkImageLayout gm_dr_target_layout(bool unified_enabled, gm_layout_use_t use);
void gm_dr_tracker_init(gm_image_layout_tracker_t *tr,
                        VkImage image,
                        VkImageAspectFlags aspect_mask,
                        bool unified_enabled);
void gm_dr_tracker_note_use(gm_image_layout_tracker_t *tr,
                            VkImageLayout current_layout,
                            gm_layout_use_t use);
bool gm_dr_needs_memory_barrier(const gm_image_layout_tracker_t *tr,
                                gm_layout_use_t next_use);
bool gm_dr_plan_layout_transition(gm_image_layout_tracker_t *tr,
                                  gm_layout_use_t next_use,
                                  bool force_exec_barrier,
                                  VkImageMemoryBarrier2 *out_barrier);
bool gm_dr_requires_midpass_split(bool unified_enabled,
                                  gm_layout_use_t active_att_use,
                                  gm_layout_use_t next_use);

/* VK_KHR_dynamic_rendering_local_read mapping helpers. */
void gm_dr_local_read_identity(gm_dr_local_read_map_t *map, uint32_t color_count);
bool gm_dr_local_read_validate(const gm_dr_local_read_map_t *map);
bool gm_dr_cmd_apply_local_read(const gm_vk_device_t *vkd,
                                VkCommandBuffer cmd,
                                const gm_dr_local_read_map_t *map);

/* MTLStorageModeMemoryless planning helper. */
bool gm_memoryless_plan(const VkPhysicalDeviceMemoryProperties *mem_props,
                        const gm_memoryless_req_t *req,
                        gm_memoryless_plan_t *out);

/* Full-surface MSAA resolve overwrite predicate: only MS_RESOLVE / STORE_AND_MS_RESOLVE
 * at mip 0 slice 0 covering the full resolve texture may skip SDMA pageon. */
static inline bool gm_dr_is_full_resolve_overwrite(gm_mtl_store_action_t store_action,
                                                   uint32_t resolve_level,
                                                   uint32_t resolve_slice,
                                                   uint32_t rt_w,
                                                   uint32_t rt_h,
                                                   uint32_t resolve_w,
                                                   uint32_t resolve_h) {
    if (store_action != GM_MTL_STORE_MS_RESOLVE &&
        store_action != GM_MTL_STORE_STORE_AND_MS_RESOLVE) {
        return false;
    }
    return resolve_level == 0u && resolve_slice == 0u &&
           rt_w >= (resolve_w ? resolve_w : 1u) &&
           rt_h >= (resolve_h ? resolve_h : 1u);
}

/* Late-resolve execution mode selected when set{Color,Depth,Stencil}ResolveTexture:
 * is invoked after vkCmdBeginRendering / vkCmdBeginRenderPass has already started
 * (_passStartedOnce == true), e.g. AppleMetalOpenGLRenderer merged MSAA resolve. */
typedef enum {
    GM_LATE_RESOLVE_NONE = 0,
    GM_LATE_RESOLVE_COLOR_DIRECT,       /* MSAA -> 1x color resolve without Y-flip */
    GM_LATE_RESOLVE_COLOR_YINV,         /* MSAA -> tmp1x resolve -> Y-flip/swizzle blit to dst */
    GM_LATE_RESOLVE_BLIT_DIRECT,        /* 1x -> 1x blit without Y-flip */
    GM_LATE_RESOLVE_BLIT_YINV,          /* 1x -> 1x Y-flip blit to dst */
    GM_LATE_RESOLVE_DS_DIRECT,          /* MSAA -> 1x depth/stencil resolve without Y-flip */
    GM_LATE_RESOLVE_DS_YINV,            /* MSAA -> tmp1x depth/stencil resolve -> Y-flip/swizzle blit */
} gm_late_resolve_kind_t;

/* Explicit non-resolve store actions cancel a previously armed late resolve;
 * UNKNOWN keeps it armed until endEncoding, and MS_RESOLVE / STORE_AND_MS_RESOLVE confirm it. */
static inline bool gm_dr_store_action_cancels_late_resolve(gm_mtl_store_action_t store_action) {
    return store_action == GM_MTL_STORE_STORE ||
           store_action == GM_MTL_STORE_DONT_CARE ||
           store_action == GM_MTL_STORE_CUSTOM_SAMPLE_DEPTH;
}

static inline gm_late_resolve_kind_t gm_dr_plan_late_resolve(bool has_src,
                                                             bool has_dst,
                                                             bool src_memoryless,
                                                             bool is_depth_stencil,
                                                             uint32_t src_samples,
                                                             bool y_invert,
                                                             bool formats_match,
                                                             gm_mtl_store_action_t store_action) {
    if (!has_src || !has_dst || src_memoryless) return GM_LATE_RESOLVE_NONE;
    if (gm_dr_store_action_cancels_late_resolve(store_action)) return GM_LATE_RESOLVE_NONE;
    if (src_samples > 1u) {
        const bool need_tmp_blit = y_invert || !formats_match;
        if (is_depth_stencil) {
            return need_tmp_blit ? GM_LATE_RESOLVE_DS_YINV : GM_LATE_RESOLVE_DS_DIRECT;
        }
        return need_tmp_blit ? GM_LATE_RESOLVE_COLOR_YINV : GM_LATE_RESOLVE_COLOR_DIRECT;
    }
    return y_invert ? GM_LATE_RESOLVE_BLIT_YINV : GM_LATE_RESOLVE_BLIT_DIRECT;
}

static inline VkResolveModeFlagBits gm_dr_late_color_resolve_mode(bool is_integer_fmt) {
    return is_integer_fmt ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_AVERAGE_BIT;
}

/* Mid-encoder programmable-blending ([[color(0)]] fetch) transition plan.
 * Any active dynamic rendering pass MUST end via vkCmdEndRendering (+ attachment
 * flush) BEFORE clearing use_dynamic_rendering to switch into legacy VkRenderPass. */
typedef struct {
    bool changed;
    bool end_active_pass;
    bool end_via_dynamic_rendering;
    bool next_fetch;
    bool next_use_dynamic_rendering;
} gm_dr_fetch_switch_t;

static inline gm_dr_fetch_switch_t gm_dr_plan_fetch_switch(bool in_pass,
                                                           bool use_dynamic_rendering,
                                                           bool cur_fetch,
                                                           bool next_fetch) {
    gm_dr_fetch_switch_t plan;
    plan.changed = (cur_fetch != next_fetch);
    plan.end_active_pass = plan.changed && in_pass;
    plan.end_via_dynamic_rendering = plan.end_active_pass && use_dynamic_rendering;
    plan.next_fetch = next_fetch;
    plan.next_use_dynamic_rendering = (plan.changed && next_fetch) ? false : use_dynamic_rendering;
    return plan;
}

static inline VkImageLayout gm_dr_fetch_color_layout(bool fetch,
                                                     bool unified_layouts,
                                                     bool force_general_att) {
    return (fetch || unified_layouts || force_general_att)
        ? VK_IMAGE_LAYOUT_GENERAL
        : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}

static inline VkImageLayout gm_dr_fetch_color_layout_ex(bool fetch,
                                                        bool unified_layouts,
                                                        bool force_general_att,
                                                        bool feedback_loop_layout) {
    if (fetch && feedback_loop_layout) {
        return VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
    }
    return gm_dr_fetch_color_layout(fetch, unified_layouts, force_general_att);
}

typedef enum {
    GM_LEGACY_PASS_ACTION_ABORT = 0,
    GM_LEGACY_PASS_ACTION_BEGIN_INITIAL,
    GM_LEGACY_PASS_ACTION_BEGIN_CONTINUATION,
} gm_legacy_pass_action_t;

/* Choose how rdna4EnsurePass enters a legacy VkRenderPass when dynamic rendering is off.
 * After a mid-encoder dynamic-rendering -> programmable-blending transition, pass_started_once
 * is true while the initial _rp/_fb were never built, so callers MUST build and begin the
 * LOAD_OP_LOAD continuation pass instead of aborting on null _rp/_fb. */
static inline gm_legacy_pass_action_t gm_dr_plan_legacy_pass_begin(bool pass_started_once,
                                                                   uint32_t att_count,
                                                                   bool has_pass_buf,
                                                                   bool has_initial_rp,
                                                                   bool has_initial_fb) {
    if (att_count == 0u || !has_pass_buf) return GM_LEGACY_PASS_ACTION_ABORT;
    if (pass_started_once) return GM_LEGACY_PASS_ACTION_BEGIN_CONTINUATION;
    if (!has_initial_rp || !has_initial_fb) return GM_LEGACY_PASS_ACTION_ABORT;
    return GM_LEGACY_PASS_ACTION_BEGIN_INITIAL;
}

/* Upgrade attachment store actions so mid-pass splits (which end and resume with
 * LOAD_OP_LOAD on real DEVICE_LOCAL VRAM) never discard color, MRT, depth, or stencil
 * contents, even when Metal declared MTLStorageModeMemoryless / MTLStoreActionDontCare. */
static inline gm_mtl_store_action_t gm_dr_split_safe_store_action(gm_mtl_store_action_t store_action,
                                                                  bool has_resolve) {
    if (store_action == GM_MTL_STORE_MS_RESOLVE && has_resolve) {
        return GM_MTL_STORE_STORE_AND_MS_RESOLVE;
    }
    if (store_action == GM_MTL_STORE_DONT_CARE) {
        return GM_MTL_STORE_STORE;
    }
    return store_action;
}

/* Refuse draw submission whenever no Vulkan render pass or dynamic rendering pass is active. */
static inline bool gm_dr_can_emit_draw(bool in_pass) {
    return in_pass;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_DYNAMIC_RENDER_H */
