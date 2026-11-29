#ifndef GARNET_RT_TRIANGLE_PIPELINE_H
#define GARNET_RT_TRIANGLE_PIPELINE_H

#include <vulkan/vulkan.h>
#include <string.h>
#include "garnet_rt_sbt.h"

static inline bool rdna4rtr_triangle_requested(bool window_server, const char *mode) {
    return !window_server && mode && strcmp(mode, "1") == 0;
}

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

static inline VkResult rdna4rtr_triangle_pipeline(PFN_vkCreateRayTracingPipelinesKHR create,
    VkDevice device, VkPipelineCache cache, VkPipelineLayout layout, VkShaderModule raygen,
    VkShaderModule miss, VkShaderModule closest_hit, const char *entry, VkPipeline *pipeline) {
    const VkPipelineShaderStageCreateInfo stages[] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_RAYGEN_BIT_KHR, .module = raygen, .pName = entry},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_MISS_BIT_KHR, .module = miss, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, .module = closest_hit, .pName = "main"},
    };
    VkRayTracingShaderGroupCreateInfoKHR groups[3];
    for (uint32_t index = 0; index < 3; ++index) {
        groups[index] = (VkRayTracingShaderGroupCreateInfoKHR){
            .sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
            .type = index == 2 ? VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR :
                                VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
            .generalShader = index == 2 ? VK_SHADER_UNUSED_KHR : index,
            .closestHitShader = index == 2 ? index : VK_SHADER_UNUSED_KHR,
            .anyHitShader = VK_SHADER_UNUSED_KHR, .intersectionShader = VK_SHADER_UNUSED_KHR,
        };
    }
    const VkRayTracingPipelineCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
        .stageCount = 3, .pStages = stages, .groupCount = 3, .pGroups = groups,
        .maxPipelineRayRecursionDepth = 1, .layout = layout,
    };
    return create(device, VK_NULL_HANDLE, cache, 1, &info, NULL, pipeline);
}

static inline VkResult rdna4rtr_triangle_sbt(PFN_vkGetRayTracingShaderGroupHandlesKHR get_handles,
    VkDevice device, VkPipeline pipeline, const rdna4rtr_sbt_limits *limits,
    VkDeviceAddress address, VkDeviceSize capacity, uint8_t *data, VkStridedDeviceAddressRegionKHR regions[3]) {
    const rdna4rtr_sbt_section sections[RDNA4RTR_SBT_SECTION_COUNT] = {{1, 0}, {1, 0}, {1, 0}, {0, 0}};
    rdna4rtr_sbt_layout layout;
    if (!rdna4rtr_sbt_plan(limits, sections, address, capacity, &layout)) return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t index = 0; index < 3; ++index) {
        const rdna4rtr_sbt_region *record = &layout.regions[index];
        VkResult result = get_handles(device, pipeline, index, 1, limits->handle_bytes, data + record->offset);
        if (result != VK_SUCCESS) return result;
        regions[index] = (VkStridedDeviceAddressRegionKHR){address + record->offset, record->stride, record->size};
    }
    return VK_SUCCESS;
}

#endif
