// garnet_render_pso_cache.h - Bounded LRU cache and strict full-state key
// for RDNA4RenderPipelineState. Pure C so key sensitivity and eviction are
// host-tested under ASan/UBSan without ObjC or Vulkan runtime dependencies.
#ifndef GARNET_RENDER_PSO_CACHE_H
#define GARNET_RENDER_PSO_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define GARNET_RPSO_CACHE_CAP    256u
#define GARNET_RPSO_NAME_MAX     128u
#define GARNET_RPSO_LABEL_MAX    128u
#define GARNET_RPSO_MAX_COLORS   8u
#define GARNET_RPSO_MAX_VSLOTS   31u

typedef struct {
    uint32_t pixel_format;
    uint8_t write_mask;
    uint8_t blend_enable;
    uint8_t src_rgb;
    uint8_t dst_rgb;
    uint8_t rgb_op;
    uint8_t src_alpha;
    uint8_t dst_alpha;
    uint8_t alpha_op;
} garnet_rpso_color_t;

typedef struct {
    uint32_t format;
    uint32_t offset;
    uint8_t attribute_index;
    uint8_t buffer_index;
    uint8_t _pad[2];
} garnet_rpso_vattr_t;

typedef struct {
    uint32_t stride;
    uint32_t step_rate;
    uint8_t buffer_index;
    uint8_t step_function;
    uint8_t _pad[2];
} garnet_rpso_vlayout_t;

typedef struct {
    uint64_t dev_ptr;
    char vsha[64];
    char vlsha[64];
    char fsha[64];
    char flsha[64];
    char vname[GARNET_RPSO_NAME_MAX];
    char fname[GARNET_RPSO_NAME_MAX];
    char label[GARNET_RPSO_LABEL_MAX];
    uint8_t has_frag;
    uint8_t vlink_flags;
    uint8_t flink_flags;
    uint8_t has_label;
    uint8_t raster_enabled;
    uint8_t alpha_to_coverage;
    uint8_t alpha_to_one;
    uint8_t nattrs;
    uint8_t nlayouts;
    uint8_t logic_op_enable;
    uint8_t logic_op;
    uint8_t depth_stencil_write_disabled;
    uint8_t sample_coverage_invert;
    uint8_t two_side_enabled;
    uint8_t point_coord_lower_left;
    uint8_t point_size_output_vs;
    uint8_t opengl_mode_enabled;
    uint8_t needs_custom_border_color_samplers;
    uint8_t _pad0[2];
    uint32_t sample_count;
    uint32_t max_amp;
    uint32_t input_topology;
    uint32_t depth_pf;
    uint32_t stencil_pf;
    uint32_t sample_mask;
    float sample_coverage;
    garnet_rpso_color_t color[GARNET_RPSO_MAX_COLORS];
    garnet_rpso_vattr_t attrs[GARNET_RPSO_MAX_VSLOTS];
    garnet_rpso_vlayout_t layouts[GARNET_RPSO_MAX_VSLOTS];
    uint64_t hash;
} garnet_render_pso_key_t;

typedef struct {
    uint64_t hash;
    void *val;
    uint64_t lru;
    garnet_render_pso_key_t key;
} garnet_render_pso_slot_t;

typedef struct {
    uint64_t seq;
    garnet_render_pso_slot_t slots[GARNET_RPSO_CACHE_CAP];
} garnet_render_pso_cache_t;

static inline void garnet_render_pso_key_init(garnet_render_pso_key_t *k, uint64_t dev_ptr) {
    memset(k, 0, sizeof *k);
    k->dev_ptr = dev_ptr;
}

static inline int garnet_render_pso_copy_str(char *dst, size_t dst_cap, const char *src) {
    if (!src) return 1;
    const size_t n = strlen(src);
    if (n >= dst_cap) return 0;
    memcpy(dst, src, n);
    return 1;
}

static inline void garnet_render_pso_set_color(garnet_render_pso_key_t *k, uint32_t idx,
                                               uint32_t pixel_format, uint8_t write_mask,
                                               uint8_t blend_enable,
                                               uint8_t src_rgb, uint8_t dst_rgb, uint8_t rgb_op,
                                               uint8_t src_alpha, uint8_t dst_alpha, uint8_t alpha_op) {
    if (idx >= GARNET_RPSO_MAX_COLORS) return;
    garnet_rpso_color_t *c = &k->color[idx];
    c->pixel_format = pixel_format;
    if (pixel_format == 0u) {
        memset(c, 0, sizeof *c);
        return;
    }
    c->write_mask = write_mask;
    c->blend_enable = blend_enable ? 1u : 0u;
    if (c->blend_enable) {
        c->src_rgb = src_rgb;
        c->dst_rgb = dst_rgb;
        c->rgb_op = rgb_op;
        c->src_alpha = src_alpha;
        c->dst_alpha = dst_alpha;
        c->alpha_op = alpha_op;
    } else {
        c->src_rgb = 0u;
        c->dst_rgb = 0u;
        c->rgb_op = 0u;
        c->src_alpha = 0u;
        c->dst_alpha = 0u;
        c->alpha_op = 0u;
    }
}

static inline void garnet_render_pso_key_finalize(garnet_render_pso_key_t *k) {
    const uint8_t *p = (const uint8_t *)k;
    const size_t n = offsetof(garnet_render_pso_key_t, hash);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    k->hash = h ? h : 1ULL;
}

static inline int garnet_render_pso_key_equal(const garnet_render_pso_key_t *a,
                                              const garnet_render_pso_key_t *b) {
    if (a->hash != b->hash) return 0;
    return memcmp(a, b, offsetof(garnet_render_pso_key_t, hash)) == 0;
}

// Look up an exact match and bump its LRU stamp. Caller owns synchronization
// and any object retain/release outside the lock.
static inline void *garnet_render_pso_cache_get(garnet_render_pso_cache_t *c,
                                                const garnet_render_pso_key_t *k) {
    const uint64_t h = k->hash;
    for (uint32_t i = 0; i < GARNET_RPSO_CACHE_CAP; i++) {
        garnet_render_pso_slot_t *s = &c->slots[i];
        if (!s->val || s->hash != h) continue;
        if (garnet_render_pso_key_equal(&s->key, k)) {
            s->lru = ++c->seq;
            return s->val;
        }
    }
    return NULL;
}

// Insert or replace a slot, returning any displaced handle in *evicted_out so
// the caller can release it after unlocking.
static inline void garnet_render_pso_cache_put(garnet_render_pso_cache_t *c,
                                               const garnet_render_pso_key_t *k,
                                               void *val,
                                               void **evicted_out) {
    if (evicted_out) *evicted_out = NULL;
    if (!val) return;
    const uint64_t h = k->hash;
    uint32_t victim = 0u;
    uint64_t best_lru = UINT64_MAX;
    uint32_t empty_slot = UINT32_MAX;
    for (uint32_t i = 0; i < GARNET_RPSO_CACHE_CAP; i++) {
        garnet_render_pso_slot_t *s = &c->slots[i];
        if (!s->val) {
            if (empty_slot == UINT32_MAX) empty_slot = i;
            continue;
        }
        if (s->hash == h && garnet_render_pso_key_equal(&s->key, k)) {
            victim = i;
            empty_slot = UINT32_MAX;
            break;
        }
        if (s->lru < best_lru) {
            best_lru = s->lru;
            victim = i;
        }
    }
    if (empty_slot != UINT32_MAX) victim = empty_slot;
    garnet_render_pso_slot_t *slot = &c->slots[victim];
    if (evicted_out) *evicted_out = slot->val;
    slot->key = *k;
    slot->hash = h;
    slot->val = val;
    slot->lru = ++c->seq;
}

#endif /* GARNET_RENDER_PSO_CACHE_H */
