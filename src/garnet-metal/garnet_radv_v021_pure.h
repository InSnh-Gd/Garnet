// garnet_radv_v021_pure.h - Decision and packing helpers for
// VK_KHR_unified_image_layouts, VK_EXT_host_image_copy, and Metal 4 ABI v4
// direct BDA argument-table binding.
#ifndef GARNET_RADV_V021_PURE_H
#define GARNET_RADV_V021_PURE_H

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "garnet_mtl4_pure.h"
#include "garnet_xlate_v4_bind.h"

/* Spec-exact ABI fallbacks when building against Vulkan-Headers predating these extensions. */
#ifndef VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME
#define VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME "VK_KHR_unified_image_layouts"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR ((VkStructureType)1000527000)
typedef struct VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR {
    VkStructureType sType;
    void *pNext;
    VkBool32 unifiedImageLayouts;
    VkBool32 unifiedImageLayoutsVideo;
} VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR;
#endif

#ifndef VK_EXT_SHADER_SPLIT_BARRIER_EXTENSION_NAME
#define VK_EXT_SHADER_SPLIT_BARRIER_EXTENSION_NAME "VK_EXT_shader_split_barrier"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SPLIT_BARRIER_FEATURES_EXT ((VkStructureType)1000305000)
typedef struct VkPhysicalDeviceShaderSplitBarrierFeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 shaderSplitBarrier;
} VkPhysicalDeviceShaderSplitBarrierFeaturesEXT;
#endif

#ifndef VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME
#define VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME "VK_EXT_cooperative_matrix_maintenance1"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT ((VkStructureType)1000659000)
typedef struct VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT {
    VkStructureType sType;
    void *pNext;
    VkBool32 cooperativeMatrixProperties2;
    VkBool32 cooperativeMatrixReductions;
    VkBool32 cooperativeMatrixConversions;
    VkBool32 cooperativeMatrixPerElementOperations;
    VkBool32 cooperativeMatrixGetCoordinate;
} VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT;
#endif

#define GARNET_HIC_DEFAULT_READ_MAX_KB    64u
#define GARNET_HIC_DEFAULT_READ_MAX_BYTES ((uint64_t)GARNET_HIC_DEFAULT_READ_MAX_KB * 1024ull)

static inline int garnet_radv_v021_env_disabled(const char *env_val) {
    return (env_val != NULL && env_val[0] != '\0' && strcmp(env_val, "0") != 0) ? 1 : 0;
}

/* ---- VK_KHR_unified_image_layouts ---- */

static inline int garnet_radv_v021_unified_layouts_enabled(int ext_supported, const char *no_unified_env) {
    return (ext_supported != 0 && !garnet_radv_v021_env_disabled(no_unified_env)) ? 1 : 0;
}

static inline VkImageLayout garnet_radv_v021_use_layout(
    int unified_layouts,
    int is_linear,
    int is_texel_buf,
    VkImageLayout requested)
{
    if (is_texel_buf) return requested;
    if (is_linear) return VK_IMAGE_LAYOUT_GENERAL;
    if (!unified_layouts) return requested;
    if (requested == VK_IMAGE_LAYOUT_UNDEFINED ||
        requested == VK_IMAGE_LAYOUT_PREINITIALIZED ||
        requested == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR)
        return requested;
    return VK_IMAGE_LAYOUT_GENERAL;
}

static inline VkImageLayout garnet_radv_v021_attachment_initial_layout(
    int unified_layouts,
    int is_ios_linear,
    int whole_img,
    int undefined_initial,
    VkImageLayout cur_layout,
    VkImageLayout final_layout)
{
    if (is_ios_linear) return VK_IMAGE_LAYOUT_GENERAL;
    if (whole_img) return final_layout;
    if (undefined_initial || cur_layout == VK_IMAGE_LAYOUT_UNDEFINED)
        return VK_IMAGE_LAYOUT_UNDEFINED;
    return unified_layouts ? VK_IMAGE_LAYOUT_GENERAL : cur_layout;
}

/* Explicit GFX attachment hazard check replacing layout-based inference under unified layouts. */
static inline int garnet_radv_v021_tex_has_gfx_attachment_hazard(
    int unified_layouts,
    VkImageLayout cur_layout,
    int last_writer_was_gfx_attachment)
{
    if (last_writer_was_gfx_attachment) return 1;
    if (!unified_layouts &&
        (cur_layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
         cur_layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL))
        return 1;
    return 0;
}

/* ---- VK_EXT_host_image_copy ---- */

static inline int garnet_radv_v021_str_eq_ci(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0') ? 1 : 0;
}

static inline int garnet_radv_v021_hic_enabled(
    int ext_supported,
    int full_bar,
    const char *no_hic_env)
{
    return (ext_supported != 0 && full_bar == 1 && !garnet_radv_v021_env_disabled(no_hic_env)) ? 1 : 0;
}

static inline int garnet_radv_v021_hic_env_enabled(
    int ext_supported,
    int full_bar,
    const char *no_hic_env,
    const char *hic_env)
{
    if (!garnet_radv_v021_hic_enabled(ext_supported, full_bar, no_hic_env)) return 0;
    if (hic_env != NULL && strcmp(hic_env, "0") == 0) return 0;
    return 1;
}

static inline int garnet_radv_v021_hic_runtime_allowed(
    int is_ws,
    int ext_supported,
    int full_bar,
    const char *no_hic_env,
    const char *hic_env)
{
    if (is_ws != 0) return 0;
    return garnet_radv_v021_hic_env_enabled(ext_supported, full_bar, no_hic_env, hic_env);
}

static inline int garnet_radv_v021_sdma_blit_enabled(
    int is_ws,
    int async_transfer_on,
    const char *sdma_blit_env)
{
    if (is_ws != 0 || async_transfer_on == 0) return 0;
    if (sdma_blit_env != NULL &&
        (strcmp(sdma_blit_env, "0") == 0 ||
         garnet_radv_v021_str_eq_ci(sdma_blit_env, "off") ||
         garnet_radv_v021_str_eq_ci(sdma_blit_env, "false"))) {
        return 0;
    }
    return 1;
}

static inline int garnet_radv_v021_rt_curves_enabled(
    int is_ws,
    int allow_rt,
    const char *rt_curves_env)
{
    if (is_ws != 0 || allow_rt == 0) return 0;
    if (rt_curves_env != NULL && rt_curves_env[0] == '0' && rt_curves_env[1] == '\0') return 0;
    return 1;
}

typedef enum {
    GARNET_HIC_LAY_FALLBACK   = -1,
    GARNET_HIC_LAY_READY      = 0,
    GARNET_HIC_LAY_TRANSITION = 1,
} garnet_hic_layout_action_t;

/* Decides whether an image layout can be used directly for HIC, needs a host layout
 * transition from UNDEFINED/PREINITIALIZED, or must fall back to GPU staging. */
static inline garnet_hic_layout_action_t garnet_radv_v021_hic_layout_action(
    VkImageLayout cur_layout,
    int is_write,
    int unified_layouts,
    VkImageLayout *out_target_layout)
{
    if (cur_layout == VK_IMAGE_LAYOUT_GENERAL ||
        cur_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
        (is_write && cur_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) ||
        (!is_write && cur_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)) {
        if (out_target_layout) *out_target_layout = cur_layout;
        return GARNET_HIC_LAY_READY;
    }
    if (cur_layout == VK_IMAGE_LAYOUT_UNDEFINED ||
        cur_layout == VK_IMAGE_LAYOUT_PREINITIALIZED) {
        if (out_target_layout) {
            *out_target_layout = unified_layouts
                ? VK_IMAGE_LAYOUT_GENERAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        return GARNET_HIC_LAY_TRANSITION;
    }
    if (out_target_layout) *out_target_layout = cur_layout;
    return GARNET_HIC_LAY_FALLBACK;
}

/* Parses GARNET_HIC_READ_MAX_KB (decimal KiB). Fails closed to 0 on invalid/overflow strings. */
static inline uint64_t garnet_radv_v021_hic_read_max_bytes(const char *env_kb) {
    if (!env_kb || env_kb[0] == '\0') return GARNET_HIC_DEFAULT_READ_MAX_BYTES;
    if (env_kb[0] < '0' || env_kb[0] > '9') return 0ull;
    errno = 0;
    char *end = NULL;
    const unsigned long long kb = strtoull(env_kb, &end, 10);
    if (errno == ERANGE || !end || *end != '\0') return 0ull;
    if (kb > UINT64_MAX / 1024ull) return 0ull;
    return (uint64_t)kb * 1024ull;
}

typedef struct {
    int hic_enabled;
    int full_bar;
    int storage_mode_shared_or_managed;
    int sample_count;
    int is_depth_stencil;
    int is_iosurface;
    int is_buf_linear;
    int is_sparse;
    int is_heap_backed;
    int is_texel_buf;
    int fmt_supports_host_transfer;
} garnet_hic_tex_caps_t;

static inline int garnet_radv_v021_hic_tex_eligible(const garnet_hic_tex_caps_t *c) {
    if (!c) return 0;
    if (!c->hic_enabled || c->full_bar != 1) return 0;
    if (!c->storage_mode_shared_or_managed) return 0;
    if (c->sample_count != 1) return 0;
    if (c->is_depth_stencil || c->is_iosurface || c->is_buf_linear ||
        c->is_sparse || c->is_heap_backed || c->is_texel_buf)
        return 0;
    if (!c->fmt_supports_host_transfer) return 0;
    return 1;
}

static inline int garnet_radv_v021_hic_should_use_write(
    int tex_hic_enabled,
    int hic_runtime_enabled,
    uint64_t transfer_bytes)
{
    return (tex_hic_enabled != 0 && hic_runtime_enabled != 0 && transfer_bytes > 0ull) ? 1 : 0;
}

static inline int garnet_radv_v021_hic_should_use_read(
    int tex_hic_enabled,
    int hic_runtime_enabled,
    uint64_t transfer_bytes,
    uint64_t read_max_bytes)
{
    if (!tex_hic_enabled || !hic_runtime_enabled) return 0;
    if (transfer_bytes == 0ull || read_max_bytes == 0ull) return 0;
    return transfer_bytes <= read_max_bytes ? 1 : 0;
}

/* Computes Vulkan texel-unit memoryRowLength / memoryImageHeight and packed region bytes.
 * Returns 1 on valid block-aligned strides, 0 otherwise (caller falls back to staging). */
static inline int garnet_radv_v021_hic_compute_memory_strides(
    uint32_t width,
    uint32_t height,
    uint32_t depth,
    uint32_t bytes_per_block,
    int is_bc_4x4,
    uint64_t bytes_per_row,
    uint64_t bytes_per_image,
    uint32_t *out_mem_row_len,
    uint32_t *out_mem_img_height,
    uint64_t *out_packed_bytes)
{
    if (!out_mem_row_len || !out_mem_img_height || !out_packed_bytes) return 0;
    if (!width || !height || !depth || !bytes_per_block) return 0;
    const uint64_t min_row_blocks = is_bc_4x4 ? (((uint64_t)width + 3ull) / 4ull) : (uint64_t)width;
    const uint64_t min_col_blocks = is_bc_4x4 ? (((uint64_t)height + 3ull) / 4ull) : (uint64_t)height;
    uint64_t row_packed = 0ull, slice_packed = 0ull, total_packed = 0ull;
    if (__builtin_mul_overflow(min_row_blocks, (uint64_t)bytes_per_block, &row_packed) ||
        __builtin_mul_overflow(row_packed, min_col_blocks, &slice_packed) ||
        __builtin_mul_overflow(slice_packed, (uint64_t)depth, &total_packed))
        return 0;

    uint32_t mem_row_len = 0u;
    if (bytes_per_row == 0ull) {
        if (min_col_blocks > 1ull || depth > 1u) return 0;
        mem_row_len = 0u;
    } else {
        if ((bytes_per_row % (uint64_t)bytes_per_block) != 0ull) return 0;
        const uint64_t row_blocks = bytes_per_row / (uint64_t)bytes_per_block;
        if (row_blocks < min_row_blocks) return 0;
        const uint64_t row_texels = is_bc_4x4 ? (row_blocks * 4ull) : row_blocks;
        if (is_bc_4x4 && row_blocks > UINT32_MAX / 4u) return 0;
        if (row_texels > UINT32_MAX) return 0;
        mem_row_len = (uint32_t)row_texels;
    }

    uint32_t mem_img_height = 0u;
    if (depth > 1u) {
        if (bytes_per_row == 0ull || bytes_per_image == 0ull) return 0;
        if ((bytes_per_image % bytes_per_row) != 0ull) return 0;
        const uint64_t img_block_rows = bytes_per_image / bytes_per_row;
        if (img_block_rows < min_col_blocks) return 0;
        if (is_bc_4x4 && img_block_rows > UINT32_MAX / 4u) return 0;
        const uint64_t img_texels = is_bc_4x4 ? (img_block_rows * 4ull) : img_block_rows;
        if (img_texels > UINT32_MAX) return 0;
        mem_img_height = (uint32_t)img_texels;
    }

    *out_mem_row_len = mem_row_len;
    *out_mem_img_height = mem_img_height;
    *out_packed_bytes = total_packed;
    return 1;
}

/* ---- MTL4ArgumentTable ABI v4 BDA Fast Path ---- */

static inline int garnet_radv_v021_mtl4_stage_plan_fast_ok(const rdna4x_v4_stage_plan_t *sp) {
    if (!sp || sp->npush > RDNA4X_V4_MAX_PUSH_FIELDS || sp->nspec > RDNA4X_V4_MAX_SPEC)
        return 0;
    for (uint32_t i = 0u; i < sp->nspec; ++i) {
        if (sp->spec[i].kind == RDNA4X_V4_SPEC_SPARSE_TEXTURE) return 0;
    }
    for (uint32_t i = 0u; i < sp->npush; ++i) {
        switch (sp->push[i].kind) {
        case RDNA4X_V4_PF_ARG_TABLE_ADDR:
        case RDNA4X_V4_PF_SLOT_GUEST_BASE:
        case RDNA4X_V4_PF_ZERO_ADDRESS:
        case RDNA4X_V4_PF_DISPATCH_REGION:
        case RDNA4X_V4_PF_STAGE_IN_REGION:
        case RDNA4X_V4_PF_CONSTEXPR_SAMPLER:
        case RDNA4X_V4_PF_VBUF_STRIDE:
        case RDNA4X_V4_PF_STAGE_IN_STRIDE:
        case RDNA4X_V4_PF_VIEWPORT_COUNT:
        case RDNA4X_V4_PF_RT_ARRAY_LEN:
        case RDNA4X_V4_PF_STENCIL_BIT:
        case RDNA4X_V4_PF_ALPHA_TEST_REF:
        case RDNA4X_V4_PF_BASE_VTX_INST:
        case RDNA4X_V4_PF_AMP_ID:
        case RDNA4X_V4_PF_AMP_LAYER_OFF:
        case RDNA4X_V4_PF_AMP_VP_OFF:
        case RDNA4X_V4_PF_DEPTH_CLAMP_RANGE:
        case RDNA4X_V4_PF_HALF_BLEND_COLOR:
        case RDNA4X_V4_PF_TAIL_WORD:
            break;
        default:
            return 0;
        }
    }
    return 1;
}

typedef struct {
    int has_table;
    int is_v4_bindless;
    int is_noop;
    int is_tensor_matrix;
    int is_mps_wmma;
    int has_arg_tables;
    int has_addr_reg;
    int has_dirty_managed;
    int has_io_touches;
    int has_ro_bufs;
    int has_icb_or_rt;
    int is_icb;
    uint32_t nset0;
    uint32_t nvtx_bindings;
    uint32_t private_arena_slot_bytes;
} garnet_mtl4_v4_fast_gate_t;

static inline int garnet_radv_v021_mtl4_v4_fast_eligible(
    const garnet_mtl4_v4_fast_gate_t *g,
    const rdna4x_v4_stage_plan_t *sp)
{
    if (!g || !sp) return 0;
    if (!g->has_table || !g->is_v4_bindless) return 0;
    if (g->is_noop || g->is_tensor_matrix || g->is_mps_wmma) return 0;
    if (g->has_arg_tables || g->has_addr_reg || g->has_dirty_managed ||
        g->has_io_touches || g->has_ro_bufs || g->has_icb_or_rt || g->is_icb)
        return 0;
    if (g->nset0 != 0u || g->nvtx_bindings != 0u || g->private_arena_slot_bytes != 0u)
        return 0;
    return garnet_radv_v021_mtl4_stage_plan_fast_ok(sp);
}

/* Directly fills ABI v4 stage inputs from a Metal 4 argument table snapshot without
 * ObjC reverse lookups. Fails closed (returns 0) on tensor resources, disallowed strided
 * bindings, or malformed non-v4 resource IDs so callers fall back to rdna4_mtl4_bind. */
static inline int garnet_radv_v021_mtl4_fill_v4_stage_inputs(
    const rdna4x_v4_stage_plan_t *sp,
    const rdna4mtl4_arguments *args,
    const uint32_t *constexpr_idx,
    uint32_t nconstexpr,
    uint64_t zero_addr,
    int allow_strided,
    rdna4x_v4_stage_inputs_t *out)
{
    if (!sp || !args || !out) return 0;
    /* Validate all populated slots in the table first (strict fail-closed). */
    for (uint32_t i = 0u; i < args->buffers && i < RDNA4MTL4_MAX_BUFFERS; ++i) {
        rdna4mtl4_binding b = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &b)) return 0;
        if (b.kind == RDNA4MTL4_BUFFER_RESOURCE) return 0;
        if (b.kind == RDNA4MTL4_ADDRESS_STRIDED && b.value && !allow_strided) return 0;
    }
    for (uint32_t i = 0u; i < args->textures && i < RDNA4MTL4_MAX_TEXTURES; ++i) {
        rdna4mtl4_binding b = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &b)) return 0;
        if (b.value && (uint32_t)(b.value & 0xffffffffull) == 0u) return 0;
    }
    for (uint32_t i = 0u; i < args->samplers && i < RDNA4MTL4_MAX_SAMPLERS; ++i) {
        rdna4mtl4_binding b = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_SAMPLER, i, &b)) return 0;
        if (b.value && (uint32_t)(b.value & 0xffffffffull) == 0u) return 0;
    }

    /* Zero the scalar tail; fill only the slot arrays referenced by sp->push[]. */
    memset(&out->fetched_color, 0, sizeof(*out) - offsetof(rdna4x_v4_stage_inputs_t, fetched_color));
    out->zero_addr = zero_addr;
    for (uint32_t fi = 0u; fi < sp->npush; ++fi) {
        const rdna4x_v4_push_entry_t *f = &sp->push[fi];
        const uint32_t i = f->slot_index;
        switch (f->kind) {
        case RDNA4X_V4_PF_SLOT_GUEST_BASE:
            if (f->slot_class == RDNA4X_V4_SLOT_BUFFER && i < RDNA4MTL4_MAX_BUFFERS) {
                rdna4mtl4_binding b = {0};
                if (rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &b) && b.value) {
                    out->buf_gpu_addr[i] = b.value;
                    out->buf_bind_offset[i] = 0ull;
                } else {
                    out->buf_gpu_addr[i] = 0ull;
                    out->buf_bind_offset[i] = 0ull;
                }
            } else if (f->slot_class == RDNA4X_V4_SLOT_TEXTURE && i < RDNA4MTL4_MAX_TEXTURES) {
                rdna4mtl4_binding b = {0};
                out->tex_res_id[i] = (rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &b)) ? b.value : 0ull;
            } else if (f->slot_class == RDNA4X_V4_SLOT_SAMPLER && i < RDNA4MTL4_MAX_SAMPLERS) {
                rdna4mtl4_binding b = {0};
                out->samp_res_id[i] = (rdna4mtl4_argument_read(args, RDNA4MTL4_SAMPLER, i, &b)) ? b.value : 0ull;
            }
            break;
        case RDNA4X_V4_PF_VBUF_STRIDE:
        case RDNA4X_V4_PF_STAGE_IN_STRIDE:
            if (i < RDNA4MTL4_MAX_BUFFERS) {
                rdna4mtl4_binding b = {0};
                if (rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &b) &&
                    b.kind == RDNA4MTL4_ADDRESS_STRIDED && b.value)
                    out->vbuf_stride[i] = b.stride <= UINT32_MAX ? (uint32_t)b.stride : UINT32_MAX;
                else
                    out->vbuf_stride[i] = 0u;
            }
            break;
        case RDNA4X_V4_PF_CONSTEXPR_SAMPLER:
            if (i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS)
                out->constexpr_samp_idx[i] = (constexpr_idx && i < nconstexpr) ? constexpr_idx[i] : 0u;
            break;
        default:
            break;
        }
    }
    return 1;
}

#endif
