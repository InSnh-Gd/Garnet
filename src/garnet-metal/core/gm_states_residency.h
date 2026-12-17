/*
 * gm_states_residency.h - hardware sampler deduplication & budget accounting,
 * depth-stencil Vulkan state conversion, and immutable residency-set snapshots.
 */
#ifndef GARNET_METAL_CORE_GM_STATES_RESIDENCY_H
#define GARNET_METAL_CORE_GM_STATES_RESIDENCY_H

#include "gm_vk_device.h"
#include "gm_texture_format.h"
#include "gm_command_sched.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_SAMPLER_CACHE_CAP 256u

typedef struct {
    uint8_t  min_filter;
    uint8_t  mag_filter;
    uint8_t  mip_filter;
    uint8_t  s_addr;
    uint8_t  t_addr;
    uint8_t  r_addr;
    uint8_t  border_color;
    uint8_t  normalized_coords;
    uint8_t  compare_func;
    uint8_t  max_anisotropy;
    uint8_t  is_compare_variant;
    uint8_t  is_integer_variant;
    uint8_t  reduction_mode;
    uint8_t  is_vk_ci;
    uint8_t  custom_border;
    uint8_t  force_seams_cubemap;
    float    lod_min_clamp;
    float    lod_max_clamp;
    float    mip_lod_bias;
    uint32_t custom_border_color[4];
} gm_sampler_key_t;

typedef struct {
    gm_sampler_key_t key;
    VkSampler        vk_sampler;
    uint32_t         refcnt;
    bool             occupied;
} gm_sampler_entry_t;

typedef struct {
    gm_vk_device_t    *vkd;
    gm_mutex_t         sampler_mu; /* Rank 4 */
    uint32_t           max_budget;
    uint32_t           actual_count;
    uint32_t           reserved_count;
    uint32_t           reserved_actual;
    gm_sampler_entry_t entries[GM_SAMPLER_CACHE_CAP];
} gm_sampler_mgr_t;

/* Compact Vulkan depth-stencil state cached on RDNA4DepthStencilState. */
typedef struct {
    bool                 depth_test_enable;
    bool                 depth_write_enable;
    VkCompareOp          depth_compare_op;
    bool                 stencil_test_enable;
    VkStencilOpState     front;
    VkStencilOpState     back;
} gm_depth_stencil_state_t;

typedef struct {
    uint32_t compare_fn;
    uint32_t stencil_fail_op;
    uint32_t depth_fail_op;
    uint32_t depth_stencil_pass_op;
    uint32_t read_mask;
    uint32_t write_mask;
} gm_stencil_desc_t;

/* Immutable residency snapshot (Metal 3 & Metal 4 residency sets).
 * Tracks generation-stamped summary flags and dedicated side arrays for non-async
 * textures and heaps so per-dispatch checks are O(1) with zero heap allocation
 * when residency sets contain only buffers. */
typedef enum {
    GM_RES_KIND_BUFFER            = 0,
    GM_RES_KIND_TEXTURE_ASYNC     = 1,
    GM_RES_KIND_TEXTURE_NON_ASYNC = 2,
    GM_RES_KIND_HEAP              = 3,
} gm_res_alloc_kind_t;

typedef struct {
    uintptr_t *allocations;
    uint8_t   *kinds;
    uint32_t   count;
    uint32_t   cap;

    uintptr_t *non_async_textures;
    uint32_t   non_async_tex_count;
    uint32_t   non_async_tex_cap;

    uintptr_t *heaps;
    uint32_t   heap_count;
    uint32_t   heap_cap;

    uint32_t   buffer_count;
    bool       has_non_async_textures;
    bool       has_heaps;
    uint64_t   generation;
} gm_residency_snapshot_t;

void     gm_sampler_mgr_init(gm_sampler_mgr_t *mgr, gm_vk_device_t *vkd, uint32_t max_budget);
void     gm_sampler_mgr_destroy(gm_sampler_mgr_t *mgr);
bool     gm_sampler_key_valid(const gm_sampler_key_t *k);
bool     gm_sampler_lod_clamp_is_noop(const gm_sampler_key_t *k, float lod_min, float lod_max);
bool     gm_sampler_lod_clamp_bias_is_noop(const gm_sampler_key_t *k,
                                           float lod_min, float lod_max, float mip_lod_bias);
VkSamplerCreateInfo gm_sampler_fallback_ci(void);
/* Clamp Metal SPI custom border color (3) to TransparentBlack (0) for gm2vrt_desc_sampler_word,
 * which accepts only standard Metal border color enum values 0..2. */
static inline uint32_t gm_sampler_v4_border_color(uint32_t mtl_border_color) {
    return (mtl_border_color <= 2u) ? mtl_border_color : 0u;
}
VkResult gm_sampler_acquire(gm_sampler_mgr_t *mgr, const gm_sampler_key_t *k, VkSampler *out);
VkResult gm_sampler_acquire_ci(gm_sampler_mgr_t *mgr, const VkSamplerCreateInfo *ci, VkSampler *out);
void     gm_sampler_release(gm_sampler_mgr_t *mgr, VkSampler sampler);

void gm_depth_stencil_build(uint32_t depth_compare_fn, bool depth_write,
                            const gm_stencil_desc_t *front,
                            const gm_stencil_desc_t *back,
                            gm_depth_stencil_state_t *out);
bool gm_depth_stencil_reads_depth(const gm_depth_stencil_state_t *st);
bool gm_depth_stencil_writes_depth(const gm_depth_stencil_state_t *st);
bool gm_depth_stencil_reads_stencil(const gm_depth_stencil_state_t *st);
bool gm_depth_stencil_writes_stencil(const gm_depth_stencil_state_t *st);

void gm_residency_init(gm_residency_snapshot_t *rs);
void gm_residency_destroy(gm_residency_snapshot_t *rs);
bool gm_residency_reserve(gm_residency_snapshot_t *rs, uint32_t capacity);
bool gm_residency_add_typed(gm_residency_snapshot_t *rs, uintptr_t alloc_id, gm_res_alloc_kind_t kind);
bool gm_residency_add_typed_unique(gm_residency_snapshot_t *rs, uintptr_t alloc_id, gm_res_alloc_kind_t kind);
bool gm_residency_remove(gm_residency_snapshot_t *rs, uintptr_t alloc_id);
bool gm_residency_needs_per_dispatch_scan(const gm_residency_snapshot_t *rs);
bool gm_residency_needs_per_dispatch_scan_ex(const gm_residency_snapshot_t *rs,
                                             bool any_heap_has_textures);
bool gm_residency_list_needs_per_dispatch_scan(const gm_residency_snapshot_t *const *sets,
                                               uint32_t set_count);
void gm_residency_attach_to_cb(const gm_residency_snapshot_t *rs, gm_cb_state_t *cb);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_STATES_RESIDENCY_H */
