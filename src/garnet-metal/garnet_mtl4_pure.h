#ifndef GARNET_MTL4_PURE_H
#define GARNET_MTL4_PURE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#include "garnet_async_compute.h"

enum { RDNA4MTL4_MAX_SEGMENTS = 8 };

typedef enum {
    RDNA4MTL4_FAM_GFX = 0,
    RDNA4MTL4_FAM_COMPUTE = 1,
} rdna4mtl4_family;

typedef struct {
    VkCommandBuffer command;
    VkCommandBuffer linear_init;
    rdna4mtl4_family family;
} rdna4mtl4_segment;

typedef struct {
    uint64_t generation;
    uint32_t busy;
} rdna4mtl4_allocator;

typedef enum {
    RDNA4MTL4_IDLE,
    RDNA4MTL4_RECORDING,
    RDNA4MTL4_EXECUTABLE,
    RDNA4MTL4_PENDING,
} rdna4mtl4_command_state;

typedef struct {
    rdna4mtl4_allocator *allocator;
    uint64_t generation;
    rdna4mtl4_command_state state;
    uint32_t segment_count;
    rdna4mtl4_segment segments[RDNA4MTL4_MAX_SEGMENTS];
} rdna4mtl4_command;

static inline rdna4mtl4_family rdna4mtl4_encoder_family(
    int isWs, int asyncOn, int isRender,
    int needsGfxOnlyOp, int argPrep, int icbOrRt, int incompatTex) {
    if (isWs || !asyncOn || isRender || needsGfxOnlyOp)
        return RDNA4MTL4_FAM_GFX;
    if (garnet_async_compute_needs_gfx_fallback(1, argPrep ? 1 : 0, icbOrRt ? 1 : 0, incompatTex ? 1 : 0))
        return RDNA4MTL4_FAM_GFX;
    return RDNA4MTL4_FAM_COMPUTE;
}

// Reserve the final segment slot when switching to compute so a later graphics encoder can always open GFX.
static inline int rdna4mtl4_segment_next(rdna4mtl4_family cur, rdna4mtl4_family want,
                                         uint32_t nseg, uint32_t cap,
                                         uint32_t *outNseg) {
    if (!cap) {
        if (outNseg) *outNseg = nseg;
        return 0;
    }
    if (!nseg) {
        if (outNseg) *outNseg = 1u;
        return 1;
    }
    if (cur == want || nseg >= cap) {
        if (outNseg) *outNseg = nseg;
        return 0;
    }
    if (want == RDNA4MTL4_FAM_COMPUTE && nseg + 1u >= cap) {
        if (outNseg) *outNseg = nseg;
        return 0;
    }
    if (outNseg) *outNseg = nseg + 1u;
    return 1;
}

static inline bool rdna4mtl4_allocator_reset(rdna4mtl4_allocator *allocator) {
    if (allocator->busy || allocator->generation == UINT64_MAX) return false;
    ++allocator->generation;
    return true;
}

static inline bool rdna4mtl4_command_begin(rdna4mtl4_command *command, rdna4mtl4_allocator *allocator) {
    if (allocator->busy == UINT32_MAX || (command->state != RDNA4MTL4_IDLE &&
        (command->state != RDNA4MTL4_EXECUTABLE || command->generation == command->allocator->generation)))
        return false;
    ++allocator->busy;
    *command = (rdna4mtl4_command){
        .allocator = allocator,
        .generation = allocator->generation,
        .state = RDNA4MTL4_RECORDING,
    };
    return true;
}

static inline bool rdna4mtl4_command_end(rdna4mtl4_command *command) {
    if (command->state != RDNA4MTL4_RECORDING) return false;
    --command->allocator->busy;
    command->state = RDNA4MTL4_EXECUTABLE;
    return true;
}

static inline bool rdna4mtl4_command_submit(rdna4mtl4_command *command) {
    if (command->state != RDNA4MTL4_EXECUTABLE || command->generation != command->allocator->generation ||
        command->allocator->busy == UINT32_MAX)
        return false;
    ++command->allocator->busy;
    command->state = RDNA4MTL4_PENDING;
    return true;
}

static inline bool rdna4mtl4_command_discard(rdna4mtl4_command *command) {
    if (command->state == RDNA4MTL4_PENDING) return false;
    if (command->state == RDNA4MTL4_RECORDING) --command->allocator->busy;
    *command = (rdna4mtl4_command){0};
    return true;
}

static inline bool rdna4mtl4_command_retire(rdna4mtl4_command *command) {
    if (command->state != RDNA4MTL4_PENDING) return false;
    --command->allocator->busy;
    *command = (rdna4mtl4_command){0};
    return true;
}

typedef struct {
    VkDeviceAddress address;
    VkDeviceSize length;
    VkBuffer buffer;
} rdna4mtl4_bda_entry;

typedef struct {
    rdna4mtl4_bda_entry *entries;
    size_t count, capacity;
} garnet_bda_map_t;

static inline size_t rdna4mtl4_bda_lower_bound(const garnet_bda_map_t *map, VkDeviceAddress address) {
    size_t first = 0, end = map->count;
    while (first < end) {
        size_t middle = first + (end - first) / 2;
        if (map->entries[middle].address < address) first = middle + 1;
        else end = middle;
    }
    return first;
}

static inline bool rdna4mtl4_bda_insert(garnet_bda_map_t *map, VkDeviceAddress address,
                                        VkDeviceSize length, VkBuffer buffer) {
    if (!address || !length || !buffer || length - 1 > UINT64_MAX - address || map->count == map->capacity)
        return false;
    size_t slot = rdna4mtl4_bda_lower_bound(map, address);
    rdna4mtl4_bda_entry *entries = map->entries;
    if ((slot < map->count && length > entries[slot].address - address) ||
        (slot && entries[slot - 1].length > address - entries[slot - 1].address))
        return false;
    memmove(entries + slot + 1, entries + slot, (map->count - slot) * sizeof(*entries));
    entries[slot] = (rdna4mtl4_bda_entry){address, length, buffer};
    ++map->count;
    return true;
}

static inline bool rdna4mtl4_bda_remove(garnet_bda_map_t *map, VkDeviceAddress address, VkBuffer buffer) {
    size_t slot = rdna4mtl4_bda_lower_bound(map, address);
    rdna4mtl4_bda_entry *entries = map->entries;
    if (slot == map->count || entries[slot].address != address || entries[slot].buffer != buffer) return false;
    --map->count;
    memmove(entries + slot, entries + slot + 1, (map->count - slot) * sizeof(*entries));
    return true;
}

static inline bool rdna4mtl4_bda_lookup(const garnet_bda_map_t *map, VkDeviceAddress address,
                                       VkDeviceSize length, VkBuffer *buffer, VkDeviceSize *offset) {
    if (!length) return false;
    size_t slot = rdna4mtl4_bda_lower_bound(map, address);
    if (slot == map->count || map->entries[slot].address != address) {
        if (!slot) return false;
        --slot;
    }
    const rdna4mtl4_bda_entry *entry = &map->entries[slot];
    VkDeviceSize relative = address - entry->address;
    if (relative >= entry->length || length > entry->length - relative) return false;
    *buffer = entry->buffer;
    *offset = relative;
    return true;
}

enum {
    RDNA4MTL4_STAGE_VERTEX = 1u << 0,
    RDNA4MTL4_STAGE_FRAGMENT = 1u << 1,
    RDNA4MTL4_STAGE_OBJECT = 1u << 3,
    RDNA4MTL4_STAGE_MESH = 1u << 4,
    RDNA4MTL4_STAGE_DISPATCH = 1u << 27,
    RDNA4MTL4_STAGE_BLIT = 1u << 28,
    RDNA4MTL4_STAGE_ACCELERATION_STRUCTURE = 1u << 29,
    RDNA4MTL4_VISIBILITY_DEVICE = 1u << 0,
    RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS = 1u << 1,
};

static inline VkPipelineStageFlags2 rdna4mtl4_stage_mask(uint64_t stages, VkPipelineStageFlags2 enabled_optional) {
    if (stages == INT64_MAX) return VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    static const struct {
        uint32_t metal;
        VkPipelineStageFlags2 vulkan, requires;
    } mapping[] = {
        {RDNA4MTL4_STAGE_VERTEX, VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
            VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, 0},
        {RDNA4MTL4_STAGE_FRAGMENT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0},
        {RDNA4MTL4_STAGE_OBJECT, VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT},
        {RDNA4MTL4_STAGE_MESH, VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT},
        {RDNA4MTL4_STAGE_DISPATCH, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, 0},
        {RDNA4MTL4_STAGE_BLIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0},
        {RDNA4MTL4_STAGE_ACCELERATION_STRUCTURE, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR},
    };
    VkPipelineStageFlags2 mask = 0;
    for (size_t index = 0; index < sizeof(mapping) / sizeof(mapping[0]); ++index) {
        if ((stages & mapping[index].metal) && (enabled_optional & mapping[index].requires) == mapping[index].requires) {
            mask |= mapping[index].vulkan;
            stages &= ~(uint64_t)mapping[index].metal;
        }
    }
    return stages ? 0 : mask;
}

static inline bool rdna4mtl4_barrier(uint64_t after, uint64_t before, uint64_t visibility,
                                    VkPipelineStageFlags2 enabled_optional, VkMemoryBarrier2 *out) {
    const uint64_t valid_visibility = RDNA4MTL4_VISIBILITY_DEVICE | RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS;
    if (visibility & ~valid_visibility) return false;
    const VkPipelineStageFlags2 source = rdna4mtl4_stage_mask(after, enabled_optional);
    const VkPipelineStageFlags2 destination = rdna4mtl4_stage_mask(before, enabled_optional);
    if (!source || !destination) return false;
    if (after == RDNA4MTL4_STAGE_DISPATCH && before == RDNA4MTL4_STAGE_DISPATCH &&
        visibility == RDNA4MTL4_VISIBILITY_DEVICE) {
        *out = (VkMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
        };
        return true;
    }
    *out = (VkMemoryBarrier2){
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = source, .dstStageMask = destination,
        .srcAccessMask = visibility ? VK_ACCESS_2_MEMORY_WRITE_BIT : 0,
        .dstAccessMask = visibility ? VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT : 0,
    };
    return true;
}

enum {
    RDNA4MTL4_MAX_BUFFERS = 31,
    RDNA4MTL4_MAX_TEXTURES = 128,
    RDNA4MTL4_MAX_SAMPLERS = 16,
};

typedef enum {
    RDNA4MTL4_UNSET,
    RDNA4MTL4_NIL,
    RDNA4MTL4_ADDRESS,
    RDNA4MTL4_ADDRESS_STRIDED,
    RDNA4MTL4_BUFFER_RESOURCE,
    RDNA4MTL4_TEXTURE,
    RDNA4MTL4_SAMPLER,
} rdna4mtl4_binding_kind;

typedef struct {
    rdna4mtl4_binding_kind kind;
    uint64_t value, stride;
} rdna4mtl4_binding;

typedef struct {
    uint32_t buffers, textures, samplers;
    bool initialize_nil, attribute_strides;
    uint64_t generation;
    rdna4mtl4_binding slots[RDNA4MTL4_MAX_BUFFERS + RDNA4MTL4_MAX_TEXTURES + RDNA4MTL4_MAX_SAMPLERS];
} rdna4mtl4_arguments;

static inline bool rdna4mtl4_arguments_init(rdna4mtl4_arguments *table, uint64_t buffers, uint64_t textures,
                                           uint64_t samplers, bool initialize_nil, bool attribute_strides) {
    if (buffers > RDNA4MTL4_MAX_BUFFERS || textures > RDNA4MTL4_MAX_TEXTURES || samplers > RDNA4MTL4_MAX_SAMPLERS)
        return false;
    *table = (rdna4mtl4_arguments){.buffers = (uint32_t)buffers, .textures = (uint32_t)textures,
        .samplers = (uint32_t)samplers, .initialize_nil = initialize_nil,
        .attribute_strides = attribute_strides, .generation = 1};
    return true;
}

static inline int rdna4mtl4_argument_slot(const rdna4mtl4_arguments *table, rdna4mtl4_binding_kind kind, uint64_t index) {
    switch (kind) {
    case RDNA4MTL4_ADDRESS:
    case RDNA4MTL4_ADDRESS_STRIDED:
    case RDNA4MTL4_BUFFER_RESOURCE:
        return index < table->buffers ? (int)index : -1;
    case RDNA4MTL4_TEXTURE:
        return index < table->textures ? (int)(table->buffers + index) : -1;
    case RDNA4MTL4_SAMPLER:
        return index < table->samplers ? (int)(table->buffers + table->textures + index) : -1;
    default:
        return -1;
    }
}

static inline bool rdna4mtl4_argument_write(rdna4mtl4_arguments *table, uint64_t index, rdna4mtl4_binding binding) {
    const int slot = rdna4mtl4_argument_slot(table, binding.kind, index);
    if (slot < 0 || (binding.kind == RDNA4MTL4_ADDRESS_STRIDED && !table->attribute_strides)) return false;
    if (binding.kind != RDNA4MTL4_ADDRESS_STRIDED) binding.stride = 0;
    table->slots[slot] = binding.value ? binding : (rdna4mtl4_binding){.kind = RDNA4MTL4_NIL};
    if (!++table->generation) ++table->generation;
    return true;
}

static inline bool rdna4mtl4_argument_read(const rdna4mtl4_arguments *table, rdna4mtl4_binding_kind kind, uint64_t index,
                                          rdna4mtl4_binding *binding) {
    const int slot = rdna4mtl4_argument_slot(table, kind, index);
    if (slot < 0) return false;
    *binding = table->slots[slot];
    if (table->initialize_nil && binding->kind == RDNA4MTL4_UNSET) binding->kind = RDNA4MTL4_NIL;
    return true;
}

typedef struct {
    size_t wait_offset, wait_count;
    size_t update_offset, update_count;
} rdna4mtl4_fence_batch_item;

static inline bool rdna4mtl4_fence_batch_plan(
    const rdna4mtl4_fence_batch_item *items, size_t item_count,
    const uint64_t *waits, const uint64_t *updates,
    uint64_t *external_out, size_t external_capacity, size_t *external_count) {
    size_t total_external = 0;
    for (size_t i = 0; i < item_count; ++i) {
        for (size_t w = 0; w < items[i].wait_count; ++w) {
            const uint64_t token = waits[items[i].wait_offset + w];
            if (!token) return false;
            bool satisfied_earlier = false;
            for (size_t j = 0; j < i && !satisfied_earlier; ++j) {
                for (size_t u = 0; u < items[j].update_count; ++u) {
                    if (updates[items[j].update_offset + u] == token) {
                        satisfied_earlier = true;
                        break;
                    }
                }
            }
            if (satisfied_earlier) continue;
            for (size_t j = i; j < item_count; ++j) {
                for (size_t u = 0; u < items[j].update_count; ++u) {
                    if (updates[items[j].update_offset + u] == token) return false;
                }
            }
            bool duplicate = false;
            for (size_t k = 0; k < total_external; ++k) {
                if (external_out[k] == token) { duplicate = true; break; }
            }
            if (!duplicate) {
                if (total_external == external_capacity) return false;
                external_out[total_external++] = token;
            }
        }
    }
    *external_count = total_external;
    return true;
}

enum { RDNA4MTL4_MAX_SURFACE_INFLIGHT = 64 };

typedef struct {
    uint32_t surface_id;
    uint64_t seq;
} rdna4mtl4_surface_ref;

typedef struct {
    uint64_t next_seq;
    uint32_t count;
    uint32_t overflow_count;
    uint64_t overflow_seq;
    rdna4mtl4_surface_ref refs[RDNA4MTL4_MAX_SURFACE_INFLIGHT];
} rdna4mtl4_surface_tracker;

static inline uint64_t rdna4mtl4_surface_begin(rdna4mtl4_surface_tracker *tracker,
                                               const uint32_t *surface_ids, size_t count,
                                               bool *overflowed) {
    if (overflowed) *overflowed = false;
    if (!surface_ids || !count) return 0;
    bool has_any = false;
    for (size_t i = 0; i < count; ++i) {
        if (surface_ids[i]) { has_any = true; break; }
    }
    if (!has_any || tracker->next_seq == UINT64_MAX) return 0;
    const uint64_t seq = ++tracker->next_seq;
    bool ovf = false;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t sid = surface_ids[i];
        if (!sid) continue;
        bool dup = false;
        for (size_t j = 0; j < i; ++j) {
            if (surface_ids[j] == sid) { dup = true; break; }
        }
        if (dup) continue;
        if (tracker->count < RDNA4MTL4_MAX_SURFACE_INFLIGHT) {
            tracker->refs[tracker->count++] = (rdna4mtl4_surface_ref){sid, seq};
        } else {
            ovf = true;
        }
    }
    if (ovf) {
        ++tracker->overflow_count;
        tracker->overflow_seq = seq;
        if (overflowed) *overflowed = true;
    }
    return seq;
}

static inline void rdna4mtl4_surface_end(rdna4mtl4_surface_tracker *tracker,
                                         uint64_t seq, bool overflowed) {
    if (!seq) return;
    uint32_t out = 0;
    for (uint32_t i = 0; i < tracker->count; ++i) {
        if (tracker->refs[i].seq != seq) tracker->refs[out++] = tracker->refs[i];
    }
    tracker->count = out;
    if (overflowed && tracker->overflow_count) {
        if (--tracker->overflow_count == 0) tracker->overflow_seq = 0;
    }
}

static inline uint64_t rdna4mtl4_surface_wait_target(const rdna4mtl4_surface_tracker *tracker,
                                                     uint32_t surface_id) {
    if (!surface_id) return 0;
    uint64_t target = tracker->overflow_count ? tracker->overflow_seq : 0;
    for (uint32_t i = 0; i < tracker->count; ++i) {
        if (tracker->refs[i].surface_id == surface_id && tracker->refs[i].seq > target)
            target = tracker->refs[i].seq;
    }
    return target;
}

static inline bool rdna4mtl4_surface_is_done(const rdna4mtl4_surface_tracker *tracker,
                                             uint32_t surface_id, uint64_t target_seq) {
    if (!surface_id || !target_seq) return true;
    if (tracker->overflow_count && target_seq <= tracker->overflow_seq) return false;
    for (uint32_t i = 0; i < tracker->count; ++i) {
        if (tracker->refs[i].surface_id == surface_id && tracker->refs[i].seq <= target_seq)
            return false;
    }
    return true;
}

#endif
