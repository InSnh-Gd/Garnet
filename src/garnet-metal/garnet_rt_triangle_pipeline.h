#ifndef GARNET_RT_TRIANGLE_PIPELINE_H
#define GARNET_RT_TRIANGLE_PIPELINE_H

#include <vulkan/vulkan.h>
#include <stdlib.h>
#include <string.h>
#include "garnet_rt_sbt.h"

#define RDNA4RTR_VK_STYPE_PIPELINE_CREATE_FLAGS2    UINT32_C(1000470005)
#define RDNA4RTR_VK_PIPELINE_CREATE_2_RT_ALLOW_MLAS (UINT64_C(1) << 47)

#ifdef VK_KHR_maintenance5
_Static_assert(RDNA4RTR_VK_STYPE_PIPELINE_CREATE_FLAGS2 ==
               (uint32_t)VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR,
               "VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR mismatch");
#endif
#if defined(VK_AMDX_multi_level_acceleration_structure) && defined(VK_ENABLE_BETA_EXTENSIONS)
_Static_assert(RDNA4RTR_VK_PIPELINE_CREATE_2_RT_ALLOW_MLAS ==
               (uint64_t)VK_PIPELINE_CREATE_2_RAY_TRACING_ALLOW_MULTI_LEVEL_ACCELERATION_STRUCTURES_BIT_AMDX,
               "VK_PIPELINE_CREATE_2_RAY_TRACING_ALLOW_MULTI_LEVEL_ACCELERATION_STRUCTURES_BIT_AMDX mismatch");
#endif

#ifndef RDNA4RTR_MLAS_PIPELINE_GATE_DEFINED
#define RDNA4RTR_MLAS_PIPELINE_GATE_DEFINED 1
// Single-level RT pipelines must never set ALLOW_MULTI_LEVEL (48 vs 96 VGPR occupancy tax on GFX12).
static inline int rdna4rtr_rt_pipeline_mlas_allowed(int uses_multi_level_rt,
                                                    int device_mlas_supported) {
    return !uses_multi_level_rt || (device_mlas_supported != 0);
}

static inline int rdna4rtr_rt_pipeline_allow_multi_level(int uses_multi_level_rt,
                                                         int device_mlas_supported) {
    return (uses_multi_level_rt != 0) && (device_mlas_supported != 0);
}
#endif

static inline bool rdna4rtr_trace_extent(const VkPhysicalDeviceRayTracingPipelinePropertiesKHR *properties,
    const VkPhysicalDeviceLimits *limits, const uint32_t grid[3], const uint32_t local[3],
    bool exact, uint32_t extent[3]) {
    uint32_t remaining = properties->maxRayDispatchInvocationCount;
    for (uint32_t axis = 0; axis < 3; ++axis) {
        uint64_t size = exact ? grid[axis] : (uint64_t)grid[axis] * local[axis];
        uint64_t max_axis = (uint64_t)limits->maxComputeWorkGroupCount[axis] * limits->maxComputeWorkGroupSize[axis];
        if (!size || size > remaining || size > max_axis) return false;
        extent[axis] = (uint32_t)size;
        remaining /= extent[axis];
    }
    return true;
}

typedef struct {
    bool procedural;
    VkShaderModule closest_hit;
    const char *closest_hit_entry;
    VkShaderModule any_hit;
    const char *any_hit_entry;
    VkShaderModule intersection;
    const char *intersection_entry;
} rdna4rtr_rt_hit_group_desc;

typedef struct {
    VkShaderModule raygen;
    const char *raygen_entry;
    VkShaderModule miss;
    const char *miss_entry;
    const rdna4rtr_rt_hit_group_desc *hit_groups;
    uint32_t hit_group_count;
    const VkShaderModule *callables;
    const char *const *callable_entries;
    uint32_t callable_count;
    uint32_t max_recursion_depth;
    bool allow_multi_level;
} rdna4rtr_rt_pipeline_desc;

/* General multi-group VK_KHR_ray_tracing_pipeline builder:
 *   Group 0: RayGen
 *   Group 1: Miss
 *   Groups 2 .. 2+hit_group_count-1: Triangle or Procedural hit groups
 *   Groups 2+hit_group_count .. 2+hit_group_count+callable_count-1: Callables
 */
static inline VkResult rdna4rtr_rt_pipeline_create(PFN_vkCreateRayTracingPipelinesKHR create,
    VkDevice device, VkPipelineCache cache, VkPipelineLayout layout,
    const rdna4rtr_rt_pipeline_desc *desc, VkPipeline *pipeline) {
    if (!create || !desc || !pipeline || !desc->raygen || !desc->miss ||
        (desc->hit_group_count && !desc->hit_groups) ||
        (desc->callable_count && !desc->callables)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint32_t max_stages = 2u + desc->hit_group_count * 3u + desc->callable_count;
    const uint32_t group_count = 2u + desc->hit_group_count + desc->callable_count;
    VkPipelineShaderStageCreateInfo *stages =
        (VkPipelineShaderStageCreateInfo *)calloc(max_stages, sizeof(*stages));
    VkRayTracingShaderGroupCreateInfoKHR *groups =
        (VkRayTracingShaderGroupCreateInfoKHR *)calloc(group_count, sizeof(*groups));
    if (!stages || !groups) {
        free(stages);
        free(groups);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    uint32_t stage_count = 0;
    stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        .module = desc->raygen,
        .pName = desc->raygen_entry ? desc->raygen_entry : "main",
    };
    stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_MISS_BIT_KHR,
        .module = desc->miss,
        .pName = desc->miss_entry ? desc->miss_entry : "main",
    };
    groups[0] = (VkRayTracingShaderGroupCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
        .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
        .generalShader = 0,
        .closestHitShader = VK_SHADER_UNUSED_KHR,
        .anyHitShader = VK_SHADER_UNUSED_KHR,
        .intersectionShader = VK_SHADER_UNUSED_KHR,
    };
    groups[1] = (VkRayTracingShaderGroupCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
        .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
        .generalShader = 1,
        .closestHitShader = VK_SHADER_UNUSED_KHR,
        .anyHitShader = VK_SHADER_UNUSED_KHR,
        .intersectionShader = VK_SHADER_UNUSED_KHR,
    };

    for (uint32_t i = 0; i < desc->hit_group_count; ++i) {
        const rdna4rtr_rt_hit_group_desc *hg = &desc->hit_groups[i];
        uint32_t chit_idx = VK_SHADER_UNUSED_KHR;
        uint32_t ahit_idx = VK_SHADER_UNUSED_KHR;
        uint32_t isect_idx = VK_SHADER_UNUSED_KHR;
        if (hg->closest_hit) {
            chit_idx = stage_count;
            stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR,
                .module = hg->closest_hit,
                .pName = hg->closest_hit_entry ? hg->closest_hit_entry : "main",
            };
        }
        if (hg->any_hit) {
            ahit_idx = stage_count;
            stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_ANY_HIT_BIT_KHR,
                .module = hg->any_hit,
                .pName = hg->any_hit_entry ? hg->any_hit_entry : "main",
            };
        }
        if (hg->procedural) {
            if (!hg->intersection) {
                free(stages);
                free(groups);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            isect_idx = stage_count;
            stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_INTERSECTION_BIT_KHR,
                .module = hg->intersection,
                .pName = hg->intersection_entry ? hg->intersection_entry : "main",
            };
        }
        groups[2u + i] = (VkRayTracingShaderGroupCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
            .type = hg->procedural ? VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR
                                   : VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR,
            .generalShader = VK_SHADER_UNUSED_KHR,
            .closestHitShader = chit_idx,
            .anyHitShader = ahit_idx,
            .intersectionShader = isect_idx,
        };
    }

    for (uint32_t i = 0; i < desc->callable_count; ++i) {
        if (!desc->callables[i]) {
            free(stages);
            free(groups);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const uint32_t c_idx = stage_count;
        stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_CALLABLE_BIT_KHR,
            .module = desc->callables[i],
            .pName = (desc->callable_entries && desc->callable_entries[i]) ? desc->callable_entries[i] : "main",
        };
        groups[2u + desc->hit_group_count + i] = (VkRayTracingShaderGroupCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
            .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
            .generalShader = c_idx,
            .closestHitShader = VK_SHADER_UNUSED_KHR,
            .anyHitShader = VK_SHADER_UNUSED_KHR,
            .intersectionShader = VK_SHADER_UNUSED_KHR,
        };
    }

    const struct {
        VkStructureType sType;
        const void *pNext;
        uint64_t flags;
    } mlas_flags2 = {
        .sType = (VkStructureType)RDNA4RTR_VK_STYPE_PIPELINE_CREATE_FLAGS2,
        .pNext = NULL,
        .flags = RDNA4RTR_VK_PIPELINE_CREATE_2_RT_ALLOW_MLAS,
    };
    const VkRayTracingPipelineCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
        .pNext = desc->allow_multi_level ? &mlas_flags2 : NULL,
        .stageCount = stage_count,
        .pStages = stages,
        .groupCount = group_count,
        .pGroups = groups,
        .maxPipelineRayRecursionDepth = desc->max_recursion_depth ? desc->max_recursion_depth : 1u,
        .layout = layout,
    };
    VkResult result = create(device, VK_NULL_HANDLE, cache, 1, &info, NULL, pipeline);
    free(stages);
    free(groups);
    return result;
}

static inline VkResult rdna4rtr_rt_sbt_build(PFN_vkGetRayTracingShaderGroupHandlesKHR get_handles,
    VkDevice device, VkPipeline pipeline, const rdna4rtr_sbt_limits *limits,
    uint32_t hit_group_count, uint32_t callable_count,
    VkDeviceAddress address, VkDeviceSize capacity, uint8_t *data,
    VkStridedDeviceAddressRegionKHR regions[RDNA4RTR_SBT_SECTION_COUNT]) {
    if (!get_handles || !limits || !data || !regions) return VK_ERROR_INITIALIZATION_FAILED;
    const rdna4rtr_sbt_section sections[RDNA4RTR_SBT_SECTION_COUNT] = {
        [RDNA4RTR_SBT_RAYGEN] = {1u, 0u},
        [RDNA4RTR_SBT_MISS] = {1u, 0u},
        [RDNA4RTR_SBT_HIT] = {hit_group_count, 0u},
        [RDNA4RTR_SBT_CALLABLE] = {callable_count, 0u},
    };
    rdna4rtr_sbt_layout layout;
    if (!rdna4rtr_sbt_plan(limits, sections, address, capacity, &layout)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const uint32_t base_group[RDNA4RTR_SBT_SECTION_COUNT] = {
        0u, 1u, 2u, 2u + hit_group_count,
    };
    for (uint32_t sec = 0; sec < RDNA4RTR_SBT_SECTION_COUNT; ++sec) {
        const rdna4rtr_sbt_region *reg = &layout.regions[sec];
        if (!sections[sec].count) {
            regions[sec] = (VkStridedDeviceAddressRegionKHR){0, 0, 0};
            continue;
        }
        for (uint32_t i = 0; i < sections[sec].count; ++i) {
            VkResult r = get_handles(device, pipeline, base_group[sec] + i, 1u,
                limits->handle_bytes, data + reg->offset + (uint64_t)i * reg->stride);
            if (r != VK_SUCCESS) return r;
        }
        regions[sec] = (VkStridedDeviceAddressRegionKHR){address + reg->offset, reg->stride, reg->size};
    }
    return VK_SUCCESS;
}

/* Populate a multi-slot SBT from pre-fetched pipeline shader group handles, mapping each
 * Metal IFT slot s in [0, slot_count) to pipeline hit group slot_hit_groups[s] in [0, hit_group_count). */
static inline VkResult rdna4rtr_rt_sbt_build_from_handles(
    const rdna4rtr_sbt_limits *limits,
    const uint8_t *group_handles, uint32_t total_groups,
    uint32_t hit_group_count, uint32_t callable_count,
    const uint32_t *slot_hit_groups, uint32_t slot_count,
    VkDeviceAddress address, VkDeviceSize capacity, uint8_t *data,
    VkStridedDeviceAddressRegionKHR regions[RDNA4RTR_SBT_SECTION_COUNT]) {
    if (!limits || !group_handles || !data || !regions ||
        !limits->handle_bytes ||
        total_groups != 2u + hit_group_count + callable_count ||
        (slot_count && (!slot_hit_groups || !hit_group_count))) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (uint32_t s = 0u; s < slot_count; ++s) {
        if (slot_hit_groups[s] >= hit_group_count) return VK_ERROR_INITIALIZATION_FAILED;
    }
    const rdna4rtr_sbt_section sections[RDNA4RTR_SBT_SECTION_COUNT] = {
        [RDNA4RTR_SBT_RAYGEN] = {1u, 0u},
        [RDNA4RTR_SBT_MISS] = {1u, 0u},
        [RDNA4RTR_SBT_HIT] = {slot_count, 0u},
        [RDNA4RTR_SBT_CALLABLE] = {callable_count, 0u},
    };
    rdna4rtr_sbt_layout layout;
    if (!rdna4rtr_sbt_plan(limits, sections, address, capacity, &layout)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const size_t hbytes = (size_t)limits->handle_bytes;
    memcpy(data + layout.regions[RDNA4RTR_SBT_RAYGEN].offset, group_handles, hbytes);
    regions[RDNA4RTR_SBT_RAYGEN] = (VkStridedDeviceAddressRegionKHR){
        address + layout.regions[RDNA4RTR_SBT_RAYGEN].offset,
        layout.regions[RDNA4RTR_SBT_RAYGEN].stride,
        layout.regions[RDNA4RTR_SBT_RAYGEN].size,
    };
    memcpy(data + layout.regions[RDNA4RTR_SBT_MISS].offset, group_handles + hbytes, hbytes);
    regions[RDNA4RTR_SBT_MISS] = (VkStridedDeviceAddressRegionKHR){
        address + layout.regions[RDNA4RTR_SBT_MISS].offset,
        layout.regions[RDNA4RTR_SBT_MISS].stride,
        layout.regions[RDNA4RTR_SBT_MISS].size,
    };
    if (slot_count) {
        const rdna4rtr_sbt_region *reg = &layout.regions[RDNA4RTR_SBT_HIT];
        for (uint32_t s = 0u; s < slot_count; ++s) {
            const uint32_t grp = 2u + slot_hit_groups[s];
            memcpy(data + reg->offset + (uint64_t)s * reg->stride,
                   group_handles + (size_t)grp * hbytes, hbytes);
        }
        regions[RDNA4RTR_SBT_HIT] = (VkStridedDeviceAddressRegionKHR){
            address + reg->offset, reg->stride, reg->size,
        };
    } else {
        regions[RDNA4RTR_SBT_HIT] = (VkStridedDeviceAddressRegionKHR){0, 0, 0};
    }
    if (callable_count) {
        const rdna4rtr_sbt_region *reg = &layout.regions[RDNA4RTR_SBT_CALLABLE];
        for (uint32_t c = 0u; c < callable_count; ++c) {
            const uint32_t grp = 2u + hit_group_count + c;
            memcpy(data + reg->offset + (uint64_t)c * reg->stride,
                   group_handles + (size_t)grp * hbytes, hbytes);
        }
        regions[RDNA4RTR_SBT_CALLABLE] = (VkStridedDeviceAddressRegionKHR){
            address + reg->offset, reg->stride, reg->size,
        };
    } else {
        regions[RDNA4RTR_SBT_CALLABLE] = (VkStridedDeviceAddressRegionKHR){0, 0, 0};
    }
    return VK_SUCCESS;
}

static inline VkResult rdna4rtr_triangle_pipeline(PFN_vkCreateRayTracingPipelinesKHR create,
    VkDevice device, VkPipelineCache cache, VkPipelineLayout layout, VkShaderModule raygen,
    VkShaderModule miss, VkShaderModule closest_hit, const char *entry, VkPipeline *pipeline) {
    const rdna4rtr_rt_hit_group_desc hit = {
        .procedural = false,
        .closest_hit = closest_hit,
        .closest_hit_entry = "main",
    };
    const rdna4rtr_rt_pipeline_desc desc = {
        .raygen = raygen,
        .raygen_entry = entry,
        .miss = miss,
        .miss_entry = "main",
        .hit_groups = &hit,
        .hit_group_count = 1u,
        .max_recursion_depth = 1u,
    };
    return rdna4rtr_rt_pipeline_create(create, device, cache, layout, &desc, pipeline);
}

static inline VkResult rdna4rtr_triangle_sbt(PFN_vkGetRayTracingShaderGroupHandlesKHR get_handles,
    VkDevice device, VkPipeline pipeline, const rdna4rtr_sbt_limits *limits,
    VkDeviceAddress address, VkDeviceSize capacity, uint8_t *data, VkStridedDeviceAddressRegionKHR regions[3]) {
    VkStridedDeviceAddressRegionKHR all[RDNA4RTR_SBT_SECTION_COUNT];
    VkResult result = rdna4rtr_rt_sbt_build(get_handles, device, pipeline, limits,
        1u, 0u, address, capacity, data, all);
    if (result != VK_SUCCESS) return result;
    regions[0] = all[RDNA4RTR_SBT_RAYGEN];
    regions[1] = all[RDNA4RTR_SBT_MISS];
    regions[2] = all[RDNA4RTR_SBT_HIT];
    return VK_SUCCESS;
}

#endif
