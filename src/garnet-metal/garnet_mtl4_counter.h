#pragma once
#include <stdbool.h>
#include <vulkan/vulkan.h>

static inline bool rdna4mtl4_feedback_times(const uint64_t ticks[2], uint64_t calibration_ticks,
    uint32_t bits, double period, double host_ns, double out[2]) {
    if (!bits || bits > 64 || !(period > 0.0)) return false;
    const uint64_t mask = UINT64_MAX >> (64 - bits);
    const double begin = ((calibration_ticks - ticks[0]) & mask) * period;
    const double end = ((calibration_ticks - ticks[1]) & mask) * period;
    if (!(end <= begin && begin < host_ns)) return false;
    out[0] = host_ns - begin;
    out[1] = host_ns - end;
    return true;
}

static inline bool rdna4mtl4_feedback_window_times(const uint64_t ticks[2], uint32_t bits,
    double period, uint64_t submit_ns, uint64_t retired_ns, double out[2]) {
    if (!bits || bits > 64 || !(period > 0.0) || retired_ns < submit_ns) return false;
    const uint64_t mask = UINT64_MAX >> (64 - bits);
    const double gpu_ns = (double)((ticks[1] - ticks[0]) & mask) * period;
    const double window_ns = (double)(retired_ns - submit_ns);
    if (!(gpu_ns >= 0.0) || gpu_ns > window_ns + 2000000.0) return false;
    const double duration = gpu_ns <= window_ns ? gpu_ns : window_ns;
    out[1] = (double)retired_ns;
    out[0] = (double)retired_ns - duration;
    return true;
}

typedef struct {
    VkCommandPool pool;
    VkQueryPool queries;
    VkCommandBuffer commands[2];
} rdna4mtl4_timing;

static inline void rdna4mtl4_timing_close(VkDevice device, rdna4mtl4_timing timing) {
    if (timing.pool) vkDestroyCommandPool(device, timing.pool, NULL);
    if (timing.queries) vkDestroyQueryPool(device, timing.queries, NULL);
}

static inline bool rdna4mtl4_timing_open(VkDevice device, uint32_t queue_family,
    PFN_vkCmdWriteTimestamp2 write_timestamp, rdna4mtl4_timing *out) {
    rdna4mtl4_timing timing = {0};
    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = queue_family};
    const VkQueryPoolCreateInfo queries = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
    if (vkCreateCommandPool(device, &pool, NULL, &timing.pool) != VK_SUCCESS ||
        vkCreateQueryPool(device, &queries, NULL, &timing.queries) != VK_SUCCESS) goto fail;
    const VkCommandBufferAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = timing.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
    if (vkAllocateCommandBuffers(device, &allocation, timing.commands) != VK_SUCCESS) goto fail;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    for (uint32_t index = 0; index < 2; ++index) {
        VkCommandBuffer command = timing.commands[index];
        if (vkBeginCommandBuffer(command, &begin) != VK_SUCCESS) goto fail;
        if (!index) vkCmdResetQueryPool(command, timing.queries, 0, 2);
        write_timestamp(command, index ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
            timing.queries, index);
        if (vkEndCommandBuffer(command) != VK_SUCCESS) goto fail;
    }
    *out = timing;
    return true;
fail:
    rdna4mtl4_timing_close(device, timing);
    return false;
}

static inline void rdna4mtl4_record_timestamp(VkCommandBuffer command, VkQueryPool pool, uint32_t index,
                                             VkBuffer destination, VkDeviceSize offset,
                                             PFN_vkCmdWriteTimestamp2 write_timestamp,
                                             PFN_vkCmdCopyQueryPoolResults copy_results) {
    vkCmdResetQueryPool(command, pool, index, 1);
    write_timestamp(command, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool, index);
    copy_results(command, pool, index, 1, destination, offset, sizeof(uint64_t),
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
}
