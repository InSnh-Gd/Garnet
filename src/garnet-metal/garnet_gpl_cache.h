#pragma once
/* garnet_gpl_cache.h - Device-wide bounded LRU cache for Graphics Pipeline Library
 * sub-pipelines (VS_LIB, FS_LIB, FO_LIB) and canonical VkRenderPass / VkPipelineLayout handles. */
#ifndef GARNET_GPL_CACHE_H
#define GARNET_GPL_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define GARNET_GPL_RP_CAP       64u
#define GARNET_GPL_LAYOUT_CAP   128u
#define GARNET_GPL_FS_CAP       256u
#define GARNET_GPL_VS_CAP       256u
#define GARNET_GPL_FO_CAP       128u
#define GARNET_GPL_RETIRE_CAP   512u
#define GARNET_GPL_MAX_SET0     32u

enum {
    GARNET_GPL_HANDLE_PIPELINE = 1u,
    GARNET_GPL_HANDLE_RENDER_PASS = 2u,
    GARNET_GPL_HANDLE_PIPELINE_LAYOUT = 3u,
};

static inline int garnet_gpl_disabled_env(const char *gpl_env) {
    return (gpl_env && gpl_env[0] == '0' && gpl_env[1] == '\0') ? 1 : 0;
}

static inline uint64_t garnet_gpl_fnv64(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static inline uint64_t garnet_gpl_fnv64_mix(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

typedef struct {
    uint32_t color_count;
    uint32_t color_vk_fmt[8];
    uint32_t samples;
    uint32_t ds_vk_fmt;
    uint32_t ds_aspects;
    uint8_t has_ds;
    uint8_t fetch;
    uint8_t pad[2];
} garnet_gpl_rp_key_t;

typedef struct {
    uint32_t binding;
    uint32_t vk_type;
    uint32_t count;
    uint32_t stage_mask;
} garnet_gpl_set0_sig_t;

typedef struct {
    uint32_t nset0;
    garnet_gpl_set0_sig_t set0[GARNET_GPL_MAX_SET0];
    uint32_t push_stage_mask;
    uint32_t push_range_offset;
    uint32_t push_range_size;
    uint8_t uses_push_desc;
    uint8_t uses_bindless_heap;
    uint8_t is_gfx;
    uint8_t pad;
} garnet_gpl_layout_key_t;

typedef struct {
    char fsha[64];
    char entry[64];
    uint64_t spec_hash;
    uint64_t layout_id;
    uint64_t rp_id;
    uint32_t samples;
    uint8_t alpha_to_cov;
    uint8_t has_ds;
    uint8_t pad[2];
} garnet_gpl_fs_key_t;

typedef struct {
    char vsha[64];
    char entry[64];
    uint64_t spec_hash;
    uint64_t vinput_hash;
    uint64_t vslib_key;
    uint64_t layout_id;
    uint64_t rp_id;
    uint8_t depth_bias;
    uint8_t pad[7];
} garnet_gpl_vs_key_t;

typedef struct {
    uint64_t cba_hash;
    uint64_t rp_id;
    uint32_t na;
    uint32_t samples;
    uint8_t ordered_color_access;
    uint8_t alpha_to_cov;
    uint8_t pad[6];
} garnet_gpl_fo_key_t;

typedef struct {
    uint32_t kind;
    uintptr_t handle;
    uintptr_t aux_handle; /* e.g. set0 VkDescriptorSetLayout paired with VkPipelineLayout */
    uint64_t retire_epoch;
} garnet_gpl_retired_t;

typedef struct {
    garnet_gpl_rp_key_t key;
    uintptr_t handle;
    uint64_t id;
    uint64_t lru;
    uint32_t refs;
    uint8_t occupied;
} garnet_gpl_rp_slot_t;

typedef struct {
    garnet_gpl_layout_key_t key;
    uintptr_t layout;
    uintptr_t set0_dsl;
    uint64_t id;
    uint64_t lru;
    uint32_t refs;
    uint8_t occupied;
} garnet_gpl_layout_slot_t;

typedef struct {
    garnet_gpl_fs_key_t key;
    uintptr_t handle;
    uint64_t lru;
    uint32_t refs;
    uint8_t occupied;
} garnet_gpl_fs_slot_t;

typedef struct {
    garnet_gpl_vs_key_t key;
    uintptr_t handle;
    uint64_t lru;
    uint32_t refs;
    uint8_t occupied;
} garnet_gpl_vs_slot_t;

typedef struct {
    garnet_gpl_fo_key_t key;
    uintptr_t handle;
    uint64_t lru;
    uint32_t refs;
    uint8_t occupied;
} garnet_gpl_fo_slot_t;

typedef struct {
    garnet_gpl_rp_slot_t rps[GARNET_GPL_RP_CAP];
    garnet_gpl_layout_slot_t layouts[GARNET_GPL_LAYOUT_CAP];
    garnet_gpl_fs_slot_t fs[GARNET_GPL_FS_CAP];
    garnet_gpl_vs_slot_t vs[GARNET_GPL_VS_CAP];
    garnet_gpl_fo_slot_t fo[GARNET_GPL_FO_CAP];
    garnet_gpl_retired_t retired[GARNET_GPL_RETIRE_CAP];
    uint32_t retired_count;
    uint64_t lru_seq;
    uint64_t id_seq;
    uint64_t hits_rp, misses_rp;
    uint64_t hits_layout, misses_layout;
    uint64_t hits_fs, misses_fs;
    uint64_t hits_vs, misses_vs;
    uint64_t hits_fo, misses_fo;
    uint64_t evictions;
} garnet_gpl_cache_t;

typedef void (*garnet_gpl_destroy_fn)(uint32_t kind, uintptr_t handle, uintptr_t aux_handle, void *ctx);

static inline void garnet_gpl_cache_init(garnet_gpl_cache_t *c) {
    if (!c) return;
    memset(c, 0, sizeof *c);
}

static inline int garnet_gpl_retire_push(garnet_gpl_cache_t *c, uint32_t kind,
                                         uintptr_t handle, uintptr_t aux_handle,
                                         uint64_t retire_epoch) {
    if (!c || !handle || c->retired_count >= GARNET_GPL_RETIRE_CAP) return 0;
    c->retired[c->retired_count++] = (garnet_gpl_retired_t){
        .kind = kind,
        .handle = handle,
        .aux_handle = aux_handle,
        .retire_epoch = retire_epoch,
    };
    return 1;
}

static inline uint32_t garnet_gpl_cache_drain_retired(garnet_gpl_cache_t *c, uint64_t completed_epoch,
                                                      garnet_gpl_destroy_fn destroy_cb, void *ctx) {
    if (!c || !c->retired_count) return 0u;
    uint32_t kept = 0u, drained = 0u;
    for (uint32_t i = 0u; i < c->retired_count; i++) {
        garnet_gpl_retired_t r = c->retired[i];
        if (completed_epoch >= r.retire_epoch) {
            if (destroy_cb) destroy_cb(r.kind, r.handle, r.aux_handle, ctx);
            drained++;
        } else {
            c->retired[kept++] = r;
        }
    }
    c->retired_count = kept;
    return drained;
}

static inline uintptr_t garnet_gpl_rp_get(garnet_gpl_cache_t *c, const garnet_gpl_rp_key_t *key, uint64_t *out_id) {
    if (!c || !key) return 0u;
    for (uint32_t i = 0u; i < GARNET_GPL_RP_CAP; i++) {
        if (c->rps[i].occupied && memcmp(&c->rps[i].key, key, sizeof *key) == 0) {
            c->rps[i].lru = ++c->lru_seq;
            c->rps[i].refs++;
            c->hits_rp++;
            if (out_id) *out_id = c->rps[i].id;
            return c->rps[i].handle;
        }
    }
    c->misses_rp++;
    return 0u;
}

static inline int garnet_gpl_rp_put(garnet_gpl_cache_t *c, const garnet_gpl_rp_key_t *key,
                                    uintptr_t handle, uint64_t retire_epoch, uint64_t *out_id) {
    if (!c || !key || !handle) return 0;
    uint32_t victim = UINT32_MAX;
    uint64_t best_lru = UINT64_MAX;
    for (uint32_t i = 0u; i < GARNET_GPL_RP_CAP; i++) {
        if (c->rps[i].occupied && memcmp(&c->rps[i].key, key, sizeof *key) == 0) {
            c->rps[i].lru = ++c->lru_seq;
            c->rps[i].refs++;
            if (out_id) *out_id = c->rps[i].id;
            return -1; /* already inserted by another thread */
        }
        if (!c->rps[i].occupied && victim == UINT32_MAX) {
            victim = i;
        } else if (c->rps[i].occupied && c->rps[i].refs == 0u && c->rps[i].lru < best_lru) {
            if (victim == UINT32_MAX || c->rps[victim].occupied) {
                best_lru = c->rps[i].lru;
                victim = i;
            }
        }
    }
    if (victim == UINT32_MAX) return 0;
    if (c->rps[victim].occupied) {
        if (!garnet_gpl_retire_push(c, GARNET_GPL_HANDLE_RENDER_PASS, c->rps[victim].handle, 0u, retire_epoch))
            return 0;
        c->evictions++;
    }
    c->rps[victim].key = *key;
    c->rps[victim].handle = handle;
    c->rps[victim].id = ++c->id_seq;
    c->rps[victim].lru = ++c->lru_seq;
    c->rps[victim].refs = 1u;
    c->rps[victim].occupied = 1u;
    if (out_id) *out_id = c->rps[victim].id;
    return 1;
}

static inline void garnet_gpl_rp_release(garnet_gpl_cache_t *c, uintptr_t handle) {
    if (!c || !handle) return;
    for (uint32_t i = 0u; i < GARNET_GPL_RP_CAP; i++) {
        if (c->rps[i].occupied && c->rps[i].handle == handle) {
            if (c->rps[i].refs > 0u) c->rps[i].refs--;
            return;
        }
    }
}

static inline uintptr_t garnet_gpl_layout_get(garnet_gpl_cache_t *c, const garnet_gpl_layout_key_t *key,
                                              uintptr_t *out_set0_dsl, uint64_t *out_id) {
    if (!c || !key) return 0u;
    for (uint32_t i = 0u; i < GARNET_GPL_LAYOUT_CAP; i++) {
        if (c->layouts[i].occupied && memcmp(&c->layouts[i].key, key, sizeof *key) == 0) {
            c->layouts[i].lru = ++c->lru_seq;
            c->layouts[i].refs++;
            c->hits_layout++;
            if (out_set0_dsl) *out_set0_dsl = c->layouts[i].set0_dsl;
            if (out_id) *out_id = c->layouts[i].id;
            return c->layouts[i].layout;
        }
    }
    c->misses_layout++;
    return 0u;
}

static inline int garnet_gpl_layout_put(garnet_gpl_cache_t *c, const garnet_gpl_layout_key_t *key,
                                        uintptr_t layout, uintptr_t set0_dsl,
                                        uint64_t retire_epoch, uint64_t *out_id) {
    if (!c || !key || !layout) return 0;
    uint32_t victim = UINT32_MAX;
    uint64_t best_lru = UINT64_MAX;
    for (uint32_t i = 0u; i < GARNET_GPL_LAYOUT_CAP; i++) {
        if (c->layouts[i].occupied && memcmp(&c->layouts[i].key, key, sizeof *key) == 0) {
            c->layouts[i].lru = ++c->lru_seq;
            c->layouts[i].refs++;
            if (out_id) *out_id = c->layouts[i].id;
            return -1;
        }
        if (!c->layouts[i].occupied && victim == UINT32_MAX) {
            victim = i;
        } else if (c->layouts[i].occupied && c->layouts[i].refs == 0u && c->layouts[i].lru < best_lru) {
            if (victim == UINT32_MAX || c->layouts[victim].occupied) {
                best_lru = c->layouts[i].lru;
                victim = i;
            }
        }
    }
    if (victim == UINT32_MAX) return 0;
    if (c->layouts[victim].occupied) {
        if (!garnet_gpl_retire_push(c, GARNET_GPL_HANDLE_PIPELINE_LAYOUT,
                                    c->layouts[victim].layout, c->layouts[victim].set0_dsl, retire_epoch))
            return 0;
        c->evictions++;
    }
    c->layouts[victim].key = *key;
    c->layouts[victim].layout = layout;
    c->layouts[victim].set0_dsl = set0_dsl;
    c->layouts[victim].id = ++c->id_seq;
    c->layouts[victim].lru = ++c->lru_seq;
    c->layouts[victim].refs = 1u;
    c->layouts[victim].occupied = 1u;
    if (out_id) *out_id = c->layouts[victim].id;
    return 1;
}

static inline void garnet_gpl_layout_release(garnet_gpl_cache_t *c, uintptr_t layout) {
    if (!c || !layout) return;
    for (uint32_t i = 0u; i < GARNET_GPL_LAYOUT_CAP; i++) {
        if (c->layouts[i].occupied && c->layouts[i].layout == layout) {
            if (c->layouts[i].refs > 0u) c->layouts[i].refs--;
            return;
        }
    }
}

#define GARNET_GPL_DEFINE_LIB_OPS(NAME, FIELD, CAP, KEY_T, HITS, MISSES) \
static inline uintptr_t garnet_gpl_##NAME##_get(garnet_gpl_cache_t *c, const KEY_T *key) { \
    if (!c || !key) return 0u; \
    for (uint32_t i = 0u; i < (CAP); i++) { \
        if (c->FIELD[i].occupied && memcmp(&c->FIELD[i].key, key, sizeof *key) == 0) { \
            c->FIELD[i].lru = ++c->lru_seq; \
            c->FIELD[i].refs++; \
            c->HITS++; \
            return c->FIELD[i].handle; \
        } \
    } \
    c->MISSES++; \
    return 0u; \
} \
static inline int garnet_gpl_##NAME##_put(garnet_gpl_cache_t *c, const KEY_T *key, \
                                          uintptr_t handle, uint64_t retire_epoch) { \
    if (!c || !key || !handle) return 0; \
    uint32_t victim = UINT32_MAX; \
    uint64_t best_lru = UINT64_MAX; \
    for (uint32_t i = 0u; i < (CAP); i++) { \
        if (c->FIELD[i].occupied && memcmp(&c->FIELD[i].key, key, sizeof *key) == 0) { \
            c->FIELD[i].lru = ++c->lru_seq; \
            c->FIELD[i].refs++; \
            return -1; \
        } \
        if (!c->FIELD[i].occupied && victim == UINT32_MAX) { \
            victim = i; \
        } else if (c->FIELD[i].occupied && c->FIELD[i].refs == 0u && c->FIELD[i].lru < best_lru) { \
            if (victim == UINT32_MAX || c->FIELD[victim].occupied) { \
                best_lru = c->FIELD[i].lru; \
                victim = i; \
            } \
        } \
    } \
    if (victim == UINT32_MAX) return 0; \
    if (c->FIELD[victim].occupied) { \
        if (!garnet_gpl_retire_push(c, GARNET_GPL_HANDLE_PIPELINE, c->FIELD[victim].handle, 0u, retire_epoch)) \
            return 0; \
        c->evictions++; \
    } \
    c->FIELD[victim].key = *key; \
    c->FIELD[victim].handle = handle; \
    c->FIELD[victim].lru = ++c->lru_seq; \
    c->FIELD[victim].refs = 1u; \
    c->FIELD[victim].occupied = 1u; \
    return 1; \
} \
static inline void garnet_gpl_##NAME##_release(garnet_gpl_cache_t *c, uintptr_t handle) { \
    if (!c || !handle) return; \
    for (uint32_t i = 0u; i < (CAP); i++) { \
        if (c->FIELD[i].occupied && c->FIELD[i].handle == handle) { \
            if (c->FIELD[i].refs > 0u) c->FIELD[i].refs--; \
            return; \
        } \
    } \
}

GARNET_GPL_DEFINE_LIB_OPS(fs, fs, GARNET_GPL_FS_CAP, garnet_gpl_fs_key_t, hits_fs, misses_fs)
GARNET_GPL_DEFINE_LIB_OPS(vs, vs, GARNET_GPL_VS_CAP, garnet_gpl_vs_key_t, hits_vs, misses_vs)
GARNET_GPL_DEFINE_LIB_OPS(fo, fo, GARNET_GPL_FO_CAP, garnet_gpl_fo_key_t, hits_fo, misses_fo)

#undef GARNET_GPL_DEFINE_LIB_OPS

#endif /* GARNET_GPL_CACHE_H */
