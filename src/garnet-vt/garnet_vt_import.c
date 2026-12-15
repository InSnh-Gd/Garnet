#include "garnet_vt_import.h"

#include <stdlib.h>
#include <string.h>

#define VulkanProc(context, name) ((PFN_##name)(context)->proc((context)->device, #name))

/* Lock order: g_import_reg_lock -> device->lock. cleanup.lock is always a leaf lock. */
static pthread_mutex_t g_import_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_import_reg_cond = PTHREAD_COND_INITIALIZER;
static struct garnet_vt_import_device *g_import_reg_head = NULL;
static uint64_t g_import_held_bytes = 0;
static uint64_t g_import_global_age = 0;

static uint64_t next_global_age(void) {
    return __atomic_add_fetch(&g_import_global_age, 1ull, __ATOMIC_RELAXED);
}

static bool reserve_import_bytes(uint64_t bytes) {
    if (bytes > GARNET_VT_PROCESS_IMPORT_BUDGET) return false;
    uint64_t held = __atomic_load_n(&g_import_held_bytes, __ATOMIC_RELAXED);
    while (held <= GARNET_VT_PROCESS_IMPORT_BUDGET - bytes) {
        if (__atomic_compare_exchange_n(&g_import_held_bytes, &held, held + bytes, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return true;
    }
    return false;
}

static void account_held_sub(uint64_t bytes) {
    if (!bytes) return;
    uint64_t cur = __atomic_load_n(&g_import_held_bytes, __ATOMIC_RELAXED);
    for (;;) {
        const uint64_t next = cur >= bytes ? (cur - bytes) : 0ull;
        if (__atomic_compare_exchange_n(&g_import_held_bytes, &cur, next, true,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            return;
        }
    }
}

uint64_t garnet_vt_import_process_held_bytes(void) {
    return __atomic_load_n(&g_import_held_bytes, __ATOMIC_RELAXED);
}

static void reg_insert_locked(struct garnet_vt_import_device *device) {
    if (device->registered) return;
    device->regNext = g_import_reg_head;
    g_import_reg_head = device;
    device->registered = true;
}

static void reg_remove_if_empty_locked(struct garnet_vt_import_device *device) {
    if (!device->registered || device->liveEntryCount != 0u || device->externalDestroysInFlight != 0u)
        return;
    struct garnet_vt_import_device **link = &g_import_reg_head;
    while (*link) {
        if (*link == device) {
            *link = device->regNext;
            device->regNext = NULL;
            device->registered = false;
            return;
        }
        link = &(*link)->regNext;
    }
    device->registered = false;
}

static struct garnet_vt_import_entry *cache_find(struct garnet_vt_import_device *device,
                                                 struct garnet_vt_import_key key,
                                                 VkBufferUsageFlags usage, uint32_t types) {
    for (size_t index = 0; index < GARNET_VT_IMPORT_SLOTS; ++index) {
        struct garnet_vt_import_entry *entry = &device->entries[index];
        if (entry->memory && entry->key.id == key.id && entry->key.base == key.base &&
            entry->key.bytes == key.bytes && (!usage || (entry->usage & usage) == usage) &&
            (types & (1u << entry->type))) {
            ++entry->refs;
            entry->age = ++device->age;
            entry->globalAge = next_global_age();
            return entry;
        }
    }
    return NULL;
}

VkDeviceMemory garnet_vt_cache_acquire(struct garnet_vt_import_device *device, struct garnet_vt_import_key key, uint32_t types) {
    struct garnet_vt_import_entry *entry = cache_find(device, key, 0, types);
    return entry ? entry->memory : VK_NULL_HANDLE;
}

struct garnet_vt_import_entry *garnet_vt_cache_reserve(struct garnet_vt_import_device *device, uint64_t bytes,
                                                       struct garnet_vt_import_entry *evicted) {
    const uint64_t budget = GARNET_VT_IMPORT_BUDGET;
    uint64_t live = 0;
    struct garnet_vt_import_entry *empty = NULL, *victim = NULL;
    *evicted = (struct garnet_vt_import_entry){0};
    if (!bytes || bytes > budget) return NULL;
    for (size_t index = 0; index < GARNET_VT_IMPORT_SLOTS; ++index) {
        struct garnet_vt_import_entry *entry = &device->entries[index];
        if (!entry->memory) {
            if (!empty) empty = entry;
            continue;
        }
        live += entry->key.bytes;
        if (!entry->refs && (!victim || entry->age < victim->age)) victim = entry;
    }
    if (empty && live <= budget && bytes <= budget - live) return empty;
    if (!victim) return NULL;
    *evicted = *victim;
    *victim = (struct garnet_vt_import_entry){0};
    const uint64_t after = live >= evicted->key.bytes ? live - evicted->key.bytes : 0;
    return after <= budget && bytes <= budget - after ? victim : NULL;
}

void garnet_vt_cache_unref(struct garnet_vt_import_device *device, VkDeviceMemory memory) {
    for (size_t index = 0; index < GARNET_VT_IMPORT_SLOTS; ++index) {
        struct garnet_vt_import_entry *entry = &device->entries[index];
        if (entry->memory == memory && entry->refs) {
            --entry->refs;
            entry->age = ++device->age;
            entry->globalAge = next_global_age();
            return;
        }
    }
}

struct garnet_vt_import_cleanup_node {
    struct garnet_vt_import_entry entry;
    struct garnet_vt_import_cleanup_node *next;
};

static void destroy_entry(struct garnet_vt_import_device *device, const struct garnet_vt_import_entry *entry) {
    if (entry->buffer) {
        PFN_vkDestroyBuffer destroyBuffer = VulkanProc(device, vkDestroyBuffer);
        if (destroyBuffer) destroyBuffer(device->device, entry->buffer, NULL);
    }
    if (entry->memory) {
        PFN_vkFreeMemory freeMemory = VulkanProc(device, vkFreeMemory);
        if (freeMemory) freeMemory(device->device, entry->memory, NULL);
    }
    if (entry->accounted) account_held_sub(entry->key.bytes);
    if (entry->owner && device->release) device->release(entry->owner);
}

/* Destroys evicted host-import BOs off the serial decode retirement queue so
 * gem_va unmap / bo_free latency does not stall frame presentation. */
static void *import_cleanup_worker_main(void *arg) {
    struct garnet_vt_import_device *device = arg;
    struct garnet_vt_import_cleanup *c = &device->cleanup;
    for (;;) {
        pthread_mutex_lock(&c->lock);
        while (!c->stopping && !c->head)
            pthread_cond_wait(&c->cond, &c->lock);
        if (!c->head) {
            pthread_cond_broadcast(&c->drainedCond);
            pthread_mutex_unlock(&c->lock);
            return NULL;
        }
        struct garnet_vt_import_cleanup_node *batch = c->head;
        c->head = c->tail = NULL;
        ++c->inFlight;
        pthread_mutex_unlock(&c->lock);

        uint64_t destroyedNow = 0;
        while (batch) {
            struct garnet_vt_import_cleanup_node *node = batch;
            batch = node->next;
            destroy_entry(device, &node->entry);
            free(node);
            ++destroyedNow;
        }

        pthread_mutex_lock(&c->lock);
        --c->inFlight;
        c->asyncDestroyed += destroyedNow;
        if (!c->head && c->inFlight == 0u)
            pthread_cond_broadcast(&c->drainedCond);
        pthread_mutex_unlock(&c->lock);
    }
}

static bool enqueue_evicted_async(struct garnet_vt_import_device *device,
                                  const struct garnet_vt_import_entry *entries, uint32_t count) {
    if (!device || !device->cleanup.initialized || !count) return false;
    struct garnet_vt_import_cleanup_node *head = NULL, *tail = NULL;
    uint32_t built = 0;
    for (uint32_t index = 0; index < count; ++index) {
        if (!entries[index].buffer && !entries[index].memory && !entries[index].owner) continue;
        struct garnet_vt_import_cleanup_node *node = calloc(1, sizeof(*node));
        if (!node) {
            while (head) {
                struct garnet_vt_import_cleanup_node *next = head->next;
                free(head);
                head = next;
            }
            return false;
        }
        node->entry = entries[index];
        if (tail) tail->next = node;
        else head = node;
        tail = node;
        ++built;
    }
    if (!built) return true;

    struct garnet_vt_import_cleanup *c = &device->cleanup;
    pthread_mutex_lock(&c->lock);
    if (!c->initialized || c->stopping) {
        pthread_mutex_unlock(&c->lock);
        while (head) {
            struct garnet_vt_import_cleanup_node *next = head->next;
            free(head);
            head = next;
        }
        return false;
    }
    if (!c->threadStarted) {
        if (pthread_create(&c->thread, NULL, import_cleanup_worker_main, device) != 0) {
            pthread_mutex_unlock(&c->lock);
            while (head) {
                struct garnet_vt_import_cleanup_node *next = head->next;
                free(head);
                head = next;
            }
            return false;
        }
        c->threadStarted = true;
    }
    if (c->tail) c->tail->next = head;
    else c->head = head;
    c->tail = tail;
    c->asyncEnqueued += built;
    pthread_cond_signal(&c->cond);
    pthread_mutex_unlock(&c->lock);
    return true;
}

static void destroy_evicted_list_sync(struct garnet_vt_import_device *device,
                                      struct garnet_vt_import_entry *entries, uint32_t *count) {
    const uint32_t n = *count;
    *count = 0;
    for (uint32_t index = 0; index < n; ++index) {
        destroy_entry(device, &entries[index]);
        entries[index] = (struct garnet_vt_import_entry){0};
    }
}

static void destroy_evicted_list(struct garnet_vt_import_device *device,
                                 struct garnet_vt_import_entry *entries, uint32_t *count) {
    const uint32_t n = *count;
    *count = 0;
    if (!n) return;
    if (enqueue_evicted_async(device, entries, n)) {
        for (uint32_t index = 0; index < n; ++index)
            entries[index] = (struct garnet_vt_import_entry){0};
        return;
    }
    for (uint32_t index = 0; index < n; ++index) {
        destroy_entry(device, &entries[index]);
        entries[index] = (struct garnet_vt_import_entry){0};
    }
}

bool garnet_vt_import_async_init(struct garnet_vt_import_device *device) {
    if (!device) return false;
    struct garnet_vt_import_cleanup *c = &device->cleanup;
    if (c->initialized) return true;
    memset(c, 0, sizeof(*c));
    if (pthread_mutex_init(&c->lock, NULL) != 0) return false;
    if (pthread_cond_init(&c->cond, NULL) != 0) {
        pthread_mutex_destroy(&c->lock);
        return false;
    }
    if (pthread_cond_init(&c->drainedCond, NULL) != 0) {
        pthread_cond_destroy(&c->cond);
        pthread_mutex_destroy(&c->lock);
        return false;
    }
    c->initialized = true;
    return true;
}

void garnet_vt_import_async_drain(struct garnet_vt_import_device *device) {
    if (!device || !device->cleanup.initialized) return;
    struct garnet_vt_import_cleanup *c = &device->cleanup;
    pthread_mutex_lock(&c->lock);
    while (c->head || c->inFlight > 0u)
        pthread_cond_wait(&c->drainedCond, &c->lock);
    pthread_mutex_unlock(&c->lock);
}

bool garnet_vt_import_cache_destroy(struct garnet_vt_import_device *device) {
    if (!device) return true;
    const bool allIdle = garnet_vt_import_purge(device);
    struct garnet_vt_import_cleanup *c = &device->cleanup;
    if (!c->initialized) return allIdle;

    pthread_mutex_lock(&c->lock);
    c->stopping = true;
    const bool join = c->threadStarted;
    pthread_cond_broadcast(&c->cond);
    pthread_mutex_unlock(&c->lock);
    if (join) pthread_join(c->thread, NULL);

    struct garnet_vt_import_cleanup_node *rem = c->head;
    c->head = c->tail = NULL;
    while (rem) {
        struct garnet_vt_import_cleanup_node *next = rem->next;
        destroy_entry(device, &rem->entry);
        free(rem);
        rem = next;
    }
    pthread_cond_destroy(&c->drainedCond);
    pthread_cond_destroy(&c->cond);
    pthread_mutex_destroy(&c->lock);
    c->initialized = false;
    c->threadStarted = false;
    c->stopping = false;
    c->inFlight = 0u;
    return allIdle;
}

static void destroy_staging(struct garnet_vt_import_device *device, struct garnet_vt_staging *staging) {
    if (staging->mapping && staging->memory) {
        PFN_vkUnmapMemory unmap = VulkanProc(device, vkUnmapMemory);
        if (unmap) unmap(device->device, staging->memory);
    }
    if (staging->buffer) {
        PFN_vkDestroyBuffer destroyBuffer = VulkanProc(device, vkDestroyBuffer);
        if (destroyBuffer) destroyBuffer(device->device, staging->buffer, NULL);
    }
    if (staging->memory) {
        PFN_vkFreeMemory freeMemory = VulkanProc(device, vkFreeMemory);
        if (freeMemory) freeMemory(device->device, staging->memory, NULL);
    }
    *staging = (struct garnet_vt_staging){0};
}

static bool async_cleanup_has_pending(struct garnet_vt_import_device *device) {
    if (!device || !device->cleanup.initialized) return false;
    struct garnet_vt_import_cleanup *c = &device->cleanup;
    pthread_mutex_lock(&c->lock);
    const bool pending = c->head != NULL || c->inFlight > 0u;
    pthread_mutex_unlock(&c->lock);
    return pending;
}

/* Evicts globally oldest idle entries across registered sessions until targetBytes
 * are reclaimed (or no idle entries remain). Prefers other sessions first so an
 * active decoder keeps its own hot reorder pool whenever possible. */
static uint64_t evict_process_import_bytes(struct garnet_vt_import_device *self,
                                           uint64_t targetBytes, bool includeSelf) {
    uint64_t reclaimed = 0;
    while (reclaimed < targetBytes) {
        struct garnet_vt_import_device *bestDev = NULL;
        size_t bestIdx = GARNET_VT_IMPORT_SLOTS;
        uint64_t bestAge = UINT64_MAX;
        bool bestIsOther = false;
        struct garnet_vt_import_entry victim = {0};

        pthread_mutex_lock(&g_import_reg_lock);
        for (struct garnet_vt_import_device *cand = g_import_reg_head; cand; cand = cand->regNext) {
            const bool isOther = (cand != self);
            if (!isOther && !includeSelf) continue;
            if (bestIsOther && !isOther) continue;
            pthread_mutex_lock(&cand->lock);
            for (size_t i = 0; i < GARNET_VT_IMPORT_SLOTS; ++i) {
                const struct garnet_vt_import_entry *e = &cand->entries[i];
                if (!e->memory || e->refs) continue;
                if ((!bestDev) || (isOther && !bestIsOther) || e->globalAge < bestAge) {
                    bestDev = cand;
                    bestIdx = i;
                    bestAge = e->globalAge;
                    bestIsOther = isOther;
                }
            }
            pthread_mutex_unlock(&cand->lock);
        }
        if (!bestDev) {
            pthread_mutex_unlock(&g_import_reg_lock);
            break;
        }
        pthread_mutex_lock(&bestDev->lock);
        if (bestIdx < GARNET_VT_IMPORT_SLOTS && bestDev->entries[bestIdx].memory &&
            !bestDev->entries[bestIdx].refs) {
            victim = bestDev->entries[bestIdx];
            bestDev->entries[bestIdx] = (struct garnet_vt_import_entry){0};
            if (bestDev->liveEntryCount > 0u) --bestDev->liveEntryCount;
            ++bestDev->evictions;
            if (bestDev != self) ++bestDev->externalDestroysInFlight;
        }
        pthread_mutex_unlock(&bestDev->lock);
        if (!victim.memory && !victim.buffer) {
            pthread_mutex_unlock(&g_import_reg_lock);
            continue;
        }
        pthread_mutex_unlock(&g_import_reg_lock);

        reclaimed += victim.key.bytes;
        destroy_entry(bestDev, &victim);

        pthread_mutex_lock(&g_import_reg_lock);
        if (bestDev != self && bestDev->externalDestroysInFlight > 0u) {
            --bestDev->externalDestroysInFlight;
            pthread_cond_broadcast(&g_import_reg_cond);
        }
        reg_remove_if_empty_locked(bestDev);
        pthread_mutex_unlock(&g_import_reg_lock);
    }
    return reclaimed;
}

bool garnet_vt_import_purge(struct garnet_vt_import_device *device) {
    struct garnet_vt_import_entry doomed[GARNET_VT_IMPORT_SLOTS];
    uint32_t doomedCount = 0;
    struct garnet_vt_staging staging = {0};
    pthread_mutex_lock(&g_import_reg_lock);
    pthread_mutex_lock(&device->lock);
    bool allIdle = true;
    uint32_t remainingLive = 0;
    for (size_t index = 0; index < GARNET_VT_IMPORT_SLOTS; ++index) {
        struct garnet_vt_import_entry *entry = &device->entries[index];
        if (entry->refs) {
            allIdle = false;
            if (entry->memory) ++remainingLive;
            continue;
        }
        if (entry->memory || entry->buffer) doomed[doomedCount++] = *entry;
        *entry = (struct garnet_vt_import_entry){0};
    }
    device->liveEntryCount = remainingLive;
    if (allIdle && (device->staging.buffer || device->staging.memory)) {
        staging = device->staging;
        device->staging = (struct garnet_vt_staging){0};
    }
    pthread_mutex_unlock(&device->lock);
    while (device->externalDestroysInFlight > 0u)
        pthread_cond_wait(&g_import_reg_cond, &g_import_reg_lock);
    reg_remove_if_empty_locked(device);
    pthread_mutex_unlock(&g_import_reg_lock);
    destroy_evicted_list_sync(device, doomed, &doomedCount);
    if (staging.buffer || staging.memory) destroy_staging(device, &staging);
    garnet_vt_import_async_drain(device);
    return allIdle;
}

static bool valid_host_range(const struct garnet_vt_import_device *device, uintptr_t base, uint64_t bytes) {
    return device->alignment >= 4096 && base && !(base & (device->alignment - 1)) &&
           garnet_vt_import_size(bytes, device->alignment) == bytes && bytes && base <= UINTPTR_MAX - bytes;
}

/* Host imports cache both VkBuffer and VkDeviceMemory as one whole-surface entry.
 * Vulkan allocations and evictions stay outside device->lock; victims ride along on
 * batch->evicted and are destroyed outside the lock at retirement. */
static VkResult import_whole_surface(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                     uint64_t alignedBytes, VkBufferUsageFlags usage,
                                     struct garnet_vt_transfer_batch *batch) {
    if (!surface->owner || !surface->id || !device->retain || !device->release ||
        !valid_host_range(device, surface->base, alignedBytes))
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;

    PFN_vkCreateBuffer createBuffer = VulkanProc(device, vkCreateBuffer);
    PFN_vkGetBufferMemoryRequirements2 getRequirements = VulkanProc(device, vkGetBufferMemoryRequirements2);
    PFN_vkBindBufferMemory bindBuffer = VulkanProc(device, vkBindBufferMemory);
    PFN_vkDestroyBuffer destroyBuffer = VulkanProc(device, vkDestroyBuffer);
    PFN_vkGetMemoryHostPointerPropertiesEXT getProperties = VulkanProc(device, vkGetMemoryHostPointerPropertiesEXT);
    PFN_vkAllocateMemory allocate = VulkanProc(device, vkAllocateMemory);
    PFN_vkFreeMemory freeMemory = VulkanProc(device, vkFreeMemory);
    if (!createBuffer || !getRequirements || !bindBuffer || !destroyBuffer ||
        !getProperties || !allocate || !freeMemory)
        return VK_ERROR_EXTENSION_NOT_PRESENT;

    const struct garnet_vt_import_key key = { .id = surface->id, .base = surface->base, .bytes = alignedBytes };

    pthread_mutex_lock(&device->lock);
    struct garnet_vt_import_entry *cached = cache_find(device, key, usage, UINT32_MAX);
    if (cached) {
        ++device->hits;
        batch->buffer = cached->buffer;
        batch->memory = cached->memory;
        pthread_mutex_unlock(&device->lock);
        return VK_SUCCESS;
    }
    ++device->misses;
    pthread_mutex_unlock(&device->lock);

    const VkExternalMemoryBufferCreateInfo external = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const VkBufferCreateInfo bufferInfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &external,
        .size = alignedBytes,
        .usage = usage,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult result = createBuffer(device->device, &bufferInfo, NULL, &buffer);
    if (result != VK_SUCCESS) return result;

    const VkBufferMemoryRequirementsInfo2 query = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
        .buffer = buffer,
    };
    VkMemoryDedicatedRequirements dedicated = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 req = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated };
    getRequirements(device->device, &query, &req);

    bool reserved = false;
    uint32_t memoryType = 0;
    if (dedicated.requiresDedicatedAllocation || req.memoryRequirements.size > alignedBytes) {
        result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    } else {
        const VkExternalMemoryHandleTypeFlagBits handle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        VkMemoryHostPointerPropertiesEXT properties = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
        result = getProperties(device->device, handle, (const void *)key.base, &properties);
        const uint32_t types = req.memoryRequirements.memoryTypeBits & properties.memoryTypeBits;
        if (result == VK_SUCCESS && !types) result = VK_ERROR_INVALID_EXTERNAL_HANDLE;
        if (result == VK_SUCCESS) {
            reserved = reserve_import_bytes(alignedBytes);
            if (!reserved && alignedBytes <= GARNET_VT_PROCESS_IMPORT_BUDGET) {
                if (async_cleanup_has_pending(device)) garnet_vt_import_async_drain(device);
                const uint64_t afterDrain = garnet_vt_import_process_held_bytes();
                const uint64_t limit = GARNET_VT_PROCESS_IMPORT_BUDGET - alignedBytes;
                if (afterDrain > limit) (void)evict_process_import_bytes(device, afterDrain - limit, true);
                reserved = reserve_import_bytes(alignedBytes);
            }
            if (!reserved) result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        if (result == VK_SUCCESS) {
            memoryType = (uint32_t)__builtin_ctz(types);
            const VkImportMemoryHostPointerInfoEXT importInfo = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                .handleType = handle,
                .pHostPointer = (void *)key.base,
            };
            const VkMemoryAllocateInfo allocInfo = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .pNext = &importInfo,
                .allocationSize = alignedBytes,
                .memoryTypeIndex = memoryType,
            };
            result = allocate(device->device, &allocInfo, NULL, &memory);
            if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY ||
                result == VK_ERROR_INVALID_EXTERNAL_HANDLE) {
                const bool hadAsync = async_cleanup_has_pending(device);
                if (hadAsync) garnet_vt_import_async_drain(device);
                const uint64_t reclaimed = evict_process_import_bytes(device, alignedBytes, true);
                if (hadAsync || reclaimed > 0u) {
                    result = allocate(device->device, &allocInfo, NULL, &memory);
                }
            }
            if (result == VK_SUCCESS) result = bindBuffer(device->device, buffer, memory, 0);
        }
    }
    if (result != VK_SUCCESS) {
        destroyBuffer(device->device, buffer, NULL);
        if (memory) freeMemory(device->device, memory, NULL);
        if (reserved) account_held_sub(alignedBytes);
        return result;
    }

    device->retain(surface->owner);

    struct garnet_vt_import_entry duplicate = {0};
    struct garnet_vt_import_entry overflow[GARNET_VT_IMPORT_SLOTS];
    uint32_t overflowCount = 0;

    pthread_mutex_lock(&g_import_reg_lock);
    pthread_mutex_lock(&device->lock);
    cached = cache_find(device, key, usage, UINT32_MAX);
    if (cached) {
        batch->buffer = cached->buffer;
        batch->memory = cached->memory;
        duplicate = (struct garnet_vt_import_entry){
            .key = key,
            .buffer = buffer,
            .memory = memory,
            .owner = surface->owner,
            .accounted = true,
        };
        pthread_mutex_unlock(&device->lock);
        pthread_mutex_unlock(&g_import_reg_lock);
        uint32_t dupCount = 1u;
        destroy_evicted_list(device, &duplicate, &dupCount);
        return VK_SUCCESS;
    }

    struct garnet_vt_import_entry *slot = NULL, victim;
    do {
        slot = garnet_vt_cache_reserve(device, alignedBytes, &victim);
        if (victim.memory || victim.buffer) {
            if (device->liveEntryCount > 0u) --device->liveEntryCount;
            ++device->evictions;
            if (batch->evictedCount < GARNET_VT_IMPORT_SLOTS)
                batch->evicted[batch->evictedCount++] = victim;
            else if (overflowCount < GARNET_VT_IMPORT_SLOTS)
                overflow[overflowCount++] = victim;
        }
    } while (!slot && (victim.memory || victim.buffer));

    if (!slot) {
        pthread_mutex_unlock(&device->lock);
        reg_remove_if_empty_locked(device);
        pthread_mutex_unlock(&g_import_reg_lock);
        duplicate = (struct garnet_vt_import_entry){
            .key = key,
            .buffer = buffer,
            .memory = memory,
            .owner = surface->owner,
            .accounted = true,
        };
        uint32_t dupCount = 1u;
        destroy_evicted_list(device, &duplicate, &dupCount);
        destroy_evicted_list(device, batch->evicted, &batch->evictedCount);
        destroy_evicted_list(device, overflow, &overflowCount);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    *slot = (struct garnet_vt_import_entry){
        .key = key,
        .buffer = buffer,
        .memory = memory,
        .usage = usage,
        .owner = surface->owner,
        .type = memoryType,
        .refs = 1,
        .age = ++device->age,
        .globalAge = next_global_age(),
        .accounted = true,
    };
    ++device->liveEntryCount;
    reg_insert_locked(device);
    batch->buffer = buffer;
    batch->memory = memory;
    pthread_mutex_unlock(&device->lock);
    pthread_mutex_unlock(&g_import_reg_lock);
    destroy_evicted_list(device, overflow, &overflowCount);
    return VK_SUCCESS;
}

static uint32_t rank_staging_memory_types(const VkPhysicalDeviceMemoryProperties *types, uint32_t mask,
                                          uint32_t outTypes[VK_MAX_MEMORY_TYPES]) {
    const uint32_t typeCount = types->memoryTypeCount < VK_MAX_MEMORY_TYPES ? types->memoryTypeCount : VK_MAX_MEMORY_TYPES;
    uint32_t out = 0;
    /* Prefer cached coherent GTT for fast CPU readback, then other GTT, then visible VRAM
     * spillover so staging succeeds even when the kernel system-memory cap is saturated. */
    for (uint32_t tier = 0; tier < 5u; ++tier) {
        for (uint32_t i = 0; i < typeCount; ++i) {
            if (!(mask & (1u << i))) continue;
            const VkMemoryPropertyFlags f = types->memoryTypes[i].propertyFlags;
            if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
            const bool isDevLocal = (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
            const bool isCached = (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
            const bool isCoherent = (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
            uint32_t matchTier;
            if (!isDevLocal && isCached && isCoherent) matchTier = 0u;
            else if (!isDevLocal && isCached) matchTier = 1u;
            else if (!isDevLocal && isCoherent) matchTier = 2u;
            else if (isDevLocal && isCoherent) matchTier = 3u;
            else matchTier = 4u;
            if (matchTier == tier) outTypes[out++] = i;
        }
    }
    return out;
}

static VkResult ensure_staging(struct garnet_vt_import_device *device, VkDeviceSize needBytes) {
    if (device->staging.buffer && device->staging.mapping && device->staging.bytes >= needBytes)
        return VK_SUCCESS;
    if (!device->instance || !device->physicalDevice || !device->instanceProc)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    PFN_vkCreateBuffer createBuffer = VulkanProc(device, vkCreateBuffer);
    PFN_vkGetBufferMemoryRequirements2 getRequirements = VulkanProc(device, vkGetBufferMemoryRequirements2);
    PFN_vkAllocateMemory allocate = VulkanProc(device, vkAllocateMemory);
    PFN_vkBindBufferMemory bindBuffer = VulkanProc(device, vkBindBufferMemory);
    PFN_vkMapMemory mapMemory = VulkanProc(device, vkMapMemory);
    PFN_vkGetPhysicalDeviceMemoryProperties getTypes = (PFN_vkGetPhysicalDeviceMemoryProperties)
        device->instanceProc(device->instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!createBuffer || !getRequirements || !allocate || !bindBuffer || !mapMemory || !getTypes ||
        !VulkanProc(device, vkDestroyBuffer) || !VulkanProc(device, vkFreeMemory) || !VulkanProc(device, vkUnmapMemory))
        return VK_ERROR_FEATURE_NOT_PRESENT;

    struct garnet_vt_staging next = {0};
    const VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = needBytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VkResult result = createBuffer(device->device, &info, NULL, &next.buffer);
    if (result != VK_SUCCESS) return result;

    const VkBufferMemoryRequirementsInfo2 query = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
        .buffer = next.buffer,
    };
    VkMemoryDedicatedRequirements dedicated = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 req = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated };
    getRequirements(device->device, &query, &req);

    VkPhysicalDeviceMemoryProperties types = {0};
    getTypes(device->physicalDevice, &types);
    uint32_t ranked[VK_MAX_MEMORY_TYPES];
    const uint32_t rankedCount = rank_staging_memory_types(&types, req.memoryRequirements.memoryTypeBits, ranked);
    if (!rankedCount || req.memoryRequirements.size < needBytes) {
        result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    } else {
        const VkMemoryDedicatedAllocateInfo dedicatedAlloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .buffer = next.buffer,
        };
        for (uint32_t pass = 0; pass < 2u; ++pass) {
            result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            for (uint32_t attempt = 0; attempt < rankedCount; ++attempt) {
                const uint32_t memType = ranked[attempt];
                const VkMemoryAllocateInfo allocInfo = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                    .pNext = dedicated.requiresDedicatedAllocation ? &dedicatedAlloc : NULL,
                    .allocationSize = req.memoryRequirements.size,
                    .memoryTypeIndex = memType,
                };
                result = allocate(device->device, &allocInfo, NULL, &next.memory);
                if (result == VK_SUCCESS) {
                    next.coherent = (types.memoryTypes[memType].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
                    break;
                }
            }
            if (result == VK_SUCCESS || pass == 1u) break;
            const bool hadAsync = async_cleanup_has_pending(device);
            if (hadAsync) garnet_vt_import_async_drain(device);
            const uint64_t reclaimed = evict_process_import_bytes(device, req.memoryRequirements.size, true);
            if (!hadAsync && reclaimed == 0u) break;
        }
        if (result == VK_SUCCESS) result = bindBuffer(device->device, next.buffer, next.memory, 0);
        if (result == VK_SUCCESS) result = mapMemory(device->device, next.memory, 0, VK_WHOLE_SIZE, 0, &next.mapping);
    }
    if (result != VK_SUCCESS) {
        destroy_staging(device, &next);
        return result;
    }
    next.bytes = needBytes;

    struct garnet_vt_staging old = device->staging;
    device->staging = next;
    if (old.buffer || old.memory) destroy_staging(device, &old);
    return VK_SUCCESS;
}

static void copy_planes_cpu(const struct garnet_vt_layout *layout, uint8_t *surfaceBase,
                            uint8_t *stagingBase, const uint64_t stagingOffsets[2],
                            const uint32_t stagingPitches[2], bool toSurface) {
    struct garnet_vt_plane planes[2];
    const uint32_t count = garnet_vt_planes(layout, planes);
    for (uint32_t index = 0; index < count; ++index) {
        uint8_t *surf = surfaceBase + layout->offset[index];
        uint8_t *stage = stagingBase + stagingOffsets[index];
        const size_t rowBytes = (size_t)planes[index].rowBytes;
        const size_t surfPitch = layout->pitch[index];
        const size_t stagePitch = stagingPitches[index];
        if (surfPitch == stagePitch && surfPitch == rowBytes) {
            const size_t total = rowBytes * planes[index].height;
            if (toSurface) memcpy(surf, stage, total);
            else memcpy(stage, surf, total);
            continue;
        }
        for (uint32_t row = 0; row < planes[index].height; ++row) {
            if (toSurface) memcpy(surf + (size_t)row * surfPitch, stage + (size_t)row * stagePitch, rowBytes);
            else memcpy(stage + (size_t)row * stagePitch, surf + (size_t)row * surfPitch, rowBytes);
        }
    }
}

static VkResult record_staging_transfer(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                        VkCommandBuffer commands, VkImage image, VkImageLayout layout, bool toSurface,
                                        struct garnet_vt_transfer_batch *batch) {
    if (!surface->owner || !device->lockSurface || !device->unlockSurface ||
        (toSurface && (!device->retain || !device->release)))
        return VK_ERROR_INITIALIZATION_FAILED;

    uint64_t stagingBytes = 0;
    uint64_t offsets[2] = {0};
    uint32_t pitches[2] = {0};
    VkBufferImageCopy copies[2] = {0};
    uint32_t copyCount = 0;
    if (!garnet_vt_staging_copies(&surface->layout, &stagingBytes, offsets, pitches, copies, &copyCount))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    const VkResult ensured = ensure_staging(device, stagingBytes);
    if (ensured != VK_SUCCESS) return ensured;

    if (!toSurface) {
        void *base = device->lockSurface(surface->owner, true);
        if (!base) return VK_ERROR_MEMORY_MAP_FAILED;
        copy_planes_cpu(&surface->layout, (uint8_t *)base, (uint8_t *)device->staging.mapping, offsets, pitches, false);
        device->unlockSurface(surface->owner, true);
        if (!device->staging.coherent) {
            PFN_vkFlushMappedMemoryRanges flush = VulkanProc(device, vkFlushMappedMemoryRanges);
            if (!flush) return VK_ERROR_FEATURE_NOT_PRESENT;
            const VkMappedMemoryRange range = {
                .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                .memory = device->staging.memory,
                .offset = 0,
                .size = VK_WHOLE_SIZE,
            };
            const VkResult flushed = flush(device->device, 1, &range);
            if (flushed != VK_SUCCESS) return flushed;
        }
        PFN_vkCmdCopyBufferToImage upload = VulkanProc(device, vkCmdCopyBufferToImage);
        upload(commands, device->staging.buffer, image, layout, copyCount, copies);
    } else {
        device->retain(surface->owner);
        PFN_vkCmdCopyImageToBuffer download = VulkanProc(device, vkCmdCopyImageToBuffer);
        download(commands, image, layout, device->staging.buffer, copyCount, copies);
        PFN_vkCmdPipelineBarrier2 barrier = VulkanProc(device, vkCmdPipelineBarrier2);
        if (barrier) {
            const VkBufferMemoryBarrier2 hostRead = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = device->staging.buffer,
                .offset = 0,
                .size = stagingBytes,
            };
            const VkDependencyInfo dependency = {
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .bufferMemoryBarrierCount = 1,
                .pBufferMemoryBarriers = &hostRead,
            };
            barrier(commands, &dependency);
        }
        batch->stagingRetained = true;
        batch->stagingSurface = *surface;
        batch->stagingOffsets[0] = offsets[0];
        batch->stagingOffsets[1] = offsets[1];
        batch->stagingPitches[0] = pitches[0];
        batch->stagingPitches[1] = pitches[1];
    }

    batch->buffer = device->staging.buffer;
    batch->memory = VK_NULL_HANDLE;
    batch->copies[0] = copies[0];
    batch->copies[1] = copies[1];
    batch->count = copyCount;
    batch->commands = commands;
    batch->usesStaging = true;
    ++device->stagingFallbacks;
    return VK_SUCCESS;
}

void garnet_vt_release_memory(struct garnet_vt_import_device *device, VkDeviceMemory memory) {
    pthread_mutex_lock(&device->lock);
    garnet_vt_cache_unref(device, memory);
    pthread_mutex_unlock(&device->lock);
}

static VkResult finish_transfers(struct garnet_vt_import_device *device, struct garnet_vt_transfer_batch *batch,
                                 bool toSurface, bool completed) {
    VkResult copyStatus = VK_SUCCESS;
    if (batch->usesStaging) {
        if (batch->stagingRetained) {
            if (completed && toSurface) {
                if (!device->staging.coherent) {
                    PFN_vkInvalidateMappedMemoryRanges invalidate = VulkanProc(device, vkInvalidateMappedMemoryRanges);
                    if (invalidate) {
                        const VkMappedMemoryRange range = {
                            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                            .memory = device->staging.memory,
                            .offset = 0,
                            .size = VK_WHOLE_SIZE,
                        };
                        copyStatus = invalidate(device->device, 1, &range);
                    }
                }
                if (copyStatus == VK_SUCCESS) {
                    void *base = device->lockSurface ? device->lockSurface(batch->stagingSurface.owner, false) : NULL;
                    if (!base) {
                        copyStatus = VK_ERROR_MEMORY_MAP_FAILED;
                    } else {
                        copy_planes_cpu(&batch->stagingSurface.layout, (uint8_t *)base,
                                        (uint8_t *)device->staging.mapping, batch->stagingOffsets,
                                        batch->stagingPitches, true);
                        device->unlockSurface(batch->stagingSurface.owner, false);
                    }
                }
            }
            if (device->release) device->release(batch->stagingSurface.owner);
            batch->stagingRetained = false;
        }
    } else {
        if (batch->memory) garnet_vt_release_memory(device, batch->memory);
        if (batch->directOwner) {
            /* Bump IOSurface seed after zero-copy GPU DMA write so CoreAnimation and GarnetMetal
             * observe fresh frames on reused pooled surfaces across AppleGVA, VT, and MediaExt. */
            if (completed && toSurface && device->lockSurface && device->unlockSurface) {
                if (device->lockSurface(batch->directOwner, false))
                    device->unlockSurface(batch->directOwner, false);
            }
            if (batch->directRetained && device->release)
                device->release(batch->directOwner);
        }
    }

    destroy_evicted_list(device, batch->evicted, &batch->evictedCount);
    *batch = (struct garnet_vt_transfer_batch){0};
    return copyStatus;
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

    struct garnet_vt_plane planes[2];
    if (!garnet_vt_planes(&surface->layout, planes)) return VK_ERROR_FORMAT_NOT_SUPPORTED;

    uint64_t importBytes = 0;
    VkBufferImageCopy copies[2] = {0};
    uint32_t copyCount = 0;
    const VkBufferUsageFlags usage = toSurface ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkResult importResult = VK_ERROR_INVALID_EXTERNAL_HANDLE;
    if (garnet_vt_whole_surface_copies(&surface->layout, device->alignment, &importBytes, copies, &copyCount)) {
        importResult = import_whole_surface(device, surface, importBytes, usage, batch);
        if (importResult == VK_SUCCESS) {
            if (download) download(commands, image, layout, batch->buffer, copyCount, copies);
            else upload(commands, batch->buffer, image, layout, copyCount, copies);
            if (toSurface && surface->owner && device->lockSurface && device->unlockSurface) {
                if (device->retain) {
                    device->retain(surface->owner);
                    batch->directRetained = true;
                }
                batch->directOwner = surface->owner;
            }
            batch->copies[0] = copies[0];
            batch->copies[1] = copies[1];
            batch->count = copyCount;
            batch->commands = commands;
            return VK_SUCCESS;
        }
    }

    const VkResult staged = record_staging_transfer(device, surface, commands, image, layout, toSurface, batch);
    if (staged == VK_SUCCESS) return VK_SUCCESS;
    if (staged == VK_ERROR_OUT_OF_DEVICE_MEMORY || staged == VK_ERROR_OUT_OF_HOST_MEMORY)
        return staged;
    return importResult != VK_SUCCESS ? importResult : staged;
}

VkResult garnet_vt_submit_frame(const struct garnet_video_device *device, struct garnet_vt_frame *frame,
                                VkCommandBuffer videoCommands, VkSemaphore timeline, uint64_t firstSignal) {
    const bool hasVideo = videoCommands != VK_NULL_HANDLE;
    const bool hasTransfer = frame->transfers.count != 0;
    if ((!hasVideo && !hasTransfer) || frame->timeline || !device->submit || !timeline || !firstSignal ||
        (hasVideo && !device->videoQueue) ||
        (hasTransfer && (!device->graphicsQueue || !frame->transfers.commands)) ||
        (hasVideo && hasTransfer && firstSignal == UINT64_MAX))
        return VK_ERROR_INITIALIZATION_FAILED;
    const uint32_t steps = (hasVideo ? 1u : 0u) + (hasTransfer ? 1u : 0u);
    for (uint32_t step = 0; step < steps; ++step) {
        const bool copy = steps == 1 ? hasTransfer : (frame->toSurface ? step == 1 : step == 0);
        const VkQueue queue = copy ? device->graphicsQueue : device->videoQueue;
        const VkCommandBuffer commands = copy ? frame->transfers.commands : videoCommands;
        const VkPipelineStageFlags waitStage = copy ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        const uint64_t signalValue = firstSignal + step;
        const VkTimelineSemaphoreSubmitInfo signal = {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .waitSemaphoreValueCount = step,
            .pWaitSemaphoreValues = &firstSignal,
            .signalSemaphoreValueCount = 1,
            .pSignalSemaphoreValues = &signalValue,
        };
        const VkSubmitInfo request = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = &signal,
            .waitSemaphoreCount = step,
            .pWaitSemaphores = &timeline,
            .pWaitDstStageMask = &waitStage,
            .commandBufferCount = 1,
            .pCommandBuffers = &commands,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &timeline,
        };
        const VkResult result = device->submit(queue, 1, &request, VK_NULL_HANDLE);
        if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST) {
            frame->timeline = timeline;
            frame->value = signalValue;
            if (copy && result == VK_SUCCESS) frame->transferSubmitted = true;
        }
        if (result != VK_SUCCESS) return result;
    }
    return VK_SUCCESS;
}

VkResult garnet_vt_submit_video_stage(const struct garnet_video_device *device, struct garnet_vt_frame *frame,
                                      VkCommandBuffer videoCommands, VkSemaphore timeline, uint64_t signalValue) {
    if (!device || !frame || !videoCommands || frame->timeline || !device->submit || !device->videoQueue ||
        !timeline || !signalValue)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkTimelineSemaphoreSubmitInfo signal = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signalValue,
    };
    const VkSubmitInfo request = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &signal,
        .commandBufferCount = 1,
        .pCommandBuffers = &videoCommands,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &timeline,
    };
    const VkResult result = device->submit(device->videoQueue, 1, &request, VK_NULL_HANDLE);
    if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST) {
        frame->timeline = timeline;
        frame->value = signalValue;
        frame->transferSubmitted = false;
    }
    return result;
}

VkResult garnet_vt_submit_transfer_cmd(const struct garnet_video_device *device, VkCommandBuffer transferCommands,
                                       VkSemaphore timeline, uint64_t waitValue, uint64_t signalValue) {
    if (!device || !transferCommands || !device->submit || !device->graphicsQueue || !timeline || !signalValue)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const uint32_t waitCount = waitValue ? 1u : 0u;
    const VkTimelineSemaphoreSubmitInfo signal = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = waitCount,
        .pWaitSemaphoreValues = waitCount ? &waitValue : NULL,
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &signalValue,
    };
    const VkSubmitInfo request = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &signal,
        .waitSemaphoreCount = waitCount,
        .pWaitSemaphores = waitCount ? &timeline : NULL,
        .pWaitDstStageMask = waitCount ? &waitStage : NULL,
        .commandBufferCount = 1,
        .pCommandBuffers = &transferCommands,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &timeline,
    };
    return device->submit(device->graphicsQueue, 1, &request, VK_NULL_HANDLE);
}

VkResult garnet_vt_submit_transfer_stage(const struct garnet_video_device *device, struct garnet_vt_frame *frame,
                                         VkSemaphore timeline, uint64_t waitValue, uint64_t signalValue) {
    if (!frame || !frame->transfers.count || !frame->transfers.commands)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = garnet_vt_submit_transfer_cmd(device, frame->transfers.commands, timeline,
                                                          waitValue, signalValue);
    if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST) {
        frame->timeline = timeline;
        frame->value = signalValue;
        if (result == VK_SUCCESS) frame->transferSubmitted = true;
    }
    return result;
}

VkResult garnet_vt_retire_frame(struct garnet_vt_import_device *device, struct garnet_vt_frame *frame, uint64_t timeout) {
    if (frame->timeline) {
        PFN_vkWaitSemaphores wait = VulkanProc(device, vkWaitSemaphores);
        if (!wait) return VK_ERROR_INITIALIZATION_FAILED;
        const VkSemaphoreWaitInfo info = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1,
            .pSemaphores = &frame->timeline,
            .pValues = &frame->value,
        };
        const VkResult result = wait(device->device, &info, timeout);
        if (result != VK_SUCCESS) return result;
        frame->timeline = VK_NULL_HANDLE;
        frame->value = 0;
    }
    const bool completed = frame->transferSubmitted;
    frame->transferSubmitted = false;
    if (frame->transfers.count || frame->transfers.evictedCount || frame->transfers.stagingRetained ||
        frame->transfers.directOwner || frame->transfers.memory)
        return finish_transfers(device, &frame->transfers, frame->toSurface, completed);
    return VK_SUCCESS;
}

VkResult garnet_vt_prepare_frame(struct garnet_vt_import_device *device, const struct garnet_vt_surface *surface,
                                 VkImage image, VkCommandBuffer commands, bool toSurface,
                                 struct garnet_vt_frame *frame) {
    *frame = (struct garnet_vt_frame){ .toSurface = toSurface };
    if (!image) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkImageLayout layout = toSurface ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkResult transferred = garnet_vt_record_transfer(device, surface, commands, image, layout, toSurface, &frame->transfers);
    if (transferred == VK_SUCCESS) frame->image = image;
    return transferred;
}
