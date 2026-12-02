#pragma once
/* garnet_gpl.h - pure-C policy and key helpers for Graphics Pipeline Library (GPL) fast-link
 * and Vulkan 1.3 / EDS3 dynamic states in GarnetMetal. Header-only, testable on host without Metal/Vulkan. */
#ifndef GARNET_GPL_H
#define GARNET_GPL_H

#include <stdint.h>

#define GARNET_NOGPL_FILE     "/private/tmp/garnet-nogpl"
#define GARNET_NOPREWARM_FILE "/private/tmp/garnet-noprewarm"

/* Vulkan VkPrimitiveTopology numeric constants (validated statically in garnet_pipelines.m). */
#define GARNET_VK_TOPO_POINT_LIST     0u
#define GARNET_VK_TOPO_LINE_LIST      1u
#define GARNET_VK_TOPO_LINE_STRIP     2u
#define GARNET_VK_TOPO_TRIANGLE_LIST  3u
#define GARNET_VK_TOPO_TRIANGLE_STRIP 4u

/* RADV exposes dynamicPrimitiveTopologyUnrestricted = false: LIST <-> STRIP within the same
 * topology class (LINE or TRIANGLE) shares one VkPipeline via vkCmdSetPrimitiveTopology +
 * vkCmdSetPrimitiveRestartEnable; crossing classes (TRIANGLE -> LINE -> POINT) fast-links a tiny
 * pre-rasterization library against the cached fragment-shader library. */
static inline uint32_t garnet_gpl_topo_class(uint32_t vk_topo) {
    switch (vk_topo) {
        case GARNET_VK_TOPO_POINT_LIST:
            return GARNET_VK_TOPO_POINT_LIST;
        case GARNET_VK_TOPO_LINE_LIST:
        case GARNET_VK_TOPO_LINE_STRIP:
            return GARNET_VK_TOPO_LINE_LIST;
        case GARNET_VK_TOPO_TRIANGLE_LIST:
        case GARNET_VK_TOPO_TRIANGLE_STRIP:
            return GARNET_VK_TOPO_TRIANGLE_LIST;
        default:
            return vk_topo;
    }
}

static inline int garnet_gpl_is_strip_topo(uint32_t vk_topo) {
    return vk_topo == GARNET_VK_TOPO_LINE_STRIP || vk_topo == GARNET_VK_TOPO_TRIANGLE_STRIP;
}

/* Decide whether a render pipeline state qualifies for GPL 3-library fast-link.
 * Excludes tessellation, ICB, fallback placeholders, rasterizer-off / vertex-only,
 * and GPU argument-buffer pipelines (sets 2..4). Binary-archive pipelines remain eligible
 * because loaded GRBA VkPipelineCache blobs are merged into the device cache. */
static inline int garnet_gpl_eligible(int gpl_enabled, int has_frag, int is_tess, int is_icb,
                                      int is_fallback, int rast_off, int arg_tables_active,
                                      int use_ba_cache, int kill_switch) {
    (void)use_ba_cache;
    return (gpl_enabled && has_frag && !is_tess && !is_icb && !is_fallback &&
            !rast_off && !arg_tables_active && !kill_switch) ? 1 : 0;
}

/* Variant cache key for RDNA4RenderPipelineState._variants / _fastKey.
 * When GPL is active (and programmable sample locations are not in use), dynamic Vulkan 1.3 + EDS3
 * states fold out of the variant key so cull/front/depth/stencil/fillMode/depthClamp/LIST<->STRIP
 * changes never create new pipelines or re-bind pipelines. */
static inline uint64_t garnet_gpl_variant_key(uint32_t topo, uint32_t cull, uint32_t front,
                                              uint32_t dk, uint32_t rflags,
                                              int use_gpl, int eds3_poly, int eds3_clamp) {
    const uint32_t rf = rflags & 0x7Fu;
    if (!use_gpl || (rf & 4u)) {
        return (uint64_t)topo | ((uint64_t)cull << 8) | ((uint64_t)front << 16) |
               ((uint64_t)dk << 24) | ((uint64_t)rf << 56);
    }
    const uint32_t tc = garnet_gpl_topo_class(topo);
    uint32_t krf = rf;
    if (eds3_poly) krf &= ~1u;
    if (eds3_clamp) krf &= ~2u;
    return (uint64_t)tc | ((uint64_t)krf << 56);
}

/* Pre-rasterization library key within a GPL-enabled PSO. */
static inline uint64_t garnet_gpl_vslib_key(uint32_t topo, uint32_t rflags,
                                            int eds3_poly, int eds3_clamp) {
    const uint32_t tc = garnet_gpl_topo_class(topo);
    uint32_t krf = rflags & 0x7Bu; /* exclude bit 2 (sampleLoc falls back to monolithic) */
    if (eds3_poly) krf &= ~1u;
    if (eds3_clamp) krf &= ~2u;
    return (uint64_t)tc | ((uint64_t)krf << 8);
}

/* Vulkan VkShaderStageFlagBits numeric constants (validated statically in garnet_pipelines.m). */
#define GARNET_VK_STAGE_VERTEX_BIT       0x00000001u
#define GARNET_VK_STAGE_TESS_EVAL_BIT    0x00000004u
#define GARNET_VK_STAGE_FRAGMENT_BIT     0x00000010u

typedef struct {
    uint32_t stageFlags;
    uint32_t offset;
    uint32_t size;
} garnet_gpl_pc_range_t;

/* Shared push-constant range builder for both render PSO init and GPL fragment prewarm
 * so both construct identical VkPipelineLayout push-constant masks and sizes. */
static inline garnet_gpl_pc_range_t garnet_gpl_push_range_raw(uint32_t vsPc, uint32_t fsPc, uint32_t vsStage) {
    garnet_gpl_pc_range_t r = { 0u, 0u, 0u };
    if (vsPc) {
        r.stageFlags |= vsStage;
        r.size = vsPc;
    }
    if (fsPc) {
        r.stageFlags |= GARNET_VK_STAGE_FRAGMENT_BIT;
        if (fsPc > r.size) r.size = fsPc;
    }
    return r;
}

#if defined(VK_VERSION_1_0)
static inline VkPushConstantRange garnet_gpl_push_range(uint32_t vsPc, uint32_t fsPc, VkShaderStageFlags vsStage) {
    garnet_gpl_pc_range_t r = garnet_gpl_push_range_raw(vsPc, fsPc, (uint32_t)vsStage);
    VkPushConstantRange out = { (VkShaderStageFlags)r.stageFlags, r.offset, r.size };
    return out;
}
#endif

#endif
