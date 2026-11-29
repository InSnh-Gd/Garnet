#ifndef GARNET_RT_SBT_H
#define GARNET_RT_SBT_H

#include <stdbool.h>
#include <stdint.h>

enum {
    RDNA4RTR_SBT_RAYGEN,
    RDNA4RTR_SBT_MISS,
    RDNA4RTR_SBT_HIT,
    RDNA4RTR_SBT_CALLABLE,
    RDNA4RTR_SBT_SECTION_COUNT,
};

typedef struct {
    uint32_t handle_bytes;
    uint32_t handle_alignment;
    uint32_t base_alignment;
    uint32_t max_stride;
} rdna4rtr_sbt_limits;

typedef struct {
    uint32_t count;
    uint32_t payload_bytes;
} rdna4rtr_sbt_section;

typedef struct {
    uint64_t offset;
    uint64_t stride;
    uint64_t size;
} rdna4rtr_sbt_region;

typedef struct {
    rdna4rtr_sbt_region regions[RDNA4RTR_SBT_SECTION_COUNT];
    uint64_t bytes;
} rdna4rtr_sbt_layout;

static inline bool rdna4rtr_sbt_plan(const rdna4rtr_sbt_limits *limits,
                                    const rdna4rtr_sbt_section sections[RDNA4RTR_SBT_SECTION_COUNT],
                                    uint64_t address, uint64_t capacity, rdna4rtr_sbt_layout *out) {
    const uint64_t base_align = limits->base_alignment;
    const uint64_t record_align = limits->handle_alignment;
    if (!address || !limits->handle_bytes || !record_align || (record_align & (record_align - 1)) ||
        base_align < record_align || (base_align & (base_align - 1)) || sections[RDNA4RTR_SBT_RAYGEN].count != 1)
        return false;

    rdna4rtr_sbt_layout layout = {0};
    if (capacity > UINT64_MAX - address) capacity = UINT64_MAX - address;
    for (uint32_t section = 0; section < RDNA4RTR_SBT_SECTION_COUNT; ++section) {
        if (sections[section].count == 0) continue;
        uint64_t stride = (uint64_t)limits->handle_bytes + sections[section].payload_bytes;
        stride = (stride + record_align - 1) & ~(record_align - 1);
        if (stride > limits->max_stride) return false;

        const uint64_t padding = (-(address + layout.bytes)) & (base_align - 1);
        if (padding > capacity - layout.bytes) return false;
        const uint64_t offset = layout.bytes + padding;
        const uint64_t size = stride * sections[section].count;
        if (size > capacity - offset) return false;
        layout.regions[section] = (rdna4rtr_sbt_region){offset, stride, size};
        layout.bytes = offset + size;
    }
    *out = layout;
    return true;
}

#endif
