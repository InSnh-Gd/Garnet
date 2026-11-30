#ifndef GARNET_RT_SBT_H
#define GARNET_RT_SBT_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef enum {
    RDNA4RTR_PIPELINE_OFF = 0,
    RDNA4RTR_PIPELINE_FORCE = 1,
    RDNA4RTR_PIPELINE_AUTO = 2,
} rdna4rtr_pipeline_mode_t;

enum {
    RDNA4RTR_PROFILE_TRIANGLE_SINGLE = 1u << 0,
    RDNA4RTR_PROFILE_TRIANGLE_MULTI = 1u << 1,
    RDNA4RTR_PROFILE_PROCEDURAL_ANY_HIT = 1u << 2,
    RDNA4RTR_PROFILE_TRIANGLE_MASK = RDNA4RTR_PROFILE_TRIANGLE_SINGLE | RDNA4RTR_PROFILE_TRIANGLE_MULTI,
    RDNA4RTR_PROFILE_ANY_MASK = RDNA4RTR_PROFILE_TRIANGLE_MASK | RDNA4RTR_PROFILE_PROCEDURAL_ANY_HIT,
};

enum {
    RDNA4RTR_RAYGEN_ALLOW_PROCEDURAL = 1u << 0,
    RDNA4RTR_RAYGEN_PER_GEOM_SBT = 1u << 1,
    RDNA4RTR_RAYGEN_ALLOW_ANY_HIT = 1u << 2,
};

enum {
    RDNA4RTR_STAGE_INTERSECTION = 0u,
    RDNA4RTR_STAGE_ANY_HIT = 1u,
    RDNA4RTR_STAGE_CALLABLE = 2u,
};

/* Parse GARNET_RT_PIPELINE=0|1|auto. WindowServer is always forced OFF; "auto" stays on
 * VK_KHR_ray_query until hardware A/B benchmarks prove a win on the target GPU. */
static inline rdna4rtr_pipeline_mode_t rdna4rtr_parse_pipeline_mode(bool window_server, const char *mode) {
    if (window_server || !mode || !mode[0]) return RDNA4RTR_PIPELINE_OFF;
    if (strcmp(mode, "1") == 0) return RDNA4RTR_PIPELINE_FORCE;
    if (strcmp(mode, "auto") == 0) return RDNA4RTR_PIPELINE_AUTO;
    return RDNA4RTR_PIPELINE_OFF;
}

static inline bool rdna4rtr_pipeline_profile_enabled(rdna4rtr_pipeline_mode_t mode, uint32_t profile_bits) {
    if ((profile_bits & RDNA4RTR_PROFILE_ANY_MASK) == 0u) return false;
    return mode == RDNA4RTR_PIPELINE_FORCE;
}

static inline bool rdna4rtr_triangle_requested(bool window_server, const char *mode) {
    return rdna4rtr_parse_pipeline_mode(window_server, mode) == RDNA4RTR_PIPELINE_FORCE;
}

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

static inline uint64_t rdna4rtr_sbt_capacity(const rdna4rtr_sbt_limits *limits,
                                             uint32_t hit_slots, uint32_t callables) {
    if (!limits || !limits->handle_bytes || !limits->handle_alignment || !limits->base_alignment ||
        (limits->handle_alignment & (limits->handle_alignment - 1u)) ||
        (limits->base_alignment & (limits->base_alignment - 1u)) ||
        limits->base_alignment < limits->handle_alignment)
        return 0u;
    const uint64_t stride = ((uint64_t)limits->handle_bytes + limits->handle_alignment - 1u) &
                            ~((uint64_t)limits->handle_alignment - 1u);
    if (stride > limits->max_stride) return 0u;
    const uint32_t counts[RDNA4RTR_SBT_SECTION_COUNT] = {1u, 1u, hit_slots, callables};
    uint64_t total = 0u;
    for (uint32_t s = 0u; s < RDNA4RTR_SBT_SECTION_COUNT; ++s) {
        if (!counts[s]) continue;
        if (total > UINT64_MAX - limits->base_alignment) return 0u;
        total += limits->base_alignment;
        const uint64_t sec_bytes = stride * (uint64_t)counts[s];
        if (sec_bytes / stride != counts[s] || total > UINT64_MAX - sec_bytes) return 0u;
        total += sec_bytes;
    }
    return total;
}

#endif
