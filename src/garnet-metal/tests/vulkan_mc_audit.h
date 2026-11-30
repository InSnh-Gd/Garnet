#ifndef GARNET_VULKAN_MC_AUDIT_H
#define GARNET_VULKAN_MC_AUDIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef enum {
    GARNET_MC_PROFILE_ALL = 0,
    GARNET_MC_PROFILE_VULKANMOD = 1,
    GARNET_MC_PROFILE_MC26_OFFICIAL = 2,
} GarnetMcProfile;

/* Snapshot of queried Vulkan instance, physical device, format, queue, and surface capabilities. */
typedef struct {
    uint32_t instance_api_version;
    uint32_t device_api_version;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t driver_id;
    bool is_discrete;

    /* Instance extensions */
    bool inst_surface;
    bool inst_metal_surface;
    bool inst_portability_enum;
    bool inst_debug_utils;

    /* Device extensions */
    bool ext_swapchain;
    bool ext_dynamic_rendering;
    bool ext_synchronization2;
    bool ext_push_descriptor;
    bool ext_vertex_attribute_divisor;
    bool ext_multi_draw;
    bool ext_amd_buffer_marker;
    bool ext_calibrated_timestamps;
    bool ext_portability_subset;
    bool ext_descriptor_indexing;
    bool ext_extended_dynamic_state;
    bool ext_extended_dynamic_state2;
    bool ext_vertex_input_dynamic_state;

    /* Core 1.0 / 1.1 / 1.2 & extension features */
    bool feat_sampler_anisotropy;
    bool feat_logic_op;
    bool feat_multi_draw_indirect;
    bool feat_draw_indirect_first_instance;
    bool feat_wide_lines;
    bool feat_fill_mode_non_solid;
    bool feat_independent_blend;
    bool feat_depth_clamp;
    bool feat_shader_draw_parameters;
    bool feat_timeline_semaphore;
    bool feat_host_query_reset;
    bool feat_sampler_filter_minmax;
    bool feat_descriptor_indexing;
    bool feat_buffer_device_address;
    bool feat_dynamic_rendering;
    bool feat_synchronization2;
    bool feat_vertex_attrib_divisor;
    bool feat_vertex_attrib_zero_divisor;
    bool feat_multi_draw;

    /* Queues */
    bool has_gfx_queue;
    bool has_present_queue;
    bool has_combined_gfx_compute_present;

    /* Surface & swapchain capabilities */
    bool surf_has_bgra8_or_rgba8_unorm_srgb_nl;
    bool surf_has_bgra8_srgb;
    bool surf_has_rgba16f;
    bool surf_usage_color_attachment;
    bool surf_usage_sampled;
    bool surf_usage_transfer_dst;
    bool surf_usage_transfer_src;
    bool surf_composite_opaque;
    uint32_t surf_min_image_count;
    uint32_t surf_max_image_count; /* 0 means unlimited per Vulkan spec */
    bool surf_present_fifo;
    bool surf_present_immediate;
    bool surf_present_mailbox;
    bool surf_present_fifo_relaxed;

    /* Optimal-tiling image & texel buffer formats */
    bool fmt_rgba8_unorm_rt;
    bool fmt_bgra8_unorm_rt;
    bool fmt_bgra8_srgb_rt;
    bool fmt_rgba16f_rt;
    bool fmt_r11g11b10f_rt;
    bool fmt_rgb10a2_unorm_rt;
    bool fmt_r16f_rt;
    bool fmt_rg16f_rt;
    bool fmt_r32f_rt;
    bool fmt_r8_unorm_rt;
    bool fmt_rg8_unorm_rt;
    bool fmt_r32_sint_texel;
    bool fmt_d32_sfloat;
    bool fmt_d32_sfloat_s8_uint;
    bool fmt_d16_unorm;
    bool fmt_s8_uint;
    bool fmt_d24_unorm_s8_uint;

    /* Key device limits */
    uint32_t max_image_dim_2d;
    float max_sampler_anisotropy;
    uint64_t min_ubo_offset_alignment;
    uint32_t max_color_attachments;
    uint32_t max_draw_indirect_count;
    uint32_t max_push_constants_size;
    uint32_t max_push_descriptors;
    uint32_t max_vertex_attrib_divisor;
    uint32_t max_multi_draw_count;
    uint64_t max_memory_allocation_size;
    float timestamp_period;
} GarnetMcVkCaps;

static inline bool garnet_mc_parse_profile(const char *s, GarnetMcProfile *out) {
    if (!s || !out) return false;
    if (strcmp(s, "all") == 0) {
        *out = GARNET_MC_PROFILE_ALL;
        return true;
    }
    if (strcmp(s, "vulkanmod") == 0) {
        *out = GARNET_MC_PROFILE_VULKANMOD;
        return true;
    }
    if (strcmp(s, "mc26-official") == 0) {
        *out = GARNET_MC_PROFILE_MC26_OFFICIAL;
        return true;
    }
    return false;
}

static inline const char *garnet_mc_profile_name(GarnetMcProfile p) {
    switch (p) {
        case GARNET_MC_PROFILE_VULKANMOD: return "vulkanmod";
        case GARNET_MC_PROFILE_MC26_OFFICIAL: return "mc26-official";
        default: return "all";
    }
}

static inline void garnet_mc_append_missing(char *buf, size_t cap, const char *tok) {
    if (!buf || cap == 0 || !tok || !tok[0]) return;
    size_t len = strlen(buf);
    if (len + 1 >= cap) return;
    if (len > 0) {
        snprintf(buf + len, cap - len, ", %s", tok);
    } else {
        snprintf(buf, cap, "%s", tok);
    }
}

/* Minecraft 26.3 VulkanUtils.KNOWN_PROBLEMATIC_DEVICES: legacy Intel iGPUs on MoltenVK (driverID 14). */
static inline bool garnet_mc26_is_known_problematic_device(uint32_t driver_id, uint32_t vendor_id, uint32_t device_id) {
    if (driver_id != 14u || vendor_id != 0x8086u) return false;
    static const uint32_t kBlockedIntelMvkIds[] = {
        338, 341, 343, 346, 354, 358, 362,
        1026, 1030, 1034, 1035, 1038, 1042, 1046, 1050, 1051, 1054, 1058, 1062, 1066, 1067, 1070,
        2562, 2566, 2570, 2571, 2574, 2578, 2582, 2586, 2587, 2590, 2594, 2598, 2602, 2603, 2606,
        3362, 3366, 3370, 3371, 3374,
        3888, 3889, 3890, 3891,
        5638, 5650, 5654, 5662, 5666, 5670, 5674, 5675,
        8880, 8881, 8882, 8883,
    };
    for (size_t i = 0; i < sizeof(kBlockedIntelMvkIds) / sizeof(kBlockedIntelMvkIds[0]); i++) {
        if (kBlockedIntelMvkIds[i] == device_id) return true;
    }
    return false;
}

static inline uint32_t garnet_vk_ver(uint32_t major, uint32_t minor, uint32_t patch) {
    return (major << 22) | (minor << 12) | patch;
}

/* Evaluate VulkanMod 1.21.x readiness; writes comma-separated missing items into missing_out. */
static inline bool garnet_mc_eval_vulkanmod(const GarnetMcVkCaps *c, char *missing_out, size_t cap) {
    if (missing_out && cap > 0) missing_out[0] = '\0';
    if (!c) return false;
    bool ok = true;
    const uint32_t v12 = garnet_vk_ver(1, 2, 0);

    if (c->instance_api_version < v12) { ok = false; garnet_mc_append_missing(missing_out, cap, "INSTANCE_VK_1_2"); }
    if (c->device_api_version < v12)   { ok = false; garnet_mc_append_missing(missing_out, cap, "VULKAN_CORE_1_2"); }
    if (!c->inst_surface)              { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_surface"); }
    if (!c->inst_metal_surface)        { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_EXT_metal_surface"); }
    if (!c->ext_swapchain)             { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_swapchain"); }
    if (!c->ext_dynamic_rendering)     { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_dynamic_rendering"); }
    if (!c->ext_synchronization2)      { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_synchronization2"); }

    if (!c->feat_sampler_anisotropy)   { ok = false; garnet_mc_append_missing(missing_out, cap, "samplerAnisotropy"); }
    if (!c->feat_logic_op)             { ok = false; garnet_mc_append_missing(missing_out, cap, "logicOp"); }
    if (!c->feat_multi_draw_indirect)  { ok = false; garnet_mc_append_missing(missing_out, cap, "multiDrawIndirect"); }
    if (!c->feat_wide_lines)           { ok = false; garnet_mc_append_missing(missing_out, cap, "wideLines"); }
    if (!c->feat_shader_draw_parameters) { ok = false; garnet_mc_append_missing(missing_out, cap, "shaderDrawParameters"); }
    if (!c->feat_host_query_reset)     { ok = false; garnet_mc_append_missing(missing_out, cap, "hostQueryReset"); }
    if (!c->feat_sampler_filter_minmax){ ok = false; garnet_mc_append_missing(missing_out, cap, "samplerFilterMinmax"); }
    if (!c->feat_dynamic_rendering)    { ok = false; garnet_mc_append_missing(missing_out, cap, "dynamicRendering"); }
    if (!c->feat_synchronization2)     { ok = false; garnet_mc_append_missing(missing_out, cap, "synchronization2"); }

    if (!c->has_gfx_queue || !c->has_present_queue) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "GFX_AND_PRESENT_QUEUE");
    }
    if (!c->fmt_d24_unorm_s8_uint && !c->fmt_d32_sfloat && !c->fmt_d32_sfloat_s8_uint) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "DEPTH_FORMAT");
    }
    if (!c->surf_has_bgra8_or_rgba8_unorm_srgb_nl) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "SWAPCHAIN_BGRA8_OR_RGBA8_UNORM");
    }
    if (!c->surf_usage_color_attachment || !c->surf_usage_sampled) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "SWAPCHAIN_COLOR_AND_SAMPLED");
    }
    if (!c->surf_present_fifo) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "PRESENT_MODE_FIFO");
    }
    return ok;
}

/* Evaluate official Minecraft 26.x (RenderPearl) Vulkan backend readiness. */
static inline bool garnet_mc_eval_mc26_official(const GarnetMcVkCaps *c, char *missing_out, size_t cap) {
    if (missing_out && cap > 0) missing_out[0] = '\0';
    if (!c) return false;
    bool ok = true;
    const uint32_t v12 = garnet_vk_ver(1, 2, 0);

    if (c->instance_api_version < v12) { ok = false; garnet_mc_append_missing(missing_out, cap, "INSTANCE_VK_1_2"); }
    if (c->device_api_version < v12)   { ok = false; garnet_mc_append_missing(missing_out, cap, "VULKAN_CORE_1_2"); }
    if (garnet_mc26_is_known_problematic_device(c->driver_id, c->vendor_id, c->device_id)) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "VULKAN_KNOWN_PROBLEMATIC");
    }
    if (!c->inst_surface)              { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_surface"); }
    if (!c->inst_metal_surface)        { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_EXT_metal_surface"); }

    /* Five required device extensions (VulkanFeatureSets.REQUIRED_FEATURESET). */
    if (!c->ext_dynamic_rendering)     { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_dynamic_rendering"); }
    if (!c->ext_push_descriptor)       { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_push_descriptor"); }
    if (!c->ext_synchronization2)      { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_synchronization2"); }
    if (!c->ext_vertex_attribute_divisor) { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_EXT_vertex_attribute_divisor"); }
    if (!c->ext_swapchain)             { ok = false; garnet_mc_append_missing(missing_out, cap, "VK_KHR_swapchain"); }

    /* Nine required device features (VulkanFeatureSets.REQUIRED_FEATURESET). */
    if (!c->feat_multi_draw_indirect)         { ok = false; garnet_mc_append_missing(missing_out, cap, "multiDrawIndirect"); }
    if (!c->feat_draw_indirect_first_instance){ ok = false; garnet_mc_append_missing(missing_out, cap, "drawIndirectFirstInstance"); }
    if (!c->feat_sampler_anisotropy)          { ok = false; garnet_mc_append_missing(missing_out, cap, "samplerAnisotropy"); }
    if (!c->feat_shader_draw_parameters)      { ok = false; garnet_mc_append_missing(missing_out, cap, "shaderDrawParameters"); }
    if (!c->feat_timeline_semaphore)          { ok = false; garnet_mc_append_missing(missing_out, cap, "timelineSemaphore"); }
    if (!c->feat_host_query_reset)            { ok = false; garnet_mc_append_missing(missing_out, cap, "hostQueryReset"); }
    if (!c->feat_synchronization2)            { ok = false; garnet_mc_append_missing(missing_out, cap, "synchronization2"); }
    if (!c->feat_dynamic_rendering)           { ok = false; garnet_mc_append_missing(missing_out, cap, "dynamicRendering"); }
    if (!c->feat_vertex_attrib_divisor)       { ok = false; garnet_mc_append_missing(missing_out, cap, "vertexAttributeInstanceRateDivisor"); }

    /* Single queue family must combine GRAPHICS | COMPUTE | PRESENT (VulkanPhysicalDevice). */
    if (!c->has_combined_gfx_compute_present) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "COMBINED_GRAPHICS_COMPUTE_PRESENT_QUEUE");
    }

    /* VulkanGpuSurface swapchain requirements: RGBA8/BGRA8_UNORM + SRGB_NONLINEAR, TRANSFER_DST, OPAQUE, >= 3 images. */
    if (!c->surf_has_bgra8_or_rgba8_unorm_srgb_nl) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "SWAPCHAIN_BGRA8_OR_RGBA8_UNORM");
    }
    if (!c->surf_usage_transfer_dst) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "SWAPCHAIN_TRANSFER_DST");
    }
    if (!c->surf_composite_opaque) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "SWAPCHAIN_COMPOSITE_OPAQUE");
    }
    if (c->surf_max_image_count != 0 && c->surf_max_image_count < 3) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "SWAPCHAIN_MAX_IMAGES_LT_3");
    }
    if (!c->surf_present_fifo) {
        ok = false;
        garnet_mc_append_missing(missing_out, cap, "PRESENT_MODE_FIFO");
    }

    /* MainTarget + OIT core formats. */
    if (!c->fmt_rgba8_unorm_rt) { ok = false; garnet_mc_append_missing(missing_out, cap, "FORMAT_RGBA8_UNORM_RT"); }
    if (!c->fmt_d32_sfloat)     { ok = false; garnet_mc_append_missing(missing_out, cap, "FORMAT_D32_SFLOAT"); }
    if (!c->fmt_rgba16f_rt)     { ok = false; garnet_mc_append_missing(missing_out, cap, "FORMAT_RGBA16_SFLOAT_RT"); }
    if (!c->fmt_r32_sint_texel) { ok = false; garnet_mc_append_missing(missing_out, cap, "FORMAT_R32_SINT_TEXEL"); }

    /* Push descriptor & limit floors. */
    if (c->max_push_descriptors < 16)    { ok = false; garnet_mc_append_missing(missing_out, cap, "MAX_PUSH_DESCRIPTORS_LT_16"); }
    if (c->max_push_constants_size < 128){ ok = false; garnet_mc_append_missing(missing_out, cap, "MAX_PUSH_CONSTANTS_LT_128"); }
    if (c->max_image_dim_2d < 4096)      { ok = false; garnet_mc_append_missing(missing_out, cap, "MAX_IMAGE_DIM_2D_LT_4096"); }
    if (c->max_color_attachments < 4)    { ok = false; garnet_mc_append_missing(missing_out, cap, "MAX_COLOR_ATTACHMENTS_LT_4"); }

    return ok;
}

#endif
