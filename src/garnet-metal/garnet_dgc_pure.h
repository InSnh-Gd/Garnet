// Pure eligibility, token layout, and scratch sizing logic for VK_EXT_device_generated_commands ICB execution.
#ifndef GARNET_DGC_PURE_H
#define GARNET_DGC_PURE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define GARNET_DGC_MAX_IES_PIPELINES       4096u
#define GARNET_DGC_MAX_SEQUENCES_DEFAULT   1048576u
#define GARNET_DGC_MAX_TOKEN_STRIDE_DEFAULT 2048u
#define GARNET_DGC_TOKEN_ALIGN             4u
#define GARNET_DGC_BDA_ALIGN               8u
#define GARNET_DGC_MIN_PREPROCESS_ALIGN    256u

#define GARNET_DGC_EXECUTION_SET_SIZE      4u
#define GARNET_DGC_DISPATCH_CMD_SIZE       12u
#define GARNET_DGC_DRAW_CMD_SIZE           16u
#define GARNET_DGC_DRAW_INDEXED_CMD_SIZE   20u
#define GARNET_DGC_DRAW_MESH_CMD_SIZE      12u
#define GARNET_DGC_INDEX_BUFFER_CMD_SIZE   16u

typedef enum {
    GARNET_DGC_ELIGIBLE = 0,
    GARNET_DGC_REJECT_DISABLED = 1,
    GARNET_DGC_REJECT_KILL_SWITCH = 2,
    GARNET_DGC_REJECT_NO_COMPUTE_IES = 3,
    GARNET_DGC_REJECT_BARRIER = 4,
    GARNET_DGC_REJECT_LDS_LIMIT = 5,
    GARNET_DGC_REJECT_PIPELINE_LIMIT = 6,
    GARNET_DGC_REJECT_SEQUENCE_LIMIT = 7,
    GARNET_DGC_REJECT_FRAMEBUFFER_FETCH = 8,
    GARNET_DGC_REJECT_TESSELLATION = 9,
    GARNET_DGC_REJECT_ORDERED_MULTI_PSO = 10,
    GARNET_DGC_REJECT_UNSUPPORTED_CMD = 11,
} garnet_dgc_reason_t;

typedef enum {
    GARNET_DGC_DRAW_DIRECT = 0,
    GARNET_DGC_DRAW_INDEXED = 1,
    GARNET_DGC_DRAW_MESH_TASKS = 2,
} garnet_dgc_render_draw_kind_t;

typedef struct {
    int dgc_on;
    int compute_ies_on;
    int kill_switch;
    int has_barrier;
    uint32_t dynamic_lds_bytes;
    uint32_t max_lds_bytes;
    uint32_t unique_pipelines;
    uint32_t max_ies_pipelines;
    uint32_t max_sequences;
    uint32_t device_max_sequences;
} garnet_dgc_compute_input_t;

typedef struct {
    int dgc_on;
    int kill_switch;
    int has_framebuffer_fetch;
    int has_tessellation;
    int inherit_pipeline_state;
    uint32_t unique_pipelines;
    uint32_t bucket_count;
    int all_opaque_unordered;
    uint32_t max_sequences;
    uint32_t device_max_sequences;
} garnet_dgc_render_input_t;

typedef struct {
    uint32_t token_count;
    int has_ies;
    int has_push_const;
    uint32_t ies_offset;
    uint32_t push_const_offset;
    uint32_t push_const_size;
    uint32_t dispatch_offset;
    uint32_t stride;
} garnet_dgc_compute_layout_t;

typedef struct {
    uint32_t token_count;
    garnet_dgc_render_draw_kind_t draw_kind;
    int has_push_const;
    int has_index_buffer;
    uint32_t push_const_offset;
    uint32_t push_const_size;
    uint32_t index_buffer_offset;
    uint32_t draw_offset;
    uint32_t draw_size;
    uint32_t stride;
} garnet_dgc_render_layout_t;

static inline int garnet_dgc_kill_switch_active(const char *env_no_dgc) {
    if (!env_no_dgc || env_no_dgc[0] == '\0') return 0;
    return strcmp(env_no_dgc, "0") != 0 ? 1 : 0;
}

static inline uint64_t garnet_dgc_align_up(uint64_t val, uint64_t align) {
    if (align == 0u || (align & (align - 1u)) != 0u) return 0u;
    if (val > UINT64_MAX - (align - 1u)) return 0u;
    return (val + (align - 1u)) & ~(align - 1u);
}

static inline garnet_dgc_reason_t garnet_dgc_compute_eligible(const garnet_dgc_compute_input_t *in) {
    if (!in) return GARNET_DGC_REJECT_DISABLED;
    if (in->kill_switch) return GARNET_DGC_REJECT_KILL_SWITCH;
    if (!in->dgc_on) return GARNET_DGC_REJECT_DISABLED;
    if (!in->compute_ies_on) return GARNET_DGC_REJECT_NO_COMPUTE_IES;
    if (in->has_barrier) return GARNET_DGC_REJECT_BARRIER;
    if (in->dynamic_lds_bytes > 0u &&
        (in->max_lds_bytes == 0u || in->dynamic_lds_bytes > in->max_lds_bytes))
        return GARNET_DGC_REJECT_LDS_LIMIT;
    uint32_t cap = in->max_ies_pipelines < GARNET_DGC_MAX_IES_PIPELINES
        ? in->max_ies_pipelines : GARNET_DGC_MAX_IES_PIPELINES;
    if (cap == 0u || in->unique_pipelines == 0u || in->unique_pipelines > cap)
        return GARNET_DGC_REJECT_PIPELINE_LIMIT;
    if (in->max_sequences == 0u || in->device_max_sequences == 0u ||
        in->max_sequences > in->device_max_sequences)
        return GARNET_DGC_REJECT_SEQUENCE_LIMIT;
    return GARNET_DGC_ELIGIBLE;
}

/* Cross-bucket draw reordering is visuals-preserving only with no blending, no stencil writes,
 * depth writes enabled, and strict Less (1) or Greater (4) depth comparison. */
static inline int garnet_dgc_render_is_opaque_unordered(int any_blend_enabled,
                                                        int depth_write_enabled,
                                                        uint32_t depth_compare_fn,
                                                        int stencil_write_enabled) {
    if (any_blend_enabled || stencil_write_enabled || !depth_write_enabled) return 0;
    return (depth_compare_fn == 1u || depth_compare_fn == 4u) ? 1 : 0;
}

static inline garnet_dgc_reason_t garnet_dgc_render_eligible(const garnet_dgc_render_input_t *in) {
    if (!in) return GARNET_DGC_REJECT_DISABLED;
    if (in->kill_switch) return GARNET_DGC_REJECT_KILL_SWITCH;
    if (!in->dgc_on) return GARNET_DGC_REJECT_DISABLED;
    if (in->has_framebuffer_fetch) return GARNET_DGC_REJECT_FRAMEBUFFER_FETCH;
    if (in->has_tessellation) return GARNET_DGC_REJECT_TESSELLATION;
    if (in->unique_pipelines == 0u || in->bucket_count == 0u)
        return GARNET_DGC_REJECT_UNSUPPORTED_CMD;
    int single_pipeline = (in->inherit_pipeline_state != 0) || (in->unique_pipelines == 1u);
    if ((!single_pipeline || in->bucket_count > 1u) && !in->all_opaque_unordered)
        return GARNET_DGC_REJECT_ORDERED_MULTI_PSO;
    if (in->max_sequences == 0u || in->device_max_sequences == 0u ||
        in->max_sequences > in->device_max_sequences)
        return GARNET_DGC_REJECT_SEQUENCE_LIMIT;
    return GARNET_DGC_ELIGIBLE;
}

static inline int garnet_dgc_plan_compute_layout(int use_ies,
                                                 uint32_t push_const_bytes,
                                                 uint32_t max_tokens,
                                                 uint32_t max_stride,
                                                 uint32_t max_token_offset,
                                                 garnet_dgc_compute_layout_t *out) {
    if (!out || (push_const_bytes & 3u) != 0u) return 0;
    garnet_dgc_compute_layout_t l;
    memset(&l, 0, sizeof l);
    uint64_t off = 0u;
    uint32_t ntok = 0u;
    uint64_t align = GARNET_DGC_TOKEN_ALIGN;

    if (use_ies) {
        l.has_ies = 1;
        l.ies_offset = (uint32_t)off;
        off += GARNET_DGC_EXECUTION_SET_SIZE;
        ntok++;
    }
    if (push_const_bytes > 0u) {
        uint64_t pc_align = push_const_bytes >= 8u ? GARNET_DGC_BDA_ALIGN : GARNET_DGC_TOKEN_ALIGN;
        if (pc_align > align) align = pc_align;
        off = garnet_dgc_align_up(off, pc_align);
        if (off > max_token_offset) return 0;
        l.has_push_const = 1;
        l.push_const_offset = (uint32_t)off;
        l.push_const_size = push_const_bytes;
        off += push_const_bytes;
        ntok++;
    }
    off = garnet_dgc_align_up(off, GARNET_DGC_TOKEN_ALIGN);
    if (off > max_token_offset) return 0;
    l.dispatch_offset = (uint32_t)off;
    off += GARNET_DGC_DISPATCH_CMD_SIZE;
    ntok++;

    uint64_t stride = garnet_dgc_align_up(off, align);
    if (stride == 0u || stride > max_stride || ntok > max_tokens) return 0;
    l.token_count = ntok;
    l.stride = (uint32_t)stride;
    *out = l;
    return 1;
}

static inline int garnet_dgc_plan_render_layout(garnet_dgc_render_draw_kind_t draw_kind,
                                                int include_index_buffer,
                                                uint32_t push_const_bytes,
                                                uint32_t max_tokens,
                                                uint32_t max_stride,
                                                uint32_t max_token_offset,
                                                garnet_dgc_render_layout_t *out) {
    if (!out || (push_const_bytes & 3u) != 0u) return 0;
    uint32_t draw_size = 0u;
    switch (draw_kind) {
        case GARNET_DGC_DRAW_DIRECT:
            if (include_index_buffer) return 0;
            draw_size = GARNET_DGC_DRAW_CMD_SIZE;
            break;
        case GARNET_DGC_DRAW_INDEXED:
            draw_size = GARNET_DGC_DRAW_INDEXED_CMD_SIZE;
            break;
        case GARNET_DGC_DRAW_MESH_TASKS:
            if (include_index_buffer) return 0;
            draw_size = GARNET_DGC_DRAW_MESH_CMD_SIZE;
            break;
        default:
            return 0;
    }

    garnet_dgc_render_layout_t l;
    memset(&l, 0, sizeof l);
    l.draw_kind = draw_kind;
    l.draw_size = draw_size;

    uint64_t off = 0u;
    uint32_t ntok = 0u;
    uint64_t align = GARNET_DGC_TOKEN_ALIGN;

    if (push_const_bytes > 0u) {
        uint64_t pc_align = push_const_bytes >= 8u ? GARNET_DGC_BDA_ALIGN : GARNET_DGC_TOKEN_ALIGN;
        if (pc_align > align) align = pc_align;
        off = garnet_dgc_align_up(off, pc_align);
        if (off > max_token_offset) return 0;
        l.has_push_const = 1;
        l.push_const_offset = (uint32_t)off;
        l.push_const_size = push_const_bytes;
        off += push_const_bytes;
        ntok++;
    }
    if (include_index_buffer) {
        if (GARNET_DGC_BDA_ALIGN > align) align = GARNET_DGC_BDA_ALIGN;
        off = garnet_dgc_align_up(off, GARNET_DGC_BDA_ALIGN);
        if (off > max_token_offset) return 0;
        l.has_index_buffer = 1;
        l.index_buffer_offset = (uint32_t)off;
        off += GARNET_DGC_INDEX_BUFFER_CMD_SIZE;
        ntok++;
    }
    off = garnet_dgc_align_up(off, GARNET_DGC_TOKEN_ALIGN);
    if (off > max_token_offset) return 0;
    l.draw_offset = (uint32_t)off;
    off += draw_size;
    ntok++;

    uint64_t stride = garnet_dgc_align_up(off, align);
    if (stride == 0u || stride > max_stride || ntok > max_tokens) return 0;
    l.token_count = ntok;
    l.stride = (uint32_t)stride;
    *out = l;
    return 1;
}

static inline uint32_t garnet_dgc_clamp_sequences(uint32_t requested, uint32_t device_max) {
    if (requested == 0u || device_max == 0u) return 0u;
    return requested < device_max ? requested : device_max;
}

static inline uint64_t garnet_dgc_preprocess_scratch_size(uint64_t req_size,
                                                          uint64_t req_align,
                                                          uint64_t min_buf_align) {
    if (req_size == 0u) return 0u;
    uint64_t a = GARNET_DGC_MIN_PREPROCESS_ALIGN;
    if (req_align > 0u) {
        if ((req_align & (req_align - 1u)) != 0u) return 0u;
        if (req_align > a) a = req_align;
    }
    if (min_buf_align > 0u) {
        if ((min_buf_align & (min_buf_align - 1u)) != 0u) return 0u;
        if (min_buf_align > a) a = min_buf_align;
    }
    return garnet_dgc_align_up(req_size, a);
}

static inline uint64_t garnet_dgc_stream_buffer_size(uint32_t max_sequences, uint32_t stride) {
    if (max_sequences == 0u || stride == 0u) return 0u;
    uint64_t n = (uint64_t)max_sequences;
    uint64_t s = (uint64_t)stride;
    if (n > UINT64_MAX / s) return 0u;
    return n * s;
}

static inline uint64_t garnet_dgc_pipeline_set_hash(const uint64_t *handles, uint32_t count) {
    uint64_t h = UINT64_C(14695981039346656037);
    const uint64_t prime = UINT64_C(1099511628211);
    h ^= (uint64_t)count;
    h *= prime;
    if (!handles) return h;
    for (uint32_t i = 0u; i < count; i++) {
        uint64_t v = handles[i];
        for (int b = 0; b < 8; b++) {
            h ^= (v & 0xFFu);
            h *= prime;
            v >>= 8;
        }
    }
    return h;
}

#endif /* GARNET_DGC_PURE_H */
