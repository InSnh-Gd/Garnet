/*
 * garnet_xlate_v4.h - ABI v4 translator C header & dynamic loader shim.
 * Synchronized with crates/garnetxlate/garnetxlate.h (ABI v4, SWMMAC bit 38, WMMA_VERSION=2).
 */
#ifndef GARNET_XLATE_V4_H
#define GARNET_XLATE_V4_H

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/gm_shader_xlate.h"

#define RDNA4X_V4_ABI_VERSION                4u
#define RDNA4X_V4_WMMA_VERSION               2u
#define RDNA4X_V4_KEY_TAG                    GM_XLATE_V4_KEY_TAG
#define RDNA4X_V4_LIB_NAME                   GM_XLATE_V4_LIB_NAME
#define RDNA4X_V4_CACHE_SUB                  GM_XLATE_V4_CACHE_SUB
#define RDNA4X_V4_DEEP_TG_THRESHOLD          GM_XLATE_V4_DEEP_TG_THRESHOLD
#define RDNA4X_V4_SLOT_GUEST_BIAS            GM_XLATE_V4_SLOT_GUEST_BIAS
#define RDNA4X_V4_BICUBIC_TEXELS_UNBOUND     0x00D240F0u

#define RDNA4X_V4_STAGE_VERTEX               0u
#define RDNA4X_V4_STAGE_FRAGMENT             1u
#define RDNA4X_V4_STAGE_KERNEL               2u
#define RDNA4X_V4_STAGE_OBJECT               3u
#define RDNA4X_V4_STAGE_MESH                 4u

/* Set-1 bindless descriptor heap layout constants. */
#define RDNA4X_V4_HEAP_BINDING_SAMPLED_IMAGES     0u
#define RDNA4X_V4_HEAP_BINDING_STORAGE_IMAGES     1u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN     2u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_COMPARE   3u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_INTEGER   4u
#define RDNA4X_V4_HEAP_BINDING_UNIFORM_TEXEL_BUFS 5u
#define RDNA4X_V4_HEAP_BINDING_STORAGE_TEXEL_BUFS 6u
#define RDNA4X_V4_HEAP_BINDING_COUNT              7u

/* Feature flags matching GARNETX_V4_FEAT_* (0..41). */
#define RDNA4X_V4_FEAT_BUFFER_DEVICE_ADDRESS         (UINT64_C(1) << 0)
#define RDNA4X_V4_FEAT_SHADER_INT64                  (UINT64_C(1) << 1)
#define RDNA4X_V4_FEAT_SHADER_FLOAT16                (UINT64_C(1) << 2)
#define RDNA4X_V4_FEAT_SHADER_INT16                  (UINT64_C(1) << 3)
#define RDNA4X_V4_FEAT_SHADER_INT8                   (UINT64_C(1) << 4)
#define RDNA4X_V4_FEAT_NULL_DESCRIPTOR               (UINT64_C(1) << 5)
#define RDNA4X_V4_FEAT_SCALAR_BLOCK_LAYOUT           (UINT64_C(1) << 6)
#define RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL         (UINT64_C(1) << 7)
#define RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS        (UINT64_C(1) << 8)
#define RDNA4X_V4_FEAT_ZERO_INIT_WORKGROUP_MEM       (UINT64_C(1) << 9)
#define RDNA4X_V4_FEAT_PIPELINE_ROBUSTNESS           (UINT64_C(1) << 10)
#define RDNA4X_V4_FEAT_ROBUST_BUFFER_ACCESS2         (UINT64_C(1) << 11)
#define RDNA4X_V4_FEAT_ROBUST_BUFFER_UAB             (UINT64_C(1) << 12)
#define RDNA4X_V4_FEAT_ROBUST_IMAGE_ACCESS2          (UINT64_C(1) << 13)
#define RDNA4X_V4_FEAT_RAY_QUERY                     (UINT64_C(1) << 14)
#define RDNA4X_V4_FEAT_ACCEL_STRUCT                  (UINT64_C(1) << 15)
#define RDNA4X_V4_FEAT_MULTI_LEVEL_RT                (UINT64_C(1) << 16)
#define RDNA4X_V4_FEAT_MESH_SHADER                   (UINT64_C(1) << 17)
#define RDNA4X_V4_FEAT_TESSELLATION                  (UINT64_C(1) << 18)
#define RDNA4X_V4_FEAT_STORAGE_IMAGE_READ_WO         (UINT64_C(1) << 19)
#define RDNA4X_V4_FEAT_STORAGE_IMAGE_WRITE_WO        (UINT64_C(1) << 20)
#define RDNA4X_V4_FEAT_SHADER_RESOURCE_MIN_LOD       (UINT64_C(1) << 21)
#define RDNA4X_V4_FEAT_FRAGMENT_STORES_ATOMICS       (UINT64_C(1) << 22)
#define RDNA4X_V4_FEAT_VERTEX_STORES_ATOMICS         (UINT64_C(1) << 23)
#define RDNA4X_V4_FEAT_DESCRIPTOR_INDEXING           (UINT64_C(1) << 24)
#define RDNA4X_V4_FEAT_MAINTENANCE4                  (UINT64_C(1) << 25)
#define RDNA4X_V4_FEAT_SYNCHRONIZATION2              (UINT64_C(1) << 26)
#define RDNA4X_V4_FEAT_VULKAN_MEMORY_MODEL           (UINT64_C(1) << 27)
#define RDNA4X_V4_FEAT_STORAGE_16BIT                 (UINT64_C(1) << 28)
#define RDNA4X_V4_FEAT_STORAGE_8BIT                  (UINT64_C(1) << 29)
#define RDNA4X_V4_FEAT_INT64_ATOMICS                 (UINT64_C(1) << 30)
#define RDNA4X_V4_FEAT_COOPERATIVE_MATRIX            (UINT64_C(1) << 31)
#define RDNA4X_V4_FEAT_SHADER_BFLOAT16               (UINT64_C(1) << 32)
#define RDNA4X_V4_FEAT_SHADER_FLOAT8                 (UINT64_C(1) << 33)
#define RDNA4X_V4_FEAT_FRAGMENT_SHADER_BARYCENTRIC   (UINT64_C(1) << 34)
#define RDNA4X_V4_FEAT_SHADER_RESOURCE_RESIDENCY     (UINT64_C(1) << 35)
#define RDNA4X_V4_FEAT_FRAGMENT_SHADER_PIXEL_INTERLOCK (UINT64_C(1) << 36)
#define RDNA4X_V4_FEAT_SHADER_SPLIT_BARRIER          (UINT64_C(1) << 37)
#define RDNA4X_V4_FEAT_GARNET_SWMMAC                 (UINT64_C(1) << 38)
#define RDNA4X_V4_FEAT_INT_DOT_PRODUCT               (UINT64_C(1) << 39)
/* Bit 40 uses inverted opt-out polarity (0 = StorageImageMultisample enabled, default on RDNA4). */
#define RDNA4X_V4_FEAT_NO_STORAGE_IMAGE_MULTISAMPLE  (UINT64_C(1) << 40)
#define RDNA4X_V4_FEAT_DYNAMIC_RENDERING_LOCAL_READ  (UINT64_C(1) << 41)
#define RDNA4X_V4_FEAT_ATOMIC_FLOAT32                (UINT64_C(1) << 42)
#define RDNA4X_V4_FEAT_ATOMIC_FLOAT32_MINMAX         (UINT64_C(1) << 43)
#define RDNA4X_V4_FEAT_COMPUTE_DERIVATIVES           (UINT64_C(1) << 44)
#define RDNA4X_V4_FEAT_MAINTENANCE8                  (UINT64_C(1) << 45)
#define RDNA4X_V4_FEAT_MAXIMAL_RECONVERGENCE         (UINT64_C(1) << 46)
#define RDNA4X_V4_FEAT_SUBGROUP_UNIFORM_CF           (UINT64_C(1) << 47)
#define RDNA4X_V4_FEAT_SHADER_FMA                    (UINT64_C(1) << 48)
#define RDNA4X_V4_FEAT_SUBGROUP_ROTATE               (UINT64_C(1) << 49)
#define RDNA4X_V4_FEAT_WORKGROUP_EXPLICIT_LAYOUT     (UINT64_C(1) << 50)
#define RDNA4X_V4_FEAT_SHADER_QUAD_CONTROL           (UINT64_C(1) << 51)
#define RDNA4X_V4_FEAT_ROAA_COLOR                    (UINT64_C(1) << 52)
#define RDNA4X_V4_FEAT_ATTACHMENT_FEEDBACK_LOOP      (UINT64_C(1) << 53)
#define RDNA4X_V4_FEAT_SHADER_STENCIL_EXPORT         (UINT64_C(1) << 54)
#define RDNA4X_V4_FEAT_PROVOKING_VERTEX_LAST         (UINT64_C(1) << 55)
#define RDNA4X_V4_FEAT_BORDER_COLOR_SWIZZLE          (UINT64_C(1) << 56)
#define RDNA4X_V4_FEAT_DEPTH_CLAMP_CLIP              (UINT64_C(1) << 57)
#define RDNA4X_V4_FEAT_SHADER_FLOAT64                (UINT64_C(1) << 58)
#define RDNA4X_V4_FEAT_STORAGE_IO16_PC               (UINT64_C(1) << 59)
#define RDNA4X_V4_FEAT_ATOMIC_FLOAT16                (UINT64_C(1) << 60)
#define RDNA4X_V4_FEAT_IMAGE_INT64_ATOMICS           (UINT64_C(1) << 61)

/* Compile option flags. */
#define RDNA4X_V4_OPT_OPENCL_MODE        (1u << 0)
#define RDNA4X_V4_OPT_STANDALONE_STAGE   (1u << 1)
#define RDNA4X_V4_OPT_WIDE_BUFFERS       (1u << 2)
#define RDNA4X_V4_OPT_RT_CURVES          (1u << 3)
#define RDNA4X_V4_OPT_RT_MOTION          (1u << 4)
#define RDNA4X_V4_OPT_RT_IFT             (1u << 5)
#define RDNA4X_V4_OPT_NO_FOLD_MATMUL2D        (1u << 6)
#define RDNA4X_V4_OPT_NATIVE_FASTPATH         (1u << 7)
#define RDNA4X_V4_OPT_RASTERIZATION_DISABLED  (1u << 8)
#define RDNA4X_V4_OPT_PARTIAL_THREADGROUPS    (1u << 9)

static inline uint32_t rdna4x_v4_apply_fastpath_env(uint32_t opts, const char *envVal) {
    if (envVal && strcmp(envVal, "0") == 0) {
        return opts & ~RDNA4X_V4_OPT_NATIVE_FASTPATH;
    }
    if (envVal && strcmp(envVal, "1") == 0) {
        return opts | RDNA4X_V4_OPT_NATIVE_FASTPATH;
    }
    return opts;
}

static inline uint32_t rdna4x_v4_apply_rasterization_opt(uint32_t opts, int rasterization_enabled) {
    if (!rasterization_enabled) {
        return opts | RDNA4X_V4_OPT_RASTERIZATION_DISABLED;
    }
    return opts & ~RDNA4X_V4_OPT_RASTERIZATION_DISABLED;
}

#define RDNA4X_V4_RT_PROFILE_TRIANGLE_SINGLE    (1u << 0)
#define RDNA4X_V4_RT_PROFILE_TRIANGLE_MULTI     (1u << 1)
#define RDNA4X_V4_RT_PROFILE_PROCEDURAL_ANY_HIT (1u << 2)

#define RDNA4X_V4_RT_RAYGEN_ALLOW_PROCEDURAL    (1u << 0)
#define RDNA4X_V4_RT_RAYGEN_PER_GEOM_SBT        (1u << 1)
#define RDNA4X_V4_RT_RAYGEN_ALLOW_ANY_HIT       (1u << 2)

#define RDNA4X_V4_RT_STAGE_INTERSECTION         0u
#define RDNA4X_V4_RT_STAGE_ANY_HIT              1u
#define RDNA4X_V4_RT_STAGE_CALLABLE             2u

#define RDNA4X_V4_MAX_VERTEX_LAYOUTS            31u
#define RDNA4X_V4_MAX_VERTEX_ATTRIBUTES         31u
#define RDNA4X_V4_STRIDE_DYNAMIC                0xFFFFFFFFu

/* MTLStepFunction raw values (0..4 match MTLVertexStepFunction; 5..8 are compute stage-in). */
#define RDNA4X_V4_STEP_CONSTANT                 0u
#define RDNA4X_V4_STEP_PER_VERTEX               1u
#define RDNA4X_V4_STEP_PER_INSTANCE             2u
#define RDNA4X_V4_STEP_PER_PATCH                3u
#define RDNA4X_V4_STEP_PER_PATCH_CONTROL_POINT  4u
#define RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X     5u
#define RDNA4X_V4_STEP_THREAD_POS_IN_GRID_Y     6u
#define RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X_IDX 7u
#define RDNA4X_V4_STEP_THREAD_POS_IN_GRID_Y_IDX 8u

/* Compute stageInputDescriptor index metadata packed into rdna4x_v4_vertex_descriptor_t.reserved
 * (render vertex descriptors keep reserved == 0; non-indexed compute layouts also keep 0):
 *   bits [0..4] = indexBufferIndex (0..30)
 *   bit  [8]    = indexType (0 = MTLIndexTypeUInt16, 1 = MTLIndexTypeUInt32). */
#define RDNA4X_V4_STAGE_IN_INDEX_BUF_MASK       0x1Fu
#define RDNA4X_V4_STAGE_IN_INDEX_TYPE_SHIFT     8u
#define RDNA4X_V4_STAGE_IN_INDEX_TYPE_MASK      0x1u
#define RDNA4X_V4_STAGE_IN_RESERVED_VALID_MASK  0x11Fu

/* Wire-ABI C structs verified by tools/rdna4/check-dep-abi.py. */
typedef struct {
    uint32_t buffer_index;
    uint32_t stride;
    uint32_t step_function;
    uint32_t step_rate;
} rdna4x_v4_vertex_buffer_layout_t;

typedef struct {
    uint32_t attribute_index;
    uint32_t format;
    uint32_t offset;
    uint32_t buffer_index;
} rdna4x_v4_vertex_attribute_t;

typedef struct {
    uint32_t struct_size;
    uint32_t layout_count;
    uint32_t attribute_count;
    uint32_t reserved;
    const rdna4x_v4_vertex_buffer_layout_t *layouts;
    const rdna4x_v4_vertex_attribute_t *attributes;
} rdna4x_v4_vertex_descriptor_t;

typedef struct {
    const uint8_t *symbol;
    size_t symbol_len;
    const uint8_t *air;
    size_t air_len;
} rdna4x_v4_linked_t;

typedef struct GarnetxV4Module rdna4x_v4_module_t;

typedef struct {
    const uint8_t *symbol;
    size_t symbol_len;
    const rdna4x_v4_module_t *module;
} rdna4x_v4_linked_handle_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t api_version;
    uint32_t max_push_constants_size;
    uint32_t subgroup_size;
    uint32_t min_subgroup_size;
    uint32_t max_subgroup_size;
    uint32_t max_compute_shared_memory_size;
    uint32_t max_compute_workgroup_invocations;
    uint32_t max_compute_workgroup_size_x;
    uint32_t max_compute_workgroup_size_y;
    uint32_t max_compute_workgroup_size_z;
    uint32_t min_storage_buffer_offset_alignment;
    uint32_t max_storage_buffer_range;
    uint64_t feature_flags;
    uint64_t reserved;
} rdna4x_v4_device_profile_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t raster_samples;
    uint32_t timeout_ms;
    uint32_t color_format_count;
    uint32_t color_formats[8];
    uint32_t depth_format;
    uint32_t stencil_format;
    const rdna4x_v4_vertex_descriptor_t *vertex_descriptor;
} rdna4x_v4_compile_options_t;

/* Specialization constant kinds 0..9. */
typedef enum {
    RDNA4X_V4_SPEC_LOCAL_SIZE_X      = 0u,
    RDNA4X_V4_SPEC_LOCAL_SIZE_Y      = 1u,
    RDNA4X_V4_SPEC_LOCAL_SIZE_Z      = 2u,
    RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE   = 3u,
    RDNA4X_V4_SPEC_DEEP_THREADGROUP  = 4u,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_X  = 5u,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y  = 6u,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z  = 7u,
    RDNA4X_V4_SPEC_MULTI_REGION      = 8u,
    RDNA4X_V4_SPEC_TG_LENGTH         = 9u,
} rdna4x_v4_spec_key_kind_t;

typedef struct {
    uint32_t id;
    uint32_t kind;
    uint32_t index;
} rdna4x_v4_spec_entry_t;

typedef struct {
    uint32_t        local_xyz[3];
    uint32_t        flags;
    int             multi_region;
    const uint32_t *tg_lengths;
    size_t          tg_count;
} rdna4x_v4_dispatch_spec_t;

/* Dynamic symbol table for libgarnetxlate.dylib (ABI v4). */
typedef struct {
    void *dl;
    uint32_t (*abi_version)(void);
    void (*freep)(uint8_t *ptr, size_t len);
    int (*profile_fingerprint)(const rdna4x_v4_device_profile_t *profile, uint8_t *out_sha256, char *err, size_t err_len);
    int (*inspect_air)(const uint8_t *air, size_t air_len, uint8_t **out_json, size_t *out_json_len, char *err, size_t err_len);
    int (*translate_stage)(const uint8_t *air, size_t air_len, const uint8_t *entry_name, size_t entry_name_len, const rdna4x_v4_linked_t *linked, size_t nlinked, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*translate_matmul2d)(const uint8_t *air, size_t air_len, const uint8_t *entry_name, size_t entry_name_len, const rdna4x_v4_device_profile_t *profile, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*translate_render)(const uint8_t *vert_air, size_t vert_air_len, const uint8_t *vert_name, size_t vert_name_len, const uint8_t *frag_air, size_t frag_air_len, const uint8_t *frag_name, size_t frag_name_len, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_vert_spv, size_t *out_vert_spv_len, uint8_t **out_frag_spv, size_t *out_frag_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*translate_render_linked)(const uint8_t *vert_air, size_t vert_air_len, const uint8_t *vert_name, size_t vert_name_len, const rdna4x_v4_linked_t *vert_linked, size_t nvert_linked, const uint8_t *frag_air, size_t frag_air_len, const uint8_t *frag_name, size_t frag_name_len, const rdna4x_v4_linked_t *frag_linked, size_t nfrag_linked, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_vert_spv, size_t *out_vert_spv_len, uint8_t **out_frag_spv, size_t *out_frag_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*specialize_spirv)(const uint8_t *spv, size_t spv_len, const uint32_t *spec_ids, const uint32_t *spec_vals, size_t count, uint8_t **out_spv, size_t *out_spv_len, char *err, size_t err_len);
    int (*texture_word)(uint32_t pixel_format, uint32_t swz_r, uint32_t swz_g, uint32_t swz_b, uint32_t swz_a, uint32_t *out_word);
    uint32_t (*bicubic_texels)(uint32_t mtl_pixel_format, uint32_t swizzle_packed);
    uint32_t (*int_channels)(uint32_t mtl_pixel_format);
    int (*sampler_word)(uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter, uint32_t s_addr, uint32_t t_addr, uint32_t r_addr, uint32_t border_color, uint32_t normalized_coords, float lod_min_clamp, float lod_max_clamp, uint32_t max_anisotropy, uint32_t compare_func, uint32_t reduction_mode, uint32_t *out_word);
    uint32_t (*rt_pipeline_profile)(const uint8_t *air, size_t air_len);
    int (*lower_rt_raygen)(const uint8_t *spv, size_t spv_len, uint32_t flags, uint8_t **out_spv, size_t *out_spv_len, char *err, size_t err_len);
    int (*lower_rt_stage)(const uint8_t *air, size_t air_len, const uint8_t *symbol, size_t symbol_len, uint32_t stage_kind, const rdna4x_v4_device_profile_t *profile, uint8_t **out_spv, size_t *out_spv_len, char *err, size_t err_len);
    int (*module_create)(const uint8_t *air, size_t air_len, rdna4x_v4_module_t **out_module, char *err, size_t err_len);
    void (*module_destroy)(rdna4x_v4_module_t *module);
    int (*translate_stage_modules)(const rdna4x_v4_module_t *module, const uint8_t *entry_name, size_t entry_name_len, const rdna4x_v4_linked_handle_t *linked, size_t nlinked, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_spv, size_t *out_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
    int (*translate_render_modules)(const rdna4x_v4_module_t *vert_module, const uint8_t *vert_name, size_t vert_name_len, const rdna4x_v4_linked_handle_t *vert_linked, size_t nvert_linked, const rdna4x_v4_module_t *frag_module, const uint8_t *frag_name, size_t frag_name_len, const rdna4x_v4_linked_handle_t *frag_linked, size_t nfrag_linked, const rdna4x_v4_device_profile_t *profile, const rdna4x_v4_compile_options_t *opts, uint8_t **out_vert_spv, size_t *out_vert_spv_len, uint8_t **out_frag_spv, size_t *out_frag_spv_len, uint8_t **out_meta, size_t *out_meta_len, char *err, size_t err_len);
} rdna4x_v4_xlib;

static inline int rdna4x_v4_xlib_load(rdna4x_v4_xlib *x, const char *path, char *err, size_t err_len) {
    if (!x || !path || !path[0]) return -1;
    memset(x, 0, sizeof(*x));
    void *h = dlopen(path, RTLD_LOCAL | RTLD_NOW);
    if (!h) {
        if (err && err_len) snprintf(err, err_len, "dlopen failed: %s", dlerror());
        return -1;
    }
    x->dl = h;
    *(void **)&x->abi_version = dlsym(h, "garnetx_abi_version");
    *(void **)&x->freep = dlsym(h, "garnetx_free");
    *(void **)&x->profile_fingerprint = dlsym(h, "garnetx_v4_profile_fingerprint");
    *(void **)&x->inspect_air = dlsym(h, "garnetx_v4_inspect_air");
    *(void **)&x->translate_stage = dlsym(h, "garnetx_v4_translate_stage");
    *(void **)&x->translate_matmul2d = dlsym(h, "garnetx_v4_translate_matmul2d");
    *(void **)&x->translate_render = dlsym(h, "garnetx_v4_translate_render");
    *(void **)&x->translate_render_linked = dlsym(h, "garnetx_v4_translate_render_linked");
    *(void **)&x->specialize_spirv = dlsym(h, "garnetx_v4_specialize_spirv");
    *(void **)&x->texture_word = dlsym(h, "garnetx_v4_texture_word");
    *(void **)&x->bicubic_texels = dlsym(h, "garnetx_v4_bicubic_texels");
    *(void **)&x->int_channels = dlsym(h, "garnetx_v4_int_channels");
    *(void **)&x->sampler_word = dlsym(h, "garnetx_v4_sampler_word");
    *(void **)&x->rt_pipeline_profile = dlsym(h, "garnetx_v4_rt_pipeline_profile");
    *(void **)&x->lower_rt_raygen = dlsym(h, "garnetx_v4_lower_rt_raygen");
    *(void **)&x->lower_rt_stage = dlsym(h, "garnetx_v4_lower_rt_stage");
    *(void **)&x->module_create = dlsym(h, "garnetx_v4_module_create");
    *(void **)&x->module_destroy = dlsym(h, "garnetx_v4_module_destroy");
    *(void **)&x->translate_stage_modules = dlsym(h, "garnetx_v4_translate_stage_modules");
    *(void **)&x->translate_render_modules = dlsym(h, "garnetx_v4_translate_render_modules");

    if (!x->abi_version || !x->freep || !x->profile_fingerprint || !x->inspect_air ||
        !x->translate_stage || !x->translate_render || !x->specialize_spirv ||
        !x->texture_word || !x->sampler_word) {
        if (err && err_len) snprintf(err, err_len, "missing required ABI v4 symbol");
        return -1;
    }
    if (x->abi_version() != RDNA4X_V4_ABI_VERSION) {
        if (err && err_len) snprintf(err, err_len, "ABI version mismatch: got %u", x->abi_version());
        return -1;
    }
    return 0;
}

/* Inline pure-C helpers expected by garnet_xlate_v4_bind.h and native tests. */
static inline uint64_t rdna4x_v4_encode_resource_id(uint32_t slot, uint32_t word) {
    if (slot == 0u) return 0ull;
    return (((uint64_t)word) << 32u) | (uint64_t)slot;
}

static inline int rdna4x_v4_slot_guest_base(uint64_t gpu_va, uint64_t *out_base) {
    if (gpu_va == 0ull || !out_base) return 0;
    *out_base = gpu_va - RDNA4X_V4_SLOT_GUEST_BIAS;
    return 1;
}

static inline int rdna4x_v4_private_arena_bytes(uint32_t slot_bytes, uint64_t max_threads, uint64_t *out_bytes) {
    if (!out_bytes) return 0;
    if (slot_bytes == 0u) { *out_bytes = 0ull; return 1; }
    if (max_threads == 0ull || (uint64_t)slot_bytes > UINT64_MAX / max_threads) return 0;
    uint64_t raw = (uint64_t)slot_bytes * max_threads;
    if (raw > UINT64_MAX - 15ull) return 0;
    *out_bytes = (raw + 15ull) & ~15ull;
    return 1;
}

static inline int rdna4x_v4_build_spec_values(const rdna4x_v4_spec_entry_t *entries, size_t nentries,
                                              const rdna4x_v4_dispatch_spec_t *ds,
                                              uint32_t *ids_out, uint32_t *vals_out,
                                              size_t cap, size_t *count_out) {
    if (!entries || !ds || !ids_out || !vals_out || !count_out || nentries > cap) return -1;
    uint32_t lx = ds->local_xyz[0] ? ds->local_xyz[0] : 1u;
    uint32_t ly = ds->local_xyz[1] ? ds->local_xyz[1] : 1u;
    uint32_t lz = ds->local_xyz[2] ? ds->local_xyz[2] : 1u;
    uint64_t flat = (uint64_t)lx * (uint64_t)ly * (uint64_t)lz;
    if (flat == 0ull || flat > UINT32_MAX) return -1;
    uint32_t deep = (lz > RDNA4X_V4_DEEP_TG_THRESHOLD) ? 1u : 0u;
    for (size_t i = 0u; i < nentries; ++i) {
        ids_out[i] = entries[i].id;
        switch (entries[i].kind) {
        case RDNA4X_V4_SPEC_LOCAL_SIZE_X:     vals_out[i] = lx; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Y:     vals_out[i] = ly; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Z:     vals_out[i] = lz; break;
        case RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE:  vals_out[i] = (uint32_t)flat; break;
        case RDNA4X_V4_SPEC_DEEP_THREADGROUP: vals_out[i] = deep; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_X: vals_out[i] = deep ? (uint32_t)flat : lx; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y: vals_out[i] = deep ? 1u : ly; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z: vals_out[i] = deep ? 1u : lz; break;
        case RDNA4X_V4_SPEC_MULTI_REGION:     vals_out[i] = ds->multi_region ? 1u : 0u; break;
        case RDNA4X_V4_SPEC_TG_LENGTH:
            if (!ds->tg_lengths || entries[i].index >= ds->tg_count) return -1;
            vals_out[i] = ds->tg_lengths[entries[i].index];
            break;
        default:
            return -1;
        }
    }
    *count_out = nentries;
    return 0;
}

static inline void rdna4x_v4_cache_key(char out[17], const uint8_t uuid[16],
                                       const uint8_t fp[32], const char *build_id) {
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, RDNA4X_V4_KEY_TAG, strlen(RDNA4X_V4_KEY_TAG));
    if (uuid) gm_sha256_update(&ctx, uuid, 16u);
    if (fp) gm_sha256_update(&ctx, fp, 32u);
    if (build_id) gm_sha256_update(&ctx, build_id, strlen(build_id));
    uint32_t wv = RDNA4X_V4_WMMA_VERSION;
    gm_sha256_update(&ctx, &wv, sizeof(wv));
    uint8_t digest[32];
    gm_sha256_final(&ctx, digest);
    gm_hex_encode(digest, 8u, out);
}

static inline int rdna4x_v4_render_cache_sha_v2(char out[65], const char *vsha, const char *fsha,
                                                const uint32_t *color_fmts, uint32_t ncolors,
                                                uint32_t depth_fmt, uint32_t stencil_fmt,
                                                uint32_t samples,
                                                const rdna4x_v4_vertex_descriptor_t *vd) {
    if (!out || !vsha) return -1;
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, "rpair-v4", 8u);
    gm_sha256_update(&ctx, vsha, strlen(vsha));
    if (fsha) gm_sha256_update(&ctx, fsha, strlen(fsha));
    gm_sha256_update(&ctx, &ncolors, sizeof(ncolors));
    if (ncolors && color_fmts) gm_sha256_update(&ctx, color_fmts, ncolors * sizeof(uint32_t));
    gm_sha256_update(&ctx, &depth_fmt, sizeof(depth_fmt));
    gm_sha256_update(&ctx, &stencil_fmt, sizeof(stencil_fmt));
    gm_sha256_update(&ctx, &samples, sizeof(samples));
    if (vd && (vd->layout_count > 0u || vd->attribute_count > 0u)) {
        gm_sha256_update(&ctx, &vd->layout_count, sizeof(vd->layout_count));
        if (vd->layout_count && vd->layouts)
            gm_sha256_update(&ctx, vd->layouts, vd->layout_count * sizeof(*vd->layouts));
        gm_sha256_update(&ctx, &vd->attribute_count, sizeof(vd->attribute_count));
        if (vd->attribute_count && vd->attributes)
            gm_sha256_update(&ctx, vd->attributes, vd->attribute_count * sizeof(*vd->attributes));
    }
    uint8_t digest[32];
    gm_sha256_final(&ctx, digest);
    gm_hex_encode(digest, 32u, out);
    return 0;
}

static inline int rdna4x_v4_render_cache_sha(char out[65], const char *vsha, const char *fsha,
                                             const uint32_t *color_fmts, uint32_t ncolors,
                                             uint32_t depth_fmt, uint32_t stencil_fmt,
                                             uint32_t samples) {
    return rdna4x_v4_render_cache_sha_v2(out, vsha, fsha, color_fmts, ncolors,
                                         depth_fmt, stencil_fmt, samples, NULL);
}

static inline int rdna4x_v4_stage_input_is_indexed_step(uint32_t step_function) {
    return (step_function == RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X_IDX ||
            step_function == RDNA4X_V4_STEP_THREAD_POS_IN_GRID_Y_IDX) ? 1 : 0;
}

static inline int rdna4x_v4_stage_input_pack_index(uint32_t index_type,
                                                   uint32_t index_buffer_index,
                                                   int has_indexed_layout,
                                                   uint32_t *out_reserved) {
    if (!out_reserved) return -1;
    if (!has_indexed_layout) {
        *out_reserved = 0u;
        return 0;
    }
    if (index_type > 1u || index_buffer_index >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) return -1;
    *out_reserved = (index_type << RDNA4X_V4_STAGE_IN_INDEX_TYPE_SHIFT) |
                    (index_buffer_index & RDNA4X_V4_STAGE_IN_INDEX_BUF_MASK);
    return 0;
}

static inline int rdna4x_v4_stage_input_unpack_index(uint32_t reserved,
                                                     uint32_t *out_index_type,
                                                     uint32_t *out_index_buffer_index) {
    if ((reserved & ~RDNA4X_V4_STAGE_IN_RESERVED_VALID_MASK) != 0u) return -1;
    const uint32_t buf_idx = reserved & RDNA4X_V4_STAGE_IN_INDEX_BUF_MASK;
    if (buf_idx >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) return -1;
    const uint32_t itype = (reserved >> RDNA4X_V4_STAGE_IN_INDEX_TYPE_SHIFT) & RDNA4X_V4_STAGE_IN_INDEX_TYPE_MASK;
    if (out_index_type) *out_index_type = itype;
    if (out_index_buffer_index) *out_index_buffer_index = buf_idx;
    return 0;
}

static inline int rdna4x_v4_vertex_descriptor_validate(const rdna4x_v4_vertex_descriptor_t *vd,
                                                       int is_compute) {
    if (!vd) return 0;
    if (vd->struct_size != (uint32_t)sizeof(*vd)) return -1;
    if (vd->layout_count > RDNA4X_V4_MAX_VERTEX_LAYOUTS ||
        vd->attribute_count > RDNA4X_V4_MAX_VERTEX_ATTRIBUTES) {
        return -1;
    }
    if ((vd->layout_count > 0u && !vd->layouts) ||
        (vd->attribute_count > 0u && !vd->attributes)) {
        return -1;
    }
    if (!is_compute) {
        if (vd->reserved != 0u) return -1;
    } else if (rdna4x_v4_stage_input_unpack_index(vd->reserved, NULL, NULL) != 0) {
        return -1;
    }
    for (uint32_t i = 0u; i < vd->layout_count; ++i) {
        if (vd->layouts[i].buffer_index >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) return -1;
    }
    for (uint32_t i = 0u; i < vd->attribute_count; ++i) {
        if (vd->attributes[i].attribute_index >= RDNA4X_V4_MAX_VERTEX_ATTRIBUTES ||
            vd->attributes[i].buffer_index >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) {
            return -1;
        }
    }
    return 0;
}

static inline int rdna4x_v4_init_stage_compile_options(rdna4x_v4_compile_options_t *opts,
                                                       uint32_t flags,
                                                       const rdna4x_v4_vertex_descriptor_t *stage_input) {
    if (!opts) return -1;
    if (stage_input && rdna4x_v4_vertex_descriptor_validate(stage_input, 1) != 0) return -1;
    const int has_vd = (stage_input && (stage_input->layout_count > 0u || stage_input->attribute_count > 0u)) ? 1 : 0;
    memset(opts, 0, sizeof(*opts));
    opts->struct_size = (uint32_t)sizeof(*opts);
    opts->version = RDNA4X_V4_ABI_VERSION;
    opts->flags = flags;
    if (has_vd) opts->vertex_descriptor = stage_input;
    return 0;
}

static inline int rdna4x_v4_stage_cache_sha_with_vdesc(char out[65],
                                                       const char *base_sha,
                                                       const rdna4x_v4_vertex_descriptor_t *vd) {
    if (out) out[0] = '\0';
    if (!out || !base_sha || strlen(base_sha) != 64u) return -1;
    if (vd && rdna4x_v4_vertex_descriptor_validate(vd, 1) != 0) return -1;
    if (!vd || (vd->layout_count == 0u && vd->attribute_count == 0u)) {
        memcpy(out, base_sha, 65u);
        return 0;
    }
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, "stage-vd-v1", 11u);
    gm_sha256_update(&ctx, base_sha, 64u);
    gm_sha256_update(&ctx, &vd->reserved, sizeof(vd->reserved));
    gm_sha256_update(&ctx, &vd->layout_count, sizeof(vd->layout_count));
    for (uint32_t i = 0u; i < vd->layout_count; ++i) {
        const uint32_t lfields[4] = {
            vd->layouts[i].buffer_index,
            vd->layouts[i].stride,
            vd->layouts[i].step_function,
            vd->layouts[i].step_rate,
        };
        gm_sha256_update(&ctx, lfields, sizeof(lfields));
    }
    gm_sha256_update(&ctx, &vd->attribute_count, sizeof(vd->attribute_count));
    for (uint32_t i = 0u; i < vd->attribute_count; ++i) {
        const uint32_t afields[4] = {
            vd->attributes[i].attribute_index,
            vd->attributes[i].format,
            vd->attributes[i].offset,
            vd->attributes[i].buffer_index,
        };
        gm_sha256_update(&ctx, afields, sizeof(afields));
    }
    uint8_t digest[32];
    gm_sha256_final(&ctx, digest);
    gm_hex_encode(digest, 32u, out);
    return 0;
}

static inline int rdna4x_v4_meta_needs_json_dict(const char *meta, size_t len) {
    return gm_xlate_meta_needs_full_json(meta, len) ? 1 : 0;
}

static inline int rdna4x_v4_write_atomic(const char *path, const void *data, size_t len) {
    return gm_xlate_write_atomic(path, data, len);
}

static inline int rdna4x_v4_select_disk_cache(const char *user_dir, const char *tmp_dir,
                                              const char *key, char *out_dir, size_t cap) {
    return gm_xlate_select_disk_cache(user_dir, tmp_dir, RDNA4X_V4_CACHE_SUB, key, out_dir, cap);
}

static inline int rdna4x_v4_store_cache_entry(const char *dir, gm_xlate_memcache_t *mc,
                                              const char *sha,
                                              const uint8_t *spv, size_t spv_len,
                                              const uint8_t *meta, size_t meta_len,
                                              const char *tag, char *err, size_t err_cap) {
    (void)tag;
    int rc = gm_xlate_store_cache_entry(dir, mc, sha, spv, spv_len, meta, meta_len,
                                        NULL, NULL, NULL);
    if (rc != 0 && err && err_cap) snprintf(err, err_cap, "cache store failed");
    return rc == 0 ? 0 : -1;
}

static inline int rdna4x_v4_copy_translated_output(const uint8_t *spv, size_t spv_len,
                                                   const uint8_t *meta, size_t meta_len,
                                                   uint8_t **out_spv, size_t *out_spv_len,
                                                   uint8_t **out_meta, size_t *out_meta_len,
                                                   char *err, size_t err_cap) {
    if (out_spv) *out_spv = NULL;
    if (out_spv_len) *out_spv_len = 0u;
    if (out_meta) *out_meta = NULL;
    if (out_meta_len) *out_meta_len = 0u;
    if (!spv || spv_len < 20u || (spv_len & 3u) != 0u || spv_len > GM_XLATE_MAX_SPV) {
        if (err && err_cap) snprintf(err, err_cap, "translator returned invalid SPIR-V size");
        return -1;
    }
    uint32_t magic = 0u;
    memcpy(&magic, spv, sizeof(magic));
    if (magic != GM_SPV_MAGIC) {
        if (err && err_cap) snprintf(err, err_cap, "translator returned invalid SPIR-V magic");
        return -1;
    }
    if (meta_len > GM_XLATE_MAX_META) {
        if (err && err_cap) snprintf(err, err_cap, "translator returned oversized metadata");
        return -1;
    }
    if (out_spv) {
        uint8_t *sc = (uint8_t *)malloc(spv_len);
        if (!sc) {
            if (err && err_cap) snprintf(err, err_cap, "out of memory copying translated SPIR-V");
            return -1;
        }
        memcpy(sc, spv, spv_len);
        uint8_t *mc_b = NULL;
        if (out_meta && meta && meta_len > 0u) {
            mc_b = (uint8_t *)malloc(meta_len);
            if (!mc_b) {
                free(sc);
                if (err && err_cap) snprintf(err, err_cap, "out of memory copying translated metadata");
                return -1;
            }
            memcpy(mc_b, meta, meta_len);
        }
        *out_spv = sc;
        if (out_spv_len) *out_spv_len = spv_len;
        if (out_meta) *out_meta = mc_b;
        if (out_meta_len) *out_meta_len = mc_b ? meta_len : 0u;
    }
    return 0;
}

static inline int rdna4x_v4_translate_stage_to_cache_out(
    const rdna4x_v4_xlib *xl, const char *dir, gm_xlate_memcache_t *mc,
    const char *sha, const uint8_t *air, size_t air_len, const char *entry,
    const rdna4x_v4_linked_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *prof, const rdna4x_v4_compile_options_t *opts,
    uint8_t **out_spv, size_t *out_spv_len,
    uint8_t **out_meta, size_t *out_meta_len,
    char *err, size_t err_cap) {
    if (out_spv) *out_spv = NULL;
    if (out_spv_len) *out_spv_len = 0u;
    if (out_meta) *out_meta = NULL;
    if (out_meta_len) *out_meta_len = 0u;
    if (!xl || !xl->translate_stage || !xl->freep || !air || !air_len || !prof) return -1;
    uint8_t *spv = NULL, *meta = NULL;
    size_t spv_len = 0u, meta_len = 0u;
    int rc = xl->translate_stage(air, air_len, (const uint8_t *)entry, entry ? strlen(entry) : 0u,
                                 linked, nlinked, prof, opts,
                                 &spv, &spv_len, &meta, &meta_len, err, err_cap);
    if (rc != 0) return rc;
    int cr = rdna4x_v4_copy_translated_output(spv, spv_len, meta, meta_len,
                                              out_spv, out_spv_len, out_meta, out_meta_len,
                                              err, err_cap);
    int sr = 0;
    if (cr == 0) {
        sr = rdna4x_v4_store_cache_entry(dir, mc, sha, spv, spv_len, meta, meta_len, "v4",
                                         out_spv ? NULL : err, out_spv ? 0u : err_cap);
    }
    if (spv) xl->freep(spv, spv_len);
    if (meta) xl->freep(meta, meta_len);
    if (cr != 0) return cr;
    /* Direct-output callers already own valid translated bytes even if disk/memcache store failed. */
    return out_spv ? 0 : sr;
}

static inline int rdna4x_v4_translate_stage_to_cache(
    const rdna4x_v4_xlib *xl, const char *dir, gm_xlate_memcache_t *mc,
    const char *sha, const uint8_t *air, size_t air_len, const char *entry,
    const rdna4x_v4_linked_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *prof, const rdna4x_v4_compile_options_t *opts,
    char *err, size_t err_cap) {
    return rdna4x_v4_translate_stage_to_cache_out(
        xl, dir, mc, sha, air, air_len, entry, linked, nlinked, prof, opts,
        NULL, NULL, NULL, NULL, err, err_cap);
}

static inline int rdna4x_v4_translate_matmul2d_to_cache_out(
    const rdna4x_v4_xlib *xl, const char *dir, gm_xlate_memcache_t *mc,
    const char *sha, const uint8_t *air, size_t air_len, const char *entry,
    const rdna4x_v4_device_profile_t *prof,
    uint8_t **out_spv, size_t *out_spv_len,
    uint8_t **out_meta, size_t *out_meta_len,
    char *err, size_t err_cap) {
    if (out_spv) *out_spv = NULL;
    if (out_spv_len) *out_spv_len = 0u;
    if (out_meta) *out_meta = NULL;
    if (out_meta_len) *out_meta_len = 0u;
    if (!xl || !xl->translate_matmul2d || !xl->freep || !air || !air_len || !prof) return -1;
    if ((prof->feature_flags & RDNA4X_V4_FEAT_COOPERATIVE_MATRIX) == 0ull) return -1;
    uint8_t *spv = NULL, *meta = NULL;
    size_t spv_len = 0u, meta_len = 0u;
    int rc = xl->translate_matmul2d(air, air_len, (const uint8_t *)entry, entry ? strlen(entry) : 0u,
                                    prof, &spv, &spv_len, &meta, &meta_len, err, err_cap);
    if (rc != 0) return rc;
    int cr = rdna4x_v4_copy_translated_output(spv, spv_len, meta, meta_len,
                                              out_spv, out_spv_len, out_meta, out_meta_len,
                                              err, err_cap);
    int sr = 0;
    if (cr == 0) {
        sr = rdna4x_v4_store_cache_entry(dir, mc, sha, spv, spv_len, meta, meta_len, "mm2d",
                                         out_spv ? NULL : err, out_spv ? 0u : err_cap);
    }
    if (spv) xl->freep(spv, spv_len);
    if (meta) xl->freep(meta, meta_len);
    if (cr != 0) return cr;
    return out_spv ? 0 : sr;
}

static inline int rdna4x_v4_translate_matmul2d_to_cache(
    const rdna4x_v4_xlib *xl, const char *dir, gm_xlate_memcache_t *mc,
    const char *sha, const uint8_t *air, size_t air_len, const char *entry,
    const rdna4x_v4_device_profile_t *prof, char *err, size_t err_cap) {
    return rdna4x_v4_translate_matmul2d_to_cache_out(
        xl, dir, mc, sha, air, air_len, entry, prof,
        NULL, NULL, NULL, NULL, err, err_cap);
}

#endif /* GARNET_XLATE_V4_H */
