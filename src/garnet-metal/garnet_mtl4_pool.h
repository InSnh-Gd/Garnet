#ifndef GARNET_MTL4_POOL_H
#define GARNET_MTL4_POOL_H

#include <stdlib.h>

#include "garnet_mtl4_pure.h"

typedef struct {
    VkCommandPool commands;
    VkCommandBuffer *arena;
    size_t capacity, count, used;
    bool recording;
    rdna4mtl4_allocator lifecycle;
} rdna4mtl4_pool;

static inline VkResult rdna4mtl4_pool_open(rdna4mtl4_pool *pool, VkDevice device, uint32_t family) {
    const VkCommandPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family};
    return vkCreateCommandPool(device, &info, NULL, &pool->commands);
}

static inline void rdna4mtl4_pool_close(rdna4mtl4_pool *pool, VkDevice device) {
    vkDestroyCommandPool(device, pool->commands, NULL);
    free(pool->arena);
}

static inline VkResult rdna4mtl4_pool_begin(rdna4mtl4_pool *pool, VkDevice device,
    rdna4mtl4_command *recording, VkCommandBuffer *command) {
    rdna4mtl4_command next = *recording;
    if (pool->recording || !rdna4mtl4_command_begin(&next, &pool->lifecycle)) return VK_NOT_READY;

    VkResult result = VK_SUCCESS;
    if (pool->used == pool->count) {
        if (pool->count == pool->capacity) {
            size_t capacity = pool->capacity ? pool->capacity * 2 : 4;
            VkCommandBuffer *arena = capacity <= SIZE_MAX / sizeof(*arena) ?
                realloc(pool->arena, capacity * sizeof(*arena)) : NULL;
            if (!arena) result = VK_ERROR_OUT_OF_HOST_MEMORY;
            else {
                pool->arena = arena;
                pool->capacity = capacity;
            }
        }
        if (result == VK_SUCCESS) {
            const VkCommandBufferAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = pool->commands, .commandBufferCount = 1};
            result = vkAllocateCommandBuffers(device, &info, &pool->arena[pool->count]);
            if (result == VK_SUCCESS) ++pool->count;
        }
    }
    if (result == VK_SUCCESS) {
        const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        result = vkBeginCommandBuffer(pool->arena[pool->used], &info);
    }
    if (result != VK_SUCCESS) {
        rdna4mtl4_command_discard(&next);
        return result;
    }
    *recording = next;
    *command = pool->arena[pool->used++];
    pool->recording = true;
    return VK_SUCCESS;
}

static inline VkResult rdna4mtl4_pool_end(rdna4mtl4_pool *pool, rdna4mtl4_command *recording, VkCommandBuffer command) {
    const VkResult result = vkEndCommandBuffer(command);
    if (result == VK_SUCCESS) rdna4mtl4_command_end(recording);
    else rdna4mtl4_command_discard(recording);
    pool->recording = false;
    return result;
}

static inline VkResult rdna4mtl4_pool_reset(rdna4mtl4_pool *pool, VkDevice device) {
    rdna4mtl4_allocator next = pool->lifecycle;
    if (!rdna4mtl4_allocator_reset(&next)) return VK_NOT_READY;
    const VkResult result = vkResetCommandPool(device, pool->commands, 0);
    if (result == VK_SUCCESS) {
        pool->lifecycle = next;
        pool->used = 0;
    }
    return result;
}

static inline VkResult rdna4mtl4_submit(VkQueue queue, uint32_t count, const VkCommandBuffer *commands, VkFence fence) {
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = count, .pCommandBuffers = commands};
    return vkQueueSubmit(queue, 1, &submit, fence);
}

#endif
