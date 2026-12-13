#pragma once

#include <pthread.h>
#include "garnet_video_device.h"
#include "garnet_vt_surface_layout.h"

#define GARNET_VT_IMPORT_SLOTS          24u
/* Fits a full 24-surface 4K 10-bit P010 ('x420', ~25-26 MiB/surface) reorder + display pool
 * without per-frame LRU eviction / n1c_bo_free own_wait thrashing. */
#define GARNET_VT_IMPORT_BUDGET         (768ull << 20)
/* Process-wide cap across all active sessions so multiple decoders cannot exhaust the
 * kernel's shared system-memory quota (gSysHeldBytes). */
#define GARNET_VT_PROCESS_IMPORT_BUDGET (768ull << 20)

struct garnet_vt_import_key {
    uint32_t id;
    uintptr_t base;
    uint64_t bytes;
};

struct garnet_vt_import_entry {
    struct garnet_vt_import_key key;
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkBufferUsageFlags usage;
    const void *owner;
    uint32_t type, refs;
    uint64_t age;
    uint64_t globalAge;
    bool accounted;
};

struct garnet_vt_staging {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapping;
    VkDeviceSize bytes;
    bool coherent;
};

struct garnet_vt_import_cleanup_node;

struct garnet_vt_import_cleanup {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_cond_t drainedCond;
    pthread_t thread;
    bool initialized;
    bool threadStarted;
    bool stopping;
    uint32_t inFlight;
    struct garnet_vt_import_cleanup_node *head;
    struct garnet_vt_import_cleanup_node *tail;
    uint64_t asyncEnqueued;
    uint64_t asyncDestroyed;
};

struct garnet_vt_import_device {
    VkInstance instance;
    VkPhysicalDevice physicalDevice;
    VkDevice device;
    PFN_vkGetInstanceProcAddr instanceProc;
    PFN_vkGetDeviceProcAddr proc;
    uint64_t alignment;
    void (*retain)(const void *);
    void (*release)(const void *);
    void *(*lockSurface)(const void *, bool readOnly);
    void (*unlockSurface)(const void *, bool readOnly);
    pthread_mutex_t lock;
    uint64_t age;
    uint64_t hits, misses, evictions, stagingFallbacks;
    uint32_t liveEntryCount;
    uint32_t externalDestroysInFlight;
    bool registered;
    struct garnet_vt_import_device *regNext;
    struct garnet_vt_import_entry entries[GARNET_VT_IMPORT_SLOTS];
    struct garnet_vt_staging staging;
    struct garnet_vt_import_cleanup cleanup;
};

struct garnet_vt_surface {
    struct garnet_vt_layout layout;
    uint32_t id;
    uintptr_t base;
    const void *owner;
};

struct garnet_vt_transfer_batch {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkBufferImageCopy copies[2];
    uint32_t count;
    VkCommandBuffer commands;
    struct garnet_vt_import_entry evicted[GARNET_VT_IMPORT_SLOTS];
    uint32_t evictedCount;
    bool usesStaging;
    bool stagingRetained;
    bool directRetained;
    const void *directOwner;
    struct garnet_vt_surface stagingSurface;
    uint64_t stagingOffsets[2];
    uint32_t stagingPitches[2];
};

struct garnet_vt_frame {
    VkImage image;
    struct garnet_vt_transfer_batch transfers;
    VkSemaphore timeline;
    uint64_t value;
    bool toSurface;
    bool transferSubmitted;
};

VkResult garnet_vt_prepare_frame(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                 VkImage image, VkCommandBuffer commands, bool toSurface,
                                 struct garnet_vt_frame *frame);

VkDeviceMemory garnet_vt_cache_acquire(struct garnet_vt_import_device *device, struct garnet_vt_import_key key, uint32_t types);
struct garnet_vt_import_entry *garnet_vt_cache_reserve(struct garnet_vt_import_device *device, uint64_t bytes,
                                                       struct garnet_vt_import_entry *evicted);
void garnet_vt_cache_unref(struct garnet_vt_import_device *device, VkDeviceMemory memory);
bool garnet_vt_import_async_init(struct garnet_vt_import_device *device);
void garnet_vt_import_async_drain(struct garnet_vt_import_device *device);
bool garnet_vt_import_cache_destroy(struct garnet_vt_import_device *device);
bool garnet_vt_import_purge(struct garnet_vt_import_device *device);
uint64_t garnet_vt_import_process_held_bytes(void);

void garnet_vt_release_memory(struct garnet_vt_import_device *device, VkDeviceMemory memory);
VkResult garnet_vt_record_transfer(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                   VkCommandBuffer commands, VkImage image, VkImageLayout layout, bool toSurface,
                                   struct garnet_vt_transfer_batch *batch);
VkResult garnet_vt_submit_frame(const struct garnet_video_device *device, struct garnet_vt_frame *frame,
                                VkCommandBuffer videoCommands, VkSemaphore timeline, uint64_t firstSignal);
VkResult garnet_vt_submit_video_stage(const struct garnet_video_device *device, struct garnet_vt_frame *frame,
                                      VkCommandBuffer videoCommands, VkSemaphore timeline, uint64_t signalValue);
VkResult garnet_vt_submit_transfer_cmd(const struct garnet_video_device *device, VkCommandBuffer transferCommands,
                                       VkSemaphore timeline, uint64_t waitValue, uint64_t signalValue);
VkResult garnet_vt_submit_transfer_stage(const struct garnet_video_device *device, struct garnet_vt_frame *frame,
                                         VkSemaphore timeline, uint64_t waitValue, uint64_t signalValue);
VkResult garnet_vt_retire_frame(struct garnet_vt_import_device *device, struct garnet_vt_frame *frame, uint64_t timeout);
