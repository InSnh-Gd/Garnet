#include "garnet_vt_import.h"

#define VulkanProc(context, name) ((PFN_##name)(context)->proc((context)->device, #name))

VkDeviceMemory garnet_vt_cache_acquire(struct garnet_vt_import_device *device, struct garnet_vt_import_key key, uint32_t types) {
    for (size_t index = 0; index < sizeof device->entries / sizeof device->entries[0]; ++index) {
        struct garnet_vt_import_entry *entry = &device->entries[index];
        if (entry->memory && entry->key.id == key.id && entry->key.base == key.base && entry->key.bytes == key.bytes &&
            (types & (1u << entry->type))) {
            ++entry->refs;
            entry->age = ++device->age;
            return entry->memory;
        }
    }
    return VK_NULL_HANDLE;
}

struct garnet_vt_import_entry *garnet_vt_cache_reserve(struct garnet_vt_import_device *device, uint64_t bytes,
                                                    struct garnet_vt_import_entry *evicted) {
    const uint64_t budget = 128ull << 20;
    uint64_t live = 0;
    struct garnet_vt_import_entry *empty = NULL, *victim = NULL;
    *evicted = (struct garnet_vt_import_entry){0};
    for (size_t index = 0; index < sizeof device->entries / sizeof device->entries[0]; ++index) {
        struct garnet_vt_import_entry *entry = &device->entries[index];
        if (!entry->memory) { empty = entry; continue; }
        live += entry->key.bytes;
        if (!entry->refs && (!victim || entry->age < victim->age)) victim = entry;
    }
    if (empty && bytes <= budget - live) return empty;
    if (!victim) return NULL;
    *evicted = *victim;
    *victim = (struct garnet_vt_import_entry){0};
    return bytes <= budget - (live - evicted->key.bytes) ? victim : NULL;
}

void garnet_vt_cache_unref(struct garnet_vt_import_device *device, VkDeviceMemory memory) {
    for (size_t index = 0; index < sizeof device->entries / sizeof device->entries[0]; ++index) {
        struct garnet_vt_import_entry *entry = &device->entries[index];
        if (entry->memory == memory && entry->refs) {
            --entry->refs;
            entry->age = ++device->age;
            return;
        }
    }
}

static void evict(struct garnet_vt_import_device *device, const struct garnet_vt_import_entry *entry) {
    VulkanProc(device, vkFreeMemory)(device->device, entry->memory, NULL);
    device->release(entry->owner);
}

bool garnet_vt_import_purge(struct garnet_vt_import_device *device) {
    pthread_mutex_lock(&device->lock);
    bool allIdle = true;
    for (size_t index = 0; index < sizeof device->entries / sizeof device->entries[0]; ++index) {
        struct garnet_vt_import_entry *entry = &device->entries[index];
        if (entry->refs) { allIdle = false; continue; }
        if (entry->memory) evict(device, entry);
        *entry = (struct garnet_vt_import_entry){0};
    }
    pthread_mutex_unlock(&device->lock);
    return allIdle;
}

static bool valid_host_range(const struct garnet_vt_import_device *device, uintptr_t base, uint64_t bytes) {
    return device->alignment >= 4096 && base && !(base & (device->alignment - 1)) &&
           garnet_vt_import_size(bytes, device->alignment) == bytes && bytes && base <= UINTPTR_MAX - bytes;
}

static VkResult import_memory(struct garnet_vt_import_device *device, struct garnet_vt_import_key key, const void *owner,
                              uint32_t allowedTypes, VkDeviceMemory *memory) {
    PFN_vkGetMemoryHostPointerPropertiesEXT getProperties = VulkanProc(device, vkGetMemoryHostPointerPropertiesEXT);
    PFN_vkAllocateMemory allocate = VulkanProc(device, vkAllocateMemory);
    if (!getProperties || !allocate || !VulkanProc(device, vkFreeMemory)) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (!owner || !key.id || !device->retain || !device->release) return VK_ERROR_INVALID_EXTERNAL_HANDLE;

    pthread_mutex_lock(&device->lock);
    *memory = garnet_vt_cache_acquire(device, key, allowedTypes);
    if (*memory) { pthread_mutex_unlock(&device->lock); return VK_SUCCESS; }

    struct garnet_vt_import_entry *slot = NULL, evicted;
    do {
        slot = garnet_vt_cache_reserve(device, key.bytes, &evicted);
        if (evicted.memory) evict(device, &evicted);
    } while (!slot && evicted.memory);
    if (!slot) { pthread_mutex_unlock(&device->lock); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }

    const VkExternalMemoryHandleTypeFlagBits handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkMemoryHostPointerPropertiesEXT properties = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    VkResult result = getProperties(device->device, handle, (const void *)key.base, &properties);
    const uint32_t types = allowedTypes & properties.memoryTypeBits;
    if (result == VK_SUCCESS && !types) result = VK_ERROR_INVALID_EXTERNAL_HANDLE;
    if (result == VK_SUCCESS) {
        const VkImportMemoryHostPointerInfoEXT import = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
            .handleType = handle, .pHostPointer = (void *)key.base };
        const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
            .allocationSize = key.bytes, .memoryTypeIndex = (uint32_t)__builtin_ctz(types) };
        result = allocate(device->device, &info, NULL, memory);
        if (result == VK_SUCCESS) {
            device->retain(owner);
            *slot = (struct garnet_vt_import_entry){ .key = key, .memory = *memory, .owner = owner,
                .type = info.memoryTypeIndex, .refs = 1, .age = ++device->age };
        }
    }
    pthread_mutex_unlock(&device->lock);
    return result;
}

VkResult garnet_vt_import_linear(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                VkImage image, VkDeviceMemory *memory) {
    *memory = VK_NULL_HANDLE;
    const uint64_t bytes = garnet_vt_import_size(surface->layout.bytes, device->alignment);
    struct garnet_vt_plane planes[2];
    const uint32_t count = garnet_vt_planes(&surface->layout, planes);
    if (!count || bytes > RDNA4N_IMPORT_MAX_BO || !valid_host_range(device, surface->base, bytes))
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    PFN_vkGetImageSubresourceLayout getLayout = VulkanProc(device, vkGetImageSubresourceLayout);
    PFN_vkGetImageMemoryRequirements2 getRequirements = VulkanProc(device, vkGetImageMemoryRequirements2);
    PFN_vkBindImageMemory bind = VulkanProc(device, vkBindImageMemory);
    if (!getLayout || !getRequirements || !bind) return VK_ERROR_INITIALIZATION_FAILED;
    VkSubresourceLayout layouts[2] = {0};
    for (uint32_t index = 0; index < count; ++index) {
        const VkImageSubresource subresource = { .aspectMask = planes[index].aspect };
        getLayout(device->device, image, &subresource, &layouts[index]);
    }
    if (!garnet_vt_direct_layout(&surface->layout, layouts, device->alignment)) return VK_ERROR_FORMAT_NOT_SUPPORTED;

    const VkImageMemoryRequirementsInfo2 query = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = image };
    VkMemoryDedicatedRequirements dedicated = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 req = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated };
    getRequirements(device->device, &query, &req);
    if (dedicated.requiresDedicatedAllocation || req.memoryRequirements.size > bytes)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    VkDeviceMemory imported = VK_NULL_HANDLE;
    const struct garnet_vt_import_key key = { .id = surface->id, .base = surface->base, .bytes = bytes };
    VkResult result = import_memory(device, key, surface->owner, req.memoryRequirements.memoryTypeBits, &imported);
    if (result != VK_SUCCESS) return result;
    result = bind(device->device, image, imported, 0);
    if (result != VK_SUCCESS) garnet_vt_release_memory(device, imported);
    else *memory = imported;
    return result;
}

static VkResult import_transfer(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                const struct garnet_vt_transfer *plan, bool toSurface,
                                struct garnet_vt_buffer_transfer *transfer) {
    PFN_vkCreateBuffer create = VulkanProc(device, vkCreateBuffer);
    PFN_vkGetBufferMemoryRequirements2 getRequirements = VulkanProc(device, vkGetBufferMemoryRequirements2);
    PFN_vkBindBufferMemory bind = VulkanProc(device, vkBindBufferMemory);
    PFN_vkDestroyBuffer destroy = VulkanProc(device, vkDestroyBuffer);
    if (!create || !getRequirements || !bind || !destroy) return VK_ERROR_INITIALIZATION_FAILED;

    const VkExternalMemoryBufferCreateInfo external = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    const VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &external,
        .size = plan->importSize, .usage = toSurface ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VkBuffer buffer = VK_NULL_HANDLE;
    VkResult result = create(device->device, &info, NULL, &buffer);
    if (result != VK_SUCCESS) return result;
    const VkBufferMemoryRequirementsInfo2 query = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2, .buffer = buffer };
    VkMemoryDedicatedRequirements dedicated = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 req = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated };
    getRequirements(device->device, &query, &req);
    VkDeviceMemory imported = VK_NULL_HANDLE;
    if (dedicated.requiresDedicatedAllocation || req.memoryRequirements.size > plan->importSize) {
        result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    } else {
        const struct garnet_vt_import_key key = { .id = surface->id, .base = surface->base + plan->importOffset,
            .bytes = plan->importSize };
        result = import_memory(device, key, surface->owner, req.memoryRequirements.memoryTypeBits, &imported);
        if (result == VK_SUCCESS) result = bind(device->device, buffer, imported, 0);
    }
    if (result != VK_SUCCESS) {
        destroy(device->device, buffer, NULL);
        if (imported) garnet_vt_release_memory(device, imported);
        return result;
    }
    *transfer = (struct garnet_vt_buffer_transfer){ .buffer = buffer, .memory = imported, .copy = plan->copy };
    return VK_SUCCESS;
}

void garnet_vt_release_memory(struct garnet_vt_import_device *device, VkDeviceMemory memory) {
    pthread_mutex_lock(&device->lock);
    garnet_vt_cache_unref(device, memory);
    pthread_mutex_unlock(&device->lock);
}

static void release_transfers(struct garnet_vt_import_device *device, struct garnet_vt_transfer_batch *batch) {
    PFN_vkDestroyBuffer destroy = VulkanProc(device, vkDestroyBuffer);
    while (batch->count) {
        struct garnet_vt_buffer_transfer *transfer = &batch->transfers[--batch->count];
        destroy(device->device, transfer->buffer, NULL);
        garnet_vt_release_memory(device, transfer->memory);
    }
    batch->commands = VK_NULL_HANDLE;
}

VkResult garnet_vt_record_transfer(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                  VkCommandBuffer commands, VkImage image, VkImageLayout layout, bool toSurface,
                                  struct garnet_vt_transfer_batch *batch) {
    if (batch->count || !commands || !image) return VK_ERROR_INITIALIZATION_FAILED;
    const VkImageLayout transferLayout = toSurface ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (layout != transferLayout && layout != VK_IMAGE_LAYOUT_GENERAL) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    PFN_vkCmdCopyImageToBuffer download = toSurface ? VulkanProc(device, vkCmdCopyImageToBuffer) : NULL;
    PFN_vkCmdCopyBufferToImage upload = toSurface ? NULL : VulkanProc(device, vkCmdCopyBufferToImage);
    if (!download && !upload) return VK_ERROR_INITIALIZATION_FAILED;

    const uint64_t bytes = garnet_vt_import_size(surface->layout.bytes, device->alignment);
    struct garnet_vt_plane planes[2];
    const uint32_t count = garnet_vt_planes(&surface->layout, planes);
    if (!count || !valid_host_range(device, surface->base, bytes)) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    for (uint32_t plane = 0; plane < count; ++plane) {
        for (uint32_t row = 0; row < planes[plane].height;) {
            struct garnet_vt_transfer plan;
            VkResult result = VK_ERROR_INVALID_EXTERNAL_HANDLE;
            if (batch->count == sizeof(batch->transfers) / sizeof(batch->transfers[0])) {
                result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            } else if (garnet_vt_transfer_rows(&surface->layout, device->alignment, plane, row, &plan)) {
                result = import_transfer(device, surface, &plan, toSurface, &batch->transfers[batch->count]);
            }
            if (result != VK_SUCCESS) {
                release_transfers(device, batch);
                return result;
            }
            ++batch->count;
            row += plan.copy.imageExtent.height;
        }
    }

    for (uint32_t index = 0; index < batch->count; ++index) {
        const struct garnet_vt_buffer_transfer *transfer = &batch->transfers[index];
        if (download) download(commands, image, layout, transfer->buffer, 1, &transfer->copy);
        else upload(commands, transfer->buffer, image, layout, 1, &transfer->copy);
    }
    batch->commands = commands;
    return VK_SUCCESS;
}

VkResult garnet_vt_submit_frame(const struct garnet_video_device *device, struct garnet_vt_frame *frame,
                                VkCommandBuffer videoCommands, VkSemaphore timeline, uint64_t firstSignal) {
    const bool transfer = frame->transfers.count != 0;
    if (!frame->image || frame->timeline || !device->submit || !device->videoQueue || !videoCommands || !timeline ||
        !firstSignal || (transfer && (!device->graphicsQueue || !frame->transfers.commands || firstSignal == UINT64_MAX)))
        return VK_ERROR_INITIALIZATION_FAILED;
    const uint32_t steps = transfer ? 2 : 1;
    for (uint32_t step = 0; step < steps; ++step) {
        const bool copy = transfer && (frame->toSurface ? step == 1 : step == 0);
        const VkQueue queue = copy ? device->graphicsQueue : device->videoQueue;
        const VkCommandBuffer commands = copy ? frame->transfers.commands : videoCommands;
        const VkPipelineStageFlags waitStage = copy ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        const uint64_t signalValue = firstSignal + step;
        const VkTimelineSemaphoreSubmitInfo signal = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .waitSemaphoreValueCount = step, .pWaitSemaphoreValues = &firstSignal,
            .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &signalValue };
        const VkSubmitInfo request = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &signal,
            .waitSemaphoreCount = step, .pWaitSemaphores = &timeline, .pWaitDstStageMask = &waitStage,
            .commandBufferCount = 1, .pCommandBuffers = &commands, .signalSemaphoreCount = 1, .pSignalSemaphores = &timeline };
        const VkResult result = device->submit(queue, 1, &request, VK_NULL_HANDLE);
        if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST) {
            frame->timeline = timeline;
            frame->value = signalValue;
        }
        if (result != VK_SUCCESS) return result;
    }
    return VK_SUCCESS;
}

VkResult garnet_vt_retire_frame(struct garnet_vt_import_device *device, struct garnet_vt_frame *frame, uint64_t timeout) {
    if (frame->timeline) {
        PFN_vkWaitSemaphores wait = VulkanProc(device, vkWaitSemaphores);
        if (!wait) return VK_ERROR_INITIALIZATION_FAILED;
        const VkSemaphoreWaitInfo info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1, .pSemaphores = &frame->timeline, .pValues = &frame->value };
        const VkResult result = wait(device->device, &info, timeout);
        if (result != VK_SUCCESS) return result;
        frame->timeline = VK_NULL_HANDLE;
        frame->value = 0;
    }
    if (frame->transfers.count) release_transfers(device, &frame->transfers);
    return VK_SUCCESS;
}

VkResult garnet_vt_prepare_frame(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                 VkImage linear, VkImage packed, VkCommandBuffer commands, bool toSurface,
                                 struct garnet_vt_frame *frame) {
    *frame = (struct garnet_vt_frame){ .toSurface = toSurface };
    if (linear) {
        const VkResult direct = garnet_vt_import_linear(device, surface, linear, &frame->directMemory);
        if (direct == VK_SUCCESS) {
            frame->image = linear;
            return VK_SUCCESS;
        }
        if (!packed || (direct != VK_ERROR_FORMAT_NOT_SUPPORTED && direct != VK_ERROR_INVALID_EXTERNAL_HANDLE))
            return direct;
    }
    if (!packed) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkImageLayout layout = toSurface ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkResult transferred = garnet_vt_record_transfer(device, surface, commands, packed, layout, toSurface, &frame->transfers);
    if (transferred == VK_SUCCESS) frame->image = packed;
    return transferred;
}
