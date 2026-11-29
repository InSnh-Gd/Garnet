#pragma once

#include <pthread.h>
#include "garnet_video_device.h"
#include "garnet_vt_surface_layout.h"

struct garnet_vt_import_key {
    uint32_t id;
    uintptr_t base;
    uint64_t bytes;
};

struct garnet_vt_import_entry {
    struct garnet_vt_import_key key;
    VkDeviceMemory memory;
    const void *owner;
    uint32_t type, refs;
    uint64_t age;
};

struct garnet_vt_import_device {
    VkDevice device;
    PFN_vkGetDeviceProcAddr proc;
    uint64_t alignment;
    void (*retain)(const void *);
    void (*release)(const void *);
    pthread_mutex_t lock;
    uint64_t age;
    struct garnet_vt_import_entry entries[16];
};

struct garnet_vt_surface {
    struct garnet_vt_layout layout;
    uint32_t id;
    uintptr_t base;
    const void *owner;
};

struct garnet_vt_buffer_transfer {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkBufferImageCopy copy;
};

struct garnet_vt_transfer_batch {
    struct garnet_vt_buffer_transfer transfers[16];
    uint32_t count;
    VkCommandBuffer commands;
};

struct garnet_vt_frame {
    VkImage image;
    VkDeviceMemory directMemory;
    struct garnet_vt_transfer_batch transfers;
    VkSemaphore timeline;
    uint64_t value;
    bool toSurface;
};

VkResult garnet_vt_prepare_frame(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                 VkImage linear, VkImage packed, VkCommandBuffer commands, bool toSurface,
                                 struct garnet_vt_frame *frame);

VkDeviceMemory garnet_vt_cache_acquire(struct garnet_vt_import_device *device, struct garnet_vt_import_key key, uint32_t types);
struct garnet_vt_import_entry *garnet_vt_cache_reserve(struct garnet_vt_import_device *device, uint64_t bytes,
                                                    struct garnet_vt_import_entry *evicted);
void garnet_vt_cache_unref(struct garnet_vt_import_device *device, VkDeviceMemory memory);
bool garnet_vt_import_purge(struct garnet_vt_import_device *device);

VkResult garnet_vt_import_linear(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                VkImage image, VkDeviceMemory *memory);
void garnet_vt_release_memory(struct garnet_vt_import_device *device, VkDeviceMemory memory);
VkResult garnet_vt_record_transfer(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                  VkCommandBuffer commands, VkImage image, VkImageLayout layout, bool toSurface,
                                  struct garnet_vt_transfer_batch *batch);
VkResult garnet_vt_submit_frame(const struct garnet_video_device *device, struct garnet_vt_frame *frame,
                                VkCommandBuffer videoCommands, VkSemaphore timeline, uint64_t firstSignal);
VkResult garnet_vt_retire_frame(struct garnet_vt_import_device *device, struct garnet_vt_frame *frame, uint64_t timeout);
