/*
 * garnet_xlate_v5.h - ABI v5 interface to libgarnetxlate (metal2vulkan full-descriptor
 * + canonical VariantKey JSON specialization bridge), coexisting cleanly with ABI v4.
 */
#ifndef GARNET_XLATE_V5_H
#define GARNET_XLATE_V5_H

#include "garnet_xlate_v4.h"
#include "garnet_xlate_v4_bind.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4X_V5_ABI_VERSION              5u
#define RDNA4X_V5_MAX_COLORS               8u
#define RDNA4X_V5_MAX_FACT_SLOTS           64u
#define RDNA4X_V5_MAX_VARIANT_JSON         4096u
#define RDNA4X_V5_COLOR_WRITE_MASK_ALL     0xFu
#define RDNA4X_V5_NO_EXPLICIT_VIS_GROUP    0xFFFFFFFFu

/* Compile option bit extending RDNA4X_V4_OPT_* (bits 0..9 stay identical). */
#define RDNA4X_V5_OPT_TRY_MATMUL2D         (1u << 10)

/* RuntimeFact bitmask indices (mirrors crates/metal2vulkan/src/pipeline/facts.rs). */
#define RDNA4X_V5_FACT_SRGB_TEXTURE               (UINT64_C(1) << 0)
#define RDNA4X_V5_FACT_SRGB_STORAGE               (UINT64_C(1) << 1)
#define RDNA4X_V5_FACT_STORAGE_TEX_FORMAT         (UINT64_C(1) << 2)
#define RDNA4X_V5_FACT_CONSTEXPR_SAMPLED          (UINT64_C(1) << 3)
#define RDNA4X_V5_FACT_CUBIC_SAMPLER              (UINT64_C(1) << 4)
#define RDNA4X_V5_FACT_ANISOTROPIC_SAMPLER        (UINT64_C(1) << 5)
#define RDNA4X_V5_FACT_TEXEL_BUFFER_PARTS         (UINT64_C(1) << 6)
#define RDNA4X_V5_FACT_TEXTURE_SWIZZLE            (UINT64_C(1) << 7)
#define RDNA4X_V5_FACT_CROSS_CLASS_READS          (UINT64_C(1) << 8)
#define RDNA4X_V5_FACT_OPENCL_LINE_TEXTURE        (UINT64_C(1) << 9)
#define RDNA4X_V5_FACT_SIMDGROUP_EMULATION        (UINT64_C(1) << 10)
#define RDNA4X_V5_FACT_FUNCTION_TABLE_RANGE       (UINT64_C(1) << 11)
#define RDNA4X_V5_FACT_DEPTH_CLAMP_RANGE          (UINT64_C(1) << 12)
#define RDNA4X_V5_FACT_ROTATED_WEIGHTS            (UINT64_C(1) << 13)
#define RDNA4X_V5_FACT_AMPLIFICATION_DRAWS        (UINT64_C(1) << 14)
#define RDNA4X_V5_FACT_PARTIAL_THREADGROUPS       (UINT64_C(1) << 15)
#define RDNA4X_V5_FACT_GRID_TILES                 (UINT64_C(1) << 16)
#define RDNA4X_V5_FACT_FLAT_GRID                  (UINT64_C(1) << 17)
#define RDNA4X_V5_FACT_FOLDED_GROUPS              (UINT64_C(1) << 18)
#define RDNA4X_V5_FACT_REPLAY_BINDINGS            (UINT64_C(1) << 19)
#define RDNA4X_V5_FACT_STENCIL_BIT_DRAWS          (UINT64_C(1) << 20)
#define RDNA4X_V5_FACT_ROBUST_STORAGE_BUFFERS     (UINT64_C(1) << 21)
#define RDNA4X_V5_FACT_TILE_FUNCTION              (UINT64_C(1) << 22)
#define RDNA4X_V5_FACT_IMAGEBLOCK_EXPLICIT        (UINT64_C(1) << 23)
#define RDNA4X_V5_FACT_ZEROED_DROPPED_COLORS      (UINT64_C(1) << 24)
#define RDNA4X_V5_FACT_QUAD_PRIMITIVE_IDS         (UINT64_C(1) << 25)
#define RDNA4X_V5_FACT_PRIVATE_LIST               (UINT64_C(1) << 26)
#define RDNA4X_V5_FACT_REGION_VIEWPORTS           (UINT64_C(1) << 27)
#define RDNA4X_V5_FACT_ALL_MASK                   ((UINT64_C(1) << 28) - 1ull)

/* Cross-class SampledType ids for VariantKey JSON ("Float" / "Uint" / "Sint" / "Uint64"). */
#define RDNA4X_V5_SAMPLED_FLOAT  0u
#define RDNA4X_V5_SAMPLED_UINT   1u
#define RDNA4X_V5_SAMPLED_SINT   2u
#define RDNA4X_V5_SAMPLED_UINT64 3u

/* SamplerWord bitmasks matching crates/metal2vulkan/src/metal/sampler.rs. */
#define RDNA4X_V5_SAMPLER_WORD_ANISOTROPIC (1u << 21)
#define RDNA4X_V5_SAMPLER_WORD_CUBIC       (1u << 30)
#define RDNA4X_V5_SAMPLER_WORD_CUBIC_STATE \
    ((1u << 0) | (3u << 3) | (0x1FFu << 5) | (3u << 14) | (3u << 19) | (1u << 21))

/* Apple extended-range format kinds for VariantKey JSON. */
#define RDNA4X_V5_EXRANGE_NONE    0u
#define RDNA4X_V5_EXRANGE_BGR10   1u
#define RDNA4X_V5_EXRANGE_BGRA10  2u
#define RDNA4X_V5_EXRANGE_PLANES  3u

/* Wire-ABI C structs (must match crates/garnetxlate/garnetxlate.h byte-for-byte). */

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
    uint64_t feature_flags_lo;
    uint64_t feature_flags_hi;
    uint32_t vk_property_flags;
    uint32_t reserved;
} rdna4x_v5_device_profile_t;

typedef struct {
    uint32_t pixel_format;
    uint32_t blending_enabled;
    uint32_t src_rgb;
    uint32_t dst_rgb;
    uint32_t rgb_op;
    uint32_t src_alpha;
    uint32_t dst_alpha;
    uint32_t alpha_op;
    uint32_t write_mask;
} rdna4x_v5_color_attachment_t;

typedef struct {
    uint32_t partition_mode;
    uint32_t output_winding_order;
    uint32_t control_point_index_type;
    uint32_t step_function;
    uint32_t max_tessellation_factor;
    uint32_t factor_scale_enabled;
    uint32_t tessellation_factor_format;
    uint32_t reserved;
} rdna4x_v5_tessellation_desc_t;

typedef struct {
    uint32_t struct_size;
    uint32_t reserved;
    uint64_t sample_mask;
    uint64_t alpha_test_function;
    uint64_t logic_operation;
    uint64_t vertex_amplification_mode;
    uint32_t sample_coverage_bits;
    uint32_t sample_coverage_invert;
    uint32_t alpha_test_enabled;
    uint32_t logic_operation_enabled;
    uint32_t clip_distance_enable_mask;
    uint32_t point_smooth_enabled;
    uint32_t point_coord_lower_left;
    uint32_t point_size_output_vs;
    uint32_t two_side_enabled;
    uint32_t vertex_depth_compare_clamp_mask;
    uint32_t fragment_depth_compare_clamp_mask;
    uint32_t depth_stencil_write_disabled;
    uint32_t needs_custom_border_color_samplers;
    uint32_t explicit_visibility_group_id;
    uint32_t open_gl_mode_enabled;
    uint32_t padding;
} rdna4x_v5_private_render_state_t;

typedef struct {
    const rdna4x_v4_module_t *module;
    const uint8_t *air;
    size_t air_len;
    const uint8_t *entry_name;
    size_t entry_name_len;
    const rdna4x_v4_linked_handle_t *linked;
    size_t nlinked;
} rdna4x_v5_stage_spec_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t timeout_ms;
    rdna4x_v5_stage_spec_t kernel;
    const rdna4x_v4_vertex_descriptor_t *stage_input;
    uint32_t max_total_threads_per_threadgroup;
    uint32_t tg_size_is_multiple_of_exec_width;
    uint32_t support_icb;
    uint32_t max_call_stack_depth;
    uint32_t open_cl_mode;
    uint32_t reserved;
} rdna4x_v5_compute_desc_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t timeout_ms;
    rdna4x_v5_stage_spec_t tile;
    uint32_t color_formats[8];
    uint32_t raster_sample_count;
    uint32_t threadgroup_size_matches_tile_size;
    uint32_t max_total_threads_per_threadgroup;
    uint32_t max_call_stack_depth;
} rdna4x_v5_tile_desc_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t timeout_ms;
    rdna4x_v5_stage_spec_t vertex;
    rdna4x_v5_stage_spec_t fragment;
    rdna4x_v5_color_attachment_t color_attachments[8];
    uint32_t depth_format;
    uint32_t stencil_format;
    uint32_t raster_sample_count;
    uint32_t alpha_to_coverage;
    uint32_t alpha_to_one;
    uint32_t rasterization_enabled;
    uint32_t input_primitive_topology;
    uint32_t max_vertex_amplification_count;
    uint32_t support_icb;
    uint32_t max_vertex_call_stack_depth;
    uint32_t max_fragment_call_stack_depth;
    uint32_t texture_write_rounding_mode;
    uint32_t reserved;
    const rdna4x_v4_vertex_descriptor_t *vertex_descriptor;
    const rdna4x_v5_tessellation_desc_t *tessellation;
    const rdna4x_v5_private_render_state_t *private_state;
} rdna4x_v5_render_desc_t;

typedef struct {
    uint32_t struct_size;
    uint32_t version;
    uint32_t flags;
    uint32_t timeout_ms;
    rdna4x_v5_stage_spec_t object;
    rdna4x_v5_stage_spec_t mesh;
    rdna4x_v5_stage_spec_t fragment;
    rdna4x_v5_color_attachment_t color_attachments[8];
    uint32_t depth_format;
    uint32_t stencil_format;
    uint32_t raster_sample_count;
    uint32_t rasterization_enabled;
    uint32_t alpha_to_coverage;
    uint32_t alpha_to_one;
    uint32_t support_icb;
    uint32_t texture_write_rounding_mode;
    uint32_t max_total_threads_per_object_tg;
    uint32_t max_total_threads_per_mesh_tg;
    uint32_t max_total_threadgroups_per_mesh_grid;
    uint32_t obj_tg_multiple_of_exec_width;
    uint32_t mesh_tg_multiple_of_exec_width;
    uint32_t payload_memory_length;
    uint32_t max_vertex_amplification_count;
    uint32_t reserved;
} rdna4x_v5_mesh_desc_t;

/* Optional ABI v5 dispatch table resolved via dlsym alongside rdna4x_v4_xlib. */
typedef struct {
    int available;
    uint32_t (*v5_abi_version)(void);
    int (*profile_fingerprint)(const rdna4x_v5_device_profile_t *profile,
                               uint8_t *out_sha256, char *err, size_t err_len);
    int (*compile_compute)(const rdna4x_v5_compute_desc_t *desc,
                           const rdna4x_v5_device_profile_t *profile,
                           const uint8_t *variant_json, size_t variant_json_len,
                           uint8_t **out_spv, size_t *out_spv_len,
                           uint8_t **out_meta, size_t *out_meta_len,
                           char *err, size_t err_len);
    int (*compile_tile)(const rdna4x_v5_tile_desc_t *desc,
                        const rdna4x_v5_device_profile_t *profile,
                        const uint8_t *variant_json, size_t variant_json_len,
                        uint8_t **out_spv, size_t *out_spv_len,
                        uint8_t **out_meta, size_t *out_meta_len,
                        char *err, size_t err_len);
    int (*compile_render)(const rdna4x_v5_render_desc_t *desc,
                          const rdna4x_v5_device_profile_t *profile,
                          const uint8_t *variant_json, size_t variant_json_len,
                          uint8_t **out_vert_spv, size_t *out_vert_spv_len,
                          uint8_t **out_frag_spv, size_t *out_frag_spv_len,
                          uint8_t **out_meta, size_t *out_meta_len,
                          char *err, size_t err_len);
    int (*compile_mesh)(const rdna4x_v5_mesh_desc_t *desc,
                        const rdna4x_v5_device_profile_t *profile,
                        const uint8_t *variant_json, size_t variant_json_len,
                        uint8_t **out_obj_spv, size_t *out_obj_spv_len,
                        uint8_t **out_mesh_spv, size_t *out_mesh_spv_len,
                        uint8_t **out_frag_spv, size_t *out_frag_spv_len,
                        uint8_t **out_meta, size_t *out_meta_len,
                        char *err, size_t err_len);
    int (*variant_digest)(const uint8_t *variant_json, size_t variant_json_len,
                          uint8_t *out_sha256, char *err, size_t err_len);
} rdna4x_v5_xlib;

/* Load optional ABI v5 functions from an already-opened ABI v4 library handle.
 * Returns 1 if ABI v5 is available, 0 cleanly when running against a v4-only dylib. */
static inline int rdna4x_v5_xlib_load(rdna4x_v5_xlib *x5, const rdna4x_v4_xlib *x4) {
    if (!x5) return 0;
    memset(x5, 0, sizeof(*x5));
    if (!x4 || !x4->dl) return 0;
    *(void **)&x5->v5_abi_version = dlsym(x4->dl, "garnetx_v5_abi_version");
    if (!x5->v5_abi_version || x5->v5_abi_version() != RDNA4X_V5_ABI_VERSION) {
        memset(x5, 0, sizeof(*x5));
        return 0;
    }
    *(void **)&x5->profile_fingerprint = dlsym(x4->dl, "garnetx_v5_profile_fingerprint");
    *(void **)&x5->compile_compute     = dlsym(x4->dl, "garnetx_v5_compile_compute");
    *(void **)&x5->compile_tile        = dlsym(x4->dl, "garnetx_v5_compile_tile");
    *(void **)&x5->compile_render      = dlsym(x4->dl, "garnetx_v5_compile_render");
    *(void **)&x5->compile_mesh        = dlsym(x4->dl, "garnetx_v5_compile_mesh");
    *(void **)&x5->variant_digest      = dlsym(x4->dl, "garnetx_v5_variant_digest");
    if (!x5->profile_fingerprint || !x5->compile_compute || !x5->compile_tile ||
        !x5->compile_render || !x5->compile_mesh || !x5->variant_digest) {
        memset(x5, 0, sizeof(*x5));
        return 0;
    }
    x5->available = 1;
    return 1;
}

/* ---- Pure C helpers: defaults, RuntimeFacts parser, VariantKey JSON builder ---- */

static inline int rdna4x_v5_variants_enabled(const char *envVal) {
    return !(envVal && envVal[0] == '0' && envVal[1] == '\0');
}

static inline void rdna4x_v5_profile_from_v4(rdna4x_v5_device_profile_t *out,
                                             const rdna4x_v4_device_profile_t *v4,
                                             uint64_t feature_flags_hi) {
    if (!out || !v4) return;
    memset(out, 0, sizeof(*out));
    out->struct_size                         = (uint32_t)sizeof(*out);
    out->version                             = RDNA4X_V5_ABI_VERSION;
    out->api_version                         = v4->api_version;
    out->max_push_constants_size             = v4->max_push_constants_size;
    out->subgroup_size                       = v4->subgroup_size;
    out->min_subgroup_size                   = v4->min_subgroup_size;
    out->max_subgroup_size                   = v4->max_subgroup_size;
    out->max_compute_shared_memory_size      = v4->max_compute_shared_memory_size;
    out->max_compute_workgroup_invocations   = v4->max_compute_workgroup_invocations;
    out->max_compute_workgroup_size_x        = v4->max_compute_workgroup_size_x;
    out->max_compute_workgroup_size_y        = v4->max_compute_workgroup_size_y;
    out->max_compute_workgroup_size_z        = v4->max_compute_workgroup_size_z;
    out->min_storage_buffer_offset_alignment = v4->min_storage_buffer_offset_alignment;
    out->max_storage_buffer_range            = v4->max_storage_buffer_range;
    out->feature_flags_lo                    = v4->feature_flags;
    out->feature_flags_hi                    = feature_flags_hi;
    out->vk_property_flags                   = 0u;
    out->reserved                            = 0u;
}

static inline void rdna4x_v5_private_render_state_init(rdna4x_v5_private_render_state_t *s) {
    if (!s) return;
    memset(s, 0, sizeof(*s));
    s->struct_size                  = (uint32_t)sizeof(*s);
    s->sample_mask                  = UINT64_MAX;
    s->sample_coverage_bits         = 0x3F800000u; /* 1.0f */
    s->clip_distance_enable_mask    = 0xFFu;
    s->explicit_visibility_group_id = RDNA4X_V5_NO_EXPLICIT_VIS_GROUP;
}

static inline void rdna4x_v5_color_attachment_init(rdna4x_v5_color_attachment_t *ca,
                                                   uint32_t pixel_format) {
    if (!ca) return;
    memset(ca, 0, sizeof(*ca));
    ca->pixel_format = pixel_format;
    ca->src_rgb      = 1u; /* MTLBlendFactorOne */
    ca->dst_rgb      = 0u; /* MTLBlendFactorZero */
    ca->rgb_op       = 0u; /* MTLBlendOperationAdd */
    ca->src_alpha    = 1u;
    ca->dst_alpha    = 0u;
    ca->alpha_op     = 0u;
    ca->write_mask   = pixel_format ? RDNA4X_V5_COLOR_WRITE_MASK_ALL : 0u;
}

typedef struct {
    uint32_t fact_bit;   /* 0..27 matching RDNA4X_V5_FACT_* bit index */
    uint32_t stage;      /* RDNA4X_V4_STAGE_* */
    uint32_t slot_class; /* RDNA4X_V4_SLOT_* */
    uint32_t slot_index;
    uint32_t flags;      /* Optional fact detail (e.g. ConstexprSampled address modes packed) */
} rdna4x_v5_fact_slot_t;

typedef struct {
    uint64_t mask;
    uint32_t color_write_mask;   /* 8-bit bitmask of color outputs declared by FS */
    uint32_t tile_imageblock_bytes;
    uint32_t tile_sized;
    uint32_t writes_depth;
    uint32_t reads_barycentric;
    uint32_t payload_bytes;
    uint32_t nslots;
    rdna4x_v5_fact_slot_t slots[RDNA4X_V5_MAX_FACT_SLOTS];
} rdna4x_v5_runtime_facts_t;

static inline int rdna4x_v5_parse_fact_slot_obj(rdna4x_v4_jcur_t *c, rdna4x_v5_fact_slot_t *out) {
    memset(out, 0, sizeof(*out));
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[32];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "fact") == 0) { if (!rdna4x_v4_ju32(c, &out->fact_bit)) return 0; }
        else if (strcmp(k, "stage") == 0) { if (!rdna4x_v4_ju32(c, &out->stage)) return 0; }
        else if (strcmp(k, "class") == 0) { if (!rdna4x_v4_ju32(c, &out->slot_class)) return 0; }
        else if (strcmp(k, "index") == 0) { if (!rdna4x_v4_ju32(c, &out->slot_index)) return 0; }
        else if (strcmp(k, "flags") == 0) { if (!rdna4x_v4_ju32(c, &out->flags)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v5_ju64(rdna4x_v4_jcur_t *c, uint64_t *out) {
    rdna4x_v4_jws(c);
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return 0;
    uint64_t v = 0;
    while (c->p < c->end && isdigit((unsigned char)*c->p)) {
        uint64_t d = (uint64_t)(*c->p - '0');
        if (v > (UINT64_MAX - d) / 10ull) return 0;
        v = v * 10ull + d;
        c->p++;
    }
    if (out) *out = v;
    return 1;
}

static inline int rdna4x_v5_parse_runtime_facts_obj(rdna4x_v4_jcur_t *c,
                                                    rdna4x_v5_runtime_facts_t *out) {
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[40];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "mask") == 0) { if (!rdna4x_v5_ju64(c, &out->mask)) return 0; }
        else if (strcmp(k, "color_write_mask") == 0) { if (!rdna4x_v4_ju32(c, &out->color_write_mask)) return 0; }
        else if (strcmp(k, "tile_imageblock_bytes") == 0) { if (!rdna4x_v4_ju32(c, &out->tile_imageblock_bytes)) return 0; }
        else if (strcmp(k, "tile_sized") == 0) { if (!rdna4x_v4_ju32(c, &out->tile_sized)) return 0; }
        else if (strcmp(k, "writes_depth") == 0) { if (!rdna4x_v4_ju32(c, &out->writes_depth)) return 0; }
        else if (strcmp(k, "reads_barycentric") == 0) { if (!rdna4x_v4_ju32(c, &out->reads_barycentric)) return 0; }
        else if (strcmp(k, "payload_bytes") == 0) { if (!rdna4x_v4_ju32(c, &out->payload_bytes)) return 0; }
        else if (strcmp(k, "slots") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nslots < RDNA4X_V5_MAX_FACT_SLOTS) {
                        if (!rdna4x_v5_parse_fact_slot_obj(c, &out->slots[out->nslots++])) return 0;
                    } else if (!rdna4x_v4_jskip(c, 0)) {
                        return 0;
                    }
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

/* Parse optional `v5_runtime_facts` block out of .meta.json (zeros *out when absent).
 * Returns 0 on valid metadata (whether v5_runtime_facts is present or omitted), -1 on JSON syntax error. */
static inline int rdna4x_v5_runtime_facts_parse(const char *json, size_t len,
                                                rdna4x_v5_runtime_facts_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!json || len < 2u) return -1;
    rdna4x_v4_jcur_t cur = { json, json + len };
    if (!rdna4x_v4_jch(&cur, '{')) return -1;
    if (rdna4x_v4_jch(&cur, '}')) return 0;
    char key[64];
    for (;;) {
        if (!rdna4x_v4_jstr(&cur, key, sizeof key) || !rdna4x_v4_jch(&cur, ':')) return -1;
        if (strcmp(key, "v5_runtime_facts") == 0) {
            if (!rdna4x_v5_parse_runtime_facts_obj(&cur, out)) return -1;
        } else if (strcmp(key, "v5_payload_bytes") == 0) {
            if (!rdna4x_v4_ju32(&cur, &out->payload_bytes)) return -1;
        } else if (!rdna4x_v4_jskip(&cur, 0)) {
            return -1;
        }
        if (rdna4x_v4_jch(&cur, ',')) continue;
        return rdna4x_v4_jch(&cur, '}') ? 0 : -1;
    }
}

/* Canonical VariantKey JSON builder (zero heap allocation; matches GarnetxV5VariantInput serde). */
typedef struct {
    char buf[RDNA4X_V5_MAX_VARIANT_JSON];
    size_t len;
    int first;
    int overflow;
} rdna4x_v5_variant_json_t;

static inline void rdna4x_v5_vj_begin(rdna4x_v5_variant_json_t *j) {
    if (!j) return;
    j->buf[0] = '{';
    j->buf[1] = '\0';
    j->len = 1u;
    j->first = 1;
    j->overflow = 0;
}

static inline void rdna4x_v5_vj_appendf(rdna4x_v5_variant_json_t *j, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static inline void rdna4x_v5_vj_appendf(rdna4x_v5_variant_json_t *j, const char *fmt, ...) {
    if (!j || j->overflow) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(j->buf + j->len, sizeof(j->buf) - j->len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(j->buf) - j->len) {
        j->overflow = 1;
    } else {
        j->len += (size_t)n;
    }
}

static inline void rdna4x_v5_vj_key(rdna4x_v5_variant_json_t *j, const char *key) {
    if (!j || j->overflow) return;
    rdna4x_v5_vj_appendf(j, "%s\"%s\":", j->first ? "" : ",", key);
    j->first = 0;
}

static inline void rdna4x_v5_vj_bool(rdna4x_v5_variant_json_t *j, const char *key, int val) {
    if (!val) return;
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "true");
}

static inline void rdna4x_v5_vj_u32(rdna4x_v5_variant_json_t *j, const char *key, uint32_t val) {
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "%u", val);
}

static inline void rdna4x_v5_vj_str(rdna4x_v5_variant_json_t *j, const char *key, const char *val) {
    if (!val) return;
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "\"%s\"", val);
}

static inline const char *rdna4x_v5_stage_name(uint32_t stage) {
    switch (stage) {
        case RDNA4X_V4_STAGE_VERTEX:   return "Vertex";
        case RDNA4X_V4_STAGE_FRAGMENT: return "Fragment";
        case RDNA4X_V4_STAGE_KERNEL:   return "Kernel";
        case RDNA4X_V4_STAGE_OBJECT:   return "Object";
        case RDNA4X_V4_STAGE_MESH:     return "Mesh";
        default:                       return "Kernel";
    }
}

static inline const char *rdna4x_v5_slot_class_name(uint32_t cls) {
    switch (cls) {
        case RDNA4X_V4_SLOT_BUFFER:  return "Buffer";
        case RDNA4X_V4_SLOT_TEXTURE: return "Texture";
        case RDNA4X_V4_SLOT_SAMPLER: return "Sampler";
        default:                     return "Texture";
    }
}

static inline const char *rdna4x_v5_sampled_type_name(uint32_t ty) {
    switch (ty) {
        case RDNA4X_V5_SAMPLED_UINT:   return "Uint";
        case RDNA4X_V5_SAMPLED_SINT:   return "Sint";
        case RDNA4X_V5_SAMPLED_UINT64: return "Uint64";
        default:                       return "Float";
    }
}

static inline void rdna4x_v5_vj_slot_ref(rdna4x_v5_variant_json_t *j, uint32_t stage,
                                         uint32_t cls, uint32_t index) {
    rdna4x_v5_vj_appendf(j, "{\"stage\":\"%s\",\"class\":\"%s\",\"index\":%u}",
                         rdna4x_v5_stage_name(stage), rdna4x_v5_slot_class_name(cls), index);
}

static inline void rdna4x_v5_vj_slot_set(rdna4x_v5_variant_json_t *j, const char *key,
                                         const rdna4x_v5_fact_slot_t *slots, size_t nslots) {
    if (!slots || !nslots) return;
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "[");
    for (size_t i = 0u; i < nslots; ++i) {
        if (i > 0u) rdna4x_v5_vj_appendf(j, ",");
        rdna4x_v5_vj_slot_ref(j, slots[i].stage, slots[i].slot_class, slots[i].slot_index);
    }
    rdna4x_v5_vj_appendf(j, "]");
}

static inline void rdna4x_v5_vj_u32_set(rdna4x_v5_variant_json_t *j, const char *key,
                                        const uint32_t *vals, size_t nvals) {
    if (!vals || !nvals) return;
    rdna4x_v5_vj_key(j, key);
    rdna4x_v5_vj_appendf(j, "[");
    for (size_t i = 0u; i < nvals; ++i) {
        rdna4x_v5_vj_appendf(j, "%s%u", i > 0u ? "," : "", vals[i]);
    }
    rdna4x_v5_vj_appendf(j, "]");
}

static inline void rdna4x_v5_vj_amp_draws(rdna4x_v5_variant_json_t *j, int layered, int viewports) {
    rdna4x_v5_vj_key(j, "amplification_draws");
    rdna4x_v5_vj_appendf(j, "{\"layered\":%s,\"viewports\":%s}",
                         layered ? "true" : "false", viewports ? "true" : "false");
}

static inline int rdna4x_v5_vj_end(rdna4x_v5_variant_json_t *j) {
    if (!j || j->overflow) return -1;
    rdna4x_v5_vj_appendf(j, "}");
    return j->overflow ? -1 : 0;
}

static inline void rdna4x_v5_pipeline_cache_sha(char out[65], const char *base_key,
                                                const char *variant_json, size_t variant_len) {
    if (!out) return;
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    static const char kTag[] = "garnet-v5-var:";
    gm_sha256_update(&ctx, kTag, sizeof(kTag) - 1u);
    if (base_key) gm_sha256_update(&ctx, base_key, strlen(base_key));
    gm_sha256_update(&ctx, "\0", 1u);
    if (variant_json && variant_len > 0u) gm_sha256_update(&ctx, variant_json, variant_len);
    uint8_t dig[32];
    gm_sha256_final(&ctx, dig);
    gm_hex_encode(dig, 32u, out);
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_XLATE_V5_H */
