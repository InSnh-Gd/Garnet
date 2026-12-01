// garnet_xlate_v4_bind.h - Pure-C11 ABI v4 Vulkan PSO, Set-1 Bindless Heap,
// PushConstant/ArgumentTable spill packer, and dynamic SpecKey binder.
// Zero macOS/ObjC headers so Linux host tests and live Lavapipe Vulkan execution
// tests exercise the exact production binder logic used by GarnetMetal on macOS.
#ifndef GARNET_XLATE_V4_BIND_H
#define GARNET_XLATE_V4_BIND_H

#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "garnet_xlate_v4.h"

/* Limits for parsed bind_plan tables (bounded, deterministic, zero-OOM). */
#define RDNA4X_V4_MAX_SET0               64u
#define RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS 32u
#define RDNA4X_V4_MAX_STAGES              4u
#define RDNA4X_V4_MAX_SPEC               64u
#define RDNA4X_V4_MAX_PUSH_FIELDS       128u
#define RDNA4X_V4_MAX_VTX_BINDINGS       32u
#define RDNA4X_V4_MAX_VTX_ATTRS          32u
#define RDNA4X_V4_MAX_PUSH_BYTES        256u
#define RDNA4X_V4_ARG_TABLE_ALIGN        16u
#define RDNA4X_V4_ARG_INLINE_CHUNK   262144u

/* Bump sub-allocator for 16-byte-aligned ABI v4 ArgumentTable spill slices inside a shared
 * command-buffer upload ring. Returns 1 on success (updating *ioUsed) or 0 when the slice
 * does not fit / inputs are invalid (leaving *ioUsed unchanged so callers allocate a new
 * ring chunk or fall back to a dedicated buffer). */
static inline int rdna4x_v4_arg_bump_alloc(
    size_t *ioUsed,
    size_t cap,
    size_t size,
    size_t align,
    uint64_t baseGpuAddr,
    size_t *outOffset,
    uint64_t *outGpuAddr)
{
    if (!ioUsed || !outOffset || !outGpuAddr) return 0;
    if (size == 0u || baseGpuAddr == 0ull) return 0;
    if (align < RDNA4X_V4_ARG_TABLE_ALIGN || (align & (align - 1u)) != 0u) return 0;
    if ((baseGpuAddr & (uint64_t)(align - 1u)) != 0ull) return 0;
    const size_t mask = align - 1u;
    const size_t cur = *ioUsed;
    if (cur > SIZE_MAX - mask) return 0;
    const size_t aligned = (cur + mask) & ~mask;
    if (aligned > cap || size > cap - aligned) return 0;
    if ((uint64_t)aligned > UINT64_MAX - baseGpuAddr) return 0;
    *ioUsed = aligned + size;
    *outOffset = aligned;
    *outGpuAddr = baseGpuAddr + (uint64_t)aligned;
    return 1;
}

/* Slot classes matching crates/garnetxlate/src/metadata.rs */
#define RDNA4X_V4_SLOT_BUFFER   0u
#define RDNA4X_V4_SLOT_TEXTURE  1u
#define RDNA4X_V4_SLOT_SAMPLER  2u

/* Set-0 descriptor binding source kinds matching metadata.rs */
#define RDNA4X_V4_SET0_SRC_BUFFER 1u
#define RDNA4X_V4_SET0_SRC_AS     2u
#define RDNA4X_V4_SET0_SRC_INPUT  3u
#define RDNA4X_V4_SET0_SRC_OTHER  4u

/* PushField kind IDs matching crates/garnetxlate/src/metadata.rs */
#define RDNA4X_V4_PF_UNKNOWN             0u
#define RDNA4X_V4_PF_ARG_TABLE_ADDR      1u
#define RDNA4X_V4_PF_SLOT_GUEST_BASE     2u
#define RDNA4X_V4_PF_SLOT_BOUNDS         3u
#define RDNA4X_V4_PF_SLOT_BIND_OFFSET    4u
#define RDNA4X_V4_PF_ZERO_ADDRESS        5u
#define RDNA4X_V4_PF_PRIVATE_ARENA_ADDR  6u
#define RDNA4X_V4_PF_DISPATCH_REGION     7u
#define RDNA4X_V4_PF_STAGE_IN_REGION     8u
#define RDNA4X_V4_PF_TEX_LEVELS          9u
#define RDNA4X_V4_PF_TEX_LEVEL_BASE     10u
#define RDNA4X_V4_PF_TEX_INT_CHANNELS   11u
#define RDNA4X_V4_PF_BICUBIC_TEXELS     12u
#define RDNA4X_V4_PF_CONSTEXPR_SAMPLER  13u
#define RDNA4X_V4_PF_VBUF_STRIDE        14u
#define RDNA4X_V4_PF_VIEWPORT_COUNT     15u
#define RDNA4X_V4_PF_RT_ARRAY_LEN       16u
#define RDNA4X_V4_PF_STENCIL_BIT        17u
#define RDNA4X_V4_PF_ALPHA_TEST_REF     18u
#define RDNA4X_V4_PF_FETCHED_COLOR      19u
#define RDNA4X_V4_PF_INSTANCE_COUNT     20u
#define RDNA4X_V4_PF_STAGE_IN_STRIDE    21u
#define RDNA4X_V4_PF_INDIRECT_RANGE     22u
#define RDNA4X_V4_PF_INDIRECT_SEQUENCE  23u
#define RDNA4X_V4_PF_INDIRECT_BASE      24u
#define RDNA4X_V4_PF_BASE_VTX_INST      25u
#define RDNA4X_V4_PF_AMP_ID             26u
#define RDNA4X_V4_PF_AMP_LAYER_OFF      27u
#define RDNA4X_V4_PF_AMP_VP_OFF         28u
#define RDNA4X_V4_PF_DEPTH_CLAMP_RANGE  29u
#define RDNA4X_V4_PF_HALF_BLEND_COLOR   30u
#define RDNA4X_V4_PF_TAIL_WORD          31u
#define RDNA4X_V4_PF_RT_SIDECAR_ADDR    32u

/* RADV Rev 1 VK_AMDX_multi_level_acceleration_structure pipeline create flags2 constants. */
#define RDNA4X_VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO 1000470005u
#define RDNA4X_VK_PIPELINE_CREATE_2_RT_ALLOW_MLAS_AMDX               (UINT64_C(1) << 47)
#define RDNA4X_VK_STYPE_PD_MLAS_FEATURES_AMDX                        1000648000u

/* Extended SpecKey kind IDs (0..9 match rdna4x_v4_spec_key_kind_t in garnet_xlate_v4.h). */
#define RDNA4X_V4_SPEC_SAMPLE_COUNT      10u
#define RDNA4X_V4_SPEC_AMP_COUNT         11u
#define RDNA4X_V4_SPEC_SPARSE_TEXTURE    12u
#define RDNA4X_V4_SPEC_TEXTURE_SWIZZLE   13u
#define RDNA4X_V4_SPEC_CONSTANT_LANES    14u
#define RDNA4X_V4_SPEC_SAMPLER_MIN_LEVEL 15u
#define RDNA4X_V4_SPEC_OTHER             16u

typedef struct {
    uint32_t binding;
    uint32_t vk_type;
    uint32_t count;
    uint32_t stage_mask;
    uint32_t source_kind;
    uint32_t slot_stage;
    uint32_t slot_index;
} rdna4x_v4_set0_binding_t;

typedef struct {
    uint32_t set1_binding;
    uint32_t mag_filter;
    uint32_t min_filter;
    uint32_t mipmap_mode;
    uint32_t addr_u;
    uint32_t addr_v;
    uint32_t addr_w;
    uint32_t border_color;
    uint32_t compare_enable;
    uint32_t compare_op;
    uint32_t reduction_mode;
    float max_anisotropy;
    float min_lod;
    float max_lod;
    float mip_lod_bias;
} rdna4x_v4_constexpr_sampler_t;

typedef struct {
    uint32_t id;
    uint32_t kind;
    uint32_t index;
    uint32_t default_val;
} rdna4x_v4_stage_spec_t;

typedef struct {
    uint32_t kind;
    uint32_t slot_stage;
    uint32_t slot_class;
    uint32_t slot_index;
    uint32_t in_arg_table;
    uint32_t offset;
    uint32_t size;
} rdna4x_v4_push_entry_t;

typedef struct {
    uint32_t stage;
    uint32_t vk_stage;
    char entry[128];
    uint32_t required_subgroup_size;
    uint32_t require_full_subgroups;
    uint32_t allow_varying_subgroup_size;
    uint32_t argument_table_size;
    uint32_t has_tail_word;
    uint32_t tail_word;
    uint32_t push_offset;
    uint32_t push_size;
    rdna4x_v4_stage_spec_t spec[RDNA4X_V4_MAX_SPEC];
    uint32_t nspec;
    rdna4x_v4_push_entry_t push[RDNA4X_V4_MAX_PUSH_FIELDS];
    uint32_t npush;
} rdna4x_v4_stage_plan_t;

typedef struct {
    uint32_t binding;
    uint32_t buffer_index;
    uint32_t stride;
    uint32_t per_instance;
    uint32_t dynamic_stride;
} rdna4x_v4_vtx_binding_t;

typedef struct {
    uint32_t location;
    uint32_t binding;
    uint32_t vk_format;
    uint32_t offset;
} rdna4x_v4_vtx_attr_t;

typedef struct {
    uint32_t abi_version;
    uint32_t push_window;
    uint32_t push_range_offset;
    uint32_t push_range_size;
    uint32_t push_stage_mask;
    uint32_t uses_bindless_heap;
    uint32_t binds_kernel_buffers;
    uint32_t private_arena_slot_bytes;
    uint32_t needs_zero_address;
    uint32_t uses_multi_level_rt;
    uint32_t max_rt_levels;
    rdna4x_v4_set0_binding_t set0[RDNA4X_V4_MAX_SET0];
    uint32_t nset0;
    rdna4x_v4_constexpr_sampler_t constexpr_samplers[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    uint32_t nconstexpr;
    rdna4x_v4_stage_plan_t stages[RDNA4X_V4_MAX_STAGES];
    uint32_t nstages;
    rdna4x_v4_vtx_binding_t vtx_bindings[RDNA4X_V4_MAX_VTX_BINDINGS];
    uint32_t nvtx_bindings;
    rdna4x_v4_vtx_attr_t vtx_attrs[RDNA4X_V4_MAX_VTX_ATTRS];
    uint32_t nvtx_attrs;
} rdna4x_v4_bind_plan_t;

/* ---- Strict token-aware minimal JSON reader for ABI v4 bind_plan ---- */

typedef struct {
    const char *p;
    const char *end;
} rdna4x_v4_jcur_t;

static inline void rdna4x_v4_jws(rdna4x_v4_jcur_t *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r'))
        c->p++;
}

static inline int rdna4x_v4_jch(rdna4x_v4_jcur_t *c, char ch) {
    rdna4x_v4_jws(c);
    if (c->p < c->end && *c->p == ch) {
        c->p++;
        return 1;
    }
    return 0;
}

static inline int rdna4x_v4_jstr(rdna4x_v4_jcur_t *c, char *out, size_t cap) {
    rdna4x_v4_jws(c);
    if (c->p >= c->end || *c->p != '"') return 0;
    c->p++;
    size_t n = 0;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && cap) out[n < cap ? n : cap - 1u] = 0;
            return 1;
        }
        if (ch == '\\') {
            if (c->p >= c->end) return 0;
            char esc = *c->p++;
            switch (esc) {
            case '"': ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '/': ch = '/'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'u':
                if (c->end - c->p < 4) return 0;
                c->p += 4;
                ch = '?';
                break;
            default: return 0;
            }
        }
        if (out && n + 1u < cap) out[n] = ch;
        n++;
    }
    return 0;
}

static inline int rdna4x_v4_ju32(rdna4x_v4_jcur_t *c, uint32_t *out) {
    rdna4x_v4_jws(c);
    if (c->p >= c->end) return 0;
    if (*c->p == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        if (out) *out = 1u;
        return 1;
    }
    if (*c->p == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        if (out) *out = 0u;
        return 1;
    }
    if (*c->p == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        if (out) *out = 0u;
        return 1;
    }
    if (!isdigit((unsigned char)*c->p)) return 0;
    uint64_t v = 0;
    while (c->p < c->end && isdigit((unsigned char)*c->p)) {
        v = v * 10u + (uint64_t)(*c->p - '0');
        if (v > UINT32_MAX) return 0;
        c->p++;
    }
    if (out) *out = (uint32_t)v;
    return 1;
}

static inline int rdna4x_v4_jf32(rdna4x_v4_jcur_t *c, float *out) {
    rdna4x_v4_jws(c);
    if (c->p >= c->end) return 0;
    if (*c->p == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        if (out) *out = 0.0f;
        return 1;
    }
    char buf[64];
    size_t n = 0;
    while (c->p < c->end && n + 1u < sizeof buf &&
           (isdigit((unsigned char)*c->p) || *c->p == '-' || *c->p == '+' ||
            *c->p == '.' || *c->p == 'e' || *c->p == 'E')) {
        buf[n++] = *c->p++;
    }
    if (n == 0) return 0;
    buf[n] = 0;
    char *ep = NULL;
    float v = strtof(buf, &ep);
    if (ep != buf + n) return 0;
    if (out) *out = v;
    return 1;
}

static inline int rdna4x_v4_jskip(rdna4x_v4_jcur_t *c, int depth) {
    if (depth > 64) return 0;
    rdna4x_v4_jws(c);
    if (c->p >= c->end) return 0;
    char ch = *c->p;
    if (ch == '"') return rdna4x_v4_jstr(c, NULL, 0);
    if (ch == '{') {
        c->p++;
        if (rdna4x_v4_jch(c, '}')) return 1;
        for (;;) {
            if (!rdna4x_v4_jstr(c, NULL, 0) || !rdna4x_v4_jch(c, ':') ||
                !rdna4x_v4_jskip(c, depth + 1))
                return 0;
            if (rdna4x_v4_jch(c, ',')) continue;
            return rdna4x_v4_jch(c, '}');
        }
    }
    if (ch == '[') {
        c->p++;
        if (rdna4x_v4_jch(c, ']')) return 1;
        for (;;) {
            if (!rdna4x_v4_jskip(c, depth + 1)) return 0;
            if (rdna4x_v4_jch(c, ',')) continue;
            return rdna4x_v4_jch(c, ']');
        }
    }
    if (ch == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) { c->p += 4; return 1; }
    if (ch == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) { c->p += 5; return 1; }
    if (ch == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) { c->p += 4; return 1; }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        if (*c->p == '-') c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return 0;
        while (c->p < c->end && (isdigit((unsigned char)*c->p) || *c->p == '.' ||
               *c->p == 'e' || *c->p == 'E' || *c->p == '+' || *c->p == '-'))
            c->p++;
        return 1;
    }
    return 0;
}

static inline int rdna4x_v4_parse_set0_item(rdna4x_v4_jcur_t *c, rdna4x_v4_set0_binding_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "binding") == 0) { if (!rdna4x_v4_ju32(c, &o->binding)) return 0; }
        else if (strcmp(k, "vk_type") == 0) { if (!rdna4x_v4_ju32(c, &o->vk_type)) return 0; }
        else if (strcmp(k, "count") == 0) { if (!rdna4x_v4_ju32(c, &o->count)) return 0; }
        else if (strcmp(k, "stage_mask") == 0) { if (!rdna4x_v4_ju32(c, &o->stage_mask)) return 0; }
        else if (strcmp(k, "source_kind") == 0) { if (!rdna4x_v4_ju32(c, &o->source_kind)) return 0; }
        else if (strcmp(k, "slot_stage") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_stage)) return 0; }
        else if (strcmp(k, "slot_index") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_index)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_csamp_item(rdna4x_v4_jcur_t *c, rdna4x_v4_constexpr_sampler_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "set1_binding") == 0) { if (!rdna4x_v4_ju32(c, &o->set1_binding)) return 0; }
        else if (strcmp(k, "mag_filter") == 0) { if (!rdna4x_v4_ju32(c, &o->mag_filter)) return 0; }
        else if (strcmp(k, "min_filter") == 0) { if (!rdna4x_v4_ju32(c, &o->min_filter)) return 0; }
        else if (strcmp(k, "mipmap_mode") == 0) { if (!rdna4x_v4_ju32(c, &o->mipmap_mode)) return 0; }
        else if (strcmp(k, "addr_u") == 0) { if (!rdna4x_v4_ju32(c, &o->addr_u)) return 0; }
        else if (strcmp(k, "addr_v") == 0) { if (!rdna4x_v4_ju32(c, &o->addr_v)) return 0; }
        else if (strcmp(k, "addr_w") == 0) { if (!rdna4x_v4_ju32(c, &o->addr_w)) return 0; }
        else if (strcmp(k, "border_color") == 0) { if (!rdna4x_v4_ju32(c, &o->border_color)) return 0; }
        else if (strcmp(k, "compare_enable") == 0) { if (!rdna4x_v4_ju32(c, &o->compare_enable)) return 0; }
        else if (strcmp(k, "compare_op") == 0) { if (!rdna4x_v4_ju32(c, &o->compare_op)) return 0; }
        else if (strcmp(k, "reduction_mode") == 0) { if (!rdna4x_v4_ju32(c, &o->reduction_mode)) return 0; }
        else if (strcmp(k, "max_anisotropy") == 0) { if (!rdna4x_v4_jf32(c, &o->max_anisotropy)) return 0; }
        else if (strcmp(k, "min_lod") == 0) { if (!rdna4x_v4_jf32(c, &o->min_lod)) return 0; }
        else if (strcmp(k, "max_lod") == 0) { if (!rdna4x_v4_jf32(c, &o->max_lod)) return 0; }
        else if (strcmp(k, "mip_lod_bias") == 0) { if (!rdna4x_v4_jf32(c, &o->mip_lod_bias)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_spec_item(rdna4x_v4_jcur_t *c, rdna4x_v4_stage_spec_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "id") == 0) { if (!rdna4x_v4_ju32(c, &o->id)) return 0; }
        else if (strcmp(k, "kind") == 0) { if (!rdna4x_v4_ju32(c, &o->kind)) return 0; }
        else if (strcmp(k, "index") == 0) { if (!rdna4x_v4_ju32(c, &o->index)) return 0; }
        else if (strcmp(k, "default_val") == 0) { if (!rdna4x_v4_ju32(c, &o->default_val)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_push_item(rdna4x_v4_jcur_t *c, rdna4x_v4_push_entry_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "kind") == 0) { if (!rdna4x_v4_ju32(c, &o->kind)) return 0; }
        else if (strcmp(k, "slot_stage") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_stage)) return 0; }
        else if (strcmp(k, "slot_class") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_class)) return 0; }
        else if (strcmp(k, "slot_index") == 0) { if (!rdna4x_v4_ju32(c, &o->slot_index)) return 0; }
        else if (strcmp(k, "in_arg_table") == 0) { if (!rdna4x_v4_ju32(c, &o->in_arg_table)) return 0; }
        else if (strcmp(k, "offset") == 0) { if (!rdna4x_v4_ju32(c, &o->offset)) return 0; }
        else if (strcmp(k, "size") == 0) { if (!rdna4x_v4_ju32(c, &o->size)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_stage_item(rdna4x_v4_jcur_t *c, rdna4x_v4_stage_plan_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "stage") == 0) { if (!rdna4x_v4_ju32(c, &o->stage)) return 0; }
        else if (strcmp(k, "vk_stage") == 0) { if (!rdna4x_v4_ju32(c, &o->vk_stage)) return 0; }
        else if (strcmp(k, "entry") == 0) { if (!rdna4x_v4_jstr(c, o->entry, sizeof o->entry)) return 0; }
        else if (strcmp(k, "required_subgroup_size") == 0) { if (!rdna4x_v4_ju32(c, &o->required_subgroup_size)) return 0; }
        else if (strcmp(k, "require_full_subgroups") == 0) { if (!rdna4x_v4_ju32(c, &o->require_full_subgroups)) return 0; }
        else if (strcmp(k, "allow_varying_subgroup_size") == 0) { if (!rdna4x_v4_ju32(c, &o->allow_varying_subgroup_size)) return 0; }
        else if (strcmp(k, "argument_table_size") == 0) { if (!rdna4x_v4_ju32(c, &o->argument_table_size)) return 0; }
        else if (strcmp(k, "has_tail_word") == 0) { if (!rdna4x_v4_ju32(c, &o->has_tail_word)) return 0; }
        else if (strcmp(k, "tail_word") == 0) { if (!rdna4x_v4_ju32(c, &o->tail_word)) return 0; }
        else if (strcmp(k, "push_offset") == 0) { if (!rdna4x_v4_ju32(c, &o->push_offset)) return 0; }
        else if (strcmp(k, "push_size") == 0) { if (!rdna4x_v4_ju32(c, &o->push_size)) return 0; }
        else if (strcmp(k, "spec") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (o->nspec >= RDNA4X_V4_MAX_SPEC) return 0;
                    if (!rdna4x_v4_parse_spec_item(c, &o->spec[o->nspec++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "push") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (o->npush >= RDNA4X_V4_MAX_PUSH_FIELDS) return 0;
                    if (!rdna4x_v4_parse_push_item(c, &o->push[o->npush++])) return 0;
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

static inline int rdna4x_v4_parse_vb_item(rdna4x_v4_jcur_t *c, rdna4x_v4_vtx_binding_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "binding") == 0) { if (!rdna4x_v4_ju32(c, &o->binding)) return 0; }
        else if (strcmp(k, "buffer_index") == 0) { if (!rdna4x_v4_ju32(c, &o->buffer_index)) return 0; }
        else if (strcmp(k, "stride") == 0) { if (!rdna4x_v4_ju32(c, &o->stride)) return 0; }
        else if (strcmp(k, "per_instance") == 0) { if (!rdna4x_v4_ju32(c, &o->per_instance)) return 0; }
        else if (strcmp(k, "dynamic_stride") == 0) { if (!rdna4x_v4_ju32(c, &o->dynamic_stride)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_va_item(rdna4x_v4_jcur_t *c, rdna4x_v4_vtx_attr_t *o) {
    memset(o, 0, sizeof *o);
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "location") == 0) { if (!rdna4x_v4_ju32(c, &o->location)) return 0; }
        else if (strcmp(k, "binding") == 0) { if (!rdna4x_v4_ju32(c, &o->binding)) return 0; }
        else if (strcmp(k, "vk_format") == 0) { if (!rdna4x_v4_ju32(c, &o->vk_format)) return 0; }
        else if (strcmp(k, "offset") == 0) { if (!rdna4x_v4_ju32(c, &o->offset)) return 0; }
        else if (!rdna4x_v4_jskip(c, 0)) return 0;
        if (rdna4x_v4_jch(c, ',')) continue;
        return rdna4x_v4_jch(c, '}');
    }
}

static inline int rdna4x_v4_parse_bind_plan_obj(rdna4x_v4_jcur_t *c, rdna4x_v4_bind_plan_t *out) {
    if (!rdna4x_v4_jch(c, '{')) return 0;
    if (rdna4x_v4_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4x_v4_jstr(c, k, sizeof k) || !rdna4x_v4_jch(c, ':')) return 0;
        if (strcmp(k, "push_window") == 0) { if (!rdna4x_v4_ju32(c, &out->push_window)) return 0; }
        else if (strcmp(k, "push_range_offset") == 0) { if (!rdna4x_v4_ju32(c, &out->push_range_offset)) return 0; }
        else if (strcmp(k, "push_range_size") == 0) { if (!rdna4x_v4_ju32(c, &out->push_range_size)) return 0; }
        else if (strcmp(k, "push_stage_mask") == 0) { if (!rdna4x_v4_ju32(c, &out->push_stage_mask)) return 0; }
        else if (strcmp(k, "uses_bindless_heap") == 0) { if (!rdna4x_v4_ju32(c, &out->uses_bindless_heap)) return 0; }
        else if (strcmp(k, "binds_kernel_buffers") == 0) { if (!rdna4x_v4_ju32(c, &out->binds_kernel_buffers)) return 0; }
        else if (strcmp(k, "private_arena_slot_bytes") == 0) { if (!rdna4x_v4_ju32(c, &out->private_arena_slot_bytes)) return 0; }
        else if (strcmp(k, "needs_zero_address") == 0) { if (!rdna4x_v4_ju32(c, &out->needs_zero_address)) return 0; }
        else if (strcmp(k, "uses_multi_level_rt") == 0) { if (!rdna4x_v4_ju32(c, &out->uses_multi_level_rt)) return 0; }
        else if (strcmp(k, "max_rt_levels") == 0) { if (!rdna4x_v4_ju32(c, &out->max_rt_levels)) return 0; }
        else if (strcmp(k, "set0") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nset0 >= RDNA4X_V4_MAX_SET0) return 0;
                    if (!rdna4x_v4_parse_set0_item(c, &out->set0[out->nset0++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "constexpr_samplers") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nconstexpr >= RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS) return 0;
                    if (!rdna4x_v4_parse_csamp_item(c, &out->constexpr_samplers[out->nconstexpr++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "stages") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nstages >= RDNA4X_V4_MAX_STAGES) return 0;
                    if (!rdna4x_v4_parse_stage_item(c, &out->stages[out->nstages++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "vertex_bindings") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nvtx_bindings >= RDNA4X_V4_MAX_VTX_BINDINGS) return 0;
                    if (!rdna4x_v4_parse_vb_item(c, &out->vtx_bindings[out->nvtx_bindings++])) return 0;
                    if (rdna4x_v4_jch(c, ',')) continue;
                    if (!rdna4x_v4_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "vertex_attributes") == 0) {
            if (!rdna4x_v4_jch(c, '[')) return 0;
            if (!rdna4x_v4_jch(c, ']')) {
                for (;;) {
                    if (out->nvtx_attrs >= RDNA4X_V4_MAX_VTX_ATTRS) return 0;
                    if (!rdna4x_v4_parse_va_item(c, &out->vtx_attrs[out->nvtx_attrs++])) return 0;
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

/* Parse ABI v4 .meta.json into rdna4x_v4_bind_plan_t. Fails closed on ABI != 4 or missing bind_plan. */
static inline int rdna4x_v4_bind_plan_parse(
    const char *json, size_t len,
    rdna4x_v4_bind_plan_t *out,
    char *err, size_t errn)
{
    if (err && errn) err[0] = 0;
    if (!json || len < 2u || !out) {
        if (err && errn) snprintf(err, errn, "empty ABI v4 metadata JSON");
        return -1;
    }
    memset(out, 0, sizeof *out);
    rdna4x_v4_jcur_t cur = { json, json + len };
    if (!rdna4x_v4_jch(&cur, '{')) {
        if (err && errn) snprintf(err, errn, "ABI v4 metadata is not a JSON object");
        return -1;
    }
    int sawPlan = 0;
    if (!rdna4x_v4_jch(&cur, '}')) {
        char key[64];
        for (;;) {
            if (!rdna4x_v4_jstr(&cur, key, sizeof key) || !rdna4x_v4_jch(&cur, ':')) {
                if (err && errn) snprintf(err, errn, "malformed ABI v4 metadata JSON");
                return -1;
            }
            if (strcmp(key, "abi_version") == 0) {
                if (!rdna4x_v4_ju32(&cur, &out->abi_version)) {
                    if (err && errn) snprintf(err, errn, "invalid abi_version in v4 metadata");
                    return -1;
                }
            } else if (strcmp(key, "bind_plan") == 0) {
                if (!rdna4x_v4_parse_bind_plan_obj(&cur, out)) {
                    if (err && errn) snprintf(err, errn, "invalid bind_plan in v4 metadata");
                    return -1;
                }
                sawPlan = 1;
            } else if (!rdna4x_v4_jskip(&cur, 0)) {
                if (err && errn) snprintf(err, errn, "malformed field '%s' in v4 metadata", key);
                return -1;
            }
            if (rdna4x_v4_jch(&cur, ',')) continue;
            if (!rdna4x_v4_jch(&cur, '}')) {
                if (err && errn) snprintf(err, errn, "unterminated ABI v4 metadata JSON");
                return -1;
            }
            break;
        }
    }
    if (out->abi_version != RDNA4X_V4_ABI_VERSION || !sawPlan || out->nstages == 0u) {
        if (err && errn) snprintf(err, errn, "v4 metadata missing bind_plan or bad abi_version=%u", out->abi_version);
        return -1;
    }
    if (out->push_window == 0u || out->push_window > RDNA4X_V4_MAX_PUSH_BYTES) {
        if (err && errn) snprintf(err, errn, "v4 push_window %u out of range", out->push_window);
        return -1;
    }
    return 0;
}

/* Returns 1 if json is a valid ABI v4 metadata object (or WMMA matmul2d metadata when allowWmma != 0).
 * Rejects legacy ABI v3 metadata and malformed JSON cleanly as a cache miss. */
static inline int rdna4x_v4_meta_is_compatible(const char *json, size_t len, int allowWmma)
{
    if (!json || len < 2u) return 0;
    rdna4x_v4_bind_plan_t plan;
    if (rdna4x_v4_bind_plan_parse(json, len, &plan, NULL, 0) == 0) return 1;
    if (!allowWmma) return 0;
    rdna4x_v4_jcur_t cur = { json, json + len };
    if (!rdna4x_v4_jch(&cur, '{')) return 0;
    int sawWmma = 0, sawTm = 0;
    if (!rdna4x_v4_jch(&cur, '}')) {
        char key[64];
        for (;;) {
            if (!rdna4x_v4_jstr(&cur, key, sizeof key) || !rdna4x_v4_jch(&cur, ':')) return 0;
            if (strcmp(key, "wmma") == 0) sawWmma = 1;
            else if (strcmp(key, "tensor_matrix") == 0) sawTm = 1;
            if (!rdna4x_v4_jskip(&cur, 0)) return 0;
            if (rdna4x_v4_jch(&cur, ',')) continue;
            if (!rdna4x_v4_jch(&cur, '}')) return 0;
            break;
        }
    }
    return (sawWmma && sawTm) ? 1 : 0;
}

static inline const rdna4x_v4_stage_plan_t *rdna4x_v4_find_stage(
    const rdna4x_v4_bind_plan_t *plan, uint32_t stage)
{
    if (!plan) return NULL;
    for (uint32_t i = 0; i < plan->nstages; i++) {
        if (plan->stages[i].stage == stage) return &plan->stages[i];
    }
    return NULL;
}

/* ---- DispatchRegion packing (matches crates/metal2vulkan/src/lower/dispatch.rs) ---- */

static inline int rdna4x_v4_pack_dispatch_region(
    uint8_t out[32],
    const uint32_t firstGroup[3],
    const uint32_t local[3],
    const uint32_t gridThreads[3],
    uint32_t flags)
{
    if (!out || !local || !local[0] || !local[1] || !local[2]) return -1;
    if (local[0] > 1024u || local[1] > 1024u || local[2] > 1024u) return -1;
    uint32_t w[8];
    w[0] = firstGroup ? firstGroup[0] : 0u;
    w[1] = firstGroup ? firstGroup[1] : 0u;
    w[2] = firstGroup ? firstGroup[2] : 0u;
    w[3] = (local[0] - 1u) | ((local[1] - 1u) << 10) | ((local[2] - 1u) << 20);
    w[4] = gridThreads ? gridThreads[0] : 0u;
    w[5] = gridThreads ? gridThreads[1] : 0u;
    w[6] = gridThreads ? gridThreads[2] : 0u;
    w[7] = flags;
    memcpy(out, w, sizeof w);
    return 0;
}

/* ---- Stage PushConstant + ArgumentTable spill packer ---- */

typedef struct {
    uint64_t buf_gpu_addr[31];     /* Allocation base BDA (0 if unbound) */
    uint64_t buf_bind_offset[31];  /* Metal bind offset into buffer */
    uint64_t buf_length[31];       /* Full logical MTLBuffer length */
    uint32_t buf_desc_residual[31];/* Residual byte offset for bound Set-0 views */
    uint64_t tex_res_id[128];      /* Set-1 Bindless gpuResourceID (0 if nil) */
    uint32_t tex_levels[128];
    uint32_t tex_level_base[128];
    uint32_t tex_int_channels[128];
    uint32_t tex_bicubic[128];
    uint64_t samp_res_id[16];      /* Set-1 Bindless sampler gpuResourceID */
    uint32_t constexpr_samp_idx[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    uint32_t vbuf_stride[31];
    uint32_t as_instance_count[31];
    uint64_t rt_sidecar_bda[31];
    uint32_t rt_sidecar_curve_off[31];
    uint32_t rt_sidecar_motion_off[31];
    uint32_t fetched_color[8];
    uint64_t zero_addr;            /* 16-byte aligned immutable zero BDA */
    uint64_t private_arena_addr;   /* 16-byte aligned PrivateArena scratch BDA */
    uint64_t arg_table_addr;       /* 16-byte aligned ArgumentTable spill BDA */
    uint8_t dispatch_region[32];
    uint8_t stage_in_region[32];
    uint32_t viewport_count;
    uint32_t rt_array_len;
    uint32_t stencil_bit;
    uint32_t alpha_ref_bits;
    uint32_t base_vertex;
    uint32_t base_instance;
    uint32_t amp_id;
    uint32_t amp_layer_off;
    uint32_t amp_vp_off;
    uint64_t indirect_range_addr;
    uint32_t indirect_seq;
    uint32_t indirect_base;
    float depth_clamp[2];
    float blend_color[4];
} rdna4x_v4_stage_inputs_t;

static inline int rdna4x_v4_write_field_bytes(
    uint8_t *pushBuf, size_t pushCap,
    uint8_t *argBuf, size_t argCap,
    uint32_t inArgTable, uint32_t offset, uint32_t size,
    const void *src)
{
    uint8_t *dst = inArgTable ? argBuf : pushBuf;
    const size_t cap = inArgTable ? argCap : pushCap;
    if (!dst || (size_t)offset > cap || (size_t)size > cap - (size_t)offset) return -1;
    memcpy(dst + offset, src, size);
    return 0;
}

/* Pack all push fields (and optional ArgumentTable spill buffer) for one stage.
 * Callers may pack Vertex and Fragment sequentially into the same pushBuf[256]. */
static inline int rdna4x_v4_pack_stage_push(
    const rdna4x_v4_stage_plan_t *sp,
    const rdna4x_v4_stage_inputs_t *in,
    uint8_t *pushBuf, size_t pushCap,
    uint8_t *argBuf, size_t argCap)
{
    if (!sp || !in || !pushBuf || pushCap > RDNA4X_V4_MAX_PUSH_BYTES) return -1;
    if (sp->argument_table_size > 0u) {
        if (!argBuf || argCap < (size_t)sp->argument_table_size || in->arg_table_addr == 0ull)
            return -1;
        memset(argBuf, 0, sp->argument_table_size);
    }
    for (uint32_t i = 0; i < sp->npush; i++) {
        const rdna4x_v4_push_entry_t *f = &sp->push[i];
        uint8_t tmp[32];
        memset(tmp, 0, sizeof tmp);
        if (f->size == 0u || f->size > sizeof tmp) return -1;

        switch (f->kind) {
        case RDNA4X_V4_PF_ARG_TABLE_ADDR:
            if (in->arg_table_addr == 0ull || f->size != 8u) return -1;
            memcpy(tmp, &in->arg_table_addr, 8u);
            break;
        case RDNA4X_V4_PF_SLOT_GUEST_BASE: {
            uint64_t val = 0ull;
            if (f->slot_class == RDNA4X_V4_SLOT_BUFFER) {
                if (f->slot_index < 31u && in->buf_gpu_addr[f->slot_index] != 0ull) {
                    const uint64_t addr = in->buf_gpu_addr[f->slot_index] + in->buf_bind_offset[f->slot_index];
                    if (!rdna4x_v4_slot_guest_base(addr, &val)) return -1;
                } else if (in->zero_addr != 0ull) {
                    if (!rdna4x_v4_slot_guest_base(in->zero_addr, &val)) return -1;
                }
            } else if (f->slot_class == RDNA4X_V4_SLOT_TEXTURE) {
                if (f->slot_index < 128u) val = in->tex_res_id[f->slot_index];
            } else if (f->slot_class == RDNA4X_V4_SLOT_SAMPLER) {
                if (f->slot_index < 16u) val = in->samp_res_id[f->slot_index];
            }
            if (f->size != 8u) return -1;
            memcpy(tmp, &val, 8u);
            break;
        }
        case RDNA4X_V4_PF_SLOT_BOUNDS: {
            uint32_t b[2] = { 0u, 0u };
            if (f->slot_class == RDNA4X_V4_SLOT_BUFFER && f->slot_index < 31u &&
                in->buf_gpu_addr[f->slot_index] != 0ull) {
                const uint64_t off = in->buf_bind_offset[f->slot_index];
                const uint64_t len = in->buf_length[f->slot_index];
                /* Clamp to UINT32_MAX - 1 so TailWord all-ones sentinel is never triggered. */
                const uint64_t cap = (uint64_t)UINT32_MAX - 1ull;
                b[0] = (uint32_t)(off > cap ? cap : off);
                b[1] = (uint32_t)(len > cap ? cap : len);
            }
            if (f->size != 8u) return -1;
            memcpy(tmp, b, 8u);
            break;
        }
        case RDNA4X_V4_PF_SLOT_BIND_OFFSET: {
            uint32_t v = (f->slot_index < 31u) ? in->buf_desc_residual[f->slot_index] : 0u;
            if (f->size != 4u) return -1;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_ZERO_ADDRESS:
            if (in->zero_addr == 0ull || (in->zero_addr & 15ull) != 0ull || f->size != 8u) return -1;
            memcpy(tmp, &in->zero_addr, 8u);
            break;
        case RDNA4X_V4_PF_PRIVATE_ARENA_ADDR:
            if (in->private_arena_addr == 0ull || (in->private_arena_addr & 15ull) != 0ull || f->size != 8u)
                return -1;
            memcpy(tmp, &in->private_arena_addr, 8u);
            break;
        case RDNA4X_V4_PF_DISPATCH_REGION:
            if (f->size != 32u) return -1;
            memcpy(tmp, in->dispatch_region, 32u);
            break;
        case RDNA4X_V4_PF_STAGE_IN_REGION:
            if (f->size != 32u) return -1;
            memcpy(tmp, in->stage_in_region, 32u);
            break;
        case RDNA4X_V4_PF_TEX_LEVELS: {
            uint32_t v = (f->slot_index < 128u) ? in->tex_levels[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_TEX_LEVEL_BASE: {
            uint32_t v = (f->slot_index < 128u) ? in->tex_level_base[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_TEX_INT_CHANNELS: {
            uint32_t v = (f->slot_index < 128u) ? in->tex_int_channels[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_BICUBIC_TEXELS: {
            uint32_t v = (f->slot_index < 128u) ? in->tex_bicubic[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_CONSTEXPR_SAMPLER: {
            uint32_t v = (f->slot_index < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS)
                ? in->constexpr_samp_idx[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_VBUF_STRIDE:
        case RDNA4X_V4_PF_STAGE_IN_STRIDE: {
            uint32_t v = (f->slot_index < 31u) ? in->vbuf_stride[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_VIEWPORT_COUNT: {
            uint32_t v = in->viewport_count ? in->viewport_count : 1u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_RT_ARRAY_LEN: {
            uint32_t v = in->rt_array_len ? in->rt_array_len : 1u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_STENCIL_BIT:
            memcpy(tmp, &in->stencil_bit, 4u);
            break;
        case RDNA4X_V4_PF_ALPHA_TEST_REF:
            memcpy(tmp, &in->alpha_ref_bits, 4u);
            break;
        case RDNA4X_V4_PF_FETCHED_COLOR: {
            uint32_t v = (f->slot_index < 8u) ? in->fetched_color[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_INSTANCE_COUNT: {
            uint32_t v = (f->slot_index < 31u) ? in->as_instance_count[f->slot_index] : 0u;
            memcpy(tmp, &v, 4u);
            break;
        }
        case RDNA4X_V4_PF_INDIRECT_RANGE:
            memcpy(tmp, &in->indirect_range_addr, 8u);
            break;
        case RDNA4X_V4_PF_INDIRECT_SEQUENCE:
            memcpy(tmp, &in->indirect_seq, 4u);
            break;
        case RDNA4X_V4_PF_INDIRECT_BASE:
            memcpy(tmp, &in->indirect_base, 4u);
            break;
        case RDNA4X_V4_PF_BASE_VTX_INST: {
            uint32_t b[2] = { in->base_vertex, in->base_instance };
            memcpy(tmp, b, 8u);
            break;
        }
        case RDNA4X_V4_PF_AMP_ID:
            memcpy(tmp, &in->amp_id, 4u);
            break;
        case RDNA4X_V4_PF_AMP_LAYER_OFF:
            memcpy(tmp, &in->amp_layer_off, 4u);
            break;
        case RDNA4X_V4_PF_AMP_VP_OFF:
            memcpy(tmp, &in->amp_vp_off, 4u);
            break;
        case RDNA4X_V4_PF_DEPTH_CLAMP_RANGE:
            memcpy(tmp, in->depth_clamp, 8u);
            break;
        case RDNA4X_V4_PF_HALF_BLEND_COLOR:
            memcpy(tmp, in->blend_color, 16u);
            break;
        case RDNA4X_V4_PF_TAIL_WORD: {
            uint32_t z = 0u;
            memcpy(tmp, &z, 4u);
            break;
        }
        case RDNA4X_V4_PF_RT_SIDECAR_ADDR: {
            const uint64_t bda = (f->slot_index < 31u) ? in->rt_sidecar_bda[f->slot_index] : 0ull;
            if (f->size == 16u) {
                uint32_t w[4];
                w[0] = (uint32_t)(bda & 0xffffffffull);
                w[1] = (uint32_t)(bda >> 32);
                w[2] = (f->slot_index < 31u) ? in->rt_sidecar_curve_off[f->slot_index] : 0u;
                w[3] = (f->slot_index < 31u) ? in->rt_sidecar_motion_off[f->slot_index] : 0u;
                memcpy(tmp, w, 16u);
            } else if (f->size == 8u) {
                memcpy(tmp, &bda, 8u);
            } else {
                return -1;
            }
            break;
        }
        default:
            return -1;
        }
        if (rdna4x_v4_write_field_bytes(pushBuf, pushCap, argBuf, argCap,
                                        f->in_arg_table, f->offset, f->size, tmp) != 0)
            return -1;
    }
    /* Mandatory TailWord zeroing: non-zero tail nulls every other pushed field in shader entry. */
    if (sp->has_tail_word) {
        uint32_t zeroWord = 0u;
        if (rdna4x_v4_write_field_bytes(pushBuf, pushCap, argBuf, argCap,
                                        0u, sp->tail_word, 4u, &zeroWord) != 0)
            return -1;
    }
    return 0;
}

/* ---- Dynamic VkSpecializationInfo builder (supports DeepThreadgroup > 64 + all SpecKeys) ---- */

typedef struct {
    uint32_t local_xyz[3];
    uint32_t deep_threshold; /* 0 -> RDNA4X_V4_DEEP_TG_THRESHOLD (64) */
    int multi_region;
    const uint32_t *tg_lengths;
    size_t tg_length_count;
    uint32_t sample_count;
    uint32_t amp_count;
} rdna4x_v4_spec_ctx_t;

static inline int rdna4x_v4_build_vk_spec(
    const rdna4x_v4_stage_plan_t *sp,
    const rdna4x_v4_spec_ctx_t *ctx,
    VkSpecializationMapEntry entries[RDNA4X_V4_MAX_SPEC],
    uint32_t values[RDNA4X_V4_MAX_SPEC],
    VkSpecializationInfo *outInfo)
{
    if (!sp || !ctx || !entries || !values || !outInfo) return -1;
    memset(outInfo, 0, sizeof *outInfo);
    if (sp->nspec == 0u) return 0;
    const uint32_t lx = ctx->local_xyz[0] ? ctx->local_xyz[0] : 1u;
    const uint32_t ly = ctx->local_xyz[1] ? ctx->local_xyz[1] : 1u;
    const uint32_t lz = ctx->local_xyz[2] ? ctx->local_xyz[2] : 1u;
    const uint64_t flat64 = (uint64_t)lx * (uint64_t)ly * (uint64_t)lz;
    if (flat64 == 0ull || flat64 > UINT32_MAX) return -1;
    const uint32_t flat = (uint32_t)flat64;
    const uint32_t thresh = ctx->deep_threshold ? ctx->deep_threshold : RDNA4X_V4_DEEP_TG_THRESHOLD;
    /* DeepThreadgroup tracks Z depth > threshold (matches metal2vulkan lower::dispatch::threadgroup_constants). */
    const uint32_t deep = (lz > thresh) ? 1u : 0u;

    for (uint32_t i = 0; i < sp->nspec; i++) {
        const rdna4x_v4_stage_spec_t *s = &sp->spec[i];
        uint32_t val = s->default_val;
        switch (s->kind) {
        case RDNA4X_V4_SPEC_LOCAL_SIZE_X:      val = lx; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Y:      val = ly; break;
        case RDNA4X_V4_SPEC_LOCAL_SIZE_Z:      val = lz; break;
        case RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE:   val = flat; break;
        case RDNA4X_V4_SPEC_DEEP_THREADGROUP:  val = deep; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_X:  val = deep ? flat : lx; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y:  val = deep ? 1u : ly; break;
        case RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z:  val = deep ? 1u : lz; break;
        case RDNA4X_V4_SPEC_MULTI_REGION:      val = ctx->multi_region ? 1u : 0u; break;
        case RDNA4X_V4_SPEC_TG_LENGTH:
            val = (ctx->tg_lengths && (size_t)s->index < ctx->tg_length_count)
                ? ctx->tg_lengths[s->index] : s->default_val;
            break;
        case RDNA4X_V4_SPEC_SAMPLE_COUNT:
            val = ctx->sample_count ? ctx->sample_count : s->default_val;
            break;
        case RDNA4X_V4_SPEC_AMP_COUNT:
            val = ctx->amp_count ? ctx->amp_count : s->default_val;
            break;
        default:
            val = s->default_val;
            break;
        }
        values[i] = val;
        entries[i].constantID = s->id;
        entries[i].offset = i * (uint32_t)sizeof(uint32_t);
        entries[i].size = (uint32_t)sizeof(uint32_t);
    }
    outInfo->mapEntryCount = sp->nspec;
    outInfo->pMapEntries = entries;
    outInfo->dataSize = (size_t)sp->nspec * sizeof(uint32_t);
    outInfo->pData = values;
    return 0;
}

/* ---- Set-1 Bindless Heap Descriptor Set Layout & O(1) Slot Allocator ---- */

typedef struct {
    uint32_t sampled_images;
    uint32_t storage_images;
    uint32_t samplers_per_array;
    uint32_t uniform_texel_bufs;
    uint32_t storage_texel_bufs;
} rdna4x_v4_heap_caps_t;

static inline rdna4x_v4_heap_caps_t rdna4x_v4_clamp_heap_caps(
    uint32_t maxSampledUAB,
    uint32_t maxStorageUAB,
    uint32_t maxSamplersUAB,
    uint32_t maxUniformTexelUAB,
    uint32_t maxStorageTexelUAB)
{
    rdna4x_v4_heap_caps_t c;
    c.sampled_images = (maxSampledUAB && maxSampledUAB < 65536u) ? maxSampledUAB : 65536u;
    c.storage_images = (maxStorageUAB && maxStorageUAB < 65536u) ? maxStorageUAB : 65536u;
    /* 3 sampler arrays (bindings 2, 3, 4) share maxDescriptorSetUpdateAfterBindSamplers. */
    uint32_t perSamp = 4000u;
    if (maxSamplersUAB && maxSamplersUAB / 3u < perSamp) perSamp = maxSamplersUAB / 3u;
    if (perSamp < 16u) perSamp = 16u;
    c.samplers_per_array = perSamp;
    c.uniform_texel_bufs = (maxUniformTexelUAB && maxUniformTexelUAB < 65536u) ? maxUniformTexelUAB : 65536u;
    c.storage_texel_bufs = (maxStorageTexelUAB && maxStorageTexelUAB < 65536u) ? maxStorageTexelUAB : 65536u;
    return c;
}

static inline void rdna4x_v4_heap_layout_bindings(
    const rdna4x_v4_heap_caps_t *caps,
    VkDescriptorSetLayoutBinding outBindings[RDNA4X_V4_HEAP_BINDING_COUNT],
    VkDescriptorBindingFlags outFlags[RDNA4X_V4_HEAP_BINDING_COUNT])
{
    const VkDescriptorType types[RDNA4X_V4_HEAP_BINDING_COUNT] = {
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_SAMPLER,
        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
        VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    };
    const uint32_t counts[RDNA4X_V4_HEAP_BINDING_COUNT] = {
        caps->sampled_images,
        caps->storage_images,
        caps->samplers_per_array,
        caps->samplers_per_array,
        caps->samplers_per_array,
        caps->uniform_texel_bufs,
        caps->storage_texel_bufs,
    };
    const VkDescriptorBindingFlags fl =
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    for (uint32_t i = 0; i < RDNA4X_V4_HEAP_BINDING_COUNT; i++) {
        memset(&outBindings[i], 0, sizeof outBindings[i]);
        outBindings[i].binding = i;
        outBindings[i].descriptorType = types[i];
        outBindings[i].descriptorCount = counts[i];
        outBindings[i].stageFlags = VK_SHADER_STAGE_ALL;
        outFlags[i] = fl;
    }
}

/* Simple O(1) index allocator for Set-1 Bindless slots (index 0 is always reserved for null/default). */
typedef struct {
    uint32_t next;
    uint32_t limit;
    uint32_t *free_list;
    uint32_t free_count;
    uint32_t free_cap;
} rdna4x_v4_slot_alloc_t;

static inline int rdna4x_v4_slot_alloc_init(rdna4x_v4_slot_alloc_t *a, uint32_t limit) {
    if (!a || limit < 2u) return -1;
    memset(a, 0, sizeof *a);
    a->next = 1u;
    a->limit = limit;
    return 0;
}

static inline void rdna4x_v4_slot_alloc_destroy(rdna4x_v4_slot_alloc_t *a) {
    if (!a) return;
    free(a->free_list);
    memset(a, 0, sizeof *a);
}

static inline uint32_t rdna4x_v4_slot_alloc_take(rdna4x_v4_slot_alloc_t *a) {
    if (!a) return 0u;
    if (a->free_count > 0u) return a->free_list[--a->free_count];
    if (a->next < a->limit) return a->next++;
    return 0u;
}

static inline void rdna4x_v4_slot_alloc_give(rdna4x_v4_slot_alloc_t *a, uint32_t idx) {
    if (!a || idx == 0u || idx >= a->limit) return;
    if (a->free_count == a->free_cap) {
        uint32_t ncap = a->free_cap ? a->free_cap * 2u : 64u;
        if (ncap > a->limit) ncap = a->limit;
        if (ncap <= a->free_cap) return;
        uint32_t *nf = (uint32_t *)realloc(a->free_list, (size_t)ncap * sizeof(uint32_t));
        if (!nf) return;
        a->free_list = nf;
        a->free_cap = ncap;
    }
    a->free_list[a->free_count++] = idx;
}

static inline VkSamplerCreateInfo rdna4x_v4_constexpr_sampler_ci(
    const rdna4x_v4_constexpr_sampler_t *cs,
    VkSamplerReductionModeCreateInfo *outRed)
{
    VkSamplerCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    ci.magFilter = (VkFilter)cs->mag_filter;
    ci.minFilter = (VkFilter)cs->min_filter;
    ci.mipmapMode = (VkSamplerMipmapMode)cs->mipmap_mode;
    ci.addressModeU = (VkSamplerAddressMode)cs->addr_u;
    ci.addressModeV = (VkSamplerAddressMode)cs->addr_v;
    ci.addressModeW = (VkSamplerAddressMode)cs->addr_w;
    ci.mipLodBias = cs->mip_lod_bias;
    ci.anisotropyEnable = cs->max_anisotropy > 1.0f ? VK_TRUE : VK_FALSE;
    ci.maxAnisotropy = cs->max_anisotropy > 1.0f ? cs->max_anisotropy : 1.0f;
    ci.compareEnable = cs->compare_enable ? VK_TRUE : VK_FALSE;
    ci.compareOp = (VkCompareOp)cs->compare_op;
    ci.minLod = cs->min_lod;
    ci.maxLod = cs->max_lod;
    ci.borderColor = (VkBorderColor)cs->border_color;
    if (outRed && cs->reduction_mode != 0u) {
        memset(outRed, 0, sizeof *outRed);
        outRed->sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO;
        outRed->reductionMode = (VkSamplerReductionMode)cs->reduction_mode;
        ci.pNext = outRed;
    }
    return ci;
}

/* ---- RADV Rev 1 RT-MLAS pipeline create flags2 & Subgroup Size Control helpers ---- */

typedef struct {
    VkStructureType sType;
    const void *pNext;
    uint64_t flags;
} rdna4x_v4_pipeline_flags2_t;

static inline const void *rdna4x_v4_fill_mlas_create_flags2(
    rdna4x_v4_pipeline_flags2_t *out, const void *next, int allowMlas)
{
    if (!out || !allowMlas) return next;
    out->sType = (VkStructureType)RDNA4X_VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO;
    out->pNext = next;
    out->flags = RDNA4X_VK_PIPELINE_CREATE_2_RT_ALLOW_MLAS_AMDX;
    return out;
}

/* Compute VUID-compliant VkPipelineShaderStageCreateInfo subgroup size control settings:
 *  - VUID-02755: ALLOW_VARYING_SUBGROUP_SIZE_BIT is never combined with requiredSubgroupSize.
 *  - VUID-02756: requiredSubgroupSize is only chained when subgroupSizeControl is enabled and
 *                minSg <= reqSg <= maxSg.
 *  - VUID-02758: REQUIRE_FULL_SUBGROUPS_BIT is only set when computeFullSubgroups is enabled and
 *                local[0] is a non-zero multiple of requiredSubgroupSize. */
static inline void rdna4x_v4_compute_subgroup_config(
    uint32_t reqSg,
    int reqFull,
    int allowVarying,
    int hasSgControl,
    int hasFullSg,
    uint32_t minSg,
    uint32_t maxSg,
    const uint32_t local[3],
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo *outSgCi,
    VkPipelineShaderStageCreateFlags *outFlags,
    int *outChainSg)
{
    if (outSgCi) memset(outSgCi, 0, sizeof *outSgCi);
    if (outFlags) *outFlags = 0u;
    if (outChainSg) *outChainSg = 0;
    if (!hasSgControl) return;
    if (reqSg != 0u && minSg != 0u && reqSg >= minSg && reqSg <= maxSg) {
        if (outSgCi) {
            outSgCi->sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO;
            outSgCi->pNext = NULL;
            outSgCi->requiredSubgroupSize = reqSg;
        }
        if (outChainSg) *outChainSg = 1;
        if (reqFull && hasFullSg && local && local[0] > 0u && (local[0] % reqSg) == 0u) {
            if (outFlags) *outFlags |= VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
        }
    } else if (allowVarying) {
        if (outFlags) *outFlags |= VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT;
    }
}

#endif /* GARNET_XLATE_V4_BIND_H */
