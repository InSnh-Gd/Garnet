// garnet_xlate_v4.h - ABI v4 (metal2vulkan v0.2.0 pure-Rust AIR) C contract and helpers.
// Pure C11 with zero macOS-only headers so Linux and macOS host tests compile and exercise this
// exact header directly (including dlopen against libgarnetxlate). ABI v4 is the sole Metal
// shader translator across Garnet, including WindowServer.
#ifndef GARNET_XLATE_V4_H
#define GARNET_XLATE_V4_H

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "garnet_dynlib_vft.h"
#include "garnet_xlate_fallback.h"

#define RDNA4X_V4_ABI_VERSION          4u
#define RDNA4X_V4_KEY_TAG              "rdna4x-v4-m2v02-bindless"
#define RDNA4X_V4_CACHE_SUB            "org.garnet.xlate-v4"
#define RDNA4X_V4_LIB_NAME             "libgarnetxlate.dylib"
#define RDNA4X_V4_DEEP_TG_THRESHOLD    64u
#define RDNA4X_V4_SLOT_GUEST_BIAS      (UINT64_C(1) << 31)
#define RDNA4X_V4_BICUBIC_TEXELS_UNBOUND 0x00D240F0u
#define RDNA4X_V4_MAX_AIR              (16u * 1024u * 1024u)
#define RDNA4X_V4_MAX_SPV              (64u * 1024u * 1024u)
#define RDNA4X_V4_MAX_META             (8u * 1024u * 1024u)

/* Set-1 global bindless descriptor heap layout (matches metal2vulkan v0.2.0 docs/RESOURCE-ID.md). */
#define RDNA4X_V4_HEAP_SET                         1u
#define RDNA4X_V4_HEAP_BINDING_SAMPLED_IMAGES      0u
#define RDNA4X_V4_HEAP_BINDING_STORAGE_IMAGES      1u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN      2u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_COMPARE    3u
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_INTEGER    4u
#define RDNA4X_V4_HEAP_BINDING_UNIFORM_TEXEL_BUFS  5u
#define RDNA4X_V4_HEAP_BINDING_STORAGE_TEXEL_BUFS  6u
#define RDNA4X_V4_HEAP_BINDING_COUNT               7u
/* Legacy aliases */
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_NORM       RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN
#define RDNA4X_V4_HEAP_BINDING_SAMPLERS_CMP        RDNA4X_V4_HEAP_BINDING_SAMPLERS_COMPARE

/* Stage constants matching crates/garnetxlate/garnetxlate.h. */
#define RDNA4X_V4_STAGE_VERTEX   0u
#define RDNA4X_V4_STAGE_FRAGMENT 1u
#define RDNA4X_V4_STAGE_KERNEL   2u
#define RDNA4X_V4_STAGE_OBJECT   3u
#define RDNA4X_V4_STAGE_MESH     4u

/* Feature flags matching GARNETX_V4_FEAT_* in crates/garnetxlate/garnetxlate.h. */
#define RDNA4X_V4_FEAT_BUFFER_DEVICE_ADDRESS    (UINT64_C(1) << 0)
#define RDNA4X_V4_FEAT_SHADER_INT64             (UINT64_C(1) << 1)
#define RDNA4X_V4_FEAT_SHADER_FLOAT16           (UINT64_C(1) << 2)
#define RDNA4X_V4_FEAT_SHADER_INT16             (UINT64_C(1) << 3)
#define RDNA4X_V4_FEAT_SHADER_INT8              (UINT64_C(1) << 4)
#define RDNA4X_V4_FEAT_NULL_DESCRIPTOR          (UINT64_C(1) << 5)
#define RDNA4X_V4_FEAT_SCALAR_BLOCK_LAYOUT      (UINT64_C(1) << 6)
#define RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL    (UINT64_C(1) << 7)
#define RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS   (UINT64_C(1) << 8)
#define RDNA4X_V4_FEAT_ZERO_INIT_WORKGROUP_MEM  (UINT64_C(1) << 9)
#define RDNA4X_V4_FEAT_PIPELINE_ROBUSTNESS      (UINT64_C(1) << 10)
#define RDNA4X_V4_FEAT_ROBUST_BUFFER_ACCESS2    (UINT64_C(1) << 11)
#define RDNA4X_V4_FEAT_ROBUST_BUFFER_UAB        (UINT64_C(1) << 12)
#define RDNA4X_V4_FEAT_ROBUST_IMAGE_ACCESS2     (UINT64_C(1) << 13)
#define RDNA4X_V4_FEAT_RAY_QUERY                (UINT64_C(1) << 14)
#define RDNA4X_V4_FEAT_ACCEL_STRUCT             (UINT64_C(1) << 15)
#define RDNA4X_V4_FEAT_MULTI_LEVEL_RT           (UINT64_C(1) << 16)
#define RDNA4X_V4_FEAT_MESH_SHADER              (UINT64_C(1) << 17)
#define RDNA4X_V4_FEAT_TESSELLATION             (UINT64_C(1) << 18)
#define RDNA4X_V4_FEAT_STORAGE_IMAGE_READ_WO    (UINT64_C(1) << 19)
#define RDNA4X_V4_FEAT_STORAGE_IMAGE_WRITE_WO   (UINT64_C(1) << 20)
#define RDNA4X_V4_FEAT_SHADER_RESOURCE_MIN_LOD  (UINT64_C(1) << 21)
#define RDNA4X_V4_FEAT_FRAGMENT_STORES_ATOMICS  (UINT64_C(1) << 22)
#define RDNA4X_V4_FEAT_VERTEX_STORES_ATOMICS    (UINT64_C(1) << 23)
#define RDNA4X_V4_FEAT_DESCRIPTOR_INDEXING      (UINT64_C(1) << 24)
#define RDNA4X_V4_FEAT_MAINTENANCE4             (UINT64_C(1) << 25)
#define RDNA4X_V4_FEAT_SYNCHRONIZATION2         (UINT64_C(1) << 26)
#define RDNA4X_V4_FEAT_VULKAN_MEMORY_MODEL      (UINT64_C(1) << 27)
#define RDNA4X_V4_FEAT_STORAGE_16BIT            (UINT64_C(1) << 28)
#define RDNA4X_V4_FEAT_STORAGE_8BIT             (UINT64_C(1) << 29)
#define RDNA4X_V4_FEAT_INT64_ATOMICS            (UINT64_C(1) << 30)
#define RDNA4X_V4_FEAT_COOPERATIVE_MATRIX           (UINT64_C(1) << 31)
#define RDNA4X_V4_FEAT_SHADER_BFLOAT16              (UINT64_C(1) << 32)
#define RDNA4X_V4_FEAT_SHADER_FLOAT8                (UINT64_C(1) << 33)
#define RDNA4X_V4_FEAT_FRAGMENT_SHADER_BARYCENTRIC  (UINT64_C(1) << 34)
#define RDNA4X_V4_FEAT_SHADER_RESOURCE_RESIDENCY    (UINT64_C(1) << 35)
#define RDNA4X_V4_FEAT_FRAGMENT_SHADER_PIXEL_INTERLOCK (UINT64_C(1) << 36)
#define RDNA4X_V4_FEAT_SHADER_SPLIT_BARRIER            (UINT64_C(1) << 37)

#define RDNA4X_V4_OPT_OPENCL_MODE       (1u << 0)
#define RDNA4X_V4_OPT_STANDALONE_STAGE  (1u << 1)
#define RDNA4X_V4_OPT_WIDE_BUFFERS      (1u << 2)
#define RDNA4X_V4_OPT_RT_CURVES         (1u << 3)
#define RDNA4X_V4_OPT_RT_MOTION         (1u << 4)
#define RDNA4X_V4_OPT_RT_IFT            (1u << 5)
#define RDNA4X_V4_OPT_NO_FOLD_MATMUL2D  (1u << 6)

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

/* Exact C ABI mirror of crates/garnetxlate/garnetxlate.h (verified by check-dep-abi.py). */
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

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(rdna4x_v4_device_profile_t) == 72, "rdna4x_v4_device_profile_t ABI size");
_Static_assert(sizeof(rdna4x_v4_compile_options_t) == 72, "rdna4x_v4_compile_options_t ABI size");
_Static_assert(sizeof(rdna4x_v4_vertex_buffer_layout_t) == 16, "rdna4x_v4_vertex_buffer_layout_t ABI size");
_Static_assert(sizeof(rdna4x_v4_vertex_attribute_t) == 16, "rdna4x_v4_vertex_attribute_t ABI size");
_Static_assert(sizeof(rdna4x_v4_vertex_descriptor_t) == 32, "rdna4x_v4_vertex_descriptor_t ABI size");
#endif

typedef struct {
    void *h;
    uint32_t (*abi_version)(void);
    void (*freep)(uint8_t *, size_t);
    int (*profile_fingerprint)(const rdna4x_v4_device_profile_t *, uint8_t *, char *, size_t);
    int (*inspect_air)(const uint8_t *, size_t, uint8_t **, size_t *, char *, size_t);
    int (*translate_stage)(const uint8_t *, size_t, const uint8_t *, size_t, const rdna4x_v4_linked_t *, size_t, const rdna4x_v4_device_profile_t *, const rdna4x_v4_compile_options_t *, uint8_t **, size_t *, uint8_t **, size_t *, char *, size_t);
    int (*translate_render)(const uint8_t *, size_t, const uint8_t *, size_t, const uint8_t *, size_t, const uint8_t *, size_t, const rdna4x_v4_device_profile_t *, const rdna4x_v4_compile_options_t *, uint8_t **, size_t *, uint8_t **, size_t *, uint8_t **, size_t *, char *, size_t);
    int (*translate_render_linked)(const uint8_t *, size_t, const uint8_t *, size_t, const rdna4x_v4_linked_t *, size_t, const uint8_t *, size_t, const uint8_t *, size_t, const rdna4x_v4_linked_t *, size_t, const rdna4x_v4_device_profile_t *, const rdna4x_v4_compile_options_t *, uint8_t **, size_t *, uint8_t **, size_t *, uint8_t **, size_t *, char *, size_t);
    int (*specialize_spirv)(const uint8_t *, size_t, const uint32_t *, const uint32_t *, size_t, uint8_t **, size_t *, char *, size_t);
    int (*texture_word)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *);
    int (*sampler_word)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, float, float, uint32_t, uint32_t, uint32_t, uint32_t *);
    uint32_t (*bicubic_texels)(uint32_t, uint32_t);
    uint32_t (*int_channels)(uint32_t);
    int (*translate_matmul2d)(const uint8_t *, size_t, const uint8_t *, size_t, const rdna4x_v4_device_profile_t *, uint8_t **, size_t *, uint8_t **, size_t *, char *, size_t);
    uint32_t (*rt_pipeline_profile)(const uint8_t *, size_t);
    int (*lower_rt_raygen)(const uint8_t *, size_t, uint32_t, uint8_t **, size_t *, char *, size_t);
    int (*lower_rt_stage)(const uint8_t *, size_t, const uint8_t *, size_t, uint32_t, const rdna4x_v4_device_profile_t *, uint8_t **, size_t *, char *, size_t);
    /* Optional additive cached-module handle entry points (NULL on older ABI v4 libraries). */
    int (*module_create)(const uint8_t *, size_t, rdna4x_v4_module_t **, char *, size_t);
    void (*module_destroy)(rdna4x_v4_module_t *);
    int (*translate_stage_modules)(const rdna4x_v4_module_t *, const uint8_t *, size_t, const rdna4x_v4_linked_handle_t *, size_t, const rdna4x_v4_device_profile_t *, const rdna4x_v4_compile_options_t *, uint8_t **, size_t *, uint8_t **, size_t *, char *, size_t);
    int (*translate_render_modules)(const rdna4x_v4_module_t *, const uint8_t *, size_t, const rdna4x_v4_linked_handle_t *, size_t, const rdna4x_v4_module_t *, const uint8_t *, size_t, const rdna4x_v4_linked_handle_t *, size_t, const rdna4x_v4_device_profile_t *, const rdna4x_v4_compile_options_t *, uint8_t **, size_t *, uint8_t **, size_t *, uint8_t **, size_t *, char *, size_t);
} rdna4x_v4_xlib;

static inline void rdna4x_v4_xlib_close(rdna4x_v4_xlib *x) {
    if (!x) return;
    if (x->h) dlclose(x->h);
    memset(x, 0, sizeof *x);
}

static inline int rdna4x_v4_xlib_load(rdna4x_v4_xlib *x, const char *path, char *err, size_t errn) {
    if (err && errn) err[0] = 0;
    if (!x || !path || !path[0]) {
        if (err && errn) snprintf(err, errn, "missing ABI v4 translator path");
        return -1;
    }
    memset(x, 0, sizeof *x);
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        if (err && errn) snprintf(err, errn, "cannot load ABI v4 translator %s: %s", path, dlerror() ? dlerror() : "dlopen failed");
        return -1;
    }
    *(void **)&x->abi_version = dlsym(h, "garnetx_abi_version");
    *(void **)&x->freep = dlsym(h, "garnetx_free");
    *(void **)&x->profile_fingerprint = dlsym(h, "garnetx_v4_profile_fingerprint");
    *(void **)&x->inspect_air = dlsym(h, "garnetx_v4_inspect_air");
    *(void **)&x->translate_stage = dlsym(h, "garnetx_v4_translate_stage");
    *(void **)&x->translate_render = dlsym(h, "garnetx_v4_translate_render");
    *(void **)&x->translate_render_linked = dlsym(h, "garnetx_v4_translate_render_linked");
    *(void **)&x->specialize_spirv = dlsym(h, "garnetx_v4_specialize_spirv");
    *(void **)&x->texture_word = dlsym(h, "garnetx_v4_texture_word");
    *(void **)&x->sampler_word = dlsym(h, "garnetx_v4_sampler_word");
    *(void **)&x->bicubic_texels = dlsym(h, "garnetx_v4_bicubic_texels");
    *(void **)&x->int_channels = dlsym(h, "garnetx_v4_int_channels");
    *(void **)&x->translate_matmul2d = dlsym(h, "garnetx_v4_translate_matmul2d");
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
        dlclose(h);
        memset(x, 0, sizeof *x);
        if (err && errn) snprintf(err, errn, "translator library lacks ABI v4 garnetx_v4_* entry points: %s", path);
        return -1;
    }
    const uint32_t ver = x->abi_version();
    if (ver != RDNA4X_V4_ABI_VERSION) {
        dlclose(h);
        memset(x, 0, sizeof *x);
        if (err && errn) snprintf(err, errn, "translator library ABI mismatch (got %u, expected %u): %s", ver, RDNA4X_V4_ABI_VERSION, path);
        return -1;
    }
    x->h = h;
    return 0;
}

/* Isolated 16-hex-char cache key for ABI v4 (distinct domain tag + RADV DeviceDescription fingerprint). */
static inline void rdna4x_v4_cache_key(char out[17], const uint8_t xlUuid[16], const uint8_t profileFp[32], const char *osversion) {
    static const uint8_t zero16[16] = { 0 };
    static const uint8_t zero32[32] = { 0 };
    static const char hex[] = "0123456789abcdef";
    rdna4dl_sha256_ctx ctx;
    rdna4dl_sha256_init(&ctx);
    rdna4dl_sha256_update(&ctx, RDNA4X_V4_KEY_TAG, sizeof RDNA4X_V4_KEY_TAG);
    rdna4dl_sha256_update(&ctx, xlUuid ? xlUuid : zero16, 16u);
    rdna4dl_sha256_update(&ctx, profileFp ? profileFp : zero32, 32u);
    const char *os = osversion ? osversion : "";
    rdna4dl_sha256_update(&ctx, os, strlen(os));
    uint8_t digest[32];
    rdna4dl_sha256_final(&ctx, digest);
    for (size_t i = 0; i < 8u; i++) {
        out[2u * i] = hex[digest[i] >> 4];
        out[2u * i + 1u] = hex[digest[i] & 0x0Fu];
    }
    out[16] = 0;
}

/* Isolated disk cache directory selection under org.garnet.xlate-v4/<K> so v4 pruning never touches v3 keys. */
static inline int rdna4x_v4_select_disk_cache(const char *userCacheDir, const char *userTempDir, const char *key,
                                              char *outDir, size_t outDirCap) {
    if (!outDir || outDirCap == 0) return 0;
    outDir[0] = 0;
    if (!rdna4x_key_ok(key)) return 0;
    char parent[RDNA4X_PATH_MAX], dir[RDNA4X_PATH_MAX];
    if (userCacheDir && userCacheDir[0]) {
        const size_t dl = strlen(userCacheDir);
        const int pw = snprintf(parent, sizeof parent, "%s%s" RDNA4X_V4_CACHE_SUB,
                                userCacheDir, userCacheDir[dl - 1] == '/' ? "" : "/");
        const int dw = (pw > 0 && (size_t)pw < sizeof parent)
            ? snprintf(dir, sizeof dir, "%s/%s", parent, key) : -1;
        if (dw > 0 && (size_t)dw < sizeof dir && (size_t)dw < outDirCap &&
            rdna4x_prepare_dirs(parent, dir, key) == 0) {
            memcpy(outDir, dir, (size_t)dw + 1u);
            return 1;
        }
    }
    if (userTempDir && userTempDir[0]) {
        const size_t dl = strlen(userTempDir);
        char tmpItems[RDNA4X_PATH_MAX];
        const int tw = snprintf(tmpItems, sizeof tmpItems, "%s%sTemporaryItems",
                                userTempDir, userTempDir[dl - 1] == '/' ? "" : "/");
        const int pw = snprintf(parent, sizeof parent, "%s%sTemporaryItems/" RDNA4X_V4_CACHE_SUB,
                                userTempDir, userTempDir[dl - 1] == '/' ? "" : "/");
        const int dw = (pw > 0 && (size_t)pw < sizeof parent)
            ? snprintf(dir, sizeof dir, "%s/%s", parent, key) : -1;
        if (tw > 0 && (size_t)tw < sizeof tmpItems && dw > 0 && (size_t)dw < sizeof dir &&
            (size_t)dw < outDirCap) {
            struct stat tst;
            const int lrc = lstat(tmpItems, &tst);
            const int symlinkBad = (lrc == 0 && S_ISLNK(tst.st_mode));
            if (!symlinkBad && rdna4x_prepare_dirs(parent, dir, key) == 0) {
                memcpy(outDir, dir, (size_t)dw + 1u);
                return 2;
            }
        }
    }
    return 0;
}

/* Bindless MTLResourceID encoding: low 32 bits = heap slot index, high 32 bits = descriptor word. */
static inline uint64_t rdna4x_v4_encode_resource_id(uint32_t heapIndex, uint32_t descriptorWord) {
    if (heapIndex == 0u) return 0ull;
    return (((uint64_t)descriptorWord) << 32) | (uint64_t)heapIndex;
}

/* SlotGuestBase = (gpuAddress - 2^31) mod 2^64 (matches docs/API.md IdentityDomains SLOT_ADDRESS_BIAS). */
static inline int rdna4x_v4_slot_guest_base(uint64_t gpuAddress, uint64_t *outBase) {
    if (!outBase || gpuAddress == 0ull) return 0;
    *outBase = gpuAddress - RDNA4X_V4_SLOT_GUEST_BIAS;
    return 1;
}

/* Overflow-safe PrivateArena backing size (16-byte aligned) for private_arena_slot_bytes > 0. */
static inline int rdna4x_v4_private_arena_bytes(uint32_t slotBytes, uint64_t totalInvocations, uint64_t *outBytes) {
    if (!outBytes) return 0;
    if (slotBytes == 0u || totalInvocations == 0ull) {
        *outBytes = 0ull;
        return 1;
    }
    if ((uint64_t)slotBytes > (UINT64_MAX - 15ull) / totalInvocations) return 0;
    const uint64_t raw = (uint64_t)slotBytes * totalInvocations;
    *outBytes = (raw + 15ull) & ~UINT64_C(15);
    return 1;
}

/* Dynamic specialization-constant mapping matching upstream SpecKey (no hardcoded ids 0..2). */
typedef enum {
    RDNA4X_V4_SPEC_LOCAL_SIZE_X = 0,
    RDNA4X_V4_SPEC_LOCAL_SIZE_Y = 1,
    RDNA4X_V4_SPEC_LOCAL_SIZE_Z = 2,
    RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE = 3,
    RDNA4X_V4_SPEC_DEEP_THREADGROUP = 4,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_X = 5,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y = 6,
    RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z = 7,
    RDNA4X_V4_SPEC_MULTI_REGION = 8,
    RDNA4X_V4_SPEC_TG_LENGTH = 9,
} rdna4x_v4_spec_key_kind_t;

typedef struct {
    uint32_t id;
    rdna4x_v4_spec_key_kind_t kind;
    uint32_t index; /* Used for RDNA4X_V4_SPEC_TG_LENGTH */
} rdna4x_v4_spec_entry_t;

typedef struct {
    uint32_t local_xyz[3];
    uint32_t deep_threshold; /* 0 -> default RDNA4X_V4_DEEP_TG_THRESHOLD (64) */
    int multi_region;
    const uint32_t *tg_lengths;
    size_t tg_length_count;
} rdna4x_v4_dispatch_spec_t;

static inline int rdna4x_v4_build_spec_values(const rdna4x_v4_spec_entry_t *entries, size_t nentries,
                                              const rdna4x_v4_dispatch_spec_t *disp,
                                              uint32_t *outIds, uint32_t *outVals, size_t cap,
                                              size_t *outCount) {
    if (!disp || !outIds || !outVals || !outCount) return -1;
    if (nentries > cap || (nentries > 0 && !entries)) return -1;
    const uint32_t lx = disp->local_xyz[0] ? disp->local_xyz[0] : 1u;
    const uint32_t ly = disp->local_xyz[1] ? disp->local_xyz[1] : 1u;
    const uint32_t lz = disp->local_xyz[2] ? disp->local_xyz[2] : 1u;
    const uint64_t flat64 = (uint64_t)lx * (uint64_t)ly * (uint64_t)lz;
    if (flat64 == 0ull || flat64 > UINT32_MAX) return -1;
    const uint32_t flat = (uint32_t)flat64;
    const uint32_t threshold = disp->deep_threshold ? disp->deep_threshold : RDNA4X_V4_DEEP_TG_THRESHOLD;
    /* DeepThreadgroup tracks Z depth > threshold (matches metal2vulkan lower::dispatch::threadgroup_constants). */
    const int deep = lz > threshold ? 1 : 0;

    size_t n = 0;
    for (size_t i = 0; i < nentries; i++) {
        uint32_t val = 0u;
        switch (entries[i].kind) {
        case RDNA4X_V4_SPEC_LOCAL_SIZE_X:      val = lx; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Y:      val = ly; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Z:      val = lz; break;
        case RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE:   val = flat; break;
        case RDNA4X_V4_SPEC_DEEP_THREADGROUP:  val = (uint32_t)deep; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_X:  val = deep ? flat : lx; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y:  val = deep ? 1u : ly; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z:  val = deep ? 1u : lz; break;
        case RDNA4X_V4_SPEC_MULTI_REGION:      val = disp->multi_region ? 1u : 0u; break;
        case RDNA4X_V4_SPEC_TG_LENGTH:
            if (!disp->tg_lengths || (size_t)entries[i].index >= disp->tg_length_count) return -1;
            val = disp->tg_lengths[entries[i].index];
            break;
        default:
            return -1;
        }
        outIds[n] = entries[i].id;
        outVals[n] = val;
        n++;
    }
    *outCount = n;
    return 0;
}

static inline int rdna4x_v4_write_atomic(const char *path, const void *data, size_t n) {
    static _Atomic uint64_t seq;
    const uint64_t id = atomic_fetch_add_explicit(&seq, 1u, memory_order_relaxed);
    char tmp[RDNA4X_PATH_MAX + 64];
    if (snprintf(tmp, sizeof tmp, "%s.tmp%d.%llu", path, (int)getpid(), (unsigned long long)id) >= (int)sizeof tmp) return -1;
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t *)data;
    size_t left = n;
    int ok = 1;
    while (left) {
        const ssize_t w = write(fd, p, left);
        if (w <= 0) { ok = 0; break; }
        p += (size_t)w;
        left -= (size_t)w;
    }
    if (ok && fchmod(fd, 0644) != 0 && errno != EPERM && errno != EACCES) ok = 0;
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) { (void)unlink(tmp); return -1; }
    return 0;
}

static inline int rdna4x_v4_store_cache_entry(
    const char *dir,
    rdna4x_memcache_t *mc,
    const char *sha,
    const uint8_t *spv, size_t spvLen,
    const uint8_t *meta, size_t metaLen,
    const char *label,
    char *err, size_t errn)
{
    if (rdna4x_is_mem_dir(dir)) {
        if (!mc || rdna4x_memcache_put(mc, sha, spv, spvLen, meta, metaLen) != 0) {
            if (err && errn) snprintf(err, errn, "%s output exceeds memory cache cap", label);
            return -1;
        }
        return 0;
    }
    char metaPath[RDNA4X_PATH_MAX], spvPath[RDNA4X_PATH_MAX];
    const int pathOk =
        snprintf(metaPath, sizeof metaPath, "%s/%s.meta.json", dir, sha) < (int)sizeof metaPath &&
        snprintf(spvPath, sizeof spvPath, "%s/%s.spv", dir, sha) < (int)sizeof spvPath;
    if (pathOk) {
        if (rdna4x_v4_write_atomic(metaPath, meta, metaLen) == 0 &&
            rdna4x_v4_write_atomic(spvPath, spv, spvLen) == 0)
            return 0;
        // Self-heal if the cache directory was externally removed mid-run.
        if (rdna4x_mkdir_p(dir) == 0 &&
            rdna4x_v4_write_atomic(metaPath, meta, metaLen) == 0 &&
            rdna4x_v4_write_atomic(spvPath, spv, spvLen) == 0)
            return 0;
    }
    // Never discard valid translated SPIR-V when disk caching fails if a memory cache is available.
    if (mc && rdna4x_memcache_put(mc, sha, spv, spvLen, meta, metaLen) == 0)
        return 0;
    if (err && errn) snprintf(err, errn, "failed to write %s cache files into %s", label, dir);
    return -1;
}

/* Fast byte check deciding whether ABI v4 metadata needs NSJSONSerialization into an NSDictionary
 * for optional VFT, ray-tracing, or WMMA tensor-matrix fields; ordinary shaders bypass JSON DOM build. */
static inline int rdna4x_v4_meta_needs_json_dict(const char *meta, size_t metaLen) {
    if (!meta || metaLen < 6u) return 0;
    static const char *const keys[] = {
        "\"visible_function_tables\"",
        "\"intersection_function_tables\"",
        "\"acceleration_structures\"",
        "\"wmma\"",
        "\"tensor_matrix\"",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const size_t klen = strlen(keys[i]);
        if (metaLen >= klen && memmem(meta, metaLen, keys[i], klen) != NULL)
            return 1;
    }
    return 0;
}

/* Pure-Rust ABI v4 stage translation directly from raw AIR/metallib bytes (zero libLLVM).
 * Optionally returns malloc'd copies of (spv, meta) directly to the caller to avoid disk re-reads. */
static inline int rdna4x_v4_translate_stage_to_cache_out(
    const rdna4x_v4_xlib *xlib,
    const char *dir,
    rdna4x_memcache_t *mc,
    const char *sha,
    const uint8_t *air, size_t airLen,
    const char *entryName,
    const rdna4x_v4_linked_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *profile,
    const rdna4x_v4_compile_options_t *opts,
    uint8_t **outSpv, size_t *outSpvLen,
    uint8_t **outMeta, size_t *outMetaLen,
    char *err, size_t errn)
{
    if (outSpv) *outSpv = NULL;
    if (outSpvLen) *outSpvLen = 0u;
    if (outMeta) *outMeta = NULL;
    if (outMetaLen) *outMetaLen = 0u;
    if (err && errn) err[0] = 0;
    if (!xlib || !xlib->translate_stage || !xlib->freep || !profile) {
        if (err && errn) snprintf(err, errn, "ABI v4 translator unavailable");
        return -1;
    }
    if (!air || airLen < 4u || airLen > RDNA4X_V4_MAX_AIR || !rdna4x_sha_ok(sha) || !dir || !dir[0]) {
        if (err && errn) snprintf(err, errn, "ABI v4 translation input outside caps or bad sha/dir");
        return -1;
    }
    const int memOnly = rdna4x_is_mem_dir(dir);
    if (memOnly && !mc) {
        if (err && errn) snprintf(err, errn, "ABI v4 memory cache unavailable");
        return -1;
    }

    uint8_t *spv = NULL, *meta = NULL;
    size_t spvLen = 0, metaLen = 0;
    char why[512]; why[0] = 0;
    const size_t nameLen = (entryName && entryName[0]) ? strlen(entryName) : 0u;
    const int tr = xlib->translate_stage(
        air, airLen,
        nameLen ? (const uint8_t *)entryName : NULL, nameLen,
        linked, nlinked,
        profile, opts,
        &spv, &spvLen, &meta, &metaLen,
        why, sizeof why);
    if (tr != 0 || !spv || !meta || spvLen < 20u || (spvLen & 3u) != 0u ||
        spvLen > RDNA4X_V4_MAX_SPV || metaLen < 2u || metaLen > RDNA4X_V4_MAX_META) {
        if (spv) xlib->freep(spv, spvLen);
        if (meta) xlib->freep(meta, metaLen);
        if (!why[0]) snprintf(why, sizeof why, "garnetx_v4_translate_stage failed (rc=%d)", tr);
        if (memOnly) {
            (void)rdna4x_memcache_put_refusal(mc, sha, why);
        } else {
            char failPath[RDNA4X_PATH_MAX];
            if (snprintf(failPath, sizeof failPath, "%s/%s.fail", dir, sha) < (int)sizeof failPath)
                (void)rdna4x_v4_write_atomic(failPath, why, strlen(why));
        }
        if (err && errn) snprintf(err, errn, "%s", why);
        return tr ? tr : -1;
    }

    uint8_t *spvCopy = NULL, *metaCopy = NULL;
    if (outSpv && outSpvLen) {
        spvCopy = (uint8_t *)malloc(spvLen);
        if (spvCopy) memcpy(spvCopy, spv, spvLen);
    }
    if (outMeta && outMetaLen) {
        metaCopy = (uint8_t *)malloc(metaLen);
        if (metaCopy) memcpy(metaCopy, meta, metaLen);
    }
    const int rc = rdna4x_v4_store_cache_entry(dir, mc, sha, spv, spvLen, meta, metaLen, "ABI v4", err, errn);
    xlib->freep(spv, spvLen);
    xlib->freep(meta, metaLen);
    if (rc == 0) {
        if (outSpv && outSpvLen && spvCopy) { *outSpv = spvCopy; *outSpvLen = spvLen; }
        else free(spvCopy);
        if (outMeta && outMetaLen && metaCopy) { *outMeta = metaCopy; *outMetaLen = metaLen; }
        else free(metaCopy);
    } else {
        free(spvCopy);
        free(metaCopy);
    }
    return rc;
}

static inline int rdna4x_v4_has_module_handles(const rdna4x_v4_xlib *xlib) {
    return (xlib && xlib->module_create && xlib->module_destroy &&
            xlib->translate_stage_modules && xlib->translate_render_modules) ? 1 : 0;
}

static inline int rdna4x_v4_translate_stage_modules_to_cache_out(
    const rdna4x_v4_xlib *xlib,
    const char *dir,
    rdna4x_memcache_t *mc,
    const char *sha,
    const rdna4x_v4_module_t *mod,
    const char *entryName,
    const rdna4x_v4_linked_handle_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *profile,
    const rdna4x_v4_compile_options_t *opts,
    uint8_t **outSpv, size_t *outSpvLen,
    uint8_t **outMeta, size_t *outMetaLen,
    char *err, size_t errn)
{
    if (outSpv) *outSpv = NULL;
    if (outSpvLen) *outSpvLen = 0u;
    if (outMeta) *outMeta = NULL;
    if (outMetaLen) *outMetaLen = 0u;
    if (err && errn) err[0] = 0;
    if (!xlib || !xlib->translate_stage_modules || !xlib->freep || !profile || !mod) {
        if (err && errn) snprintf(err, errn, "ABI v4 cached-module translator unavailable");
        return -1;
    }
    if (!rdna4x_sha_ok(sha) || !dir || !dir[0]) {
        if (err && errn) snprintf(err, errn, "ABI v4 translation bad sha/dir");
        return -1;
    }
    const int memOnly = rdna4x_is_mem_dir(dir);
    if (memOnly && !mc) {
        if (err && errn) snprintf(err, errn, "ABI v4 memory cache unavailable");
        return -1;
    }

    uint8_t *spv = NULL, *meta = NULL;
    size_t spvLen = 0, metaLen = 0;
    char why[512]; why[0] = 0;
    const size_t nameLen = (entryName && entryName[0]) ? strlen(entryName) : 0u;
    const int tr = xlib->translate_stage_modules(
        mod,
        nameLen ? (const uint8_t *)entryName : NULL, nameLen,
        linked, nlinked,
        profile, opts,
        &spv, &spvLen, &meta, &metaLen,
        why, sizeof why);
    if (tr != 0 || !spv || !meta || spvLen < 20u || (spvLen & 3u) != 0u ||
        spvLen > RDNA4X_V4_MAX_SPV || metaLen < 2u || metaLen > RDNA4X_V4_MAX_META) {
        if (spv) xlib->freep(spv, spvLen);
        if (meta) xlib->freep(meta, metaLen);
        if (!why[0]) snprintf(why, sizeof why, "garnetx_v4_translate_stage_modules failed (rc=%d)", tr);
        if (memOnly) {
            (void)rdna4x_memcache_put_refusal(mc, sha, why);
        } else {
            char failPath[RDNA4X_PATH_MAX];
            if (snprintf(failPath, sizeof failPath, "%s/%s.fail", dir, sha) < (int)sizeof failPath)
                (void)rdna4x_v4_write_atomic(failPath, why, strlen(why));
        }
        if (err && errn) snprintf(err, errn, "%s", why);
        return tr ? tr : -1;
    }

    uint8_t *spvCopy = NULL, *metaCopy = NULL;
    if (outSpv && outSpvLen) {
        spvCopy = (uint8_t *)malloc(spvLen);
        if (spvCopy) memcpy(spvCopy, spv, spvLen);
    }
    if (outMeta && outMetaLen) {
        metaCopy = (uint8_t *)malloc(metaLen);
        if (metaCopy) memcpy(metaCopy, meta, metaLen);
    }
    const int rc = rdna4x_v4_store_cache_entry(dir, mc, sha, spv, spvLen, meta, metaLen, "ABI v4", err, errn);
    xlib->freep(spv, spvLen);
    xlib->freep(meta, metaLen);
    if (rc == 0) {
        if (outSpv && outSpvLen && spvCopy) { *outSpv = spvCopy; *outSpvLen = spvLen; }
        else free(spvCopy);
        if (outMeta && outMetaLen && metaCopy) { *outMeta = metaCopy; *outMetaLen = metaLen; }
        else free(metaCopy);
    } else {
        free(spvCopy);
        free(metaCopy);
    }
    return rc;
}

static inline int rdna4x_v4_translate_stage_to_cache(
    const rdna4x_v4_xlib *xlib,
    const char *dir,
    rdna4x_memcache_t *mc,
    const char *sha,
    const uint8_t *air, size_t airLen,
    const char *entryName,
    const rdna4x_v4_linked_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *profile,
    const rdna4x_v4_compile_options_t *opts,
    char *err, size_t errn)
{
    return rdna4x_v4_translate_stage_to_cache_out(
        xlib, dir, mc, sha, air, airLen, entryName, linked, nlinked, profile, opts,
        NULL, NULL, NULL, NULL, err, errn);
}

/* Optional pure-matmul2d WMMA pre-pass; refusal returns non-zero without poisoning cache with .fail. */
static inline int rdna4x_v4_translate_matmul2d_to_cache(
    const rdna4x_v4_xlib *xlib,
    const char *dir,
    rdna4x_memcache_t *mc,
    const char *sha,
    const uint8_t *air, size_t airLen,
    const char *entryName,
    const rdna4x_v4_device_profile_t *profile,
    char *err, size_t errn)
{
    if (err && errn) err[0] = 0;
    const uint64_t req = RDNA4X_V4_FEAT_COOPERATIVE_MATRIX |
                         RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL |
                         RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS;
    if (!xlib || !xlib->translate_matmul2d || !xlib->freep || !profile ||
        (profile->feature_flags & req) != req) {
        if (err && errn) snprintf(err, errn, "WMMA matmul2d fast path unavailable");
        return 1;
    }
    if (!air || airLen < 4u || airLen > RDNA4X_V4_MAX_AIR || !rdna4x_sha_ok(sha) || !dir || !dir[0]) {
        if (err && errn) snprintf(err, errn, "WMMA matmul2d input outside caps or bad sha/dir");
        return 1;
    }
    const int memOnly = rdna4x_is_mem_dir(dir);
    if (memOnly && !mc) {
        if (err && errn) snprintf(err, errn, "WMMA matmul2d memory cache unavailable");
        return 1;
    }

    uint8_t *spv = NULL, *meta = NULL;
    size_t spvLen = 0, metaLen = 0;
    char why[512]; why[0] = 0;
    const size_t nameLen = (entryName && entryName[0]) ? strlen(entryName) : 0u;
    const int tr = xlib->translate_matmul2d(
        air, airLen,
        nameLen ? (const uint8_t *)entryName : NULL, nameLen,
        profile,
        &spv, &spvLen, &meta, &metaLen,
        why, sizeof why);
    if (tr != 0 || !spv || !meta || spvLen < 20u || (spvLen & 3u) != 0u ||
        spvLen > RDNA4X_V4_MAX_SPV || metaLen < 2u || metaLen > RDNA4X_V4_MAX_META) {
        if (spv) xlib->freep(spv, spvLen);
        if (meta) xlib->freep(meta, metaLen);
        if (err && errn) snprintf(err, errn, "%s", why[0] ? why : "garnetx_v4_translate_matmul2d refused");
        return tr ? tr : 1;
    }

    const int rc = rdna4x_v4_store_cache_entry(dir, mc, sha, spv, spvLen, meta, metaLen, "WMMA matmul2d", err, errn);
    xlib->freep(spv, spvLen);
    xlib->freep(meta, metaLen);
    return rc;
}

/* Render-pair cache key: SHA-256 over domain + vertex/fragment SHAs + formats + samples + optional vertex descriptor. */
static inline int rdna4x_v4_render_cache_sha_v2(
    char outSha[65],
    const char *vsha, const char *fsha,
    const uint32_t colorFormats[8], uint32_t colorCount,
    uint32_t depthFormat, uint32_t stencilFormat, uint32_t rasterSamples,
    const rdna4x_v4_vertex_descriptor_t *vd)
{
    if (!outSha || !vsha || colorCount > 8u) return -1;
    static const char hex[] = "0123456789abcdef";
    rdna4dl_sha256_ctx ctx;
    rdna4dl_sha256_init(&ctx);
    const char tag[] = "rdna4x-v4-render-pair\0";
    rdna4dl_sha256_update(&ctx, tag, sizeof tag);
    const char *fs = fsha ? fsha : "";
    rdna4dl_sha256_update(&ctx, vsha, strlen(vsha) + 1u);
    rdna4dl_sha256_update(&ctx, fs, strlen(fs) + 1u);
    uint32_t hdr[12];
    hdr[0] = colorCount;
    for (uint32_t i = 0; i < 8u; i++) hdr[1u + i] = (colorFormats && i < colorCount) ? colorFormats[i] : 0u;
    hdr[9] = depthFormat;
    hdr[10] = stencilFormat;
    hdr[11] = rasterSamples;
    rdna4dl_sha256_update(&ctx, hdr, sizeof hdr);
    if (vd && (vd->layout_count > 0u || vd->attribute_count > 0u)) {
        const uint32_t vhdr[2] = { vd->layout_count, vd->attribute_count };
        rdna4dl_sha256_update(&ctx, vhdr, sizeof vhdr);
        if (vd->layout_count > 0u && vd->layouts)
            rdna4dl_sha256_update(&ctx, vd->layouts, (size_t)vd->layout_count * sizeof(rdna4x_v4_vertex_buffer_layout_t));
        if (vd->attribute_count > 0u && vd->attributes)
            rdna4dl_sha256_update(&ctx, vd->attributes, (size_t)vd->attribute_count * sizeof(rdna4x_v4_vertex_attribute_t));
    }
    uint8_t digest[32];
    rdna4dl_sha256_final(&ctx, digest);
    for (size_t i = 0; i < 32u; i++) {
        outSha[2u * i] = hex[digest[i] >> 4];
        outSha[2u * i + 1u] = hex[digest[i] & 0x0Fu];
    }
    outSha[64] = 0;
    return 0;
}

static inline int rdna4x_v4_render_cache_sha(
    char outSha[65],
    const char *vsha, const char *fsha,
    const uint32_t colorFormats[8], uint32_t colorCount,
    uint32_t depthFormat, uint32_t stencilFormat, uint32_t rasterSamples)
{
    return rdna4x_v4_render_cache_sha_v2(outSha, vsha, fsha, colorFormats, colorCount,
                                         depthFormat, stencilFormat, rasterSamples, NULL);
}

#endif /* GARNET_XLATE_V4_H */
