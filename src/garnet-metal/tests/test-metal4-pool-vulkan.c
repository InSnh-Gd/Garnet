#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include <time.h>
#include <vulkan/vulkan.h>

#include "../garnet_mtl4_pool.h"
#include "../garnet_mtl4_counter.h"

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

int main(void) {
    double times[2];
    const uint64_t samples[] = {UINT32_MAX - 9, 5};
    assert(rdna4mtl4_feedback_times(samples, 15, 32, 2.0, 1000, times));
    assert(times[0] == 950 && times[1] == 980);
    assert(!rdna4mtl4_feedback_times((const uint64_t[]){5, UINT32_MAX - 9}, 15, 32, 2.0, 1000, times));
    assert(!rdna4mtl4_feedback_times(samples, 15, 32, 2.0, 25, times));
    // Window-anchored host clock fallback: wraparound, small-skew clamp, and inverted/corrupt rejection.
    assert(rdna4mtl4_feedback_window_times(samples, 32, 2.0, 1000, 1100, times));
    assert(times[0] == 1070 && times[1] == 1100);
    assert(rdna4mtl4_feedback_window_times(samples, 32, 10.0, 1000, 1100, times));
    assert(times[0] == 1000 && times[1] == 1100);
    assert(!rdna4mtl4_feedback_window_times((const uint64_t[]){5, UINT32_MAX - 9}, 32, 2.0, 1000, 1100, times));
    assert(!rdna4mtl4_feedback_window_times(samples, 32, 2.0, 1100, 1000, times));
    VkInstance instance;
    assert(vkCreateInstance(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .apiVersion = VK_API_VERSION_1_4}}, NULL, &instance) == VK_SUCCESS);
    uint32_t count = 1;
    VkPhysicalDevice physical;
    assert(vkEnumeratePhysicalDevices(instance, &count, &physical) == VK_SUCCESS && count == 1);
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    assert(properties.apiVersion >= VK_API_VERSION_1_4);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    assert(families);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
    assert(family < count);
    const uint32_t timestamp_bits = families[family].timestampValidBits;
    assert(timestamp_bits);
    free(families);
    VkDevice device;
    assert(vkCreateDevice(physical, &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &(VkPhysicalDeviceSynchronization2Features){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
            .synchronization2 = VK_TRUE},
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &(const float){1.0f}}}, NULL, &device) == VK_SUCCESS);
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    rdna4mtl4_pool pool = {0};
    assert(rdna4mtl4_pool_open(&pool, device, family) == VK_SUCCESS);

    VkBuffer buffer;
    const VkDeviceSize bytes = 128;
    assert(vkCreateBuffer(device, &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT}, NULL, &buffer) == VK_SUCCESS);
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
    const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < memory_properties.memoryTypeCount && (!(requirements.memoryTypeBits & (1u << type)) ||
           (memory_properties.memoryTypes[type].propertyFlags & flags) != flags)) ++type;
    assert(type < memory_properties.memoryTypeCount);
    VkDeviceMemory memory;
    assert(vkAllocateMemory(device, &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size, .memoryTypeIndex = type}, NULL, &memory) == VK_SUCCESS);
    assert(vkBindBufferMemory(device, buffer, memory, 0) == VK_SUCCESS);
    void *mapped;
    assert(vkMapMemory(device, memory, 0, bytes, 0, &mapped) == VK_SUCCESS);
    VkQueryPool counters;
    assert(vkCreateQueryPool(device, &(VkQueryPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2}, NULL, &counters) == VK_SUCCESS);

    VkFence fence;
    assert(vkCreateFence(device, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL, &fence) == VK_SUCCESS);
    VkCommandBuffer original[2] = {0};
    for (uint32_t frame = 0; frame < 3; ++frame) {
        VkCommandBuffer commands[2];
        rdna4mtl4_command recorded[2] = {0};
        const uint32_t expected = UINT32_C(0x986acef0) + frame;
        for (uint32_t index = 0; index < 2; ++index) {
            assert(rdna4mtl4_pool_begin(&pool, device, &recorded[index], &commands[index]) == VK_SUCCESS);
            if (!frame) original[index] = commands[index];
            else assert(original[index] == commands[index]);
            assert(rdna4mtl4_pool_reset(&pool, device) == VK_NOT_READY);
            if (index) vkCmdPipelineBarrier(commands[index], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 1, &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT}, 0, NULL, 0, NULL);
            vkCmdFillBuffer(commands[index], buffer, 16, bytes - 16, index ? expected : 0);
            rdna4mtl4_record_timestamp(commands[index], counters, index, buffer, index * sizeof(uint64_t),
                vkCmdWriteTimestamp2, vkCmdCopyQueryPoolResults);
            assert(rdna4mtl4_pool_end(&pool, &recorded[index], commands[index]) == VK_SUCCESS);
            assert(rdna4mtl4_command_submit(&recorded[index]));
        }
        rdna4mtl4_timing timing;
        assert(rdna4mtl4_timing_open(device, family, vkCmdWriteTimestamp2, &timing));
        const VkCommandBuffer timed[] = {timing.commands[0], commands[0], commands[1], timing.commands[1]};
        const uint64_t submit_ns = monotonic_ns();
        assert(rdna4mtl4_submit(queue, 4, timed, fence) == VK_SUCCESS);
        assert(rdna4mtl4_pool_reset(&pool, device) == VK_NOT_READY);
        assert(vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000) == VK_SUCCESS);
        const uint64_t retired_ns = monotonic_ns();
        const uint64_t *timestamps = mapped;
        assert(timestamps[0] && timestamps[1] >= timestamps[0]);
        uint64_t batch[2];
        assert(vkGetQueryPoolResults(device, timing.queries, 0, 2, sizeof(batch), batch, sizeof(*batch),
            VK_QUERY_RESULT_64_BIT) == VK_SUCCESS);
        assert(batch[0] && batch[0] <= timestamps[0] && batch[1] >= timestamps[1]);
        double host_times[2] = {0};
        assert(rdna4mtl4_feedback_window_times(batch, timestamp_bits, properties.limits.timestampPeriod,
            submit_ns, retired_ns, host_times));
        assert(host_times[0] >= (double)submit_ns && host_times[0] <= host_times[1] && host_times[1] == (double)retired_ns);
        rdna4mtl4_timing_close(device, timing);
        for (size_t index = 4; index < bytes / sizeof(uint32_t); ++index)
            assert(((const uint32_t *)mapped)[index] == expected);
        for (uint32_t index = 0; index < 2; ++index) assert(rdna4mtl4_command_retire(&recorded[index]));
        assert(rdna4mtl4_pool_reset(&pool, device) == VK_SUCCESS);
        assert(vkResetFences(device, 1, &fence) == VK_SUCCESS);
    }
    vkDestroyFence(device, fence, NULL);
    vkDestroyQueryPool(device, counters, NULL);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    rdna4mtl4_pool_close(&pool, device);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    puts("Metal 4 allocator reuse and tail-fence submission matched 84/84 words and 6 timestamps within 3 GPU intervals");
}
